// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Matches the Linux reader's request sizes, depths and per-worker offsets.
// Logical requests larger than a DMA transfer go through the same command
// limit used by the production root reader.
namespace {
constexpr uint32_t kBenchRegionBlocks = (2u << 30) / 4096;
constexpr uint32_t kBenchStartBlock = (16u << 20) / 4096;
constexpr uint32_t kBenchWorkers = 32;
constexpr unsigned kBenchCases = 15;

struct UfsBenchRun;
struct UfsBenchWorker {
  UfsBenchRun *run;
  uint8_t *buffer;
  unsigned index;
  uint64_t operations, errors;
};

struct UfsBenchRun {
  IOLock *gate;
  uint64_t first, start, stop;
  uint32_t blocks, depth, workload, pending;
  bool random;
  UfsBenchWorker workers[kBenchWorkers];
};

static uint8_t *ufsBenchAllocateBuffer (unsigned bytes)
{
#if defined(BH547_UFS_DIRECT_IO)
  if (auto *direct = hostAcquireDirectReadBuffer ()) return direct;
#endif
  return static_cast<uint8_t *> (IOMallocData (bytes));
}

static void ufsBenchFreeBuffer (uint8_t *buffer, unsigned bytes)
{
#if defined(BH547_UFS_DIRECT_IO)
  if (hostReleaseDirectReadBuffer (buffer)) return;
#endif
  IOFreeData (buffer, bytes);
}

#if defined(BH547_UFS_QUEUED_IO)
struct UfsBenchTiming {
  uint64_t window, elapsed, counter;
};

static uint64_t ufsBenchQueuedCase (uint64_t first, unsigned repetition, unsigned workload,
                                  uint32_t blocks, unsigned depth, bool random,
                                  unsigned slotLimit = UfsReadSlots, UfsBenchTiming *timing = nullptr)
{
  struct Workload {
    uint64_t stop, first, positions;
    uint32_t blocks;
    bool random;
    uint64_t counts = 0;
    uint64_t cursors[kBenchWorkers] = {};
    uint8_t *buffers[kBenchWorkers] = {};
    bool next (unsigned stream, UfsReadRequest &request) {
      if (mach_absolute_time () >= stop) return false;
      auto &position = cursors[stream];
      uint64_t index = position;
      if (random) {
        position ^= position << 13;
        position ^= position >> 7;
        position ^= position << 17;
        index = position % positions;
      } else if (++position == positions) position = 0;
      request = {first + index * blocks, buffers[stream], blocks, 0};
      return true;
    }
    void complete (unsigned) { ++counts; }
  } source = {};
  source.first = first;
  source.positions = kBenchRegionBlocks / blocks;
  source.blocks = blocks;
  source.random = random;
  bool ready = true;
  for (unsigned stream = 0; stream < depth; ++stream) {
    source.buffers[stream] = ufsBenchAllocateBuffer (blocks * 4096);
    if (!source.buffers[stream]) {
      ready = false;
      break;
    }
    const uint64_t seed = (uint64_t (workload) << 8) | stream;
    source.cursors[stream] = random ? seed * 0x9e3779b97f4a7c15ULL + 1 : source.positions / depth * stream;
  }
  uint64_t counterStart = 0;
  if (timing) __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (counterStart));
  const uint64_t started = mach_absolute_time ();
  uint64_t window;
  clock_interval_to_absolutetime_interval (1, kSecondScale, &window);
  source.stop = started + window;
  const IOReturn status = ready
      ? hostRunQueuedReads (source, depth, slotLimit, gUfsBatchReadBlocks) : kIOReturnNoMemory;
  if (timing) {
    uint64_t counterEnd;
    __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (counterEnd));
    *timing = {window, mach_absolute_time () - started, counterEnd - counterStart};
  }
  for (unsigned stream = 0; stream < depth; ++stream)
    if (source.buffers[stream]) ufsBenchFreeBuffer (source.buffers[stream], blocks * 4096);
  if (status == kIOReturnSuccess && source.counts) return source.counts;
  kprintf ("XGPU UFSBENCH batch-failed repeat=%u case=%u ops=%llu status=%x\n",
           repetition, workload, source.counts, status);
  return 0;
}

static bool ufsBenchQueueProfile (uint64_t first)
{
  uint64_t frequency;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frequency));
  kprintf ("XGPU UFSPROFILE first=%llu blocks=%u counter_hz=%llu\n", first, kBenchRegionBlocks, frequency);
  constexpr unsigned limits[] = {1, 2, 4, 6, 8, 12, 16, 24, UfsReadSlots};
  constexpr struct {
    unsigned id, depth;
    bool random;
  } cases[] = {{11, 8, true}, {12, 32, true}, {15, 8, false}};
  for (const auto &workload : cases) {
    for (unsigned limit : limits) {
      if (limit > workload.depth) break;
      UfsBenchTiming timing = {};
      const uint64_t count = ufsBenchQueuedCase (first, 1, workload.id, 256, workload.depth, workload.random,
                                                 limit, &timing);
      if (!count) return false;
      kprintf ("XGPU UFSPROFILE case=%u depth=%u limit=%u ops=%llu window=%llu elapsed=%llu counter=%llu\n",
               workload.id, workload.depth, limit, count, timing.window, timing.elapsed, timing.counter);
    }
  }
  return true;
}

static bool ufsBenchQueuedIntegrity (uint64_t first)
{
  constexpr unsigned span = UfsReadSlots * 4096;
  struct ReadSet {
    uint64_t first;
    uint8_t *before, *after;
    uint32_t requested = 0;
    unsigned matched = 0;
    uint64_t lba (unsigned stream) const { return first + 12991u * stream; }
    bool next (unsigned stream, UfsReadRequest &request) {
      if (requested & (1u << stream)) return false;
      requested |= 1u << stream;
      request = {lba (stream), after + 4096 * stream, 1, 0};
      return true;
    }
    void complete (unsigned stream) {
      const unsigned offset = 4096 * stream;
      matched += !memcmp (before + offset, after + offset, 4096);
    }
  } set = {};
  set.first = first;
  set.before = static_cast<uint8_t *> (IOMallocData (2 * span));
  if (!set.before) return false;
  set.after = set.before + span;
  bool complete = true;
  for (unsigned stream = 0; stream < UfsReadSlots && complete; ++stream)
    complete = hostRead4k (0, set.lba (stream), 1, set.before + 4096 * stream) == kIOReturnSuccess;
  complete = complete && hostRunQueuedReads (set, UfsReadSlots) == kIOReturnSuccess && set.matched == UfsReadSlots;
  IOFreeData (set.before, 2 * span);
  kprintf ("XGPU UFSBATCH verified=%u matched=%u/%u\n", complete, set.matched, UfsReadSlots);
  return complete;
}
#endif

static void ufsBenchWorker (void *argument, wait_result_t)
{
  auto &worker = *static_cast<UfsBenchWorker *> (argument);
  UfsBenchRun &run = *worker.run;
  IOLockLock (run.gate);
  while (!run.start) IOLockSleep (run.gate, &run.start, THREAD_UNINT);
  IOLockUnlock (run.gate);

  const uint64_t positions = kBenchRegionBlocks / run.blocks;
  const uint64_t seed = (uint64_t (run.workload) << 8) | worker.index;
  uint64_t random = seed * 0x9e3779b97f4a7c15ULL + 1;
  uint64_t index = positions / run.depth * worker.index;
  const uint64_t perCommand = kDataMax / 4096;
  while (mach_absolute_time () < run.start) {
    // Workers meet the same timed window, as in the Linux reader.
    __asm__ volatile ("yield");
  }
  while (mach_absolute_time () < run.stop) {
    if (run.random) {
      random ^= random << 13;
      random ^= random >> 7;
      random ^= random << 17;
      index = random % positions;
    }
    bool ok = true;
    for (uint64_t offset = 0; offset < run.blocks && ok;) {
      const uint32_t remaining = run.blocks - static_cast<uint32_t> (offset);
      const uint32_t chunk = remaining > perCommand ? static_cast<uint32_t> (perCommand) : remaining;
      ok = hostRead4k (0, run.first + index * run.blocks + offset, chunk,
                       worker.buffer + offset * 4096) == kIOReturnSuccess;
      offset += chunk;
    }
    if (!ok) {
      ++worker.errors;
      break;
    }
    ++worker.operations;
    if (!run.random && ++index == positions) index = 0;
  }
  IOLockLock (run.gate);
  if (!--run.pending) IOLockWakeup (run.gate, &run.pending, false);
  IOLockUnlock (run.gate);
}

static uint64_t ufsBenchCase (UfsBenchRun &run, unsigned repetition, unsigned workload,
                              uint32_t blocks, unsigned depth, bool random)
{
#if defined(BH547_UFS_QUEUED_IO)
  if (depth > 1 || blocks > gUfsBatchReadBlocks)
    return ufsBenchQueuedCase (run.first, repetition, workload, blocks, depth, random);
#endif
  IOLockLock (run.gate);
  run.start = 0;
  run.blocks = blocks;
  run.depth = depth;
  run.workload = workload;
  run.pending = 0;
  run.random = random;
  for (unsigned i = 0; i < depth; ++i) {
    auto &worker = run.workers[i];
    worker = {&run, ufsBenchAllocateBuffer (blocks * 4096), i, 0, 0};
    if (!worker.buffer) break;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start (ufsBenchWorker, &worker, &thread) != KERN_SUCCESS) break;
    ++run.pending;
    thread_deallocate (thread);
  }
  const bool ready = run.pending == depth;
  uint64_t second;
  clock_interval_to_absolutetime_interval (1, kSecondScale, &second);
  clock_interval_to_deadline (50, kMillisecondScale, &run.start);
  run.stop = run.start + (ready ? second : 0);
  IOLockWakeup (run.gate, &run.start, false);
  while (run.pending) IOLockSleep (run.gate, &run.pending, THREAD_UNINT);
  IOLockUnlock (run.gate);

  uint64_t operations = 0, errors = 0;
  for (unsigned i = 0; i < depth; ++i) {
    auto &worker = run.workers[i];
    operations += worker.operations;
    errors += worker.errors;
    if (worker.buffer) ufsBenchFreeBuffer (worker.buffer, blocks * 4096);
    worker = {};
  }
  if (!ready || !operations || errors) {
    kprintf ("XGPU UFSBENCH failed repeat=%u case=%u ready=%u ops=%llu err=%llu\n",
             repetition, workload, ready, operations, errors);
    return 0;
  }
  return operations;
}

// The first XYLOG snapshot retains only a bounded number of KMSG lines.
// Emit one complete record per repetition. A failed case still reports its
// number and never produces a complete record.
static bool ufsBenchTrial (UfsBenchRun &run, unsigned repetition)
{
  constexpr uint32_t sizes[] = {1, 4, 32, 256};
  constexpr unsigned depths[] = {1, 8, 32};
  uint64_t operations[kBenchCases] = {};
  unsigned next = 0;
  for (uint32_t blocks : sizes) {
    for (unsigned depth : depths) {
      operations[next] = ufsBenchCase (run, repetition, next + 1, blocks, depth, true);
      if (!operations[next++]) return false;
    }
  }
  operations[12] = ufsBenchCase (run, repetition, 13, 32, 1, false);
  if (!operations[12]) return false;
  operations[13] = ufsBenchCase (run, repetition, 14, 256, 1, false);
  if (!operations[13]) return false;
  operations[14] = ufsBenchCase (run, repetition, 15, 256, 8, false);
  if (!operations[14]) return false;
  char record[128] = {};
  size_t used = 0;
  for (uint64_t count : operations) {
    const int length = snprintf (record + used, sizeof (record) - used, "%s%llu", used ? "," : "", count);
    if (length < 0 || static_cast<size_t> (length) >= sizeof (record) - used) return false;
    used += length;
  }
  kprintf ("XGPU UFSBENCH trial=%u ops=%s err=0\n", repetition, record);
  return true;
}

#if defined(BH547_UFS_LARGE_IO)
static bool ufsBenchLargeRead (uint64_t first)
{
  constexpr uint32_t chunk = 256u * 1024u;
  auto *buffer = static_cast<uint8_t *> (IOMallocData (2u * kDataMax));
  if (!buffer) return false;
  bool ok = hostRead4k (0, first, kDataMax / 4096, buffer) == kIOReturnSuccess;
  for (uint32_t offset = 0; offset < kDataMax && ok; offset += chunk) {
    ok = hostRead4k (0, first + offset / 4096, chunk / 4096,
                     buffer + kDataMax + offset) == kIOReturnSuccess;
  }
  ok = ok && !memcmp (buffer, buffer + kDataMax, kDataMax);
#if defined(BH547_UFS_QUEUED_IO)
  if (ok) {
    memset (buffer + kDataMax, 0xa5, kDataMax);
    ok = hostReadQueuedExtent (first, buffer + kDataMax, kDataMax, gUfsBatchReadBlocks * 4096u) == kIOReturnSuccess &&
         !memcmp (buffer, buffer + kDataMax, kDataMax);
    kprintf ("XGPU UFSWIDE batch_verified=%u bytes=%u\n", ok, kDataMax);
  }
#endif
#if defined(BH547_UFS_DIRECT_IO)
  if (gUfsCoherentReadData) {
    uint8_t *direct = hostAcquireDirectReadBuffer ();
    bool verified = direct && hostRead4k (0, first, kDataMax / 4096, direct) == kIOReturnSuccess &&
                    !memcmp (direct, buffer, kDataMax);
    if (verified && gUfsBatchReadBlocks < kDataMax / 4096) {
      memset (direct, 0xa5, kDataMax);
      cacheCivac (direct, kDataMax);
      verified = hostReadQueuedExtent (first, direct, kDataMax, gUfsBatchReadBlocks * 4096u) == kIOReturnSuccess &&
                 !memcmp (direct, buffer, kDataMax);
      kprintf ("XGPU UFSWIDE direct_split_verified=%u bytes=%u\n", verified, kDataMax);
    }
    if (direct) hostReleaseDirectReadBuffer (direct);
    kprintf ("XGPU UFSWIDE direct_verified=%u bytes=%u\n", verified, kDataMax);
    ok = ok && verified;
  }
#endif
  IOFreeData (buffer, 2u * kDataMax);
  kprintf ("XGPU UFSWIDE verified=%u first=%llu bytes=%u prds=%u\n", ok, first, kDataMax, kDataMax / chunk);
  return ok;
}
#else
// The proof owns the entire request list while holding gHost.lock. All UTRDs
// are cleaned before ringing together and none is written until the entire
// batch has drained. This avoids writeback into a device-owned neighbour.
constexpr unsigned kLegacySlotCount = 32;
constexpr unsigned kBatchUcdStride = (kPrdtOffset + 16 + 127) & ~127u;
constexpr unsigned kBatchData = (kUcdOffset + kLegacySlotCount * kBatchUcdStride + 4095) & ~4095u;
static_assert (kBatchData + kLegacySlotCount * 4096 <= kDmaBytes);

struct UfsBenchBlock {
  uint32_t lba;
  uint8_t digest[SHA256_DIGEST_LENGTH];
};

static void ufsBenchDigest (const void *data, uint8_t *digest)
{
  SHA256_CTX sha;
  SHA256_Init (&sha);
  SHA256_Update (&sha, data, 4096);
  SHA256_Final (digest, &sha);
}

static void ufsBenchBuildRead (unsigned slot, uint32_t lba)
{
  const unsigned ucdOffset = kUcdOffset + slot * kBatchUcdStride;
  const uint64_t command = gHost.phys + ucdOffset;
  const uint64_t data = gHost.phys + kBatchData + slot * 4096;
  auto *utrd = reinterpret_cast<uint32_t *> (gHost.virt + slot * 32);
  utrd[0] = 0x14000000; // SCSI command, device-to-host.
  utrd[2] = 0x0f;
  utrd[4] = static_cast<uint32_t> (command);
  utrd[5] = static_cast<uint32_t> (command >> 32);
  utrd[6] = ((kRspOffset / 4) << 16) | (512 / 4);
  utrd[7] = ((kPrdtOffset / 4) << 16) | 1;
  uint8_t *ucd = gHost.virt + ucdOffset;
  ucd[0] = 1;
  ucd[1] = 0x40;
  ucd[3] = static_cast<uint8_t> (slot);
  putBe32 (ucd + 12, 4096);
  ucd[16] = 0x28;
  putBe32 (ucd + 18, lba);
  ucd[24] = 1;
  auto *prd = reinterpret_cast<uint32_t *> (ucd + kPrdtOffset);
  prd[0] = static_cast<uint32_t> (data);
  prd[1] = static_cast<uint32_t> (data >> 32);
  prd[3] = 4095;
}

static bool ufsBenchReceiveBatch (const UfsBenchBlock *blocks, unsigned slots, uint32_t &issued)
{
  if (gHost.poisoned || read32 (gHost.hc, 0x58) || (read32 (gHost.hc, 0x20) & kUfsFatalStatus)) return false;
  bzero (gHost.virt, kBatchData);
  for (unsigned slot = 0; slot < slots; ++slot) ufsBenchBuildRead (slot, blocks[slot].lba);
  cacheCivac (gHost.virt, kBatchData);
  cacheInvalidate (gHost.virt + kBatchData, slots * 4096);
  const uint32_t mask = UINT32_MAX >> (kLegacySlotCount - slots);
  uint64_t deadline = 0;
  clock_interval_to_deadline (1, kSecondScale, &deadline);
  hostWrite (0x20, 1);
  hostWrite (0x58, mask);
  issued = read32 (gHost.hc, 0x58);
  for (uint32_t busy = issued; busy; busy = read32 (gHost.hc, 0x58)) {
    if ((busy & ~mask) || mach_absolute_time () >= deadline || (read32 (gHost.hc, 0x20) & kUfsFatalStatus))
      return false;
    __asm__ volatile ("yield");
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) return false;
  cacheInvalidate (gHost.virt, kBatchData + slots * 4096);
  for (unsigned slot = 0; slot < slots; ++slot) {
    const auto *utrd = reinterpret_cast<const uint32_t *> (gHost.virt + slot * 32);
    const uint8_t *response = gHost.virt + kUcdOffset + slot * kBatchUcdStride + kRspOffset;
    if ((utrd[2] & 0xff) || response[0] != 0x21 || (response[1] & 0x60) || response[2] || response[3] != slot ||
        response[6] || response[7] || response[8] || (unsigned (response[10]) * 256 + response[11]) > 480 ||
        loadBe32 (response + 12)) return false;
    uint8_t digest[SHA256_DIGEST_LENGTH];
    ufsBenchDigest (gHost.virt + kBatchData + slot * 4096, digest);
    if (memcmp (digest, blocks[slot].digest, sizeof (digest))) return false;
  }
  return true;
}

static void ufsBenchLegacySlots (uint64_t first)
{
  const uint32_t cap = read32 (gHost.hc, 0), version = read32 (gHost.hc, 0x08);
  const unsigned slots = (cap & 31u) + 1;
  const uint32_t mcq = read32 (gHost.hc, 0x300);
  kprintf ("XGPU UFSQUEUE cap=%x version=%x mcq=%x slots=%u\n", cap, version, mcq, slots);
  if (cap == UINT32_MAX || slots < 2 || mcq & 1u || first > UINT32_MAX - (kBenchRegionBlocks - 1)) return;
  UfsBenchBlock expected[kLegacySlotCount];
  auto *buffer = static_cast<uint8_t *> (IOMallocData (4096));
  if (!buffer) return;
  unsigned read = 0;
  for (; read < slots; ++read) {
    expected[read].lba = static_cast<uint32_t> (first + read * 12991u);
    if (hostRead4k (0, expected[read].lba, 1, buffer) != kIOReturnSuccess) break;
    ufsBenchDigest (buffer, expected[read].digest);
  }
  IOFreeData (buffer, 4096);
  if (read != slots) return;
  uint32_t issued = 0;
  IOLockLock (gHost.lock);
  bool verified = ufsBenchReceiveBatch (expected, slots, issued);
#if defined(BH547_TRANSLATED_DMA)
  verified = verified && !xuanyuan_apps_dma_faulted (AppsDmaDevice::Ufs);
#endif
  if (!verified) {
    gHost.poisoned = true;
    gHost.ready = false;
  }
  IOLockUnlock (gHost.lock);
  kprintf ("XGPU UFSQUEUE verified=%u slots=%u doorbell=%x\n", verified, slots, issued);
}
#endif

static void ufsBenchReadOnly (const RootLayout &layout)
{
  uint32_t repetitions = 0;
  PE_parse_boot_argn ("xub", &repetitions, sizeof (repetitions));
#if defined(BH547_UFS_QUEUED_IO)
  uint32_t profile = 0;
  const bool queueProfile = PE_parse_boot_argn ("xuq", &profile, sizeof (profile)) && profile == 1;
  if (queueProfile && repetitions) return;
  if (!queueProfile && (!repetitions || repetitions > 3)) return;
#else
  if (!repetitions || repetitions > 3)
    return;
#endif
  if (layout.imageBytes / 4096 < kBenchStartBlock + kBenchRegionBlocks) {
    kprintf ("XGPU UFSBENCH range refused\n");
    return;
  }
  auto *run = static_cast<UfsBenchRun *> (IOMallocZero (sizeof (UfsBenchRun)));
  if (!run) return;
  run->gate = IOLockAlloc ();
  if (!run->gate) {
    IOFree (run, sizeof (UfsBenchRun));
    return;
  }
  run->first = layout.userdataFirst + kBenchStartBlock;
  if (repetitions)
    kprintf ("XGPU UFSBENCH start lun=0 first=%llu blocks=%u repeats=%u\n",
             run->first, kBenchRegionBlocks, repetitions);
#if defined(BH547_UFS_LARGE_IO)
  bool ok = ufsBenchLargeRead (run->first);
#else
  bool ok = true;
#endif
#if defined(BH547_UFS_QUEUED_IO)
  ok = ok && ufsBenchQueuedIntegrity (run->first);
  if (queueProfile) {
    ok = ok && ufsBenchQueueProfile (run->first);
    kprintf ("XGPU UFSPROFILE done verified=%u\n", ok);
  }
#endif
  for (uint32_t rep = 1; rep <= repetitions && ok; ++rep) ok = ufsBenchTrial (*run, rep);
  if (repetitions) kprintf ("XGPU UFSBENCH done verified=%u\n", ok);
#if defined(BH547_UFS_QUEUED_IO)
  kprintf ("XGPU UFSQUEUE peak=%u read_slots=%u irqs=%u\n", __atomic_load_n (&gUfsQueuePeak, __ATOMIC_RELAXED), UfsReadSlots,
           __atomic_load_n (&gUfsInterruptCount, __ATOMIC_RELAXED));
#endif
#if !defined(BH547_UFS_LARGE_IO)
  if (ok) ufsBenchLegacySlots (run->first);
#endif
  IOLockFree (run->gate);
  IOFree (run, sizeof (UfsBenchRun));
}
}
