// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include "QcomUfsDmaWindow.h"

enum class AppsDmaDevice { Ufs, Wifi };

// Both device-visible test apertures stay inside the existing UEFI reservation
// even if the hardware unexpectedly forwards an untranslated transaction.
constexpr uint64_t AppsDmaReservedBase = 0xe3800000;
constexpr uint64_t AppsDmaReservedEnd = 0xeb800000;
constexpr uint64_t WifiDmaIova = 0xe3c00000;
constexpr uint32_t WifiDmaBytes = 120u << 20;
constexpr uint64_t WifiDmaTables = 0xeb504000;
#if defined(BH547_UFS_QUEUED_IO)
constexpr uint64_t UfsDmaTables = 0xeb580000;
constexpr uint64_t UfsDmaListPage = UfsDmaTables - 4096;
// This IOVA is outside the machine's physical RAM and MMIO. Bank 81 maps it
// only to pages wired by the UFS driver.
constexpr uint64_t UfsDmaIova = 0xfe0000000ULL;
#if defined(BH547_UFS_BLOCK_MAPPINGS)
constexpr uint32_t UfsDmaBlockBytes = 2u << 20;
#endif
constexpr unsigned UfsReadSlots = 31;
#if defined(BH547_UFS_ALIGNED_BUFFERS)
constexpr uint32_t UfsQueuedDataAlignment = 1u << 20;
constexpr uint32_t UfsQueuedDataOffset = (QCOM_UFS_DMA_BYTES + 4096 * UfsReadSlots + UfsQueuedDataAlignment - 1) &
                                         ~(UfsQueuedDataAlignment - 1);
constexpr uint32_t UfsQueuedBytes = UfsQueuedDataOffset + UfsReadSlots * QCOM_UFS_READ_BYTES;
constexpr uint32_t ufsReadCommandOffset(unsigned index) { return QCOM_UFS_DMA_BYTES + index * 4096; }
constexpr uint32_t ufsReadDataOffset(unsigned index) { return UfsQueuedDataOffset + index * QCOM_UFS_READ_BYTES; }
#else
constexpr uint32_t UfsReadSlotBytes = 4096 + QCOM_UFS_READ_BYTES;
constexpr uint32_t UfsQueuedBytes = QCOM_UFS_DMA_BYTES + UfsReadSlots * UfsReadSlotBytes;
constexpr uint32_t ufsReadCommandOffset(unsigned index) { return QCOM_UFS_DMA_BYTES + index * UfsReadSlotBytes; }
constexpr uint32_t ufsReadDataOffset(unsigned index) { return ufsReadCommandOffset(index) + 4096; }
#endif
#if defined(BH547_UFS_BLOCK_MAPPINGS)
constexpr uint32_t UfsDmaAllocationAlignment = UfsDmaBlockBytes;
#elif defined(BH547_UFS_ALIGNED_BUFFERS)
constexpr uint32_t UfsDmaAllocationAlignment = UfsQueuedDataAlignment;
#else
constexpr uint32_t UfsDmaAllocationAlignment = 4096;
#endif
#if defined(BH547_UFS_DIRECT_IO)
constexpr unsigned UfsDirectSlots = 32;
constexpr uint32_t UfsDmaBytes = UfsQueuedBytes + UfsDirectSlots * QCOM_UFS_READ_BYTES;
#else
constexpr uint32_t UfsDmaBytes = UfsQueuedBytes;
#endif
constexpr unsigned UfsDmaInputBits = 36;
constexpr unsigned UfsTablePages = (UfsDmaBytes + (2u << 20) - 1) / (2u << 20) + 2;
static_assert ((UfsDmaIova & ((2u << 20) - 1)) == 0);
static_assert (UfsDmaIova + UfsDmaBytes <= (1ULL << UfsDmaInputBits));
static_assert (WifiDmaTables + (WifiDmaBytes / (2u << 20) + 2) * 4096 <= UfsDmaListPage);
static_assert (UfsDmaTables + UfsTablePages * 4096 <= 0xeb600000);
#else
constexpr uint64_t UfsDmaTables = 0xeb500000;
#if defined(BH547_UFS_LARGE_IO)
constexpr uint64_t UfsDmaIova = 0xeb600000;
#else
constexpr uint64_t UfsDmaIova = 0xeb7c0000;
#endif
constexpr uint32_t UfsDmaBytes = QCOM_UFS_DMA_BYTES;
constexpr unsigned UfsDmaInputBits = 32;
constexpr unsigned UfsTablePages = 3;
static_assert(UfsDmaTables + UfsTablePages * 4096 <= WifiDmaTables);
static_assert(WifiDmaTables + (WifiDmaBytes / (2u << 20) + 2) * 4096 <= UfsDmaIova);
// The UFS table pool fits one 2 MiB leaf-table span.
static_assert((UfsDmaIova >> 21) == ((UfsDmaIova + UfsDmaBytes - 1) >> 21));
static_assert(UfsDmaIova + UfsDmaBytes <= AppsDmaReservedEnd - 4096);
#endif
constexpr uint64_t AppsDmaGuard = AppsDmaReservedEnd - 4096;
static_assert(WifiDmaIova + WifiDmaBytes <= UfsDmaTables);
static_assert(AppsDmaReservedBase + WifiDmaBytes <= UfsDmaTables);

// UFS uses a static buffer in the loaded kernel image. DarwinBoot allocates
// the image and its sidecars at the head of the window before any exclusions.
constexpr bool ufsDmaInLoadedWindow(uint64_t physical, uint32_t bytes,
                                   uint64_t base, uint64_t memoryBytes, uint64_t loadedEnd)
{
    if (!bytes || ((physical | bytes) & 4095u) || memoryBytes > UINT64_MAX - base ||
        base >= loadedEnd || loadedEnd - base > memoryBytes || physical < base ||
        physical >= loadedEnd || bytes > loadedEnd - physical)
        return false;
    return physical >= AppsDmaReservedEnd || physical + bytes <= AppsDmaReservedBase;
}

struct AppsDmaEndpoint {
    uint64_t iova;
    uint32_t bank, context, slots[2];
};

// Called after the driver has stopped the master's request submission and
// verified it is idle. SMMU internals do not stop UFS or PCIe themselves.
int xuanyuan_apps_dma_start(AppsDmaDevice, uintptr_t smmu, uint64_t physical, uint32_t bytes,
                           AppsDmaEndpoint *);
int xuanyuan_apps_dma_park(AppsDmaDevice);
int xuanyuan_apps_dma_resume(AppsDmaDevice);
// Fault the routes after a failed reset and keep the context and buffers
// owned for any transactions already in flight.
int xuanyuan_apps_dma_quarantine(AppsDmaDevice);
bool xuanyuan_apps_dma_faulted(AppsDmaDevice);
bool xuanyuan_apps_dma_guard_fault(AppsDmaDevice);
int xuanyuan_apps_dma_ack_guard_fault(AppsDmaDevice);
