// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "XuanyuanAudioAbi.h"

enum XuanyuanAudioRoute : uint32_t {
    XuanyuanRouteSpeaker = XuanyuanAudioRouteSpeaker,
    XuanyuanRouteReceiver = XuanyuanAudioRouteReceiver,
};

struct XuanyuanSpeakerAmp;
int xuanyuan_speaker_acquire(XuanyuanSpeakerAmp *&, uint32_t route = XuanyuanRouteSpeaker);
int xuanyuan_speaker_set_route(XuanyuanSpeakerAmp *, uint32_t route);
int xuanyuan_speaker_set_dvc_voice(XuanyuanSpeakerAmp *, bool voiceMode);
uint32_t xuanyuan_speaker_route(const XuanyuanSpeakerAmp *);
int xuanyuan_speaker_power(XuanyuanSpeakerAmp *, bool enable);
void xuanyuan_speaker_release(XuanyuanSpeakerAmp *&);
