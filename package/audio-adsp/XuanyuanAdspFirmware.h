/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_ADSP_FIRMWARE_H
#define XUANYUAN_ADSP_FIRMWARE_H

#include "FatVolume.h"
#include "QcomMdt.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { XuanyuanAdspHeaderBytes = 4096 };

typedef struct {
    FatVolume *volume;
    QcomMdtSplit split;
    QcomMdtImage layout;
    FatFile pieces[QCOM_MDT_MAX_SEGMENTS];
} XuanyuanAdspImage;

/* The caller owns the FAT volume, which is mounted read-only from modem_a. */
int xuanyuan_adsp_image_open(XuanyuanAdspImage *image, FatVolume *volume, const char *name,
                            uint8_t header[XuanyuanAdspHeaderBytes]);
int xuanyuan_adsp_image_read(void *image, uint64_t offset, void *destination, size_t bytes);

#ifdef __cplusplus
}
#endif
#endif
