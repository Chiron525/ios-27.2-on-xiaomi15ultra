// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef XUANYUAN_HAPTIC_H
#define XUANYUAN_HAPTIC_H

#include <IOKit/IOLocks.h>
#include "XuanyuanAudioAbi.h"

extern "C" IOLock *xuanyuan_spmi_lock(void);

int xuanyuan_haptic_init(XuanyuanAudioControl *control, int16_t *ring);
int xuanyuan_haptic_start();
void xuanyuan_haptic_stop();

#endif
