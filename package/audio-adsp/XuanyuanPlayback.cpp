// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "XuanyuanPlayback.h"
#include "PianoGpr.h"
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#endif
#include "XuanyuanStockPlayback.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#ifdef KERNEL
#include <sys/systm.h>
#else
#include <string.h>
#endif

namespace {
constexpr uint32_t kPcmOffset = 16 * 1024;
constexpr uint32_t kPcmSlots = 8, kPcmDepth = 4, kPcmTimeoutMs = 150;
constexpr uint32_t kPeriodBytes = XuanyuanPeriodSamples * sizeof(int16_t);
constexpr uint32_t kClockAttribute = 4;
constexpr uint32_t kParamTdmLane = 0x0800106au;
constexpr uint32_t kParamHwIntfClk = 0x0800113cu;
constexpr ArTdm kSpeakerFrame = {0, 1, 1, 1, 3, 4, 32, 1, 0, 1};
constexpr ArFormat kSpeakerFormat = {48000, 32, 2};
constexpr ArFormat kStream = {XuanyuanPlaybackRate, 16, 2};
static_assert(kStockWriteInstance == AR_IID_PLAY_SHMEM);
static_assert(kPcmOffset + kPcmSlots * kPeriodBytes <= XuanyuanPlaybackBytes);

XuanyuanPlayback &owner(const ArSeq *sequence) { return *static_cast<XuanyuanPlayback *>(sequence->context); }

void put32(uint8_t *data, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) data[i] = uint8_t(value >> (8 * i));
}

uint32_t command(const ArSeq *sequence, uint8_t *packet, uint32_t cap, uint32_t token, uint32_t opcode,
                 const uint8_t *payload, uint32_t bytes)
{
    GprPacket gpr = {};
    gpr.dst_domain = GPR_DOMAIN_ADSP;
    gpr.src_domain = GPR_DOMAIN_APPS;
    gpr.src_port = sequence->port;
    gpr.dst_port = AR_APM_IID;
    gpr.token = token;
    gpr.opcode = opcode;
    return gpr_encode(packet, cap, &gpr, payload, bytes);
}

template<typename T, size_t N>
constexpr uint32_t count(const T (&)[N]) { return N; }

template<bool Enable>
uint32_t clock(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_prm_clock_attr(packet, cap, s->prm_port, token, AR_CLK_SEC_TDM_IBIT,
                            Enable ? AR_TDM_BIT_CLOCK : 0, kClockAttribute);
}

uint32_t map(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_map(packet, cap, s->port, token, owner(s).address, XuanyuanPlaybackBytes);
}

uint32_t unmap(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return s->handle ? ar_unmap(packet, cap, s->port, token, s->handle) : 0;
}

uint32_t openSpeaker(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_open_speaker_device(packet, cap, s->port, token);
}

uint32_t closeSpeaker(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_graph_command(packet, cap, s->port, token, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
}

uint32_t configSpeakerLog(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_config_speaker_logger(packet, cap, s->port, token);
}

uint32_t configSpeakerMfc(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_config_speaker_mfc(packet, cap, s->port, token, &kSpeakerFormat);
}

uint32_t configSpeakerTdm(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_config_speaker_tdm(packet, cap, s->port, token, &kSpeakerFrame, &kSpeakerFormat);
}

uint32_t configSpeakerLane(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    uint8_t payload[72] = {};
    put32(payload + 12, 56);
    put32(payload + 16, AR_IID_SPK_TDM);
    put32(payload + 20, kParamTdmLane);
    put32(payload + 24, 4);
    put32(payload + 32, 1);
    put32(payload + 40, AR_IID_SPK_TDM);
    put32(payload + 44, kParamHwIntfClk);
    put32(payload + 48, 16);
    put32(payload + 64, kClockAttribute);
    return command(s, packet, cap, token, AR_OP_SET_CFG, payload, sizeof(payload));
}

uint32_t openPlayback(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_open_playback_stream(packet, cap, s->port, token);
}

uint32_t closePlayback(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_graph_command(packet, cap, s->port, token, AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
}

uint32_t configPlaybackShmem(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_config_playback_shmem(packet, cap, s->port, token, &kStream);
}

uint32_t configPlaybackStream(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_config_playback_stream(packet, cap, s->port, token, &kStream);
}

uint32_t configPlaybackLog(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_config_playback_logger(packet, cap, s->port, token);
}

template<uint32_t Sg, uint32_t Opcode>
uint32_t graphCmd(const ArSeq *s, uint8_t *packet, uint32_t cap, uint32_t token)
{
    return ar_graph_command(packet, cap, s->port, token, Opcode, Sg);
}

template<XuanyuanSpeakerAction Action>
int speakerAction(const ArSeq *s)
{
    auto &state = owner(s);
    if (!state.audible && (Action == XuanyuanPowerSpeakerUp || Action == XuanyuanPowerSpeakerDown)) return 0;
    return state.speaker(state.context, Action);
}

int startDma(const ArSeq *s)
{
    return owner(s).startDma();
}

int stopDma(const ArSeq *s)
{
    return owner(s).stopDma(!s->undo_errors, !s->dsp_down);
}

const ArStep kSteps[] = {
    {.name = "speaker-pins", .local = speakerAction<XuanyuanPrepareSpeaker>,
     .undo_local = speakerAction<XuanyuanReleaseSpeaker>},
    {.name = "tdm-clock", .build = clock<true>, .opcode = AR_OP_PRM_REQUEST, .answer = ArPrmDone,
     .undo = clock<false>, .undo_opcode = AR_OP_PRM_RELEASE, .undo_answer = ArPrmDone, .prm = 1},
    {.name = "dma-routes", .local = startDma, .undo_local = stopDma},
    {.name = "dma-map", .build = map, .opcode = AR_OP_MEM_MAP, .answer = ArMapped,
     .undo = unmap, .undo_opcode = AR_OP_MEM_UNMAP, .undo_answer = ArBasicResult},
    {.name = "speaker-open", .build = openSpeaker, .opcode = AR_OP_GRAPH_OPEN, .answer = ArBasicResult,
     .undo = closeSpeaker, .undo_opcode = AR_OP_GRAPH_CLOSE, .undo_answer = ArBasicResult},
    {.name = "speaker-log", .build = configSpeakerLog, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-mfc", .build = configSpeakerMfc, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-tdm", .build = configSpeakerTdm, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-lane", .build = configSpeakerLane, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "playback-open", .build = openPlayback, .opcode = AR_OP_GRAPH_OPEN, .answer = ArBasicResult,
     .undo = closePlayback, .undo_opcode = AR_OP_GRAPH_CLOSE, .undo_answer = ArBasicResult},
    {.name = "playback-shmem", .build = configPlaybackShmem, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "playback-stream", .build = configPlaybackStream, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "playback-log", .build = configPlaybackLog, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-prepare", .build = graphCmd<AR_SG_SPEAKER, AR_OP_GRAPH_PREPARE>,
     .opcode = AR_OP_GRAPH_PREPARE, .answer = ArBasicResult},
    {.name = "playback-prepare", .build = graphCmd<AR_SG_PLAY, AR_OP_GRAPH_PREPARE>,
     .opcode = AR_OP_GRAPH_PREPARE, .answer = ArBasicResult},
    {.name = "speaker-start", .build = graphCmd<AR_SG_SPEAKER, AR_OP_GRAPH_START>,
     .opcode = AR_OP_GRAPH_START, .answer = ArBasicResult,
     .undo = graphCmd<AR_SG_SPEAKER, AR_OP_GRAPH_STOP>, .undo_opcode = AR_OP_GRAPH_STOP, .undo_answer = ArBasicResult},
    {.name = "playback-start", .build = graphCmd<AR_SG_PLAY, AR_OP_GRAPH_START>,
     .opcode = AR_OP_GRAPH_START, .answer = ArBasicResult,
     .undo = graphCmd<AR_SG_PLAY, AR_OP_GRAPH_STOP>, .undo_opcode = AR_OP_GRAPH_STOP, .undo_answer = ArBasicResult},
    {.name = "speaker-unmute", .local = speakerAction<XuanyuanPowerSpeakerUp>, .undo_local = speakerAction<XuanyuanPowerSpeakerDown>},
};

const ArStep kStepsNoClock[] = {
    {.name = "speaker-pins", .local = speakerAction<XuanyuanPrepareSpeaker>,
     .undo_local = speakerAction<XuanyuanReleaseSpeaker>},
    {.name = "dma-routes", .local = startDma, .undo_local = stopDma},
    {.name = "dma-map", .build = map, .opcode = AR_OP_MEM_MAP, .answer = ArMapped,
     .undo = unmap, .undo_opcode = AR_OP_MEM_UNMAP, .undo_answer = ArBasicResult},
    {.name = "speaker-open", .build = openSpeaker, .opcode = AR_OP_GRAPH_OPEN, .answer = ArBasicResult,
     .undo = closeSpeaker, .undo_opcode = AR_OP_GRAPH_CLOSE, .undo_answer = ArBasicResult},
    {.name = "speaker-log", .build = configSpeakerLog, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-mfc", .build = configSpeakerMfc, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-tdm", .build = configSpeakerTdm, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-lane", .build = configSpeakerLane, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "playback-open", .build = openPlayback, .opcode = AR_OP_GRAPH_OPEN, .answer = ArBasicResult,
     .undo = closePlayback, .undo_opcode = AR_OP_GRAPH_CLOSE, .undo_answer = ArBasicResult},
    {.name = "playback-shmem", .build = configPlaybackShmem, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "playback-stream", .build = configPlaybackStream, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "playback-log", .build = configPlaybackLog, .opcode = AR_OP_SET_CFG, .answer = ArBasicResult},
    {.name = "speaker-prepare", .build = graphCmd<AR_SG_SPEAKER, AR_OP_GRAPH_PREPARE>,
     .opcode = AR_OP_GRAPH_PREPARE, .answer = ArBasicResult},
    {.name = "playback-prepare", .build = graphCmd<AR_SG_PLAY, AR_OP_GRAPH_PREPARE>,
     .opcode = AR_OP_GRAPH_PREPARE, .answer = ArBasicResult},
    {.name = "speaker-start", .build = graphCmd<AR_SG_SPEAKER, AR_OP_GRAPH_START>,
     .opcode = AR_OP_GRAPH_START, .answer = ArBasicResult,
     .undo = graphCmd<AR_SG_SPEAKER, AR_OP_GRAPH_STOP>, .undo_opcode = AR_OP_GRAPH_STOP, .undo_answer = ArBasicResult},
    {.name = "playback-start", .build = graphCmd<AR_SG_PLAY, AR_OP_GRAPH_START>,
     .opcode = AR_OP_GRAPH_START, .answer = ArBasicResult,
     .undo = graphCmd<AR_SG_PLAY, AR_OP_GRAPH_STOP>, .undo_opcode = AR_OP_GRAPH_STOP, .undo_answer = ArBasicResult},
    {.name = "speaker-unmute", .local = speakerAction<XuanyuanPowerSpeakerUp>, .undo_local = speakerAction<XuanyuanPowerSpeakerDown>},
};
}

int xuanyuan_playback_init(XuanyuanPlayback &s, uint8_t *memory, uint64_t address, uint32_t port, uint32_t token,
                          bool audible, void *context, decltype(XuanyuanPlayback::publish) publish,
                          decltype(XuanyuanPlayback::speaker) speaker, decltype(XuanyuanPlayback::startDma) startDma,
                          decltype(XuanyuanPlayback::stopDma) stopDma, bool manageClock)
{
    if (!memory || (address & 4095) || (address >> 32) != 1 ||
        (uint32_t)address > UINT32_MAX - XuanyuanPlaybackBytes || !port || !token ||
        token > UINT32_MAX - AR_SEQ_TOKEN_SPAN || !publish || !speaker || !startDma || !stopDma) return -1;
    s = {};
    s.memory = memory;
    s.address = address;
    s.context = context;
    s.publish = publish;
    s.speaker = speaker;
    s.startDma = startDma;
    s.stopDma = stopDma;
    s.audible = audible;
    ar_seq_init(&s.sequence, manageClock ? kSteps : kStepsNoClock,
                manageClock ? count(kSteps) : count(kStepsNoClock), port, port, token, &s);
    return 0;
}

uint32_t xuanyuan_playback_next(XuanyuanPlayback &s, uint8_t *packet, uint32_t capacity)
{
    const uint32_t bytes = ar_seq_next(&s.sequence, packet, capacity);
    if (bytes) {
        GprPacket gpr = {};
        if (gpr_decode(packet, bytes, &gpr) != GprOk) {
            ar_seq_abort(&s.sequence, ArSeqErrBuild, 0);
            return 0;
        }
        s.expectedSource = gpr.dst_port;
    }
    return bytes;
}

int xuanyuan_playback_receive(XuanyuanPlayback &s, const uint8_t *packet, uint32_t bytes)
{
    ArAnswer answer = {};
    const int kind = ar_parse(packet, bytes, &answer);
    if (kind <= 0 || answer.src_domain != GPR_DOMAIN_ADSP || answer.dst_domain != GPR_DOMAIN_APPS)
        return ArSeqIgnored;
    if (kind == ArWriteDone && s.pumping && s.sequence.state == ArSeqUp) {
        if (answer.src_port != kStockWriteInstance) return ArSeqIgnored;
        const int completed = ar_pump_done(&s.pump, &answer);
        if (completed < 0) {
            s.pumping = false;
            ar_seq_abort(&s.sequence, ArSeqErrAnswer, 0);
            return ArSeqError;
        }
        return completed ? ArSeqAdvanced : ArSeqIgnored;
    }
    if (answer.src_port != s.expectedSource) return ArSeqIgnored;
    const auto &sequence = s.sequence;
    if (kind == ArBasicResult && !answer.status && sequence.pending_answer != ArBasicResult)
        return ArSeqIgnored;
    if (kind == ArPrmDone && answer.opcode != (sequence.pending_opcode == AR_OP_PRM_REQUEST ?
            AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE))
        return ArSeqIgnored;
    return ar_seq_receive(&s.sequence, packet, bytes);
}

int xuanyuan_playback_start_pcm(XuanyuanPlayback &s)
{
    if (s.sequence.state != ArSeqUp || s.pumping) return -1;
    const int rc = ar_pump_init(&s.pump, s.address + kPcmOffset, s.sequence.handle, s.sequence.port,
                              kPcmSlots, kPeriodBytes, kPcmDepth, kPcmTimeoutMs);
    s.pumping = !rc;
    return rc;
}

void xuanyuan_playback_stop_pcm(XuanyuanPlayback &s)
{
    s.pumping = false;
}

uint32_t xuanyuan_playback_write(XuanyuanPlayback &s, const int16_t samples[XuanyuanPeriodSamples],
                                 uint8_t *packet, uint32_t capacity, uint32_t nowMs)
{
    if (!s.pumping || s.sequence.state != ArSeqUp || !samples) return 0;
    const int slot = ar_pump_free_slot(&s.pump);
    if (slot < 0) return 0;
    const uint32_t offset = kPcmOffset + uint32_t(slot) * kPeriodBytes;
    memcpy(s.memory + offset, samples, kPeriodBytes);
    if (s.publish(s.context, offset, kPeriodBytes)) return 0;
    return ar_pump_write(&s.pump, packet, capacity, nowMs);
}

void xuanyuan_playback_tone(uint32_t period, int16_t samples[XuanyuanPeriodSamples])
{
    // 750 Hz at about -42 dBFS peak, with separate left/right intervals
    // and a 20 ms fade at each edge.
    constexpr int wave[] = {0, 25, 50, 74, 98, 121, 142, 162, 181, 198, 213, 226, 237, 245, 251, 255, 256};
    constexpr unsigned left = 24, right = 106, length = 64, fade = 960;
    memset(samples, 0, kPeriodBytes);
    if (period < left || (period >= left + length && period < right) || period >= right + length) return;
    const unsigned channel = period >= right;
    const unsigned start = (period - (channel ? right : left)) * XuanyuanPeriodFrames;
    for (unsigned frame = 0; frame < XuanyuanPeriodFrames; ++frame) {
        const unsigned position = start + frame;
        const unsigned remaining = length * XuanyuanPeriodFrames - 1 - position;
        unsigned gain = position < remaining ? position : remaining;
        if (gain > fade) gain = fade;
        const unsigned phase = position & 63u, index = phase & 15u;
        const int value = wave[phase & 16u ? 16u - index : index] * int(gain) / int(fade);
        samples[frame * 2 + channel] = int16_t(phase & 32u ? -value : value);
    }
}
