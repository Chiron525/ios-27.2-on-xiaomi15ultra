// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

struct XuanyuanAudioDmaBuffer {
    uint8_t *cpu;
    uint64_t dsp;
};

int xuanyuan_audio_dma_prepare(XuanyuanAudioDmaBuffer &);
int xuanyuan_audio_dma_start();
uint32_t xuanyuan_audio_dma_last_rc();
int xuanyuan_audio_dma_publish(uint32_t offset, uint32_t bytes);
int xuanyuan_audio_dma_invalidate(uint32_t offset, uint32_t bytes);
bool xuanyuan_audio_dma_faulted();
int xuanyuan_audio_dma_stop(bool graphDrained, bool dspAvailable);
void xuanyuan_audio_dma_close();
