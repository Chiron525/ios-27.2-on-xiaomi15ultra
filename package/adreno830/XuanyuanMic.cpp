// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>

#include "PianoAudioReach.h"
#include "PianoGpr.h"
#include "XuanyuanAudioOutput.h"
#include "XuanyuanMic.h"
#include "XuanyuanPlayback.h"

namespace {
constexpr uint32_t kMicGprPort = 0x2002u;
constexpr uint32_t kReadTokenBase = 0x50000u;
constexpr uint32_t kCommandTimeoutMs = 500;
constexpr uint32_t kDoneSlots = 16;
constexpr uint32_t kPins[] = {0, 1, 2, 14};
constexpr uint32_t kPrmResources[] = {AR_HW_MACRO, AR_HW_DCODEC, AR_CLK_TX_CORE_MCLK, AR_CLK_VA_CORE_MCLK};
constexpr ArFormat kFormat = {48000, 16, 1};

constexpr uint64_t kTlmm = 0x0f100000, kLpi = 0x07760000;
constexpr uint64_t kTx = 0x06ae0000, kVa = 0x07660000, kSwrm = 0x07630000;
constexpr uint32_t kResetCfg = (7u << 6) | (1u << 9);
constexpr uint32_t kSwrVersion = 0x0000, kSwrCompCfg = 0x0004, kSwrLinkEe = 0x0018;
constexpr uint32_t kSwrFifoCfg = 0x0314, kSwrEnum = 0x0500;
constexpr uint32_t kSwrMcpCfg = 0x1048, kSwrMcpStatus = 0x104c, kSwrSlaveStatus = 0x1090;
constexpr uint32_t kSwrIrqEn = 0x5004, kSwrIrqClear = 0x5008;
constexpr uint32_t kSwrWriteCmd = 0x5020, kSwrReadCmd = 0x5024, kSwrReadFifo = 0x5040;
constexpr uint32_t kSwrFifoStatus = 0x5050, kSwrClock = 0x5060, kSwrLink = 0x5064;
constexpr uint32_t kWcdTxSlave = 0x01170223, kSwrFrame50x16 = (1u << 3) | 7u;
constexpr uint32_t kSwrPort = 2, kSwrLane = 2, kSwrSampleInterval = 1;
constexpr uint32_t kSwrChannels = 1;

constexpr uint16_t kAnaBias = 0x3001, kAnaTx1 = 0x300e, kAnaTx2 = 0x300f;
constexpr uint16_t kMicBias[] = {0x3022, 0x3023, 0x3025, 0x3026};
constexpr uint16_t kMicBiasTest1 = 0x306b, kMicBiasTest2 = 0x306c, kTx34Test = 0x308f;
constexpr uint16_t kTxMux = 0x3127, kFeMain = 0x31df, kFeCasc = 0x31e1;
constexpr uint16_t kChipId0 = 0x3401, kTxClkRate = 0x3405, kAnaClk = 0x3408, kDigClk = 0x3409;
constexpr uint16_t kTxAnaMode = 0x3410, kAnaTxClk = 0x3417, kReqCtl = 0x3457, kDmicCtl = 0x345b;
constexpr uint16_t kIntrLevel0 = 0x3474, kEfuse = 0x34b0;

struct Window {
    IOMemoryMap *map;
    volatile uint32_t *base;

    bool open(uint64_t address, uint32_t bytes)
    {
        if (base) return true;
        auto *memory = IODeviceMemory::withRange(address, bytes);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (memory) memory->release();
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        if (map && !base) close();
        return base != nullptr;
    }

    void close()
    {
        if (map) map->release();
        map = nullptr;
        base = nullptr;
    }

    uint32_t read(uint32_t offset) const { return base[offset / 4]; }

    void write(uint32_t offset, uint32_t value) const
    {
        base[offset / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    void bits(uint32_t offset, uint32_t mask, uint32_t value) const
    {
        write(offset, (read(offset) & ~mask) | (value & mask));
    }
};

enum GraphStep : uint32_t {
    MapCapture, OpenMic, OpenCapture, ConfigureMic, ConfigureCapture,
    PrepareMic, PrepareCapture, StartMic, StartCapture, QueueCapture,
};

struct Completion {
    uint32_t slot, status, bytes;
};

struct Slot {
    uint32_t token;
    uint64_t sentAt;
    bool completed;
};
} // namespace

struct XuanyuanMic {
    XuanyuanMicHost host;
    XuanyuanAudioDmaBuffer buffer;
    XuanyuanAudioMicDiag *diag;
    Window reset, lpi, va, tx, swr;
    uint32_t savedCfg[4], savedIo[4];
    uint32_t generation, failedGeneration, step, graphStep;
    uint32_t prmMask, prmPending, wcdDev, rdId, wrId, mapHandle;
    uint32_t commandToken, readSeq, nextSlot;
    GprPacket request;
    ArAnswer reply;
    bool waiting, replied, commandUncertain, mappingUncertain;
    bool dmaHeld, bobb1Voted, resetReleased, pinsSaved, swrStarted, decEnabled;
    bool micOpen, capOpen, micStarted, capStarted, active, linkFailed;
    uint64_t decDeadline, stepAt, lastReadSent;
    uint32_t decPhase, inFlight, doneHead, doneTail;
    Slot slots[XuanyuanMicSlots];
    Completion done[kDoneSlots];
    uint8_t packet[GPR_MAX_PACKET];
};

namespace {
uint64_t elapsedMs(uint64_t start)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    return ns / 1000000ULL;
}

bool linkUp(const XuanyuanMic &m)
{
    return !m.linkFailed && m.host.linkUp(m.host.context);
}

bool serviceLink(XuanyuanMic &m)
{
    if (m.host.serviceLink(m.host.context) || !m.host.linkUp(m.host.context))
        m.linkFailed = true;
    return linkUp(m);
}

bool micCommand(XuanyuanMic &m, uint32_t size)
{
    m.commandUncertain = false;
    m.replied = false;
    m.request.opcode = m.request.token = 0;
    bool sent = false;
    if (gpr_decode(m.packet, size, &m.request) == GprOk && linkUp(m)) {
        m.waiting = true;
        const uint64_t start = mach_absolute_time();
        do {
            if (!sent) {
                const int rc = m.host.sendGpr(m.host.context, m.packet, size);
                if (rc < 0) break;
                sent = rc == 0;
            }
            if (!serviceLink(m) || m.replied) break;
            IOSleep(1);
        } while (elapsedMs(start) < kCommandTimeoutMs);
        m.waiting = false;
    }
    m.commandUncertain = sent && !m.replied;
    const bool ok = m.replied && m.reply.status == 0;
    if (!ok) {
        m.diag->mic_last_gpr_op = m.request.opcode;
        m.diag->mic_last_gpr_st = m.replied ? m.reply.status : 0xffffffffu;
        kprintf("XGPU XADSP MIC gpr op=0x%x token=%u sent=%u ack=%u status=0x%x\n",
                m.request.opcode, m.request.token, sent, m.replied, m.diag->mic_last_gpr_st);
    }
    return ok;
}

bool prm(XuanyuanMic &m, unsigned index, bool enable)
{
    const uint32_t id = kPrmResources[index], token = ++m.commandToken;
    const uint32_t bytes = index < 2 ?
        ar_prm_vote(m.packet, sizeof(m.packet), kMicGprPort, token, id, enable) :
        ar_prm_clock(m.packet, sizeof(m.packet), kMicGprPort, token, id, enable ? 19200000u : 0u);
    return micCommand(m, bytes);
}

bool acquirePrm(XuanyuanMic &m)
{
    for (unsigned i = 0; i < 4; ++i) {
        if (!prm(m, i, true)) {
            if (m.commandUncertain) m.prmPending |= 1u << i;
            return false;
        }
        m.prmMask |= 1u << i;
        m.diag->mic_prm_mask = m.prmMask;
    }
    return true;
}

bool voteRails(XuanyuanMic &m)
{
    if (!m.host.vrmLdob15 || !m.host.vrmLdoi2 || !m.host.vrmBobb1) return false;
    auto vote = m.host.voteVrm;
    auto *context = m.host.context;
    if (vote(context, m.host.vrmLdob15, 1800, 7, true) ||
        vote(context, m.host.vrmLdoi2, 1200, 7, true))
        return false;
    // A timed-out RPMh vote may still have reached the dedicated rail.
    m.bobb1Voted = true;
    if (vote(context, m.host.vrmBobb1, 3296, 0, true)) return false;
    IOSleep(5);
    return serviceLink(m);
}

void releaseReset(XuanyuanMic &m)
{
    m.reset.write(4, 0);
    m.reset.write(0, kResetCfg);
    IODelay(30);
    m.reset.write(4, 2);
    m.resetReleased = true;
    IOSleep(5);
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t off = 0x1000 * kPins[i];
        m.savedCfg[i] = m.lpi.read(off);
        m.savedIo[i] = m.lpi.read(off + 4);
        m.lpi.write(off, (i ? 2u : 0u) | (1u << 2) | (1u << 6) | (1u << 11));
        m.lpi.write(off + 4, 0);
    }
    m.pinsSaved = true;
}

void enableMacros(XuanyuanMic &m)
{
    m.va.bits(0, 1, 1);
    m.va.bits(4, 3, 3);
    m.va.bits(4, 3, 1);
    m.va.bits(0x80, 2, 2);
    m.va.bits(8, 2, 2);
    m.va.bits(8, 1, 1);
    m.va.bits(8, 2, 0);
    for (uint32_t off = 0xd0; off <= 0xd8; off += 4) m.va.bits(off, 0xee, 0xcc);
    m.tx.bits(0x90, 1, 1);
    m.tx.bits(0, 1, 1);
    m.tx.bits(4, 1, 1);
    m.tx.bits(8, 2, 2);
    m.tx.bits(8, 1, 1);
    m.tx.bits(8, 2, 0);
}

uint32_t frameCtrl(uint32_t bank) { return 0x101c + 0x40 * bank; }

void startSwr(XuanyuanMic &m)
{
    m.diag->mic_swr_ver = m.swr.read(kSwrVersion);
    m.swr.bits(frameCtrl(0), 0xff, 1u << 3); // 50 rows by 2 columns for enumeration.
    m.swr.write(kSwrEnum, 1);
    m.swr.bits(kSwrMcpCfg, 0x3e0000, 0x1fu << 17);
    m.swr.write(kSwrLinkEe, 1);
    m.swr.write(kSwrClock, 1);
    m.swr.write(kSwrFifoCfg, 7u | (1u << 31));
    m.swr.write(kSwrCompCfg, 1);
    m.swr.write(kSwrCompCfg, 2);
    m.swr.write(kSwrIrqClear, UINT32_MAX);
    m.swr.write(kSwrIrqEn, 0);
    m.swr.write(kSwrCompCfg, 3);
    m.swrStarted = true;
    m.stepAt = mach_absolute_time();
}

bool swrWrite(XuanyuanMic &m, uint32_t dev, uint16_t reg, uint8_t value)
{
    for (unsigned attempt = 0; attempt < 40; ++attempt) {
        if (((m.swr.read(kSwrFifoStatus) >> 8) & 0x1f) < 8) {
            const uint32_t id = dev == 0xf ? 0xf : (m.wrId = (m.wrId + 1) % 15);
            m.swr.write(kSwrWriteCmd, reg | (id << 16) | (dev << 20) | (uint32_t(value) << 24));
            if (dev != 0xf) IODelay(160);
            return true;
        }
        IODelay(250);
    }
    return false;
}

bool swrRead(XuanyuanMic &m, uint16_t reg, uint8_t &value)
{
    m.rdId = (m.rdId + 1) % 15;
    m.swr.write(kSwrReadCmd, reg | (m.rdId << 16) | (m.wcdDev << 20) | (1u << 24));
    for (unsigned attempt = 0; attempt < 40; ++attempt) {
        IODelay(250);
        if (!((m.swr.read(kSwrFifoStatus) >> 16) & 0x1f)) continue;
        const uint32_t word = m.swr.read(kSwrReadFifo);
        if (((word >> 8) & 0xf) == m.rdId) {
            value = uint8_t(word);
            return true;
        }
    }
    return false;
}

void drainSwrReads(XuanyuanMic &m)
{
    for (unsigned i = 0; i < 16 && ((m.swr.read(kSwrFifoStatus) >> 16) & 0x1f); ++i)
        (void)m.swr.read(kSwrReadFifo);
}

bool readWcdId(XuanyuanMic &m)
{
    drainSwrReads(m);
    IOSleep(2);
    uint32_t chip = 0;
    uint8_t efuse = 0;
    for (unsigned i = 0; i < 5; ++i) {
        const uint16_t reg = i == 4 ? kEfuse : kChipId0 + i;
        uint8_t value = 0;
        if (!swrRead(m, reg, value)) {
            drainSwrReads(m);
            IOSleep(2);
            if (!swrRead(m, reg, value)) return false;
        }
        if (i == 4) efuse = value;
        else chip = (chip << 8) | value;
    }
    m.diag->mic_wcd_chip_id = chip;
    m.diag->mic_wcd_variant = (efuse >> 1) & 0xf;
    return chip != 0 && chip != UINT32_MAX;
}

bool wcdBits(XuanyuanMic &m, uint16_t reg, uint8_t mask, uint8_t value)
{
    uint8_t old, back;
    return swrRead(m, reg, old) &&
           swrWrite(m, m.wcdDev, reg, uint8_t((old & ~mask) | (value & mask))) &&
           swrRead(m, reg, back) && (back & mask) == (value & mask);
}

bool configureWcd(XuanyuanMic &m)
{
    constexpr uint8_t bias = (2750 - 1000) / 50;
    for (const uint16_t reg : kMicBias)
        if (!wcdBits(m, reg, 0x3f, bias)) return false;
    if (!wcdBits(m, kAnaBias, 0x80, 0x80) || !wcdBits(m, kAnaBias, 0x40, 0x40)) return false;
    IOSleep(10);
    if (!serviceLink(m) || !wcdBits(m, kAnaBias, 0x40, 0) || !wcdBits(m, kDmicCtl, 2, 2) ||
        !wcdBits(m, kFeCasc, 0xff, 0x14) || !wcdBits(m, kFeMain, 0x1f, 8))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        if (!wcdBits(m, kMicBiasTest1 + 3 * i, 0xe0, 0xe0)) return false;
    if (!wcdBits(m, kTx34Test, 1, 0)) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (!swrWrite(m, m.wcdDev, kIntrLevel0 + i, 0)) return false;
    if (!wcdBits(m, kDigClk, 0xf0, 0xf0) || !wcdBits(m, kAnaClk, 0x10, 0x10) ||
        !wcdBits(m, kAnaTxClk, 1, 1))
        return false;
    for (unsigned i = 0; i < 4; ++i)
        if (!wcdBits(m, kMicBiasTest2 + 3 * i, 7, 1)) return false;
    for (const uint16_t reg : kMicBias)
        if (!wcdBits(m, reg, 0xc0, 0x40)) return false;
    IOSleep(1);
    return serviceLink(m) && wcdBits(m, kAnaTx1, 0x1f, 14) &&
           wcdBits(m, kAnaClk, 8, 8) && wcdBits(m, kAnaClk, 0x10, 0x10) &&
           wcdBits(m, kTxClkRate, 0xff, 0) && wcdBits(m, kReqCtl, 2, 2) &&
           wcdBits(m, kReqCtl, 1, 0) && wcdBits(m, kAnaTx2, 0x20, 0x20) &&
           wcdBits(m, kTxAnaMode, 0x0f, 3) && wcdBits(m, kDigClk, 1, 1) &&
           wcdBits(m, kAnaTx2, 0x20, 0) && wcdBits(m, kTxMux, 7, 1); // AMIC1.
}

bool programSwrBank(XuanyuanMic &m, uint32_t bank)
{
    const uint16_t slave = 0x0120 + 0x10 * bank;
    if (!swrWrite(m, m.wcdDev, slave + 2, kSwrSampleInterval) ||
        !swrWrite(m, m.wcdDev, slave + 3, 0) || !swrWrite(m, m.wcdDev, slave + 4, 0) ||
        !swrWrite(m, m.wcdDev, slave + 5, 0) || !swrWrite(m, m.wcdDev, slave + 8, kSwrLane) ||
        !swrWrite(m, m.wcdDev, slave, kSwrChannels))
        return false;
    const uint32_t master = 0x100 * kSwrPort + 0x40 * bank;
    m.swr.write(0x1024 + master, (kSwrChannels << 24) | kSwrSampleInterval);
    m.swr.write(0x1028 + master, kSwrLane);
    m.swr.write(0x1034 + master, 0xf0);
    m.swr.bits(frameCtrl(bank), 0xff, kSwrFrame50x16);
    return true;
}

bool configureSwrPorts(XuanyuanMic &m)
{
    const uint32_t bank = (m.swr.read(kSwrMcpStatus) & 1) ^ 1;
    if (!swrWrite(m, m.wcdDev, 0x0103, 0)) return false;
    m.swr.write(0x102c + 0x100 * kSwrPort, 0);
    if (!programSwrBank(m, bank) || !swrWrite(m, 0xf, 0x0060 + 0x10 * bank, kSwrFrame50x16))
        return false;
    for (unsigned i = 0; i < 10 && (m.swr.read(kSwrMcpStatus) & 1) != bank; ++i) {
        if (!serviceLink(m)) return false;
        IOSleep(1);
    }
    return (m.swr.read(kSwrMcpStatus) & 1) == bank && programSwrBank(m, bank ^ 1);
}

bool configureDecimator(XuanyuanMic &m)
{
    if (!m.decPhase) {
        m.tx.bits(0x404, 0x87, 0);
        m.tx.bits(0x100, 0x0f, 1); // SWR_MIC0.
        m.tx.bits(0x104, 3, 1);
        m.tx.bits(0x400, 0x0f, 4); // 48 kHz.
        m.tx.bits(0x400, 0x10, 0x10);
        m.tx.bits(0x400, 0x20, 0x20);
        m.tx.bits(0x404, 0x60, 2u << 5); // 150 Hz HPF during turn-on.
        m.tx.bits(0x418, 3, 2);
        m.tx.bits(0x418, 3, 1);
        m.decEnabled = true;
        m.decDeadline = mach_absolute_time();
        m.decPhase = 1;
    } else if (m.decPhase == 1 && elapsedMs(m.decDeadline) >= 6) {
        m.tx.write(0x40c, 22);
        m.decDeadline = mach_absolute_time();
        m.decPhase = 2;
    } else if (m.decPhase == 2 && elapsedMs(m.decDeadline) >= 100) {
        m.tx.bits(0x400, 0x10, 0);
        m.decDeadline = mach_absolute_time();
        m.decPhase = 3;
    } else if (m.decPhase == 3 && elapsedMs(m.decDeadline) >= 50) {
        m.tx.bits(0x404, 0x60, 1u << 5); // 75 Hz HPF for capture.
        m.tx.bits(0x418, 3, 2);
        IODelay(25);
        m.tx.bits(0x418, 3, 1);
        return true;
    }
    return false;
}

uint32_t slotOffset(uint32_t slot)
{
    return XuanyuanMicDmaOffset + slot * XuanyuanMicSlotStride;
}

int queueRead(XuanyuanMic &m)
{
    uint32_t slot = m.nextSlot;
    for (unsigned i = 0; i < XuanyuanMicSlots && m.slots[slot].token; ++i)
        slot = (slot + 1) % XuanyuanMicSlots;
    if (m.slots[slot].token || xuanyuan_audio_dma_faulted()) return -1;
    const uint32_t token = kReadTokenBase + m.readSeq;
    const uint32_t bytes = ar_read(m.packet, sizeof(m.packet), kMicGprPort, token,
                                  m.buffer.dsp + slotOffset(slot), m.mapHandle, XuanyuanMicPeriodBytes);
    if (!bytes) return -1;
    const int rc = m.host.sendGpr(m.host.context, m.packet, bytes);
    if (rc) return rc;

    if (++m.readSeq > UINT32_MAX - kReadTokenBase) m.readSeq = 0;
    m.lastReadSent = mach_absolute_time();
    m.slots[slot] = {token, m.lastReadSent, false};
    m.nextSlot = (slot + 1) % XuanyuanMicSlots;
    m.diag->mic_in_flight = ++m.inFlight;
    return 0;
}

bool graphCommand(XuanyuanMic &m, uint32_t op, uint32_t subgraph)
{
    return micCommand(m, ar_graph_command(m.packet, sizeof(m.packet), kMicGprPort, ++m.commandToken, op, subgraph));
}

bool advanceGraphs(XuanyuanMic &m)
{
    bool ok = false;
    switch (m.graphStep) {
    case MapCapture:
        ok = micCommand(m, ar_map(m.packet, sizeof(m.packet), kMicGprPort, ++m.commandToken,
                                  m.buffer.dsp + XuanyuanMicDmaOffset, XuanyuanMicDmaBytes));
        if (ok) m.mapHandle = m.reply.handle;
        m.mappingUncertain = m.commandUncertain || (ok && !m.mapHandle);
        ok = ok && m.mapHandle;
        break;
    case OpenMic:
        ok = micCommand(m, ar_open_mic_device_direct(m.packet, sizeof(m.packet), kMicGprPort, ++m.commandToken));
        m.micOpen = ok || m.commandUncertain;
        break;
    case OpenCapture:
        ok = micCommand(m, ar_open_capture_stream_direct(m.packet, sizeof(m.packet), kMicGprPort, ++m.commandToken));
        m.capOpen = ok || m.commandUncertain;
        break;
    case ConfigureMic:
        ok = micCommand(m, ar_config_mic_device_ex(m.packet, sizeof(m.packet), kMicGprPort, ++m.commandToken,
                                                   AR_LPAIF_RXTX, AR_CODEC_DMA_TX_3, &kFormat, 1));
        break;
    case ConfigureCapture:
        ok = micCommand(m, ar_config_capture_stream_direct(m.packet, sizeof(m.packet), kMicGprPort,
                                                           ++m.commandToken, &kFormat));
        break;
    case PrepareMic:
        ok = graphCommand(m, AR_OP_GRAPH_PREPARE, AR_SG_MIC);
        break;
    case PrepareCapture:
        ok = graphCommand(m, AR_OP_GRAPH_PREPARE, AR_SG_CAPTURE);
        break;
    case StartMic:
        ok = graphCommand(m, AR_OP_GRAPH_START, AR_SG_MIC);
        m.micStarted = ok || m.commandUncertain;
        break;
    case StartCapture:
        ok = graphCommand(m, AR_OP_GRAPH_START, AR_SG_CAPTURE);
        m.capStarted = ok || m.commandUncertain;
        m.lastReadSent = mach_absolute_time();
        break;
    }
    if (ok) ++m.graphStep;
    return ok;
}

bool stopGraphs(XuanyuanMic &m, uint32_t &downMask)
{
    if (m.capStarted && !graphCommand(m, AR_OP_GRAPH_STOP, AR_SG_CAPTURE)) downMask |= 1u << 0;
    if (m.micStarted && !graphCommand(m, AR_OP_GRAPH_STOP, AR_SG_MIC)) downMask |= 1u << 1;
    for (unsigned i = 0; i < 5 && linkUp(m); ++i) {
        (void)serviceLink(m);
        IOSleep(1);
    }

    const bool capClosed = !m.capOpen || graphCommand(m, AR_OP_GRAPH_CLOSE, AR_SG_CAPTURE);
    if (!capClosed) downMask |= 1u << 2;
    const bool micClosed = !m.micOpen || graphCommand(m, AR_OP_GRAPH_CLOSE, AR_SG_MIC);
    if (!micClosed) downMask |= 1u << 3;
    // A graph with an unconfirmed close can still reference DSP DMA.
    if (!capClosed || !micClosed || m.mappingUncertain) return false;
    if (m.mapHandle && !micCommand(m, ar_unmap(m.packet, sizeof(m.packet), kMicGprPort,
                                               ++m.commandToken, m.mapHandle))) {
        downMask |= 1u << 4;
        return false;
    }
    return true;
}

void micHardwareDown(XuanyuanMic &m)
{
    uint32_t downMask = 0;
    if (!m.step && !m.active) return;
    if (!linkUp(m)) downMask |= 1u << 11;
    const bool graphDrained = stopGraphs(m, downMask);
    if (!graphDrained) m.diag->mic_errors = m.diag->mic_errors + 1;

    if (m.swrStarted && m.wcdDev && (m.swr.read(kSwrLink) & 1)) {
        for (const uint16_t reg : kMicBias) (void)wcdBits(m, reg, 0xc0, 0);
        (void)wcdBits(m, kAnaBias, 0xc0, 0);
        IODelay(1000);
    }
    if (m.decEnabled) m.tx.bits(0x400, 0x30, 0x10);
    if (m.swrStarted) {
        m.swr.write(kSwrCompCfg, 0);
        m.swr.write(kSwrClock, 0);
    }
    if (m.pinsSaved) {
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t off = 0x1000 * kPins[i];
            m.lpi.write(off, m.savedCfg[i]);
            m.lpi.write(off + 4, m.savedIo[i]);
        }
    }
    if (m.resetReleased) {
        m.reset.write(4, 0);
        m.reset.write(0, kResetCfg);
        IODelay(30);
    }
    if (m.bobb1Voted && m.host.voteVrm(m.host.context, m.host.vrmBobb1, 0, 0, false)) {
        downMask |= 1u << 5;
        m.diag->mic_errors = m.diag->mic_errors + 1;
    }
    // The eUSB2 repeater and UFS share ldob15 and ldoi2, respectively.
    for (unsigned i = 4; i != 0; --i) {
        const unsigned idx = i - 1;
        if (((m.prmMask | m.prmPending) & (1u << idx)) && !prm(m, idx, false)) {
            downMask |= 1u << (6u + idx);
            m.diag->mic_errors = m.diag->mic_errors + 1;
        }
    }
    if (m.dmaHeld && xuanyuan_audio_dma_stop(graphDrained, linkUp(m))) {
        downMask |= 1u << 10;
        m.diag->dma_last_rc = xuanyuan_audio_dma_last_rc();
        m.diag->mic_errors = m.diag->mic_errors + 1;
    }
    xuanyuan_audio_input_set_ready(false);

    if (m.active) m.diag->mic_stops = m.diag->mic_stops + 1;
    m.diag->mic_down_mask = downMask;
    m.diag->mic_active = 0;
    m.diag->mic_in_flight = 0;
    m.step = m.generation = m.decPhase = m.prmMask = m.prmPending = m.wcdDev = m.rdId = m.wrId = m.mapHandle = 0;
    m.dmaHeld = m.bobb1Voted = m.resetReleased = m.pinsSaved = m.swrStarted = m.decEnabled = false;
    m.mappingUncertain = m.micOpen = m.capOpen = m.micStarted = m.capStarted = m.active = false;
    m.inFlight = m.doneHead = m.doneTail = m.nextSlot = 0;
    m.graphStep = MapCapture;
    for (auto &slot : m.slots) slot = {};
    xuanyuan_audio_output_diag_dump();
}

void micFailure(XuanyuanMic &m, uint32_t step)
{
    m.diag->mic_errors = m.diag->mic_errors + 1;
    m.diag->mic_step_fail = step;
    m.failedGeneration = m.generation;
    kprintf("XGPU XADSP MIC failure step=%u gen=%u prm=0x%x swr=0x%x wcd=%u chip=0x%08x\n",
            step, m.generation, m.prmMask, m.diag->mic_swr_ver, m.diag->mic_wcd_dev, m.diag->mic_wcd_chip_id);
    micHardwareDown(m);
}

void micHardwareUp(XuanyuanMic &m)
{
    bool ok = true;
    switch (m.step) {
    case 1:
        m.dmaHeld = xuanyuan_audio_dma_start() == 0;
        m.diag->dma_last_rc = m.dmaHeld ? 0u : xuanyuan_audio_dma_last_rc();
        ok = m.dmaHeld;
        break;
    case 2:
        ok = acquirePrm(m);
        break;
    case 3:
        ok = voteRails(m);
        break;
    case 4:
        ok = m.reset.open(kTlmm + 0x1000 * 101, 0x1000) && m.lpi.open(kLpi, 0x10000) &&
             m.va.open(kVa, 0x1000) && m.tx.open(kTx, 0x1000) && m.swr.open(kSwrm, 0x6000);
        break;
    case 5:
        releaseReset(m);
        break;
    case 6:
        enableMacros(m);
        break;
    case 7:
        if (!m.swrStarted) startSwr(m);
        if (!(m.swr.read(kSwrLink) & 1)) {
            if (elapsedMs(m.stepAt) < 100) return;
            ok = false;
        }
        m.stepAt = mach_absolute_time();
        break;
    case 8: {
        const uint32_t status = m.swr.read(kSwrSlaveStatus);
        for (uint32_t dev = 1; dev <= 11 && !m.wcdDev; ++dev) {
            const uint32_t state = (status >> (2 * dev)) & 3;
            if ((state == 1 || state == 2) && m.swr.read(0x0530 + 8 * dev) == kWcdTxSlave)
                m.wcdDev = dev;
        }
        if (!m.wcdDev && elapsedMs(m.stepAt) < 800) return;
        m.diag->mic_wcd_dev = m.wcdDev;
        ok = m.wcdDev && readWcdId(m);
        break;
    }
    case 9:
        ok = false;
        for (unsigned attempt = 0; !ok && attempt < 3; ++attempt) {
            if (attempt) {
                IOSleep(15);
                serviceLink(m);
            }
            ok = configureWcd(m);
        }
        break;
    case 10:
        ok = configureSwrPorts(m);
        break;
    case 11:
        if (!configureDecimator(m)) return;
        break;
    case 12:
        if (m.graphStep != QueueCapture) {
            // Yield to playback between control commands on the shared GLINK.
            if (!advanceGraphs(m)) micFailure(m, m.step);
            return;
        }
        while (ok && m.inFlight < XuanyuanMicDepth) {
            const int rc = queueRead(m);
            if (rc > 0 && elapsedMs(m.lastReadSent) < kCommandTimeoutMs) return;
            ok = rc == 0;
        }
        if (ok && xuanyuan_audio_input_set_ready(true, m.generation)) {
            m.active = true;
            m.diag->mic_active = 1;
            m.diag->mic_starts = m.diag->mic_starts + 1;
        } else if (ok) {
            micHardwareDown(m);
        }
        if (ok) return;
        break;
    }
    if (!ok) micFailure(m, m.step);
    else ++m.step;
}

bool pumpCapture(XuanyuanMic &m)
{
    while (m.doneTail != m.doneHead) {
        const Completion done = m.done[m.doneTail++ % kDoneSlots];
        m.slots[done.slot] = {};
        m.diag->mic_in_flight = --m.inFlight;
        m.diag->mic_periods = m.diag->mic_periods + 1;
        if (done.status || done.bytes > XuanyuanMicPeriodBytes || (done.bytes & 1)) {
            m.diag->mic_bad_periods = m.diag->mic_bad_periods + 1;
            m.diag->mic_last_peak = 0;
            continue;
        }
        if (done.bytes < XuanyuanMicPeriodBytes) m.diag->mic_short_periods = m.diag->mic_short_periods + 1;
        const uint32_t offset = slotOffset(done.slot);
        uint32_t peak = 0, nonzero = 0;
        if (done.bytes) {
            if (xuanyuan_audio_dma_invalidate(offset, done.bytes)) return false;
            xuanyuan_audio_input_push_frames(reinterpret_cast<const int16_t *>(m.buffer.cpu + offset),
                                              done.bytes / sizeof(int16_t), &peak, &nonzero);
        }
        m.diag->mic_last_peak = peak;
        if (peak > m.diag->mic_peak) m.diag->mic_peak = peak;
        m.diag->mic_nonzero = m.diag->mic_nonzero + nonzero;
    }
    for (const auto &slot : m.slots)
        if (slot.token && elapsedMs(slot.sentAt) >= kCommandTimeoutMs) return false;

    while (m.inFlight < XuanyuanMicDepth) {
        const int rc = queueRead(m);
        if (rc != 0) return rc > 0 && elapsedMs(m.lastReadSent) < kCommandTimeoutMs;
    }
    return true;
}
} // namespace

XuanyuanMic *xuanyuan_mic_create(const XuanyuanMicHost &host, const XuanyuanAudioDmaBuffer &buffer)
{
    auto *diag = xuanyuan_audio_mic_diag();
    if (!diag || !buffer.cpu) return nullptr;
    auto *m = static_cast<XuanyuanMic *>(IOMallocZero(sizeof(XuanyuanMic)));
    if (m) {
        m->host = host;
        m->buffer = buffer;
        m->diag = diag;
        diag->vrm_ldob15 = host.vrmLdob15;
        diag->vrm_ldoi2 = host.vrmLdoi2;
        diag->vrm_bobb1 = host.vrmBobb1;
    }
    return m;
}

bool xuanyuan_mic_receive(XuanyuanMic &m, const uint8_t *data, uint32_t bytes)
{
    ArAnswer a;
    const int kind = ar_parse(data, bytes, &a);
    if (a.dst_port != kMicGprPort) return false;
    if (a.src_domain != GPR_DOMAIN_ADSP || a.dst_domain != GPR_DOMAIN_APPS) return true;

    if (m.waiting && !m.replied && a.token == m.request.token && a.src_port == m.request.dst_port) {
        const uint32_t op = m.request.opcode;
        const bool isMap = op == AR_OP_MEM_MAP;
        const bool isPrm = a.src_port == AR_PRM_IID;
        const uint32_t prmReply = op == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE;
        const bool basic = kind == ArBasicResult && a.result_opcode == op && (!isMap || a.status != 0);
        if (basic || (isMap && kind == ArMapped) || (isPrm && kind == ArPrmDone && a.opcode == prmReply)) {
            m.reply = a;
            m.replied = true;
        }
        return true;
    }

    if (a.src_port != AR_IID_CAP_SHMEM ||
        (kind != ArReadDone && !(kind == ArBasicResult && a.result_opcode == AR_OP_READ && a.status)))
        return true;
    for (uint32_t i = 0; i < XuanyuanMicSlots; ++i) {
        auto &slot = m.slots[i];
        if (!slot.token || slot.token != a.token || slot.completed) continue;
        const bool badBuffer = kind == ArReadDone && (a.address != m.buffer.dsp + slotOffset(i) || a.handle != m.mapHandle);
        if (m.doneHead - m.doneTail >= kDoneSlots || badBuffer) {
            // Keep ownership of the slot until the DSP graph is closed.
            m.diag->mic_bad_periods = m.diag->mic_bad_periods + 1;
            return true;
        }
        slot.completed = true;
        m.done[m.doneHead++ % kDoneSlots] = {i, a.status, a.data_bytes};
        break;
    }
    return true;
}

void xuanyuan_mic_poll(XuanyuanMic &m)
{
    const uint32_t generation = xuanyuan_audio_input_generation();
    if (m.generation && m.generation != generation) micHardwareDown(m);
    if (!generation || generation == m.failedGeneration) return;
    if (!linkUp(m) || xuanyuan_audio_dma_faulted()) {
        if (m.step) micFailure(m, m.step);
        return;
    }
    if (!m.generation) {
        m.generation = generation;
        m.step = 1;
        m.diag->mic_step_fail = m.diag->mic_prm_mask = m.diag->mic_wcd_dev = 0;
        m.diag->mic_wcd_chip_id = m.diag->mic_wcd_variant = m.diag->mic_swr_ver = 0;
        m.diag->mic_last_peak = 0;
    }
    if (!m.active) micHardwareUp(m);
    else if (!pumpCapture(m)) micFailure(m, 12);
}

void xuanyuan_mic_shutdown(XuanyuanMic &m)
{
    micHardwareDown(m);
    m.swr.close();
    m.tx.close();
    m.va.close();
    m.lpi.close();
    m.reset.close();
    IOFree(&m, sizeof(m));
}
