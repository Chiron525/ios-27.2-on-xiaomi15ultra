// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Run on the declared 4 KiB graph before publishing it to the SMMU. Only
// complete aligned groups with consecutive output addresses and matching
// attributes become 2 MiB blocks. The request-list page and both edges retain
// their 4 KiB definitions. The active-context audit reads the real block
// descriptors and checks each against its complete declared extent.
static unsigned coalesceUfsDmaBlocks (const ArmSmmu4KConfig &config, const ArmSmmu4KRange &range,
                                     uint64_t *tables, ArmSmmu4KResult &built)
{
  constexpr uint64_t addressMask = 0x0000fffffffff000ULL;
  constexpr unsigned entries = 512;
  constexpr uint64_t blockMask = UfsDmaBlockBytes - 1;
  if (config.input_bits != 36 || built.start_level != 1 || built.upper_region ||
      ((range.iova ^ range.physical) & blockMask)) return 0;
  const uint64_t end = range.iova + range.bytes;
  const uint64_t start = (range.iova + blockMask) & ~blockMask;
  const auto tableAt = [&] (uint64_t descriptor) -> uint64_t * {
    const uint64_t address = descriptor & addressMask;
    if (descriptor != (address | 3u) || address < config.table_physical ||
        (address - config.table_physical) / 4096 >= built.table_pages) return nullptr;
    return tables + (address - config.table_physical) / sizeof (*tables);
  };
  unsigned blocks = 0;
  for (uint64_t iova = start; iova <= end && UfsDmaBlockBytes <= end - iova; iova += UfsDmaBlockBytes) {
    auto *l2 = tableAt (tables[(iova >> 30) & 63]);
    if (!l2) continue;
    uint64_t &parent = l2[(iova >> 21) & (entries - 1)];
    const auto *l3 = tableAt (parent);
    if (!l3) continue;
    const uint64_t first = l3[0];
    const uint64_t physical = range.physical + (iova - range.iova);
    if ((first & 3u) != 3 || (first & addressMask) != physical || (physical & blockMask)) continue;
    const uint64_t attrs = first & ~addressMask;
    bool contiguous = true;
    for (unsigned entry = 1; entry < entries; ++entry) {
      if (l3[entry] != ((physical + uint64_t (entry) * 4096) | attrs)) {
        contiguous = false;
        break;
      }
    }
    if (contiguous) {
      parent = (first & ~uint64_t (3)) | 1u;
      ++blocks;
    }
  }
  built.table_pages -= blocks;
  return blocks;
}
