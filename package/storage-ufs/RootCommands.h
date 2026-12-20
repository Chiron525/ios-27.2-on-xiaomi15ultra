// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared production command path. Included inside the root transport namespace.
// The host harness replaces only MMIO, DMA synchronization, clock and lock primitives.
static uint8_t *hostTransferList ()
{
#if defined(BH547_UFS_QUEUED_IO)
  return gHost.list;
#else
  return gHost.virt;
#endif
}

static uint32_t hostOcsWord ()
{
  uint8_t *list = hostTransferList ();
#if defined(BH547_UFS_QUEUED_IO)
  __asm__ volatile ("dsb sy" ::: "memory");
#else
  cacheInvalidate (list, 64);
#endif
  return *reinterpret_cast<volatile uint32_t *> (list + 8);
}

struct HardwareTransferPort {
  enum Stage : uint32_t { Ring = 1, Doorbell, Interrupt, Descriptor, Deadline, Delay };
  uint64_t deadline;
  UfsTransferTiming *timing = nullptr;
  uint32_t delayCount = 0;

  void sample (Stage stage, uint64_t now) {
    uint64_t gap = now - timing->last;
    if (gap > timing->maxGap) {
      timing->maxGap = gap;
      timing->maxStage = stage;
    }
    timing->last = now;
  }
  void sample (Stage stage) {
    if (timing) sample (stage, mach_absolute_time ());
  }
  uint32_t doorbell () {
    uint32_t value = read32 (gHost.hc, 0x58);
    if (timing) {
      sample (Doorbell, mach_absolute_time ());
      if (!timing->first) timing->first = timing->last;
      if (value & 1) {
        if (!timing->latch) timing->latch = timing->last;
      } else if (timing->latch && !timing->clear) {
        timing->clear = timing->last;
      }
    }
    return value;
  }
  uint32_t interrupt () {
    uint32_t value = read32 (gHost.hc, 0x20);
    sample (Interrupt);
    return value;
  }
  uint32_t completedOcs () {
    uint32_t value = hostOcsWord () & 0xff;
    sample (Descriptor);
    return value;
  }
  bool expired () {
    uint64_t now = mach_absolute_time ();
    if (timing) sample (Deadline, now);
    return now >= deadline;
  }
  void delay () {
    if (delayCount < 2000u) {
      ++delayCount;
      uint64_t start = 0, now = 0;
      __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (start));
      do {
        __asm__ volatile ("yield\n\tmrs %0, cntpct_el0" : "=r" (now));
      } while ((now - start) < 20ull);
    } else {
      IODelay (100);
    }
    sample (Delay);
  }
};

static void putBe32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t loadBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

constexpr uint32_t kUfsPrdMax = 256u * 1024u;
constexpr uint32_t kUfsMaxPrds = (kDataMax + kUfsPrdMax - 1) / kUfsPrdMax;
static_assert (kUcdOffset + kPrdtOffset + kUfsMaxPrds * 16 <= kDataOffset);

static uint32_t hostFillPrds (uint8_t *ucd, uint64_t address, uint32_t bytes)
{
  auto *prd = reinterpret_cast<uint32_t *> (ucd + kPrdtOffset);
  uint32_t count = 0;
  while (bytes) {
    const uint32_t length = bytes > kUfsPrdMax ? kUfsPrdMax : bytes;
    prd[0] = static_cast<uint32_t> (address);
    prd[1] = static_cast<uint32_t> (address >> 32);
    prd[2] = 0;
    prd[3] = length - 1;
    prd += 4;
    ++count;
    address += length;
    bytes -= length;
  }
  return count;
}

// Issue the UPIU already placed at gHost.virt + kUcdOffset through request slot 0. `direction` is
// the UTRD data direction (0 none, 1 from host, 2 to host). Direction 1 is reachable only through hostWrite4k, which
// confines it to the persistent store window. Returns the overall command status
// (0 = completed) in *ocs. Timeout/fatal status quarantines the allocation.
static IOReturn hostSubmit (uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint32_t *ocs,
                            bool guardRead = false)
{
  *ocs = 15;
  gRootDiagnostic.finalSample = false;
  if (!timeoutUs || dataBytes > kDataMax || (dataBytes & 3) ||
      (dataBytes ? (direction != 1 && direction != 2) : direction != 0)) return kIOReturnBadArgument;
  if (gHost.poisoned) return kIOReturnNotReady;
#if defined(BH547_TRANSLATED_DMA)
  if (guardRead && (direction != 2 || dataBytes != 4096)) return kIOReturnBadArgument;
  if (xuanyuan_apps_dma_faulted (AppsDmaDevice::Ufs)) {
    gHost.poisoned = true;
    gHost.ready = false;
    return recordTransport (kIOReturnIOError, *ocs);
  }
#else
  if (guardRead) return kIOReturnBadArgument;
#endif
  if (read32 (gHost.hc, 0x58) != 0) {
    gHost.poisoned = true;
    gHost.ready = false;
    return recordTransport (kIOReturnBusy, *ocs);
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    gHost.poisoned = true;
    gHost.ready = false;
    return recordTransport (kIOReturnIOError, *ocs);
  }
  gRootDiagnostic.command++;
  gRootDiagnostic.type = gHost.virt[kUcdOffset];
  gRootDiagnostic.lun = gHost.virt[kUcdOffset + 2];
  gRootDiagnostic.opcode = gHost.virt[kUcdOffset + (gRootDiagnostic.type == 1 ? 16 : 12)];
  gRootDiagnostic.scsi = 0xffff;
  gRootDiagnostic.response = 0;
  gRootDiagnostic.protocol = 0;
  gRootDiagnostic.residual = 0;
  gRootDiagnostic.sense = 0;
  uint8_t *utrd = hostTransferList ();
  uint64_t ucdAddress = gHost.phys + kUcdOffset;
  auto *words = reinterpret_cast<volatile uint32_t *> (utrd);
  for (unsigned index = 0; index < 8; index++) {
    words[index] = 0;
  }
  words[0] = 0x10000000U | (direction << 25);
  words[2] = 0x0fU;
  words[4] = static_cast<uint32_t> (ucdAddress);
  words[5] = static_cast<uint32_t> (ucdAddress >> 32);
  words[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  words[7] = (kPrdtOffset / 4) << 16;
  if (dataBytes) {
    uint64_t dataAddress = gHost.phys + kDataOffset;
#if defined(BH547_TRANSLATED_DMA)
    if (guardRead) dataAddress = AppsDmaGuard;
#endif
    words[7] = ((kPrdtOffset / 4) << 16) | hostFillPrds (gHost.virt + kUcdOffset, dataAddress, dataBytes);
  }
  if (direction == 2 && dataBytes) {
    cacheCivac (gHost.virt, kDataOffset);
    cacheInvalidate (gHost.virt + kDataOffset, dataBytes);
  } else {
    cacheCivac (gHost.virt, kDataOffset + dataBytes);
  }
  HardwareTransferPort port;
  UfsTransferTiming timing;
  const bool trace = gRootDiagnostic.traceReads && gRootDiagnostic.type == 1 &&
      gRootDiagnostic.opcode == 0x28 && gRootDiagnostic.lun == 0;
  const bool hasCnr = gRootDiagnostic.version >= 0x300 && gRootDiagnostic.version != ~0u;
  if (trace) {
    port.timing = &timing;
    timing.timeoutUs = timeoutUs;
    timing.isBefore = read32 (gHost.hc, 0x20);
    if (hasCnr) timing.cnrBefore = read32 (gHost.hc, 0x64);
  }
  hostWrite (0x20, 1);  // Acknowledge completion only; preserve error evidence.
  if (trace) {
    timing.isAfterAck = read32 (gHost.hc, 0x20);
    timing.start = timing.last = mach_absolute_time ();
  }
  clock_interval_to_deadline (timeoutUs, kMicrosecondScale, &port.deadline);
  hostWrite (0x58, 1);
  if (trace) {
    timing.deadline = port.deadline;
    port.sample (HardwareTransferPort::Ring);
  }
  UfsTransferPoll state;
  const bool recheck = gRootDiagnostic.recheckReads && gRootDiagnostic.type == 1 &&
      gRootDiagnostic.opcode == 0x28 && gRootDiagnostic.lun == 0;
  UfsTransferEnd end = pollUfsTransfer (port, state, recheck);
  gRootDiagnostic.finalSample = state.finalSample;
  gRootDiagnostic.polls = state.polls;
  gRootDiagnostic.dbSeen = state.doorbellSeen;
  gRootDiagnostic.isSeen = state.interruptSeen;
  *ocs = state.ocs;
  if (end != UfsTransferEnd::Completed) {
    if (trace) {
      timing.finalDb = read32 (gHost.hc, 0x58);
      timing.finalIs = read32 (gHost.hc, 0x20);
      if (hasCnr) timing.cnrAfter = read32 (gHost.hc, 0x64);
      if (!timing.finalDb) {
        // Observe the original descriptor. The verdict and quarantine do
        // not change even if a completion appears after the deadline.
        const uint8_t *response = gHost.virt + kUcdOffset + kRspOffset;
        cacheInvalidate (response, 64);
        timing.finalOcsWord = hostOcsWord ();
        timing.finalResponse = loadBe32 (response);
      }
      gRootDiagnostic.transfer = timing;
    }
    // No cancel/reset/retry: the controller may still own the buffer, even
    // with DB=0. Keep it allocated and prohibit all subsequent CPU writes.
    gHost.poisoned = true;
    gHost.ready = false;
    return recordTransport (end == UfsTransferEnd::Timeout ? kIOReturnTimeout : kIOReturnIOError, *ocs);
  }
  cacheInvalidate (gHost.virt, kDataOffset + dataBytes);
  gRootDiagnostic.response = loadBe32 (gHost.virt + kUcdOffset + kRspOffset);
  return recordTransport (*ocs == 0 ? kIOReturnSuccess : kIOReturnIOError, *ocs);
}

static bool hostClearUcd (void)
{
  if (gHost.poisoned) return false;
  // Check before touching the command/response area, not just before ringing.
  if (read32 (gHost.hc, 0x58) != 0) {
    gHost.poisoned = true;
    gHost.ready = false;
    recordTransport (kIOReturnBusy, 15);
    return false;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    gHost.poisoned = true;
    gHost.ready = false;
    recordTransport (kIOReturnIOError, 15);
    return false;
  }
  uint32_t *words = reinterpret_cast<uint32_t *> (gHost.virt + kUcdOffset);
  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {
    words[index] = 0;
  }
  return true;
}

static IOReturn hostProtocolError (uint32_t reason)
{
  gRootDiagnostic.protocol = reason;
  gHost.ready = false;
  gHost.poisoned = true;
  return recordTransport (kIOReturnIOError, gRootDiagnostic.ocs);
}

// Validate a completed response before interpreting zero-filled status bytes.
// Protocol codes: 1 type, 2 task tag, 3 LUN, 4 length/EHS, 5 query echo,
// 6 short/overrun transfer, 7 nonzero NOP result.
static IOReturn hostResponseHeader (uint8_t type, uint8_t lun, uint8_t tag)
{
  const uint8_t *rsp = gHost.virt + kUcdOffset + kRspOffset;
  if (rsp[0] != type) return hostProtocolError (1);
  if (rsp[3] != tag) return hostProtocolError (2);
  if (rsp[2] != lun) return hostProtocolError (3);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[8] || length > 512 - 32) return hostProtocolError (4);
  return kIOReturnSuccess;
}

static IOReturn hostNop (void)
{
  if (!hostClearUcd ()) return kIOReturnNotReady;
  gHost.virt[kUcdOffset + 3] = 1;
  uint32_t ocs = 15;
  IOReturn result = hostSubmit (0, 0, 200000, &ocs);
  if (result != kIOReturnSuccess) return result;
  result = hostResponseHeader (0x20, 0, 1);
  if (result != kIOReturnSuccess) return result;
  const uint8_t *rsp = gHost.virt + kUcdOffset + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[6] || rsp[7]) return hostProtocolError (7);
  return kIOReturnSuccess;
}

// Run a SCSI command. direction 0: no data, 1: host -> device from the DMA data area (already filled by the caller), 2: device
// -> host into the DMA data area. Callers other than hostWrite4k never pass direction 1.
static IOReturn hostScsiDir (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction, uint32_t dataBytes,
                             uint32_t timeoutUs, uint32_t *scsiStatus, bool guardRead = false)
{
  *scsiStatus = 0xffff;
  if (!cdb || !cdbLength || cdbLength > 16 || dataBytes > kDataMax || direction > 2 ||
      (dataBytes & 3) || (dataBytes ? !direction : direction)) return kIOReturnBadArgument;
  if (guardRead && (lun != 0 || cdbLength != 10 || cdb[0] != 0x28 || loadBe32 (cdb + 2) || cdb[7] || cdb[8] != 1))
    return kIOReturnBadArgument;
  if (!hostClearUcd ()) return kIOReturnNotReady;
  uint8_t *ucd = gHost.virt + kUcdOffset;
  ucd[0] = 0x01;                      // COMMAND UPIU
  ucd[1] = direction == 2 ? 0x40 : direction == 1 ? 0x20 : 0x00;   // R: data in, W: data out
  ucd[2] = lun;
  putBe32 (ucd + 12, dataBytes);
  for (unsigned index = 0; index < cdbLength; index++) {
    ucd[16 + index] = cdb[index];
  }
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (direction ? direction : 0U, dataBytes, timeoutUs, &ocs, guardRead);
  if (status != kIOReturnSuccess) return status;
  status = hostResponseHeader (0x21, lun, 0);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  *scsiStatus = (uint32_t (rsp[6]) << 8) | rsp[7];
  gRootDiagnostic.scsi = *scsiStatus;
  gRootDiagnostic.residual = loadBe32 (rsp + 12);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return hostProtocolError (4);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71))
      gRootDiagnostic.sense = (uint32_t (sense[2] & 15) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73))
      gRootDiagnostic.sense = (uint32_t (sense[1] & 15) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
  }
  if (!*scsiStatus && ((rsp[1] & 0x60) || gRootDiagnostic.residual)) return hostProtocolError (6);
  IOReturn result = *scsiStatus == 0 ? kIOReturnSuccess : kIOReturnNotReady;
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  return result;
}

// The original read-only entry point: data, when present, always flows device -> host.
static IOReturn hostScsi (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t dataBytes,
                          uint32_t timeoutUs, uint32_t *scsiStatus)
{
  if (dataBytes && !toHost) { *scsiStatus = 0xffff; return kIOReturnBadArgument; }
  return hostScsiDir (lun, cdb, cdbLength, dataBytes ? 2U : 0U, dataBytes, timeoutUs, scsiStatus);
}

// Query a value, or start the device initialization handshake after RESET_N.
static IOReturn hostQueryRequest (uint8_t opcode, uint8_t idn, uint32_t *value)
{
  const bool setDeviceInit = opcode == 6 && idn == 1 && !value;
  if (!setDeviceInit && (!value || (opcode != 3 && opcode != 5))) return kIOReturnBadArgument;
  if (!hostClearUcd ()) return kIOReturnNotReady;
  uint8_t *ucd = gHost.virt + kUcdOffset;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = setDeviceInit ? 0x81 : 0x01; // Standard write or read request.
  ucd[12] = opcode;
  ucd[13] = idn;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (0, 0, 200000, &ocs);
  if (status != kIOReturnSuccess) {
    return status;
  }
  status = hostResponseHeader (0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] || rsp[15]) return hostProtocolError (5);
  if (rsp[6] != 0) {
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnError);
    return kIOReturnError;
  }
  if (value) *value = loadBe32 (rsp + 20);
  return kIOReturnSuccess;
}

static IOReturn hostQueryRead (uint8_t opcode, uint8_t idn, uint32_t *value)
{
  if (!value) return kIOReturnBadArgument;
  return hostQueryRequest (opcode, idn, value);
}

#if defined(BH547_UFS_QUEUED_IO)
#include "UfsQueuedReads.h"
#else
static void hostLockExclusive () { IOLockLock (gHost.lock); }
static void hostUnlockExclusive () { IOLockUnlock (gHost.lock); }
#endif

// Read `blocks` (<= kDataMax / 4096) 4096-byte blocks of LUN `lun` starting at `lba` into dst.
static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!dst || !blocks || blocks > kDataMax / 4096 || lba > 0xffffffffULL - (blocks - 1)) {
    return kIOReturnBadArgument;
  }
#if defined(BH547_UFS_QUEUED_IO)
  if (!gHost.lock) return kIOReturnNotReady;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    const IOReturn result = hostReadQueued (lun, lba, blocks, dst);
    if (result != kIOReturnBusy) return result;
    IOSleep (1);
  }
  return kIOReturnBusy;
#else
  if (!gHost.ready) return kIOReturnBadArgument;
  IOLockLock (gHost.lock);
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status = hostScsi (lun, cdb, 10, true, blocks * 4096U, 1000000, &scsi);
  if (status == kIOReturnSuccess) {
    memcpy (dst, gHost.virt + kDataOffset, blocks * 4096U);
  }
  IOLockUnlock (gHost.lock);
  return status;
#endif
}

// ---- Persistent store and log windows ------------------------------------------------------------------------------
// Each WRITE(10) must fit one opened storage or diagnostic extent.
static bool gStoreOpen = false, gLogOpen = false;
static uint64_t gStoreFirst = 0, gStoreBlocks = 0, gLogFirst = 0, gLogBlocks = 0;
static uint64_t gStoreSecond = 0, gStoreSecondBlocks = 0;

static bool hostRangeValid (uint64_t first, uint64_t count)
{
  return count && first <= UINT32_MAX && count <= UINT32_MAX - first;
}

static bool hostRangeOverlap (uint64_t first, uint64_t count, uint64_t other, uint64_t otherCount)
{
  return count && otherCount && first < other + otherCount && other < first + count;
}

static bool hostLogOpen (uint64_t first, uint64_t blocks)
{
  if (gLogOpen || !hostRangeValid (first, blocks)) return false;
  if (gStoreOpen && (hostRangeOverlap (first, blocks, gStoreFirst, gStoreBlocks) ||
                     hostRangeOverlap (first, blocks, gStoreSecond, gStoreSecondBlocks))) return false;
  gLogFirst = first;
  gLogBlocks = blocks;
  gLogOpen = true;
  return true;
}

static bool hostRangeContains (uint64_t first, uint64_t count, uint64_t lba, uint32_t blocks)
{
  return blocks && lba >= first && lba - first < count && blocks <= count - (lba - first);
}

static bool hostInWindow (uint64_t lba, uint32_t blocks)
{
  if (gStoreOpen && (hostRangeContains (gStoreFirst, gStoreBlocks, lba, blocks) ||
                     hostRangeContains (gStoreSecond, gStoreSecondBlocks, lba, blocks))) return true;
  return gLogOpen && hostRangeContains (gLogFirst, gLogBlocks, lba, blocks);
}

static bool hostStoreOpen (uint64_t first, uint64_t blocks, uint64_t second = 0, uint64_t secondBlocks = 0)
{
  if (gStoreOpen || !hostRangeValid (first, blocks) ||
      (secondBlocks && (!hostRangeValid (second, secondBlocks) || first + blocks > second))) return false;
  if (gLogOpen && (hostRangeOverlap (first, blocks, gLogFirst, gLogBlocks) ||
                   hostRangeOverlap (second, secondBlocks, gLogFirst, gLogBlocks))) return false;
  gStoreFirst = first;
  gStoreBlocks = blocks;
  gStoreSecond = second;
  gStoreSecondBlocks = secondBlocks;
  gStoreOpen = true;
  return true;
}

static uint64_t gLun5WriteAttempts;

extern "C" uint64_t xuanyuan_efs_lun5_write_count(void)
{
  return __atomic_load_n(&gLun5WriteAttempts, __ATOMIC_RELAXED);
}

// WRITE(10) of `blocks` 4096-byte blocks from src to lba on LUN 0; the range must lie inside one open window.
static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false)
{
  if (lun == 5) __atomic_fetch_add(&gLun5WriteAttempts, uint64_t(1), __ATOMIC_RELAXED);
  if (!gHost.lock || !src || !blocks || blocks > kDataDefault / 4096 || lun != 0 || !hostInWindow (lba, blocks)) {
    return kIOReturnBadArgument;
  }
  hostLockExclusive ();
  if (!gHost.ready || gHost.poisoned) {
    hostUnlockExclusive ();
    return kIOReturnNotReady;
  }
  gRootDiagnostic.lba = lba;
  memcpy (gHost.virt + kDataOffset, src, blocks * 4096U);
  uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status = hostScsiDir (0, cdb, 10, 1, blocks * 4096U, 2000000, &scsi);
  hostUnlockExclusive ();
  return status;
}

// SYNCHRONIZE CACHE(10) for the whole LUN: everything written so far is on the medium when this returns.
static IOReturn hostSyncCache (void)
{
  if (!gHost.lock || (!gStoreOpen && !gLogOpen)) return kIOReturnNotReady;
  hostLockExclusive ();
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status = gHost.ready ? hostScsiDir (0, cdb, 10, 0, 0, 10000000, &scsi) : kIOReturnNotReady;
  hostUnlockExclusive ();
  return status;
}

