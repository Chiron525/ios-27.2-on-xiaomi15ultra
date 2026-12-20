// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XuanyuanTorchState {
    uint32_t found, apid, owner, type, subtype, ready, writable, lit, level, ma, code;
    uint32_t mod_en, led_en, it0, it3, st1, st2, rt, alarm_stage;
    int32_t temp_cc;
    uint32_t overheated, broken, sets, faults, timeouts;
} XuanyuanTorchState;

enum XuanyuanTorchMethod {
    XuanyuanTorchMethodGetState = 0,
    XuanyuanTorchMethodSetLevel = 1,
};

void xuanyuan_torch_init(void);
int xuanyuan_torch_set_level(uint32_t permille, uint32_t *applied_out);
void xuanyuan_torch_get_state(XuanyuanTorchState *out);
void xuanyuan_torch_quiesce(void);

#ifdef __cplusplus
}
#endif
