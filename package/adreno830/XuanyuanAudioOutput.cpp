// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "XuanyuanAudioAbi.h"
#include "XuanyuanAudioOutput.h"
#include "XuanyuanPlayback.h"
#include "XuanyuanHaptic.h"

extern "C" void xuanyuanAudioServiceInit() __asm__("__GLOBAL__sub_I_XuanyuanAudioService.cpp");
extern "C" void xuanyuan_audio_service_start(bool hapticReady);
extern "C" volatile int32_t xuanyuan_audio_service[8];
extern "C" kmod_info_t g_kernel_kmod_info;

namespace {
constexpr uint32_t kRate = XUANYUAN_AUDIO_RATE;
constexpr uint32_t kOutChannels = XUANYUAN_AUDIO_OUT_CHANNELS;
constexpr uint32_t kInChannels = XUANYUAN_AUDIO_IN_CHANNELS;
constexpr uint32_t kPeriodFrames = XUANYUAN_AUDIO_PERIOD_FRAMES;
constexpr uint32_t kPeriodSamples = XuanyuanPeriodSamples;
constexpr uint32_t kPeriodBytes = kPeriodSamples * sizeof(int16_t);
constexpr uint32_t kRingFrames = XUANYUAN_AUDIO_RING_FRAMES;
constexpr uint32_t kRefRingFrames = XUANYUAN_AUDIO_REF_RING_FRAMES;
constexpr size_t kRefBytes = kRefRingFrames * kOutChannels * sizeof(int16_t);
constexpr size_t kHapticBytes = XUANYUAN_AUDIO_HAPTIC_RING_FRAMES * sizeof(int16_t);
constexpr uint32_t kLeadFrames = 60 * kPeriodFrames; // 300 ms
constexpr int64_t kDriftLimit = 3 * int64_t(kPeriodFrames);

struct Output {
    IOLock *lock;
    IOBufferMemoryDescriptor *controlMem;
    IOBufferMemoryDescriptor *outMem;
    IOBufferMemoryDescriptor *inMem;
    XuanyuanAudioControl *ctl;
    int16_t *out, *in, *ref, *haptic;
    IOBufferMemoryDescriptor *refMem, *hapticMem;
    uint32_t generation, inGeneration;
    uint32_t want;
    uint64_t stopAtMach, inStopAtMach;
    int64_t baseLead;
    bool baseLeadSet;
} output;

uint64_t divShl32(uint64_t a, uint64_t d)
{
    if (!d) return 0;
    uint64_t q = a / d;
    uint64_t r = a % d;
    for (int i = 0; i < 32; ++i) {
        const bool carry = (r >> 63) != 0;
        r <<= 1;
        q <<= 1;
        if (carry || r >= d) {
            r -= d;
            q |= 1;
        }
    }
    return q;
}

uint64_t framesNow()
{
    const uint64_t now = mach_absolute_time();
    const uint64_t anchor = output.ctl->out_anchor_host;
    return now > anchor ? divShl32(now - anchor, output.ctl->ticks_per_frame_q32) : 0;
}
uint32_t inputGenerationLocked()
{
    if (output.want & XuanyuanAudioInputRunning) return output.inGeneration;
    if (output.inStopAtMach) {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time() - output.inStopAtMach, &ns);
        if (ns < 150000000ULL) return output.inGeneration;
    }
    return 0;
}

void resetRefLocked()
{
    const uint32_t seq = __atomic_load_n(&output.ctl->ref_seq, __ATOMIC_RELAXED);
    __atomic_exchange_n(&output.ctl->ref_seq, seq | 1u, __ATOMIC_ACQ_REL);
    for (uint32_t i = 0; i < kRefRingFrames * kOutChannels; ++i)
        __atomic_store_n(&output.ref[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&output.ctl->ref_written, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&output.ctl->ref_seq, (seq + 2u) & ~1u, __ATOMIC_RELEASE);
}

void formatAudioDiag(char *line, size_t size)
{
    const auto *control = output.ctl;
    if (!control) {
        snprintf(line, size, "state=0x0");
        return;
    }
    const auto *base = reinterpret_cast<const uint8_t *>(control);
    const auto *diag = reinterpret_cast<const XuanyuanAudioDiag *>(base + XUANYUAN_AUDIO_DIAG_OFFSET);
    const auto *probe = reinterpret_cast<const XuanyuanAudioProbe *>(base + XUANYUAN_AUDIO_PROBE_OFFSET);
    const auto *mic = reinterpret_cast<const XuanyuanAudioMicDiag *>(base + XUANYUAN_AUDIO_MIC_DIAG_OFFSET);
    const uint32_t halErrors = probe->err_count;
    snprintf(line, size,
        "loads=%u start=%u writes=%u mix_peak=%u state=0x%x out_frames=%llu in_written=%llu in_frames=%llu "
        "hal_in_starts=%u hal_in_stops=%u hal_in_reads=%u hal_in_frames=%u hal_in_peak=%u hal_in_last_peak=%u "
        "hal_in_nz=%llu hal_in_ur=%u hal_in_or=%u mic_active=%u mic_starts=%u mic_stops=%u mic_err=%u "
        "mic_fail=%u mic_wcd=%u mic_chip=0x%08x mic_var=%u mic_prm=0x%x mic_swr=0x%x mic_periods=%u "
        "mic_bad=%u mic_short=%u mic_peak=%u mic_last_peak=%u mic_nz=%llu mic_in_flight=%u "
        "dma_rc=%u vrm=0x%x/0x%x/0x%x hal_err=%u/0x%x/%d mic_down=0x%x mic_gpr=0x%x/0x%x "
        "obj_mask=0x%x dev_starts=%u/%u/%u/%u va_pt=0x%x/0x%x"
        " route=%u/%u/%u/%u ref=%u/%u/%u/%u/%llu/%u/%u"
        " out_late=%u gaps=%u ovl=%u ahead=%d..%d iof=%u"
        " voice_spk=%u clips=%u",
        diag->loads, probe->start_calls, diag->writes, diag->mix_peak, control->state,
        (unsigned long long)control->out_frames,
        (unsigned long long)__atomic_load_n(&control->in_written, __ATOMIC_ACQUIRE),
        (unsigned long long)control->in_frames, mic->hal_in_start_calls, mic->hal_in_stop_calls,
        mic->hal_in_reads, mic->hal_in_frames, mic->hal_in_peak, mic->hal_in_last_peak,
        (unsigned long long)mic->hal_in_nonzero, mic->hal_in_underruns, mic->hal_in_overruns,
        mic->mic_active, mic->mic_starts, mic->mic_stops, mic->mic_errors, mic->mic_step_fail,
        mic->mic_wcd_dev, mic->mic_wcd_chip_id, mic->mic_wcd_variant, mic->mic_prm_mask, mic->mic_swr_ver,
        mic->mic_periods, mic->mic_bad_periods, mic->mic_short_periods, mic->mic_peak,
        mic->mic_last_peak, (unsigned long long)mic->mic_nonzero, mic->mic_in_flight,
        mic->dma_last_rc, mic->vrm_ldob15, mic->vrm_ldoi2, mic->vrm_bobb1,
        halErrors, halErrors ? probe->err_sel[0] : 0u, halErrors ? probe->err_rc[0] : 0,
        mic->mic_down_mask, mic->mic_last_gpr_op, mic->mic_last_gpr_st,
        __atomic_load_n(&probe->obj_mask, __ATOMIC_RELAXED),
        __atomic_load_n(&probe->hal_dev_tran[0], __ATOMIC_RELAXED),
        __atomic_load_n(&probe->hal_dev_tran[1], __ATOMIC_RELAXED),
        __atomic_load_n(&probe->hal_dev_tran[2], __ATOMIC_RELAXED),
        __atomic_load_n(&probe->hal_dev_tran[3], __ATOMIC_RELAXED),
        __atomic_load_n(&probe->hal_dout_id, __ATOMIC_RELAXED),
        __atomic_load_n(&probe->hal_sout_id, __ATOMIC_RELAXED),
        __atomic_load_n(&control->target_route, __ATOMIC_ACQUIRE),
        __atomic_load_n(&control->active_route, __ATOMIC_ACQUIRE),
        __atomic_load_n(&control->route_switches, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->route_switch_errors, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->hal_ref_reads, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->hal_ref_frames, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->hal_ref_peak, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->hal_ref_last_peak, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&mic->hal_ref_nonzero, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->kern_ref_periods, __ATOMIC_RELAXED),
        __atomic_load_n(&mic->kern_ref_nonzero_periods, __ATOMIC_RELAXED),
        __atomic_load_n(&control->out_late, __ATOMIC_RELAXED),
        __atomic_load_n(&diag->gaps, __ATOMIC_RELAXED),
        __atomic_load_n(&diag->overlaps, __ATOMIC_RELAXED),
        __atomic_load_n(&diag->ahead_min, __ATOMIC_RELAXED),
        __atomic_load_n(&diag->ahead_max, __ATOMIC_RELAXED),
        __atomic_load_n(&diag->io_frames, __ATOMIC_RELAXED),
        __atomic_load_n(&control->speaker_voice_mode, __ATOMIC_RELAXED),
        __atomic_load_n(&control->limiter_clips, __ATOMIC_RELAXED));
}
} // namespace

static int xuanyuan_audio_diag_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    char line[1280];
    formatAudioDiag(line, sizeof(line));
    return sysctl_handle_string(oidp, line, sizeof(line), req);
}

static int xuanyuan_audio_unknown_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    char line[1024];
    const auto *control = output.ctl;
    if (!control) {
        snprintf(line, sizeof(line), "uninitialized");
    } else {
        const auto *base = reinterpret_cast<const uint8_t *>(control);
        const auto *diag = reinterpret_cast<const XuanyuanAudioDiag *>(base + XUANYUAN_AUDIO_DIAG_OFFSET);
        const auto *probe = reinterpret_cast<const XuanyuanAudioProbe *>(base + XUANYUAN_AUDIO_PROBE_OFFSET);
        const uint32_t unknown = __atomic_load_n(&diag->count, __ATOMIC_ACQUIRE);
        const uint32_t err_count = __atomic_load_n(&probe->err_count, __ATOMIC_RELAXED);
        const uint32_t err_sel0 = err_count ? probe->err_sel[0] : 0u;
        const int32_t err_code0 = err_count ? probe->err_rc[0] : 0;
        int off = snprintf(line, sizeof(line), "count=%u err=%u/0x%08x/%d", unknown, err_count, err_sel0, err_code0);
        if (off < 0 || size_t(off) >= sizeof(line)) {
            line[0] = '\0';
        } else {
            const auto printable = [](uint32_t byte) {
                byte &= 0xffu;
                return byte >= 0x20 && byte <= 0x7e ? char(byte) : '?';
            };
            const uint32_t count = unknown < XUANYUAN_AUDIO_DIAG_SLOTS ? unknown : XUANYUAN_AUDIO_DIAG_SLOTS;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t s = diag->selector[i];
                const uint32_t where = diag->where[i];
                const size_t remaining = sizeof(line) - size_t(off);
                const int written = snprintf(line + off, remaining, " %u:%c:%u:%c%c%c%c(0x%08x)",
                    where >> 24, printable(where >> 16), where & 0xffffu,
                    printable(s >> 24), printable(s >> 16), printable(s >> 8), printable(s), s);
                if (written < 0 || size_t(written) >= remaining) {
                    line[off] = '\0';
                    break;
                }
                off += written;
            }
        }
    }
    return sysctl_handle_string(oidp, line, sizeof(line), req);
}

SYSCTL_DECL(_kern);
#if XNU_KERNEL_PRIVATE
// The native XNU recipe enables permanent startup OIDs. This driver registers at runtime.
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_audio_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, xuanyuan_audio_diag_sysctl, "A", "Xuanyuan audio & mic diagnostics");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_audio_unknown, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, xuanyuan_audio_unknown_sysctl, "A", "Xuanyuan audio unknown HAL selectors");
#else
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_audio_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, xuanyuan_audio_diag_sysctl, "A", "Xuanyuan audio & mic diagnostics");
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_audio_unknown, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, xuanyuan_audio_unknown_sysctl, "A", "Xuanyuan audio unknown HAL selectors");
#endif

extern "C" IOBufferMemoryDescriptor *xuanyuan_audio_memory(uint32_t type)
{
    IOBufferMemoryDescriptor *m = nullptr;
    if (type == XuanyuanAudioMemoryControl) m = output.controlMem;
    else if (type == XuanyuanAudioMemoryOutput) m = output.outMem;
    else if (type == XuanyuanAudioMemoryInput) m = output.inMem;
    else if (type == XuanyuanAudioMemoryRef) m = output.refMem;
    else if (type == XuanyuanAudioMemoryHaptic) m = output.hapticMem;
    if (m) m->retain();
    return m;
}

extern "C" int xuanyuan_audio_set_route(uint32_t route)
{
    if (route > XuanyuanAudioRouteReceiver) return EINVAL;
    if (!output.ctl) return ENXIO;
    __atomic_store_n(&output.ctl->target_route, route, __ATOMIC_RELEASE);
    return 0;
}

uint32_t xuanyuan_audio_output_target_route()
{
    return output.ctl ? __atomic_load_n(&output.ctl->target_route, __ATOMIC_ACQUIRE) : XuanyuanAudioRouteSpeaker;
}

bool xuanyuan_audio_input_running()
{
    return output.ctl && (__atomic_load_n(&output.ctl->state, __ATOMIC_ACQUIRE) & XuanyuanAudioInputRunning) != 0;
}

void xuanyuan_audio_output_note_voice_mode(bool active)
{
    if (output.ctl)
        __atomic_store_n(&output.ctl->speaker_voice_mode, active ? 1u : 0u, __ATOMIC_RELEASE);
}

void xuanyuan_audio_output_note_route_switch(uint32_t route, int rc)
{
    if (!output.ctl) return;
    if (rc) {
        __atomic_add_fetch(&xuanyuan_audio_mic_diag()->route_switch_errors, 1u, __ATOMIC_RELAXED);
    } else if (__atomic_load_n(&output.ctl->active_route, __ATOMIC_RELAXED) != route) {
        __atomic_add_fetch(&output.ctl->route_switches, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&output.ctl->active_route, route, __ATOMIC_RELEASE);
    }
}

void xuanyuan_audio_ref_reset()
{
    IOLockLock(output.lock);
    resetRefLocked();
    IOLockUnlock(output.lock);
}

void xuanyuan_audio_ref_push(const int16_t *samples, uint32_t frames, bool nonzero, uint32_t generation)
{
    IOLockLock(output.lock);
    // An old ADSP period can finish processing after StartOutput resets the ring.
    if (generation == output.generation && (output.want & XuanyuanAudioOutputRunning)) {
        const uint64_t head = __atomic_load_n(&output.ctl->ref_written, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < frames; ++i) {
            const uint32_t dst = uint32_t((head + i) % kRefRingFrames) * kOutChannels;
            for (uint32_t ch = 0; ch < kOutChannels; ++ch)
                __atomic_store_n(&output.ref[dst + ch], samples[i * kOutChannels + ch], __ATOMIC_RELAXED);
        }
        __atomic_store_n(&output.ctl->ref_written, head + frames, __ATOMIC_RELEASE);
        auto *mic = xuanyuan_audio_mic_diag();
        __atomic_add_fetch(&mic->kern_ref_periods, 1u, __ATOMIC_RELAXED);
        if (nonzero) __atomic_add_fetch(&mic->kern_ref_nonzero_periods, 1u, __ATOMIC_RELAXED);
    }
    IOLockUnlock(output.lock);
}

extern "C" int xuanyuan_audio_request(uint32_t selector)
{
    if (!output.lock || !output.ctl) return ENXIO;
    bool stopped = false;
    IOLockLock(output.lock);
    if (selector == XuanyuanAudioStartOutput) {
        if (!(output.want & XuanyuanAudioOutputRunning)) {
            output.want |= XuanyuanAudioOutputRunning;
            output.stopAtMach = 0;
            output.baseLeadSet = false;
            if (++output.generation == 0) ++output.generation;
            memset(output.out, 0, kRingFrames * kOutChannels * sizeof(int16_t));
            output.ctl->out_frames = 0;
            resetRefLocked();
            __atomic_or_fetch(&output.ctl->state, XuanyuanAudioOutputRunning, __ATOMIC_ACQ_REL);
        }
    } else if (selector == XuanyuanAudioStopOutput) {
        if (output.want & XuanyuanAudioOutputRunning) {
            output.want &= ~XuanyuanAudioOutputRunning;
            output.stopAtMach = mach_absolute_time();
            __atomic_and_fetch(&output.ctl->state, ~XuanyuanAudioOutputRunning, __ATOMIC_ACQ_REL);
            stopped = true;
        }
    } else if (selector == XuanyuanAudioStartInput) {
        if (!(output.want & XuanyuanAudioInputRunning)) {
            output.want |= XuanyuanAudioInputRunning;
            output.inStopAtMach = 0;
            if (++output.inGeneration == 0) ++output.inGeneration;
            const uint32_t seq = output.ctl->in_seq;
            __atomic_exchange_n(&output.ctl->in_seq, seq | 1u, __ATOMIC_ACQ_REL);
            __atomic_and_fetch(&output.ctl->state, ~XuanyuanAudioInputReady, __ATOMIC_ACQ_REL);
            memset(output.in, 0, kRingFrames * kInChannels * sizeof(int16_t));
            output.ctl->in_frames = 0;
            __atomic_store_n(&output.ctl->in_written, 0, __ATOMIC_RELEASE);
            output.ctl->in_late = 0;
            output.ctl->in_anchor_host = mach_absolute_time();
            __atomic_store_n(&output.ctl->in_seq, (seq + 2u) & ~1u, __ATOMIC_RELEASE);
            __atomic_or_fetch(&output.ctl->state, XuanyuanAudioInputRunning, __ATOMIC_ACQ_REL);
        }
    } else if (selector == XuanyuanAudioStopInput) {
        if (output.want & XuanyuanAudioInputRunning) {
            output.want &= ~XuanyuanAudioInputRunning;
            output.inStopAtMach = mach_absolute_time();
            __atomic_and_fetch(&output.ctl->state, ~XuanyuanAudioInputRunning, __ATOMIC_ACQ_REL);
            stopped = true;
        }
    }
    IOLockUnlock(output.lock);
    if (stopped) xuanyuan_audio_output_diag_dump();
    return 0;
}

int xuanyuan_audio_output_publish()
{
    for (unsigned i = 0; i < 600 && !IOService::getPlatform(); ++i) IOSleep(50);
    if (!IOService::getPlatform()) return ENXIO;

    output.lock = IOLockAlloc();
    if (!output.lock) return ENOMEM;

    const IOOptionBits shared = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
    output.controlMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096, 4096);
    output.outMem = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, shared, kRingFrames * kOutChannels * sizeof(int16_t), 4096);
    output.inMem = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, shared, kRingFrames * kInChannels * sizeof(int16_t), 4096);
    output.refMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRefBytes, 4096);
    if (output.controlMem && output.outMem && output.inMem && output.refMem) {
        output.ctl = static_cast<XuanyuanAudioControl *>(output.controlMem->getBytesNoCopy());
        output.out = static_cast<int16_t *>(output.outMem->getBytesNoCopy());
        output.in = static_cast<int16_t *>(output.inMem->getBytesNoCopy());
        output.ref = static_cast<int16_t *>(output.refMem->getBytesNoCopy());
    }
    if (!output.ctl || !output.out || !output.in || !output.ref) {
        if (output.refMem) output.refMem->release();
        if (output.inMem) output.inMem->release();
        if (output.outMem) output.outMem->release();
        if (output.controlMem) output.controlMem->release();
        IOLockFree(output.lock);
        output = {};
        return ENOMEM;
    }

    memset(output.ctl, 0, 4096);
    memset(output.out, 0, kRingFrames * kOutChannels * sizeof(int16_t));
    memset(output.in, 0, kRingFrames * kInChannels * sizeof(int16_t));
    memset(output.ref, 0, kRefBytes);
    memset(xuanyuan_audio_mic_diag(), 0, sizeof(XuanyuanAudioMicDiag));

    mach_timebase_info_data_t tb;
    clock_timebase_info(&tb);
    XuanyuanAudioControl *c = output.ctl;
    c->rate = kRate;
    c->out_channels = kOutChannels;
    c->in_channels = kInChannels;
    c->period_frames = kPeriodFrames;
    c->ring_frames = kRingFrames;
    c->lead_frames = kLeadFrames;
    c->ticks_per_frame_q32 = divShl32(1000000000ULL * uint64_t(tb.denom), uint64_t(kRate) * uint64_t(tb.numer));
    c->out_anchor_host = mach_absolute_time();
    c->in_anchor_host = c->out_anchor_host;
    c->version = XUANYUAN_AUDIO_VERSION;
    c->state = XuanyuanAudioOutputReady;
    __atomic_store_n(&c->magic, XUANYUAN_AUDIO_MAGIC, __ATOMIC_RELEASE);

    kprintf("XGPU XADSP NATIVE publish step=premod\n");
    auto *mod = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!mod) return ENXIO;
    xuanyuanAudioServiceInit();
    if (OSMetaClass::postModLoad(mod) != kOSReturnSuccess) return ENXIO;
    static bool diagRegistered = false;
    if (!diagRegistered) {
        sysctl_register_oid(&sysctl__kern_xuanyuan_audio_diag);
        sysctl_register_oid(&sysctl__kern_xuanyuan_audio_unknown);
        diagRegistered = true;
    }
    // Haptic allocation and initialization are independent of the local audio routes.
    output.hapticMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kHapticBytes, 4096);
    if (output.hapticMem) {
        output.haptic = static_cast<int16_t *>(output.hapticMem->getBytesNoCopy());
        if (output.haptic) {
            memset(output.haptic, 0, kHapticBytes);
        } else {
            output.hapticMem->release();
            output.hapticMem = nullptr;
        }
    }
    const bool hapticReady = xuanyuan_haptic_init(output.ctl, output.haptic) == 0;
    xuanyuan_audio_service_start(hapticReady);
    return 0;
}

uint32_t xuanyuan_audio_input_generation()
{
    if (!output.lock || !output.ctl) return 0;
    IOLockLock(output.lock);
    const uint32_t generation = inputGenerationLocked();
    IOLockUnlock(output.lock);
    return generation;
}

bool xuanyuan_audio_input_active(uint32_t generation)
{
    return generation != 0 && generation == xuanyuan_audio_input_generation();
}

void xuanyuan_audio_input_set_ready(bool ready)
{
    (void)xuanyuan_audio_input_set_ready(ready, 0);
}

bool xuanyuan_audio_input_set_ready(bool ready, uint32_t generation)
{
    if (!output.ctl) return false;
    IOLockLock(output.lock);
    const bool current = !generation || generation == inputGenerationLocked();
    if (current) {
        if (ready) __atomic_or_fetch(&output.ctl->state, XuanyuanAudioInputReady, __ATOMIC_RELEASE);
        else __atomic_and_fetch(&output.ctl->state, ~XuanyuanAudioInputReady, __ATOMIC_RELEASE);
    }
    IOLockUnlock(output.lock);
    return current;
}

XuanyuanAudioMicDiag *xuanyuan_audio_mic_diag()
{
    return output.ctl ? reinterpret_cast<XuanyuanAudioMicDiag *>(reinterpret_cast<uint8_t *>(output.ctl) +
                                                               XUANYUAN_AUDIO_MIC_DIAG_OFFSET) : nullptr;
}

void xuanyuan_audio_input_push_frames(const int16_t *samples, uint32_t frames, uint32_t *outPeak, uint32_t *outNonzero)
{
    uint32_t peak = 0, nonzero = 0;
    IOLockLock(output.lock);
    if (inputGenerationLocked() && (__atomic_load_n(&output.ctl->state, __ATOMIC_ACQUIRE) & XuanyuanAudioInputReady)) {
        const uint64_t head = __atomic_load_n(&output.ctl->in_written, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < frames; ++i) {
            const int32_t sample = samples[i];
            const uint32_t magnitude = sample < 0 ? uint32_t(-sample) : uint32_t(sample);
            __atomic_store_n(&output.in[(head + i) % kRingFrames], int16_t(sample), __ATOMIC_RELAXED);
            if (magnitude > peak) peak = magnitude;
            nonzero += sample != 0;
        }
        output.ctl->in_anchor_host = mach_absolute_time();
        output.ctl->in_frames = head + frames;
        __atomic_store_n(&output.ctl->in_written, head + frames, __ATOMIC_RELEASE);
    }
    IOLockUnlock(output.lock);
    if (outPeak) *outPeak = peak;
    if (outNonzero) *outNonzero = nonzero;
}

uint32_t xuanyuan_audio_output_generation()
{
    IOLockLock(output.lock);
    const uint32_t generation = (output.want & XuanyuanAudioOutputRunning) ? output.generation : 0;
    IOLockUnlock(output.lock);
    return generation;
}

bool xuanyuan_audio_output_active(uint32_t generation)
{
    IOLockLock(output.lock);
    bool active = (output.want & XuanyuanAudioOutputRunning) && generation == output.generation;
    if (!active && generation == output.generation && output.stopAtMach) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - output.stopAtMach, &ns);
        if (ns < 200000000ULL) active = true; // 200 ms grace so brief CoreAudio route switches don't bounce amps
    }
    IOLockUnlock(output.lock);
    return active;
}

uint64_t xuanyuan_audio_output_first_period()
{
    return (framesNow() + kPeriodFrames - 1) / kPeriodFrames;
}

bool xuanyuan_audio_output_read_period(uint32_t generation, uint64_t period, int16_t *samples, bool *nonzero)
{
    IOLockLock(output.lock);
    bool active = (output.want & XuanyuanAudioOutputRunning) && generation == output.generation;
    if (!active && generation == output.generation && output.stopAtMach) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - output.stopAtMach, &ns);
        if (ns < 200000000ULL) active = true;
    }
    if (!active) {
        IOLockUnlock(output.lock);
        bzero(samples, kPeriodBytes);
        if (nonzero) *nonzero = false;
        return false;
    }

    const uint32_t at = uint32_t((period * kPeriodFrames) % kRingFrames);
    const uint32_t head = kRingFrames - at < kPeriodFrames ? kRingFrames - at : kPeriodFrames;
    memcpy(samples, output.out + at * kOutChannels, head * kOutChannels * sizeof(int16_t));
    if (head < kPeriodFrames) {
        memcpy(samples + head * kOutChannels, output.out, (kPeriodFrames - head) * kOutChannels * sizeof(int16_t));
    }
    memset(output.out + at * kOutChannels, 0, head * kOutChannels * sizeof(int16_t));
    if (head < kPeriodFrames) {
        memset(output.out, 0, (kPeriodFrames - head) * kOutChannels * sizeof(int16_t));
    }

    uint64_t recent = 0;
    nanoseconds_to_absolutetime(100000000ULL, &recent);
    if ((output.want & XuanyuanAudioOutputRunning) &&
        mach_absolute_time() - output.ctl->out_written_host < recent &&
        output.ctl->out_written < (period + 1) * kPeriodFrames) {
        output.ctl->out_late = output.ctl->out_late + 1;
    }
    output.ctl->out_frames = output.ctl->out_frames + kPeriodFrames;
    IOLockUnlock(output.lock);

    if (nonzero) {
        bool hasSignal = false;
        for (unsigned i = 0; i < kPeriodSamples; ++i) {
            hasSignal |= samples[i] != 0;
        }
        *nonzero = hasSignal;
    }
    return true;
}

void xuanyuan_audio_output_sync(uint64_t nextPeriod, uint64_t donePeriods, uint64_t firstPeriod,
                                uint64_t *adjustedNext)
{
    *adjustedNext = nextPeriod;
    const uint64_t now = framesNow();
    const uint64_t played = donePeriods - firstPeriod;
    const int64_t lead = int64_t(nextPeriod * kPeriodFrames) - int64_t(now);
    if (played < 8) return;
    if (!output.baseLeadSet) {
        output.baseLeadSet = true;
        output.baseLead = lead;
        const int64_t want = lead + 2 * int64_t(kPeriodFrames);
        output.ctl->lead_frames = uint32_t(want < int64_t(kLeadFrames) ? kLeadFrames : want > 24000 ? 24000 : want);
        return;
    }
    const int64_t drift = lead - output.baseLead;
    if (drift > kDriftLimit || drift < -kDriftLimit) {
        *adjustedNext = uint64_t(int64_t(now) + output.baseLead + int64_t(kPeriodFrames) / 2) / kPeriodFrames;
    }
}

void xuanyuan_audio_output_stop_session(uint32_t generation, uint32_t sent, uint32_t completed, uint32_t errors)
{
    (void)generation;
    const auto *diag = reinterpret_cast<const XuanyuanAudioDiag *>(reinterpret_cast<const uint8_t *>(output.ctl) +
                                                                   XUANYUAN_AUDIO_DIAG_OFFSET);
    kprintf("XGPU XADSP HAL diag loads=%u writes=%u mix_peak=%u vol=%u host_clock=%u/%d late=%u ahead=%d..%d skew=%d..%d sent=%u completed=%u errors=%u nz_w=%d/%d\n",
            diag->loads, diag->writes, diag->mix_peak, diag->volume_milli,
            diag->host_clock, diag->host_clock_result, output.ctl->out_late,
            diag->ahead_min, diag->ahead_max, diag->skew_min, diag->skew_max,
            sent, completed, errors, diag->behind_min, diag->behind_max);
}

void xuanyuan_audio_output_diag_dump()
{
    if (!output.ctl) {
        kprintf("XGPU XADSP HAL summary uninitialized svc=%d/%d/%d/%d/%d/%d\n",
                xuanyuan_audio_service[0], xuanyuan_audio_service[1], xuanyuan_audio_service[2],
                xuanyuan_audio_service[3], xuanyuan_audio_service[4], xuanyuan_audio_service[5]);
        return;
    }
    const auto *diag = reinterpret_cast<const XuanyuanAudioDiag *>(reinterpret_cast<const uint8_t *>(output.ctl) +
                                                                   XUANYUAN_AUDIO_DIAG_OFFSET);
    const auto *probe = reinterpret_cast<const XuanyuanAudioProbe *>(reinterpret_cast<const uint8_t *>(output.ctl) +
                                                                     XUANYUAN_AUDIO_PROBE_OFFSET);
    const uint32_t unknown = __atomic_load_n(&diag->count, __ATOMIC_ACQUIRE);
    kprintf("XGPU XADSP HAL summary svc=%d/%d/%d/%d/%d/%d loads=%u writes=%u mix_peak=%u vol=%u host_clock=%u/%d unknown=%u\n",
            xuanyuan_audio_service[0], xuanyuan_audio_service[1], xuanyuan_audio_service[2],
            xuanyuan_audio_service[3], xuanyuan_audio_service[4], xuanyuan_audio_service[5],
            diag->loads, diag->writes, diag->mix_peak, diag->volume_milli,
            diag->host_clock, diag->host_clock_result, unknown);
    kprintf("XGPU XADSP HAL io start=%u zts=%u will=%u beg=%u do=%u frames=%u "
            "obj_mask=0x%x dev_starts=%u/%u/%u/%u va_pt=0x%x/0x%x\n",
            probe->start_calls, probe->hal_devs[0], probe->hal_devs[1],
            probe->hal_devs[2], probe->hal_devs[3], diag->frames_total,
            __atomic_load_n(&probe->obj_mask, __ATOMIC_RELAXED),
            __atomic_load_n(&probe->hal_dev_tran[0], __ATOMIC_RELAXED),
            __atomic_load_n(&probe->hal_dev_tran[1], __ATOMIC_RELAXED),
            __atomic_load_n(&probe->hal_dev_tran[2], __ATOMIC_RELAXED),
            __atomic_load_n(&probe->hal_dev_tran[3], __ATOMIC_RELAXED),
            __atomic_load_n(&probe->hal_dout_id, __ATOMIC_RELAXED),
            __atomic_load_n(&probe->hal_sout_id, __ATOMIC_RELAXED));
    char micLine[1280];
    formatAudioDiag(micLine, sizeof(micLine));
    kprintf("XGPU XADSP MIC %s\n", micLine);
    static uint32_t last_unk_logged = 0;
    const uint32_t count = unknown < XUANYUAN_AUDIO_DIAG_SLOTS ? unknown : XUANYUAN_AUDIO_DIAG_SLOTS;
    if (count < last_unk_logged) last_unk_logged = 0;
    for (uint32_t i = last_unk_logged; i < count; ++i) {
        const uint32_t s = diag->selector[i];
        const uint32_t where = diag->where[i];
        const char scope = char((where >> 16) & 0xff);
        kprintf("XGPU XADSP HAL unknown[%u] obj=%u scope=%c elem=%u sel=%c%c%c%c (0x%08x)\n",
                i, where >> 24, scope ? scope : '?', where & 0xffffu,
                char(s >> 24), char(s >> 16), char(s >> 8), char(s), s);
    }
    last_unk_logged = count;
    if (probe->start_calls == 0) {
        static uint32_t last_tr_count = 0;
        const auto *tr = reinterpret_cast<const XuanyuanAudioTrace *>(reinterpret_cast<const uint8_t *>(output.ctl) +
                                                                      XUANYUAN_AUDIO_TRACE_OFFSET);
        const uint32_t tc = tr->count < XUANYUAN_AUDIO_TRACE_SLOTS ? tr->count : XUANYUAN_AUDIO_TRACE_SLOTS;
        if (tc != last_tr_count) {
            last_tr_count = tc;
            kprintf("XGPU XADSP HAL trace count=%u (err=%u)\n", tc, probe->err_count);
            for (uint32_t i = 0; i < tc && i < 36; i += 4) {
                char line[160];
                int off = 0;
                for (uint32_t j = i; j < i + 4 && j < tc && j < 36; ++j) {
                    const uint32_t s = tr->entry[j][0];
                    const uint32_t info = tr->entry[j][1];
                    const char sc = char((info >> 16) & 0xff);
                    off += snprintf(line + off, sizeof(line) - (size_t)off, "%u:%c:%c%c%c%c%s%s ",
                                    (info >> 24) & 0xff, sc ? sc : '?',
                                    char(s >> 24), char(s >> 16), char(s >> 8), char(s),
                                    (info & 1u) ? "W" : "R", (info & 2u) ? "!" : "");
                }
                kprintf("XGPU XADSP HAL tr[%u]: %s\n", i, line);
            }
        }
    }
}

extern "C" int xuanyuan_audio_read_diag(uint32_t out[16])
{
    if (!out) return -1;
    for (unsigned i = 0; i < 16; ++i) out[i] = 0;
    if (!output.ctl) return 0;
    const auto *diag = reinterpret_cast<const XuanyuanAudioDiag *>(reinterpret_cast<const uint8_t *>(output.ctl) +
                                                                   XUANYUAN_AUDIO_DIAG_OFFSET);
    const auto *probe = reinterpret_cast<const XuanyuanAudioProbe *>(reinterpret_cast<const uint8_t *>(output.ctl) +
                                                                     XUANYUAN_AUDIO_PROBE_OFFSET);
    out[0] = diag->loads;
    out[1] = diag->writes;
    out[2] = diag->mix_peak;
    out[3] = diag->volume_milli;
    out[4] = diag->volume_sets;
    out[5] = diag->frames_total;
    out[6] = diag->count;
    out[7] = probe->start_calls;
    out[8] = probe->err_count;
    out[9] = probe->get_calls;
    out[10] = probe->set_calls;
    out[11] = output.ctl->state;
    out[12] = output.ctl->out_late;
    out[13] = static_cast<uint32_t>(output.ctl->out_frames);
    out[14] = static_cast<uint32_t>(output.ctl->out_written);
    out[15] = probe->err_count ? probe->err_sel[0] : 0u;
    return 1;
}
