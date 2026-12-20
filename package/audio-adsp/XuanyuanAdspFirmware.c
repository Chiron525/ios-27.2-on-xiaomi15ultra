/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read the stock split image in place through UniXNU's FAT and MDT readers. */
#include "XuanyuanAdspFirmware.h"
#ifdef KERNEL
#include <sys/systm.h>
#else
#include <stdio.h>
#include <string.h>
#endif

static int readPiece(void *context, unsigned index, uint64_t offset, void *destination, size_t bytes)
{
    XuanyuanAdspImage *image = context;
    return fat_read(image->volume, &image->pieces[index], offset, destination, bytes);
}

int xuanyuan_adsp_image_read(void *context, uint64_t offset, void *destination, size_t bytes)
{
    XuanyuanAdspImage *image = context;
    return qcom_mdt_split_read(&image->split, readPiece, image, offset, destination, bytes);
}

int xuanyuan_adsp_image_open(XuanyuanAdspImage *image, FatVolume *volume, const char *name,
                            uint8_t header[XuanyuanAdspHeaderBytes])
{
    char path[32];
    FatFile file;
    memset(image, 0, sizeof(*image));
    image->volume = volume;

    snprintf(path, sizeof(path), "image/%s.b00", name);
    int result = fat_open(volume, path, &file);
    if (result) return result;
    if (file.size < 52 || file.size > XuanyuanAdspHeaderBytes) return QcomMdtBadHeaders;
    result = fat_read(volume, &file, 0, header, file.size);
    if (result) return result;
    result = qcom_mdt_split(&image->split, header, file.size);
    if (result) return result;

    for (unsigned i = 0; i < image->split.count; ++i) {
        if (!image->split.piece[i].size) continue;
        snprintf(path, sizeof(path), "image/%s.b%02u", name, i);
        result = fat_open(volume, path, &image->pieces[i]);
        if (result) return result;
        if (image->pieces[i].size < image->split.piece[i].size) return QcomMdtTooSmall;
    }
    return qcom_mdt_parse(&image->layout, image->split.size, xuanyuan_adsp_image_read, image);
}
