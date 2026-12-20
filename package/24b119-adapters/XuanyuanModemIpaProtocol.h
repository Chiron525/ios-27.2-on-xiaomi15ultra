#ifndef XUANYUAN_MODEM_IPA_PROTOCOL_H
#define XUANYUAN_MODEM_IPA_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline uint16_t xy_ipa_be16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static inline uint16_t xy_ipa_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[1] << 8 | p[0]);
}

static inline void xy_ipa_put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static inline void xy_ipa_put_le32(uint8_t *p, uint32_t value)
{
    xy_ipa_put_le16(p, (uint16_t)value);
    xy_ipa_put_le16(p + 2, (uint16_t)(value >> 16));
}

static inline uint8_t xy_ipa_ip_version(const uint8_t *ip, size_t len)
{
    if (!ip || !len) return 0;
    uint8_t version = ip[0] >> 4;
    if (version == 4 && len >= 20) {
        size_t header = (size_t)(ip[0] & 15u) * 4u;
        if (header >= 20 && header <= len && xy_ipa_be16(ip + 2) == len) return 4;
    }
    if (version == 6 && len >= 40 && xy_ipa_be16(ip + 4) == len - 40) return 6;
    return 0;
}

static inline bool xy_ipa_qmap_version(uint32_t v)
{
    return v == 1 || v == 4 || v == 5;
}

static inline size_t xy_ipa_qmap_encode(uint32_t version, bool checksum, uint8_t mux,
                                       const uint8_t *ip, size_t len, uint8_t *out, size_t cap)
{
    if (!out || !xy_ipa_qmap_version(version) || mux < 1 || mux > 4 ||
        len > UINT16_MAX || !xy_ipa_ip_version(ip, len)) return 0;

    // The v5 uplink endpoint does not interpret pad length when NextHdr is set.
    size_t pad = version == 5 ? 0 : (4u - (len & 3u)) & 3u;
    size_t header = (version == 5 || (version == 4 && checksum)) ? 8 : 4;
    if (len + pad > UINT16_MAX || cap < header + len + pad) return 0;
    out[0] = (uint8_t)(pad | (version == 5 ? 0x40u : 0));
    out[1] = mux;
    out[2] = (uint8_t)((len + pad) >> 8);
    out[3] = (uint8_t)(len + pad);

    // Only request offload for unfragmented TCP/UDP with a complete L4 header.
    bool ipv4 = (ip[0] >> 4) == 4;
    size_t l4 = ipv4 ? (size_t)(ip[0] & 15u) * 4u : 40;
    uint8_t proto = ip[ipv4 ? 9 : 6];
    bool offload = checksum && (!ipv4 || (xy_ipa_be16(ip + 6) & 0x3fffu) == 0) &&
        ((proto == 6 && len - l4 >= 20) || (proto == 17 && len - l4 >= 8));
    if (version == 5) {
        out[4] = 2u << 1;
        out[5] = offload ? 0x80u : 0;
        out[6] = 0;
        out[7] = 0;
    } else if (header == 8) {
        uint16_t info = offload ? (proto == 17 ? 0xc006u : 0x8010u) : 0;
        out[4] = 0;
        out[5] = offload ? (uint8_t)l4 : 0;
        out[6] = (uint8_t)(info >> 8);
        out[7] = (uint8_t)info;
    }
    for (size_t i = 0; i < len; ++i) out[header + i] = ip[i];
    for (size_t i = 0; i < pad; ++i) out[header + len + i] = 0;
    return header + len + pad;
}

struct xy_ipa_qmap_frame {
    uint8_t mux;
    uint8_t ip_version;
    const uint8_t *payload;
    size_t length;
};

// Return one IP packet, a command (2), end (0), or a malformed frame (-1).
// If framing was valid, the caller can continue after a rejected payload.
static inline int xy_ipa_qmap_next(uint32_t version, bool checksum, const uint8_t *buf,
                                  size_t len, size_t *cursor, struct xy_ipa_qmap_frame *frame)
{
    if (!cursor || !frame || !buf || *cursor > len || !xy_ipa_qmap_version(version)) return -1;
    size_t pos = *cursor;
    if (pos == len) return 0;
    *cursor = len;
    if (len - pos < 4) return -1;
    uint8_t flags = buf[pos];
    uint8_t mux = buf[pos + 1];
    size_t payload = xy_ipa_be16(buf + pos + 2);
    pos += 4;
    bool valid_extension = true;
    if (flags & 0x40u) {
        if (version != 5) return -1;
        bool more;
        do {
            if (len - pos < 4) return -1;
            more = (buf[pos] & 1u) != 0;
            if ((buf[pos] >> 1) != 2u) valid_extension = false;
            pos += 4;
        } while (more);
    }

    bool command = (flags & 0x80u) != 0;
    size_t tail = version == 4 && checksum && !command ? 8 : 0;
    size_t pad = flags & 0x3fu;
    if (payload > len - pos || tail > len - pos - payload) return -1;
    *cursor = pos + payload + tail;
    if (!valid_extension || pad >= payload || mux > 4 || (!command && !mux)) return -1;

    frame->mux = mux;
    frame->payload = buf + pos;
    frame->length = payload - pad;
    frame->ip_version = command ? 0 : xy_ipa_ip_version(frame->payload, frame->length);
    if (command) return frame->length >= 8 ? 2 : -1;
    return frame->ip_version ? 1 : -1;
}

enum {
    XY_IPA_QMI_REQ = 0,
    XY_IPA_QMI_RSP = 2,
    XY_IPA_QMI_IND = 4,
    XY_IPA_QMI_IND_REGISTER = 0x20,
    XY_IPA_QMI_INIT_MODEM = 0x21,
    XY_IPA_QMI_INIT_IND = 0x22,
    XY_IPA_QMI_INSTALL_FILTER = 0x23,
    XY_IPA_QMI_FILTER_INSTALLED = 0x24,
    XY_IPA_QMI_DRIVER_DONE = 0x35,
    XY_IPA_QMI_HEADER_SIZE = 7,
    XY_IPA_FILTER_V01_SIZE = 172,
    XY_IPA_FILTER_EX_SIZE = 173,
    XY_IPA_GSI_ELEMENT_SIZE = 16,
};

struct xy_ipa_qmi_msg {
    uint8_t control;
    uint16_t transaction;
    uint16_t id;
    const uint8_t *body;
    size_t length;
};

struct xy_ipa_qmi_tlv {
    uint8_t type;
    const uint8_t *value;
    uint16_t length;
};

static inline int xy_ipa_qmi_next(const struct xy_ipa_qmi_msg *msg, size_t *pos,
                                 struct xy_ipa_qmi_tlv *tlv)
{
    if (*pos > msg->length) return -1;
    if (*pos == msg->length) return 0;
    size_t remaining = msg->length - *pos;
    if (remaining < 3) return -1;
    const uint8_t *p = msg->body + *pos;
    uint16_t length = xy_ipa_le16(p + 1);
    if (length > remaining - 3) return -1;
    tlv->type = p[0];
    tlv->length = length;
    tlv->value = p + 3;
    *pos += 3u + length;
    return 1;
}

static inline bool xy_ipa_qmi_find(const struct xy_ipa_qmi_msg *msg, uint8_t type,
                                  struct xy_ipa_qmi_tlv *tlv)
{
    size_t pos = 0;
    while (xy_ipa_qmi_next(msg, &pos, tlv) == 1) {
        if (tlv->type == type) return true;
    }
    return false;
}

static inline bool xy_ipa_qmi_decode(const uint8_t *wire, size_t len, struct xy_ipa_qmi_msg *msg)
{
    if (!wire || !msg || len < XY_IPA_QMI_HEADER_SIZE) return false;
    uint8_t control = wire[0];
    size_t body_size = xy_ipa_le16(wire + 5);
    if (body_size != len - XY_IPA_QMI_HEADER_SIZE ||
        (control != XY_IPA_QMI_REQ && control != XY_IPA_QMI_RSP && control != XY_IPA_QMI_IND)) {
        return false;
    }

    msg->control = control;
    msg->transaction = xy_ipa_le16(wire + 1);
    msg->id = xy_ipa_le16(wire + 3);
    msg->body = wire + XY_IPA_QMI_HEADER_SIZE;
    msg->length = body_size;

    size_t pos = 0;
    int step;
    bool result = false;
    bool status = false;
    struct xy_ipa_qmi_tlv tlv;
    while ((step = xy_ipa_qmi_next(msg, &pos, &tlv)) == 1) {
        if ((control == XY_IPA_QMI_RSP || msg->id == XY_IPA_QMI_INIT_IND) && tlv.type == 2) {
            if (result || tlv.length != 4) return false;
            result = true;
        }
        if (msg->id == XY_IPA_QMI_IND_REGISTER && control == XY_IPA_QMI_REQ &&
            tlv.type >= 0x10 && tlv.type <= 0x14 && tlv.length != 1) return false;
        if (msg->id == XY_IPA_QMI_INIT_MODEM && control == XY_IPA_QMI_RSP &&
            ((tlv.type == 0x12 && tlv.length != 1) ||
             ((tlv.type == 0x10 || tlv.type == 0x11) && tlv.length != 4))) return false;
        if (msg->id == XY_IPA_QMI_DRIVER_DONE && control == XY_IPA_QMI_REQ && tlv.type == 1) {
            if (status || tlv.length != 1) return false;
            status = true;
        }
        if (msg->id == XY_IPA_QMI_INSTALL_FILTER && control == XY_IPA_QMI_REQ) {
            if (tlv.type == 0x10 || tlv.type == 0x15 || tlv.type == 0x16) {
                size_t entry = tlv.type == 0x10 ? XY_IPA_FILTER_V01_SIZE : XY_IPA_FILTER_EX_SIZE;
                if (!tlv.length || tlv.length != 1u + tlv.value[0] * entry) return false;
            }
        }
    }
    if (step < 0 || (control == XY_IPA_QMI_RSP && !result)) return false;
    if (msg->id == XY_IPA_QMI_INIT_IND && (control != XY_IPA_QMI_IND || !result)) return false;
    if (msg->id == XY_IPA_QMI_DRIVER_DONE && control == XY_IPA_QMI_REQ && !status) return false;
    return true;
}

static inline bool xy_ipa_qmi_header(uint8_t *wire, size_t cap, uint8_t control,
                                    uint16_t transaction, uint16_t id, size_t len)
{
    if (!wire || cap < XY_IPA_QMI_HEADER_SIZE || len > cap - XY_IPA_QMI_HEADER_SIZE ||
        len > UINT16_MAX ||
        (control != XY_IPA_QMI_REQ && control != XY_IPA_QMI_RSP && control != XY_IPA_QMI_IND)) {
        return false;
    }
    wire[0] = control;
    xy_ipa_put_le16(wire + 1, transaction);
    xy_ipa_put_le16(wire + 3, id);
    xy_ipa_put_le16(wire + 5, (uint16_t)len);
    return true;
}

static inline size_t xy_ipa_qmi_result(uint8_t *body, size_t cap, uint16_t result, uint16_t error)
{
    if (!body || cap < 7) return 0;
    body[0] = 0x02;
    xy_ipa_put_le16(body + 1, 4);
    xy_ipa_put_le16(body + 3, result);
    xy_ipa_put_le16(body + 5, error);
    return 7;
}

static inline size_t xy_ipa_qmi_init_body(uint8_t *body, size_t cap, uint32_t sram_base,
                                         uint32_t control_ep, uint64_t stats_pa)
{
    // v5.5 SRAM offsets. Route table size is encoded as the last modem index.
    static const struct {
        uint8_t type;
        uint8_t len;
        uint8_t relative;
        uint32_t first;
        uint32_t second;
    } fields[] = {
        {0x10, 4, 0, 3, 0},               // Android platform
        {0x11, 8, 3, 0x1708, 0x1947},     // modem headers, inclusive end
        {0x12, 8, 1, 0x1528, 10},         // non-hash routes
        {0x13, 8, 1, 0x1668, 10},
        {0x14, 4, 1, 0x1308, 0},          // non-hash filters
        {0x15, 4, 1, 0x1408, 0},
        {0x16, 8, 1, 0x3938, 0x0d48},     // modem SRAM
        {0x17, 4, 0, 0, 0},               // AP control destination endpoint (AP_MODEM_RX)
        {0x19, 8, 3, 0x1b40, 0x265f},     // modem header processing contexts
        {0x1b, 8, 1, 0x1488, 10},         // hash routes
        {0x1c, 8, 1, 0x15c8, 10},
        {0x1d, 4, 1, 0x1288, 0},          // hash filters
        {0x1e, 4, 1, 0x1388, 0},
        {0x1f, 4, 1, 0x2868, 0},          // modem quota statistics
        {0x20, 4, 0, 0x60, 0},
        {0x21, 4, 1, 0x3910, 0},          // drop statistics
        {0x22, 4, 0, 0x20, 0},
        {0x23, 10, 1, 0x2cd0, 68u * 16u}, // filter/route statistics
        {0x24, 8, 0, 0, 0xd800},          // Q6 SMEM size
        {0x25, 8, 0, 0, 0x800},           // peripheral statistics in SMEM
    };
    if (!body || sram_base > UINT32_MAX - 0x3938u || stats_pa > UINT32_MAX) return 0;
    size_t used = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        uint8_t type = fields[i].type;
        size_t len = fields[i].len;
        if (type == 0x25 && !stats_pa) break;
        if (cap - used < 3u + len) return 0;
        uint32_t first = fields[i].first;
        uint32_t second = fields[i].second;
        if (fields[i].relative & 1u) first += sram_base;
        if (fields[i].relative & 2u) second += sram_base;
        if (type == 0x17) first = control_ep;
        if (type == 0x25) first = (uint32_t)stats_pa;
        body[used] = type;
        xy_ipa_put_le16(body + used + 1, (uint16_t)len);
        xy_ipa_put_le32(body + used + 3, first);
        if (len >= 8) xy_ipa_put_le32(body + used + 7, second);
        if (type == 0x23) {
            body[used + 11] = 128;
            body[used + 12] = 195;
        }
        used += 3u + len;
    }
    return used;
}

static inline uint16_t xy_ipa_ring_next(uint16_t index, uint16_t count)
{
    return (uint32_t)index + 1u < count ? (uint16_t)(index + 1u) : 0;
}

static inline bool xy_ipa_ring_index(uint64_t base, uint64_t ptr, uint16_t count, uint16_t *index)
{
    if (!index || ptr < base) return false;
    uint64_t delta = ptr - base;
    if (delta % XY_IPA_GSI_ELEMENT_SIZE || delta / XY_IPA_GSI_ELEMENT_SIZE >= count) return false;
    *index = (uint16_t)(delta / XY_IPA_GSI_ELEMENT_SIZE);
    return true;
}

enum {
    XY_IPA_FILTER_INSTALL_EX = 0x2c,
    XY_IPA_FILTER_INSTALL_EX_V01 = 0x37,
    XY_IPA_FILTER_INSTALLED = 0x24,
    XY_IPA_FILTER_MAX = 32,
    XY_IPA_FILTER_RULE_BYTES = 160,
};

struct xy_ipa_filter_batch {
    size_t len4;
    size_t len6;
    uint32_t count4;
    uint32_t count6;
    uint32_t spec_count;
    uint32_t ex_count;
    uint32_t spec_ids[XY_IPA_FILTER_MAX];
    uint32_t ex_ids[XY_IPA_FILTER_MAX];
};

static inline uint32_t xy_ipa_le32(const uint8_t *p)
{
    return (uint32_t)xy_ipa_le16(p) | (uint32_t)xy_ipa_le16(p + 2) << 16;
}

static inline void xy_ipa_put_le64(uint8_t *p, uint64_t value)
{
    xy_ipa_put_le32(p, (uint32_t)value);
    xy_ipa_put_le32(p + 4, (uint32_t)(value >> 32));
}

static inline void xy_ipa_copy(uint8_t *dst, const uint8_t *src, size_t len)
{
    for (size_t i = 0; i < len; ++i) dst[i] = src[i];
}

// ipa_filter_rule_type_v01 has a fixed 150-byte QMI representation.
// Hardware stores offsets in an aligned prefix and then equation values.
static inline size_t xy_ipa_filter_rule(uint8_t *out, size_t cap, const uint8_t *r,
                                       uint32_t action, bool route, uint32_t index,
                                       uint32_t id, uint32_t priority)
{
    if (cap < XY_IPA_FILTER_RULE_BYTES || action > 3 || (route && index > UINT8_MAX) ||
        id >= 0x3ffu || priority >= 0x400u) return 0;
    uint16_t mask = xy_ipa_le16(r);
    uint64_t header = ((uint64_t)(route ? index : 0) << 16) |
        ((uint64_t)priority << 32) | ((uint64_t)id << 42) |
        ((uint64_t)action << 52) | (1ull << 62);
    for (size_t i = 0; i < XY_IPA_FILTER_RULE_BYTES; ++i) out[i] = 0;
    if (!mask) {
        xy_ipa_put_le64(out, header | (1u << 5)); // zero-mask MEQ32 matches all
        return 24;
    }

    uint8_t range = r[6], meq32 = r[17], ihl_meq32 = r[53], meq128 = r[72];
    if (range > 2 || meq32 > 2 || ihl_meq32 > 2 || meq128 > 2) return 0;
    size_t extra = (r[2] != 0) + (r[4] != 0) + (r[36] != 0) + meq128 + meq32 +
        ihl_meq32 + range + (r[47] != 0) + (r[43] != 0);
    if (extra >= 14) return 0;
    size_t offsets = 8;
    size_t values = extra ? (extra <= 8 ? 16 : 24) : 8;
    xy_ipa_put_le64(out, header | mask);

    // The TOS position is reserved for PURE_ACK at this revision.
    if (r[2]) out[offsets++] = 0;
    if (r[4]) out[offsets++] = r[5];
    if (r[36]) out[offsets++] = r[37];
    for (uint8_t i = 0; i < meq128; ++i) {
        const uint8_t *eq = r + 73 + 33u * i;
        out[offsets++] = eq[0];
        xy_ipa_copy(out + values, eq + 1, 8);
        xy_ipa_copy(out + values + 8, eq + 17, 8);
        xy_ipa_copy(out + values + 16, eq + 9, 8);
        xy_ipa_copy(out + values + 24, eq + 25, 8);
        values += 32;
    }
    for (uint8_t i = 0; i < meq32; ++i) {
        const uint8_t *eq = r + 18 + 9u * i;
        out[offsets++] = eq[0];
        xy_ipa_copy(out + values, eq + 1, 8);
        values += 8;
    }
    for (uint8_t i = 0; i < ihl_meq32; ++i) {
        const uint8_t *eq = r + 54 + 9u * i;
        out[offsets++] = eq[0];
        xy_ipa_copy(out + values, eq + 1, 8);
        values += 8;
    }
    if (r[139]) {
        xy_ipa_copy(out + values, r + 141, 8);
        values += 8;
    }
    for (uint8_t i = 0; i < range; ++i) {
        const uint8_t *eq = r + 7 + 5u * i;
        out[offsets++] = eq[0];
        xy_ipa_copy(out + values, eq + 3, 2); // hardware expects high then low
        xy_ipa_copy(out + values + 2, eq + 1, 2);
        values += 4;
    }
    if (r[47]) {
        out[offsets++] = r[48];
        xy_ipa_copy(out + values, r + 49, 4);
        values += 4;
    }
    if (r[43]) {
        out[offsets++] = r[44];
        xy_ipa_copy(out + values, r + 45, 2);
        values += 4;
    }
    if (r[38]) {
        xy_ipa_put_le32(out + values, xy_ipa_le32(r + 39) & 0xfffffu);
        values += 4;
    }
    return (values + 7u) & ~(size_t)7u;
}

// The caller provides inactive DMA buffers. Publish the new pointers only after
// successful validation, then acknowledge the rule IDs in the QMI response.
static inline bool xy_ipa_filter_compile(const struct xy_ipa_qmi_msg *msg,
                                         uint8_t *v4, size_t cap4, uint8_t *v6, size_t cap6,
                                         struct xy_ipa_filter_batch *batch)
{
    bool extended = msg->id == XY_IPA_FILTER_INSTALL_EX || msg->id == XY_IPA_FILTER_INSTALL_EX_V01;
    if (msg->control != XY_IPA_QMI_REQ || (!extended && msg->id != XY_IPA_QMI_INSTALL_FILTER)) {
        return false;
    }

    batch->len4 = batch->len6 = 0;
    batch->count4 = batch->count6 = batch->spec_count = batch->ex_count = 0;
    size_t pos = 0;
    int step;
    bool clear4 = false, clear6 = false;
    struct xy_ipa_qmi_tlv tlv;
    while ((step = xy_ipa_qmi_next(msg, &pos, &tlv)) == 1) {
        if (tlv.type == 0x12 || tlv.type == 0x13) {
            if (tlv.length != 4) return false;
            if (tlv.type == 0x12) clear4 = xy_ipa_le32(tlv.value) == 0;
            else clear6 = xy_ipa_le32(tlv.value) == 0;
            continue;
        }
        if (tlv.type != 0x10 && tlv.type != 0x15 && (extended || tlv.type != 0x16)) continue;
        bool v01 = !extended && tlv.type == 0x10;
        size_t entry = v01 ? XY_IPA_FILTER_V01_SIZE : XY_IPA_FILTER_EX_SIZE;
        if (!tlv.length || tlv.length != 1u + tlv.value[0] * entry) return false;
        for (uint8_t i = 0; i < tlv.value[0]; ++i) {
            if (batch->spec_count + batch->ex_count >= XY_IPA_FILTER_MAX) return false;
            const uint8_t *spec = tlv.value + 1 + (size_t)i * entry;
            const uint8_t *rule = spec + (v01 ? 4 : 0);
            uint32_t family = xy_ipa_le32(rule);
            if (family > 1) return false;
            uint8_t *dst = family ? v6 : v4;
            size_t cap = family ? cap6 : cap4;
            size_t *used = family ? &batch->len6 : &batch->len4;
            uint32_t *count = family ? &batch->count6 : &batch->count4;
            uint32_t id = v01 ? batch->spec_count + 1 : xy_ipa_le32(rule + 168);
            if (!dst || cap - *used < 8) return false;
            size_t n = xy_ipa_filter_rule(dst + *used, cap - *used - 8, rule + 4,
                xy_ipa_le32(rule + 154), rule[158] != 0, xy_ipa_le32(rule + 159), id, *count + 1);
            if (!n) return false;
            *used += n;
            ++*count;
            if (v01) batch->spec_ids[batch->spec_count++] = xy_ipa_le32(spec);
            else batch->ex_ids[batch->ex_count++] = id;
        }
    }
    if (step < 0) return false;
    if (clear4 || batch->count4) {
        if (!v4 || cap4 - batch->len4 < 8) return false;
        xy_ipa_put_le64(v4 + batch->len4, 0);
        batch->len4 += 8;
    }
    if (clear6 || batch->count6) {
        if (!v6 || cap6 - batch->len6 < 8) return false;
        xy_ipa_put_le64(v6 + batch->len6, 0);
        batch->len6 += 8;
    }
    return true;
}

static inline size_t xy_ipa_filter_ids(uint8_t *out, size_t cap, uint8_t type,
                                       const uint32_t *ids, uint32_t count, bool handles)
{
    uint16_t length = (uint16_t)(1u + count * (handles ? 8u : 4u));
    if (cap < 3u + length) return 0;
    out[0] = type;
    xy_ipa_put_le16(out + 1, length);
    out[3] = (uint8_t)count;
    size_t pos = 4;
    for (uint32_t i = 0; i < count; ++i) {
        xy_ipa_put_le32(out + pos, ids[i]);
        pos += 4;
        if (handles) {
            xy_ipa_put_le32(out + pos, 0x100u + i);
            pos += 4;
        }
    }
    return pos;
}

static inline size_t xy_ipa_filter_result(uint8_t *out, size_t cap,
                                          const struct xy_ipa_filter_batch *batch, bool extended)
{
    size_t used = xy_ipa_qmi_result(out, cap, 0, 0);
    if (!used) return 0;
    if (batch->spec_count) {
        size_t n = xy_ipa_filter_ids(out + used, cap - used, 0x10,
            batch->spec_ids, batch->spec_count, true);
        if (!n) return 0;
        used += n;
    }
    if (batch->ex_count) {
        size_t n = xy_ipa_filter_ids(out + used, cap - used, extended ? 0x10 : 0x11,
            batch->ex_ids, batch->ex_count, false);
        if (!n) return 0;
        used += n;
    }
    return used;
}

static inline size_t xy_ipa_filter_notice(uint8_t *out, size_t cap,
                                          const struct xy_ipa_filter_batch *batch, uint32_t ep)
{
    if (cap < 12) return 0;
    out[0] = 0x01;                        // source endpoint (AP_MODEM_TX)
    xy_ipa_put_le16(out + 1, 4);
    xy_ipa_put_le32(out + 3, ep);
    out[7] = 0x02;                        // install status
    xy_ipa_put_le16(out + 8, 2);
    xy_ipa_put_le16(out + 10, 0);
    size_t used = xy_ipa_filter_ids(out + 12, cap - 12, 0x03,
        batch->spec_ids, batch->spec_count, true);
    if (!used) return 0;
    used += 12;
    if (batch->ex_count) {
        size_t n = xy_ipa_filter_ids(out + used, cap - used, 0x17,
            batch->ex_ids, batch->ex_count, false);
        if (!n) return 0;
        used += n;
    }
    return used;
}

#endif
