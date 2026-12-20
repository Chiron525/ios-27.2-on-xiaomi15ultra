// SPDX-License-Identifier: BSD-2-Clause-Patent
// SSC and FastRPC wire codecs and the ext4 reader are adapted from the
// SM8750 redwood_sensors reference. All execution beyond GLINK framing
// runs on the SSC, FastRPC control, or FastRPC listener threads.
#include "XuanyuanSensors.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KTableMemory.h"
#include "XuanyuanAudioSmmu.h"

extern "C" {
int xuanyuan_persist_open(uint64_t *blocks);
int xuanyuan_persist_read(uint64_t offset, void *buffer, uint64_t bytes);
int sm8750_smmu_configuration_take(uint32_t owner);
int sm8750_smmu_configuration_give(uint32_t owner);
}

namespace {
#define RW_SSC_QRTR_SERVICE             400u            /* 0x0190: SNS_CLIENT_SVC */
#define RW_SSC_QRTR_LOCAL_PORT          0x101u          /* dedicated local QRTR client port */

#define RW_SSC_QMI_HDR_LEN              7u
#define RW_SSC_QMI_TYPE_REQ             0x00u
#define RW_SSC_QMI_TYPE_RESP            0x02u
#define RW_SSC_QMI_TYPE_IND             0x04u

#define RW_SSC_QMI_MSG_CONTROL          0x0020u         /* SNS_CLIENT_REQ / SNS_CLIENT_RESP */
#define RW_SSC_QMI_MSG_REPORT_SMALL     0x0021u         /* SNS_CLIENT_REPORT_IND */
#define RW_SSC_QMI_MSG_REPORT_LARGE     0x0022u         /* SNS_CLIENT_JUMBO_REPORT_IND */

#define RW_SSC_QMI_REPORT_TYPE_SMALL    0x00u           /* QMI_SSC_REPORT_TYPE_SMALL */
#define RW_SSC_QMI_REPORT_TYPE_LARGE    0x01u           /* QMI_SSC_REPORT_TYPE_LARGE */

#define RW_SSC_TLV_REQ_DATA             0x01u           /* u16 len + protobuf bytes */
#define RW_SSC_TLV_REQ_REPORT_TYPE      0x10u           /* u8 QmiSscReportType */

#define RW_SSC_TLV_RESP_RESULT          0x02u           /* u16 result + u16 error */
#define RW_SSC_TLV_RESP_CLIENT_ID       0x10u           /* u64 client_id */
#define RW_SSC_TLV_RESP_SNS_RESULT      0x11u           /* u32 sns_std_error */

#define RW_SSC_TLV_IND_CLIENT_ID        0x01u           /* u64 client_id */
#define RW_SSC_TLV_IND_DATA             0x02u           /* u16 len + protobuf bytes */

/* ---- SSC Protobuf constants (libssc libssc-common-private.h & libssc-client-private.h) ---- */

#define RW_SSC_SUID_LOOKUP_LOW          0xABABABABABABABABULL
#define RW_SSC_SUID_LOOKUP_HIGH         0xABABABABABABABABULL

#define RW_SSC_PROC_APSS                1u              /* SNS_STD_CLIENT_PROCESSOR_APSS */
#define RW_SSC_SUSPEND_WAKEUP           0u              /* SNS_CLIENT_DELIVERY_WAKEUP */
#define RW_SSC_SUSPEND_NO_WAKEUP        1u              /* SNS_CLIENT_DELIVERY_NO_WAKEUP */

#define RW_SSC_MSG_ATTR_REQ             1u              /* SNS_STD_MSGID_SNS_STD_ATTR_REQ */
#define RW_SSC_MSG_DISABLE_REQ          10u             /* SNS_CLIENT_MSGID_SNS_CLIENT_DISABLE_REQ */
#define RW_SSC_MSG_ATTR_EVENT           128u            /* SNS_STD_MSGID_SNS_STD_ATTR_EVENT */
#define RW_SSC_MSG_FLUSH_EVENT          129u            /* SNS_STD_MSGID_SNS_STD_FLUSH_EVENT */
#define RW_SSC_MSG_ERROR_EVENT          130u            /* SNS_STD_MSGID_SNS_STD_ERROR_EVENT */
#define RW_SSC_MSG_RESAMPLER_CFG_EVENT  133u            /* SNS_STD_MSGID_SNS_STD_RESAMPLER_CONFIG_EVENT */
#define RW_SSC_MSG_SUID_REQ             512u            /* SNS_SUID_MSGID_SNS_SUID_REQ */
#define RW_SSC_MSG_ENABLE_CONT          513u            /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_CONFIG */
#define RW_SSC_MSG_ENABLE_ONCHANGE      514u            /* SNS_STD_SENSOR_MSGID_SNS_STD_ON_CHANGE_CONFIG */
#define RW_SSC_MSG_SUID_EVENT           768u            /* SNS_SUID_MSGID_SNS_SUID_EVENT (on SUID_LOOKUP) */
#define RW_SSC_MSG_PHYS_CONFIG_EVENT    768u            /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_PHYSICAL_CONFIG_EVENT */
#define RW_SSC_MSG_PROX_EVENT           769u            /* SNS_PROXIMITY_MSGID_SNS_PROXIMITY_EVENT */
#define RW_SSC_MSG_STD_EVENT            1025u           /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_EVENT */
#define RW_SSC_MSG_PROX_EVENT_REC       1031u           /* SNS_PROXIMITY_MSGID_SNS_PROXIMITY_EVENT_RECURRENT */

#define RW_SSC_RESAMPLER_RATE_FIXED     0u              /* SNS_RESAMPLER_RATE_FIXED */
#define RW_SSC_RESAMPLER_RATE_MINIMUM   1u              /* SNS_RESAMPLER_RATE_MINIMUM */

#define RW_SSC_ATTR_NAME                0u
#define RW_SSC_ATTR_VENDOR              1u
#define RW_SSC_ATTR_TYPE                2u
#define RW_SSC_ATTR_AVAILABLE           3u
#define RW_SSC_ATTR_SAMPLE_RATE         6u
#define RW_SSC_ATTR_STREAM_TYPE         16u
#define RW_SSC_ATTR_MOUNT_MATRIX        20u

#define RW_SSC_STREAM_CONTINUOUS        0u
#define RW_SSC_STREAM_ON_CHANGE         1u

/* Fixed stack/buffer limits (zero dynamic heap allocations) */
#define RW_SSC_MAX_REQ_PB               256u
#define RW_SSC_MAX_QMI_REQ              320u
#define RW_SSC_MAX_IND_EVENTS           64u
#define RW_SSC_MAX_SUIDS_PER_EVENT      8u
#define RW_SSC_MAX_STD_FLOATS           8u
#define RW_SSC_MAX_ATTR_RATES           8u
#define RW_SSC_MAX_PLACEMENT_FLOATS     12u
struct rw_ssc_suid {
    uint64_t low;
    uint64_t high;
};

struct rw_ssc_qmi_resp {
    uint16_t txn_id;
    uint16_t msg_id;
    uint16_t result;                        /* 0 = QMI_RESULT_SUCCESS */
    uint16_t error;
    bool     has_client_id;
    uint64_t client_id;
    bool     has_sns_result;
    uint32_t sns_result;
};

struct rw_ssc_qmi_ind {
    uint16_t       txn_id;
    uint16_t       msg_id;                  /* 0x0021 (small) or 0x0022 (large) */
    bool           has_client_id;
    uint64_t       client_id;
    const uint8_t *pb_data;                 /* points inside caller's packet buffer */
    uint16_t       pb_len;
};

struct rw_ssc_suid_event {
    char               data_type[32];
    uint32_t           suid_count;
    struct rw_ssc_suid suids[RW_SSC_MAX_SUIDS_PER_EVENT];
};

struct rw_ssc_attr_info {
    char     name[40];
    char     vendor[32];
    bool     has_available;
    bool     available;
    bool     has_stream_type;
    uint32_t stream_type;                   /* RW_SSC_STREAM_CONTINUOUS or ON_CHANGE */
    uint32_t rate_count;
    uint32_t rates_milli_hz[RW_SSC_MAX_ATTR_RATES];
    bool     has_mount_matrix;
    int32_t  mount_q16[9];                  /* 3x3 Q16.16 fixed-point (65536 = 1.0) */
    uint32_t placement_count;               /* raw attr_id=20 (SNS_STD_SENSOR_ATTRID_PLACEMENT) count */
    int32_t  placement_milli[RW_SSC_MAX_PLACEMENT_FLOATS]; /* diagnostic milli-units (never applied to accel) */
};

struct rw_ssc_std_event {
    uint32_t count;                         /* number of decoded floats (<= RW_SSC_MAX_STD_FLOATS) */
    uint32_t total_count;                   /* total floats seen on wire */
    uint32_t raw_f32[RW_SSC_MAX_STD_FLOATS];
    int64_t  val_milli[RW_SSC_MAX_STD_FLOATS];
    bool     val_valid[RW_SSC_MAX_STD_FLOATS];
    bool     has_accuracy;
    int32_t  accuracy;
};

struct rw_ssc_prox_event {
    int32_t near;                           /* 0 = FAR, 1 = NEAR */
    int32_t distance;
    int32_t accuracy;
    bool    has_near;
};

typedef void (*rw_ssc_event_cb_t)(void *ctx, struct rw_ssc_suid suid, uint32_t msg_id,
    uint64_t timestamp, const uint8_t *payload, size_t payload_len);
static inline uint16_t
rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline void
wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static inline void
wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static inline void
wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

/*
 * Convert IEEE-754 binary32 bit pattern into rounded milli-units (value * 1000).
 * Rejects NaN, +/-Inf, and values whose |value * 1000| exceeds 2,000,000,000,000 (2e9 units).
 */
bool
f32_to_milli(uint32_t bits, int64_t *out_milli)
{
    uint32_t sign = (bits >> 31) & 1u;
    uint32_t exp = (bits >> 23) & 0xFFu;
    uint32_t frac = bits & 0x7FFFFFu;
    uint64_t num, mag;
    int e;

    if (out_milli == NULL) {
        return false;
    }
    if (exp == 0xFFu) {
        return false;                   /* NaN or Inf */
    }
    if (exp == 0u) {
        *out_milli = 0;                 /* +/-0 or subnormal (< 1.2e-38) */
        return true;
    }
    num = (uint64_t)((1u << 23) | frac) * 1000ULL;
    e = (int)exp - 127 - 23;
    if (e >= 0) {
        if (e >= 64 || num > (2000000000000ULL >> e)) {
            return false;
        }
        mag = num << (unsigned)e;
        if (mag > 2000000000000ULL) {
            return false;
        }
    } else {
        unsigned sh = (unsigned)(-e);
        if (sh >= 64u) {
            mag = 0ULL;
        } else {
            mag = (num >> sh) + ((num >> (sh - 1u)) & 1ULL);
        }
    }
    *out_milli = sign ? -(int64_t)mag : (int64_t)mag;
    return true;
}

uint32_t milli_to_f32(int32_t milli)
{
    if (!milli) return 0;
    const uint32_t sign = milli < 0 ? 1u << 31 : 0;
    uint64_t numerator = milli < 0 ? uint64_t(-int64_t(milli)) : uint64_t(milli);
    uint64_t denominator = 1000;
    int exponent = 0;
    while (numerator < denominator) {
        numerator <<= 1;
        --exponent;
    }
    while (numerator >= 2 * denominator) {
        denominator <<= 1;
        ++exponent;
    }
    const uint64_t scaled = numerator << 23;
    uint32_t significand = scaled / denominator;
    const uint64_t remainder = scaled % denominator;
    if (2 * remainder > denominator || (2 * remainder == denominator && (significand & 1)))
        ++significand;
    return sign | ((uint32_t(exponent + 126) << 23) + significand);
}

int
rw_ssc_qmi_encode_req(uint16_t txn_id, const uint8_t *pb, uint16_t pb_len,
    uint8_t report_type, uint8_t *out, size_t cap)
{
    size_t tlv1_val_len;
    size_t body_len;
    size_t total_len;
    size_t pos;

    if (pb == NULL || out == NULL || pb_len == 0u || pb_len > RW_SSC_MAX_REQ_PB) {
        return -1;
    }
    tlv1_val_len = 2u + (size_t)pb_len;     /* guint16 size-prefix + pb bytes */
    /* TLV 0x01 (3 + tlv1_val_len) + TLV 0x10 (3 + 1) */
    body_len = (3u + tlv1_val_len) + 4u;
    total_len = RW_SSC_QMI_HDR_LEN + body_len;
    if (body_len > 0xFFFFu || total_len > cap) {
        return -1;
    }

    out[0] = RW_SSC_QMI_TYPE_REQ;
    wr_le16(out + 1, txn_id);
    wr_le16(out + 3, RW_SSC_QMI_MSG_CONTROL);
    wr_le16(out + 5, (uint16_t)body_len);

    pos = RW_SSC_QMI_HDR_LEN;
    out[pos++] = RW_SSC_TLV_REQ_DATA;
    wr_le16(out + pos, (uint16_t)tlv1_val_len);
    pos += 2u;
    wr_le16(out + pos, pb_len);
    pos += 2u;
    memcpy(out + pos, pb, pb_len);
    pos += pb_len;

    out[pos++] = RW_SSC_TLV_REQ_REPORT_TYPE;
    wr_le16(out + pos, 1u);
    pos += 2u;
    out[pos++] = report_type;

    return (int)pos;
}

bool
rw_ssc_qmi_decode_resp(const uint8_t *pkt, size_t len, struct rw_ssc_qmi_resp *out)
{
    uint16_t body_len;
    size_t off;
    bool has_result = false;

    if (pkt == NULL || out == NULL || len < RW_SSC_QMI_HDR_LEN) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (pkt[0] != RW_SSC_QMI_TYPE_RESP) {
        return false;
    }
    out->txn_id = rd_le16(pkt + 1);
    out->msg_id = rd_le16(pkt + 3);
    body_len = rd_le16(pkt + 5);
    if (out->msg_id != RW_SSC_QMI_MSG_CONTROL || (size_t)body_len > len - RW_SSC_QMI_HDR_LEN) {
        return false;
    }

    off = 0;
    while (off < (size_t)body_len) {
        uint8_t tlv_type;
        uint16_t tlv_len;
        const uint8_t *val;

        if ((size_t)body_len - off < 3u) {
            return false;
        }
        tlv_type = pkt[RW_SSC_QMI_HDR_LEN + off];
        tlv_len = rd_le16(pkt + RW_SSC_QMI_HDR_LEN + off + 1u);
        off += 3u;
        if ((size_t)tlv_len > (size_t)body_len - off) {
            return false;
        }
        val = pkt + RW_SSC_QMI_HDR_LEN + off;
        off += tlv_len;

        if (tlv_type == RW_SSC_TLV_RESP_RESULT) {
            if (tlv_len < 4u) {
                return false;
            }
            out->result = rd_le16(val);
            out->error = rd_le16(val + 2);
            has_result = true;
        } else if (tlv_type == RW_SSC_TLV_RESP_CLIENT_ID) {
            if (tlv_len != 8u) {
                return false;
            }
            out->client_id = rd_le64(val);
            out->has_client_id = true;
        } else if (tlv_type == RW_SSC_TLV_RESP_SNS_RESULT) {
            if (tlv_len != 4u) {
                return false;
            }
            out->sns_result = rd_le32(val);
            out->has_sns_result = true;
        }
    }
    return has_result;
}

bool
rw_ssc_qmi_decode_ind(const uint8_t *pkt, size_t len, struct rw_ssc_qmi_ind *out)
{
    uint16_t body_len;
    size_t off;
    bool has_data = false;

    if (pkt == NULL || out == NULL || len < RW_SSC_QMI_HDR_LEN) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (pkt[0] != RW_SSC_QMI_TYPE_IND) {
        return false;
    }
    out->txn_id = rd_le16(pkt + 1);
    out->msg_id = rd_le16(pkt + 3);
    body_len = rd_le16(pkt + 5);
    if ((out->msg_id != RW_SSC_QMI_MSG_REPORT_SMALL &&
         out->msg_id != RW_SSC_QMI_MSG_REPORT_LARGE) ||
        (size_t)body_len > len - RW_SSC_QMI_HDR_LEN) {
        return false;
    }

    off = 0;
    while (off < (size_t)body_len) {
        uint8_t tlv_type;
        uint16_t tlv_len;
        const uint8_t *val;

        if ((size_t)body_len - off < 3u) {
            return false;
        }
        tlv_type = pkt[RW_SSC_QMI_HDR_LEN + off];
        tlv_len = rd_le16(pkt + RW_SSC_QMI_HDR_LEN + off + 1u);
        off += 3u;
        if ((size_t)tlv_len > (size_t)body_len - off) {
            return false;
        }
        val = pkt + RW_SSC_QMI_HDR_LEN + off;
        off += tlv_len;

        if (tlv_type == RW_SSC_TLV_IND_CLIENT_ID) {
            if (tlv_len != 8u) {
                return false;
            }
            out->client_id = rd_le64(val);
            out->has_client_id = true;
        } else if (tlv_type == RW_SSC_TLV_IND_DATA) {
            uint16_t arr_len;
            if (tlv_len < 2u) {
                return false;
            }
            arr_len = rd_le16(val);
            if ((size_t)arr_len > (size_t)tlv_len - 2u) {
                return false;
            }
            out->pb_data = val + 2u;
            out->pb_len = arr_len;
            has_data = true;
        }
    }
    return has_data;
}

/* ========================================================================== *
 * Section 3: Zero-heap, bounds-checked Protobuf2 wire codec                  *
 * ========================================================================== */

#define PB_WT_VARINT    0u
#define PB_WT_FIXED64   1u
#define PB_WT_BYTES     2u
#define PB_WT_FIXED32   5u

struct pb_writer {
    uint8_t *at;
    uint8_t *end;
    bool     overflow;
};

static inline void
pb_put_byte(struct pb_writer *w, uint8_t b)
{
    if (w->overflow || w->at >= w->end) {
        w->overflow = true;
        return;
    }
    *w->at++ = b;
}

static inline void
pb_put_bytes(struct pb_writer *w, const void *src, size_t n)
{
    if (w->overflow || n > (size_t)(w->end - w->at)) {
        w->overflow = true;
        return;
    }
    if (n != 0u) {
        memcpy(w->at, src, n);
        w->at += n;
    }
}

static void
pb_put_varint(struct pb_writer *w, uint64_t v)
{
    do {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v != 0ULL) {
            b |= 0x80u;
        }
        pb_put_byte(w, b);
    } while (v != 0ULL && !w->overflow);
}

static inline void
pb_put_tag(struct pb_writer *w, uint32_t field, uint32_t wt)
{
    pb_put_varint(w, ((uint64_t)field << 3) | (uint64_t)(wt & 7u));
}

static inline void
pb_put_fixed32(struct pb_writer *w, uint32_t v)
{
    uint8_t b[4];
    wr_le32(b, v);
    pb_put_bytes(w, b, 4u);
}

static inline void
pb_put_fixed64(struct pb_writer *w, uint64_t v)
{
    uint8_t b[8];
    wr_le64(b, v);
    pb_put_bytes(w, b, 8u);
}

static bool
pb_read_varint(const uint8_t **p, const uint8_t *end, uint64_t *val)
{
    uint64_t out = 0ULL;
    unsigned shift = 0u;

    while (*p < end) {
        uint8_t b = *(*p)++;
        if (shift == 63u && (b & 0xFEu) != 0u) {
            return false;           /* > 64 bits */
        }
        out |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            *val = out;
            return true;
        }
        shift += 7u;
        if (shift >= 64u) {
            return false;
        }
    }
    return false;
}

static bool
pb_read_fixed32(const uint8_t **p, const uint8_t *end, uint32_t *val)
{
    if ((size_t)(end - *p) < 4u) {
        return false;
    }
    *val = rd_le32(*p);
    *p += 4u;
    return true;
}

static bool
pb_read_fixed64(const uint8_t **p, const uint8_t *end, uint64_t *val)
{
    if ((size_t)(end - *p) < 8u) {
        return false;
    }
    *val = rd_le64(*p);
    *p += 8u;
    return true;
}

static bool
pb_read_slice(const uint8_t **p, const uint8_t *end, const uint8_t **slice, size_t *slice_len)
{
    uint64_t n = 0ULL;

    if (!pb_read_varint(p, end, &n) || n > (uint64_t)(end - *p)) {
        return false;
    }
    *slice = *p;
    *slice_len = (size_t)n;
    *p += (size_t)n;
    return true;
}

static bool
pb_skip_field(const uint8_t **p, const uint8_t *end, uint32_t wt)
{
    uint64_t dummy;
    const uint8_t *sl;
    size_t sl_len;

    switch (wt) {
    case PB_WT_VARINT:
        return pb_read_varint(p, end, &dummy);
    case PB_WT_FIXED64:
        if ((size_t)(end - *p) < 8u) {
            return false;
        }
        *p += 8u;
        return true;
    case PB_WT_BYTES:
        return pb_read_slice(p, end, &sl, &sl_len);
    case PB_WT_FIXED32:
        if ((size_t)(end - *p) < 4u) {
            return false;
        }
        *p += 4u;
        return true;
    default:
        return false;                   /* deprecated group / unknown wire type */
    }
}

/*
 * Wrap an optional inner payload inside sns_client_request_msg (qualcomm/sensinghub sns_client.proto):
 *   field 1: sns_std_suid suid               = { fixed64 low=1, fixed64 high=2 } (always 18 B)
 *   field 2: fixed32 msg_id
 *   field 3: suspend_config susp_config      = { int32 client_proc_type=1 (APSS=1), int32 delivery_type=2 } (4 B)
 *   field 4: sns_std_request request         = { optional batch_spec batching=1, optional bytes payload=2 }
 *   field 5: optional sns_resampler_client_config resampler_config = { rate_type=1, filter=2 }
 */
static int
pb_encode_client_req_ex(struct rw_ssc_suid suid, uint32_t msg_id,
    const uint8_t *inner, size_t inner_len,
    uint32_t batch_period_us, uint32_t flush_period_us,
    bool enable_resampler, uint32_t resampler_rate_type, bool resampler_filter,
    uint8_t *out, size_t cap, uint8_t delivery = RW_SSC_SUSPEND_WAKEUP)
{
    uint8_t suid_buf[18];
    uint8_t body_buf[RW_SSC_MAX_REQ_PB];
    struct pb_writer sw = { .at = suid_buf, .end = suid_buf + sizeof(suid_buf) };
    struct pb_writer bw = { .at = body_buf, .end = body_buf + sizeof(body_buf) };
    struct pb_writer w  = { .at = out, .end = out + cap };
    const uint8_t cfg_buf[4] = { 0x08u, RW_SSC_PROC_APSS, 0x10u, delivery };
    size_t suid_len, body_len;

    if (out == NULL || (inner_len != 0u && inner == NULL)) {
        return -1;
    }
    pb_put_tag(&sw, 1u, PB_WT_FIXED64);
    pb_put_fixed64(&sw, suid.low);
    pb_put_tag(&sw, 2u, PB_WT_FIXED64);
    pb_put_fixed64(&sw, suid.high);
    suid_len = (size_t)(sw.at - suid_buf);

    /* sns_std_request field 1: optional batch_spec batching (batch_period=1, flush_period=2) */
    if (batch_period_us > 0u) {
        uint8_t bspec[24];
        struct pb_writer bsw = { .at = bspec, .end = bspec + sizeof(bspec) };
        uint32_t flush_us = (flush_period_us >= batch_period_us) ? flush_period_us : batch_period_us;

        pb_put_tag(&bsw, 1u, PB_WT_VARINT);
        pb_put_varint(&bsw, batch_period_us);
        pb_put_tag(&bsw, 2u, PB_WT_VARINT);
        pb_put_varint(&bsw, flush_us);
        if (bsw.overflow) {
            return -1;
        }
        pb_put_tag(&bw, 1u, PB_WT_BYTES);
        pb_put_varint(&bw, (size_t)(bsw.at - bspec));
        pb_put_bytes(&bw, bspec, (size_t)(bsw.at - bspec));
    }

    if (inner_len != 0u) {
        pb_put_tag(&bw, 2u, PB_WT_BYTES);
        pb_put_varint(&bw, inner_len);
        pb_put_bytes(&bw, inner, inner_len);
    }
    if (bw.overflow) {
        return -1;
    }
    body_len = (size_t)(bw.at - body_buf);

    pb_put_tag(&w, 1u, PB_WT_BYTES);
    pb_put_varint(&w, suid_len);
    pb_put_bytes(&w, suid_buf, suid_len);

    pb_put_tag(&w, 2u, PB_WT_FIXED32);
    pb_put_fixed32(&w, msg_id);

    pb_put_tag(&w, 3u, PB_WT_BYTES);
    pb_put_varint(&w, sizeof(cfg_buf));
    pb_put_bytes(&w, cfg_buf, sizeof(cfg_buf));

    pb_put_tag(&w, 4u, PB_WT_BYTES);
    pb_put_varint(&w, body_len);
    pb_put_bytes(&w, body_buf, body_len);

    /* sns_client_request_msg field 5: optional sns_resampler_client_config { rate_type=1, filter=2 } */
    if (enable_resampler) {
        uint8_t rcfg[12];
        struct pb_writer rw = { .at = rcfg, .end = rcfg + sizeof(rcfg) };
        uint32_t rt = (resampler_rate_type == RW_SSC_RESAMPLER_RATE_MINIMUM) ?
            RW_SSC_RESAMPLER_RATE_MINIMUM : RW_SSC_RESAMPLER_RATE_FIXED;

        pb_put_tag(&rw, 1u, PB_WT_VARINT);
        pb_put_varint(&rw, rt);
        pb_put_tag(&rw, 2u, PB_WT_VARINT);
        pb_put_byte(&rw, resampler_filter ? 1u : 0u);
        if (rw.overflow) {
            return -1;
        }
        pb_put_tag(&w, 5u, PB_WT_BYTES);
        pb_put_varint(&w, (size_t)(rw.at - rcfg));
        pb_put_bytes(&w, rcfg, (size_t)(rw.at - rcfg));
    }

    if (w.overflow) {
        return -1;
    }
    return (int)(w.at - out);
}

static int
pb_encode_client_req(struct rw_ssc_suid suid, uint32_t msg_id,
    const uint8_t *inner, size_t inner_len, uint8_t *out, size_t cap)
{
    return pb_encode_client_req_ex(suid, msg_id, inner, inner_len,
        0u, 0u, false, RW_SSC_RESAMPLER_RATE_FIXED, false, out, cap);
}

int
rw_ssc_pb_encode_suid_req(const char *data_type, bool register_updates, bool default_only,
    uint8_t *out, size_t cap)
{
    uint8_t inner[96];
    struct pb_writer iw = { .at = inner, .end = inner + sizeof(inner) };
    struct rw_ssc_suid lookup = { RW_SSC_SUID_LOOKUP_LOW, RW_SSC_SUID_LOOKUP_HIGH };
    size_t dt_len;

    if (data_type == NULL || out == NULL) {
        return -1;
    }
    dt_len = strlen(data_type);
    if (dt_len == 0u || dt_len > 64u) {
        return -1;
    }
    /* SscSuidRequest: required string data_type=1, optional bool enable_updates=2, optional bool only_default=3 */
    pb_put_tag(&iw, 1u, PB_WT_BYTES);
    pb_put_varint(&iw, dt_len);
    pb_put_bytes(&iw, data_type, dt_len);

    pb_put_tag(&iw, 2u, PB_WT_VARINT);
    pb_put_byte(&iw, register_updates ? 1u : 0u);

    pb_put_tag(&iw, 3u, PB_WT_VARINT);
    pb_put_byte(&iw, default_only ? 1u : 0u);

    if (iw.overflow) {
        return -1;
    }
    return pb_encode_client_req(lookup, RW_SSC_MSG_SUID_REQ, inner, (size_t)(iw.at - inner), out, cap);
}

int
rw_ssc_pb_encode_attr_req(struct rw_ssc_suid suid, uint8_t *out, size_t cap)
{
    /* SscAttrRequest: optional bool enable_updates = 2 (false) */
    static const uint8_t inner[2] = { 0x10u, 0x00u };

    return pb_encode_client_req(suid, RW_SSC_MSG_ATTR_REQ, inner, sizeof(inner), out, cap);
}

static int
pb_encode_enable_continuous_bits(struct rw_ssc_suid suid, uint32_t rateBits,
    uint32_t batch_period_us, uint32_t flush_period_us, bool enable_resampler,
    uint32_t resampler_rate_type, bool resampler_filter, uint8_t *out, size_t cap,
    uint8_t delivery = RW_SSC_SUSPEND_WAKEUP)
{
    uint8_t inner[8];
    struct pb_writer iw = { .at = inner, .end = inner + sizeof(inner) };

    /* SscEnableConfigRequest: sample_rate = 1 (wire type 5, tag 0x0d) */
    pb_put_tag(&iw, 1u, PB_WT_FIXED32);
    pb_put_fixed32(&iw, rateBits);
    if (iw.overflow) {
        return -1;
    }
    return pb_encode_client_req_ex(suid, RW_SSC_MSG_ENABLE_CONT, inner, (size_t)(iw.at - inner),
        batch_period_us, flush_period_us, enable_resampler, resampler_rate_type, resampler_filter,
        out, cap, delivery);
}

int
rw_ssc_pb_encode_enable_continuous_ex(struct rw_ssc_suid suid, uint32_t rate_milli_hz,
    uint32_t batch_period_us, uint32_t flush_period_us, bool enable_resampler,
    uint32_t resampler_rate_type, bool resampler_filter, uint8_t *out, size_t cap,
    uint8_t delivery = RW_SSC_SUSPEND_WAKEUP)
{
    if (rate_milli_hz == 0u || out == NULL) {
        return -1;
    }
    return pb_encode_enable_continuous_bits(suid, milli_to_f32(static_cast<int32_t>(rate_milli_hz)),
        batch_period_us, flush_period_us, enable_resampler, resampler_rate_type, resampler_filter,
        out, cap, delivery);
}

int
rw_ssc_pb_encode_disable(struct rw_ssc_suid suid, uint8_t *out, size_t cap)
{
    return pb_encode_client_req(suid, RW_SSC_MSG_DISABLE_REQ, NULL, 0u, out, cap);
}

static bool
pb_decode_suid(const uint8_t *buf, size_t len, struct rw_ssc_suid *out)
{
    const uint8_t *p = buf;
    const uint8_t *end = buf + len;
    bool got_lo = false, got_hi = false;

    out->low = 0ULL;
    out->high = 0ULL;
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_FIXED64) {
            if (!pb_read_fixed64(&p, end, &out->low)) {
                return false;
            }
            got_lo = true;
        } else if (field == 2u && wt == PB_WT_FIXED64) {
            if (!pb_read_fixed64(&p, end, &out->high)) {
                return false;
            }
            got_hi = true;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    return got_lo && got_hi;
}

int
rw_ssc_pb_decode_event_msg(const uint8_t *pb, size_t pb_len, rw_ssc_event_cb_t cb, void *ctx)
{
    const uint8_t *p;
    const uint8_t *end;
    struct rw_ssc_suid suid = { 0ULL, 0ULL };
    bool has_suid = false;
    int dispatched = 0;

    if (pb == NULL || pb_len == 0u) {
        return -1;
    }
    /* Pass 1: find SUID (field 1) so out-of-order fields still resolve SUID before dispatch */
    p = pb;
    end = pb + pb_len;
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return -1;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_BYTES) {
            const uint8_t *sl = NULL;
            size_t sl_len = 0u;
            if (!pb_read_slice(&p, end, &sl, &sl_len) || !pb_decode_suid(sl, sl_len, &suid)) {
                return -1;
            }
            has_suid = true;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return -1;
            }
        }
    }
    if (!has_suid) {
        return -1;
    }

    /* Pass 2: iterate repeated SscClientResponseBody (field 2) */
    p = pb;
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return -1;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 2u && wt == PB_WT_BYTES) {
            const uint8_t *ev = NULL, *ep, *eend;
            const uint8_t *ev_payload = NULL;
            size_t ev_len = 0u, ev_payload_len = 0u;
            uint32_t msg_id = 0u;
            uint64_t ts = 0ULL;
            bool got_id = false;

            if (!pb_read_slice(&p, end, &ev, &ev_len)) {
                return -1;
            }
            if (dispatched >= (int)RW_SSC_MAX_IND_EVENTS) {
                break;
            }
            ep = ev;
            eend = ev + ev_len;
            while (ep < eend) {
                uint64_t etag = 0ULL;
                uint32_t ef, ewt;

                if (!pb_read_varint(&ep, eend, &etag)) {
                    return -1;
                }
                ef = (uint32_t)(etag >> 3);
                ewt = (uint32_t)(etag & 7u);
                if (ef == 1u && ewt == PB_WT_FIXED32) {
                    if (!pb_read_fixed32(&ep, eend, &msg_id)) {
                        return -1;
                    }
                    got_id = true;
                } else if (ef == 2u && ewt == PB_WT_FIXED64) {
                    if (!pb_read_fixed64(&ep, eend, &ts)) {
                        return -1;
                    }
                } else if (ef == 3u && ewt == PB_WT_BYTES) {
                    if (!pb_read_slice(&ep, eend, &ev_payload, &ev_payload_len)) {
                        return -1;
                    }
                } else {
                    if (!pb_skip_field(&ep, eend, ewt)) {
                        return -1;
                    }
                }
            }
            if (!got_id) {
                return -1;
            }
            if (cb != NULL) {
                cb(ctx, suid, msg_id, ts, ev_payload, ev_payload_len);
            }
            dispatched++;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return -1;
            }
        }
    }
    return dispatched;
}

static void
copy_sanitized_ascii(char *dst, size_t cap, const uint8_t *src, size_t len)
{
    size_t n;

    if (cap == 0u) {
        return;
    }
    n = (len < cap - 1u) ? len : (cap - 1u);
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        if (c == 0u) {
            n = i;
            break;
        }
        dst[i] = (c >= 0x20u && c < 0x7Fu) ? (char)c : '_';
    }
    dst[n] = '\0';
}

static bool containsAscii(const char *haystack, const char *needle)
{
    if (!haystack || !needle) return false;
    if (!*needle) return true;

    for (; *haystack; ++haystack) {
        const char *text = haystack;
        const char *match = needle;
        while (*match && *text == *match) {
            ++text;
            ++match;
        }
        if (!*match) return true;
    }
    return false;
}

bool
rw_ssc_pb_decode_suid_event(const uint8_t *payload, size_t len, struct rw_ssc_suid_event *out)
{
    const uint8_t *p, *end;
    bool got_type = false;

    if (payload == NULL || out == NULL || len == 0u) {
        return false;
    }
    p = payload;
    end = payload + len;
    memset(out, 0, sizeof(*out));
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_BYTES) {
            const uint8_t *sl = NULL;
            size_t sl_len = 0u;
            if (!pb_read_slice(&p, end, &sl, &sl_len)) {
                return false;
            }
            copy_sanitized_ascii(out->data_type, sizeof(out->data_type), sl, sl_len);
            got_type = true;
        } else if (field == 2u && wt == PB_WT_BYTES) {
            const uint8_t *sl = NULL;
            size_t sl_len = 0u;
            struct rw_ssc_suid uid;
            if (!pb_read_slice(&p, end, &sl, &sl_len) || !pb_decode_suid(sl, sl_len, &uid)) {
                return false;
            }
            if (out->suid_count < RW_SSC_MAX_SUIDS_PER_EVENT) {
                out->suids[out->suid_count++] = uid;
            }
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    return got_type;
}

void
rw_ssc_mount_matrix_identity(int32_t mat_q16[9])
{
    memset(mat_q16, 0, 9u * sizeof(int32_t));
    mat_q16[0] = 65536;
    mat_q16[4] = 65536;
    mat_q16[8] = 65536;
}

struct attr_val_item {
    bool     has_s;
    const uint8_t *s_ptr;
    size_t   s_len;
    bool     has_f;
    uint32_t f_bits;
    bool     has_i;
    int64_t  i_val;
    bool     has_b;
    bool     b_val;
};

static bool
pb_decode_attr_val(const uint8_t *buf, size_t len, struct attr_val_item *out)
{
    const uint8_t *p = buf;
    const uint8_t *end = buf + len;

    memset(out, 0, sizeof(*out));
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 2u && wt == PB_WT_BYTES) {
            if (!pb_read_slice(&p, end, &out->s_ptr, &out->s_len)) {
                return false;
            }
            out->has_s = true;
        } else if (field == 3u && wt == PB_WT_FIXED32) {
            if (!pb_read_fixed32(&p, end, &out->f_bits)) {
                return false;
            }
            out->has_f = true;
        } else if (field == 4u && wt == PB_WT_FIXED64) {
            uint64_t u = 0ULL;
            if (!pb_read_fixed64(&p, end, &u)) {
                return false;
            }
            out->i_val = (int64_t)u;
            out->has_i = true;
        } else if (field == 5u && wt == PB_WT_VARINT) {
            uint64_t u = 0ULL;
            if (!pb_read_varint(&p, end, &u)) {
                return false;
            }
            out->b_val = (u != 0ULL);
            out->has_b = true;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    return true;
}

static bool
pb_decode_one_attr(const uint8_t *buf, size_t len, struct rw_ssc_attr_info *out)
{
    const uint8_t *p = buf;
    const uint8_t *end = buf + len;
    int32_t attr_id = -1;
    const uint8_t *arr = NULL;
    size_t arr_len = 0u;
    uint32_t idx = 0u;

    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_VARINT) {
            uint64_t u = 0ULL;
            if (!pb_read_varint(&p, end, &u)) {
                return false;
            }
            attr_id = (int32_t)u;
        } else if (field == 2u && wt == PB_WT_BYTES) {
            if (!pb_read_slice(&p, end, &arr, &arr_len)) {
                return false;
            }
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    if (attr_id < 0 || arr == NULL) {
        return true;
    }

    p = arr;
    end = arr + arr_len;
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_BYTES) {
            const uint8_t *vsl = NULL;
            size_t vlen = 0u;
            struct attr_val_item item;

            if (!pb_read_slice(&p, end, &vsl, &vlen) || !pb_decode_attr_val(vsl, vlen, &item)) {
                return false;
            }
            switch ((uint32_t)attr_id) {
            case RW_SSC_ATTR_NAME:
                if (idx == 0u && item.has_s) {
                    copy_sanitized_ascii(out->name, sizeof(out->name), item.s_ptr, item.s_len);
                }
                break;
            case RW_SSC_ATTR_VENDOR:
                if (idx == 0u && item.has_s) {
                    copy_sanitized_ascii(out->vendor, sizeof(out->vendor), item.s_ptr, item.s_len);
                }
                break;
            case RW_SSC_ATTR_AVAILABLE:
                if (idx == 0u) {
                    if (item.has_b) {
                        out->available = item.b_val;
                        out->has_available = true;
                    } else if (item.has_i) {
                        out->available = (item.i_val != 0);
                        out->has_available = true;
                    }
                }
                break;
            case RW_SSC_ATTR_SAMPLE_RATE:
                if (item.has_f && out->rate_count < RW_SSC_MAX_ATTR_RATES) {
                    int64_t mhz = 0;
                    if (f32_to_milli(item.f_bits, &mhz) && mhz > 0 && mhz <= 10000000) {
                        out->rates_milli_hz[out->rate_count++] = (uint32_t)mhz;
                    }
                }
                break;
            case RW_SSC_ATTR_STREAM_TYPE:
                if (idx == 0u && item.has_i && item.i_val >= 0 && item.i_val <= 16) {
                    out->stream_type = (uint32_t)item.i_val;
                    out->has_stream_type = true;
                }
                break;
            case RW_SSC_ATTR_MOUNT_MATRIX:
                /*
                 * Qualcomm SEE attr_id=20 (SNS_STD_SENSOR_ATTRID_PLACEMENT / Android
                 * AINFO_SENSOR_PLACEMENT) is a 12-float 3x4 physical mounting pose/location
                 * metadata vector (in meters), NOT an unapplied axis-rotation matrix:
                 * ADSP IMU drivers (bmi26x/lsm6dso) already apply *.orient before publishing
                 * SNS_STD_SENSOR_EVENT in standard Android device coordinates (m/s^2).
                 * Record all 12 floats for diagnostics only; never corrupt mount_q16.
                 */
                if (idx < RW_SSC_MAX_PLACEMENT_FLOATS && item.has_f) {
                    int64_t mv = 0;
                    if (f32_to_milli(item.f_bits, &mv) && mv >= -1000000 && mv <= 1000000) {
                        out->placement_milli[idx] = (int32_t)mv;
                    }
                    if (idx + 1u > out->placement_count) {
                        out->placement_count = idx + 1u;
                    }
                }
                break;
            default:
                break;
            }
            idx++;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    return true;
}

bool
rw_ssc_pb_decode_attr_event(const uint8_t *payload, size_t len, struct rw_ssc_attr_info *out)
{
    const uint8_t *p, *end;

    if (payload == NULL || out == NULL || len == 0u) {
        return false;
    }
    p = payload;
    end = payload + len;
    memset(out, 0, sizeof(*out));
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_BYTES) {
            const uint8_t *asl = NULL;
            size_t alen = 0u;
            if (!pb_read_slice(&p, end, &asl, &alen) || !pb_decode_one_attr(asl, alen, out)) {
                return false;
            }
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    /*
     * Always keep mount_q16 at identity for Qualcomm SEE SNS_STD_SENSOR_EVENT:
     * ADSP drivers already apply platform .orient internally, while attr_id=20
     * (PLACEMENT) is recorded separately in placement_milli[0..11] for diagnostics.
     */
    rw_ssc_mount_matrix_identity(out->mount_q16);
    out->has_mount_matrix = false;
    return true;
}

/*
 * Decode msg_id 1025 (SscAccelerometerResponse / SscLightResponse / sns_std_sensor_event).
 * Supports BOTH packed repeated float (wire type 2, observed on SM8750) AND unpacked
 * repeated float (wire type 5, legacy proto2). Rejects truncated or non-4-byte packed arrays.
 */
bool
rw_ssc_pb_decode_std_sensor_event(const uint8_t *payload, size_t len, struct rw_ssc_std_event *out)
{
    const uint8_t *p, *end;

    if (payload == NULL || out == NULL || len == 0u) {
        return false;
    }
    p = payload;
    end = payload + len;
    memset(out, 0, sizeof(*out));
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_BYTES) {
            /* Packed repeated float */
            const uint8_t *sl = NULL;
            size_t sl_len = 0u;
            if (!pb_read_slice(&p, end, &sl, &sl_len) || (sl_len & 3u) != 0u) {
                return false;
            }
            for (size_t off = 0; off < sl_len; off += 4u) {
                uint32_t bits = rd_le32(sl + off);
                if (out->count < RW_SSC_MAX_STD_FLOATS) {
                    int64_t mv = 0;
                    out->raw_f32[out->count] = bits;
                    out->val_valid[out->count] = f32_to_milli(bits, &mv);
                    out->val_milli[out->count] = mv;
                    out->count++;
                }
                out->total_count++;
            }
        } else if (field == 1u && wt == PB_WT_FIXED32) {
            /* Unpacked repeated float */
            uint32_t bits = 0u;
            if (!pb_read_fixed32(&p, end, &bits)) {
                return false;
            }
            if (out->count < RW_SSC_MAX_STD_FLOATS) {
                int64_t mv = 0;
                out->raw_f32[out->count] = bits;
                out->val_valid[out->count] = f32_to_milli(bits, &mv);
                out->val_milli[out->count] = mv;
                out->count++;
            }
            out->total_count++;
        } else if (field == 2u && wt == PB_WT_VARINT) {
            uint64_t acc = 0ULL;
            if (!pb_read_varint(&p, end, &acc)) {
                return false;
            }
            out->accuracy = (int32_t)acc;
            out->has_accuracy = true;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    return out->count > 0u || out->has_accuracy;
}

bool
rw_ssc_pb_decode_prox_event(const uint8_t *payload, size_t len, struct rw_ssc_prox_event *out)
{
    const uint8_t *p, *end;

    if (payload == NULL || out == NULL || len == 0u) {
        return false;
    }
    p = payload;
    end = payload + len;
    memset(out, 0, sizeof(*out));
    while (p < end) {
        uint64_t tag = 0ULL;
        uint32_t field, wt;

        if (!pb_read_varint(&p, end, &tag)) {
            return false;
        }
        field = (uint32_t)(tag >> 3);
        wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == PB_WT_VARINT) {
            uint64_t v = 0ULL;
            if (!pb_read_varint(&p, end, &v) || v > 1) {
                return false;
            }
            out->near = (int32_t)v;
            out->has_near = true;
        } else if (field == 2u && wt == PB_WT_VARINT) {
            uint64_t v = 0ULL;
            if (!pb_read_varint(&p, end, &v)) {
                return false;
            }
            out->distance = (int32_t)v;
        } else if (field == 3u && wt == PB_WT_VARINT) {
            uint64_t v = 0ULL;
            if (!pb_read_varint(&p, end, &v)) {
                return false;
            }
            out->accuracy = (int32_t)v;
        } else {
            if (!pb_skip_field(&p, end, wt)) {
                return false;
            }
        }
    }
    return out->has_near;
}
#define RW_FRPC_SENSORS_PD              2u
#define RW_FRPC_INIT_HANDLE             1u
#define RW_FRPC_RMID_INIT_ATTACH        0u
#define RW_FRPC_RMID_INIT_RELEASE       1u

#define RW_FRPC_LISTENER_HANDLE         3u      /* _const_adsp_listener_handle (non-domain) */
#define RW_FRPC_LISTENER1_HANDLE        7u      /* _const_adsp_listener1_handle (domain) */
#define RW_FRPC_REMOTECTL_HANDLE        0u      /* _const_remotectl_handle (non-domain) */
#define RW_FRPC_REMOTECTL1_HANDLE       8u      /* _const_remotectl1_handle (domain) */

#define RW_FRPC_PD_NOTIFY_CTX           0xABCDABCDULL
#define RW_FRPC_ALIGN                   128u
#define RW_FRPC_PAGE_SIZE               4096u   /* Linux/DSP FastRPC 4 KiB page granule */
#define RW_FRPC_MAX_FDLIST              16u
#define RW_FRPC_MAX_CRCLIST             64u
#define RW_FRPC_MAX_ARGS                16u

/* Reverse-RPC local handles served to ADSP sensorspd */
#define RW_FRPC_H_REMOTECTL             0u
#define RW_FRPC_H_APPS_STD              0x10u
#define RW_FRPC_H_APPS_MEM              0x11u
#define RW_FRPC_H_ADSPMSGD              0x12u

/* FastRPC scalars helpers (matching Linux & qualcomm/fastrpc remote.h) */
#define RW_FRPC_SCALARS_EX(attr, mid, inb, outb, inh, outh) \
    ((((uint32_t)(attr) & 0x07u) << 29) | \
     (((uint32_t)(mid)  & 0x1Fu) << 24) | \
     (((uint32_t)(inb)  & 0xFFu) << 16) | \
     (((uint32_t)(outb) & 0xFFu) <<  8) | \
     (((uint32_t)(inh)  & 0x0Fu) <<  4) | \
      ((uint32_t)(outh) & 0x0Fu))
#define RW_FRPC_SCALARS(mid, inb, outb) RW_FRPC_SCALARS_EX(0u, (mid), (inb), (outb), 0u, 0u)

#define RW_FRPC_SC_METHOD(sc)           (((sc) >> 24) & 0x1Fu)
#define RW_FRPC_SC_INBUFS(sc)           (((sc) >> 16) & 0xFFu)
#define RW_FRPC_SC_OUTBUFS(sc)          (((sc) >>  8) & 0xFFu)
#define RW_FRPC_SC_INHANDLES(sc)        (((sc) >>  4) & 0x0Fu)
#define RW_FRPC_SC_OUTHANDLES(sc)       ((sc) & 0x0Fu)
#define RW_FRPC_SC_NBUFS(sc)            (RW_FRPC_SC_INBUFS(sc) + RW_FRPC_SC_OUTBUFS(sc))

/* HLOS AEE error codes (qualcomm/fastrpc inc/AEEStdErr.h, AEE_EOFFSET == 0 on HLOS) */
#define RW_AEE_SUCCESS                  0
#define RW_AEE_EFAILED                  0x001
#define RW_AEE_ENOMEMORY                0x002
#define RW_AEE_EBADSTATE                0x00D
#define RW_AEE_EBADPARM                 0x00E
#define RW_AEE_EUNSUPPORTED             0x014
#define RW_AEE_EBUFFERTOOSMALL          0x026
#define RW_AEE_ENOSUCHMOD               0x03E
#define RW_AEE_EFILE                    0x201

/* DSP-originating AEE error codes (DSP_AEE_EOFFSET == 0x80000400) */
#define RW_DSP_AEE_EOFFSET              0x80000400u
#define RW_DSP_AEE_EBADITEM             (RW_DSP_AEE_EOFFSET + 0x010u)
#define RW_DSP_AEE_EBADSTATE            (RW_DSP_AEE_EOFFSET + 0x00Du)
#define RW_DSP_AEE_EUNSUPPORTED         (RW_DSP_AEE_EOFFSET + 0x014u)
#define RW_DSP_AEE_ENOSUCHMOD           (RW_DSP_AEE_EOFFSET + 0x03Eu)
#define RW_DSP_AEE_ERPC                 (RW_DSP_AEE_EOFFSET + 0x200u)

/* Linux ARM64 ABI errnos expected by ADSP apps_std client */
#define RW_LIN_ENOENT                   2
#define RW_LIN_EBADF                    9
#define RW_LIN_ENOMEM                   12
#define RW_LIN_EACCES                   13
#define RW_LIN_EEXIST                   17
#define RW_LIN_ENOTDIR                  20
#define RW_LIN_EISDIR                   21
#define RW_LIN_EINVAL                   22
#define RW_LIN_EMFILE                   24
#define RW_LIN_ENOSPC                   28
#define RW_LIN_ESTALE                   116

/* FastRPC GLINK wire structures (exact layout from Linux drivers/misc/fastrpc.c) */
struct rw_frpc_msg {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
};

struct rw_frpc_rsp {
    uint64_t ctx;
    int32_t  retval;
    uint32_t pad;
};

struct rw_frpc_remote_buf {
    uint64_t pv;
    uint64_t len;
};

struct rw_frpc_invoke_buf {
    uint32_t num;
    uint32_t pgidx;
};

struct rw_frpc_phy_page {
    uint64_t addr;
    uint64_t size;
};

struct rw_frpc_arg {
    void    *ptr;
    uint64_t len;
};

/* apps_std_STAT (96 B exact wire layout from qualcomm/fastrpc apps_std.h) */
struct rw_apps_std_stat {
    uint64_t tsz;
    uint64_t dev;
    uint64_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint64_t rdev;
    uint64_t size;
    int64_t  atime;
    int64_t  atimensec;
    int64_t  mtime;
    int64_t  mtimensec;
    int64_t  ctime;
    int64_t  ctimensec;
};

/* ---- Read-only ext4 filesystem reader (zero heap, zero writes) ---- */

typedef int (*rw_block_read_fn)(void *ctx, uint64_t off, void *buf, uint64_t len);

#define RW_EXT4_BLK_CACHE_SLOTS         16u
#define RW_EXT4_INO_CACHE_SLOTS         16u

struct rw_ext4_blk_slot {
    bool     valid;
    uint64_t pblock;
    uint8_t  data[4096];
};

struct rw_ext4_ino_slot {
    bool     valid;
    uint32_t ino;
    uint8_t  raw[128];
};

struct rw_ext4_fs {
    bool                    mounted;
    rw_block_read_fn        read_fn;
    void                   *read_ctx;
    uint32_t                block_size;
    uint32_t                blocks_per_group;
    uint32_t                inodes_per_group;
    uint32_t                inode_size;
    uint32_t                desc_size;
    uint32_t                first_data_block;
    uint32_t                groups_count;
    uint32_t                inodes_count;
    uint64_t                blocks_count;
    uint32_t                feature_incompat;
    uint32_t                io_reads;       /* underlying block read_fn calls */
    bool                    cache_grp_valid;
    uint32_t                cache_grp;
    uint8_t                 cache_desc[64];
    uint32_t                cache_ino_next;
    struct rw_ext4_ino_slot cache_ino[RW_EXT4_INO_CACHE_SLOTS];
    uint32_t                cache_blk_next;
    struct rw_ext4_blk_slot cache_blk[RW_EXT4_BLK_CACHE_SLOTS];
    uint8_t                 blk_buf[4096];
    uint8_t                 ind_buf[4096];
    uint8_t                 dind_buf[4096];
    uint8_t                 ext_buf[4096];
};

struct rw_ext4_stat {
    uint32_t ino;
    uint16_t mode;
    uint16_t nlink;
    uint64_t size;
    int64_t  atime;
    int64_t  mtime;
    int64_t  ctime;
    bool     is_dir;
    bool     is_reg;
};

struct rw_ext4_dir_cursor {
    uint32_t dir_ino;
    uint64_t dir_size;
    uint64_t byte_off;
};

struct rw_ext4_dirent {
    uint32_t ino;
    uint8_t  file_type;
    char     name[256];
};

static_assert(sizeof(struct rw_frpc_msg) == 40u, "rw_frpc_msg wire size must be 40 B");
static_assert(sizeof(struct rw_frpc_rsp) == 16u, "rw_frpc_rsp wire size must be 16 B");
static_assert(sizeof(struct rw_apps_std_stat) == 96u, "rw_apps_std_stat wire size must be 96 B");

#define RW_EXT4_SUPER_OFF               1024ULL
#define RW_EXT4_SUPER_MAGIC             0xEF53u
#define RW_EXT4_ROOT_INO                2u
#define RW_EXT4_INCOMPAT_64BIT          0x0080u
#define RW_EXT4_EXTENTS_FL              0x00080000u
#define RW_EXT4_EXT_MAGIC               0xF30Au
#define RW_EXT4_S_IFMT                  0xF000u
#define RW_EXT4_S_IFDIR                 0x4000u
#define RW_EXT4_S_IFREG                 0x8000u

static size_t
rw_copy_str(char *dst, const char *src, size_t cap)
{
    size_t n = 0u;

    if (dst == NULL || cap == 0u) {
        return 0u;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return 0u;
    }
    while (src[n] != '\0' && n + 1u < cap) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
    while (src[n] != '\0') {
        n++;
    }
    return n;
}
static bool
ext4_read_bytes(struct rw_ext4_fs *fs, uint64_t off, void *buf, uint64_t len)
{
    if (fs == NULL || fs->read_fn == NULL || buf == NULL) {
        return false;
    }
    if (len == 0ULL) {
        return true;
    }
    fs->io_reads++;
    return fs->read_fn(fs->read_ctx, off, buf, len) == 0;
}

static bool
ext4_read_pblock_cached(struct rw_ext4_fs *fs, uint64_t pblock, uint8_t *dst_blk)
{
    uint32_t victim;

    for (uint32_t i = 0u; i < RW_EXT4_BLK_CACHE_SLOTS; i++) {
        if (fs->cache_blk[i].valid && fs->cache_blk[i].pblock == pblock) {
            memcpy(dst_blk, fs->cache_blk[i].data, fs->block_size);
            return true;
        }
    }
    if (pblock >= fs->blocks_count || !ext4_read_bytes(fs, pblock * (uint64_t)fs->block_size, dst_blk, fs->block_size)) {
        return false;
    }
    victim = fs->cache_blk_next++ % RW_EXT4_BLK_CACHE_SLOTS;
    fs->cache_blk[victim].valid = true;
    fs->cache_blk[victim].pblock = pblock;
    memcpy(fs->cache_blk[victim].data, dst_blk, fs->block_size);
    return true;
}

bool
rw_ext4_mount(struct rw_ext4_fs *fs, rw_block_read_fn read_fn, void *read_ctx)
{
    uint8_t sb[512];
    uint32_t log_bs, rev, bpg, ipg, ino_cnt, blk_lo, blk_hi, incompat, first_blk;
    uint16_t magic, ino_sz, desc_sz;
    uint64_t total_blks, groups;

    if (fs == NULL || read_fn == NULL) {
        return false;
    }
    memset(fs, 0, sizeof(*fs));
    fs->read_fn = read_fn;
    fs->read_ctx = read_ctx;

    if (!ext4_read_bytes(fs, RW_EXT4_SUPER_OFF, sb, sizeof(sb))) {
        return false;
    }
    magic = rd_le16(sb + 0x38u);
    if (magic != RW_EXT4_SUPER_MAGIC) {
        return false;
    }
    log_bs = rd_le32(sb + 0x18u);
    if (log_bs > 2u) {
        return false;                   /* support 1 KiB, 2 KiB, 4 KiB blocks */
    }
    fs->block_size = 1024u << log_bs;
    ino_cnt = rd_le32(sb + 0x00u);
    blk_lo = rd_le32(sb + 0x04u);
    first_blk = rd_le32(sb + 0x14u);
    bpg = rd_le32(sb + 0x20u);
    ipg = rd_le32(sb + 0x28u);
    rev = rd_le32(sb + 0x4Cu);
    incompat = rd_le32(sb + 0x60u);
    blk_hi = ((incompat & RW_EXT4_INCOMPAT_64BIT) != 0u) ? rd_le32(sb + 0x150u) : 0u;
    total_blks = ((uint64_t)blk_hi << 32) | (uint64_t)blk_lo;

    if (rev == 0u) {
        ino_sz = 128u;
    } else {
        ino_sz = rd_le16(sb + 0x58u);
    }
    if (ino_sz < 128u || ino_sz > 1024u || (ino_sz & (ino_sz - 1u)) != 0u) {
        return false;
    }
    if ((incompat & RW_EXT4_INCOMPAT_64BIT) != 0u) {
        desc_sz = rd_le16(sb + 0xFEu);
        if (desc_sz < 64u) {
            desc_sz = 32u;
        } else if (desc_sz > 64u) {
            desc_sz = 64u;
        }
    } else {
        desc_sz = 32u;
    }

    if (total_blks > UINT64_MAX / fs->block_size ||
        ino_cnt < RW_EXT4_ROOT_INO || bpg == 0u || ipg == 0u || total_blks == 0ULL ||
        first_blk > 1u || total_blks <= (uint64_t)first_blk) {
        return false;
    }
    groups = 1 + (total_blks - first_blk - 1) / bpg;
    if (groups == 0ULL || groups > 65536ULL) {
        return false;
    }

    fs->blocks_per_group = bpg;
    fs->inodes_per_group = ipg;
    fs->inode_size = ino_sz;
    fs->desc_size = desc_sz;
    fs->first_data_block = first_blk;
    fs->groups_count = (uint32_t)groups;
    fs->inodes_count = ino_cnt;
    fs->blocks_count = total_blks;
    fs->feature_incompat = incompat;
    fs->mounted = true;
    return true;
}

static bool
ext4_read_inode_raw(struct rw_ext4_fs *fs, uint32_t ino, uint8_t raw[128])
{
    uint32_t grp, idx, victim;
    uint64_t desc_off, itbl_blk, ino_off;

    if (!fs->mounted || ino == 0u || ino > fs->inodes_count) {
        return false;
    }
    for (uint32_t i = 0u; i < RW_EXT4_INO_CACHE_SLOTS; i++) {
        if (fs->cache_ino[i].valid && fs->cache_ino[i].ino == ino) {
            memcpy(raw, fs->cache_ino[i].raw, 128u);
            return true;
        }
    }
    grp = (ino - 1u) / fs->inodes_per_group;
    idx = (ino - 1u) % fs->inodes_per_group;
    if (grp >= fs->groups_count) {
        return false;
    }
    if (!fs->cache_grp_valid || fs->cache_grp != grp) {
        desc_off = (uint64_t)(fs->first_data_block + 1u) * (uint64_t)fs->block_size +
            (uint64_t)grp * (uint64_t)fs->desc_size;
        memset(fs->cache_desc, 0, sizeof(fs->cache_desc));
        if (!ext4_read_bytes(fs, desc_off, fs->cache_desc, fs->desc_size)) {
            fs->cache_grp_valid = false;
            return false;
        }
        fs->cache_grp = grp;
        fs->cache_grp_valid = true;
    }
    itbl_blk = (uint64_t)rd_le32(fs->cache_desc + 0x08u);
    if (fs->desc_size >= 64u) {
        itbl_blk |= (uint64_t)rd_le32(fs->cache_desc + 0x28u) << 32;
    }
    if (itbl_blk == 0ULL || itbl_blk >= fs->blocks_count) {
        return false;
    }
    ino_off = itbl_blk * (uint64_t)fs->block_size + (uint64_t)idx * (uint64_t)fs->inode_size;
    if (!ext4_read_bytes(fs, ino_off, raw, 128u)) {
        return false;
    }
    victim = fs->cache_ino_next++ % RW_EXT4_INO_CACHE_SLOTS;
    fs->cache_ino[victim].valid = true;
    fs->cache_ino[victim].ino = ino;
    memcpy(fs->cache_ino[victim].raw, raw, 128u);
    return true;
}

static void
ext4_decode_inode_stat(uint32_t ino, const uint8_t raw[128], struct rw_ext4_stat *st)
{
    uint16_t mode = rd_le16(raw + 0x00u);
    uint64_t sz = (uint64_t)rd_le32(raw + 0x04u);

    if ((mode & RW_EXT4_S_IFMT) == RW_EXT4_S_IFREG) {
        sz |= (uint64_t)rd_le32(raw + 0x6Cu) << 32;
    }
    memset(st, 0, sizeof(*st));
    st->ino = ino;
    st->mode = mode;
    st->nlink = rd_le16(raw + 0x1Au);
    st->size = sz;
    st->atime = (int64_t)(uint64_t)rd_le32(raw + 0x08u);
    st->ctime = (int64_t)(uint64_t)rd_le32(raw + 0x0Cu);
    st->mtime = (int64_t)(uint64_t)rd_le32(raw + 0x10u);
    st->is_dir = ((mode & RW_EXT4_S_IFMT) == RW_EXT4_S_IFDIR);
    st->is_reg = ((mode & RW_EXT4_S_IFMT) == RW_EXT4_S_IFREG);
}

static bool
ext4_map_extent_block(struct rw_ext4_fs *fs, const uint8_t inode_raw[128], uint32_t lblock,
    uint64_t *pblock_out, bool *hole_out)
{
    const uint8_t *node = inode_raw + 0x28u;
    uint32_t node_cap = 60u;
    uint16_t prev_depth = 0xFFFFu;

    *pblock_out = 0ULL;
    *hole_out = true;

    for (unsigned level = 0u; level < 6u; level++) {
        uint16_t magic = rd_le16(node + 0u);
        uint16_t entries = rd_le16(node + 2u);
        uint16_t depth = rd_le16(node + 6u);
        uint32_t max_possible = (node_cap - 12u) / 12u;

        if (magic != RW_EXT4_EXT_MAGIC || depth > 5u || (uint32_t)entries > max_possible) {
            return false;
        }
        if (prev_depth != 0xFFFFu && depth != prev_depth - 1u) {
            return false;           /* prevent corrupted tree loop */
        }
        prev_depth = depth;

        if (depth == 0u) {
            for (uint16_t i = 0u; i < entries; i++) {
                const uint8_t *e = node + 12u + (size_t)i * 12u;
                uint32_t ee_blk = rd_le32(e + 0u);
                uint16_t ee_len_raw = rd_le16(e + 4u);
                uint16_t ee_hi = rd_le16(e + 6u);
                uint32_t ee_lo = rd_le32(e + 8u);
                bool unwritten = (ee_len_raw > 32768u);
                uint32_t ee_len = unwritten ? (uint32_t)(ee_len_raw - 32768u) : (uint32_t)ee_len_raw;

                if (ee_len == 0u) {
                    continue;
                }
                if (lblock >= ee_blk && lblock - ee_blk < ee_len) {
                    if (unwritten) {
                        *hole_out = true;
                        return true;
                    }
                    uint64_t pb = (((uint64_t)ee_hi << 32) | (uint64_t)ee_lo) +
                        (uint64_t)(lblock - ee_blk);
                    if (pb >= fs->blocks_count) {
                        return false;
                    }
                    *pblock_out = pb;
                    *hole_out = false;
                    return true;
                }
            }
            *hole_out = true;
            return true;
        } else {
            int match = -1;
            for (uint16_t i = 0u; i < entries; i++) {
                const uint8_t *idx = node + 12u + (size_t)i * 12u;
                uint32_t ei_blk = rd_le32(idx + 0u);
                if (ei_blk <= lblock) {
                    match = (int)i;
                } else {
                    break;
                }
            }
            if (match < 0) {
                *hole_out = true;
                return true;
            }
            const uint8_t *idx = node + 12u + (size_t)match * 12u;
            uint32_t leaf_lo = rd_le32(idx + 4u);
            uint16_t leaf_hi = rd_le16(idx + 8u);
            uint64_t leaf_blk = ((uint64_t)leaf_hi << 32) | (uint64_t)leaf_lo;
            if (leaf_blk == 0ULL || leaf_blk >= fs->blocks_count) {
                return false;
            }
            if (!ext4_read_bytes(fs, leaf_blk * (uint64_t)fs->block_size, fs->ext_buf, fs->block_size)) {
                return false;
            }
            node = fs->ext_buf;
            node_cap = fs->block_size;
        }
    }
    return false;
}

static bool
ext4_map_legacy_block(struct rw_ext4_fs *fs, const uint8_t inode_raw[128], uint32_t lblock,
    uint64_t *pblock_out, bool *hole_out)
{
    uint32_t ptrs = fs->block_size / 4u;
    uint32_t pb32 = 0u;

    *pblock_out = 0ULL;
    *hole_out = true;

    if (lblock < 12u) {
        pb32 = rd_le32(inode_raw + 0x28u + (size_t)lblock * 4u);
    } else if (lblock < 12u + ptrs) {
        uint32_t ind = rd_le32(inode_raw + 0x28u + 12u * 4u);
        if (ind == 0u) {
            return true;
        }
        if ((uint64_t)ind >= fs->blocks_count ||
            !ext4_read_bytes(fs, (uint64_t)ind * (uint64_t)fs->block_size, fs->ind_buf, fs->block_size)) {
            return false;
        }
        pb32 = rd_le32(fs->ind_buf + (size_t)(lblock - 12u) * 4u);
    } else {
        uint64_t rem = (uint64_t)lblock - 12ULL - (uint64_t)ptrs;
        uint64_t cap2 = (uint64_t)ptrs * (uint64_t)ptrs;
        uint32_t dind, ind;

        if (rem >= cap2) {
            return false;
        }
        dind = rd_le32(inode_raw + 0x28u + 13u * 4u);
        if (dind == 0u) {
            return true;
        }
        if ((uint64_t)dind >= fs->blocks_count ||
            !ext4_read_bytes(fs, (uint64_t)dind * (uint64_t)fs->block_size, fs->dind_buf, fs->block_size)) {
            return false;
        }
        ind = rd_le32(fs->dind_buf + (size_t)(rem / ptrs) * 4u);
        if (ind == 0u) {
            return true;
        }
        if ((uint64_t)ind >= fs->blocks_count ||
            !ext4_read_bytes(fs, (uint64_t)ind * (uint64_t)fs->block_size, fs->ind_buf, fs->block_size)) {
            return false;
        }
        pb32 = rd_le32(fs->ind_buf + (size_t)(rem % ptrs) * 4u);
    }

    if (pb32 == 0u) {
        *hole_out = true;
        return true;
    }
    if ((uint64_t)pb32 >= fs->blocks_count) {
        return false;
    }
    *pblock_out = (uint64_t)pb32;
    *hole_out = false;
    return true;
}

static bool
ext4_read_inode_lblock(struct rw_ext4_fs *fs, const uint8_t inode_raw[128], uint32_t lblock,
    uint8_t *dst_blk)
{
    uint32_t flags = rd_le32(inode_raw + 0x20u);
    uint64_t pblock = 0ULL;
    bool hole = true;
    bool ok;

    if ((flags & RW_EXT4_EXTENTS_FL) != 0u) {
        ok = ext4_map_extent_block(fs, inode_raw, lblock, &pblock, &hole);
    } else {
        ok = ext4_map_legacy_block(fs, inode_raw, lblock, &pblock, &hole);
    }
    if (!ok) {
        return false;
    }
    if (hole) {
        memset(dst_blk, 0, fs->block_size);
        return true;
    }
    return ext4_read_pblock_cached(fs, pblock, dst_blk);
}

int
rw_ext4_read_file(struct rw_ext4_fs *fs, uint32_t ino, uint64_t offset, uint8_t *dst,
    size_t len, size_t *read_out)
{
    uint8_t raw[128];
    struct rw_ext4_stat st;
    size_t done = 0u;
    uint64_t to_read;

    if (read_out != NULL) {
        *read_out = 0u;
    }
    if (fs == NULL || !fs->mounted || dst == NULL) {
        return -1;
    }
    if (!ext4_read_inode_raw(fs, ino, raw)) {
        return -1;
    }
    ext4_decode_inode_stat(ino, raw, &st);
    if (offset >= st.size || len == 0u) {
        return 0;
    }
    to_read = st.size - offset;
    if (to_read > (uint64_t)len) {
        to_read = (uint64_t)len;
    }
    while (done < (size_t)to_read) {
        uint64_t cur_off = offset + (uint64_t)done;
        uint64_t lblock64 = cur_off / (uint64_t)fs->block_size;
        uint32_t in_blk = (uint32_t)(cur_off % (uint64_t)fs->block_size);
        size_t take = (size_t)(fs->block_size - in_blk);
        size_t rem = (size_t)to_read - done;

        if (lblock64 > 0xFFFFFFFFULL) {
            return -1;
        }
        if (take > rem) {
            take = rem;
        }
        if (!ext4_read_inode_lblock(fs, raw, (uint32_t)lblock64, fs->blk_buf)) {
            return -1;
        }
        memcpy(dst + done, fs->blk_buf + in_blk, take);
        done += take;
    }
    if (read_out != NULL) {
        *read_out = done;
    }
    return 0;
}

int
rw_ext4_readdir(struct rw_ext4_fs *fs, struct rw_ext4_dir_cursor *cur,
    struct rw_ext4_dirent *ent_out, bool *eof_out)
{
    uint8_t raw[128];

    if (eof_out != NULL) {
        *eof_out = true;
    }
    if (fs == NULL || !fs->mounted || cur == NULL || ent_out == NULL || eof_out == NULL) {
        return -1;
    }
    if (cur->byte_off >= cur->dir_size) {
        *eof_out = true;
        return 0;
    }
    if (!ext4_read_inode_raw(fs, cur->dir_ino, raw)) {
        return -1;
    }

    while (cur->byte_off < cur->dir_size) {
        uint64_t lblock64 = cur->byte_off / (uint64_t)fs->block_size;
        uint32_t in_blk = (uint32_t)(cur->byte_off % (uint64_t)fs->block_size);
        uint32_t rem = fs->block_size - in_blk;
        const uint8_t *p;
        uint32_t ent_ino;
        uint16_t rec_len;
        uint8_t name_len, ftype;

        if (lblock64 > 0xFFFFFFFFULL) {
            return -1;
        }
        if (rem < 8u) {
            cur->byte_off += (uint64_t)rem;
            continue;
        }
        if (!ext4_read_inode_lblock(fs, raw, (uint32_t)lblock64, fs->blk_buf)) {
            return -1;
        }
        p = fs->blk_buf + in_blk;
        ent_ino = rd_le32(p + 0u);
        rec_len = rd_le16(p + 4u);
        name_len = p[6];
        ftype = p[7];

        if (rec_len < 8u || (rec_len & 3u) != 0u || (uint32_t)rec_len > rem) {
            return -1;
        }
        cur->byte_off += (uint64_t)rec_len;

        if (ent_ino != 0u && name_len > 0u && (uint32_t)name_len <= (uint32_t)rec_len - 8u) {
            size_t n = (size_t)name_len;
            if (n > sizeof(ent_out->name) - 1u) {
                n = sizeof(ent_out->name) - 1u;
            }
            ent_out->ino = ent_ino;
            ent_out->file_type = ftype;
            memcpy(ent_out->name, p + 8u, n);
            ent_out->name[n] = '\0';
            *eof_out = false;
            return 0;
        }
    }
    *eof_out = true;
    return 0;
}

bool
rw_ext4_lookup(struct rw_ext4_fs *fs, const char *path, struct rw_ext4_stat *st_out)
{
    uint8_t raw[128];
    struct rw_ext4_stat cur_st;
    uint32_t cur_ino = RW_EXT4_ROOT_INO;
    const char *p = path;
    unsigned depth = 0u;

    if (fs == NULL || !fs->mounted || path == NULL || st_out == NULL) {
        return false;
    }
    if (!ext4_read_inode_raw(fs, cur_ino, raw)) {
        return false;
    }
    ext4_decode_inode_stat(cur_ino, raw, &cur_st);

    while (*p != '\0') {
        char comp[256];
        size_t clen = 0u;
        struct rw_ext4_dir_cursor dcur;
        struct rw_ext4_dirent ent;
        bool eof = false, found = false;

        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (++depth > 16u || !cur_st.is_dir) {
            return false;
        }
        while (*p != '\0' && *p != '/') {
            if (clen + 1u >= sizeof(comp)) {
                return false;
            }
            comp[clen++] = *p++;
        }
        comp[clen] = '\0';
        if (clen == 1u && comp[0] == '.') {
            continue;
        }

        dcur.dir_ino = cur_ino;
        dcur.dir_size = cur_st.size;
        dcur.byte_off = 0ULL;
        while (rw_ext4_readdir(fs, &dcur, &ent, &eof) == 0 && !eof) {
            if (strcmp(ent.name, comp) == 0) {
                cur_ino = ent.ino;
                found = true;
                break;
            }
        }
        if (!found || !ext4_read_inode_raw(fs, cur_ino, raw)) {
            return false;
        }
        ext4_decode_inode_stat(cur_ino, raw, &cur_st);
    }
    *st_out = cur_st;
    return true;
}

static inline size_t
rw_align_up(size_t v, size_t a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

/*
 * Pack a FastRPC invoke metadata + inline argument buffer matching Linux fastrpc_get_args().
 *   slot_dma_base = (sid << 32) | slot_phys (4 KiB aligned!)
 *   pkt_size_out  = total payload size rounded up to 4096 B (Linux PAGE_SIZE) for msg.size.
 */
int
rw_frpc_pack_invoke_buf(uint32_t sc, const struct rw_frpc_arg *args, uint32_t nbufs,
    uint8_t *slot_buf, size_t slot_cap, uint64_t slot_dma_base,
    uint32_t *out_arg_offs, size_t *pkt_size_out)
{
    uint32_t inbufs = RW_FRPC_SC_INBUFS(sc);
    uint32_t expected = RW_FRPC_SC_NBUFS(sc);
    size_t meta_len, cur_off, total_sz;
    uint64_t low_phys = slot_dma_base & 0xFFFFFFFFULL;
    uint64_t sid_hi = slot_dma_base & ~0xFFFFFFFFULL;

    if (slot_buf == NULL || pkt_size_out == NULL || expected != nbufs || nbufs > RW_FRPC_MAX_ARGS ||
        RW_FRPC_SC_INHANDLES(sc) != 0u || RW_FRPC_SC_OUTHANDLES(sc) != 0u) {
        return -1;
    }
    if ((low_phys & (RW_FRPC_PAGE_SIZE - 1u)) != 0ULL) {
        return -1;
    }
    if (nbufs > 0u && args == NULL) {
        return -1;
    }

    meta_len = (size_t)nbufs * (sizeof(struct rw_frpc_remote_buf) +
                                sizeof(struct rw_frpc_invoke_buf) +
                                sizeof(struct rw_frpc_phy_page)) +
               (size_t)RW_FRPC_MAX_FDLIST * sizeof(uint64_t) +
               (size_t)RW_FRPC_MAX_CRCLIST * sizeof(uint32_t) +
               sizeof(uint32_t);

    cur_off = rw_align_up(meta_len, RW_FRPC_ALIGN);
    for (uint32_t i = 0u; i < nbufs; i++) {
        if (args[i].len == 0ULL) {
            continue;
        }
        cur_off = rw_align_up(cur_off, RW_FRPC_ALIGN);
        if (args[i].len > slot_cap || cur_off > slot_cap - (size_t)args[i].len) {
            return -1;
        }
        cur_off += (size_t)args[i].len;
    }
    total_sz = rw_align_up(cur_off, RW_FRPC_PAGE_SIZE);
    if (total_sz > slot_cap) {
        return -1;
    }

    memset(slot_buf, 0, total_sz);

    size_t rpra_base = 0u;
    size_t list_base = (size_t)nbufs * sizeof(struct rw_frpc_remote_buf);
    size_t page_base = list_base + (size_t)nbufs * sizeof(struct rw_frpc_invoke_buf);
    uint64_t pv_base = (low_phys != 0ULL) ? low_phys : 0x10000000ULL;

    cur_off = rw_align_up(meta_len, RW_FRPC_ALIGN);
    for (uint32_t i = 0u; i < nbufs; i++) {
        uint64_t len = args[i].len;
        size_t rpra_off = rpra_base + (size_t)i * sizeof(struct rw_frpc_remote_buf);
        size_t list_off = list_base + (size_t)i * sizeof(struct rw_frpc_invoke_buf);
        size_t page_off = page_base + (size_t)i * sizeof(struct rw_frpc_phy_page);

        wr_le64(slot_buf + rpra_off + 8u, len);
        wr_le32(slot_buf + list_off + 0u, (len != 0ULL) ? 1u : 0u);
        wr_le32(slot_buf + list_off + 4u, i);

        if (out_arg_offs != NULL) {
            out_arg_offs[i] = 0u;
        }
        if (len == 0ULL) {
            continue;
        }

        cur_off = rw_align_up(cur_off, RW_FRPC_ALIGN);
        if (out_arg_offs != NULL) {
            out_arg_offs[i] = (uint32_t)cur_off;
        }

        /*
         * DSP computes byte offset within pages[i].addr from (rpra[i].buf.pv & 0xFFF).
         * Because pv_base and low_phys are both 4 KiB aligned, (pv_base + cur_off) & 0xFFF
         * equals (low_phys + cur_off) & 0xFFF identically.
         */
        uint64_t arg_pv = pv_base + (uint64_t)cur_off;
        uint64_t arg_phys = low_phys + (uint64_t)cur_off;
        uint64_t pg_start = arg_phys >> 12;
        uint64_t pg_end = (arg_phys + len - 1ULL) >> 12;
        uint64_t pg_addr = sid_hi | (arg_phys & ~(uint64_t)(RW_FRPC_PAGE_SIZE - 1u));
        uint64_t pg_size = (pg_end - pg_start + 1ULL) * (uint64_t)RW_FRPC_PAGE_SIZE;

        wr_le64(slot_buf + rpra_off + 0u, arg_pv);
        wr_le64(slot_buf + page_off + 0u, pg_addr);
        wr_le64(slot_buf + page_off + 8u, pg_size);

        if (i < inbufs && args[i].ptr != NULL) {
            memcpy(slot_buf + cur_off, args[i].ptr, (size_t)len);
        }
        cur_off += (size_t)len;
    }

    *pkt_size_out = total_sz;
    return 0;
}

bool
rw_frpc_unpack_invoke_buf(uint32_t sc, struct rw_frpc_arg *args, uint32_t nbufs,
    const uint8_t *slot_buf, size_t slot_cap, const uint32_t *arg_offs)
{
    uint32_t inbufs = RW_FRPC_SC_INBUFS(sc);

    if (slot_buf == NULL || arg_offs == NULL || nbufs != RW_FRPC_SC_NBUFS(sc) ||
        nbufs > RW_FRPC_MAX_ARGS) {
        return false;
    }
    for (uint32_t i = inbufs; i < nbufs; i++) {
        if (args[i].len == 0ULL || args[i].ptr == NULL) {
            continue;
        }
        if (arg_offs[i] > slot_cap || args[i].len > slot_cap - arg_offs[i]) {
            return false;
        }
        memcpy(args[i].ptr, slot_buf + arg_offs[i], (size_t)args[i].len);
    }
    return true;
}

/*
 * Unpack listener_buf.h sbuf input payload:
 *   - inbufs entries: [u32 len] [align8 + len bytes if len != 0]
 *   - outbufs lengths: [u32 out_len] * outbufs
 */
int
rw_frpc_sbuf_unpack_in(const uint8_t *in_buf, size_t in_len, uint32_t sc,
    struct rw_frpc_arg *args, uint32_t max_args)
{
    uint32_t inb = RW_FRPC_SC_INBUFS(sc);
    uint32_t outb = RW_FRPC_SC_OUTBUFS(sc);
    uint32_t total = inb + outb;
    size_t pos = 0u;

    if (args == NULL || total > max_args ||
        RW_FRPC_SC_INHANDLES(sc) != 0u || RW_FRPC_SC_OUTHANDLES(sc) != 0u) {
        return RW_AEE_EBADPARM;
    }
    memset(args, 0, sizeof(*args) * total);
    if (total == 0u) {
        return 0;
    }
    if (in_buf == NULL) {
        return RW_AEE_EBADPARM;
    }

    for (uint32_t i = 0u; i < inb; i++) {
        uint32_t blen;
        if (pos > in_len || in_len - pos < 4u) {
            return RW_AEE_EBADPARM;
        }
        blen = rd_le32(in_buf + pos);
        pos += 4u;
        args[i].len = blen;
        if (blen != 0u) {
            pos = rw_align_up(pos, 8u);
            if (pos > in_len || (size_t)blen > in_len - pos) {
                return RW_AEE_EBADPARM;
            }
            /* Reverse-RPC dispatcher never mutates input slices */
            args[i].ptr = (void *)(uintptr_t)(in_buf + pos);
            pos += (size_t)blen;
        }
    }
    for (uint32_t i = 0u; i < outb; i++) {
        if (pos > in_len || in_len - pos < 4u) {
            return RW_AEE_EBADPARM;
        }
        args[inb + i].len = rd_le32(in_buf + pos);
        args[inb + i].ptr = NULL;
        pos += 4u;
    }
    return 0;
}

/*
 * Prepare listener_buf.h sbuf output payload:
 *   For each outbuf i: writes [u32 len], aligns to 8 bytes if len > 0, zeroes [len] bytes,
 *   and sets args[inb + i].ptr to that slice inside out_buf.
 */
int
rw_frpc_sbuf_pack_out_prepare(uint8_t *out_buf, size_t out_cap, uint32_t sc,
    struct rw_frpc_arg *args, uint32_t max_args, size_t *out_len_out)
{
    uint32_t inb = RW_FRPC_SC_INBUFS(sc);
    uint32_t outb = RW_FRPC_SC_OUTBUFS(sc);
    size_t pos = 0u;

    if (out_len_out != NULL) {
        *out_len_out = 0u;
    }
    if (args == NULL || inb + outb > max_args || (outb > 0u && out_buf == NULL)) {
        return RW_AEE_EBADPARM;
    }
    for (uint32_t i = 0u; i < outb; i++) {
        uint64_t blen64 = args[inb + i].len;
        if (blen64 > 0xFFFFFFFFULL || out_cap - pos < 4u) {
            return RW_AEE_EBUFFERTOOSMALL;
        }
        uint32_t blen = (uint32_t)blen64;
        wr_le32(out_buf + pos, blen);
        pos += 4u;
        if (blen != 0u) {
            size_t aligned = rw_align_up(pos, 8u);
            if (aligned > out_cap || (size_t)blen > out_cap - aligned) {
                return RW_AEE_EBUFFERTOOSMALL;
            }
            if (aligned > pos) {
                memset(out_buf + pos, 0, aligned - pos);
            }
            pos = aligned;
            memset(out_buf + pos, 0, blen);
            args[inb + i].ptr = out_buf + pos;
            pos += blen;
        }
    }
    if (out_len_out != NULL) {
        *out_len_out = pos;
    }
    return 0;
}

static bool
frpc_arg_cstr(const struct rw_frpc_arg *a, uint32_t req_len, const char **str_out)
{
    const char *s;

    if (a == NULL || a->ptr == NULL || req_len == 0u || (uint64_t)req_len > a->len) {
        return false;
    }
    s = (const char *)a->ptr;
    if (s[req_len - 1u] != '\0' || memchr(s, 0, req_len - 1u)) {
        return false;
    }
    *str_out = s;
    return true;
}

// The listener alone owns the filesystem, descriptors and overlay. Canonical
// paths treat /persist and /mnt/vendor/persist as the same namespace.
constexpr size_t kRegistryPathBytes = 192, kOverlayFileBytes = 32768;
constexpr unsigned kOverlaySlots = 48, kRegistryFds = 32, kRegistryDirs = 8;
constexpr unsigned kMaxVirtJsons = 96, kVirtJsonNameBytes = 64;
constexpr int64_t kVirtMtime = 1230768000;
constexpr int kFdBase = 100;
constexpr int kLinuxIo = 5;
constexpr const char *kRegSearchDirs[] = {
    "/vendor/etc/sensors", "/vendor/etc/sensors/config", "/odm/etc/sensors",
    "/odm/etc/sensors/config",
    "/persist/sensors/registry", "/persist/sensors/registry/registry",
};

enum class EntryKind : uint8_t { Free, File, Directory, Deleted, Unlinked };
enum VirtualInode : uint32_t {
    VirtSensors = 0x40000000u, VirtVendorConfig, VirtOdmConfig,
    VirtRegConfig, VirtOdpConfig, VirtJsonLst, VirtEmptyJson,
};

struct VirtualFile {
    const char *data;
    unsigned size;
    uint32_t ino;
};
struct OverlayFile {
    EntryKind kind;
    char path[kRegistryPathBytes];
    uint8_t *data;
    uint32_t bytes;
    unsigned references;
};
struct RegistryFile {
    bool used, writable, append, eof;
    uint64_t pos;
    OverlayFile *overlay;
    rw_ext4_stat disk;
    const char *virtualData;
};
struct RegistryDir {
    uint64_t handle;
    char path[kRegistryPathBytes];
    rw_ext4_dir_cursor cursor;
    bool disk;
    uint32_t virtualInode;
    unsigned entryIndex;
};
struct rw_regfs {
    rw_ext4_fs disk;
    OverlayFile files[kOverlaySlots];
    RegistryFile fds[kRegistryFds];
    RegistryDir dirs[kRegistryDirs];
    uint64_t directorySequence;
    char virtRegConfig[224], virtOdpConfig[64];
    char virtJsonLst[kMaxVirtJsons * kVirtJsonNameBytes];
    char jsons[kMaxVirtJsons][kVirtJsonNameBytes];
    unsigned virtRegConfigLen, virtOdpConfigLen, virtJsonLstLen;
    unsigned jsonCount, persistRegFiles;
};

bool hasPrefix(const char *text, const char *prefix)
{
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

bool isPersist(const char *path)
{
    return !strcmp(path, "/persist/sensors") || hasPrefix(path, "/persist/sensors/");
}

int findJson(const rw_regfs &vfs, const char *name, size_t bytes)
{
    if (bytes >= kVirtJsonNameBytes) return -1;
    for (unsigned i = 0; i < vfs.jsonCount; ++i)
        if (!strncmp(vfs.jsons[i], name, bytes) && !vfs.jsons[i][bytes]) return static_cast<int>(i);
    return -1;
}

VirtualFile virtualFile(const rw_regfs &vfs, const char *path)
{
    const char *name = path;
    const bool odm = hasPrefix(path, "/odm/etc/sensors/");
    const bool etc = hasPrefix(path, "/etc/sensors/");
    if (odm) name += sizeof("/odm/etc/sensors/") - 1;
    else if (etc) name += sizeof("/etc/sensors/") - 1;
    else if (hasPrefix(path, "/vendor/etc/sensors/")) name += sizeof("/vendor/etc/sensors/") - 1;
    else if (strchr(path, '/')) return {};

    const bool config = hasPrefix(name, "config/");
    if (config) name += sizeof("config/") - 1;
    if (!(etc && config) && !strcmp(name, "sns_reg_config"))
        return {vfs.virtRegConfig, vfs.virtRegConfigLen, VirtRegConfig};
    if (!config && !etc && !strcmp(name, "sns_odp_config"))
        return {vfs.virtOdpConfig, vfs.virtOdpConfigLen, VirtOdpConfig};
    if ((config || (!odm && !etc)) && !strcmp(name, "json.lst"))
        return {vfs.virtJsonLst, vfs.virtJsonLstLen, VirtJsonLst};
    if ((config && !etc) || name == path) {
        const int index = findJson(vfs, name, strlen(name));
        if (index >= 0) return {"{}\n", 3, VirtEmptyJson + static_cast<uint32_t>(index)};
    }
    return {};
}

uint32_t virtualDirectory(const char *path)
{
    if (!strcmp(path, "/vendor/etc/sensors")) return VirtSensors;
    if (!strcmp(path, "/vendor/etc/sensors/config")) return VirtVendorConfig;
    if (!strcmp(path, "/odm/etc/sensors/config")) return VirtOdmConfig;
    return 0;
}

bool registryPath(const rw_regfs &vfs, const char *input, char (&path)[kRegistryPathBytes])
{
    if (!input || !*input) return false;
    if (*input != '/') {
        const auto virt = virtualFile(vfs, input);
        const char *base = !virt.data ? "/persist/sensors/registry" :
                           virt.ino >= VirtEmptyJson ? "/vendor/etc/sensors/config" :
                                                       "/vendor/etc/sensors";
        if (snprintf(path, sizeof(path), "%s/%s", base, input) >= int(sizeof(path)))
            return false;
        input = path;
    }
    if (hasPrefix(input, "/mnt/vendor/persist/")) input += sizeof("/mnt/vendor") - 1;
    size_t used = 0;
    while (*input) {
        while (*input == '/') ++input;
        if (!*input) break;
        const char *part = input;
        while (*input && *input != '/') ++input;
        const size_t bytes = input - part;
        if (bytes == 1 && *part == '.') continue;
        if ((bytes == 2 && part[0] == '.' && part[1] == '.') ||
            bytes >= sizeof(path) - used - 1) return false;
        path[used++] = '/';
        memmove(path + used, part, bytes);
        used += bytes;
    }
    path[used] = 0;
    return isPersist(path) || !strcmp(path, "/vendor/etc/sensors") ||
           hasPrefix(path, "/vendor/etc/sensors/") || !strcmp(path, "/odm/etc/sensors") ||
           hasPrefix(path, "/odm/etc/sensors/") ||
           (hasPrefix(path, "/etc/sensors/") && virtualFile(vfs, path).data);
}

const char *diskPath(const char *path)
{
    return isPersist(path) ? path + sizeof("/persist") - 1 : path;
}

bool diskStat(rw_regfs *vfs, const char *path, rw_ext4_stat &out)
{
    if (rw_ext4_lookup(&vfs->disk, diskPath(path), &out)) return true;
    // Some persist images carry an on-disk sensor config directory.
    constexpr const char *prefixes[] = {"/vendor/etc/sensors", "/odm/etc/sensors"};
    for (const char *prefix : prefixes) {
        if (hasPrefix(path, prefix) &&
            rw_ext4_lookup(&vfs->disk, path + strlen(prefix) - sizeof("/sensors") + 1, &out))
            return true;
    }
    return false;
}

void indexJson(rw_regfs &vfs, const char *name)
{
    if (vfs.jsonCount == kMaxVirtJsons) return;
    while (*name == ' ' || *name == '\t') ++name;
    if (*name == '#') return;
    if (*name == '"') ++name;
    if (const char *slash = strrchr(name, '/')) name = slash + 1;

    const char *suffix = name;
    while ((suffix = strchr(suffix, '.'))) {
        if (!strncmp(suffix, ".json", 5) &&
            (!suffix[5] || suffix[5] == '.' || suffix[5] == '"' ||
             suffix[5] == ' ' || suffix[5] == '\t')) break;
        ++suffix;
    }
    if (!suffix || suffix == name) return;
    const size_t bytes = suffix - name + 5;
    if (bytes >= kVirtJsonNameBytes || findJson(vfs, name, bytes) >= 0) return;
    auto &entry = vfs.jsons[vfs.jsonCount++];
    memcpy(entry, name, bytes);
    entry[bytes] = '\0';
    memcpy(vfs.virtJsonLst + vfs.virtJsonLstLen, entry, bytes);
    vfs.virtJsonLstLen += bytes;
    vfs.virtJsonLst[vfs.virtJsonLstLen++] = '\n';
}

void indexRegistryCsv(rw_regfs &vfs, const rw_ext4_stat &stat)
{
    uint8_t chunk[512];
    char field[256];
    size_t used = 0;
    bool fieldDone = false;
    uint64_t offset = 0;
    const uint64_t limit = stat.size < 65536 ? stat.size : 65536;
    while (offset < limit && vfs.jsonCount < kMaxVirtJsons) {
        const size_t take = limit - offset < sizeof(chunk) ? limit - offset : sizeof(chunk);
        size_t got;
        if (rw_ext4_read_file(&vfs.disk, stat.ino, offset, chunk, take, &got) || !got) break;
        offset += got;
        for (size_t i = 0; i < got; ++i) {
            const char c = static_cast<char>(chunk[i]);
            if (c == '\r' || c == '\n') {
                field[used] = '\0';
                indexJson(vfs, field);
                used = 0;
                fieldDone = false;
            } else if (c == ',') {
                fieldDone = true;
            } else if (!fieldDone && used < sizeof(field) - 1) {
                field[used++] = c;
            }
        }
    }
    if (offset == stat.size && used) {
        field[used] = '\0';
        indexJson(vfs, field);
    }
}

void indexPersist(rw_regfs &vfs)
{
    rw_ext4_stat stat;
    char version[128];
    const char *versionLine = "version=1";
    size_t got;
    if (rw_ext4_lookup(&vfs.disk, "sensors/registry/sns_reg_version", &stat) && stat.is_reg &&
        !rw_ext4_read_file(&vfs.disk, stat.ino, 0, reinterpret_cast<uint8_t *>(version),
                           sizeof(version) - 1, &got)) {
        size_t end = 0;
        while (end < got && version[end] && version[end] != '\r' && version[end] != '\n') ++end;
        if (end && (end < got || got == stat.size)) {
            version[end] = '\0';
            versionLine = version;
        }
    }
    vfs.virtRegConfigLen = snprintf(vfs.virtRegConfig, sizeof(vfs.virtRegConfig),
                                  "%s\nfile=input=json.lst\n"
                                  "file=output=/mnt/vendor/persist/sensors/registry/registry\n",
                                  versionLine);
    vfs.virtOdpConfigLen = rw_copy_str(vfs.virtOdpConfig,
                                     "version=1\nfile=output=/mnt/vendor/persist/sensors/odp/\n",
                                     sizeof(vfs.virtOdpConfig));
    if (rw_ext4_lookup(&vfs.disk, "sensors/registry/parsed_file_list.csv", &stat) && stat.is_reg)
        indexRegistryCsv(vfs, stat);

    if (rw_ext4_lookup(&vfs.disk, "sensors/registry/registry", &stat) && stat.is_dir) {
        const bool fallback = vfs.jsonCount == 0;
        rw_ext4_dir_cursor cursor = {stat.ino, stat.size, 0};
        rw_ext4_dirent entry;
        bool eof;
        while (!rw_ext4_readdir(&vfs.disk, &cursor, &entry, &eof) && !eof) {
            if (entry.file_type != 1) { // EXT4_FT_REG_FILE
                uint8_t raw[128];
                if (entry.file_type != 0 || !ext4_read_inode_raw(&vfs.disk, entry.ino, raw) ||
                    (rd_le16(raw) & RW_EXT4_S_IFMT) != RW_EXT4_S_IFREG) continue;
            }
            ++vfs.persistRegFiles;
            if (fallback) indexJson(vfs, entry.name);
        }
    }
    kprintf("XGPU XSNS persist indexed jsons=%u reg_files=%u cfg=%u\n",
            vfs.jsonCount, vfs.persistRegFiles, vfs.virtRegConfigLen);
}

OverlayFile *findOverlay(rw_regfs *vfs, const char *path)
{
    for (auto &file : vfs->files)
        if (file.kind != EntryKind::Free && file.kind != EntryKind::Unlinked &&
            !strcmp(file.path, path)) return &file;
    return nullptr;
}

OverlayFile *freeOverlay(rw_regfs *vfs)
{
    for (auto &file : vfs->files)
        if (file.kind == EntryKind::Free) return &file;
    return nullptr;
}

void clearOverlay(OverlayFile &file)
{
    if (file.data) IOFree(file.data, kOverlayFileBytes);
    file = {};
}

void unlinkOverlay(OverlayFile &file)
{
    if (file.references) file.kind = EntryKind::Unlinked;
    else clearOverlay(file);
}

void setOverlayPath(OverlayFile &file, const char *path, EntryKind kind)
{
    rw_copy_str(file.path, path, sizeof(file.path));
    file.kind = kind;
}

int materialize(rw_regfs *vfs, OverlayFile &file, const rw_ext4_stat &disk)
{
    if (disk.size > kOverlayFileBytes) return RW_LIN_ENOSPC;
    auto *data = static_cast<uint8_t *>(IOMallocZero(kOverlayFileBytes));
    if (!data) return RW_LIN_ENOMEM;
    size_t read = 0;
    if (disk.size && (rw_ext4_read_file(&vfs->disk, disk.ino, 0, data, disk.size, &read) ||
                      read != disk.size)) {
        IOFree(data, kOverlayFileBytes);
        return kLinuxIo;
    }
    file.data = data;
    file.bytes = static_cast<uint32_t>(read);
    return 0;
}

RegistryFile *fileFor(rw_regfs *vfs, int32_t fd)
{
    if (fd < kFdBase || fd >= kFdBase + int(kRegistryFds)) return nullptr;
    auto &file = vfs->fds[fd - kFdBase];
    return file.used ? &file : nullptr;
}

uint64_t fileLength(const RegistryFile &file)
{
    return file.overlay ? file.overlay->bytes : file.disk.size;
}

bool frpc_mode_is_write(const char *mode)
{
    return *mode == 'w' || *mode == 'a' || strchr(mode, '+');
}

int rw_regfs_fopen(rw_regfs *vfs, const char *name, const char *mode, int32_t *fd)
{
    char path[kRegistryPathBytes];
    if (!registryPath(*vfs, name, path)) return RW_LIN_ENOENT;
    if (*mode != 'r' && *mode != 'w' && *mode != 'a') return RW_LIN_EINVAL;
    RegistryFile *handle = nullptr;
    for (auto &file : vfs->fds) {
        if (!file.used) { handle = &file; break; }
    }
    if (!handle) return RW_LIN_EMFILE;
    const auto virt = virtualFile(*vfs, path);
    const bool writable = frpc_mode_is_write(mode);
    if (virtualDirectory(path)) return RW_LIN_EISDIR;
    if (virt.data) {
        if (writable) return RW_LIN_EACCES;
        *handle = {};
        handle->used = true;
        handle->disk.size = virt.size;
        handle->virtualData = virt.data;
        *fd = kFdBase + static_cast<int32_t>(handle - vfs->fds);
        return 0;
    }
    auto *overlay = findOverlay(vfs, path);
    rw_ext4_stat disk = {};
    const bool exists = overlay ? overlay->kind != EntryKind::Deleted : diskStat(vfs, path, disk);
    if (exists && (overlay ? overlay->kind == EntryKind::Directory : !disk.is_reg))
        return RW_LIN_EISDIR;
    if (!exists && *mode == 'r') return RW_LIN_ENOENT;
    if (writable) {
        if (!isPersist(path)) return RW_LIN_EACCES;
        if (!overlay) overlay = freeOverlay(vfs);
        if (!overlay) return RW_LIN_ENOSPC;
        if (overlay->kind != EntryKind::File) {
            const int rc = materialize(vfs, *overlay, *mode == 'w' ? rw_ext4_stat{} : disk);
            if (rc) return rc;
            setOverlayPath(*overlay, path, EntryKind::File);
        }
        if (*mode == 'w') overlay->bytes = 0;
    }
    // The registry manifest is a file image. Keep its writes at the stream's
    // offset even if the DSP asks for append mode.
    const char *basename = strrchr(path, '/');
    const bool append = *mode == 'a' && strcmp(basename + 1, "parsed_file_list.csv");
    *handle = {true, writable, append, false, append ? overlay->bytes : 0, overlay, disk, nullptr};
    if (overlay) ++overlay->references;
    *fd = kFdBase + static_cast<int32_t>(handle - vfs->fds);
    return 0;
}

int rw_regfs_fclose(rw_regfs *vfs, int32_t fd)
{
    auto *file = fileFor(vfs, fd);
    if (!file) return RW_LIN_EBADF;
    auto *overlay = file->overlay;
    if (overlay && --overlay->references == 0 && overlay->kind == EntryKind::Unlinked)
        clearOverlay(*overlay);
    *file = {};
    return 0;
}

int rw_regfs_fread(rw_regfs *vfs, int32_t fd, uint8_t *dst, uint32_t len,
                  uint32_t *count, int32_t *eof)
{
    auto *file = fileFor(vfs, fd);
    if (!file || (len && !dst)) return RW_LIN_EBADF;
    const uint64_t size = fileLength(*file);
    const uint64_t available = file->pos < size ? size - file->pos : 0;
    size_t take = available < len ? available : len;
    if (take && file->virtualData) memcpy(dst, file->virtualData + file->pos, take);
    else if (take && file->overlay) memcpy(dst, file->overlay->data + file->pos, take);
    else if (take && rw_ext4_read_file(&vfs->disk, file->disk.ino, file->pos, dst, take, &take))
        return kLinuxIo;
    file->pos += take;
    file->eof = take < len;
    *count = static_cast<uint32_t>(take);
    *eof = file->eof;
    return 0;
}

int rw_regfs_fwrite(rw_regfs *vfs, int32_t fd, const uint8_t *src, uint32_t len,
                   uint32_t *count, int32_t *eof)
{
    auto *file = fileFor(vfs, fd);
    if (!file || !file->writable || !file->overlay || (len && !src)) return RW_LIN_EBADF;
    auto &overlay = *file->overlay;
    const uint64_t offset = file->append ? overlay.bytes : file->pos;
    if (offset > kOverlayFileBytes || len > kOverlayFileBytes - offset) return RW_LIN_ENOSPC;
    if (len) {
        if (offset > overlay.bytes) memset(overlay.data + overlay.bytes, 0, offset - overlay.bytes);
        memcpy(overlay.data + offset, src, len);
        file->pos = offset + len;
        if (file->pos > overlay.bytes) overlay.bytes = static_cast<uint32_t>(file->pos);
    }
    *count = len;
    *eof = 0;
    return 0;
}

int rw_regfs_fseek(rw_regfs *vfs, int32_t fd, int32_t offset, int32_t whence)
{
    auto *file = fileFor(vfs, fd);
    if (!file) return RW_LIN_EBADF;
    if (whence < 0 || whence > 2) return RW_LIN_EINVAL;
    const uint64_t base = whence == 0 ? 0 : whence == 1 ? file->pos : fileLength(*file);
    if (base > INT64_MAX - INT32_MAX) return RW_LIN_EINVAL;
    const int64_t pos = static_cast<int64_t>(base) + offset;
    if (pos < 0) return RW_LIN_EINVAL;
    file->pos = pos;
    file->eof = false;
    return 0;
}

int rw_regfs_ftell(rw_regfs *vfs, int32_t fd, int32_t *pos)
{
    auto *file = fileFor(vfs, fd);
    if (!file) return RW_LIN_EBADF;
    if (file->pos > INT32_MAX) return RW_LIN_EINVAL;
    *pos = static_cast<int32_t>(file->pos);
    return 0;
}

int rw_regfs_flen(rw_regfs *vfs, int32_t fd, uint64_t *size)
{
    auto *file = fileFor(vfs, fd);
    if (!file) return RW_LIN_EBADF;
    *size = fileLength(*file);
    return 0;
}

int rw_regfs_feof(rw_regfs *vfs, int32_t fd, int32_t *eof)
{
    auto *file = fileFor(vfs, fd);
    if (!file) return RW_LIN_EBADF;
    *eof = file->eof;
    return 0;
}

int rw_regfs_fgets(rw_regfs *vfs, int32_t fd, uint8_t *dst, uint32_t len, int32_t *eof)
{
    if (!dst || !len) return RW_LIN_EINVAL;
    uint32_t i = 0;
    *eof = 0;
    while (i + 1 < len) {
        uint32_t count;
        const int rc = rw_regfs_fread(vfs, fd, dst + i, 1, &count, eof);
        if (rc) return rc;
        if (!count || dst[i++] == '\n') break;
    }
    dst[i] = 0;
    return 0;
}

int rw_regfs_ftrunc(rw_regfs *vfs, int32_t fd, int32_t length)
{
    auto *file = fileFor(vfs, fd);
    if (!file || !file->writable || !file->overlay) return RW_LIN_EBADF;
    if (length < 0 || uint32_t(length) > kOverlayFileBytes) return RW_LIN_EINVAL;
    auto &overlay = *file->overlay;
    if (uint32_t(length) > overlay.bytes)
        memset(overlay.data + overlay.bytes, 0, uint32_t(length) - overlay.bytes);
    overlay.bytes = static_cast<uint32_t>(length);
    return 0;
}

int rw_regfs_stat(rw_regfs *vfs, const char *name, rw_ext4_stat &stat)
{
    char path[kRegistryPathBytes];
    if (!registryPath(*vfs, name, path)) return RW_LIN_ENOENT;
    if (const auto ino = virtualDirectory(path)) {
        stat = {ino, 0040755, 1, 0, kVirtMtime, kVirtMtime, kVirtMtime, true, false};
        return 0;
    }
    const auto virt = virtualFile(*vfs, path);
    if (virt.data) {
        stat = {virt.ino, 0100644, 1, virt.size, kVirtMtime, kVirtMtime, kVirtMtime, false, true};
        return 0;
    }
    if (auto *file = findOverlay(vfs, path)) {
        if (file->kind == EntryKind::Deleted) return RW_LIN_ENOENT;
        const bool directory = file->kind == EntryKind::Directory;
        stat = {static_cast<uint32_t>(file - vfs->files + 1), uint16_t(directory ? 0040755 : 0100644),
                1, file->bytes, 1230768000, 1230768000, 1230768000, directory, !directory};
        return 0;
    }
    return diskStat(vfs, path, stat) ? 0 : RW_LIN_ENOENT;
}

int rw_regfs_file_exists(rw_regfs *vfs, const char *name, uint8_t *exists)
{
    rw_ext4_stat stat;
    *exists = rw_regfs_stat(vfs, name, stat) == 0;
    return 0;
}

int rw_regfs_remove(rw_regfs *vfs, const char *name)
{
    char path[kRegistryPathBytes];
    if (!registryPath(*vfs, name, path) || !isPersist(path)) return RW_LIN_EACCES;
    auto *file = findOverlay(vfs, path);
    rw_ext4_stat stat;
    const bool onDisk = diskStat(vfs, path, stat);
    if ((file && file->kind == EntryKind::Directory) || (!file && onDisk && stat.is_dir))
        return RW_LIN_EISDIR;
    if (!file && !onDisk) return RW_LIN_ENOENT;
    if (file && file->kind == EntryKind::Deleted) return RW_LIN_ENOENT;
    auto *tombstone = onDisk ? (file && !file->references ? file : freeOverlay(vfs)) : nullptr;
    if (onDisk && !tombstone) return RW_LIN_ENOSPC;
    if (file) unlinkOverlay(*file);
    if (tombstone) setOverlayPath(*tombstone, path, EntryKind::Deleted);
    return 0;
}

int rw_regfs_rename(rw_regfs *vfs, const char *from, const char *to)
{
    char source[kRegistryPathBytes], target[kRegistryPathBytes];
    if (!registryPath(*vfs, from, source) || !isPersist(source) ||
        !registryPath(*vfs, to, target) || !isPersist(target))
        return RW_LIN_EACCES;
    auto *file = findOverlay(vfs, source);
    rw_ext4_stat original, destination;
    const bool onDisk = diskStat(vfs, source, original);
    if (file ? file->kind == EntryKind::Deleted : !onDisk) return RW_LIN_ENOENT;
    if ((file ? file->kind == EntryKind::Directory : !original.is_reg) ||
        (rw_regfs_stat(vfs, target, destination) == 0 && destination.is_dir))
        return RW_LIN_EISDIR;
    if (!strcmp(source, target)) return 0;

    auto *previous = findOverlay(vfs, target);
    OverlayFile *tombstone = nullptr;
    if (onDisk) {
        tombstone = freeOverlay(vfs);
        if (!tombstone) return RW_LIN_ENOSPC;
        setOverlayPath(*tombstone, source, EntryKind::Deleted);
    }
    if (!file) {
        file = freeOverlay(vfs);
        const int rc = file ? materialize(vfs, *file, original) : RW_LIN_ENOSPC;
        if (rc) {
            if (tombstone) clearOverlay(*tombstone);
            return rc;
        }
    }
    if (previous) unlinkOverlay(*previous);
    setOverlayPath(*file, target, EntryKind::File);
    return 0;
}

int rw_regfs_mkdir(rw_regfs *vfs, const char *name, int32_t)
{
    char path[kRegistryPathBytes];
    if (!registryPath(*vfs, name, path) || !isPersist(path)) return RW_LIN_EACCES;
    rw_ext4_stat stat;
    if (!rw_regfs_stat(vfs, path, stat)) return RW_LIN_EEXIST;
    auto *file = findOverlay(vfs, path);
    if (!file) file = freeOverlay(vfs);
    if (!file) return RW_LIN_ENOSPC;
    setOverlayPath(*file, path, EntryKind::Directory);
    return 0;
}

int rw_regfs_opendir(rw_regfs *vfs, const char *name, uint64_t *handle)
{
    char path[kRegistryPathBytes];
    rw_ext4_stat stat;
    const int rc = rw_regfs_stat(vfs, name, stat);
    if (rc) return rc;
    if (!stat.is_dir) return RW_LIN_ENOTDIR;
    if (!registryPath(*vfs, name, path)) return RW_LIN_ENOENT;
    for (auto &dir : vfs->dirs) {
        if (dir.handle) continue;
        dir = {};
        dir.handle = ++vfs->directorySequence;
        rw_copy_str(dir.path, path, sizeof(dir.path));
        dir.virtualInode = virtualDirectory(path);
        dir.disk = !dir.virtualInode && !findOverlay(vfs, path);
        dir.cursor = {stat.ino, stat.size, 0};
        *handle = dir.handle;
        return 0;
    }
    return RW_LIN_EMFILE;
}

RegistryDir *dirFor(rw_regfs *vfs, uint64_t handle)
{
    if (handle)
        for (auto &dir : vfs->dirs)
            if (dir.handle == handle) return &dir;
    return nullptr;
}

int rw_regfs_readdir(rw_regfs *vfs, uint64_t handle, int32_t *inode, char (&name)[255], int32_t *eof)
{
    auto *dir = dirFor(vfs, handle);
    if (!dir) return RW_LIN_EBADF;
    memset(name, 0, sizeof(name));
    if (dir->virtualInode) {
        const unsigned index = dir->entryIndex;
        const char *entry = nullptr;
        uint32_t ino = 0;
        if (index == 0) {
            entry = ".";
            ino = dir->virtualInode;
        } else if (index == 1) {
            entry = "..";
            ino = dir->virtualInode == VirtVendorConfig ? uint32_t(VirtSensors) : 1u;
        } else if (dir->virtualInode == VirtSensors) {
            constexpr const char *entries[] = {"sns_reg_config", "sns_odp_config", "config"};
            constexpr uint32_t inodes[] = {VirtRegConfig, VirtOdpConfig, VirtVendorConfig};
            if (index - 2 < sizeof(entries) / sizeof(*entries)) {
                entry = entries[index - 2];
                ino = inodes[index - 2];
            }
        } else if (index == 2) {
            entry = "json.lst";
            ino = VirtJsonLst;
        } else if (index - 3 < vfs->jsonCount) {
            entry = vfs->jsons[index - 3];
            ino = VirtEmptyJson + index - 3;
        }
        if (entry) {
            rw_copy_str(name, entry, sizeof(name));
            ++dir->entryIndex;
        }
        *inode = static_cast<int32_t>(ino);
        *eof = !entry;
        return 0;
    }
    const size_t prefix = strlen(dir->path);
    while (dir->disk) {
        rw_ext4_dirent entry;
        bool end;
        if (rw_ext4_readdir(&vfs->disk, &dir->cursor, &entry, &end)) return kLinuxIo;
        if (end) { dir->disk = false; break; }
        char path[kRegistryPathBytes];
        const int bytes = snprintf(path, sizeof(path), "%s/%s", dir->path, entry.name);
        if (bytes >= int(sizeof(path)) || findOverlay(vfs, path)) continue;
        rw_copy_str(name, entry.name, sizeof(name));
        *inode = static_cast<int32_t>(entry.ino);
        *eof = 0;
        return 0;
    }
    for (; dir->entryIndex < kOverlaySlots;) {
        const auto &file = vfs->files[dir->entryIndex++];
        if ((file.kind != EntryKind::File && file.kind != EntryKind::Directory) ||
            strncmp(file.path, dir->path, prefix) || file.path[prefix] != '/' ||
            strchr(file.path + prefix + 1, '/')) continue;
        rw_copy_str(name, file.path + prefix + 1, sizeof(name));
        *inode = static_cast<int32_t>(dir->entryIndex);
        *eof = 0;
        return 0;
    }
    *inode = 0;
    *eof = 1;
    return 0;
}

int rw_regfs_closedir(rw_regfs *vfs, uint64_t handle)
{
    auto *dir = dirFor(vfs, handle);
    if (!dir) return RW_LIN_EBADF;
    *dir = {};
    return 0;
}

int frpc_apps_std_open_search(rw_regfs *vfs, const char *name, const char *mode, int32_t *fd)
{
    if (*name == '/' || frpc_mode_is_write(mode) || virtualFile(*vfs, name).data)
        return rw_regfs_fopen(vfs, name, mode, fd);
    for (auto *base : kRegSearchDirs) {
        char path[kRegistryPathBytes];
        if (snprintf(path, sizeof(path), "%s/%s", base, name) >= int(sizeof(path))) continue;
        const int rc = rw_regfs_fopen(vfs, path, mode, fd);
        if (rc != RW_LIN_ENOENT) return rc;
    }
    return RW_LIN_ENOENT;
}

int frpc_apps_std_stat_search(rw_regfs *vfs, const char *name, rw_apps_std_stat *out)
{
    rw_ext4_stat stat;
    int rc = rw_regfs_stat(vfs, name, stat);
    if (rc && *name != '/') {
        for (auto *base : kRegSearchDirs) {
            char path[kRegistryPathBytes];
            if (snprintf(path, sizeof(path), "%s/%s", base, name) >= int(sizeof(path))) continue;
            rc = rw_regfs_stat(vfs, path, stat);
            if (!rc) break;
        }
    }
    if (!rc) *out = {sizeof(*out), 0, stat.ino, stat.mode, stat.nlink, 0, stat.size,
                     stat.atime, 0, stat.mtime, 0, stat.ctime, 0};
    return rc;
}

bool frpc_apps_std_exists_probe(rw_regfs *vfs, const char *name, bool withEnv)
{
    rw_ext4_stat stat;
    rw_apps_std_stat wire;
    return withEnv ? frpc_apps_std_stat_search(vfs, name, &wire) == 0
                   : rw_regfs_stat(vfs, name, stat) == 0;
}

bool moduleMatches(const char *name, const char *module)
{
    const size_t len = strlen(module);
    for (; *name; ++name)
        if (strncmp(name, module, len) == 0) return true;
    return false;
}

static int
frpc_dispatch_remotectl(uint32_t sc, struct rw_frpc_arg *args)
{
    uint32_t mid = RW_FRPC_SC_METHOD(sc);
    uint32_t inb = RW_FRPC_SC_INBUFS(sc);
    uint32_t outb = RW_FRPC_SC_OUTBUFS(sc);

    if (mid == 0u) {
        /* apps_remotectl_open(name, &handle, dlerr, dlerrLen, &dl_nErr) */
        const uint8_t *pin;
        uint8_t *pout;
        const char *name = NULL;
        uint32_t name_len, dlerr_len;
        uint32_t h = 0u;
        int32_t dl_err = RW_AEE_SUCCESS;

        if (inb != 2u || outb != 2u || args[0].len < 8u || args[2].len < 8u) {
            return RW_AEE_EBADPARM;
        }
        pin = (const uint8_t *)args[0].ptr;
        pout = (uint8_t *)args[2].ptr;
        name_len = rd_le32(pin + 0u);
        dlerr_len = rd_le32(pin + 4u);
        if (!frpc_arg_cstr(&args[1], name_len, &name) || (uint64_t)dlerr_len > args[3].len) {
            return RW_AEE_EBADPARM;
        }
        if (moduleMatches(name, "apps_std")) {
            h = RW_FRPC_H_APPS_STD;
        } else if (moduleMatches(name, "apps_mem")) {
            h = RW_FRPC_H_APPS_MEM;
        } else if (moduleMatches(name, "adspmsgd_apps")) {
            h = RW_FRPC_H_ADSPMSGD;
        } else {
            dl_err = RW_AEE_ENOSUCHMOD;
            if (dlerr_len > 0u && args[3].ptr != NULL) {
                rw_copy_str((char *)args[3].ptr, "not found", dlerr_len);
            }
        }
        wr_le32(pout + 0u, h);
        wr_le32(pout + 4u, (uint32_t)dl_err);
        return RW_AEE_SUCCESS;
    }
    if (mid == 1u) {
        /* apps_remotectl_close(handle, dlerr, dlerrLen, &dl_nErr) */
        if (inb != 1u || outb != 2u || args[0].len < 8u || args[1].len < 4u) {
            return RW_AEE_EBADPARM;
        }
        wr_le32((uint8_t *)args[1].ptr, 0u);
        return RW_AEE_SUCCESS;
    }
    return RW_AEE_EUNSUPPORTED;
}
static void
frpc_pack_stat(uint8_t *dst, const struct rw_apps_std_stat *st)
{
    wr_le64(dst +  0u, st->tsz);
    wr_le64(dst +  8u, st->dev);
    wr_le64(dst + 16u, st->ino);
    wr_le32(dst + 24u, st->mode);
    wr_le32(dst + 28u, st->nlink);
    wr_le64(dst + 32u, st->rdev);
    wr_le64(dst + 40u, st->size);
    wr_le64(dst + 48u, (uint64_t)st->atime);
    wr_le64(dst + 56u, (uint64_t)st->atimensec);
    wr_le64(dst + 64u, (uint64_t)st->mtime);
    wr_le64(dst + 72u, (uint64_t)st->mtimensec);
    wr_le64(dst + 80u, (uint64_t)st->ctime);
    wr_le64(dst + 88u, (uint64_t)st->ctimensec);
}

static int
frpc_dispatch_apps_std(struct rw_regfs *vfs,
    uint32_t sc, struct rw_frpc_arg *args)
{
    uint32_t mid = RW_FRPC_SC_METHOD(sc);
    uint32_t inb = RW_FRPC_SC_INBUFS(sc);
    uint32_t outb = RW_FRPC_SC_OUTBUFS(sc);
    const uint8_t *pin;
    uint8_t *pout;

    if (vfs == NULL || inb < 1u || args[0].ptr == NULL) {
        return RW_AEE_EBADPARM;
    }
    pin = (const uint8_t *)args[0].ptr;
    pout = (outb >= 1u) ? (uint8_t *)args[inb].ptr : NULL;

    /* Extended method trampoline for methods >= 31 (fastrpc_apps_std_skel.c L1440) */
    if (mid == 31u) {
        uint32_t ext_mid;
        if (args[0].len < 4u) {
            return RW_AEE_EBADPARM;
        }
        ext_mid = rd_le32(pin + 0u);
        if (ext_mid == 31u) {
            /* apps_std_stat(name, &stat): in=2, out=1, primIn[0]=31, primIn[1]=nameLen, primROut=96B */
            const char *name = NULL;
            struct rw_apps_std_stat st;
            int rc;
            if (inb != 2u || outb != 1u || args[0].len < 8u || args[2].len < 96u || pout == NULL) {
                return RW_AEE_EBADPARM;
            }
            if (!frpc_arg_cstr(&args[1], rd_le32(pin + 4u), &name)) {
                return RW_AEE_EBADPARM;
            }
            rc = frpc_apps_std_stat_search(vfs, name, &st);
            if (rc == 0) {
                frpc_pack_stat(pout, &st);
            }
            return rc;
        }
        if (ext_mid == 32u) {
            /* apps_std_ftrunc(sin, offset): in=1, out=0, primIn[0]=32, primIn[1]=sin, primIn[2]=off */
            if (inb != 1u || outb != 0u || args[0].len < 12u) {
                return RW_AEE_EBADPARM;
            }
            return rw_regfs_ftrunc(vfs, (int32_t)rd_le32(pin + 4u), (int32_t)rd_le32(pin + 8u));
        }
        if (ext_mid == 33u) {
            /* apps_std_frename(old, new): in=3, out=0, primIn[0]=33, primIn[1]=oldLen, primIn[2]=newLen */
            const char *oldp = NULL, *newp = NULL;
            if (inb != 3u || outb != 0u || args[0].len < 12u) {
                return RW_AEE_EBADPARM;
            }
            if (!frpc_arg_cstr(&args[1], rd_le32(pin + 4u), &oldp) ||
                !frpc_arg_cstr(&args[2], rd_le32(pin + 8u), &newp)) {
                return RW_AEE_EBADPARM;
            }
            return rw_regfs_rename(vfs, oldp, newp);
        }
        if (ext_mid == 34u) {
            /*
             * apps_std_fopen_fd(name, mode, &fd, &len) (qualcomm/fastrpc apps_std_skel.c:530):
             *   in=3, out=1, primIn[0]=34, primIn[1]=nameLen, primIn[2]=modeLen, primROut={fd,len}
             * Missing RO files return ENOENT directly (matching apps_std_imp.c); existing files
             * return AEE_EUNSUPPORTED so DSP cleanly uses fopen/fread instead of FASTRPC_MAP_FD.
             */
            const char *name = NULL, *mode = NULL;
            if (inb != 3u || outb != 1u || args[0].len < 12u || args[3].len < 8u || pout == NULL) {
                return RW_AEE_EBADPARM;
            }
            if (!frpc_arg_cstr(&args[1], rd_le32(pin + 4u), &name) ||
                !frpc_arg_cstr(&args[2], rd_le32(pin + 8u), &mode)) {
                return RW_AEE_EBADPARM;
            }
            if (!frpc_mode_is_write(mode) && !frpc_apps_std_exists_probe(vfs, name, false)) {
                return RW_LIN_ENOENT;
            }
            return RW_AEE_EUNSUPPORTED;
        }
        if (ext_mid == 35u) {
            /* apps_std_fclose_fd(fd) (apps_std_skel.c:510): in=1, out=0, primIn={35, fd} */
            if (inb != 1u || outb != 0u || args[0].len < 8u) {
                return RW_AEE_EBADPARM;
            }
            return RW_AEE_EUNSUPPORTED;
        }
        if (ext_mid == 36u) {
            /*
             * apps_std_fopen_with_env_fd(env, delim, name, mode, &fd, &len) (apps_std_skel.c:471):
             *   in=5, out=1, primIn[0]=36, primIn[1..4]=str lens, primROut={fd,len}
             * Missing RO files (e.g. optional DSP .so) return ENOENT immediately; existing files
             * return AEE_EUNSUPPORTED so DSP falls back cleanly to fopen_with_env + fread.
             */
            const char *env = NULL, *delim = NULL, *name = NULL, *mode = NULL;
            if (inb != 5u || outb != 1u || args[0].len < 20u || args[5].len < 8u || pout == NULL) {
                return RW_AEE_EBADPARM;
            }
            if (!frpc_arg_cstr(&args[1], rd_le32(pin + 4u), &env) ||
                !frpc_arg_cstr(&args[2], rd_le32(pin + 8u), &delim) ||
                !frpc_arg_cstr(&args[3], rd_le32(pin + 12u), &name) ||
                !frpc_arg_cstr(&args[4], rd_le32(pin + 16u), &mode)) {
                return RW_AEE_EBADPARM;
            }
            (void)env;
            (void)delim;
            if (!frpc_mode_is_write(mode) && !frpc_apps_std_exists_probe(vfs, name, true)) {
                return RW_LIN_ENOENT;
            }
            return RW_AEE_EUNSUPPORTED;
        }
        return RW_AEE_EUNSUPPORTED;
    }

    switch (mid) {
    case 0u: { /* fopen(name, mode, &psout) */
        const char *name = NULL, *mode = NULL;
        int32_t fd = -1;
        int rc;
        if (inb != 3u || outb != 1u || args[0].len < 8u || args[3].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        if (!frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &name) ||
            !frpc_arg_cstr(&args[2], rd_le32(pin + 4u), &mode)) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_fopen(vfs, name, mode, &fd);
        if (rc == 0) {
            wr_le32(pout, (uint32_t)fd);
        }
        return rc;
    }
    case 1u: { /* freopen(sin, name, mode, &psout) */
        const char *name = NULL, *mode = NULL;
        int32_t fd = -1;
        int rc;
        if (inb != 3u || outb != 1u || args[0].len < 12u || args[3].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        if (!frpc_arg_cstr(&args[1], rd_le32(pin + 4u), &name) ||
            !frpc_arg_cstr(&args[2], rd_le32(pin + 8u), &mode)) {
            return RW_AEE_EBADPARM;
        }
        (void)rw_regfs_fclose(vfs, (int32_t)rd_le32(pin + 0u));
        rc = rw_regfs_fopen(vfs, name, mode, &fd);
        if (rc == 0) {
            wr_le32(pout, (uint32_t)fd);
        }
        return rc;
    }
    case 2u: /* fflush(sin) */
    case 23u: { /* fsync(sin) */
        int32_t pos = 0;
        if (inb != 1u || outb != 0u || args[0].len < 4u) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_ftell(vfs, (int32_t)rd_le32(pin + 0u), &pos);
    }
    case 3u: { /* fclose(sin) */
        if (inb != 1u || outb != 0u || args[0].len < 4u) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_fclose(vfs, (int32_t)rd_le32(pin + 0u));
    }
    case 4u: { /* fread(sin, buf, bufLen, &bytesRead, &bEOF) */
        uint32_t blen, nread = 0u;
        int32_t eof = 0;
        int rc;
        if (inb != 1u || outb != 2u || args[0].len < 8u || args[1].len < 8u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        blen = rd_le32(pin + 4u);
        if ((uint64_t)blen > args[2].len) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_fread(vfs, (int32_t)rd_le32(pin + 0u), (uint8_t *)args[2].ptr,
            blen, &nread, &eof);
        if (rc == 0) {
            wr_le32(pout + 0u, nread);
            wr_le32(pout + 4u, (uint32_t)eof);
        }
        return rc;
    }
    case 5u: { /* fwrite(sin, buf, bufLen, &bytesWritten, &bEOF) */
        uint32_t blen, nwr = 0u;
        int32_t eof = 0;
        int rc;
        if (inb != 2u || outb != 1u || args[0].len < 8u || args[2].len < 8u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        blen = rd_le32(pin + 4u);
        if ((uint64_t)blen > args[1].len) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_fwrite(vfs, (int32_t)rd_le32(pin + 0u), (const uint8_t *)args[1].ptr,
            blen, &nwr, &eof);
        if (rc == 0) {
            wr_le32(pout + 0u, nwr);
            wr_le32(pout + 4u, (uint32_t)eof);
        }
        return rc;
    }
    case 6u: { /* fgetpos(sin, pos, posLen, &posLenReq) */
        int32_t pos = 0;
        uint32_t plen;
        int rc;
        if (inb != 1u || outb != 2u || args[0].len < 8u || args[1].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        plen = rd_le32(pin + 4u);
        if ((uint64_t)plen > args[2].len) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_ftell(vfs, (int32_t)rd_le32(pin + 0u), &pos);
        if (rc == 0) {
            uint8_t tmp[8];
            wr_le64(tmp, (uint64_t)(uint32_t)pos);
            if (plen > 0u && args[2].ptr != NULL) {
                memcpy(args[2].ptr, tmp, (plen < 8u) ? plen : 8u);
            }
            wr_le32(pout, 8u);
        }
        return rc;
    }
    case 7u: { /* fsetpos(sin, pos, posLen) */
        uint32_t plen;
        uint64_t pval;
        if (inb != 2u || outb != 0u || args[0].len < 8u) {
            return RW_AEE_EBADPARM;
        }
        plen = rd_le32(pin + 4u);
        if (plen != 8u || args[1].len < 8u || args[1].ptr == NULL) {
            return RW_LIN_EBADF;
        }
        pval = rd_le64((const uint8_t *)args[1].ptr);
        if (pval > 0x7FFFFFFFULL) {
            return RW_LIN_EINVAL;
        }
        return rw_regfs_fseek(vfs, (int32_t)rd_le32(pin + 0u), (int32_t)pval, 0);
    }
    case 8u: { /* ftell(sin, &pos) */
        int32_t pos = 0;
        int rc;
        if (inb != 1u || outb != 1u || args[0].len < 4u || args[1].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_ftell(vfs, (int32_t)rd_le32(pin + 0u), &pos);
        if (rc == 0) {
            wr_le32(pout, (uint32_t)pos);
        }
        return rc;
    }
    case 9u: { /* fseek(sin, offset, whence) */
        if (inb != 1u || outb != 0u || args[0].len < 12u) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_fseek(vfs, (int32_t)rd_le32(pin + 0u),
            (int32_t)rd_le32(pin + 4u), (int32_t)rd_le32(pin + 8u));
    }
    case 10u: { /* flen(sin, &len64) */
        uint64_t fl = 0ULL;
        int rc;
        if (inb != 1u || outb != 1u || args[0].len < 4u || args[1].len < 8u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_flen(vfs, (int32_t)rd_le32(pin + 0u), &fl);
        if (rc == 0) {
            wr_le64(pout, fl);
        }
        return rc;
    }
    case 11u: { /* rewind(sin) */
        if (inb != 1u || outb != 0u || args[0].len < 4u) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_fseek(vfs, (int32_t)rd_le32(pin + 0u), 0, 0);
    }
    case 12u: { /* feof(sin, &bEOF) */
        int32_t eof = 0;
        int rc;
        if (inb != 1u || outb != 1u || args[0].len < 4u || args[1].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_feof(vfs, (int32_t)rd_le32(pin + 0u), &eof);
        if (rc == 0) {
            wr_le32(pout, (uint32_t)eof);
        }
        return rc;
    }
    case 13u: { /* ferror(sin, &err) */
        int32_t pos = 0;
        int rc;
        if (inb != 1u || outb != 1u || args[0].len < 4u || args[1].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_ftell(vfs, (int32_t)rd_le32(pin + 0u), &pos);
        if (rc == 0) {
            wr_le32(pout, 0u);
        }
        return rc;
    }
    case 14u: { /* clearerr(sin) */
        int32_t eof = 0;
        if (inb != 1u || outb != 0u || args[0].len < 4u) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_feof(vfs, (int32_t)rd_le32(pin + 0u), &eof);
    }
    case 15u: /* print_string(str) */
    case 18u: /* unsetenv(name) */
    case 30u: /* rmdir(name) */
        return (inb == 2u && outb == 0u && args[0].len >= 4u) ? 0 : RW_AEE_EBADPARM;
    case 16u: { /* getenv(name, val, valLen, &valLenReq) */
        const char *name = NULL;
        const char *val = NULL;
        uint32_t vlen;
        if (inb != 2u || outb != 2u || args[0].len < 8u || args[2].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        vlen = rd_le32(pin + 4u);
        if (!frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &name) || (uint64_t)vlen > args[3].len) {
            return RW_AEE_EBADPARM;
        }
        if (strcmp(name, "ADSP_LIBRARY_PATH") == 0 || strcmp(name, "DSP_LIBRARY_PATH") == 0) {
            val = "/vendor/etc/sensors;/vendor/etc/sensors/config;/odm/etc/sensors;/persist/sensors/registry";
        } else {
            return RW_LIN_ENOENT;
        }
        uint32_t req = (uint32_t)strlen(val) + 1u;
        wr_le32(pout, req);
        if (vlen > 0u && args[3].ptr != NULL) {
            rw_copy_str((char *)args[3].ptr, val, (vlen < req) ? vlen : req);
        }
        return 0;
    }
    case 17u: /* setenv(name, val, override) */
        return (inb == 3u && outb == 0u && args[0].len >= 12u) ? 0 : RW_AEE_EBADPARM;
    case 19u: { /* fopen_with_env(env, delim, name, mode, &psout) */
        const char *env = NULL, *delim = NULL, *name = NULL, *mode = NULL;
        int32_t fd = -1;
        int rc;
        if (inb != 5u || outb != 1u || args[0].len < 16u || args[5].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        if (!frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &env) ||
            !frpc_arg_cstr(&args[2], rd_le32(pin + 4u), &delim) ||
            !frpc_arg_cstr(&args[3], rd_le32(pin + 8u), &name) ||
            !frpc_arg_cstr(&args[4], rd_le32(pin + 12u), &mode)) {
            return RW_AEE_EBADPARM;
        }
        (void)env;
        (void)delim;
        rc = frpc_apps_std_open_search(vfs, name, mode, &fd);
        if (rc == 0) {
            wr_le32(pout, (uint32_t)fd);
        }
        return rc;
    }
    case 20u: { /* fgets(sin, buf, bufLen, &bEOF) */
        uint32_t blen;
        int32_t eof = 0;
        int rc;
        if (inb != 1u || outb != 2u || args[0].len < 8u || args[1].len < 4u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        blen = rd_le32(pin + 4u);
        if ((uint64_t)blen > args[2].len) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_fgets(vfs, (int32_t)rd_le32(pin + 0u), (uint8_t *)args[2].ptr, blen, &eof);
        if (rc == 0) {
            wr_le32(pout, (uint32_t)eof);
        }
        return rc;
    }
    case 21u: { /* get_search_paths_with_env(env, delim, paths[], pathsLen, &numPaths, &maxPathLen) */
        uint32_t plen, max_pl = 0u;
        const uint8_t *caps_buf;
        if (inb < 4u || outb < 1u || args[0].len < 12u || args[inb].len < 6u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        plen = rd_le32(pin + 8u);
        if ((uint64_t)plen * 4ULL > args[3].len || plen > outb - 1u) {
            return RW_AEE_EBADPARM;
        }
        caps_buf = (const uint8_t *)args[3].ptr;
        for (uint32_t i = 0u; i < sizeof(kRegSearchDirs) / sizeof(*kRegSearchDirs); i++) {
            uint32_t slen = (uint32_t)strlen(kRegSearchDirs[i]) + 1u;
            if (slen > max_pl) {
                max_pl = slen;
            }
            if (i < plen && caps_buf != NULL && args[inb + 1u + i].ptr != NULL) {
                uint32_t cap_i = rd_le32(caps_buf + (size_t)i * 4u);
                if ((uint64_t)cap_i > args[inb + 1u + i].len) {
                    cap_i = (uint32_t)args[inb + 1u + i].len;
                }
                if (cap_i > 0u) {
                    rw_copy_str((char *)args[inb + 1u + i].ptr, kRegSearchDirs[i], cap_i);
                }
            }
        }
        wr_le32(pout + 0u, sizeof(kRegSearchDirs) / sizeof(*kRegSearchDirs));
        wr_le16(pout + 4u, (uint16_t)max_pl);
        return 0;
    }
    case 22u: { /* fileExists(path, &exists) */
        const char *path = NULL;
        uint8_t exists = 0u;
        int rc;
        if (inb != 2u || outb != 1u || args[0].len < 4u || args[2].len < 1u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        if (!frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &path)) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_file_exists(vfs, path, &exists);
        if (rc == 0) {
            pout[0] = exists;
        }
        return rc;
    }
    case 24u: { /* fremove(name) */
        const char *name = NULL;
        if (inb != 2u || outb != 0u || args[0].len < 4u ||
            !frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &name)) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_remove(vfs, name);
    }
    case 25u: /* fdopen_decrypt */
        return RW_AEE_EUNSUPPORTED;
    case 26u: { /* opendir(name, &dir) */
        const char *name = NULL;
        uint64_t dh = 0ULL;
        int rc;
        if (inb != 2u || outb != 1u || args[0].len < 4u || args[2].len < 8u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        if (!frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &name)) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_opendir(vfs, name, &dh);
        if (rc == 0) {
            wr_le64(pout, dh);
        }
        return rc;
    }
    case 27u: { /* closedir(&dir) */
        if (inb != 1u || outb != 0u || args[0].len < 8u) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_closedir(vfs, rd_le64(pin));
    }
    case 28u: { /* readdir(&dir, &dirent, &bEOF) */
        int32_t ino = 0, eof = 1;
        char ename[255];
        int rc;
        if (inb != 1u || outb != 1u || args[0].len < 8u || args[1].len < 264u || pout == NULL) {
            return RW_AEE_EBADPARM;
        }
        rc = rw_regfs_readdir(vfs, rd_le64(pin), &ino, ename, &eof);
        if (rc == 0) {
            memset(pout, 0, 264u);
            wr_le32(pout + 0u, (uint32_t)ino);
            memcpy(pout + 4u, ename, 255u);
            wr_le32(pout + 260u, (uint32_t)eof);
        }
        return rc;
    }
    case 29u: { /* mkdir(name, mode) */
        const char *name = NULL;
        if (inb != 2u || outb != 0u || args[0].len < 8u ||
            !frpc_arg_cstr(&args[1], rd_le32(pin + 0u), &name)) {
            return RW_AEE_EBADPARM;
        }
        return rw_regfs_mkdir(vfs, name, (int32_t)rd_le32(pin + 4u));
    }
    default:
        return RW_AEE_EUNSUPPORTED;
    }
}

using namespace XuanyuanAudioSmmu;
constexpr int32_t kFastRpcClientId = 1;
constexpr uint64_t kAppsSmmu = 0x15000000, kFastRpcIova = 0xeb700000;
constexpr uint64_t kFastRpcDspBase = (3ULL << 32) | kFastRpcIova;
constexpr unsigned kSmmuBytes = 0x100000, kFastRpcBank = 78;
constexpr unsigned kControlBytes = 64 * 1024, kListenerBytes = 128 * 1024;
constexpr unsigned kDmaBytes = kControlBytes + kListenerBytes;
constexpr unsigned kPage = 4096, kTablePages = 4, kTableBytes = kTablePages * kPage;
constexpr uint32_t kSmmuOwner = 0x58534e53; // XSNS
constexpr uint16_t kFastRpcStreams[] = {0x1003, 0x1083, 0x1043, 0x1063};
static_assert(sizeof(kFastRpcStreams) / sizeof(*kFastRpcStreams) == MaxStreams);
static_assert((kFastRpcIova >> 21) == ((kFastRpcIova + kDmaBytes - 1) >> 21));
static_assert(kFastRpcIova >= 0xeb68c000 && kFastRpcIova + kDmaBytes <= 0xeb7c0000);

struct DmaMemory {
    DmaDomain domain;
    ArmSmmu4KMmio regs;
    ArmSmmu4KIo io;
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KRange range;
    ArmSmmu4KContextConfig context;
    IOMemoryMap *map;
    IOBufferMemoryDescriptor *payload, *table;
    uint8_t *base;
};

template <class Packet, unsigned Depth>
struct PacketQueue {
    Packet packets[Depth];
    unsigned head, count;
    Packet *front() { return count ? &packets[head] : nullptr; }
    Packet *reserve() { return count < Depth ? &packets[(head + count) % Depth] : nullptr; }
    void commit() { ++count; }
    void pop() { head = (head + 1) % Depth; --count; }
    void clear() { head = count = 0; }
};

struct QrtrRx {
    uint32_t bytes;
    uint8_t data[4096];
};
struct PendingTx {
    XuanyuanSensorTx packet;
    uint32_t endpointGeneration; // For QMI data; zero for QRTR control.
    int8_t configSensor;
    uint16_t configTxn;
};
struct ConfigTx {
    uint32_t endpoint;
    uint16_t txn;
    bool sent;
};
enum SensorKind : unsigned { Accel, Gyro, Als, Prox, Mag, Resampler, Registry, Pressure, AlsStream, SensorCount };
static_assert(Pressure == 7);
constexpr unsigned kBaseSensorCount = 8;
constexpr unsigned kMaxAlsCandidates = 6;
struct InvokeSlot {
    uint64_t context;
    int32_t result;
    bool pending, done, mayBeInFlight, sent;
};
struct SharedState {
    IOSimpleLock *lock;
    XuanyuanSensorSnapshot diag;
    uint32_t sampleSeq;
    uint64_t lastTimestampAbs;
    int32_t overrideAccelMg[3];
    uint32_t overrideAlsMlux;
    uint8_t overrideMask, overrideOrient, overrideProxNear;
    PacketQueue<QrtrRx, 24> rx;
    PacketQueue<PendingTx, 24> qrtrTx;
    PacketQueue<PendingTx, 4> rpcTx;
    InvokeSlot calls[2];
    ConfigTx configTx[SensorCount];
    uint32_t frpcGeneration, qrtrGeneration, endpointGeneration, sequence;
    bool magEnabled, pressureEnabled, magLogged, pressureLogged;
    bool gyroEnabled, gyroOverride, proxEnabled, proxWake, listenerRunning, domainApi, dspStopped;
    uint32_t alsStreamSamples, alsOnChangeSamples, alsCandCount;
    int32_t alsStreamMlux, alsOnChangeMlux;
};

// Call with SensorLock held.
void markSample(SharedState &shared)
{
    ++shared.sampleSeq;
    shared.lastTimestampAbs = mach_absolute_time();
}

enum class SensorRequest { None, Enable, Disable };
struct Sensor {
    rw_ssc_suid id;
    unsigned lookupAttempts;
    uint64_t lookupAt, attrAt, configAt, sampleDeadline;
    rw_ssc_attr_info attr;
    bool gotAttr, subscribed, enableSent, rejectedResampler, usingResampler, wake;
    bool replaceSuid;
    rw_ssc_suid replacement;
    uint32_t samplesAtEnable;
    uint16_t configTxn;
    SensorRequest pending;
};

struct AlsCandidate {
    rw_ssc_suid id;
    uint64_t attrAt;
    bool gotAttr;
    rw_ssc_attr_info attr;
};

struct SscState {
    Sensor sensors[SensorCount];
    AlsCandidate alsCands[kMaxAlsCandidates];
    unsigned alsCandCount;
    bool alsStreamIsBack = false;
    uint32_t alsStreamMinRateMhz = 0;
    bool alsStreamLoggedFirst = false;
    uint32_t node, port, epoch, endpoint, helloNode, suidMask;
    uint16_t transaction;
    unsigned orientation, candidate, candidateSamples;
    uint64_t gyroStopAt, candidateSince;
    uint32_t gyroStartSamples;
    bool gyroProbed, registryReady;
};

constexpr unsigned kReverseBufferBytes = 32768;
struct SensorRuntime {
    SharedState shared;
    SscState ssc;
    rw_regfs registry;
    DmaMemory dma;
    QrtrRx activeRx;
    uint8_t reverseIn[kReverseBufferBytes];
    uint8_t reverseOut[kReverseBufferBytes];
};

SensorRuntime *gRuntime;

enum StartState : uint32_t { Starting = 1, Ready, Failed };
uint32_t startState;

bool started() { return __atomic_load_n(&startState, __ATOMIC_ACQUIRE) == Ready; }

class SmmuLease {
public:
    SmmuLease()
    {
        for (unsigned i = 0; i < 10000; ++i) {
            if (!sm8750_smmu_configuration_take(kSmmuOwner)) { held = true; break; }
            IODelay(1);
        }
    }
    ~SmmuLease()
    {
        if (held && sm8750_smmu_configuration_give(kSmmuOwner))
            kprintf("XGPU XSNS lost SMMU configuration lease\n");
    }
    bool held = false;
};

void syncCache(const void *buffer, size_t bytes, bool invalidate)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(buffer);
    for (uintptr_t p = start & ~(line - 1); p < start + bytes; p += line) {
        if (invalidate) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        else __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void releaseDmaBuffer(IOBufferMemoryDescriptor *descriptor)
{
    if (descriptor) {
        descriptor->complete();
        descriptor->release();
    }
}

IOBufferMemoryDescriptor *allocDmaBuffer(unsigned bytes, uint64_t &physical)
{
    constexpr uint64_t limit = 1ULL << 36;
    constexpr auto flags = IOOptionBits(kIODirectionInOut) |
                           kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone;
    auto *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, flags, bytes, (limit - 1) & ~(uint64_t(kPage) - 1));
    if (!md) return nullptr;
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        return nullptr;
    }
    IOByteCount contiguous = 0;
    const uint64_t address = md->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    if (!address || (address & (kPage - 1)) || address >= limit ||
        bytes > limit - address || contiguous < bytes || !md->getBytesNoCopy()) {
        releaseDmaBuffer(md);
        return nullptr;
    }
    physical = address;
    return md;
}

void freeDma()
{
    auto &dma = gRuntime->dma;
    releaseDmaBuffer(dma.payload);
    releaseDmaBuffer(dma.table);
    if (dma.map) dma.map->release();
    dma = {};
}

ArmSmmu4KStatus auditDma()
{
    auto &dma = gRuntime->dma;
    const auto *table = static_cast<const uint64_t *>(dma.table->getBytesNoCopy());
    ArmSmmu4KTableMemory memory = {1, {{table, dma.config.table_physical, kTablePages}, {}}};
    unsigned char visited[kTablePages] = {};
    const ArmSmmu4KAuditRegion region = {
        &dma.range, 1, kTablePages, kTableBytes / sizeof(uint64_t), visited, kTablePages
    };
    ArmSmmu4KAuditConfig audit = {{}, &region, nullptr};
    auto rc = ArmSmmu4KBindTableMemory(&memory, &audit.io);
    if (rc) return rc;
    ArmSmmu4KAuditResult result = {};
    rc = ArmSmmu4KObserveAuditedContext(&dma.io, kFastRpcBank, &dma.context, &audit, &result);
    if (rc) return rc;
    return result.complete && result.lower.leaf_pages == kDmaBytes / kPage
        ? ArmSmmu4KSuccess : ArmSmmu4KStateMismatch;
}

ArmSmmu4KStatus prepareDma()
{
    auto &dma = gRuntime->dma;
    if (dma.domain.phase == DmaPhase::Active) return ArmSmmu4KSuccess;
    if (dma.domain.phase != DmaPhase::New) return ArmSmmu4KStateMismatch;
    auto *regs = IODeviceMemory::withRange(kAppsSmmu, kSmmuBytes);
    dma.map = regs ? regs->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (regs) regs->release();
    if (!dma.map) return ArmSmmu4KIoError;
    dma.regs = {reinterpret_cast<volatile unsigned char *>(dma.map->getVirtualAddress()), kSmmuBytes};
    auto rc = ArmSmmu4KBindMmio(&dma.regs, &dma.io);
    uint64_t bufferPa = 0, tablePa = 0;
    if (!rc) {
        dma.payload = allocDmaBuffer(kDmaBytes, bufferPa);
        dma.table = allocDmaBuffer(kTableBytes, tablePa);
        if (!dma.payload || !dma.table) rc = ArmSmmu4KCapacity;
    }
    if (!rc) {
        dma.base = static_cast<uint8_t *>(dma.payload->getBytesNoCopy());
        bzero(dma.base, kDmaBytes);
        syncCache(dma.base, kDmaBytes, false);
        auto *table = static_cast<uint64_t *>(dma.table->getBytesNoCopy());
        dma.range = {kFastRpcIova, bufferPa, kDmaBytes, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
        dma.config = {32, 36, tablePa, kDmaBytes / kPage};
        rc = ArmSmmu4KBuild(&dma.config, &dma.range, 1, table, kTablePages, &dma.tables);
        if (!rc) syncCache(table, kTableBytes, false);
        dma.context.lower = &dma.config;
        dma.context.lower_tables = &dma.tables;
        dma.context.coherent_walk = 1;
    }
    if (!rc) {
        SmmuLease lease;
        rc = lease.held ? planDma(dma.io, kFastRpcBank, kFastRpcStreams, MaxStreams, dma.domain.plan)
                        : ArmSmmu4KBusy;
        if (!rc) rc = stageFaultRoutes(dma.io, dma.domain.plan);
        if (!rc) {
            dma.domain.phase = DmaPhase::Parked;
            rc = activateDma(dma.io, dma.domain, dma.context);
        }
        if (!rc) {
            rc = auditDma();
            if (rc) (void)parkDma(dma.io, dma.domain, dma.context); // No invoke has been sent.
        }
    }
    if (rc && (dma.domain.phase == DmaPhase::New || dma.domain.phase == DmaPhase::Parked))
        freeDma();
    return rc;
}

bool pollDmaFault()
{
    auto &dma = gRuntime->dma;
    uint32_t fsr = 0;
    const auto cb = dma.domain.plan.context;
    if (!cb || dma.io.read32(dma.io.cookie, cb + 0x58, &fsr) || !(fsr & ContextFault))
        return false;
    uint64_t far = 0;
    (void)dma.io.read64(dma.io.cookie, cb + 0x60, &far);
    kprintf("XGPU XSNS SMMU bank=%u fsr=0x%x far=0x%llx\n", kFastRpcBank, fsr, far);
    return true;
}

class SensorLock {
public:
    SensorLock() { IOSimpleLockLock(gRuntime->shared.lock); }
    ~SensorLock() { IOSimpleLockUnlock(gRuntime->shared.lock); }
    SensorLock(const SensorLock &) = delete;
    SensorLock &operator=(const SensorLock &) = delete;
};

void sensorError()
{
    auto &shared = gRuntime->shared;
    SensorLock lock;
    ++shared.diag.err;
}

uint64_t nowMs()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / NSEC_PER_MSEC;
}

void waitForSensorWork(void *event, unsigned ms)
{
    if (assert_wait_timeout(event, THREAD_UNINT, ms, NSEC_PER_MSEC) == THREAD_WAITING)
        thread_block(THREAD_CONTINUE_NULL);
}

bool rpcLink(uint32_t epoch)
{
    auto &shared = gRuntime->shared;
    SensorLock lock;
    return shared.diag.glink_frpc_up && shared.frpcGeneration == epoch;
}

void dropStaleRpcTx()
{
    auto &shared = gRuntime->shared;
    // Called on the ADSP thread from take/finish, under the spin lock.
    while (const auto *tx = shared.rpcTx.front()) {
        const uint64_t ctx = rd_le64(tx->packet.data + 8);
        const auto &slot = shared.calls[((ctx >> 8) & 0xff) == 2];
        if (slot.pending && slot.context == ctx) break;
        shared.rpcTx.pop();
    }
}

int invoke(unsigned slotIndex, uint32_t epoch, bool kernel, uint32_t handle, uint32_t scalars,
           rw_frpc_arg *args, unsigned count, unsigned timeoutMs)
{
    auto &shared = gRuntime->shared;
    auto &dma = gRuntime->dma;
    const unsigned offset = slotIndex ? kControlBytes : 0;
    const unsigned capacity = slotIndex ? kListenerBytes : kControlBytes;
    auto *buffer = dma.base + offset;
    auto &slot = shared.calls[slotIndex];
    const uint64_t dsp = kFastRpcDspBase + offset;
    uint32_t argOffsets[RW_FRPC_MAX_ARGS];
    size_t bytes = 0;
    {
        SensorLock lock;
        if (!shared.diag.glink_frpc_up || epoch != shared.frpcGeneration) return -ENOTCONN;
        if (slot.mayBeInFlight) return -EBUSY;
    }
    if (rw_frpc_pack_invoke_buf(scalars, args, count, buffer, capacity, dsp, argOffsets, &bytes))
        return -EINVAL;
    syncCache(buffer, bytes, false);
    {
        SensorLock lock;
        if (!shared.diag.glink_frpc_up || epoch != shared.frpcGeneration) return -ENOTCONN;
        auto *tx = shared.rpcTx.reserve();
        if (!tx) return -EAGAIN;
        if (++shared.sequence == 0) ++shared.sequence;
        const uint64_t ctx = (uint64_t(shared.sequence) << 16) |
                             (uint64_t(slotIndex + 1) << 8) | RW_FRPC_SENSORS_PD;
        slot = {ctx, 0, true, false, false, false};
        const rw_frpc_msg msg = {kernel ? 0 : kFastRpcClientId, slotIndex ? 102 : 101,
                                 ctx, handle, scalars, dsp, bytes};
        tx->packet.bytes = sizeof(msg);
        memcpy(tx->packet.data, &msg, sizeof(msg));
        shared.rpcTx.commit();
    }
    uint64_t deadline = UINT64_MAX;
    for (;;) {
        bool done;
        int32_t result;
        {
            SensorLock lock;
            done = slot.done;
            result = slot.result;
            const bool down = !shared.diag.glink_frpc_up || epoch != shared.frpcGeneration;
            const uint64_t time = nowMs();
            if (slot.sent && timeoutMs && deadline == UINT64_MAX) deadline = time + timeoutMs;
            if (!done && (down || time >= deadline)) {
                slot.pending = false;
                return down ? -ENOTCONN : -ETIMEDOUT;
            }
            if (done) slot.pending = false;
        }
        if (done) {
            if (RW_FRPC_SC_OUTBUFS(scalars) && result == 0) {
                syncCache(buffer, bytes, true);
                if (!rw_frpc_unpack_invoke_buf(scalars, args, count, buffer, bytes, argOffsets)) return -EIO;
            }
            return result;
        }
        if (pollDmaFault()) {
            SensorLock lock;
            slot.pending = false;
            return -EIO;
        }
        waitForSensorWork(&slot, slotIndex && !timeoutMs ? 250 : 25);
    }
}

int reverseCall(uint32_t handle, uint32_t scalars, size_t bytes, size_t &reply)
{
    auto &registry = gRuntime->registry;
    auto &reverseIn = gRuntime->reverseIn;
    auto &reverseOut = gRuntime->reverseOut;
    rw_frpc_arg args[RW_FRPC_MAX_ARGS];
    int rc = rw_frpc_sbuf_unpack_in(reverseIn, bytes, scalars, args, RW_FRPC_MAX_ARGS);
    if (rc) return rc;
    rc = rw_frpc_sbuf_pack_out_prepare(reverseOut, sizeof(reverseOut), scalars, args, RW_FRPC_MAX_ARGS, &reply);
    if (rc) return rc;
    switch (handle) {
    case RW_FRPC_H_REMOTECTL: return frpc_dispatch_remotectl(scalars, args);
    case RW_FRPC_H_APPS_STD: return frpc_dispatch_apps_std(&registry, scalars, args);
    case RW_FRPC_H_APPS_MEM: return RW_AEE_EUNSUPPORTED; // DSP uses the fopen/fread fallback.
    case RW_FRPC_H_ADSPMSGD: return RW_AEE_SUCCESS;
    default: return RW_AEE_ENOSUCHMOD;
    }
}

void fastRpcListener(void *parameter, wait_result_t)
{
    auto &shared = gRuntime->shared;
    auto &reverseIn = gRuntime->reverseIn;
    auto &reverseOut = gRuntime->reverseOut;
    thread_set_thread_name(current_thread(), "xuanyuan-frpc-listener");
    const uint32_t epoch = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(parameter));
    bool domain = true;
    auto call = [&](uint32_t mid, unsigned in, unsigned out, rw_frpc_arg *args, unsigned timeout) {
        return invoke(1, epoch, false, domain ? RW_FRPC_LISTENER1_HANDLE : RW_FRPC_LISTENER_HANDLE,
                      RW_FRPC_SCALARS(mid, in, out), args, in + out, timeout);
    };
    int rc = call(5, 0, 0, nullptr, 3000);
    if (rc && rpcLink(epoch)) {
        domain = false;
        rc = call(3, 0, 0, nullptr, 3000);
    }
    {
        SensorLock lock;
        shared.domainApi = domain;
        shared.diag.frpc_init2_rc = rc;
        shared.diag.frpc_listener_ok = rc == 0;
    }
    thread_wakeup(&shared.frpcGeneration);
    uint32_t context = 0;
    int32_t result = 0;
    size_t reply = 0;
    while (!rc && rpcLink(epoch)) {
        uint8_t input[16], output[16];
        wr_le32(input, context);
        wr_le32(input + 4, static_cast<uint32_t>(result));
        wr_le32(input + 8, static_cast<uint32_t>(reply));
        wr_le32(input + 12, sizeof(reverseIn));
        rw_frpc_arg args[] = {
            {input, sizeof(input)}, {reverseOut, reply}, {output, sizeof(output)}, {reverseIn, sizeof(reverseIn)}
        };
        rc = call(domain ? 6 : 4, 2, 2, args, 0);
        if (rc == 46) { // AEE_EINTERRUPTED
            context = 0;
            result = -1;
            reply = 0;
            rc = 0;
            continue;
        }
        if (rc || !rpcLink(epoch)) break;
        context = rd_le32(output);
        const uint32_t handle = rd_le32(output + 4), scalars = rd_le32(output + 8);
        const uint32_t bytes = rd_le32(output + 12);
        reply = 0;
        result = bytes > sizeof(reverseIn) ? RW_AEE_ENOMEMORY : reverseCall(handle, scalars, bytes, reply);
        {
            SensorLock lock;
            ++shared.diag.frpc_rev_calls;
        }
    }
    if (rc && rc != -ENOTCONN) {
        sensorError();
        kprintf("XGPU XSNS listener rc=0x%x\n", static_cast<unsigned>(rc));
    }
    {
        SensorLock lock;
        shared.diag.frpc_listener_ok = 0;
        shared.listenerRunning = false;
    }
    thread_wakeup(&shared.frpcGeneration);
}

int registerListener(uint32_t epoch, bool domain)
{
    char uri[] =
        "file:///libadsp_default_listener1_skel.so?adsp_default_listener1_skel_handle_invoke&_modver=1.0&_dom=adsp";
    char legacy[] = "adsp_default_listener";
    char error[128];
    uint8_t input[8], output[8];
    const unsigned len = domain ? sizeof(uri) : sizeof(legacy);
    const unsigned mid = domain ? 2 : 0;
    wr_le32(input, len);
    wr_le32(input + 4, sizeof(error));
    rw_frpc_arg args[] = {{input, sizeof(input)}, {domain ? uri : legacy, len},
                         {output, sizeof(output)}, {error, sizeof(error)}};
    const int rc = invoke(0, epoch, false, domain ? RW_FRPC_REMOTECTL1_HANDLE : RW_FRPC_REMOTECTL_HANDLE,
                          RW_FRPC_SCALARS(mid, 2, 2), args, 4, 4000);
    if (rc) return rc;
    const int32_t loaderError = rd_le32(output + 4);
    const uint32_t handle = rd_le32(output);
    if (loaderError || !handle) return loaderError ? loaderError : -ENOENT;
    return invoke(0, epoch, false, handle, RW_FRPC_SCALARS(mid, 0, 0), nullptr, 0, 4000);
}

int readPersist(void *, uint64_t off, void *data, uint64_t bytes)
{
    return xuanyuan_persist_read(off, data, bytes);
}

void fastRpcControl(void *, wait_result_t)
{
    auto &shared = gRuntime->shared;
    auto &registry = gRuntime->registry;
    auto &dma = gRuntime->dma;
    thread_set_thread_name(current_thread(), "xuanyuan-frpc-ctrl");
    uint32_t attempted = 0, mountErrorEpoch = 0;
    uint32_t retryEpoch = 0, retryCount = 0;
    bool attachTimedOut = false;
    for (;;) {
        uint32_t epoch;
        bool up, snsFound, listener, stopped;
        {
            SensorLock lock;
            up = shared.diag.glink_frpc_up;
            snsFound = shared.diag.qrtr_sns_found;
            epoch = shared.frpcGeneration;
            listener = shared.listenerRunning;
            stopped = shared.dspStopped;
        }
        if (epoch != retryEpoch) {
            retryEpoch = epoch;
            retryCount = 0;
            attachTimedOut = false;
        }
        if (stopped && !listener) {
            for (auto &file : registry.files) clearOverlay(file);
            bzero(&registry, sizeof(registry));
            if (dma.domain.phase == DmaPhase::Active) {
                SmmuLease lease;
                if (!lease.held) {
                    waitForSensorWork(&shared.frpcGeneration, 25);
                    continue;
                }
                if (!parkDma(dma.io, dma.domain, dma.context)) freeDma();
                else sensorError();
            }
            SensorLock lock;
            shared.diag.frpc_smmu_ok = 0;
            shared.calls[0] = shared.calls[1] = {};
            shared.dspStopped = false;
        }
        if (stopped || !up || !snsFound || listener || epoch == attempted) {
            waitForSensorWork(&shared.frpcGeneration, 250);
            continue;
        }
        if (!registry.disk.mounted) {
            uint64_t blocks;
            if (!xuanyuan_persist_open(&blocks) || !rw_ext4_mount(&registry.disk, readPersist, nullptr) ||
                registry.disk.blocks_count > blocks * kPage / registry.disk.block_size) {
                registry.disk.mounted = false;
                if (mountErrorEpoch != epoch) {
                    mountErrorEpoch = epoch;
                    sensorError();
                    kprintf("XGPU XSNS persist ext4 mount pending epoch=%u\n", epoch);
                }
                // Storage can come up after the DSP.
                waitForSensorWork(&shared.frpcGeneration, 500);
                continue;
            }
            indexPersist(registry);
        }
        int rc = prepareDma();
        {
            SensorLock lock;
            shared.diag.frpc_smmu_ok = rc == 0;
            shared.diag.frpc_init2_rc = -EINPROGRESS;
            shared.diag.frpc_reg_rc = -EINPROGRESS;
        }
        if (!rc) {
            if (attachTimedOut) {
                // The timed-out request can still own the DMA slot until its reply arrives.
                SensorLock lock;
                if (shared.calls[0].mayBeInFlight) rc = -ETIMEDOUT;
            }
            if (!rc) {
                int32_t client = kFastRpcClientId;
                rw_frpc_arg arg = {&client, sizeof(client)};
                rc = invoke(0, epoch, true, RW_FRPC_INIT_HANDLE,
                            RW_FRPC_SCALARS(RW_FRPC_RMID_INIT_ATTACH, 1, 0), &arg, 1, 5000);
            }
            attachTimedOut = rc == -ETIMEDOUT;
            if ((rc == static_cast<int>(RW_DSP_AEE_EBADITEM) || attachTimedOut || rc == -EAGAIN) &&
                retryCount < 20) {
                {
                    SensorLock lock;
                    if (epoch == shared.frpcGeneration) shared.diag.frpc_reg_rc = rc;
                }
                if (++retryCount == 1)
                    kprintf("XGPU XSNS FastRPC attach retry epoch=%u try=%u rc=0x%x\n",
                            epoch, retryCount, static_cast<unsigned>(rc));
                waitForSensorWork(&shared.frpcGeneration, 500);
                continue;
            }
        }
        attempted = epoch;
        if (!rc) {
            {
                SensorLock lock;
                shared.listenerRunning = true;
            }
            thread_t thread = THREAD_NULL;
            if (kernel_thread_start(fastRpcListener, reinterpret_cast<void *>(uintptr_t(epoch)), &thread) == KERN_SUCCESS) {
                thread_deallocate(thread);
                bool ready = false, domain = false;
                while (rpcLink(epoch)) {
                    {
                        SensorLock lock;
                        ready = shared.diag.frpc_listener_ok;
                        domain = shared.domainApi;
                        if (ready || !shared.listenerRunning) break;
                    }
                    waitForSensorWork(&shared.frpcGeneration, 25);
                }
                rc = ready ? registerListener(epoch, domain) : -EIO;
                if (ready && rc && domain && rpcLink(epoch)) rc = registerListener(epoch, false);
            } else {
                SensorLock lock;
                shared.listenerRunning = false;
                rc = -ENXIO;
            }
        }
        {
            SensorLock lock;
            if (epoch == shared.frpcGeneration) shared.diag.frpc_reg_rc = rc;
        }
        if (rc) sensorError();
        kprintf("XGPU XSNS FastRPC epoch=%u rc=0x%x\n", epoch, static_cast<unsigned>(rc));
    }
}

constexpr uint32_t kQrtrNode = 1, kControlPort = 0xfffffffe, kSensorPort = 0x101;
enum QrtrType : uint32_t { Data = 1, Hello = 2, Bye = 3, NewServer = 4, DelServer = 5, ResumeTx = 7 };
struct QrtrHeader {
    uint32_t type, srcNode, srcPort, confirm, bytes, dstNode, dstPort;
    unsigned headerBytes;
};

bool decodeQrtr(const QrtrRx &packet, QrtrHeader &header)
{
    const auto *p = packet.data;
    if (packet.bytes >= 32 && rd_le32(p) == 1) {
        header = {rd_le32(p + 4), rd_le32(p + 8), rd_le32(p + 12), rd_le32(p + 16),
                  rd_le32(p + 20), rd_le32(p + 24), rd_le32(p + 28), 32};
    } else if (packet.bytes >= 16 && p[0] == 3) {
        header = {p[1], rd_le16(p + 8), rd_le16(p + 10), uint32_t(p[2] & 1),
                  rd_le32(p + 4), rd_le16(p + 12), rd_le16(p + 14), unsigned(16 + p[3])};
    } else {
        return false;
    }
    if (header.srcPort == 0xfffe) header.srcPort = kControlPort;
    if (header.dstPort == 0xfffe) header.dstPort = kControlPort;
    return header.headerBytes <= packet.bytes && header.bytes <= packet.bytes - header.headerBytes;
}

bool queueQrtr(uint32_t type, uint32_t src, uint32_t node, uint32_t dst,
               const void *body, uint32_t length, uint32_t linkEpoch, uint32_t endpoint = 0,
               int8_t configSensor = -1, uint16_t configTxn = 0)
{
    auto &shared = gRuntime->shared;
    const uint32_t aligned = (length + 3) & ~3u;
    if (aligned + 32 > XuanyuanSensorTxBytes) return false;
    SensorLock lock;
    if (!shared.diag.glink_ipcrtr_up || shared.qrtrGeneration != linkEpoch) return false;
    auto *tx = shared.qrtrTx.reserve();
    if (!tx) return false;
    tx->endpointGeneration = endpoint;
    tx->configSensor = configSensor;
    tx->configTxn = configTxn;
    auto *p = tx->packet.data;
    wr_le32(p, 1);
    wr_le32(p + 4, type);
    wr_le32(p + 8, kQrtrNode);
    wr_le32(p + 12, src);
    wr_le32(p + 16, 0);
    wr_le32(p + 20, length);
    wr_le32(p + 24, node);
    wr_le32(p + 28, dst);
    memcpy(p + 32, body, length);
    bzero(p + 32 + length, aligned - length);
    tx->packet.bytes = 32 + aligned;
    shared.qrtrTx.commit();
    return true;
}

bool queueControl(QrtrType type, uint32_t src, uint32_t node, uint32_t dst,
                  uint32_t clientNode, uint32_t clientPort, uint32_t epoch)
{
    uint32_t control[5] = {type, clientNode, clientPort, 0, 0};
    return queueQrtr(type, src, node, dst, control, sizeof(control), epoch);
}

constexpr const char *kSensorTypes[SensorCount] = {
    "accel", "gyro", "ambient_light", "proximity", "mag", "resampler", "registry", "pressure", "ambient_light_strm"
};
constexpr const char *kAlsFallbackTypes[] = {
    "ambient_light_strm", "ambient_light_cal_strm", "ambient_light_back", "ambient_light_back_strm"
};
constexpr rw_ssc_suid kLookup = {RW_SSC_SUID_LOOKUP_LOW, RW_SSC_SUID_LOOKUP_HIGH};
bool equalSuid(rw_ssc_suid a, rw_ssc_suid b) { return a.low == b.low && a.high == b.high; }
bool validSuid(rw_ssc_suid id) { return id.low || id.high; }

void publishEndpoint(uint32_t node, uint32_t port)
{
    auto &shared = gRuntime->shared;
    auto &ssc = gRuntime->ssc;
    // Running on the SSC thread. Drop state from the old endpoint even when
    // the replacement advertises the same node and port.
    bzero(ssc.sensors, sizeof(ssc.sensors));
    bzero(ssc.alsCands, sizeof(ssc.alsCands));
    ssc.alsCandCount = 0;
    ssc.alsStreamIsBack = false;
    ssc.alsStreamMinRateMhz = 0;
    ssc.alsStreamLoggedFirst = false;
    ssc.node = node;
    ssc.port = port;
    ssc.suidMask = 0;
    ssc.orientation = 1;
    ssc.candidate = ssc.candidateSamples = 0;
    ssc.gyroStopAt = 0;
    ssc.gyroProbed = false;
    ssc.registryReady = false;
    bool online = false;
    {
        SensorLock lock;
        if (++shared.endpointGeneration == 0) ++shared.endpointGeneration;
        ssc.endpoint = shared.endpointGeneration;
        online = shared.diag.glink_ipcrtr_up && shared.qrtrGeneration == ssc.epoch && node && port;
        shared.diag.qrtr_sns_found = online;
        shared.diag.qrtr_sns_node = online ? node : 0;
        shared.diag.qrtr_sns_port = online ? port : 0;
        shared.diag.suid_mask = 0;
        shared.diag.prox_valid = shared.diag.prox_near = 0;
        shared.diag.orient = 1;
        shared.diag.accel_samples = shared.diag.gyro_samples = shared.diag.als_samples = 0;
        shared.diag.prox_samples = shared.diag.mag_samples = shared.diag.pressure_samples = 0;
        memset(shared.diag.mag_mut, 0, sizeof(shared.diag.mag_mut));
        shared.diag.pressure_mhpa = 0;
        bzero(shared.diag.accel_mg, sizeof(shared.diag.accel_mg));
        bzero(shared.diag.gyro_mrads, sizeof(shared.diag.gyro_mrads));
        shared.diag.als_mlux = 0;
        shared.alsStreamSamples = shared.alsOnChangeSamples = shared.alsCandCount = 0;
        shared.alsStreamMlux = shared.alsOnChangeMlux = 0;
        markSample(shared);
    }
    if (online) thread_wakeup(&shared.frpcGeneration);
}

uint16_t sendPb(const uint8_t *pb, int bytes, int8_t configSensor = -1)
{
    auto &ssc = gRuntime->ssc;
    if (bytes <= 0 || bytes > int(RW_SSC_MAX_REQ_PB) || !ssc.port) return 0;
    uint8_t qmi[RW_SSC_MAX_QMI_REQ];
    if (++ssc.transaction == 0) ++ssc.transaction;
    const int length = rw_ssc_qmi_encode_req(ssc.transaction, pb, static_cast<uint16_t>(bytes),
                                            RW_SSC_QMI_REPORT_TYPE_SMALL, qmi, sizeof(qmi));
    return length > 0 && queueQrtr(Data, kSensorPort, ssc.node, ssc.port, qmi,
                                  static_cast<uint32_t>(length), ssc.epoch, ssc.endpoint,
                                  configSensor, ssc.transaction)
        ? ssc.transaction : 0;
}

int32_t clampValue(int64_t value, int32_t low, int32_t high)
{
    return value < low ? low : value > high ? high : static_cast<int32_t>(value);
}

static int32_t tcs3720ChannelsToMlux(int64_t c, int64_t r, int64_t g, int64_t b)
{
    if (c <= 0) return 0;

    const int64_t lo = (189667LL * c - 165740LL * r - 88727LL * g - 170891LL * b) / 1000000LL;
    const int64_t hi = (42607LL * c - 38388LL * r + 43103LL * g - 50384LL * b) / 1000000LL;
    int64_t est = lo > hi ? lo : hi;
    if (est <= 0) est = (c * 30LL) / 1000LL;
    return clampValue(est, 0, 200000000LL);
}

void updateOrientation(const int32_t (&xyz)[3], uint64_t time)
{
    auto &ssc = gRuntime->ssc;
    const int32_t x = xyz[0], y = xyz[1], z = xyz[2];
    const int32_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, az = z < 0 ? -z : z;
    const int64_t magnitude = int64_t(x)*x + int64_t(y)*y + int64_t(z)*z;
    unsigned next = 0;
    if (magnitude >= 500ll*500 && magnitude <= 1600ll*1600 && az < 820) {
        if (ax >= 650 && ax * 100 >= ay * 165) next = x > 0 ? 3 : 4;
        if (ay >= 650 && ay * 100 >= ax * 165) next = y > 0 ? 1 : 2;
    }
    if (!next || next == ssc.orientation) {
        ssc.candidate = ssc.candidateSamples = 0;
    } else if (next != ssc.candidate) {
        ssc.candidate = next;
        ssc.candidateSince = time;
        ssc.candidateSamples = 1;
    } else if (++ssc.candidateSamples >= 4 && time - ssc.candidateSince >= 300) {
        ssc.orientation = next;
        ssc.candidate = ssc.candidateSamples = 0;
    }
}

void proxSample(bool near)
{
    auto &shared = gRuntime->shared;
    uint32_t count = 0;
    bool changed = false;
    {
        SensorLock lock;
        changed = !shared.diag.prox_valid || shared.diag.prox_near != (near ? 1u : 0u);
        shared.diag.prox_valid = 1;
        shared.diag.prox_near = near;
        count = ++shared.diag.prox_samples;
        markSample(shared);
    }
    if (changed || count <= 4)
        kprintf("XGPU XSNS PROX near=%u samples=%u\n", near ? 1u : 0u, count);
}

void sscEvent(void *, rw_ssc_suid uid, uint32_t msg, uint64_t, const uint8_t *body, size_t bytes)
{
    auto &shared = gRuntime->shared;
    auto &ssc = gRuntime->ssc;
    if (equalSuid(uid, kLookup) && msg == RW_SSC_MSG_SUID_EVENT) {
        rw_ssc_suid_event event;
        if (!rw_ssc_pb_decode_suid_event(body, bytes, &event)) { sensorError(); return; }
        bool isAlsFallback = false;
        for (const char *fb : kAlsFallbackTypes) {
            if (!strcmp(event.data_type, fb)) { isAlsFallback = true; break; }
        }
        if (isAlsFallback) {
            kprintf("XGPU XSNS %s suid_count=%u\n", event.data_type, event.suid_count);
            unsigned added = 0;
            for (unsigned n = 0; n < event.suid_count; ++n) {
                if (!validSuid(event.suids[n])) continue;
                bool exists = false;
                for (unsigned c = 0; c < ssc.alsCandCount; ++c) {
                    if (equalSuid(ssc.alsCands[c].id, event.suids[n])) { exists = true; break; }
                }
                if (!exists && ssc.alsCandCount < kMaxAlsCandidates) {
                    ssc.alsCands[ssc.alsCandCount] = {};
                    ssc.alsCands[ssc.alsCandCount].id = event.suids[n];
                    ++ssc.alsCandCount;
                    ++added;
                }
            }
            if (added) {
                SensorLock lock;
                shared.alsCandCount = ssc.alsCandCount;
            }
            return;
        }
        for (unsigned i = 0; i < kBaseSensorCount; ++i) {
            auto &sensor = ssc.sensors[i];
            if (strcmp(event.data_type, kSensorTypes[i])) continue;
            if (i == Als) {
                kprintf("XGPU XSNS ambient_light suid_count=%u\n", event.suid_count);
                unsigned added = 0;
                for (unsigned n = 0; n < event.suid_count; ++n) {
                    if (!validSuid(event.suids[n])) continue;
                    bool exists = false;
                    for (unsigned c = 0; c < ssc.alsCandCount; ++c) {
                        if (equalSuid(ssc.alsCands[c].id, event.suids[n])) { exists = true; break; }
                    }
                    if (!exists && ssc.alsCandCount < kMaxAlsCandidates) {
                        ssc.alsCands[ssc.alsCandCount] = {};
                        ssc.alsCands[ssc.alsCandCount].id = event.suids[n];
                        ++ssc.alsCandCount;
                        ++added;
                    }
                }
                if (added) {
                    SensorLock lock;
                    shared.alsCandCount = ssc.alsCandCount;
                }
            }
            rw_ssc_suid selected = {};
            for (unsigned n = 0; n < event.suid_count; ++n) {
                if (validSuid(event.suids[n])) { selected = event.suids[n]; break; }
            }
            if (i == Als && validSuid(sensor.id)) {
                // Keep primary Als SUID stable once chosen; streaming candidate is bound via attr check.
                break;
            }
            sensor.replaceSuid = !equalSuid(sensor.id, selected);
            sensor.replacement = selected;
            break;
        }
        return;
    }
    if (msg == RW_SSC_MSG_ATTR_EVENT) {
        for (unsigned c = 0; c < ssc.alsCandCount; ++c) {
            auto &cand = ssc.alsCands[c];
            if (!equalSuid(uid, cand.id)) continue;
            if (!rw_ssc_pb_decode_attr_event(body, bytes, &cand.attr)) { sensorError(); return; }
            cand.gotAttr = true;
            uint32_t minRate = 0;
            for (unsigned r = 0; r < cand.attr.rate_count; ++r)
                if (!minRate || cand.attr.rates_milli_hz[r] < minRate) minRate = cand.attr.rates_milli_hz[r];
            const int st = cand.attr.has_stream_type ? int(cand.attr.stream_type) : -1;
            kprintf("XGPU XSNS als_cand[%u] name=%s vendor=%s min_rate_mhz=%u stream=%d\n",
                    c, cand.attr.name, cand.attr.vendor, minRate, st);
            const bool isBack = containsAscii(cand.attr.name, "back");
            const auto &als = ssc.sensors[Als];
            const auto primary = als.replaceSuid ? als.replacement : als.id;
            auto &stream = ssc.sensors[AlsStream];
            // Several attribute replies can arrive before advanceSsc applies the selected SUID.
            const bool hasStream = validSuid(stream.replaceSuid ? stream.replacement : stream.id);
            if (st == RW_SSC_STREAM_CONTINUOUS && !equalSuid(cand.id, als.id) &&
                !equalSuid(cand.id, primary) && (!hasStream || (!isBack && ssc.alsStreamIsBack))) {
                stream.replaceSuid = true;
                stream.replacement = cand.id;
                ssc.alsStreamIsBack = isBack;
                ssc.alsStreamMinRateMhz = minRate;
                if (!isBack) {
                    kprintf("XGPU XSNS als_stream selected FRONT name=%s min_rate_mhz=%u\n",
                            cand.attr.name, minRate);
                }
            }
            // If this candidate is also sensors[Als], fall through so sensors[Als].gotAttr is updated.
            if (!equalSuid(uid, ssc.sensors[Als].id)) return;
            break;
        }
    }
    unsigned kind = 0;
    for (; kind < SensorCount; ++kind)
        if (validSuid(ssc.sensors[kind].id) && equalSuid(uid, ssc.sensors[kind].id)) break;
    if (kind == SensorCount) return;
    auto &sensor = ssc.sensors[kind];
    if (msg == RW_SSC_MSG_ATTR_EVENT) {
        if (!rw_ssc_pb_decode_attr_event(body, bytes, &sensor.attr)) { sensorError(); return; }
        sensor.gotAttr = true;
        uint32_t minRate = 0;
        for (unsigned i = 0; i < sensor.attr.rate_count; ++i)
            if (!minRate || sensor.attr.rates_milli_hz[i] < minRate) minRate = sensor.attr.rates_milli_hz[i];
        kprintf("XGPU XSNS %s name=%s vendor=%s min_rate_mhz=%u stream=%d\n", kSensorTypes[kind],
                sensor.attr.name, sensor.attr.vendor, minRate,
                sensor.attr.has_stream_type ? int(sensor.attr.stream_type) : -1);
        return;
    }
    if (!sensor.enableSent) return;
    if (msg == RW_SSC_MSG_ERROR_EVENT) {
        sensor.subscribed = false;
        sensor.pending = SensorRequest::None;
        if (sensor.usingResampler) sensor.rejectedResampler = true;
        sensor.configAt = nowMs() + 1000;
        sensorError();
        return;
    }
    if (kind == Prox && (msg == RW_SSC_MSG_PROX_EVENT || msg == RW_SSC_MSG_PROX_EVENT_REC)) {
        rw_ssc_prox_event event;
        if (rw_ssc_pb_decode_prox_event(body, bytes, &event) && (event.near == 0 || event.near == 1))
            proxSample(event.near == 1);
        else sensorError();
        return;
    }
    if (msg != RW_SSC_MSG_STD_EVENT) return;
    rw_ssc_std_event event;
    if (!rw_ssc_pb_decode_std_sensor_event(body, bytes, &event) || !event.count || !event.val_valid[0]) {
        sensorError();
        return;
    }
    if (kind == Prox) {
        // Scalar fallback uses the same FAR=0 / NEAR=1 convention.
        if (event.val_milli[0] == 0 || event.val_milli[0] == 1000) proxSample(event.val_milli[0] != 0);
        return;
    }
    if ((kind == Als || kind == AlsStream) && event.val_milli[0] >= 0) {
        int32_t mlux = clampValue(event.val_milli[0], 0, INT32_MAX);
        if (kind == AlsStream && mlux == 0 && event.count >= 8u &&
            event.val_valid[4] && event.val_valid[5] && event.val_valid[6] && event.val_valid[7] &&
            event.val_milli[4] > 0) {
            mlux = tcs3720ChannelsToMlux(event.val_milli[4], event.val_milli[5],
                                        event.val_milli[6], event.val_milli[7]);
        }
        uint32_t samples = 0;
        uint32_t onChangeCount = 0;
        {
            SensorLock lock;
            if (kind == AlsStream) {
                shared.alsStreamMlux = mlux;
                samples = ++shared.alsStreamSamples;
                // Prefer streaming TCS3720ALSPRX lux whenever on-change hasn't produced live non-zero lux.
                if (shared.alsOnChangeMlux <= 0 || shared.alsOnChangeSamples <= 1) {
                    shared.diag.als_mlux = mlux;
                }
                ++shared.diag.als_samples;
            } else {
                shared.alsOnChangeMlux = mlux;
                onChangeCount = ++shared.alsOnChangeSamples;
                if (mlux > 0 || shared.alsStreamSamples == 0) {
                    shared.diag.als_mlux = mlux;
                }
                ++shared.diag.als_samples;
            }
            markSample(shared);
        }
        if (kind == AlsStream && (!ssc.alsStreamLoggedFirst || samples == 10u)) {
            const long long raw0 = static_cast<long long>(event.val_milli[0]);
            const long long c = static_cast<long long>(event.count > 4u ? event.val_milli[4] : 0);
            const long long r = static_cast<long long>(event.count > 5u ? event.val_milli[5] : 0);
            const long long g = static_cast<long long>(event.count > 6u ? event.val_milli[6] : 0);
            const long long b = static_cast<long long>(event.count > 7u ? event.val_milli[7] : 0);
            if (!ssc.alsStreamLoggedFirst) {
                ssc.alsStreamLoggedFirst = true;
                kprintf("XGPU XSNS ALS_STRM first mlux=%d samples=%u raw0=%lld ch=%lld/%lld/%lld/%lld\n",
                        mlux, samples, raw0, c, r, g, b);
            }
            if (samples == 10u) {
                kprintf("XGPU XSNS ALS_STRM sample10 mlux=%d raw0=%lld ch=%lld/%lld/%lld/%lld\n",
                        mlux, raw0, c, r, g, b);
            }
        } else if (kind == Als && onChangeCount <= 3) {
            kprintf("XGPU XSNS ALS_ONCHANGE n=%u mlux=%d\n", onChangeCount, mlux);
        }
        return;
    }
    if (kind == Pressure) {
        const int32_t pressure = clampValue(event.val_milli[0], INT32_MIN, INT32_MAX);
        bool first;
        {
            SensorLock lock;
            shared.diag.pressure_mhpa = pressure;
            ++shared.diag.pressure_samples;
            first = !shared.pressureLogged;
            shared.pressureLogged = true;
            markSample(shared);
        }
        if (first) kprintf("XGPU XSNS PRESSURE first mhpa=%d\n", pressure);
        return;
    }
    if (event.count < 3 || !event.val_valid[1] || !event.val_valid[2]) return;
    if (kind == Accel) {
        int32_t xyz[3];
        for (unsigned i = 0; i < 3; ++i) xyz[i] = clampValue(event.val_milli[i] * 1000 / 9807, -200000, 200000);
        updateOrientation(xyz, nowMs());
        SensorLock lock;
        memcpy(shared.diag.accel_mg, xyz, sizeof(xyz));
        shared.diag.orient = ssc.orientation;
        ++shared.diag.accel_samples;
        markSample(shared);
    } else if (kind == Gyro) {
        SensorLock lock;
        for (unsigned i = 0; i < 3; ++i)
            shared.diag.gyro_mrads[i] = clampValue(event.val_milli[i], INT32_MIN, INT32_MAX);
        ++shared.diag.gyro_samples;
        markSample(shared);
    } else if (kind == Mag) {
        int32_t xyz[3];
        for (unsigned i = 0; i < 3; ++i)
            xyz[i] = clampValue(event.val_milli[i], INT32_MIN, INT32_MAX);
        bool first;
        {
            SensorLock lock;
            memcpy(shared.diag.mag_mut, xyz, sizeof(xyz));
            ++shared.diag.mag_samples;
            first = !shared.magLogged;
            shared.magLogged = true;
            markSample(shared);
        }
        if (first) kprintf("XGPU XSNS MAG first mut=%d,%d,%d\n", xyz[0], xyz[1], xyz[2]);
    }
}

void dispatchQmi(const uint8_t *body, size_t length)
{
    auto &shared = gRuntime->shared;
    auto &ssc = gRuntime->ssc;
    if (length < RW_SSC_QMI_HDR_LEN) { sensorError(); return; }
    if (body[0] == RW_SSC_QMI_TYPE_RESP) {
        rw_ssc_qmi_resp resp;
        if (!rw_ssc_qmi_decode_resp(body, length, &resp)) { sensorError(); return; }
        const bool failed = resp.result || resp.error || (resp.has_sns_result && resp.sns_result);
        if (failed) sensorError();
        for (auto &sensor : ssc.sensors) {
            if (sensor.pending == SensorRequest::None || sensor.configTxn != resp.txn_id) continue;
            if (!failed) {
                sensor.subscribed = sensor.pending == SensorRequest::Enable;
                sensor.enableSent = sensor.subscribed;
                if (&sensor == &ssc.sensors[Accel] && sensor.subscribed && sensor.usingResampler)
                    sensor.sampleDeadline = nowMs() + 2000;
                if (&sensor == &ssc.sensors[Gyro] && sensor.subscribed && !ssc.gyroStopAt) {
                    ssc.gyroStopAt = nowMs() + 2000;
                    SensorLock lock;
                    ssc.gyroStartSamples = shared.diag.gyro_samples;
                }
            } else if (sensor.pending == SensorRequest::Enable && !sensor.subscribed) {
                if (sensor.usingResampler) sensor.rejectedResampler = true;
                sensor.enableSent = false;
            }
            sensor.pending = SensorRequest::None;
            sensor.configAt = failed ? nowMs() + 1000 : 0;
            break;
        }
    } else if (body[0] == RW_SSC_QMI_TYPE_IND) {
        rw_ssc_qmi_ind report;
        if (!rw_ssc_qmi_decode_ind(body, length, &report) ||
            rw_ssc_pb_decode_event_msg(report.pb_data, report.pb_len, sscEvent, nullptr) < 0) sensorError();
    }
}

bool receiveQrtr(const QrtrRx &packet)
{
    auto &ssc = gRuntime->ssc;
    QrtrHeader h;
    if (!decodeQrtr(packet, h)) { sensorError(); return true; }
    const auto *payload = packet.data + h.headerBytes;
    if (h.type == Data) {
        if (h.confirm && !queueControl(ResumeTx, h.dstPort, h.srcNode, h.srcPort,
                                       h.dstNode, h.dstPort, ssc.epoch)) return false;
        if (h.dstNode == kQrtrNode && h.dstPort == kSensorPort &&
            h.srcNode == ssc.node && h.srcPort == ssc.port) dispatchQmi(payload, h.bytes);
    } else if (h.type == Hello && h.srcNode != ssc.helloNode) {
        if (!queueControl(Hello, kControlPort, h.srcNode, kControlPort, 0, 0, ssc.epoch)) return false;
        ssc.helloNode = h.srcNode;
    } else if ((h.type == NewServer || h.type == DelServer) && h.bytes >= 20 &&
               rd_le32(payload) == h.type && rd_le32(payload + 4) == RW_SSC_QRTR_SERVICE) {
        const uint32_t instance = rd_le32(payload + 8);
        const uint32_t node = rd_le32(payload + 12), port = rd_le32(payload + 16);
        if (h.type == NewServer && node && port) {
            publishEndpoint(node, port);
            kprintf("XGPU XSNS QRTR service=400 instance=0x%x node=%u port=%u\n", instance, node, port);
        }
        if (h.type == DelServer && node == ssc.node && port == ssc.port) publishEndpoint(0, 0);
    } else if (h.type == Bye && (h.srcNode == ssc.node || h.srcNode == ssc.helloNode)) {
        ssc.helloNode = 0;
        publishEndpoint(0, 0);
    }
    return true;
}

void advanceSsc(uint64_t time)
{
    auto &shared = gRuntime->shared;
    auto &ssc = gRuntime->ssc;
    if (!ssc.port) return;
    bool gyro, gyroOverride, prox, wake, registryReady, mag, pressure;
    uint32_t gyroSamples, accelSamples;
    {
        SensorLock lock;
        mag = shared.magEnabled;
        pressure = shared.pressureEnabled;
        gyro = shared.gyroEnabled;
        gyroOverride = shared.gyroOverride;
        prox = shared.proxEnabled;
        wake = shared.proxWake;
        gyroSamples = shared.diag.gyro_samples;
        accelSamples = shared.diag.accel_samples;
        registryReady = shared.diag.glink_frpc_up && shared.diag.frpc_listener_ok && !shared.diag.frpc_reg_rc;
    }
    uint8_t pb[RW_SSC_MAX_REQ_PB];
    for (unsigned kind = 0; kind < SensorCount; ++kind) {
        auto &sensor = ssc.sensors[kind];
        if (sensor.replaceSuid) {
            if (sensor.enableSent) {
                const int len = rw_ssc_pb_encode_disable(sensor.id, pb, sizeof(pb));
                if (!sendPb(pb, len)) continue;
            }
            const auto replacement = sensor.replacement;
            // Drop the old subscription and transaction so the new SUID gets its own config.
            sensor = {};
            sensor.id = replacement;
            if (kind == AlsStream) {
                ssc.alsStreamLoggedFirst = false;
                for (unsigned c = 0; c < ssc.alsCandCount; ++c) {
                    const auto &cand = ssc.alsCands[c];
                    if (!cand.gotAttr || !equalSuid(replacement, cand.id)) continue;
                    sensor.attr = cand.attr;
                    sensor.gotAttr = true;
                    break;
                }
            }
            if (kind < kBaseSensorCount) {
                if (validSuid(replacement)) ssc.suidMask |= 1u << kind;
                else ssc.suidMask &= ~(1u << kind);
            }
            SensorLock lock;
            shared.diag.suid_mask = ssc.suidMask;
            if (kind == Prox) shared.diag.prox_valid = shared.diag.prox_near = 0;
            markSample(shared);
        }
        if (!validSuid(sensor.id)) {
            if (kind == AlsStream) {
                constexpr unsigned fbCount = sizeof(kAlsFallbackTypes) / sizeof(kAlsFallbackTypes[0]);
                if (registryReady && sensor.lookupAttempts < fbCount * 2u && time >= sensor.lookupAt) {
                    const char *fbType = kAlsFallbackTypes[sensor.lookupAttempts % fbCount];
                    const int len = rw_ssc_pb_encode_suid_req(fbType, false, false, pb, sizeof(pb));
                    if (sendPb(pb, len)) { ++sensor.lookupAttempts; sensor.lookupAt = time + 1500; }
                }
                continue;
            }
            if (registryReady && !ssc.registryReady) {
                sensor.lookupAttempts = 0;
                sensor.lookupAt = 0;
            }
            if (sensor.lookupAttempts < 15 && time >= sensor.lookupAt) {
                // Query ALL ambient_light SUIDs (default_only=false) so both on-change and streaming
                // TCS3720ALSPRX sensors are discovered on Xiaomi 15 Ultra.
                const bool defaultOnly = (kind == Als) ? false : (sensor.lookupAttempts == 0);
                const int len = rw_ssc_pb_encode_suid_req(kSensorTypes[kind], !defaultOnly, defaultOnly, pb, sizeof(pb));
                if (sendPb(pb, len)) { ++sensor.lookupAttempts; sensor.lookupAt = time + 1000; }
            }
            continue;
        }
        if (!sensor.gotAttr && time >= sensor.attrAt) {
            const int len = rw_ssc_pb_encode_attr_req(sensor.id, pb, sizeof(pb));
            if (sendPb(pb, len)) sensor.attrAt = time + 2000;
        }
        if (kind == Resampler || kind == Registry) continue;
        if (sensor.pending != SensorRequest::None && sensor.configAt == UINT64_MAX) {
            ConfigTx tx;
            {
                SensorLock lock;
                tx = shared.configTx[kind];
            }
            if (tx.endpoint == ssc.endpoint && tx.txn == sensor.configTxn) {
                sensor.configAt = time + (tx.sent ? 1500 : 0);
                if (tx.sent && kind == Accel && sensor.usingResampler)
                    sensor.sampleDeadline = time + 2000;
                if (tx.sent && kind == Gyro && sensor.pending == SensorRequest::Enable && !ssc.gyroStopAt) {
                    ssc.gyroStopAt = time + 2000;
                    ssc.gyroStartSamples = gyroSamples;
                }
            }
        }
        if (sensor.pending != SensorRequest::None && time >= sensor.configAt) {
            // The GLINK retry kept the request queued. Only a failed send or
            // a lost response after a completed send starts another request.
            sensor.pending = SensorRequest::None;
            sensorError();
        }
        if (sensor.pending != SensorRequest::None || time < sensor.configAt) continue;
        if (kind == Gyro && ssc.gyroStopAt &&
            (time >= ssc.gyroStopAt || gyroSamples - ssc.gyroStartSamples >= 5)) ssc.gyroProbed = true;
        const bool wanted = kind == Accel || kind == Als || kind == AlsStream || (kind == Prox && prox) ||
                            (kind == Gyro && (gyroOverride ? gyro : !ssc.gyroProbed)) ||
                            (kind == Mag && mag) || (kind == Pressure && pressure);
        bool resample = false;
        if (kind == Accel) {
            if (sensor.usingResampler && sensor.sampleDeadline && time >= sensor.sampleDeadline && accelSamples == sensor.samplesAtEnable)
                sensor.rejectedResampler = true;
            if (!sensor.rejectedResampler && validSuid(ssc.sensors[Resampler].id) && sensor.attr.rate_count) {
                resample = true;
                for (unsigned i = 0; i < sensor.attr.rate_count; ++i)
                    if (sensor.attr.rates_milli_hz[i] <= 20000) resample = false;
            }
        }
        const bool reconfigure = sensor.subscribed &&
            ((kind == Prox && sensor.wake != wake) || (kind == Accel && sensor.usingResampler != resample));
        if (!reconfigure && (wanted ? sensor.subscribed : !sensor.enableSent)) continue;
        if (wanted && !sensor.gotAttr &&
            (kind == Mag || kind == Pressure || kind == AlsStream || time + 1500 < sensor.attrAt)) continue;
        int len;
        if (!wanted || reconfigure) {
            len = rw_ssc_pb_encode_disable(sensor.id, pb, sizeof(pb));
        } else if ((kind == AlsStream || kind == Als) && sensor.gotAttr && sensor.attr.has_stream_type &&
                   sensor.attr.stream_type == RW_SSC_STREAM_CONTINUOUS) {
            uint32_t rateBits = 0x40000000u; // 2 Hz
            if (kind == AlsStream) {
                if (ssc.alsStreamMinRateMhz > 5000u) rateBits = 0x41200000u; // 10 Hz
                else if (ssc.alsStreamMinRateMhz > 2000u) rateBits = 0x40a00000u; // 5 Hz
            }
            len = pb_encode_enable_continuous_bits(sensor.id, rateBits, 0, 0, false,
                                                  RW_SSC_RESAMPLER_RATE_FIXED, false, pb, sizeof(pb));
        } else if (kind == Als || kind == AlsStream || kind == Prox) {
            // Zero batch period matches Android on-change subscription for TCS3720ALSPRX and proximity.
            len = pb_encode_client_req_ex(sensor.id, RW_SSC_MSG_ENABLE_ONCHANGE, nullptr, 0, 0, 0,
                                          false, 0, false, pb, sizeof(pb),
                                          kind == Prox && !wake ? RW_SSC_SUSPEND_NO_WAKEUP : RW_SSC_SUSPEND_WAKEUP);
        } else {
            len = rw_ssc_pb_encode_enable_continuous_ex(sensor.id, kind == Pressure ? 5000 : 20000,
                                                        250000, 250000, resample,
                                                        RW_SSC_RESAMPLER_RATE_FIXED, true, pb, sizeof(pb));
        }
        const uint16_t txn = sendPb(pb, len, static_cast<int8_t>(kind));
        if (!txn) continue;
        sensor.configTxn = txn;
        sensor.pending = wanted && !reconfigure ? SensorRequest::Enable : SensorRequest::Disable;
        sensor.configAt = UINT64_MAX;
        if (sensor.pending == SensorRequest::Enable) {
            sensor.enableSent = true;
            sensor.sampleDeadline = 0;
            sensor.samplesAtEnable = accelSamples;
            sensor.usingResampler = resample;
            sensor.wake = wake;
        } else if (kind == Prox) {
            SensorLock lock;
            shared.diag.prox_valid = shared.diag.prox_near = 0;
            markSample(shared);
        }
    }
    for (unsigned c = 0; c < ssc.alsCandCount; ++c) {
        auto &cand = ssc.alsCands[c];
        if (!cand.gotAttr && time >= cand.attrAt) {
            const int len = rw_ssc_pb_encode_attr_req(cand.id, pb, sizeof(pb));
            if (sendPb(pb, len)) cand.attrAt = time + 2000;
        }
    }
    ssc.registryReady = registryReady;
}

void sscWorker(void *, wait_result_t)
{
    auto &shared = gRuntime->shared;
    auto &ssc = gRuntime->ssc;
    auto &activeRx = gRuntime->activeRx;
    thread_set_thread_name(current_thread(), "xuanyuan-sensors");
    bool haveRx = false;
    for (;;) {
        uint32_t epoch;
        bool up;
        {
            SensorLock lock;
            epoch = shared.qrtrGeneration;
            up = shared.diag.glink_ipcrtr_up;
            if (epoch != ssc.epoch) haveRx = false;
            if (!haveRx && up) {
                if (auto *packet = shared.rx.front()) {
                    activeRx.bytes = packet->bytes;
                    memcpy(activeRx.data, packet->data, packet->bytes);
                    shared.rx.pop();
                    haveRx = true;
                }
            }
        }
        if (epoch != ssc.epoch) {
            ssc.epoch = epoch;
            ssc.helloNode = 0;
            publishEndpoint(0, 0);
        }
        if (haveRx && up && receiveQrtr(activeRx)) {
            haveRx = false;
            continue;
        }
        if (up && !haveRx) advanceSsc(nowMs());
        waitForSensorWork(&shared.rx, up ? 50 : 250);
    }
}

XuanyuanSensorSnapshot sensorSnapshot()
{
    if (!started() || !gRuntime) {
        XuanyuanSensorSnapshot snapshot = {};
        snapshot.orient = 1;
        return snapshot;
    }
    SensorLock lock;
    return gRuntime->shared.diag;
}

int sensorDiag(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    const auto s = sensorSnapshot();
    char line[512];
    uint32_t alsStrmSamples = 0, alsCandCount = 0;
    int32_t alsStrmMlux = 0;
    if (started() && gRuntime) {
        SensorLock lock;
        alsStrmSamples = gRuntime->shared.alsStreamSamples;
        alsStrmMlux = gRuntime->shared.alsStreamMlux;
        alsCandCount = gRuntime->shared.alsCandCount;
    }
    snprintf(line, sizeof(line),
             "glink=%u/%u frpc=%u/%u/%d/%d/%u qrtr=%u/%u/%u suid=0x%x samples=%u/%u/%u/%u/%u "
             "orient=%u accel=%d/%d/%d gyro=%d/%d/%d als=%d prox=%u/%u err=%u "
             "mag_samples=%u mag_mut=%d,%d,%d pressure_samples=%u pressure_mhpa=%d "
             "als_strm=%u/%d/%u",
             s.glink_ipcrtr_up, s.glink_frpc_up, s.frpc_smmu_ok, s.frpc_listener_ok,
             s.frpc_init2_rc, s.frpc_reg_rc, s.frpc_rev_calls, s.qrtr_sns_found, s.qrtr_sns_node,
             s.qrtr_sns_port, s.suid_mask, s.accel_samples, s.gyro_samples, s.als_samples,
             s.prox_samples, s.mag_samples, s.orient, s.accel_mg[0], s.accel_mg[1], s.accel_mg[2],
             s.gyro_mrads[0], s.gyro_mrads[1], s.gyro_mrads[2], s.als_mlux, s.prox_valid, s.prox_near, s.err,
             s.mag_samples, s.mag_mut[0], s.mag_mut[1], s.mag_mut[2], s.pressure_samples, s.pressure_mhpa,
             alsStrmSamples, alsStrmMlux, alsCandCount);
    return sysctl_handle_string(oidp, line, sizeof(line), req);
}

int sensorSample(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    XuanyuanSensorSample sample;
    const int error = xuanyuan_sensors_get_sample(&sample);
    return error ? error : SYSCTL_OUT(req, &sample, sizeof(sample));
}

bool parseDecimal(const char *digits, uint32_t &value)
{
    if (!*digits) return false;
    value = 0;
    for (; *digits; ++digits) {
        const unsigned digit = unsigned(*digits - '0');
        if (digit > 9 || value > (UINT32_MAX - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    return true;
}

int setSensorOverride(SharedState &shared, const char *command)
{
    uint32_t value = 0;
    SensorLock lock;
    if (!strcmp(command, "test=clear")) {
        shared.overrideMask = 0;
    } else if (!strncmp(command, "test=orient:", 12) && parseDecimal(command + 12, value) &&
               value >= 1 && value <= 6) {
        shared.overrideMask |= 1;
        shared.overrideOrient = value;
        bzero(shared.overrideAccelMg, sizeof(shared.overrideAccelMg));
        const unsigned axis = value <= 2 ? 1 : value <= 4 ? 0 : 2;
        shared.overrideAccelMg[axis] = (value & 1) ? 1000 : -1000;
    } else if (!strncmp(command, "test=als:", 9) && parseDecimal(command + 9, value)) {
        shared.overrideMask |= 2;
        shared.overrideAlsMlux = value;
    } else if (!strncmp(command, "test=prox:", 10) && parseDecimal(command + 10, value) && value <= 1) {
        shared.overrideMask |= 4;
        shared.overrideProxNear = value;
    } else {
        return EINVAL;
    }
    markSample(shared);
    return 0;
}

int sensorControl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (!started()) return ENXIO;
    auto &shared = gRuntime->shared;
    char line[64];
    if (req->oldptr || !req->newptr) {
        unsigned gyro, prox, wake, overrides, seq;
        {
            SensorLock lock;
            gyro = shared.gyroEnabled;
            prox = shared.proxEnabled;
            wake = shared.proxWake;
            overrides = shared.overrideMask;
            seq = shared.sampleSeq;
        }
        const int length = snprintf(line, sizeof(line), "gyro=%u prox=%u wake=%u ov=0x%x seq=%u",
                                    gyro, prox, wake, overrides, seq);
        const int error = SYSCTL_OUT(req, line, length + 1);
        if (error || !req->newptr) return error;
    }

    const size_t size = req->newlen;
    if (!size || size > sizeof(line)) return EINVAL;
    const int error = SYSCTL_IN(req, line, size);
    if (error) return error;
    const size_t length = line[size - 1] == '\0' ? size - 1 : size;
    if (length >= sizeof(line) || memchr(line, '\0', length)) return EINVAL;
    line[length] = '\0';
    return xuanyuan_sensors_control(line);
}

void sensorThread(void *control, wait_result_t result)
{
    while (__atomic_load_n(&startState, __ATOMIC_ACQUIRE) == Starting) IOSleep(1);
    if (!started() || !gRuntime) return;
    if (control) fastRpcControl(nullptr, result);
    else sscWorker(nullptr, result);
}
} // namespace

SYSCTL_DECL(_kern);
#if XNU_KERNEL_PRIVATE
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_sensor_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, sensorDiag, "A", "Xuanyuan SSC sensor diagnostics");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_sensors_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  0, 0, sensorDiag, "A", "Xuanyuan SSC sensor diagnostics");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_sensor_sample,
                  CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  0, 0, sensorSample, "S,XuanyuanSensorSample", "Xuanyuan SSC sensor sample");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, xuanyuan_sensor_ctl,
                  CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  0, 0, sensorControl, "A", "Xuanyuan SSC sensor control");
#else
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_sensor_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, sensorDiag, "A", "Xuanyuan SSC sensor diagnostics");
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_sensors_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            0, 0, sensorDiag, "A", "Xuanyuan SSC sensor diagnostics");
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_sensor_sample,
            CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            0, 0, sensorSample, "S,XuanyuanSensorSample", "Xuanyuan SSC sensor sample");
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_sensor_ctl,
            CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            0, 0, sensorControl, "A", "Xuanyuan SSC sensor control");
#endif

bool xuanyuan_sensors_start()
{
    uint32_t initial = 0;
    if (!__atomic_compare_exchange_n(&startState, &initial, Starting, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return initial == Ready;
    auto *runtime = static_cast<SensorRuntime *>(IOMallocZero(sizeof(SensorRuntime)));
    if (runtime) {
        runtime->shared.lock = IOSimpleLockAlloc();
        runtime->shared.diag.orient = 1;
        runtime->shared.proxEnabled = true;
        runtime->shared.magEnabled = runtime->shared.pressureEnabled = true;
    }
    bool success = runtime && runtime->shared.lock;
    for (unsigned worker = 0; success && worker < 2; ++worker) {
        thread_t thread = THREAD_NULL;
        success = kernel_thread_start(sensorThread, reinterpret_cast<void *>(uintptr_t(worker)), &thread) == KERN_SUCCESS;
        if (success) thread_deallocate(thread);
    }
    if (success) {
        // The Ready release below publishes the runtime to callbacks and workers.
        gRuntime = runtime;
    } else if (runtime) {
        if (runtime->shared.lock) IOSimpleLockFree(runtime->shared.lock);
        IOFree(runtime, sizeof(SensorRuntime));
    }
    __atomic_store_n(&startState, success ? Ready : Failed, __ATOMIC_RELEASE);
#if XNU_KERNEL_PRIVATE
    if (success) {
        sysctl_register_oid(&sysctl__kern_xuanyuan_sensor_diag);
        sysctl_register_oid(&sysctl__kern_xuanyuan_sensors_state);
        sysctl_register_oid(&sysctl__kern_xuanyuan_sensor_sample);
        sysctl_register_oid(&sysctl__kern_xuanyuan_sensor_ctl);
    }
#endif
    return success;
}

void xuanyuan_sensors_link(XuanyuanSensorLink link, bool up)
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    {
        SensorLock lock;
        if (link == XuanyuanSensorLink::Ipcrtr) {
            if (shared.diag.glink_ipcrtr_up == uint32_t(up)) return;
            shared.diag.glink_ipcrtr_up = up;
            shared.diag.qrtr_sns_found = 0;
            shared.diag.prox_valid = shared.diag.prox_near = 0;
            markSample(shared);
            ++shared.qrtrGeneration;
            shared.rx.clear();
            shared.qrtrTx.clear();
        } else {
            if (shared.diag.glink_frpc_up == uint32_t(up)) return;
            shared.diag.glink_frpc_up = up;
            shared.diag.frpc_listener_ok = 0;
            if (up) {
                shared.diag.frpc_init2_rc = -EINPROGRESS;
                shared.diag.frpc_reg_rc = -EINPROGRESS;
            }
            ++shared.frpcGeneration;
            shared.rpcTx.clear();
        }
    }
    thread_wakeup(&shared.rx);
    thread_wakeup(&shared.frpcGeneration);
    for (auto &slot : shared.calls) thread_wakeup(&slot);
}

void xuanyuan_sensors_dsp_stopped()
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    {
        SensorLock lock;
        shared.dspStopped = true;
    }
    thread_wakeup(&shared.frpcGeneration);
}

void xuanyuan_sensors_receive(XuanyuanSensorLink link, const uint8_t *data, uint32_t bytes)
{
    if (!started() || !gRuntime || !data) return;
    auto &shared = gRuntime->shared;
    if (link == XuanyuanSensorLink::FastRpc) {
        if (bytes < 12) return;
        const uint64_t ctx = rd_le64(data);
        if (ctx == RW_FRPC_PD_NOTIFY_CTX) return;
        InvokeSlot *completed = nullptr;
        {
            SensorLock lock;
            for (auto &slot : shared.calls) {
                if ((slot.pending || slot.mayBeInFlight) && slot.context == ctx) {
                    slot.result = static_cast<int32_t>(rd_le32(data + 8));
                    slot.done = true;
                    slot.mayBeInFlight = false;
                    completed = &slot;
                    break;
                }
            }
        }
        if (completed) thread_wakeup(completed);
    } else {
        {
            SensorLock lock;
            auto *packet = shared.rx.reserve();
            if (!packet || !bytes || bytes > sizeof(packet->data)) { ++shared.diag.err; return; }
            packet->bytes = bytes;
            memcpy(packet->data, data, bytes);
            shared.rx.commit();
        }
        thread_wakeup(&shared.rx);
    }
}

bool xuanyuan_sensors_take_ipcrtr_tx(XuanyuanSensorTx &out)
{
    if (!started() || !gRuntime) return false;
    auto &shared = gRuntime->shared;
    SensorLock lock;
    while (const auto *tx = shared.qrtrTx.front()) {
        if (!tx->endpointGeneration || tx->endpointGeneration == shared.endpointGeneration) {
            out = tx->packet;
            return true;
        }
        shared.qrtrTx.pop();
    }
    return false;
}

bool xuanyuan_sensors_take_fastrpc_tx(XuanyuanSensorTx &out)
{
    if (!started() || !gRuntime) return false;
    auto &shared = gRuntime->shared;
    SensorLock lock;
    dropStaleRpcTx();
    auto *tx = shared.rpcTx.front();
    if (!tx) return false;
    const uint64_t ctx = rd_le64(tx->packet.data + 8);
    shared.calls[((ctx >> 8) & 0xff) == 2].mayBeInFlight = true;
    out = tx->packet;
    return true;
}

void xuanyuan_sensors_finish_tx(XuanyuanSensorLink link, bool sent, bool retry)
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    InvokeSlot *failed = nullptr;
    {
        SensorLock lock;
        if (link == XuanyuanSensorLink::Ipcrtr) {
            if (const auto *tx = shared.qrtrTx.front(); !retry && tx) {
                if (tx->configSensor >= 0)
                    shared.configTx[tx->configSensor] = {tx->endpointGeneration, tx->configTxn, sent};
                shared.qrtrTx.pop();
            }
        } else if (auto *tx = shared.rpcTx.front()) {
            const uint64_t ctx = rd_le64(tx->packet.data + 8);
            auto &slot = shared.calls[((ctx >> 8) & 0xff) == 2];
            if (slot.context == ctx) {
                slot.sent = sent;
                if (!sent) {
                    slot.mayBeInFlight = false;
                    if (!retry) {
                        slot.result = -EIO;
                        slot.done = true;
                        failed = &slot;
                    }
                }
            }
            if (!retry) shared.rpcTx.pop();
        }
        if (!sent && !retry) ++shared.diag.err;
    }
    if (failed) thread_wakeup(failed);
    if (link == XuanyuanSensorLink::Ipcrtr && !retry) thread_wakeup(&shared.rx);
}

static void fillSensorSample(XuanyuanSensorSample &sample, const SharedState &shared)
{
    const auto &diag = shared.diag;
    sample.version = 1;
    sample.seq = shared.sampleSeq;
    sample.timestamp_abs = shared.lastTimestampAbs;
    sample.override_mask = shared.overrideMask;
    memcpy(sample.accel_mg, (shared.overrideMask & 1) ? shared.overrideAccelMg : diag.accel_mg,
           sizeof(sample.accel_mg));
    memcpy(sample.gyro_mrads, diag.gyro_mrads, sizeof(sample.gyro_mrads));
    sample.als_mlux = (shared.overrideMask & 2) ? shared.overrideAlsMlux : uint32_t(diag.als_mlux);
    sample.accel_samples = diag.accel_samples;
    sample.gyro_samples = diag.gyro_samples;
    sample.als_samples = diag.als_samples;
    sample.prox_samples = diag.prox_samples;
    sample.suid_mask = diag.suid_mask;
    sample.prox_valid = (shared.overrideMask & 4) || diag.prox_valid;
    sample.prox_near = (shared.overrideMask & 4) ? shared.overrideProxNear : diag.prox_near;
    sample.orient = (shared.overrideMask & 1) ? shared.overrideOrient : diag.orient;
}

extern "C" int xuanyuan_sensors_get_sample(XuanyuanSensorSample *out)
{
    if (!out) return EINVAL;
    if (!started()) return ENXIO;

    XuanyuanSensorSample sample = {};
    SensorLock lock;
    fillSensorSample(sample, gRuntime->shared);
    memcpy(out, &sample, sizeof(sample));
    return 0;
}

extern "C" int xuanyuan_sensors_get_sample_v2(XuanyuanSensorSampleV2 *out)
{
    if (!out) return EINVAL;
    if (!started()) return ENXIO;

    XuanyuanSensorSampleV2 sample = {};
    SensorLock lock;
    const auto &shared = gRuntime->shared;
    fillSensorSample(sample.base, shared);
    const auto &diag = shared.diag;
    memcpy(sample.mag_mut, diag.mag_mut, sizeof(sample.mag_mut));
    sample.mag_samples = diag.mag_samples;
    sample.pressure_mhpa = diag.pressure_mhpa;
    sample.pressure_samples = diag.pressure_samples;
    memcpy(out, &sample, sizeof(sample));
    return 0;
}

extern "C" int xuanyuan_sensors_control(const char *command)
{
    if (!command) return EINVAL;
    if (!started()) return ENXIO;

    if (!strcmp(command, "gyro=0") || !strcmp(command, "gyro=1")) {
        xuanyuan_sensors_set_gyro_enabled(command[5] == '1');
        return 0;
    }
    if (!strncmp(command, "prox=", 5) && command[5] >= '0' && command[5] <= '2' && !command[6]) {
        xuanyuan_sensors_set_prox_enabled(command[5] != '0', command[5] == '2');
        return 0;
    }
    return setSensorOverride(gRuntime->shared, command);
}

extern "C" void xuanyuan_sensors_get_snapshot(XuanyuanSensorSnapshot *out)
{
    if (out) *out = sensorSnapshot();
}

extern "C" void xuanyuan_sensors_set_gyro_enabled(bool enabled)
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    {
        SensorLock lock;
        shared.gyroEnabled = enabled;
        shared.gyroOverride = true;
    }
    thread_wakeup(&shared.rx);
}

extern "C" void xuanyuan_sensors_set_prox_enabled(bool enabled, bool wake_dark)
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    {
        SensorLock lock;
        shared.proxEnabled = enabled;
        shared.proxWake = wake_dark;
        if (!enabled && shared.diag.prox_valid) {
            shared.diag.prox_valid = shared.diag.prox_near = 0;
            markSample(shared);
        }
    }
    thread_wakeup(&shared.rx);
}

extern "C" void xuanyuan_sensors_set_mag_enabled(bool enabled)
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    {
        SensorLock lock;
        shared.magEnabled = enabled;
    }
    thread_wakeup(&shared.rx);
}

extern "C" void xuanyuan_sensors_set_pressure_enabled(bool enabled)
{
    if (!started() || !gRuntime) return;
    auto &shared = gRuntime->shared;
    {
        SensorLock lock;
        shared.pressureEnabled = enabled;
    }
    thread_wakeup(&shared.rx);
}
