// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#define QCOM_UFS_DATA_OFFSET 8192u
#ifdef BH547_UFS_LARGE_IO
#define QCOM_UFS_READ_BYTES (1024u * 1024u)
#else
#define QCOM_UFS_READ_BYTES 245760u
#endif
#define QCOM_UFS_DMA_BYTES (QCOM_UFS_DATA_OFFSET + QCOM_UFS_READ_BYTES)
