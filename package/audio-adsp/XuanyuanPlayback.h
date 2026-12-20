// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "AudioSequence.h"

enum XuanyuanSpeakerAction {
    XuanyuanPrepareSpeaker,
    XuanyuanPowerSpeakerUp,
    XuanyuanPowerSpeakerDown,
    XuanyuanReleaseSpeaker,
};

constexpr uint32_t XuanyuanPlaybackBytes = 32 * 1024;
constexpr uint32_t XuanyuanMicDmaOffset = 32 * 1024;
constexpr uint32_t XuanyuanMicDmaBytes = 16 * 1024;
constexpr uint32_t XuanyuanAudioDmaTotalBytes = XuanyuanPlaybackBytes + XuanyuanMicDmaBytes; // 48 KiB
constexpr uint32_t XuanyuanMicPeriodFrames = 480u; // 10 ms at 48 kHz mono
constexpr uint32_t XuanyuanMicPeriodBytes = XuanyuanMicPeriodFrames * sizeof(int16_t);
constexpr uint32_t XuanyuanMicSlotStride = 1024u; // cache-line aligned
constexpr uint32_t XuanyuanMicSlots = 8u;
constexpr uint32_t XuanyuanMicDepth = 4u;
static_assert(XuanyuanMicDmaOffset == XuanyuanPlaybackBytes &&
              XuanyuanMicDepth <= XuanyuanMicSlots &&
              XuanyuanMicPeriodBytes <= XuanyuanMicSlotStride &&
              XuanyuanMicSlots * XuanyuanMicSlotStride <= XuanyuanMicDmaBytes);
constexpr uint32_t XuanyuanPlaybackRate = 48000;
constexpr uint32_t XuanyuanPeriodFrames = 240;
constexpr uint32_t XuanyuanPeriodSamples = XuanyuanPeriodFrames * 2;

struct XuanyuanPlayback {
    ArSeq sequence;
    ArPump pump;
    uint8_t *memory;
    uint64_t address;
    uint32_t expectedSource;
    void *context;
    // The DMA owner publishes CPU writes before giving the region to the DSP.
    int (*publish)(void *context, uint32_t offset, uint32_t bytes);
    int (*speaker)(void *context, XuanyuanSpeakerAction);
    int (*startDma)();
    int (*stopDma)(bool graphDrained, bool dspAvailable);
    bool audible, pumping;
};

int xuanyuan_playback_init(XuanyuanPlayback &, uint8_t *memory, uint64_t dspAddress, uint32_t port, uint32_t token,
                           bool audible, void *context, decltype(XuanyuanPlayback::publish), decltype(XuanyuanPlayback::speaker),
                           decltype(XuanyuanPlayback::startDma), decltype(XuanyuanPlayback::stopDma),
                           bool manageClock = true);
uint32_t xuanyuan_playback_next(XuanyuanPlayback &, uint8_t *packet, uint32_t capacity);
int xuanyuan_playback_receive(XuanyuanPlayback &, const uint8_t *packet, uint32_t bytes);
int xuanyuan_playback_start_pcm(XuanyuanPlayback &);
void xuanyuan_playback_stop_pcm(XuanyuanPlayback &);
uint32_t xuanyuan_playback_write(XuanyuanPlayback &, const int16_t samples[XuanyuanPeriodSamples],
                                 uint8_t *packet, uint32_t capacity, uint32_t nowMs);
void xuanyuan_playback_tone(uint32_t period, int16_t samples[XuanyuanPeriodSamples]);
