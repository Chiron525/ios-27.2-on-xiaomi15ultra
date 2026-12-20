/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The TI v7 tuning format used by the two amplifiers in the stock xuanyuan ODM. */
#include "XuanyuanTas25xxTuning.h"
#ifdef KERNEL
#include <sys/systm.h>
#else
#include <string.h>
#endif

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int blockTake(XuanyuanTasBlock *source, size_t length, XuanyuanTasBlock *out)
{
    if (length > source->length) return XuanyuanTasInvalid;
    *out = (XuanyuanTasBlock){source->bytes, length};
    source->bytes += length;
    source->length -= length;
    return 0;
}

static int readBlock(XuanyuanTasBlock *source, XuanyuanTasBlock *out)
{
    XuanyuanTasBlock size;
    if (blockTake(source, 4, &size)) return XuanyuanTasInvalid;
    return blockTake(source, le32(size.bytes), out);
}

enum CommandId { Write, BulkWrite, UpdateBits, Delay };

typedef struct {
    enum CommandId id;
    uint32_t value;
    XuanyuanTasBlock body;
} Command;

static int readCommand(XuanyuanTasBlock *source, Command *out)
{
    static const uint8_t argumentBytes[] = {1, 4, 2, 0};
    XuanyuanTasBlock header;
    if (blockTake(source, 5, &header)) return XuanyuanTasInvalid;
    unsigned opcode = header.bytes[0];
    if (opcode > Delay) return XuanyuanTasUnsupported;
    out->id = (enum CommandId)opcode;
    out->value = le32(header.bytes + 1);
    if (blockTake(source, argumentBytes[opcode], &out->body)) return XuanyuanTasInvalid;
    if (opcode == Delay) return out->value <= 500 ? 0 : XuanyuanTasInvalid;
    if (out->value >= (1u << 23)) return XuanyuanTasInvalid;
    if (opcode == BulkWrite) {
        const uint32_t length = le32(out->body.bytes);
        if (!length || length > 128u - (out->value & 127u)) return XuanyuanTasInvalid;
        return blockTake(source, length, &out->body);
    }
    return 0;
}

static int blockCheck(XuanyuanTasBlock block)
{
    while (block.length) {
        Command command;
        int rc = readCommand(&block, &command);
        if (rc) return rc;
    }
    return 0;
}

static int selectProfiles(XuanyuanTasBlock profile, XuanyuanTasTuning *tuning)
{
    static const char stereo[] = "music_18dB_stereo";
    XuanyuanTasBlock count;
    if (blockTake(&profile, 1, &count) || !count.bytes[0]) return XuanyuanTasInvalid;
    unsigned stereo_matches = 0, voice_matches = 0;
    for (unsigned i = 0; i < count.bytes[0]; ++i) {
        XuanyuanTasBlock fields;
        if (blockTake(&profile, 68, &fields)) return XuanyuanTasInvalid; // Name followed by a u32 mode.
        XuanyuanTasBlock stages[4];
        for (unsigned p = 0; p < 4; ++p) {
            if (readBlock(&profile, &stages[p])) return XuanyuanTasInvalid;
        }
        const int is_stereo = !memcmp(fields.bytes, stereo, sizeof(stereo));
        const int is_voice = !memcmp(fields.bytes, "voice", sizeof("voice"));
        if (!is_stereo && !is_voice) continue;
        unsigned *matches = is_stereo ? &stereo_matches : &voice_matches;
        if (++*matches != 1) return XuanyuanTasInvalid;
        for (unsigned p = 0; p < 4; ++p) {
            if (!stages[p].length || blockCheck(stages[p])) return XuanyuanTasInvalid;
        }
        if (is_voice) {
            tuning->voice_profile = (XuanyuanTasProfile){stages[0], stages[1], stages[2], stages[3]};
        } else {
            tuning->pre_power_up = stages[0];
            tuning->post_power_up = stages[1];
            tuning->pre_power_down = stages[2];
            tuning->post_power_down = stages[3];
        }
    }
    return stereo_matches == 1 && voice_matches == 1 && !profile.length ? 0 : XuanyuanTasInvalid;
}

static int selectFormat(XuanyuanTasBlock table, const char *wanted, size_t nameBytes, XuanyuanTasBlock *out)
{
    XuanyuanTasBlock count;
    if (out->bytes || blockTake(&table, 4, &count)) return XuanyuanTasInvalid;
    const uint32_t entries = le32(count.bytes);
    for (uint32_t i = 0; i < entries; ++i) {
        XuanyuanTasBlock name, commands;
        if (blockTake(&table, nameBytes, &name) || readBlock(&table, &commands)) return XuanyuanTasInvalid;
        if (memcmp(name.bytes, wanted, nameBytes)) continue;
        if (out->bytes || !commands.length || blockCheck(commands)) return XuanyuanTasInvalid;
        *out = commands;
    }
    return !table.length && out->bytes ? 0 : XuanyuanTasInvalid;
}

static int blockOperations(XuanyuanTasBlock blocks, XuanyuanTasTuning *tuning)
{
    XuanyuanTasBlock count;
    if (blockTake(&blocks, 4, &count)) return XuanyuanTasInvalid;
    for (uint32_t i = 0; i < le32(count.bytes); ++i) {
        XuanyuanTasBlock tag, item;
        if (blockTake(&blocks, 5, &tag) || readBlock(&blocks, &item)) return XuanyuanTasInvalid;
        XuanyuanTasBlock *out = 0;
        if (!memcmp(tag.bytes, "SWRST", 5)) out = &tuning->reset;
        else if (!memcmp(tag.bytes, "MUTE0", 5)) out = &tuning->mute;
        else if (!memcmp(tag.bytes, "RXFMT", 5)) {
            if (selectFormat(item, "32BIT", sizeof("32BIT") - 1, &tuning->rx_format)) return XuanyuanTasInvalid;
        } else if (!memcmp(tag.bytes, "TXFMT", 5)) {
            static const char feedback[] = "24_TDM_02_16_1";
            if (selectFormat(item, feedback, sizeof(feedback) - 1, &tuning->feedback_format)) return XuanyuanTasInvalid;
        } else if (!memcmp(tag.bytes, "PWRCK", 5)) {
            // The vendor reads this register and compares the result to the
            // record's expected value. Its operation byte shares the write layout.
            Command check;
            if (tuning->power_register || readCommand(&item, &check) || item.length ||
                check.id != Write || !check.value) return XuanyuanTasInvalid;
            tuning->power_register = check.value;
            tuning->power_value = check.body.bytes[0];
        }
        if (out) {
            if (out->bytes || !item.length || blockCheck(item)) return XuanyuanTasInvalid;
            *out = item;
        }
    }
    return !blocks.length && tuning->reset.bytes && tuning->mute.bytes && tuning->rx_format.bytes &&
        tuning->feedback_format.bytes && tuning->power_register ? 0 : XuanyuanTasInvalid;
}

int xuanyuan_tas_open(const uint8_t *data, size_t length, XuanyuanTasTuning tuning[XuanyuanTasChannels])
{
    if (!data || !tuning || length < 127 || length > 64 * 1024) return XuanyuanTasInvalid;
    XuanyuanTasBlock source = {data, length}, tag, header;
    if (blockTake(&source, 5, &tag) || memcmp(tag.bytes, "HEADR", 5) ||
        readBlock(&source, &header) || header.length < 80) return XuanyuanTasInvalid;
    if (le32(header.bytes) != 7 || le32(header.bytes + 76) != XuanyuanTasChannels)
        return XuanyuanTasUnsupported;

    XuanyuanTasTuning result[XuanyuanTasChannels] = {{0}};
    unsigned channel = 0;
    while (source.length) {
        XuanyuanTasBlock body;
        if (blockTake(&source, 5, &tag) || readBlock(&source, &body)) return XuanyuanTasInvalid;
        if (!memcmp(tag.bytes, "INITP", 5)) {
            if (channel == XuanyuanTasChannels || !body.length || blockCheck(body))
                return XuanyuanTasInvalid;
            result[channel++].init = body;
            continue;
        }
        if (!channel) return XuanyuanTasInvalid;
        XuanyuanTasTuning *amp = &result[channel - 1];
        if (!memcmp(tag.bytes, "PROFP", 5)) {
            if (amp->pre_power_up.bytes || selectProfiles(body, amp)) return XuanyuanTasInvalid;
        } else if (!memcmp(tag.bytes, "BLKOP", 5)) {
            if (amp->reset.bytes || blockOperations(body, amp)) return XuanyuanTasInvalid;
        }
    }
    if (channel != XuanyuanTasChannels) return XuanyuanTasInvalid;
    for (unsigned i = 0; i < channel; ++i) {
        if (!result[i].init.bytes || !result[i].reset.bytes || !result[i].mute.bytes ||
            !result[i].pre_power_up.bytes) return XuanyuanTasInvalid;
    }
    memcpy(tuning, result, sizeof(result));
    return 0;
}

int xuanyuan_tas_apply(XuanyuanTasBlock block, const XuanyuanTasIo *io)
{
    if (!block.bytes || !block.length || !io || !io->write || !io->update || !io->delay_ms)
        return XuanyuanTasInvalid;
    int rc = blockCheck(block);
    if (rc) return rc;
    while (block.length) {
        Command command;
        rc = readCommand(&block, &command);
        if (rc) return rc;
        switch (command.id) {
        case Write:
        case BulkWrite:
            rc = io->write(io->cookie, command.value, command.body.bytes, command.body.length);
            break;
        case UpdateBits:
            rc = io->update(io->cookie, command.value, command.body.bytes[0], command.body.bytes[1]);
            break;
        case Delay:
            io->delay_ms(io->cookie, command.value);
            break;
        }
        if (rc) return XuanyuanTasIoFailed;
    }
    return 0;
}
