// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <sys/errno.h>

namespace {
struct ModemPartition {
  const char *name;
  uint32_t first;
  uint32_t blocks;
};

constexpr uint32_t ModemBlockSize = 4096;
constexpr uint32_t ModemGptEntrySize = 128;
constexpr uint32_t ModemGptMaxBlocks = 4;
constexpr ModemPartition ModemFirmware = { "modemfirmware_a", 56710, 62976 };
constexpr ModemPartition EfsPartitions[] = {
  { "modemst1", 256, 2048 },
  { "modemst2", 2304, 2048 },
  { "fsg", 4352, 2048 },
  { "fsc", 6400, 256 },
};
constexpr unsigned EfsCount = sizeof(EfsPartitions) / sizeof(EfsPartitions[0]);

// The ranges are immutable. A release/acquire flag publishes them only after
// both CRCs and the exact on-disk label and geometry have been checked.
bool gModemGptVerified, gEfsGptVerified;
uint64_t gPersistExtent; // High 32 bits: first LBA. Low 32 bits: block count.

bool modemGptLabelMatches(const uint8_t *label, const char *name, bool exact = false)
{
  for (unsigned i = 0; i < 36; ++i) {
    const uint8_t expected = static_cast<uint8_t>(*name);
    if (label[2 * i] != expected || label[2 * i + 1] != 0) return false;
    if (expected != 0) ++name;
    else if (!exact) return true;
  }
  return *name == 0;
}

bool modemGptRead(uint8_t lun, const ModemPartition *expected, unsigned count, uint8_t *scratch,
                  ModemPartition *discover = nullptr)
{
  const auto read = [lun, scratch](uint64_t lba, uint32_t blocks) {
    IOReturn rc = hostRead4k(lun, lba, blocks, scratch);
    for (unsigned attempt = 1; rc != kIOReturnSuccess && attempt < 4; ++attempt) {
      IOSleep(5);
      rc = hostRead4k(lun, lba, blocks, scratch);
    }
    return rc;
  };
  const auto fail = [lun](const char *step, IOReturn rc) {
    kprintf("XGPU XBB gpt lun=%u fail=%s rc=0x%x\n", unsigned(lun), step, unsigned(rc));
    return false;
  };

  IOReturn rc = read(1, 1);
  if (rc != kIOReturnSuccess) return fail("hdr-read", rc);
  if (memcmp(scratch, "EFI PART", 8)) return fail("hdr-magic", kIOReturnBadMedia);
  const uint32_t headerBytes = le32(scratch + 12);
  if (le32(scratch + 8) != 0x00010000 || headerBytes < 92 || headerBytes > ModemBlockSize)
    return fail("hdr-bounds", kIOReturnBadMedia);
  if (rootCrc32(scratch, headerBytes, true) != le32(scratch + 16))
    return fail("hdr-crc", kIOReturnBadMedia);
  if (le64(scratch + 24) != 1 || le32(scratch + 20) != 0)
    return fail("hdr-bounds", kIOReturnBadMedia);

  const uint64_t alternate = le64(scratch + 32);
  const uint64_t firstUsable = le64(scratch + 40);
  const uint64_t lastUsable = le64(scratch + 48);
  const uint64_t entriesLba = le64(scratch + 72);
  const uint32_t entries = le32(scratch + 80);
  const uint32_t entryBytes = le32(scratch + 84);
  const uint32_t entriesCrc = le32(scratch + 88);
  if (!entries || entries > ModemGptMaxBlocks * ModemBlockSize / ModemGptEntrySize ||
      entryBytes != ModemGptEntrySize || entriesLba != 2 ||
      lastUsable < firstUsable || lastUsable >= alternate || alternate > UINT32_MAX)
    return fail("hdr-bounds", kIOReturnBadMedia);

  const uint32_t tableBytes = entries * entryBytes;
  const uint32_t blocks = (tableBytes + ModemBlockSize - 1) / ModemBlockSize;
  if (entriesLba + blocks > firstUsable) return fail("hdr-bounds", kIOReturnBadMedia);
  rc = read(entriesLba, blocks);
  if (rc != kIOReturnSuccess) return fail("ent-read", rc);
  if (rootCrc32(scratch, tableBytes) != entriesCrc) return fail("ent-crc", kIOReturnBadMedia);

  uint32_t found = 0;
  for (unsigned row = 0; row < entries; ++row) {
    const auto *entry = scratch + row * entryBytes;
    if (!rootEntryUsed(entry)) continue;
    const auto first = le64(entry + 32);
    const auto last = le64(entry + 40);
    if (discover && modemGptLabelMatches(entry + 56, discover->name, true)) {
      if (discover->blocks || first < firstUsable || last > lastUsable || last < first)
        return fail("ent-match", kIOReturnBadMedia);
      discover->first = static_cast<uint32_t>(first);
      discover->blocks = static_cast<uint32_t>(last - first + 1);
    }
    for (unsigned i = 0; i < count; ++i) {
      const auto &part = expected[i];
      const bool labelMatches = modemGptLabelMatches(entry + 56, part.name);
      const uint64_t expectedLast = uint64_t(part.first) + part.blocks - 1;
      if (!labelMatches) {
        if (first <= expectedLast && part.first <= last)
          return fail("ent-match", kIOReturnBadMedia);
        continue;
      }
      const uint32_t bit = 1u << i;
      if ((found & bit) || first != part.first || last != expectedLast ||
          first < firstUsable || last > lastUsable)
        return fail("ent-match", kIOReturnBadMedia);
      found |= bit;
    }
  }
  if (found != (1u << count) - 1 || (discover && !discover->blocks)) return fail("found-mask", kIOReturnNotFound);
  return true;
}

bool modemPartitionOpen(uint8_t lun, const ModemPartition *parts, unsigned count, bool &verified)
{
  if (!gHost.ready) return false;
  if (__atomic_load_n(&verified, __ATOMIC_ACQUIRE)) return true;
  constexpr uint32_t bytes = ModemGptMaxBlocks * ModemBlockSize;
  auto *scratch = static_cast<uint8_t *>(IOMallocZero(bytes));
  if (!scratch) return false;
  const bool matches = modemGptRead(lun, parts, count, scratch);
  IOFree(scratch, bytes);
  if (matches) __atomic_store_n(&verified, true, __ATOMIC_RELEASE);
  return matches;
}

int modemPartitionRead(uint8_t lun, const ModemPartition &part, const bool &verified,
                       uint64_t relative, uint32_t blocks, void *destination)
{
  if (!__atomic_load_n(&verified, __ATOMIC_ACQUIRE) || !destination || !blocks ||
      blocks > 64 || relative >= part.blocks || blocks > part.blocks - relative)
    return 0;
  return hostRead4k(lun, part.first + relative, blocks, destination) == kIOReturnSuccess;
}
} // namespace

extern "C" int xuanyuan_modem_firmware_open(uint64_t *blocks)
{
  if (!blocks || !modemPartitionOpen(4, &ModemFirmware, 1, gModemGptVerified)) return 0;
  *blocks = ModemFirmware.blocks;
  return 1;
}

extern "C" int xuanyuan_modem_firmware_read(uint64_t relative, uint32_t blocks, void *destination)
{
  return modemPartitionRead(4, ModemFirmware, gModemGptVerified, relative, blocks, destination);
}

extern "C" int xuanyuan_efs_open(uint32_t part_idx, uint64_t *blocks)
{
  if (!blocks || part_idx >= EfsCount || !modemPartitionOpen(5, EfsPartitions, EfsCount, gEfsGptVerified)) return 0;
  *blocks = EfsPartitions[part_idx].blocks;
  return 1;
}

extern "C" int xuanyuan_efs_read(uint32_t part_idx, uint64_t relative, uint32_t blocks, void *destination)
{
  if (part_idx >= EfsCount) return 0;
  return modemPartitionRead(5, EfsPartitions[part_idx], gEfsGptVerified, relative, blocks, destination);
}


extern "C" int xuanyuan_persist_open(uint64_t *blocks)
{
  if (!blocks || !gHost.ready) return 0;
  uint64_t extent = __atomic_load_n(&gPersistExtent, __ATOMIC_ACQUIRE);
  if (!extent) {
    constexpr uint32_t bytes = ModemGptMaxBlocks * ModemBlockSize;
    auto *scratch = static_cast<uint8_t *>(IOMallocZero(bytes));
    if (!scratch) return 0;
    ModemPartition persist = {"persist", 0, 0};
    const bool verified = modemGptRead(5, nullptr, 0, scratch, &persist);
    IOFree(scratch, bytes);
    if (!verified) return 0;
    extent = (uint64_t(persist.first) << 32) | persist.blocks;
    uint64_t unverified = 0;
    if (!__atomic_compare_exchange_n(&gPersistExtent, &unverified, extent, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      extent = unverified;
  }
  *blocks = static_cast<uint32_t>(extent);
  return 1;
}

extern "C" int xuanyuan_persist_read(uint64_t byte_off, void *dst, uint64_t len)
{
  const uint64_t extent = __atomic_load_n(&gPersistExtent, __ATOMIC_ACQUIRE);
  if (!extent || !gHost.ready) return -ENXIO;
  const uint64_t bytes = uint64_t(static_cast<uint32_t>(extent)) * ModemBlockSize;
  if (byte_off > bytes || len > bytes - byte_off || (!dst && len)) return -EINVAL;
  if (!len) return 0;
  auto *scratch = static_cast<uint8_t *>(IOMallocZero(ModemBlockSize));
  if (!scratch) return -ENOMEM;
  auto *out = static_cast<uint8_t *>(dst);
  int error = 0;
  while (len) {
    const uint64_t lba = (extent >> 32) + byte_off / ModemBlockSize;
    if (hostRead4k(5, lba, 1, scratch) != kIOReturnSuccess) {
      error = -EIO;
      break;
    }
    const uint32_t offset = byte_off % ModemBlockSize;
    const uint64_t available = ModemBlockSize - offset;
    const uint64_t take = len < available ? len : available;
    memcpy(out, scratch + offset, take);
    out += take;
    byte_off += take;
    len -= take;
  }
  IOFree(scratch, ModemBlockSize);
  return error;
}
