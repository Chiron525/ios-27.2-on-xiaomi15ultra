// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>

#include "BitI2c.h"
#include "XuanyuanSpeakerAmp.h"
#include "XuanyuanTas25xxBus.h"
#include "XuanyuanTas25xxTuning.h"
#include "XuanyuanTas25xxStock.h"

namespace {
// The earlier xuanyuan TLMM probe measured this aperture. The DT base
// at 0xf000000 precedes the accessible pin registers.
constexpr uint64_t kTlmmPins = 0x0f100000;
constexpr uint32_t kPinBytes = 0x1000;
constexpr uint32_t kMuxDrivePull = 0x1ff, kOutputEnable = 1u << 9;
constexpr uint32_t kEgpioPresent = 1u << 11, kApControl = 1u << 12;
constexpr uint32_t kInput = 1u, kOutput = 2u, kPullUp = 3u;
constexpr uint32_t kTdmMux = 1u << 2, kDrive6mA = 2u << 6, kDrive8mA = 3u << 6;

class Pin {
public:
    explicit Pin(unsigned number) : number_(number) {}
    ~Pin()
    {
        if (modified_) {
            put(0, get(0) & ~kOutputEnable);
            put(4, savedIo_ & kOutput);
            put(0, savedControl_);
            if (get(0) != savedControl_)
                kprintf("XGPU XADSP AMP pin=%u restore_ctl=%08x expected=%08x\n", number_, get(0), savedControl_);
        }
        if (map_) map_->release();
    }
    Pin(const Pin &) = delete;
    Pin &operator=(const Pin &) = delete;

    bool map()
    {
        auto *memory = IODeviceMemory::withRange(kTlmmPins + uint64_t(number_) * kPinBytes, kPinBytes);
        map_ = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (memory) memory->release();
        regs_ = map_ ? reinterpret_cast<volatile uint32_t *>(map_->getVirtualAddress()) : nullptr;
        if (!regs_) return false;
        savedControl_ = get(0);
        savedIo_ = get(4);
        return savedControl_ != UINT32_MAX && savedIo_ != UINT32_MAX;
    }

    bool configure(uint32_t muxDrivePull, bool output, bool high = false)
    {
        control_ = (savedControl_ & ~(kMuxDrivePull | kOutputEnable)) | muxDrivePull;
        // The stock pinctrl sets this bit when selecting an AP function on an eGPIO-capable pad.
        if (savedControl_ & kEgpioPresent) control_ |= kApControl;
        modified_ = true;
        put(0, control_);
        drive(high);
        if (output) put(0, control_ | kOutputEnable);
        const uint32_t mask = kMuxDrivePull | kOutputEnable | kApControl;
        const uint32_t wanted = control_ | (output ? kOutputEnable : 0);
        kprintf("XGPU XADSP AMP pin=%u before_ctl=%08x ctl=%08x io=%08x\n", number_, savedControl_, get(0), get(4));
        return (get(0) & mask) == (wanted & mask);
    }

    void drive(bool high) const { put(4, high ? kOutput : 0); }
    void openDrain(bool release) const { put(0, control_ | (release ? 0 : kOutputEnable)); }
    bool high() const { return get(4) & kInput; }
    void record(const char *phase) const
    {
        kprintf("XGPU XADSP AMP pin=%u phase=%s ctl=%08x io=%08x level=%u\n", number_, phase, get(0), get(4), high());
    }

private:
    uint32_t get(unsigned offset) const { return regs_[offset / 4]; }
    void put(unsigned offset, uint32_t value) const
    {
        regs_[offset / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    unsigned number_;
    IOMemoryMap *map_ = nullptr;
    volatile uint32_t *regs_ = nullptr;
    uint32_t savedControl_ = 0, savedIo_ = 0, control_ = 0;
    bool modified_ = false;
};

class SpeakerBus {
public:
    bool start()
    {
        if (!sda_.map() || !scl_.map() ||
            !sda_.configure(kPullUp, false) || !scl_.configure(kPullUp, false)) return false;
        const pianoaudio::LineIo lines = {this, setSda, setScl, readSda, readScl, delay};
        transfer_.configure(lines, 6, 500);
        delay(nullptr, 60);
        kprintf("XGPU XADSP AMP bus sda=%u scl=%u\n", sda_.high(), scl_.high());
        return sda_.high() && scl_.high();
    }

    static int transfer(void *context, uint8_t slave, const uint8_t *out, size_t outBytes,
                        uint8_t *input, size_t inBytes)
    {
        auto &core = static_cast<SpeakerBus *>(context)->transfer_;
        const auto rc = inBytes ? core.writeRead(slave, out, outBytes, input, inBytes) : core.write(slave, out, outBytes);
        if (rc == pianoaudio::I2c::ok) return 0;
        kprintf("XGPU XADSP AMP i2c addr=0x%02x error=%u byte=%u\n", slave, unsigned(rc), core.failedByte);
        return EIO;
    }

private:
    static void setSda(void *p, bool release) { static_cast<SpeakerBus *>(p)->sda_.openDrain(release); }
    static void setScl(void *p, bool release) { static_cast<SpeakerBus *>(p)->scl_.openDrain(release); }
    static bool readSda(void *p) { return static_cast<SpeakerBus *>(p)->sda_.high(); }
    static bool readScl(void *p) { return static_cast<SpeakerBus *>(p)->scl_.high(); }
    static void delay(void *, unsigned us)
    {
        uint64_t ticks;
        nanoseconds_to_absolutetime(uint64_t(us) * 1000, &ticks);
        const auto start = mach_absolute_time();
        while (mach_absolute_time() - start < ticks) __asm__ volatile("yield");
    }

    Pin sda_{64}, scl_{65};
    pianoaudio::BitI2c transfer_;
};

class SpeakerTdm {
public:
    bool configure()
    {
        // GPIO121-124 use AP mux 1. Drive strengths and the two initial
        // clock levels come from the stock sec_tdm_pinctrl active state.
        return bclk_.map() && data0_.map() && sync_.map() && data1_.map() &&
            bclk_.configure(kTdmMux | kDrive8mA, true, true) &&
            data0_.configure(kTdmMux | kDrive8mA, false) &&
            sync_.configure(kTdmMux | kDrive6mA, true, true) &&
            data1_.configure(kTdmMux | kDrive8mA, false);
    }

private:
    Pin bclk_{121}, data0_{122}, sync_{123}, data1_{124};
};

void delayMs(void *, uint32_t milliseconds) { IOSleep(milliseconds); }

int apply(XuanyuanTasChip &chip, XuanyuanTasBlock block)
{
    const XuanyuanTasIo io = {&chip, xuanyuan_tas_reg_write, xuanyuan_tas_reg_update, delayMs};
    return xuanyuan_tas_apply(block, &io);
}

int writeSpeakerDvc(XuanyuanTasChip &chip, bool earpiece, bool voiceMode)
{
    // Q2.30 TAS25xx digital volume control (0x010c):
    // - Earpiece (Receiver): 0.0 dB (0x40000000) with stock voice_profile.
    // - Speaker media:      -2.0 dB (0x33333333) safe headroom without ADSP SmartPA IV protection.
    // - Speaker voice call: -9.0 dB (0x16a09e66) prevents +18 dB music_18dB_stereo clipping/noise.
    static const uint8_t dvcEarpiece[4]     = {0x40, 0x00, 0x00, 0x00};
    static const uint8_t dvcSpeakerMedia[4] = {0x33, 0x33, 0x33, 0x33};
    static const uint8_t dvcSpeakerVoice[4] = {0x16, 0xa0, 0x9e, 0x66};
    const uint8_t *val = earpiece ? dvcEarpiece : (voiceMode ? dvcSpeakerVoice : dvcSpeakerMedia);
    return xuanyuan_tas_reg_write(&chip, 0x010c, val, 4);
}

int applySpeakerControls(XuanyuanTasChip &chip, unsigned channel, bool earpiece = false, bool voiceMode = false)
{
    int rc = xuanyuan_tas_reg_update(&chip, 0x03, 0x40, 0x00);
    if (!rc) rc = xuanyuan_tas_reg_update(&chip, 0x0a, channel == 0 ? 0x0f : 0xf0, channel == 0 ? 0x00 : 0x10);
    if (!rc) rc = writeSpeakerDvc(chip, earpiece, voiceMode);
    return rc;
}

void dumpAmpRegs(XuanyuanTasChip &chip)
{
    static constexpr uint8_t kRegs[] = {
        0x02, 0x03, 0x07, 0x08, 0x09, 0x0a, 0x0c, 0x0d, 0x0e, 0x0f, 0x14, 0x60, 0x62, 0x63, 0x64
    };
    uint8_t val[sizeof(kRegs)] = {};
    for (unsigned i = 0; i < sizeof(kRegs); ++i) {
        if (xuanyuan_tas_reg_read(&chip, kRegs[i], &val[i])) val[i] = 0xff;
    }
    kprintf("XGPU XADSP AMP regs addr=0x%02x r02=%02x r03=%02x r07=%02x r08=%02x r09=%02x r0a=%02x "
            "r0c=%02x r0d=%02x r0e=%02x r0f=%02x r14=%02x r60=%02x r62=%02x r63=%02x r64=%02x\n",
            chip.slave, val[0], val[1], val[2], val[3], val[4], val[5], val[6], val[7],
            val[8], val[9], val[10], val[11], val[12], val[13], val[14]);
}

int initializeMuted(XuanyuanTasChip &chip, const XuanyuanTasTuning &tuning, unsigned channel)
{
    int rc = apply(chip, tuning.reset);
    if (!rc) rc = apply(chip, tuning.mute);
    if (!rc) rc = apply(chip, tuning.init);
    if (!rc) rc = apply(chip, tuning.rx_format);
    if (!rc) rc = apply(chip, tuning.feedback_format);
    if (!rc) rc = applySpeakerControls(chip, channel);
    if (!rc) rc = apply(chip, tuning.mute);
    kprintf("XGPU XADSP AMP muted_init addr=0x%02x rc=%d\n", chip.slave, rc);
    return rc;
}
} // namespace

struct XuanyuanSpeakerAmp {
    ~XuanyuanSpeakerAmp()
    {
        if (!resetOwned) return;
        (void)powerDown();
        top.drive(false);
        bottom.drive(false);
        IOSleep(20);
    }

    int prepare(bool configure)
    {
        kprintf("XGPU XADSP AMP prepare configure=%u\n", unsigned(configure));
        if (configure && xuanyuan_tas_open(kXuanyuanTasStock, sizeof(kXuanyuanTasStock), tuning)) return EFTYPE;
        if (!top.map() || !bottom.map() || !top.configure(0, true) || !bottom.configure(0, true)) return ENXIO;
        resetOwned = true;
        top.record("reset-low");
        bottom.record("reset-low");
        if (top.high() || bottom.high()) return EIO;
        IOSleep(20);
        top.drive(true);
        bottom.drive(true);
        IOSleep(10);
        top.record("reset-high");
        bottom.record("reset-high");
        if (!top.high() || !bottom.high()) return EIO;
        if (!board.start()) return EBUSY;

        bool responded = true;
        for (XuanyuanTasChip &chip : chips) {
            uint8_t revision = 0;
            const int rc = xuanyuan_tas_reg_read(&chip, XuanyuanTasRevision, &revision);
            kprintf("XGPU XADSP AMP probe addr=0x%02x revision=0x%02x rc=%d\n", chip.slave, revision, rc);
            responded &= !rc;
        }
        if (!responded) return ENXIO;
        if (!configure) return 0;
        if (!tdm.configure()) return ENXIO;
        for (unsigned i = 0; i < XuanyuanTasChannels; ++i) {
            const int rc = initializeMuted(chips[i], tuning[i], i);
            if (rc) return rc;
        }
        const bool speaker = activeRoute == XuanyuanRouteSpeaker;
        if (!receiver.map() || !receiver.configure(kPullUp, true, speaker)) return ENXIO;
        IODelay(50);
        receiver.record("receiver-route-active");
        initialized = receiver.high() == speaker;
        return initialized ? 0 : EIO;
    }

    int powerUp()
    {
        if (!initialized) return ENXIO;
        if (powered) return 0;
        const int rc = applyPowerUp();
        if (rc) (void)powerDown();
        else powered = true;
        return rc;
    }

    int applyPowerUp()
    {
        const bool earpiece = activeRoute == XuanyuanRouteReceiver;
        static constexpr uint8_t kClearRegs[] = {0x60, 0x62, 0x63, 0x64};
        for (unsigned i = 0; i < XuanyuanTasChannels; ++i) {
            for (const uint8_t reg : kClearRegs) {
                uint8_t dummy = 0;
                (void)xuanyuan_tas_reg_read(&chips[i], reg, &dummy);
            }
        }
        for (unsigned i = 0; i < XuanyuanTasChannels; ++i) {
            needsPowerDown[i] = true;
            const auto &channel = tuning[i];
            int rc = apply(chips[i], earpiece ? channel.voice_profile.pre_power_up : channel.pre_power_up);
            if (!rc && (!earpiece || i == 0)) rc = applySpeakerControls(chips[i], i, earpiece, speakerVoiceMode);
            if (rc) return rc;
        }
        for (unsigned i = 0; i < XuanyuanTasChannels; ++i) {
            const auto &channel = tuning[i];
            const int rc = apply(chips[i], earpiece ? channel.voice_profile.post_power_up : channel.post_power_up);
            if (rc) return rc;
        }
        int firstErr = 0;
        for (unsigned i = 0; i < (earpiece ? 1u : XuanyuanTasChannels); ++i) {
            uint8_t value = 0;
            int rc = EIO;
            for (unsigned attempt = 0; attempt < 10; ++attempt) {
                rc = xuanyuan_tas_reg_read(&chips[i], tuning[i].power_register, &value);
                if (rc || value == tuning[i].power_value || value == (tuning[i].power_value | 0x10u)) break;
                rc = ETIMEDOUT;
                IOSleep(10);
            }
            kprintf("XGPU XADSP AMP active addr=0x%02x reg=0x%x value=0x%02x expected=0x%02x rc=%d\n",
                chips[i].slave, tuning[i].power_register, value, tuning[i].power_value, rc);
            uint8_t irq[4] = {};
            for (unsigned k = 0; k < 4; ++k) {
                if (xuanyuan_tas_reg_read(&chips[i], kClearRegs[k], &irq[k])) irq[k] = 0xff;
            }
            kprintf("XGPU XADSP AMP irq addr=0x%02x r60=%02x r62=%02x r63=%02x r64=%02x\n",
                chips[i].slave, irq[0], irq[1], irq[2], irq[3]);
            uint8_t dvc[4] = {};
            for (unsigned k = 0; k < 4; ++k) {
                if (xuanyuan_tas_reg_read(&chips[i], 0x010cu + k, &dvc[k])) dvc[k] = 0xff;
            }
            kprintf("XGPU XADSP AMP dvc addr=0x%02x val=%02x%02x%02x%02x\n",
                chips[i].slave, dvc[0], dvc[1], dvc[2], dvc[3]);
            if (!rc && (irq[1] || irq[2] || irq[3])) rc = EIO;
            if (rc) {
                dumpAmpRegs(chips[i]);
                if (!firstErr) firstErr = rc;
            }
        }
        return firstErr;
    }

    int powerDown()
    {
        int result = 0;
        for (unsigned i = 0; i < XuanyuanTasChannels; ++i) {
            if (!needsPowerDown[i]) continue;
            const auto &channel = tuning[i];
            const bool earpiece = activeRoute == XuanyuanRouteReceiver;
            const XuanyuanTasBlock blocks[] = {
                channel.mute,
                earpiece ? channel.voice_profile.pre_power_down : channel.pre_power_down,
                earpiece ? channel.voice_profile.post_power_down : channel.post_power_down,
            };
            for (const XuanyuanTasBlock block : blocks) {
                const int rc = apply(chips[i], block);
                if (rc && !result) result = rc;
            }
            needsPowerDown[i] = false;
        }
        powered = false;
        if (result) {
            top.drive(false);
            bottom.drive(false);
            initialized = false;
        }
        return result;
    }

    int setRoute(uint32_t route)
    {
        if (route > XuanyuanRouteReceiver) return EINVAL;
        if (route == activeRoute) return 0;
        if (!initialized) {
            activeRoute = route;
            return 0;
        }

        const bool wasPowered = powered;
        int rc = wasPowered ? powerDown() : 0;
        if (!rc) {
            const bool speaker = route == XuanyuanRouteSpeaker;
            receiver.drive(speaker);
            IODelay(50);
            if (receiver.high() != speaker) {
                receiver.drive(activeRoute == XuanyuanRouteSpeaker);
                rc = EIO;
            } else {
                activeRoute = route;
                if (wasPowered) rc = powerUp();
            }
        }
        kprintf("XGPU XADSP AMP route=%u gpio6=%u powered=%u rc=%d\n",
                activeRoute, unsigned(receiver.high()), unsigned(wasPowered), rc);
        return rc;
    }

    Pin top{108}, bottom{107}, receiver{6};
    SpeakerBus board;
    SpeakerTdm tdm;
    const XuanyuanTasBus bus{&board, SpeakerBus::transfer};
    XuanyuanTasChip chips[XuanyuanTasChannels] = {{&bus, 0x4a, 0, 0, 0}, {&bus, 0x48, 0, 0, 0}};
    XuanyuanTasTuning tuning[XuanyuanTasChannels] = {};
    bool needsPowerDown[XuanyuanTasChannels] = {};
    int setDvcVoice(bool voiceMode)
    {
        if (voiceMode == speakerVoiceMode) return 0;
        speakerVoiceMode = voiceMode;
        if (!initialized || !powered || activeRoute != XuanyuanRouteSpeaker) return 0;
        int firstErr = 0;
        for (unsigned i = 0; i < XuanyuanTasChannels; ++i) {
            const int rc = writeSpeakerDvc(chips[i], false, speakerVoiceMode);
            if (rc && !firstErr) firstErr = rc;
        }
        kprintf("XGPU XADSP AMP dvc_voice=%u rc=%d\n", unsigned(speakerVoiceMode), firstErr);
        return firstErr;
    }

    uint32_t activeRoute = XuanyuanRouteSpeaker;
    bool speakerVoiceMode = false;
    bool powered = false;
    bool resetOwned = false, initialized = false;
};

extern "C" int xuanyuan_speaker_amp_trial(bool configure)
{
    XuanyuanSpeakerAmp amp;
    const int rc = amp.prepare(configure);
    kprintf("XGPU XADSP AMP trial configured=%u rc=%d\n", configure, rc);
    return rc;
}

int xuanyuan_speaker_acquire(XuanyuanSpeakerAmp *&amp, uint32_t route)
{
    if (amp) return EBUSY;
    auto *prepared = new XuanyuanSpeakerAmp;
    if (!prepared) return ENOMEM;
    int rc = prepared->setRoute(route);
    if (!rc) rc = prepared->prepare(true);
    if (rc) delete prepared;
    else amp = prepared;
    return rc;
}

int xuanyuan_speaker_set_route(XuanyuanSpeakerAmp *amp, uint32_t route)
{
    return amp ? amp->setRoute(route) : ENXIO;
}

int xuanyuan_speaker_set_dvc_voice(XuanyuanSpeakerAmp *amp, bool voiceMode)
{
    return amp ? amp->setDvcVoice(voiceMode) : ENXIO;
}

uint32_t xuanyuan_speaker_route(const XuanyuanSpeakerAmp *amp)
{
    return amp ? amp->activeRoute : XuanyuanRouteSpeaker;
}

void xuanyuan_speaker_release(XuanyuanSpeakerAmp *&amp)
{
    delete amp;
    amp = nullptr;
}

int xuanyuan_speaker_power(XuanyuanSpeakerAmp *amp, bool enable)
{
    if (!amp) return ENXIO;
    return enable ? amp->powerUp() : amp->powerDown();
}
