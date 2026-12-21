/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_AUDIO_ABI_H
#define XUANYUAN_AUDIO_ABI_H

#include <stdint.h>

#define XUANYUAN_AUDIO_CLASS "XuanyuanAudio"
#define XUANYUAN_AUDIO_MAGIC 0x58415544u /* 'XAUD' */
#define XUANYUAN_AUDIO_VERSION 1u
#define XUANYUAN_AUDIO_RATE 48000u
#define XUANYUAN_AUDIO_OUT_CHANNELS 2u
#define XUANYUAN_AUDIO_IN_CHANNELS 1u
#define XUANYUAN_AUDIO_PERIOD_FRAMES 240u  /* 5 ms, matching XuanyuanPeriodFrames */
#define XUANYUAN_AUDIO_RING_FRAMES 65536u  /* 1.37 s */
#define XUANYUAN_AUDIO_REF_RING_FRAMES 16384u  /* 64 KiB of stereo PCM */

#define XUANYUAN_AUDIO_HAPTIC_RING_FRAMES 8192u

enum {
    XuanyuanAudioMemoryControl = 0,
    XuanyuanAudioMemoryOutput = 1,
    XuanyuanAudioMemoryInput = 2,
    XuanyuanAudioMemoryRef = 3,
    XuanyuanAudioMemoryHaptic = 4,
};

enum {
    XuanyuanAudioStartOutput = 0,
    XuanyuanAudioStopOutput = 1,
    XuanyuanAudioStartInput = 2,
    XuanyuanAudioStopInput = 3,
    XuanyuanAudioSetHostClock = 4,
    XuanyuanAudioSetRoute = 5,
    XuanyuanAudioStartHaptic = 6,
    XuanyuanAudioStopHaptic = 7,
};

enum {
    XuanyuanAudioRouteSpeaker = 0,
    XuanyuanAudioRouteReceiver = 1,
};

enum {
    XuanyuanAudioOutputRunning = 1u << 0,
    XuanyuanAudioInputRunning = 1u << 1,
    XuanyuanAudioOutputReady = 1u << 2,
    XuanyuanAudioInputReady = 1u << 3,
};

typedef struct {
    uint32_t magic, version;
    uint32_t rate, out_channels, in_channels, period_frames, ring_frames, lead_frames;
    volatile uint32_t state;
    uint32_t reserved0;
    uint64_t ticks_per_frame_q32;
    volatile uint64_t out_anchor_host, in_anchor_host;
    volatile uint64_t out_frames, in_frames;
    volatile uint32_t out_late, in_late;
    volatile uint32_t out_seq, in_seq;
    volatile uint64_t out_written;
    volatile uint64_t in_written;
    volatile uint64_t out_written_host;
    volatile uint32_t out_holes;
    volatile uint32_t target_route, active_route, route_switches, ref_seq;
    volatile uint64_t ref_written;
    volatile uint32_t haptic_seq, haptic_state;
    volatile uint64_t haptic_written;
    volatile uint32_t speaker_voice_mode, limiter_clips;
} XuanyuanAudioControl;

#define XUANYUAN_AUDIO_DIAG_OFFSET 2048u
#define XUANYUAN_AUDIO_DIAG_SLOTS 32u

#define XUANYUAN_AUDIO_MIC_DIAG_OFFSET 512u

typedef struct {
    /* Capture driver counters. */
    volatile uint32_t mic_active, mic_starts, mic_stops, mic_errors, mic_step_fail;
    volatile uint32_t mic_wcd_dev, mic_wcd_chip_id, mic_wcd_variant, mic_prm_mask, mic_swr_ver;
    volatile uint32_t mic_periods, mic_bad_periods, mic_short_periods, mic_peak, mic_last_peak, mic_in_flight;
    volatile uint64_t mic_nonzero;

    /* HAL input counters. */
    volatile uint32_t hal_in_start_calls, hal_in_stop_calls, hal_in_reads, hal_in_frames;
    volatile uint32_t hal_in_peak, hal_in_last_peak, hal_in_underruns, hal_in_overruns;
    volatile uint64_t hal_in_nonzero;

    volatile uint32_t dma_last_rc, vrm_ldob15, vrm_ldoi2, vrm_bobb1;
    uint32_t mic_down_mask;
    uint32_t mic_last_gpr_op;
    uint32_t mic_last_gpr_st;
    volatile uint32_t hal_ref_reads, hal_ref_frames, hal_ref_peak, hal_ref_last_peak;
    volatile uint64_t hal_ref_nonzero;
    volatile uint32_t kern_ref_periods, kern_ref_nonzero_periods, route_switch_errors;
} XuanyuanAudioMicDiag;

#ifdef __cplusplus
static_assert(sizeof(XuanyuanAudioControl) <= XUANYUAN_AUDIO_MIC_DIAG_OFFSET, "audio control overlaps mic diagnostics");
static_assert(XUANYUAN_AUDIO_MIC_DIAG_OFFSET + sizeof(XuanyuanAudioMicDiag) <= XUANYUAN_AUDIO_DIAG_OFFSET,
              "mic diagnostics overlap audio diagnostics");
#else
_Static_assert(sizeof(XuanyuanAudioControl) <= XUANYUAN_AUDIO_MIC_DIAG_OFFSET, "audio control overlaps mic diagnostics");
_Static_assert(XUANYUAN_AUDIO_MIC_DIAG_OFFSET + sizeof(XuanyuanAudioMicDiag) <= XUANYUAN_AUDIO_DIAG_OFFSET,
               "mic diagnostics overlap audio diagnostics");
#endif

typedef struct {
    volatile uint32_t count, loads;
    volatile uint32_t selector[XUANYUAN_AUDIO_DIAG_SLOTS], where[XUANYUAN_AUDIO_DIAG_SLOTS];
    volatile uint32_t volume_milli, volume_sets;
    volatile uint32_t mix_peak;
    volatile uint32_t in_misses;
    volatile int32_t ahead_min, ahead_max, behind_min, behind_max;
    volatile uint32_t io_frames, writes;
    volatile uint32_t overlaps, overlap_max;
    volatile uint32_t frames_total, gaps, gap_frames;
    volatile uint32_t interval[6];
    volatile uint64_t last_end, last_host;
    volatile int32_t skew_min, skew_max;
    volatile int32_t io_pri, io_base, io_policy, io_tc, io_pri_min;
    volatile uint32_t io_period, io_computation, io_constraint;
    volatile uint32_t host_clock;
    volatile int32_t host_clock_result;
} XuanyuanAudioDiag;

#define XUANYUAN_AUDIO_TRACE_OFFSET 2560u
#define XUANYUAN_AUDIO_TRACE_SLOTS 128u

typedef struct {
    volatile uint32_t count;
    volatile uint32_t entry[XUANYUAN_AUDIO_TRACE_SLOTS][2];
} XuanyuanAudioTrace;

#define XUANYUAN_AUDIO_PROBE_OFFSET 3600u
#define XUANYUAN_AUDIO_PROBE_MAGIC 0x50524f42u /* 'PROB' */

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t has_calls;
    volatile uint32_t size_calls;
    volatile uint32_t get_calls;
    volatile uint32_t set_calls;
    volatile uint32_t add_calls;
    volatile uint32_t start_calls;
    volatile uint32_t obj_mask;
    volatile uint32_t siso_sz;
    volatile uint32_t exsm_sz;
    volatile uint32_t drte_sz;
    volatile uint32_t err_count;
    volatile uint32_t err_sel[8];
    volatile int32_t err_rc[8];
    volatile uint32_t img_mask;
    volatile uint32_t probe_done;
    volatile int32_t hal_dev_rc;
    volatile uint32_t hal_dev_count;
    volatile uint32_t hal_devs[4];
    volatile uint32_t hal_dev_tran[4];
    volatile int32_t hal_dout_rc;
    volatile uint32_t hal_dout_id;
    volatile int32_t hal_sout_rc;
    volatile uint32_t hal_sout_id;
} XuanyuanAudioProbe;

#endif
