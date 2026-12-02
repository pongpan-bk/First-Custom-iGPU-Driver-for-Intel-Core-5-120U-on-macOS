
#ifndef DEC_BUFFER_IOUserClient
#define DEC_BUFFER_IOUserClient "IOUserClient"
#endif
#ifndef DEC_BUFFER_GPUClient
#define DEC_BUFFER_GPUClient "MyIntelGPUClient"
#endif

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::kickCommandSet2(void)
 *
 *  Asynchronous wakeup after a RCS0 USER completion IRQ.
 *  Appends set 2 (flush + NOOP + USER_INTERRUPT — same shape as
 *  set 1) and re-submits through the execlists LRC path
 *  (lrcUpdateRingRegs + EL_CTRL_LOAD kick).
 *
 *  Work gate: submits only when ring->workPending is set — every set
 *  ends with MI_USER_INTERRUPT, so an unconditional kick would re-arm
 *  itself forever (each completion IRQ → kick → new USER_INTERRUPT →
 *  next IRQ, ~1.2ms chain, CPU never idle). The gate makes the
 *  validation chain one-shot: armEngineInterrupts() seeds
 *  workPending=true for a single set-2 round trip, then the ring
 *  idles until the client queues more work.
 * ─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::kickCommandSet2(void)
{
    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("kickCommandSet2: SKIP (engine lock not allocated)");
        return;
    }
    /* Workloop-safety (2.0.225): the IRQ action runs under the IOKit
     * workloop gate, so it must never block on this mutex — a contended
     * lock here (start()'s synchronous seed kick) would stall the gate
     * and starve the deferred-FB + ALIVE timers → boot hang. Try-lock
     * and skip: the idle gate in kickRingLocked makes a skipped kick
     * benign (ring stays consistent; the next IRQ retries). */
    if (!IOLockTryLock(lock)) {
        /* 2.0.227: don't drop the kick silently — a skipped kick leaves
         * workPending=true with no pending IRQ to retry it (review
         * CRITICAL: TryLock skip drops work). Flag it; the ALIVE ticker
         * and the next submitClientTaskViaRing() retry it. */
        fKickPending = true;
        IODebug("kickCommandSet2: SKIP — engine lock busy (non-blocking, retry pending)");
        return;
    }
    kickRingLocked(fRingRCS);
    kickRingLocked(fRingBCS);   /* BCS: blitter tasks (taskType=kMyIntelTaskTypeBcsBlit) */
    IOLockUnlock(lock);
    fKickPending = false;   /* 2.0.227: kick delivered — clear retry flag */
}

void MyIntelGPU::kickRingLocked(MyIntelRing *ring)
{
    if (!fAccelInitialized || !ring || !fRingCallbacks) {
        IODebug("kickCommandSet2: SKIP (accel=%d ring=%p cb=%p)",
                fAccelInitialized, ring, fRingCallbacks);
        return;
    }
    if (!ringIsInitialized(ring)) {
        IODebug("kickCommandSet2: SKIP (ring not initialized)");
        return;
    }
    if (!ring->workPending) {
        /* Idle gate: no queued work → do not append/submit. Without it
         * the chain never terminates: set N's USER_INTERRUPT → completion
         * IRQ → kick → set N+1 ... forever (~1.2ms, CPU never idle). */
        IODebug("kickCommandSet2: idle — no pending work, SKIP (chain stops)");
        return;
    }

    IODebug("kickCommandSet2: pre head=%u tail=%u space=%u (appending set 2)",
            ring->head, ring->tail, ring->space);

    if (!ringEmitFlushDW(ring, true, true)) {
        /* Storm guard: never re-submit a stuck tail. If the ring is full
         * (space drained to 0, head not advancing) the flush cannot be
         * emitted — bailing here breaks the USER_INTERRUPT -> IRQ -> kick
         * loop that otherwise spins forever at tail=16320 with the CPU
         * pegged (dmesg: "flush emit failed" every ~1.2ms). */
        IODebug("kickCommandSet2: flush emit failed — SKIP submit "
                "(head=%u tail=%u space=%u)",
                ring->head, ring->tail, ring->space);
        return;
    }
    if (!ringEmitNOOP(ring)) {
        IODebug("kickCommandSet2: NOOP emit failed — SKIP submit (space=%u)",
                ring->space);
        return;
    }
    /* Drain the pending batch queue in FIFO order: one BB_START per entry,
     * emitted BEFORE USER_INTERRUPT so the IRQ fires only after the last
     * batch has run and returned (MI_BATCH_BUFFER_END → ring at
     * USER_INT) — completion signal, i915 breadcrumb-after-bb_start parity.
     * Each queued batch is a separate BB_START; the ring executes them
     * sequentially (batch N's END returns to ring at BB_START N+1). */
    uint32_t queueIdx = ring->pendingHead;
    while (ring->pendingCount > 0) {
        MyIntelRing::PendingBatch *pb = &ring->pendingQueue[queueIdx];
        if (pb->ggtt == 0) {
            IODebug("kickCommandSet2: SKIP — queue slot %u empty (count=%u)",
                    queueIdx, ring->pendingCount);
            return;
        }
        IODebug("kickCommandSet2: BB_START → batch ggtt=0x%X taskType=%u packet=0x%llX",
                pb->ggtt, pb->taskType, (unsigned long long)pb->packetData);
        if (!ringEmitBatchStartSeqno(ring, pb->ggtt, pb->seqno)) {
            IODebug("kickCommandSet2: BB_START emit failed — SKIP submit (space=%u)",
                    ring->space);
            return;
        }
        pb->ggtt = 0;
        pb->taskType = 0;
        pb->packetData = 0;
        pb->seqno = 0;
        queueIdx = (queueIdx + 1) % RING_PENDING_MAX;
        ring->pendingCount--;
    }
    ring->pendingHead = queueIdx;
    if (!ringEmitUserInterrupt(ring)) {
        IODebug("kickCommandSet2: USER_INTERRUPT emit failed — SKIP submit (space=%u)",
                ring->space);
        return;
    }

    ringSubmit(ring, fRingCallbacks);
    ring->workPending = false;   /* work handed to HW; idle until next queue */
    IODebug("kickCommandSet2: submitted (head=%u tail=%u) — ELSP kicked",
            ring->head, ring->tail);
}

struct InFlightBatch {
    MyIntelGEMBuffer *buf;
    uint32_t          seqno;
    bool              inUse;
};

static const uint32_t kMaxInFlightBatches = 32;
static InFlightBatch gInFlightBatches[kMaxInFlightBatches];
static uint32_t gNextSeqno = 1;

static MyIntelGEMBuffer *allocAndBuildBatchBuffer(MyIntelGPU *self, MyIntelRing *ring,
                                                   uint32_t taskType, uint64_t packetData,
                                                   uint32_t *gsm, uint64_t apertureSize,
                                                   uint64_t apertureVA, uint32_t gttTotal,
                                                   uint32_t clientGgttOffset)
{
    const uint32_t kBatchSize = 64 * 1024;
    MyIntelGEMBuffer *buf = gemBufferCreate(kBatchSize, GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE,
                                            gsm,
                                            gttTotal,
                                            (void *)apertureVA,
                                            apertureSize,
                                            &MyIntelGPU::ggttInvalidateTrampoline, self);
    if (!buf) {
        IODebug("allocAndBuildBatchBuffer: gemBufferCreate failed");
        return NULL;
    }

    uint32_t *cmd = (uint32_t *)buf->cpuAddr;
    if (!cmd) {
        IODebug("allocAndBuildBatchBuffer: buf->cpuAddr is NULL");
        gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
        return NULL;
    }

    uint32_t dwCount = 0;
    uint32_t storeAddr = clientGgttOffset ? (clientGgttOffset + 0x100) : (buf->ggttOffset + 0x100);
    uint32_t regAddr   = clientGgttOffset ? (clientGgttOffset + 0x108) : (buf->ggttOffset + 0x108);

    switch (taskType) {
    case kMyIntelTaskTypeWriteMagic: {
        uint64_t sdiMagic = packetData ? packetData : 0x12345678DEADBEEFULL;
        cmd[0] = 0x10200003;
        cmd[1] = storeAddr;
        cmd[2] = 0;
        cmd[3] = (uint32_t)(sdiMagic & 0xFFFFFFFFULL);
        cmd[4] = (uint32_t)(sdiMagic >> 32);
        cmd[5] = 0x00000000;
        cmd[6] = 0x11000001;
        cmd[7] = 0x00002600;
        cmd[8] = 0xCAFEBABE;
        cmd[9] = 0x12000002;
        cmd[10] = 0x00002600;
        cmd[11] = regAddr;
        cmd[12] = 0;
        cmd[13] = 0x05000000;
        cmd[14] = 0x00000000;
        cmd[15] = 0x00000000;
        dwCount = 16;
        IODebug("allocAndBuildBatchBuffer: magic store=%X reg=%X cli=%X",
                storeAddr, regAddr, clientGgttOffset);
        break;
    }
    case kMyIntelTaskTypeBcsBlit: {
        uint32_t dstAddr = clientGgttOffset ? (clientGgttOffset + GEM_PAGE_SIZE)
                            : (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (dstAddr == 0) {
            IODebug("allocAndBuildBatchBuffer: BcsBlit needs dstAddr in packetData");
            gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
            return NULL;
        }
        dwCount = emitBcsBlitCopy(cmd, dstAddr, clientGgttOffset, GEM_PAGE_SIZE);
        break;
    }
    case kMyIntelTaskTypeMiMath: {
        uint32_t opA = (uint32_t)(packetData & 0xFFFFFFFFULL);
        uint32_t opB = (uint32_t)(packetData >> 32);
        if (packetData == 0) { opA = 0xCAFEBABE; opB = 1; }
        dwCount = emitMiMathProof(cmd, clientGgttOffset + 0x108, opA, opB);
        break;
    }
    case kMyIntelTaskTypePipeControl: {
        uint32_t magic = (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (magic == 0) magic = 0xCAFEBABE;
        dwCount = emitPipeControlFlush(cmd, clientGgttOffset + 0x100, magic);
        break;
    }
    case kMyIntelTaskTypeBreadcrumb: {
        uint32_t seqno = (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (seqno == 0) seqno = 0xBEEF0001;
        uint32_t crumbGtt = ring->hwspGgtt ? ring->hwspGgtt : clientGgttOffset;
        dwCount = emitBreadcrumbSeqno(cmd, crumbGtt, seqno);
        break;
    }
    default:
        IODebug("allocAndBuildBatchBuffer: unknown taskType=%u", taskType);
        gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
        return NULL;
    }

    if (dwCount == 0 || dwCount > (64 * 1024 / 4)) {
        IODebug("allocAndBuildBatchBuffer: invalid dwCount=%u", dwCount);
        gemBufferDestroy(buf, gsm, &MyIntelGPU::ggttInvalidateTrampoline, self);
        return NULL;
    }

    IODebug("allocAndBuildBatchBuffer: taskType=%u dwCount=%u ggtt=0x%X",
            taskType, dwCount, buf->ggttOffset);
    return buf;
}

static uint32_t registerInFlightBatch(MyIntelGEMBuffer *buf, uint32_t seqno)
{
    for (uint32_t i = 0; i < kMaxInFlightBatches; i++) {
        if (!gInFlightBatches[i].inUse) {
            gInFlightBatches[i].buf = buf;
            gInFlightBatches[i].seqno = seqno;
            gInFlightBatches[i].inUse = true;
            return seqno;
        }
    }
    IODebug("registerInFlightBatch: table full (%u)", kMaxInFlightBatches);
    return 0;
}

static uint32_t nextCompletionSeqno(uint32_t taskType, uint64_t packetData)
{
    if (taskType == kMyIntelTaskTypeBreadcrumb) {
        uint32_t seqno = (uint32_t)(packetData & 0xFFFFFFFFULL);
        if (seqno == 0) seqno = 0xBEEF0001;
        if (gNextSeqno <= seqno) gNextSeqno = seqno + 1;
        if (gNextSeqno == 0) gNextSeqno = 1;
        return seqno;
    }

    uint32_t seqno = gNextSeqno++;
    if (seqno == 0) seqno = 1;
    return seqno;
}

void MyIntelGPU::cleanupInFlightBatches(MyIntelRing *ring)
{
    if (!ring || !ring->hwspGgtt || ring->pendingCount != 0) return;

    uint32_t *hwsp = (uint32_t *)ring->hwspVaddr;
    if (!hwsp) return;

    uint32_t completedSeqno = hwsp[HWS_SEQNO_DWORD];

    for (uint32_t i = 0; i < kMaxInFlightBatches; i++) {
        if (gInFlightBatches[i].inUse && gInFlightBatches[i].seqno <= completedSeqno) {
            IODebug("cleanupInFlightBatches: freeing seqno=%u ggtt=0x%X",
                    gInFlightBatches[i].seqno, gInFlightBatches[i].buf->ggttOffset);
            gemBufferDestroy(gInFlightBatches[i].buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
            gInFlightBatches[i].inUse = false;
            gInFlightBatches[i].buf = NULL;
            gInFlightBatches[i].seqno = 0;
        }
    }
}

kern_return_t MyIntelGPU::submitClientTaskViaRing(uint32_t taskType,
                                                  uint64_t packetData)
{
    if (!fAccelInitialized || !fRingCallbacks) {
        IODebug("submitClientTaskViaRing: SKIP (accel=%d cb=%p)",
                fAccelInitialized, fRingCallbacks);
        return kIOReturnNotReady;
    }

    MyIntelRing *ring = (taskType == kMyIntelTaskTypeBcsBlit) ? fRingBCS : fRingRCS;
    if (!ring || !ringIsInitialized(ring)) {
        IODebug("submitClientTask: SKIP ring init (type=%u)", taskType);
        return kIOReturnNotReady;
    }
    if (taskType >= kMyIntelTaskTypeCount) {
        IODebug("submitClientTaskViaRing: SKIP (invalid taskType=%u)", taskType);
        return kIOReturnBadArgument;
    }
    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("submitClientTask: SKIP no lock");
        return kIOReturnNotReady;
    }

    MyIntelGEMBuffer *buf = allocAndBuildBatchBuffer(this, ring, taskType, packetData,
                                                      (uint32_t *)fGsm, fApertureSize,
                                                      *(uint64_t *)fApertureVA, fGttTotal,
                                                      0);
    if (!buf) {
        IODebug("submitClientTask: build batch failed (type=%u)", taskType);
        return kIOReturnError;
    }

    uint32_t seqno = nextCompletionSeqno(taskType, packetData);

    IOLockLock(lock);
    if (ring->pendingCount >= RING_PENDING_MAX) {
        IOLockUnlock(lock);
        IODebug("submitClientTask: queue FULL (%u)", RING_PENDING_MAX);
        gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnBusy;
    }
    if (!lrcMapBatchPages(ring, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
        IOLockUnlock(lock);
        IODebug("submitClientTask: lrcMap FAILED ggtt=%X pages=%u",
                buf->ggttOffset, buf->pages);
        gemBufferDestroy(buf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnError;
    }

    registerInFlightBatch(buf, seqno);

    uint32_t slot = (ring->pendingHead + ring->pendingCount) % RING_PENDING_MAX;
    ring->pendingQueue[slot].ggtt       = buf->ggttOffset;
    ring->pendingQueue[slot].taskType   = taskType;
    ring->pendingQueue[slot].packetData = packetData;
    ring->pendingQueue[slot].seqno      = (taskType == kMyIntelTaskTypeBreadcrumb) ? 0 : seqno;
    ring->pendingCount++;
    ring->workPending = true;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending) {
        IODebug("submitClientTaskViaRing: retrying pending kick");
        kickCommandSet2();
    }

    IODebug("submitClientTask: queued type=%u seq=%u ggtt=%X",
            taskType, seqno, buf->ggttOffset);
    return kIOReturnSuccess;
}

kern_return_t MyIntelGPU::submitClientTaskViaRing(void *batchBuffer,
                                                  uint32_t taskType,
                                                  uint64_t packetData)
{
    if (!fAccelInitialized || !fRingCallbacks) {
        IODebug("submitClientTaskViaRing(legacy): SKIP (accel=%d cb=%p)",
                fAccelInitialized, fRingCallbacks);
        return kIOReturnNotReady;
    }
    MyIntelRing *ring = (taskType == kMyIntelTaskTypeBcsBlit) ? fRingBCS : fRingRCS;
    if (!ring || !ringIsInitialized(ring)) {
        IODebug("submitClientTask(legacy): SKIP ring init (type=%u)", taskType);
        return kIOReturnNotReady;
    }
    if (taskType >= kMyIntelTaskTypeCount) {
        IODebug("submitClientTask(legacy): SKIP bad type=%u", taskType);
        return kIOReturnBadArgument;
    }
    IOLock *lock = getEngineLock();
    if (!lock) {
        IODebug("submitClientTask(legacy): SKIP no lock");
        return kIOReturnNotReady;
    }

    MyIntelGEMBuffer *clientBuf = (MyIntelGEMBuffer *)batchBuffer;
    if (!clientBuf || clientBuf->magic != GEM_BUFFER_MAGIC) {
        IODebug("submitClientTask(legacy): SKIP bad batch");
        return kIOReturnBadArgument;
    }
    if (clientBuf->pages == 0 || clientBuf->pagesPhys == NULL) {
        IODebug("submitClientTask(legacy): SKIP no phys backing");
        return kIOReturnNotReady;
    }

    MyIntelGEMBuffer *cmdBuf = allocAndBuildBatchBuffer(this, ring, taskType, packetData,
                                                         (uint32_t *)fGsm, fApertureSize,
                                                         *(uint64_t *)fApertureVA, fGttTotal,
                                                         clientBuf->ggttOffset);
    if (!cmdBuf) {
        IODebug("submitClientTask(legacy): build batch failed (type=%u)", taskType);
        return kIOReturnError;
    }

    uint32_t seqno = nextCompletionSeqno(taskType, packetData);

    IOLockLock(lock);
    if (ring->pendingCount >= RING_PENDING_MAX) {
        IOLockUnlock(lock);
        IODebug("submitClientTask(legacy): queue FULL (%u)", RING_PENDING_MAX);
        gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnBusy;
    }
    if (!lrcMapBatchPages(ring, cmdBuf->ggttOffset, cmdBuf->pagesPhys, cmdBuf->pages)) {
        IOLockUnlock(lock);
        IODebug("submitClientTask(legacy): lrcMap FAILED ggtt=%X pages=%u",
                cmdBuf->ggttOffset, cmdBuf->pages);
        gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnError;
    }

    /* FIX (F8/F9 magic never visible): the batch runs in the ring's PPGTT;
     * clientBuf was only in global GGTT, so its identity-VA store target had
     * no PTE and the write was silently dropped. Map it into the same PPGTT. */
    if (!lrcMapBatchPages(ring, clientBuf->ggttOffset, clientBuf->pagesPhys, clientBuf->pages)) {
        IOLockUnlock(lock);
        IODebug("submitClientTask(legacy): PPGTT map FAILED ggtt=%X pages=%u",
                clientBuf->ggttOffset, clientBuf->pages);
        gemBufferDestroy(cmdBuf, (uint32_t *)fGsm, &MyIntelGPU::ggttInvalidateTrampoline, this);
        return kIOReturnError;
    }
    IODebug("submitClientTask(legacy): mapped PPGTT ggtt=%X pages=%u",
            clientBuf->ggttOffset, clientBuf->pages);

    registerInFlightBatch(cmdBuf, seqno);

    uint32_t slot = (ring->pendingHead + ring->pendingCount) % RING_PENDING_MAX;
    ring->pendingQueue[slot].ggtt       = cmdBuf->ggttOffset;
    ring->pendingQueue[slot].taskType   = taskType;
    ring->pendingQueue[slot].packetData = packetData;
    ring->pendingQueue[slot].seqno      = (taskType == kMyIntelTaskTypeBreadcrumb) ? 0 : seqno;
    ring->pendingCount++;
    ring->workPending = true;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending) {
        IODebug("submitClientTaskViaRing(legacy): retrying pending kick");
        kickCommandSet2();
    }

    IODebug("submitClientTask(legacy): queued type=%u seq=%u cmd=%X cli=%X",
            taskType, seqno, cmdBuf->ggttOffset, clientBuf->ggttOffset);
    return kIOReturnSuccess;
}

bool MyIntelGPU::bcsFenceEnsureLocked(void)
{
    if (fBcsFenceBuf) return true;

    MyIntelGEMBuffer *buf = gemBufferCreate(0x1000u,
        GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE,
        (uint32_t *)fGsm, fGttTotal,
        (void *)fApertureVA, fApertureSize,
        &MyIntelGPU::ggttInvalidateTrampoline, this);
    if (!buf) return false;
    if (!lrcMapBatchPages(fRingBCS, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
        gemBufferDestroy(buf, (uint32_t *)fGsm,
                         &MyIntelGPU::ggttInvalidateTrampoline, this);
        return false;
    }
    memset(buf->cpuAddr, 0, 0x1000u);
    clflushRange(buf->cpuAddr, 0x1000u);
    fBcsFenceBuf = buf;
    fBcsSeqno    = 0;
    for (uint32_t i = 0; i < kMyIntelBcsPoolSize; i++) fBcsSlotSeqno[i] = 0;
    IOLog("MyIntelGPU: [bcs-pool] fence page ggtt=%X\n", buf->ggttOffset);
    return true;
}

bool MyIntelGPU::bcsSlotCompleteLocked(uint32_t idx)
{
    if (idx >= kMyIntelBcsPoolSize || !fBcsFenceBuf || !fBcsFenceBuf->cpuAddr)
        return false;
    uint32_t want = fBcsSlotSeqno[idx];
    if (want == 0) return true;
    __sync_synchronize();
    uint32_t got = *(volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + idx * 4u);
    return got == want;
}

void MyIntelGPU::bcsReleaseSlotLocked(uint32_t idx)
{
    if (idx >= kMyIntelBcsPoolSize) return;
    fBcsSlotSeqno[idx] = 0;
    if (fBcsFenceBuf && fBcsFenceBuf->cpuAddr) {
        volatile uint32_t *slot = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + idx * 4u);
        *slot = 0;
        clflushRange((void *)slot, 4u);
    }
}

MyIntelGEMBuffer *MyIntelGPU::acquireBcsBatchBufferLocked(uint32_t *slotOut, uint32_t *seqnoOut)
{
    if (!slotOut || !seqnoOut) return NULL;
    if (!bcsFenceEnsureLocked()) return NULL;

    uint32_t idx = kMyIntelBcsPoolSize;

    for (uint32_t i = 0; i < fBcsBatchPoolCount; i++) {
        if (bcsSlotCompleteLocked(i)) { idx = i; break; }
    }
    if (idx == kMyIntelBcsPoolSize && fBcsBatchPoolCount < kMyIntelBcsPoolSize) {
        MyIntelGEMBuffer *buf = gemBufferCreate(0x1000u,
            GEM_FLAG_CPU_READ | GEM_FLAG_CPU_WRITE,
            (uint32_t *)fGsm, fGttTotal,
            (void *)fApertureVA, fApertureSize,
            &MyIntelGPU::ggttInvalidateTrampoline, this);
        if (!buf) return NULL;
        if (!lrcMapBatchPages(fRingBCS, buf->ggttOffset, buf->pagesPhys, buf->pages)) {
            gemBufferDestroy(buf, (uint32_t *)fGsm,
                             &MyIntelGPU::ggttInvalidateTrampoline, this);
            return NULL;
        }
        idx = fBcsBatchPoolCount;
        fBcsBatchPool[fBcsBatchPoolCount++] = buf;
        fBcsSlotSeqno[idx] = 0;
        IOLog("MyIntelGPU: [bcs-pool] slot=%u ggtt=%X\n", idx, buf->ggttOffset);
    }

    for (uint32_t spin = 0; idx == kMyIntelBcsPoolSize && spin < 12; spin++) {
        if (spin == 0) IODelay(1);
        else if (spin < 4) IODelay(2);
        else IODelay(5);
        for (uint32_t i = 0; i < fBcsBatchPoolCount; i++) {
            if (bcsSlotCompleteLocked(i)) { idx = i; break; }
        }
    }
    if (idx >= kMyIntelBcsPoolSize) {
        IOLog("MyIntelGPU: [bcs-pool] no free slot (count=%u seqno=%u)\n",
              fBcsBatchPoolCount, fBcsSeqno);
        return NULL;
    }

    uint32_t seq = fBcsSeqno + 1u;
    if (seq == 0) seq = 1u;
    fBcsSeqno = seq;
    fBcsSlotSeqno[idx] = seq;
    volatile uint32_t *slot = (volatile uint32_t *)((uint8_t *)fBcsFenceBuf->cpuAddr + idx * 4u);
    *slot = 0;
    clflushRange((void *)slot, 4u);

    *slotOut  = idx;
    *seqnoOut = seq;
    return fBcsBatchPool[idx];
}

kern_return_t MyIntelGPU::submitBcsRectCopy(MyIntelGEMBuffer *src, MyIntelGEMBuffer *dst,
                                            uint32_t srcX, uint32_t srcY,
                                            uint32_t dstX, uint32_t dstY,
                                            uint32_t width, uint32_t height,
                                            uint32_t pitch)
{
    if (!src || !dst) return kIOReturnBadArgument;
    if (src->magic != GEM_BUFFER_MAGIC || dst->magic != GEM_BUFFER_MAGIC)
        return kIOReturnBadArgument;
    if (width == 0 || height == 0) return kIOReturnBadArgument;
    if (width > 0x7FFFu || height > 0x7FFFu) return kIOReturnBadArgument;
    if (srcX > 0x7FFFu || srcY > 0x7FFFu) return kIOReturnBadArgument;
    if (dstX > 0x7FFFu || dstY > 0x7FFFu) return kIOReturnBadArgument;
    if (pitch == 0) pitch = width * 4u;
    if ((pitch & 3u) || width > (pitch >> 2)) return kIOReturnBadArgument;
    if (srcX + width > (pitch >> 2)) return kIOReturnBadArgument;
    if (dstX + width > (pitch >> 2)) return kIOReturnBadArgument;
    if ((uint64_t)(srcY + height) * pitch > src->size) return kIOReturnBadArgument;
    if ((uint64_t)(dstY + height) * pitch > dst->size) return kIOReturnBadArgument;

    if (!fAccelInitialized || !fRingBCS || !fRingCallbacks || !ringIsInitialized(fRingBCS))
        return kIOReturnNotReady;

    uint64_t tA = mach_absolute_time();

    IOLock *lock = getEngineLock();
    if (!lock) return kIOReturnNotReady;

    IOLockLock(lock);
    uint64_t tB = mach_absolute_time();
    if (fRingBCS->pendingCount >= RING_PENDING_MAX) {
        IOLockUnlock(lock);
        return kIOReturnBusy;
    }

    uint32_t slotIdx    = 0;
    uint32_t fenceSeqno = 0;
    MyIntelGEMBuffer *batch = acquireBcsBatchBufferLocked(&slotIdx, &fenceSeqno);
    if (!batch) {
        IOLockUnlock(lock);
        return kIOReturnNoMemory;
    }

    const uint32_t fenceAddr = fBcsFenceBuf->ggttOffset + slotIdx * 4u;
    uint32_t dw = emitBcsBlitRect((uint32_t *)batch->cpuAddr,
                                  dst->ggttOffset, pitch,
                                  src->ggttOffset, pitch,
                                  dstX, dstY, srcX, srcY, width, height,
                                  fenceAddr, fenceSeqno);
    if (dw == 0) {
        bcsReleaseSlotLocked(slotIdx);
        IOLockUnlock(lock);
        return kIOReturnBadArgument;
    }
    clflushRange(batch->cpuAddr, 0x1000u);
    uint64_t tC = mach_absolute_time();

    if (!lrcMapBatchPages(fRingBCS, src->ggttOffset, src->pagesPhys, src->pages) ||
        !lrcMapBatchPages(fRingBCS, dst->ggttOffset, dst->pagesPhys, dst->pages)) {
        bcsReleaseSlotLocked(slotIdx);
        IOLockUnlock(lock);
        return kIOReturnError;
    }

    uint64_t tD = mach_absolute_time();

    uint32_t slot = (fRingBCS->pendingHead + fRingBCS->pendingCount) % RING_PENDING_MAX;
    fRingBCS->pendingQueue[slot].ggtt       = batch->ggttOffset;
    fRingBCS->pendingQueue[slot].taskType   = kMyIntelTaskTypeBcsCopyRect;
    fRingBCS->pendingQueue[slot].packetData = 0;
    fRingBCS->pendingQueue[slot].seqno      = 0;
    fRingBCS->pendingCount++;
    fRingBCS->workPending = true;
    IOLockUnlock(lock);

    kickCommandSet2();
    if (fKickPending) kickCommandSet2();
    uint64_t tE = mach_absolute_time();

    uint64_t nsA=0, nsB=0, nsC=0, nsD=0, nsE=0;
    absolutetime_to_nanoseconds(tA, &nsA);
    absolutetime_to_nanoseconds(tB, &nsB);
    absolutetime_to_nanoseconds(tC, &nsC);
    absolutetime_to_nanoseconds(tD, &nsD);
    absolutetime_to_nanoseconds(tE, &nsE);
    IOLog("MyIntelGPU: [bcs-time] slot=%u lock=%llu alloc_emit=%llu map=%llu kick=%llu us total=%llu\n",
          slotIdx, (nsB-nsA)/1000, (nsC-nsB)/1000, (nsD-nsC)/1000, (nsE-nsD)/1000, (nsE-nsA)/1000);

    return kIOReturnSuccess;
}

#pragma mark -
#pragma mark - safeInitInterrupts

#pragma mark -
#pragma mark - safeInitInterrupts

/*
 * ─────────────────────────────────────────────────────────────────
 *  bool MyIntelGPU::safeInitInterrupts(void)
 *
 * Interrupt System
 *
 * initInterrupts() start() :
 * 1. IODelay(2000) = 2ms HW Register
 * 2. MMIO framebuffer
 * 3. (re-entrant) — init → return true
 *
 * Kernel State
 * setProperties(), handleMessage(), IOFramebuffer::start()
 *
 *  Reference:
 * Linux i915: intel_irq_install() display init
 * i915_probe() — race condition
 *─────────────────────────────────────────────────────────────────
 */
bool MyIntelGPU::safeInitInterrupts(void)
{
    IODebug("safeInitInterrupts: START");

    /* 2.0.227: stop() gate — never touch HW / framebuffer mid-teardown */
    if (fStopping) {
        IODebug("safeInitInterrupts: SKIP (stop() in progress)");
        return false;
    }

    /* Ensure unified master interrupt handler is armed */
    if (!fInterruptsArmed) {
        armEngineInterrupts();
    }

    /*
     * Re-entrant guard — init
     */
    if (fFramebuffer && fFramebuffer->isInterruptsReady()) {
        IODebug("safeInitInterrupts: already initialized");
        return true;
    }

    if (!fFramebuffer) {
        /* 2.0.227: no second armEngineInterrupts() call here — the call
         * above already ran the enable chain (or skipped it via boot-arg
         * gate). A redundant call was the 4065+4078 double-arm. */
        IODebug("safeInitInterrupts: GPU-only mode");
        return fInterruptsArmed;
    }

    if (!fRegs) {
        IODebug("safeInitInterrupts: ERROR — MMIO not mapped");
        return false;
    }

    if (!isValidRegs()) {
        IODebug("safeInitInterrupts: ERROR — MMIO regs VA invalid (fRegs=%p, no real BAR0?)", fRegs);
        return false;
    }

    /*
 * 2000 microseconds (2 )
 * Hardware Register GPU
 * Kernel
     *
 * IODelay() busy-wait → yield CPU
 * delay (2ms)
     */
    IODebug("safeInitInterrupts: Delaying 2000us...");
    IODelay(2000);

    /*
 * initInterrupts()
     */
    IODebug("safeInitInterrupts: Calling initInterrupts...");
    bool ok = fFramebuffer->initInterrupts(this);

    if (ok) {
        IODebug("safeInitInterrupts: Enabling Vblank interrupt on Pipe A...");
        fFramebuffer->enableVblankInterrupt(0);
    }

    IODebug("safeInitInterrupts: %s", ok ? "OK" : "FAILED");
    return ok;
}

#pragma mark -
#pragma mark - setProperties (Lazy Interrupt Trigger)

/*
 * ─────────────────────────────────────────────────────────────────
 *  IOReturn MyIntelGPU::setProperties(OSObject *properties)
 *
 * Property Changes IORegistry
 *
 * Lazy Trigger safeInitInterrupts():
 * - IOFramebuffer User Space set property
 * → Interrupt System
 * - init interrupt start()
 *
 *  Reference:
 *    IORegistryEntry::setProperties()
 * IOFramebuffer (binding)
 *─────────────────────────────────────────────────────────────────
 */
IOReturn MyIntelGPU::setProperties(OSObject *properties)
{
    IODebug("setProperties: called");

    /*
 * Lazy init interrupts — → init
     *
 * trigger interrupt
 * IOFramebuffer (
 * start() kext )
     */
    if (!fFramebuffer || !fFramebuffer->isInterruptsReady()) {
        IODebug("setProperties: Triggering safeInitInterrupts");
        safeInitInterrupts();
    }

    /*
 * super class IOKit property
     */
    return super::setProperties(properties);
}

#pragma mark -
#pragma mark - notifyVblank

/*
 * ─────────────────────────────────────────────────────────────────
 *  void MyIntelGPU::notifyVblank()
 *
 * Vblank Event MyIntelFramebuffer
 * — IntelFramebuffer::handleInterrupt()
 * Vblank interrupt (Phase 3)
 *
 *  Flow:
 *    HW Interrupt → IntelFramebuffer::handleInterrupt()
 *    → MyIntelGPU::notifyVblank()
 *    → MyIntelFramebuffer::handleVblank()
 * → VblankEvent() → VSync user space
 *─────────────────────────────────────────────────────────────────
 */
void MyIntelGPU::notifyVblank(void)
{
    if (fDisplayFramebuffer) {
        fDisplayFramebuffer->handleVblank();
    }
}

#pragma mark -
#pragma mark - Static IOKit Metadata

/*
 * ─────────────────────────────────────────────────────────────────
 *  IOKit MetaClass Registration
 *
 * Apple's IOKit runtime instance
 * factory method
 *
 * OSDefineMetaClassAndStructors
 *
 * IOKit Matching Dictionary:
 * IOPCIDevice match Info.plist
 * IONameMatch IOPCIMatch key
 *
 *  Example Info.plist snippet:
 *
 *    <key>IOPCIMatch</key>
 *    <string>0x8086 0x4691</string>    // Alder Lake-P GT2
 *
 * match ID:
 *    <string>0x8086 0x4680 0x8086 0x468b 0x8086 0x4691 0x8086 0x4692</string>
 * ─────────────────────────────────────────────────────────────────
 */

/*
 * (extern "C") IOKit library probe
 * custom IOService matching:
 *
 *   static MyIntelGPU *ourInstance = NULL;
 *
 *   MyIntelGPU *MyIntelGPU::probe(IOService *provider, SInt32 *score) {
 *       ...
 *   }
 *
 * standard IOPCIDevice match Info.plist
 * override probe()
 */
