/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_TAS25XX_BUS_H
#define XUANYUAN_TAS25XX_BUS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *cookie;
    int (*transfer)(void *cookie, uint8_t slave, const uint8_t *write, size_t write_bytes,
                    uint8_t *read, size_t read_bytes);
} XuanyuanTasBus;

typedef struct {
    const XuanyuanTasBus *bus;
    uint8_t slave, book, page;
    int selected;
} XuanyuanTasChip;

/* The vendor codec driver reads REV_ID at book 0, page 0, register 0x78. */
enum { XuanyuanTasRevision = 0x78 };

int xuanyuan_tas_reg_read(XuanyuanTasChip *chip, uint32_t address, uint8_t *value);
int xuanyuan_tas_reg_write(void *chip, uint32_t address, const uint8_t *value, size_t bytes);
int xuanyuan_tas_reg_update(void *chip, uint32_t address, uint8_t mask, uint8_t value);

#ifdef __cplusplus
}
#endif
#endif
