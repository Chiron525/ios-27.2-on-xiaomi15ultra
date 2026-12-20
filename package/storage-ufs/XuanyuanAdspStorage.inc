// SPDX-License-Identifier: BSD-2-Clause-Patent
// Appended to DadaUfs.cpp so the ADSP loader can read the original modem FAT
// through the same UFS transport as the root and Data volumes.

namespace {
constexpr uint32_t kAdspFirmwareLun = 4;
constexpr uint64_t kAdspFirmwareFirst = 4998;
constexpr uint64_t kAdspFirmwareLast = 56709;
constexpr uint64_t kAdspFirmwareBlocks = kAdspFirmwareLast - kAdspFirmwareFirst + 1;
constexpr uint32_t kAdspGptBlockSize = 4096;
constexpr uint32_t kAdspGptMaxBlocks = 4;
constexpr uint32_t kAdspGptEntrySize = 128;
static bool gAdspFirmwareRegionChecked;

bool adspFirmwareRegionMatches(uint8_t *buffer)
{
    if (hostRead4k(kAdspFirmwareLun, 1, 1, buffer) != kIOReturnSuccess ||
            memcmp(buffer, "EFI PART", 8)) return false;

    const uint32_t headerBytes = le32(buffer + 12);
    if (le32(buffer + 8) != 0x00010000 || headerBytes < 92 || headerBytes > kAdspGptBlockSize ||
            rootCrc32(buffer, headerBytes, true) != le32(buffer + 16) || le64(buffer + 24) != 1)
        return false;

    const uint64_t firstUsable = le64(buffer + 40);
    const uint64_t lastUsable = le64(buffer + 48);
    const uint64_t entriesLba = le64(buffer + 72);
    const uint32_t entries = le32(buffer + 80);
    const uint32_t entrySize = le32(buffer + 84);
    const uint32_t entriesCrc = le32(buffer + 88);
    if (!entries || entries > kAdspGptMaxBlocks * kAdspGptBlockSize / kAdspGptEntrySize ||
            entrySize != kAdspGptEntrySize || entriesLba != 2 ||
            firstUsable > kAdspFirmwareFirst || lastUsable < kAdspFirmwareLast)
        return false;

    const uint32_t tableBytes = entries * entrySize;
    const uint32_t blocks = (tableBytes + kAdspGptBlockSize - 1) / kAdspGptBlockSize;
    if (entriesLba + blocks > firstUsable ||
            hostRead4k(kAdspFirmwareLun, entriesLba, blocks, buffer) != kIOReturnSuccess ||
            rootCrc32(buffer, tableBytes) != entriesCrc)
        return false;

    // GPT labels are UTF-16LE, including the terminating code unit.
    constexpr uint8_t name[] = {'m', 0, 'o', 0, 'd', 0, 'e', 0, 'm', 0, '_', 0, 'a', 0, 0, 0};
    unsigned matches = 0;
    for (unsigned i = 0; i < entries; ++i) {
        const uint8_t *entry = buffer + i * entrySize;
        if (memcmp(entry + 56, name, sizeof(name))) continue;
        if (!rootEntryUsed(entry) ||
                le64(entry + 32) != kAdspFirmwareFirst || le64(entry + 40) != kAdspFirmwareLast)
            return false;
        ++matches;
    }
    return matches == 1;
}
} // namespace

extern "C" int xuanyuan_adsp_firmware_open(uint64_t *blocks)
{
    if (!blocks || !gHost.ready) return 0;
    constexpr uint32_t bytes = kAdspGptMaxBlocks * kAdspGptBlockSize;
    auto *buffer = static_cast<uint8_t *>(IOMallocZero(bytes));
    if (!buffer) return 0;
    const bool matches = adspFirmwareRegionMatches(buffer);
    IOFree(buffer, bytes);
    __atomic_store_n(&gAdspFirmwareRegionChecked, matches, __ATOMIC_RELEASE);
    if (!matches) return 0;
    *blocks = kAdspFirmwareBlocks;
    return 1;
}

extern "C" int xuanyuan_adsp_firmware_read(uint64_t relative, uint32_t blocks, void *destination)
{
    if (!gHost.ready || !__atomic_load_n(&gAdspFirmwareRegionChecked, __ATOMIC_ACQUIRE) ||
            !destination || !blocks || blocks > 64 || relative >= kAdspFirmwareBlocks ||
            blocks > kAdspFirmwareBlocks - relative)
        return 0;
    return hostRead4k(kAdspFirmwareLun, kAdspFirmwareFirst + relative, blocks, destination) == kIOReturnSuccess;
}
