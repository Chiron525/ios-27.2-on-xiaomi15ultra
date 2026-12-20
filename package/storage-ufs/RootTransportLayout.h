// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "QcomUfsDmaWindow.h"

enum : uint32_t {
  kUcdOffset = 4096,
  kRspOffset = 512,
  kPrdtOffset = 1024,
  kDataOffset = QCOM_UFS_DATA_OFFSET,
  kDataDefault = 131072,
  kDataMax = QCOM_UFS_READ_BYTES,
  kDmaBytes = QCOM_UFS_DMA_BYTES,
};
