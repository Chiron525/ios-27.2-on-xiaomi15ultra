// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "XuanyuanAudioAbi.h"

int xuanyuan_audio_output_publish();
uint32_t xuanyuan_audio_output_generation();
uint32_t xuanyuan_audio_output_target_route();
bool xuanyuan_audio_input_running();
void xuanyuan_audio_output_note_voice_mode(bool active);
void xuanyuan_audio_output_note_route_switch(uint32_t route, int rc);
void xuanyuan_audio_ref_reset();
void xuanyuan_audio_ref_push(const int16_t *samples, uint32_t frames, bool nonzero, uint32_t generation);
bool xuanyuan_audio_output_active(uint32_t generation);
uint64_t xuanyuan_audio_output_first_period();
bool xuanyuan_audio_output_read_period(uint32_t generation, uint64_t period, int16_t *samples, bool *nonzero);
void xuanyuan_audio_output_sync(uint64_t nextPeriod, uint64_t donePeriods, uint64_t firstPeriod,
                                uint64_t *adjustedNext);
void xuanyuan_audio_output_stop_session(uint32_t generation, uint32_t sent, uint32_t completed, uint32_t errors);
void xuanyuan_audio_output_diag_dump();

uint32_t xuanyuan_audio_input_generation();
bool xuanyuan_audio_input_active(uint32_t generation);
void xuanyuan_audio_input_set_ready(bool ready);
bool xuanyuan_audio_input_set_ready(bool ready, uint32_t generation);
XuanyuanAudioMicDiag *xuanyuan_audio_mic_diag();
void xuanyuan_audio_input_push_frames(const int16_t *samples, uint32_t frames, uint32_t *outPeak, uint32_t *outNonzero);
