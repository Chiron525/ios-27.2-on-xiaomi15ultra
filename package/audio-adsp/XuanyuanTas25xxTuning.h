/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_TAS25XX_TUNING_H
#define XUANYUAN_TAS25XX_TUNING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XuanyuanTasChannels = 2 };

typedef struct {
    const uint8_t *bytes;
    size_t length;
} XuanyuanTasBlock;

typedef struct {
    XuanyuanTasBlock pre_power_up, post_power_up, pre_power_down, post_power_down;
} XuanyuanTasProfile;

typedef struct {
    XuanyuanTasBlock reset, init, mute;
    XuanyuanTasBlock rx_format, feedback_format;
    XuanyuanTasBlock pre_power_up, post_power_up, pre_power_down, post_power_down;
    XuanyuanTasProfile voice_profile;
    uint32_t power_register;
    uint8_t power_value;
} XuanyuanTasTuning;

typedef struct {
    void *cookie;
    int (*write)(void *cookie, uint32_t address, const uint8_t *bytes, size_t length);
    int (*update)(void *cookie, uint32_t address, uint8_t mask, uint8_t value);
    void (*delay_ms)(void *cookie, uint32_t milliseconds);
} XuanyuanTasIo;

enum { XuanyuanTasInvalid = -1, XuanyuanTasUnsupported = -2, XuanyuanTasIoFailed = -3 };

/* Borrows the firmware bytes. The caller keeps the checked ODM blob alive through playback. */
int xuanyuan_tas_open(const uint8_t *data, size_t length, XuanyuanTasTuning tuning[XuanyuanTasChannels]);
/* Validates the entire block before emitting any register operation. */
int xuanyuan_tas_apply(XuanyuanTasBlock block, const XuanyuanTasIo *io);

#ifdef __cplusplus
}
#endif
#endif
