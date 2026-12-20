/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "XuanyuanTas25xxBus.h"
#ifdef KERNEL
#include <sys/systm.h>
#else
#include <string.h>
#endif

enum { PageSelect = 0, BookSelect = 127, PageBytes = 128 };

static int transfer(XuanyuanTasChip *chip, const uint8_t *write, size_t nwrite, uint8_t *read, size_t nread)
{
    int rc = chip->bus->transfer(chip->bus->cookie, chip->slave, write, nwrite, read, nread);
    if (rc) chip->selected = 0;
    return rc;
}

static int selectRegister(XuanyuanTasChip *chip, uint32_t address)
{
    uint8_t book = address >> 15, page = (address >> 7) & 0xff;
    if (!chip->selected || book != chip->book) {
        uint8_t pageZero[] = {PageSelect, 0};
        uint8_t changeBook[] = {BookSelect, book};
        int rc = transfer(chip, pageZero, sizeof(pageZero), 0, 0);
        if (!rc) rc = transfer(chip, changeBook, sizeof(changeBook), 0, 0);
        if (rc) return rc;
        chip->book = book;
        chip->page = 0;
        chip->selected = 1;
    }
    if (page != chip->page) {
        uint8_t changePage[] = {PageSelect, page};
        int rc = transfer(chip, changePage, sizeof(changePage), 0, 0);
        if (rc) return rc;
        chip->page = page;
    }
    return 0;
}

static int validRange(const XuanyuanTasChip *chip, uint32_t address, size_t bytes)
{
    if (!chip || !chip->bus || !chip->bus->transfer || chip->slave >= 0x80) return 0;
    const uint32_t reg = address & (PageBytes - 1);
    return address < (1u << 23) && reg && bytes && bytes <= PageBytes - reg &&
        ((address >> 7 & 0xff) || reg + bytes <= BookSelect);
}

int xuanyuan_tas_reg_read(XuanyuanTasChip *chip, uint32_t address, uint8_t *value)
{
    if (!value || !validRange(chip, address, 1)) return -1;
    int rc = selectRegister(chip, address);
    if (rc) return rc;
    const uint8_t reg = address & (PageBytes - 1);
    return transfer(chip, &reg, 1, value, 1);
}

int xuanyuan_tas_reg_write(void *context, uint32_t address, const uint8_t *value, size_t bytes)
{
    XuanyuanTasChip *chip = context;
    if (!value || !validRange(chip, address, bytes)) return -1;
    int rc = selectRegister(chip, address);
    if (rc) return rc;
    uint8_t message[PageBytes + 1];
    message[0] = address & (PageBytes - 1);
    memcpy(message + 1, value, bytes);
    rc = transfer(chip, message, bytes + 1, 0, 0);
    if (address == 1) chip->selected = 0;  /* SWRST can reset the book and page selectors. */
    return rc;
}

int xuanyuan_tas_reg_update(void *context, uint32_t address, uint8_t mask, uint8_t value)
{
    uint8_t before;
    int rc = xuanyuan_tas_reg_read(context, address, &before);
    if (rc) return rc;
    const uint8_t after = (before & (uint8_t)~mask) | (value & mask);
    return after == before ? 0 : xuanyuan_tas_reg_write(context, address, &after, 1);
}
