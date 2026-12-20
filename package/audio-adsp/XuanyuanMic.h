// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include "XuanyuanAudioDma.h"

struct XuanyuanMic;

struct XuanyuanMicHost {
    void *context;
    // Send returns 0 on success, 1 on backpressure, or a negative error.
    int (*sendGpr)(void *, const uint8_t *, uint32_t);
    int (*serviceLink)(void *);
    bool (*linkUp)(void *);
    int (*voteVrm)(void *, uint32_t address, uint32_t mv, uint32_t mode, bool enable);
    uint32_t vrmLdob15, vrmLdoi2, vrmBobb1;
};

// All entry points and host callbacks run on the ADSP thread.
XuanyuanMic *xuanyuan_mic_create(const XuanyuanMicHost &, const XuanyuanAudioDmaBuffer &);
bool xuanyuan_mic_receive(XuanyuanMic &, const uint8_t *, uint32_t);
void xuanyuan_mic_poll(XuanyuanMic &);
void xuanyuan_mic_shutdown(XuanyuanMic &);
