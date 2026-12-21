// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// The separately mapped request list is write combined. Cached command and
// data pages belong to exactly one request slot until completion.
static_assert (UfsReadSlots < 32);
static_assert (kPrdtOffset + kUfsMaxPrds * 16 <= 4096);
constexpr uint32_t kUfsReadMask = (1u << UfsReadSlots) - 1;
constexpr uint32_t kUfsReadGateClosed = 1u << 31;
constexpr uint64_t kUfsReadFailed = 1ull << 32;
static uint64_t gUfsReadState;
static unsigned gUfsReaderWaiters;
static char gUfsWriterEvent;
static unsigned gUfsQueuePeak;

extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask (uint32_t, bool);
constexpr unsigned kUfsIrq = 265 + 32;
constexpr uint32_t kUfsTransferComplete = 1u;
constexpr uint32_t kUtrdInterrupt = 1u << 24;
constexpr unsigned kUfsIrqAggregation = 0x4c;
constexpr uint32_t kUfsAggregateEnable = 1u << 31;
constexpr uint32_t kUfsAggregateConfigWrite = 1u << 24;
constexpr uint32_t kUfsAggregateReset = 1u << 16;
static bool gUfsInterruptEnabled;
static bool gUfsAggregateEnabled;
static uint32_t gUfsSleepingReads;
static uint32_t gUfsSleepingBatches;
static uint32_t gUfsInterruptCount;
static uint8_t gUfsReadEvent[32];
static uint64_t gUfsSpinTicks;
static uint64_t gUfsSmallSpinTicks;
static uint64_t gUfsPollInterval;
static uint64_t gUfsWideBatchSpinTicks;
static bool gUfsCoherentReadData;
static uint32_t gUfsBatchReadBlocks = kDataMax / 4096;
constexpr uint32_t kUfsCoherencyBlocks = 64;

static void hostInitializeQueuedDescriptors ()
{
  // Until UTRLRSR starts, the entire list belongs to the CPU. These
  // addresses and offsets are stable for the lifetime of the DMA aperture.
  for (unsigned index = 0; index < UfsReadSlots; ++index) {
    const unsigned tag = index + 1;
    const unsigned offset = ufsReadCommandOffset (index);
    const uint64_t command = gHost.phys + offset;
    auto *utrd = reinterpret_cast<volatile uint32_t *> (hostTransferList () + tag * 32);
    utrd[4] = static_cast<uint32_t> (command);
    utrd[5] = static_cast<uint32_t> (command >> 32);
    utrd[6] = ((kRspOffset / 4) << 16) | (512 / 4);
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void hostQueuedInterrupt (void *)
{
  if (!(read32 (gHost.hc, 0x20) & kUfsTransferComplete)) return;
  write32 (gHost.hc, 0x20, kUfsTransferComplete);
  if (gUfsAggregateEnabled) write32 (gHost.hc, kUfsIrqAggregation, kUfsAggregateEnable | kUfsAggregateReset);
  __asm__ volatile ("dsb sy" ::: "memory");
  __atomic_fetch_add (&gUfsInterruptCount, 1, __ATOMIC_RELAXED);
  const uint32_t sleeping = __atomic_load_n (&gUfsSleepingReads, __ATOMIC_ACQUIRE);
  const uint32_t batches = __atomic_load_n (&gUfsSleepingBatches, __ATOMIC_ACQUIRE);
  if (!(sleeping | batches)) return;
  const uint32_t complete = ~read32 (gHost.hc, 0x58);
  if (batches & complete) thread_wakeup (reinterpret_cast<event_t> (&gUfsSleepingBatches));
  uint32_t done = sleeping & complete;
  while (done) {
    const unsigned tag = static_cast<unsigned> (__builtin_ctz (done));
    done &= done - 1;
    thread_wakeup (reinterpret_cast<event_t> (&gUfsReadEvent[tag]));
  }
}

static void hostEnableQueuedInterrupt ()
{
  unsigned enabled = 1;
  PE_parse_boot_argn ("xui", &enabled, sizeof (enabled));
  clock_interval_to_absolutetime_interval (80, kMicrosecondScale, &gUfsSpinTicks);
  unsigned smallSpin = 0;
  PE_parse_boot_argn ("xus", &smallSpin, sizeof (smallSpin));
  if (smallSpin > 400) smallSpin = 0;
  clock_interval_to_absolutetime_interval (smallSpin, kMicrosecondScale, &gUfsSmallSpinTicks);
  clock_interval_to_absolutetime_interval (1, kMicrosecondScale, &gUfsPollInterval);
#if defined(BH547_UFS_INTERRUPT_WIDE)
  constexpr unsigned wideSpin = 0;
#else
  constexpr unsigned wideSpin = 300;
#endif
  clock_interval_to_absolutetime_interval (wideSpin, kMicrosecondScale, &gUfsWideBatchSpinTicks);
  unsigned batchKiB = 1024;
  PE_parse_boot_argn ("xuk", &batchKiB, sizeof (batchKiB));
  if (batchKiB == 256 || batchKiB == 512 || batchKiB == 1024)
    gUfsBatchReadBlocks = batchKiB / 4;
  if (!enabled || gUfsInterruptEnabled ||
      armcpu_spi_attach (kUfsIrq, false, hostQueuedInterrupt, nullptr, nullptr, nullptr) != kIOReturnSuccess)
    return;
  hostWrite (0x20, kUfsTransferComplete);
  constexpr uint32_t parameters = (4u << 8) | 1u;
  hostWrite (kUfsIrqAggregation, kUfsAggregateEnable | kUfsAggregateConfigWrite | parameters);
  gUfsAggregateEnabled = (read32 (gHost.hc, kUfsIrqAggregation) & (kUfsAggregateEnable | 0x1fffu)) ==
                         (kUfsAggregateEnable | parameters);
  if (!gUfsAggregateEnabled) hostWrite (kUfsIrqAggregation, 0);
  hostWrite (0x24, kUfsTransferComplete);
  gUfsInterruptEnabled = armcpu_spi_mask (kUfsIrq, false) == kIOReturnSuccess;
  if (!gUfsInterruptEnabled) {
    hostWrite (0x24, 0);
    hostWrite (kUfsIrqAggregation, 0);
    gUfsAggregateEnabled = false;
  }
  kprintf ("XGPU UFSQUEUE completion_irq=%u intid=%u aggregation=%u small_spin_us=%u batch_kib=%u wide_spin_us=%u\n",
           gUfsInterruptEnabled, kUfsIrq, gUfsAggregateEnabled, smallSpin, gUfsBatchReadBlocks * 4, wideSpin);
#if defined(BH547_UFS_INTERRUPT_WIDE)
  kprintf ("XGPU UFSQUEUE wide_irq_wait=%u\n", gUfsInterruptEnabled);
#endif
#if defined(BH547_UFS_ROTATE_FRAGMENTS)
  kprintf ("XGPU UFSQUEUE rotate_fragments=1\n");
#endif
#if defined(BH547_UFS_GROUP_FRAGMENTS)
  kprintf ("XGPU UFSQUEUE group_fragments=1\n");
#endif
#if defined(BH547_UFS_ALIGNED_BUFFERS)
  kprintf ("XGPU UFSQUEUE data_alignment=%u first_iova=%llx slots=%u\n",
           UfsQueuedDataAlignment, gHost.phys + ufsReadDataOffset (0), UfsReadSlots);
#endif
}

static bool hostCanQueueRead (uint64_t state)
{
  return !(state & kUfsReadGateClosed) && (state & kUfsReadMask) != kUfsReadMask;
}

// Writers hold the ordinary command lock. Closing the gate drains all
// reserved reads, even those that still have to ring their doorbells.
static void hostLockExclusive ()
{
  IOLockLock (gHost.lock);
  __atomic_fetch_or (&gUfsReadState, kUfsReadGateClosed, __ATOMIC_ACQ_REL);
  const auto event = reinterpret_cast<event_t> (&gUfsWriterEvent);
  for (;;) {
    uint64_t state = __atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE);
    if (!(state & kUfsReadMask)) {
      if (state & kUfsReadFailed) {
        gHost.poisoned = true;
        gHost.ready = false;
      }
      return;
    }
    if (assert_wait_timeout (event, THREAD_UNINT, 50, NSEC_PER_MSEC) == THREAD_WAITING) {
      state = __atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE);
      if (!(state & kUfsReadMask)) clear_wait (current_thread (), THREAD_AWAKENED);
      else thread_block (THREAD_CONTINUE_NULL);
    }
  }
}

static void hostUnlockExclusive ()
{
  if (gHost.poisoned) __atomic_fetch_or (&gUfsReadState, kUfsReadFailed, __ATOMIC_RELEASE);
  __atomic_fetch_and (&gUfsReadState, ~uint64_t (kUfsReadGateClosed), __ATOMIC_RELEASE);
  if (__atomic_load_n (&gUfsReaderWaiters, __ATOMIC_ACQUIRE))
    thread_wakeup (reinterpret_cast<event_t> (&gUfsReaderWaiters));
  IOLockUnlock (gHost.lock);
}

static bool hostTryPanicReadGate ()
{
  uint64_t idle = 0;
  return __atomic_compare_exchange_n (&gUfsReadState, &idle, kUfsReadGateClosed, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static unsigned hostTryReserveReadSlot (uint64_t &state)
{
  state = __atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE);
  while (!(state & kUfsReadFailed) && hostCanQueueRead (state)) {
    const unsigned slot = static_cast<unsigned> (__builtin_ctz (kUfsReadMask & ~static_cast<uint32_t> (state)));
    if (__atomic_compare_exchange_n (&gUfsReadState, &state, state | (1u << slot), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return slot;
  }
  return UfsReadSlots;
}

static unsigned hostReserveReadSlot ()
{
  const auto event = reinterpret_cast<event_t> (&gUfsReaderWaiters);
  for (;;) {
    uint64_t state;
    const unsigned slot = hostTryReserveReadSlot (state);
    if (slot < UfsReadSlots) return slot;
    if (state & kUfsReadFailed) return UfsReadSlots;
    __atomic_fetch_add (&gUfsReaderWaiters, 1, __ATOMIC_ACQ_REL);
    if (assert_wait_timeout (event, THREAD_UNINT, 50, NSEC_PER_MSEC) == THREAD_WAITING) {
      state = __atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE);
      if ((state & kUfsReadFailed) || hostCanQueueRead (state)) clear_wait (current_thread (), THREAD_AWAKENED);
      else thread_block (THREAD_CONTINUE_NULL);
    }
    __atomic_fetch_sub (&gUfsReaderWaiters, 1, __ATOMIC_ACQ_REL);
  }
}

static IOReturn hostRetireReadSlot (unsigned slot, uint64_t lba, IOReturn status)
{
  countUfsIoError (status);
  if (status == kIOReturnIOError || status == kIOReturnTimeout) {
    const uint64_t previous = __atomic_fetch_or (&gUfsReadState, kUfsReadFailed, __ATOMIC_ACQ_REL);
    if (!(previous & kUfsReadFailed)) kprintf ("XGPU UFSQUEUE fault=%x slot=%u lba=%llu\n", status, slot + 1, lba);
  }
  const uint64_t retired = uint64_t (1) << slot;
  const uint64_t previous = __atomic_fetch_and (&gUfsReadState, ~retired, __ATOMIC_ACQ_REL);
  if ((previous & kUfsReadGateClosed) && !(previous & (kUfsReadMask & ~retired)))
    thread_wakeup (reinterpret_cast<event_t> (&gUfsWriterEvent));
  if (__atomic_load_n (&gUfsReaderWaiters, __ATOMIC_ACQUIRE)) {
    const auto event = reinterpret_cast<event_t> (&gUfsReaderWaiters);
    if (previous & kUfsReadFailed) thread_wakeup (event);
    else if (!(previous & kUfsReadGateClosed)) thread_wakeup_one (event);
  }
  return status;
}

static IOReturn hostPollQueuedRead (unsigned tag, uint64_t spinTicks, uint64_t started, uint64_t deadline)
{
  const uint32_t bit = 1u << tag;
  const event_t event = reinterpret_cast<event_t> (&gUfsReadEvent[tag]);
  for (;;) {
    const uint32_t pending = read32 (gHost.hc, 0x58);
    if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) return kIOReturnIOError;
    if (!(pending & bit)) return kIOReturnSuccess;
    const uint64_t now = mach_absolute_time ();
    if (now >= deadline) return kIOReturnTimeout;
    if (now - started < spinTicks) {
      // Pace register reads without adding a timer wakeup to each short I/O.
      // The deadline and interrupt fallback still bound the polling.
      do {
        __asm__ volatile ("yield");
      } while (mach_absolute_time () - now < gUfsPollInterval);
      continue;
    }
    if (!gUfsInterruptEnabled) {
      IODelay (25);
      continue;
    }
    __atomic_fetch_or (&gUfsSleepingReads, bit, __ATOMIC_RELEASE);
    if (assert_wait_timeout (event, THREAD_UNINT, 1000, NSEC_PER_USEC) == THREAD_WAITING) {
      // The completed doorbell is authoritative, including a completion that
      // arrived before the thread armed its event. The timer bounds IRQ loss.
      if (!(read32 (gHost.hc, 0x58) & bit)) clear_wait (current_thread (), THREAD_AWAKENED);
      else thread_block (THREAD_CONTINUE_NULL);
    }
    __atomic_fetch_and (&gUfsSleepingReads, ~bit, __ATOMIC_RELEASE);
  }
}

struct UfsCoherencySample {
  const uint8_t *before, *after;
  unsigned cpus, verified;
};

struct UfsCachedLines {
  const volatile uint8_t *data;
  const uint8_t *expected;
  unsigned bytes, matches;
};

static void hostCheckCachedLines (void *context)
{
  auto &sample = *static_cast<UfsCachedLines *> (context);
  for (unsigned offset = 0; offset < sample.bytes; offset += 64) {
    if (sample.data[offset] != sample.expected[offset]) return;
  }
  __atomic_fetch_add (&sample.matches, 1, __ATOMIC_RELEASE);
}

static unsigned hostCompareCachedLines (const uint8_t *data, const uint8_t *reference, unsigned bytes)
{
  UfsCachedLines sample = {data, reference, bytes, 0};
  const unsigned active = cpu_broadcast_xcall_simple (TRUE, hostCheckCachedLines, &sample);
  const unsigned matches = __atomic_load_n (&sample.matches, __ATOMIC_ACQUIRE);
  return matches <= active ? matches : 0;
}

struct UfsReadRequest {
  uint64_t lba;
  void *destination;
  uint32_t blocks;
  uint8_t lun;
};

#if defined(BH547_UFS_DIRECT_IO)
static_assert (UfsDirectSlots == 32);
static uint32_t gUfsPinnedBuffers;

static uint8_t *hostAcquireDirectReadBuffer ()
{
  if (!gUfsCoherentReadData || (__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadFailed)) return nullptr;
  uint32_t owned = __atomic_load_n (&gUfsPinnedBuffers, __ATOMIC_ACQUIRE);
  while (owned != UINT32_MAX) {
    const unsigned index = static_cast<unsigned> (__builtin_ctz (~owned));
    if (__atomic_compare_exchange_n (&gUfsPinnedBuffers, &owned, owned | (1u << index), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return gHost.virt + UfsQueuedBytes + index * kDataMax;
  }
  return nullptr;
}

static bool hostReleaseDirectReadBuffer (void *buffer)
{
  if (!gHost.virt) return false;
  const uintptr_t address = reinterpret_cast<uintptr_t> (buffer);
  const uintptr_t base = reinterpret_cast<uintptr_t> (gHost.virt) + UfsQueuedBytes;
  if (address < base || address - base >= UfsDmaBytes - UfsQueuedBytes || (address - base) % kDataMax) return false;
  // A failed transfer can still own the DMA pages. Keep them pinned until
  // reboot rather than making that buffer available to another consumer.
  if (!(__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadFailed))
    __atomic_fetch_and (&gUfsPinnedBuffers, ~(1u << ((address - base) / kDataMax)), __ATOMIC_RELEASE);
  return true;
}

static uint64_t hostDirectReadAddress (const UfsReadRequest &request)
{
  if (!gUfsCoherentReadData) return 0;
  const uintptr_t address = reinterpret_cast<uintptr_t> (request.destination);
  const uintptr_t base = reinterpret_cast<uintptr_t> (gHost.virt) + UfsQueuedBytes;
  if ((address & 4095) || address < base || address - base >= UfsDmaBytes - UfsQueuedBytes) return 0;
  const uintptr_t offset = address - base;
  const unsigned index = static_cast<unsigned> (offset / kDataMax);
  const uint32_t bytes = request.blocks * 4096u;
  if (bytes > kDataMax - offset % kDataMax ||
      !(__atomic_load_n (&gUfsPinnedBuffers, __ATOMIC_ACQUIRE) & (1u << index))) return 0;
  return gHost.phys + UfsQueuedBytes + offset;
}
#endif

static IOReturn hostPrepareQueuedRead (unsigned index, const UfsReadRequest &request, bool aggregate,
                                      UfsCoherencySample *probe = nullptr)
{
  if (!gHost.ready || gHost.poisoned || (__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadFailed))
    return kIOReturnNotReady;
  const uint32_t bytes = request.blocks * 4096u;
  const unsigned tag = index + 1;
  const uint32_t bit = 1u << tag;
  if ((read32 (gHost.hc, 0x58) & (bit | 1u)) || (read32 (gHost.hc, 0x20) & kUfsFatalStatus) ||
      xuanyuan_apps_dma_faulted (AppsDmaDevice::Ufs)) return kIOReturnIOError;
  const unsigned dataOffset = ufsReadDataOffset (index);
  uint8_t *ucd = gHost.virt + ufsReadCommandOffset (index);
  if (probe) {
    // Prime every running core with the previous payload before DMA.
    probe->verified = hostCompareCachedLines (gHost.virt + dataOffset, probe->before, bytes);
    if (probe->verified != probe->cpus) return kIOReturnNotReady;
  }
  auto *utrd = reinterpret_cast<volatile uint32_t *> (hostTransferList () + tag * 32);
  // READ(10) is the only command format for these slots. Only the first
  // response line is interpreted. Clear it to reject a missing response.
  bzero (ucd + kRspOffset, 64);
  ucd[0] = 0x01;
  ucd[1] = 0x40;
  ucd[2] = request.lun;
  ucd[3] = static_cast<uint8_t> (tag);
  putBe32 (ucd + 12, bytes);
  ucd[16] = 0x28;
  putBe32 (ucd + 18, static_cast<uint32_t> (request.lba));
  ucd[23] = static_cast<uint8_t> (request.blocks >> 8);
  ucd[24] = static_cast<uint8_t> (request.blocks);
  utrd[2] = 0x0f;
  uint64_t dataAddress = gHost.phys + dataOffset;
#if defined(BH547_UFS_DIRECT_IO)
  if (const uint64_t direct = hostDirectReadAddress (request)) dataAddress = direct;
#endif
  const uint32_t prds = hostFillPrds (ucd, dataAddress, bytes);
  utrd[7] = ((kPrdtOffset / 4) << 16) | prds;
  cacheCivacLines (ucd, 64);
  cacheCivacLines (ucd + kRspOffset, 64);
  cacheCivacLines (ucd + kPrdtOffset, prds * 16);
  utrd[0] = 0x14000000 | (gUfsInterruptEnabled && !aggregate ? kUtrdInterrupt : 0);
  return kIOReturnSuccess;
}

static void hostRingQueuedReads (uint32_t bits)
{
  hostWrite (0x58, bits);
  unsigned peak = __atomic_load_n (&gUfsQueuePeak, __ATOMIC_RELAXED);
  if (peak < UfsReadSlots) {
    const unsigned active = static_cast<unsigned> (__builtin_popcount (read32 (gHost.hc, 0x58)));
    while (active > peak && !__atomic_compare_exchange_n (&gUfsQueuePeak, &peak, active, false,
                                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
  }
}

static IOReturn hostConsumeQueuedRead (unsigned index, const UfsReadRequest &request, UfsCoherencySample *probe = nullptr)
{
  const unsigned tag = index + 1;
  const uint8_t *ucd = gHost.virt + ufsReadCommandOffset (index);
  const auto *utrd = reinterpret_cast<const volatile uint32_t *> (hostTransferList () + tag * 32);
  const uint8_t *rsp = ucd + kRspOffset;
  const uint8_t *data = gHost.virt + ufsReadDataOffset (index);
  const uint32_t bytes = request.blocks * 4096u;
  cacheInvalidate (rsp, 64);
  if ((utrd[2] & 0xff) || rsp[0] != 0x21 || rsp[2] != request.lun || rsp[3] != tag ||
      rsp[8] || (unsigned (rsp[10]) * 256 + rsp[11]) > 480 ||
      ((!rsp[6] && !rsp[7]) && ((rsp[1] & 0x60) || loadBe32 (rsp + 12))) ||
      xuanyuan_apps_dma_faulted (AppsDmaDevice::Ufs)) return kIOReturnIOError;
  if (rsp[6] || rsp[7])
    return (!rsp[6] && (rsp[7] == 0x08 || rsp[7] == 0x28)) ? kIOReturnBusy : kIOReturnNotReady;
#if defined(BH547_UFS_DIRECT_IO)
  if (hostDirectReadAddress (request)) return kIOReturnSuccess;
#endif
  if (probe && (probe->verified = hostCompareCachedLines (data, probe->after, bytes)) != probe->cpus)
    return kIOReturnNotReady;
  // The CPU only reads the slot's data pages after bring-up cleans them.
  // Invalidate on receive unless every core verified the coherent mapping.
  if (!gUfsCoherentReadData && !probe) cacheInvalidate (data, bytes);
  memcpy (request.destination, data, bytes);
  return kIOReturnSuccess;
}

static IOReturn hostReadQueued (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst,
                               UfsCoherencySample *probe = nullptr)
{
  const unsigned index = hostReserveReadSlot ();
  if (index == UfsReadSlots) return kIOReturnNotReady;
  const unsigned tag = index + 1;
  const uint64_t state = __atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE);
  const bool aggregate = gUfsAggregateEnabled && blocks <= 4 &&
                         __builtin_popcount (static_cast<uint32_t> (state) & kUfsReadMask) > 8;
  const UfsReadRequest request = {lba, dst, blocks, lun};
  IOReturn status = hostPrepareQueuedRead (index, request, aggregate, probe);
  if (status != kIOReturnSuccess) return hostRetireReadSlot (index, lba, status);
  if (__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadFailed)
    return hostRetireReadSlot (index, lba, kIOReturnNotReady);
  const uint64_t started = mach_absolute_time ();
  uint64_t deadline;
  clock_interval_to_deadline (1, kSecondScale, &deadline);
  const uint32_t pending = read32 (gHost.hc, 0x58);
  hostRingQueuedReads (1u << tag);
  uint64_t spinTicks = !pending || !gUfsInterruptEnabled ? gUfsSpinTicks : 0;
  if (blocks <= 4 && gUfsSmallSpinTicks > spinTicks) spinTicks = gUfsSmallSpinTicks;
  status = hostPollQueuedRead (tag, spinTicks, started, deadline);
  if (status == kIOReturnSuccess) status = hostConsumeQueuedRead (index, request, probe);
  return hostRetireReadSlot (index, lba, status);
}

static IOReturn hostWaitQueuedBatch (uint32_t active, uint64_t spinTicks, uint64_t deadline, uint32_t &done)
{
  const uint64_t started = mach_absolute_time ();
  const auto event = reinterpret_cast<event_t> (&gUfsSleepingBatches);
  for (;;) {
    done = active & ~read32 (gHost.hc, 0x58);
    if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) return kIOReturnIOError;
    const uint64_t now = mach_absolute_time ();
    if (done == active || (done && now < deadline)) return kIOReturnSuccess;
    if (now >= deadline) return kIOReturnTimeout;
    if (now - started < spinTicks) {
      do {
        __asm__ volatile ("yield");
      } while (mach_absolute_time () - now < gUfsPollInterval);
      continue;
    }
    if (!gUfsInterruptEnabled) {
      IODelay (25);
      continue;
    }
    __atomic_fetch_or (&gUfsSleepingBatches, active, __ATOMIC_RELEASE);
    if (assert_wait_timeout (event, THREAD_UNINT, 1000, NSEC_PER_USEC) == THREAD_WAITING) {
      if (active & ~read32 (gHost.hc, 0x58)) clear_wait (current_thread (), THREAD_AWAKENED);
      else thread_block (THREAD_CONTINUE_NULL);
    }
    __atomic_fetch_and (&gUfsSleepingBatches, ~active, __ATOMIC_RELEASE);
  }
}

// Each stream owns one logical request. Its commands can overlap, but the
// stream advances only after all of its commands have completed successfully.
template <typename Source>
static IOReturn hostRunQueuedReads (Source &source, unsigned streams, unsigned slotLimit = UfsReadSlots,
                                   uint32_t commandBlocks = kDataMax / 4096)
{
  if (!streams || streams > 32 || !slotLimit || slotLimit > UfsReadSlots ||
      !commandBlocks || commandBlocks > kDataMax / 4096 || !gHost.lock)
    return kIOReturnBadArgument;
  struct PendingRead {
    UfsReadRequest request;
    uint64_t deadline;
    unsigned stream;
  };
  struct Stream {
    UfsReadRequest unsent;
    unsigned pending;
    unsigned commands;
    bool failed;
  };
#if defined(BH547_UFS_GROUP_FRAGMENTS)
  constexpr bool groupFragments = true;
#else
  constexpr bool groupFragments = false;
#endif
  PendingRead reads[UfsReadSlots];
  Stream work[32] = {};
  uint32_t nextRequests = UINT32_MAX >> (32 - streams);
  uint32_t waiting = 0, available = 0;
  uint32_t active = 0, wide = 0;
  unsigned nextStream = 0, nextGroup = 0, groupedCommands = 0;
  IOReturn result = kIOReturnSuccess;
  while (nextRequests || waiting || available || active) {
    for (; nextRequests && result == kIOReturnSuccess; nextRequests &= nextRequests - 1) {
      const unsigned stream = static_cast<unsigned> (__builtin_ctz (nextRequests));
      auto &entry = work[stream];
      auto &request = entry.unsent;
      if (!source.next (stream, request)) continue;
      if (!request.destination || !request.blocks || request.blocks > kDataMax / 4096 ||
          request.lba > UINT32_MAX - (request.blocks - 1)) {
        result = kIOReturnBadArgument;
        break;
      }
      entry.commands = 1 + (request.blocks - 1) / commandBlocks;
      waiting |= 1u << stream;
    }
    uint32_t prepared = 0;
    unsigned freeSlots = slotLimit - static_cast<unsigned> (__builtin_popcount (active));
    while (freeSlots && result == kIOReturnSuccess) {
      // Keep logical requests queued for each stream. For split reads, admit
      // only enough groups to fill the hardware list with their fragments.
      // The last group may need one or more slots from the next completion.
      while (waiting && (!groupFragments || groupedCommands < slotLimit)) {
        const uint32_t following = waiting & (UINT32_MAX << nextGroup);
        const unsigned stream = static_cast<unsigned> (__builtin_ctz (following ? following : waiting));
        const uint32_t bit = 1u << stream;
        waiting &= ~bit;
        available |= bit;
        groupedCommands += work[stream].commands;
        nextGroup = (stream + 1) & 31u;
      }
      if (!available) break;
      const uint32_t following = available & (UINT32_MAX << nextStream);
      const unsigned stream = static_cast<unsigned> (__builtin_ctz (following ? following : available));
      uint64_t state;
      unsigned index = hostTryReserveReadSlot (state);
      if (index == UfsReadSlots && !(active | prepared)) index = hostReserveReadSlot ();
      if (index == UfsReadSlots) {
        if (!(active | prepared)) result = kIOReturnNotReady;
        break;
      }
      auto &read = reads[index];
      read.stream = stream;
      auto &entry = work[stream];
      auto &unsent = entry.unsent;
      read.request = unsent;
      auto &request = read.request;
      if (request.blocks > commandBlocks) request.blocks = commandBlocks;
      const bool wideRead = request.blocks >= (512 * 1024) / 4096;
      result = hostPrepareQueuedRead (index, request, gUfsAggregateEnabled && !wideRead);
      if (result != kIOReturnSuccess) {
        hostRetireReadSlot (index, request.lba, result);
        break;
      }
      ++entry.pending;
      unsent.blocks -= request.blocks;
      nextStream = (stream + 1) & 31u;
      if (unsent.blocks) {
        unsent.lba += request.blocks;
        unsent.destination = static_cast<uint8_t *> (unsent.destination) + request.blocks * 4096;
#if !defined(BH547_UFS_ROTATE_FRAGMENTS)
        nextStream = stream;
#endif
      } else {
        available &= ~(1u << stream);
      }
      prepared |= 1u << (index + 1);
      --freeSlots;
      if (wideRead) wide |= 1u << (index + 1);
    }
    if (prepared) {
      if (result == kIOReturnSuccess && (__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadFailed))
        result = kIOReturnNotReady;
      if (result == kIOReturnSuccess) {
        uint64_t deadline;
        clock_interval_to_deadline (1, kSecondScale, &deadline);
        hostRingQueuedReads (prepared);
        active |= prepared;
        for (uint32_t armed = prepared; armed; armed &= armed - 1)
          reads[__builtin_ctz (armed) - 1].deadline = deadline;
      } else {
        for (; prepared; prepared &= prepared - 1) {
          const unsigned index = static_cast<unsigned> (__builtin_ctz (prepared)) - 1;
          const auto &read = reads[index];
          auto &entry = work[read.stream];
          --entry.pending;
          entry.failed = true;
          hostRetireReadSlot (index, read.request.lba, result);
        }
      }
    }
    if (!active) break;
    uint64_t deadline = UINT64_MAX;
    for (uint32_t busy = active; busy; busy &= busy - 1) {
      const uint64_t limit = reads[__builtin_ctz (busy) - 1].deadline;
      if (limit < deadline) deadline = limit;
    }
    uint32_t done = 0;
    const uint64_t poll = wide & active ? gUfsWideBatchSpinTicks : gUfsSpinTicks;
    const IOReturn waited = hostWaitQueuedBatch (active, poll, deadline, done);
    if (waited != kIOReturnSuccess) done = active;
    active &= ~done;
    wide &= ~done;
    for (; done; done &= done - 1) {
      const unsigned index = static_cast<unsigned> (__builtin_ctz (done)) - 1;
      const auto &read = reads[index];
      const IOReturn status = waited == kIOReturnSuccess ? hostConsumeQueuedRead (index, read.request) : waited;
      hostRetireReadSlot (index, read.request.lba, status);
      auto &entry = work[read.stream];
      --entry.pending;
      if (status != kIOReturnSuccess) {
        entry.failed = true;
        if (result == kIOReturnSuccess || status == kIOReturnIOError || status == kIOReturnTimeout)
          result = status;
      } else if (!entry.failed && !entry.pending && !entry.unsent.blocks) {
        source.complete (read.stream);
        groupedCommands -= entry.commands;
        nextRequests |= 1u << read.stream;
      }
    }
  }
  return result;
}

static IOReturn hostReadQueuedExtent (uint64_t lba, uint8_t *output, size_t bytes, size_t limit)
{
  if (!output || !bytes || !limit || ((bytes | limit) & 4095) || limit > kDataMax ||
      lba > UINT32_MAX || bytes / 4096 - 1 > UINT32_MAX - lba) return kIOReturnBadArgument;
  struct Extent {
    uint64_t lba;
    uint8_t *output;
    size_t remaining;
    bool next (unsigned, UfsReadRequest &request) {
      if (!remaining) return false;
      const size_t take = remaining > kDataMax ? kDataMax : remaining;
      const auto blocks = static_cast<uint32_t> (take / 4096);
      request = {lba, output, blocks, 0};
      lba += blocks;
      output += take;
      remaining -= take;
      return true;
    }
    void complete (unsigned) {}
  } extent = {lba, output, bytes};
  return hostRunQueuedReads (extent, 8, UfsReadSlots, static_cast<uint32_t> (limit / 4096));
}

// Run before root or Data is published, when these reads can reuse the same
// slot on every core. The SM8750 UFS stream is described as dma-coherent.
// Keep explicit maintenance unless the active mapping passes on every core.
static void hostQualifyQueuedDataCoherence (uint64_t first)
{
  constexpr unsigned bytes = kUfsCoherencyBlocks * 4096;
  auto *references = static_cast<uint8_t *> (IOMallocData (3 * bytes));
  if (!references) return;
  uint8_t *a = references;
  uint8_t *b = references + bytes;
  uint8_t *sample = references + 2 * bytes;
  const uint64_t second = first + kUfsCoherencyBlocks;
  const unsigned cpus = ml_get_cpu_count ();
  unsigned verified = 0;
  unsigned distinct = 0;
  bool passed = false;
  if (hostReadQueued (0, first, kUfsCoherencyBlocks, a) == kIOReturnSuccess &&
      hostReadQueued (0, second, kUfsCoherencyBlocks, b) == kIOReturnSuccess) {
    for (unsigned offset = 0; offset < bytes; offset += 64)
      distinct += a[offset] != b[offset];
    if (cpus && distinct >= bytes / 128) {
      UfsCoherencySample probe = {b, a, cpus, 0};
      if (hostReadQueued (0, first, kUfsCoherencyBlocks, sample, &probe) == kIOReturnSuccess &&
          !memcmp (a, sample, bytes)) {
        probe = {a, b, cpus, 0};
        passed = hostReadQueued (0, second, kUfsCoherencyBlocks, sample, &probe) == kIOReturnSuccess &&
                 !memcmp (b, sample, bytes);
      }
      verified = probe.verified;
    }
  }
  gUfsCoherentReadData = passed;
  IOFreeData (references, 3 * bytes);
  kprintf ("XGPU UFSQUEUE coherent_data=%u cpus=%u/%u bytes=%u distinct_lines=%u\n",
           gUfsCoherentReadData, verified, cpus, bytes, distinct);
#if defined(BH547_UFS_DIRECT_IO)
  kprintf ("XGPU UFSQUEUE direct_buffers=%u bytes=%u\n", passed ? UfsDirectSlots : 0, UfsDmaBytes - UfsQueuedBytes);
#endif
}
