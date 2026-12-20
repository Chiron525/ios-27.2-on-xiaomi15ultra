/* Shared ABI for SM8750 Iris decode on xuanyuan. */
#pragma once
#include <stdint.h>

#define XUANYUAN_IRIS_SERVICE_NAME "XuanyuanIrisService"
#define XUANYUAN_IRIS_ABI_VERSION 2u
#define IRIS_DOMAIN_DECODER 0u

enum {
    XuanyuanIrisMethodGetInfo = 0,
    XuanyuanIrisMethodOpenSession = 1,
    XuanyuanIrisMethodDecodeFrame = 2,
    XuanyuanIrisMethodCloseSession = 3,
    XuanyuanIrisMethodFlushSession = 4,
};

#define IRIS_CODEC_H264                 1u      /* 'avc1' */
#define IRIS_CODEC_HEVC                 2u      /* 'hvc1' / 'hev1' */

#define IRIS_CODEC_MASK_H264            (1u << IRIS_CODEC_H264)
#define IRIS_CODEC_MASK_HEVC            (1u << IRIS_CODEC_HEVC)

#define IRIS_INFO_DEV_PRESENT           0x01u
#define IRIS_INFO_FW_PRESENT            0x02u
#define IRIS_INFO_HW_READY              0x04u
#define IRIS_INFO_HEVC_MAIN10           0x10u
#define IRIS_INFO_DECODER               0x20u

/* Backward-compatible colorimetry & 10-bit P010 flags packed in iris_session_params.color_full_range */
#define IRIS_COLOR_RANGE_FULL           0x01u   /* bit 0: 0=video range, 1=full range (legacy 0/1 compatible) */
#define IRIS_COLOR_SPACE_SHIFT          1u      /* bits 1..3: color space selector */
#define IRIS_COLOR_SPACE_MASK           0x0Eu
#define IRIS_COLOR_SPACE_BT709          0u      /* SDR BT.709 (default) */
#define IRIS_COLOR_SPACE_BT2020_HLG     1u      /* HDR BT.2020 + ARIB STD-B67 HLG (transfer=18) */
#define IRIS_COLOR_SPACE_BT2020_PQ      2u      /* HDR10 BT.2020 + SMPTE ST 2084 PQ (transfer=16) */
#define IRIS_COLOR_SPACE_P3_D65         3u      /* Display P3 D65 (primaries=12) */
#define IRIS_COLOR_SPACE_BT601          4u      /* SDR BT.601 (SMPTE-C / EBU-3213, matrix=6) */
#define IRIS_COLOR_FLAG_10BIT_P010      0x10u   /* bit 4: 10-bit HEVC Main10 / P010 output */
/* Optional exact ITU-T H.273 CICP triplet in unused bits 8..31 (0 = derive from IRIS_COLOR_SPACE_*) */
#define IRIS_COLOR_MATRIX_SHIFT         8u      /* bits 8..15: matrix_coeffs (H.273) */
#define IRIS_COLOR_MATRIX_MASK          0x0000ff00u
#define IRIS_COLOR_TRANSFER_SHIFT       16u     /* bits 16..23: transfer_characteristics (H.273) */
#define IRIS_COLOR_TRANSFER_MASK        0x00ff0000u
#define IRIS_COLOR_PRIMARIES_SHIFT      24u     /* bits 24..30: colour_primaries (H.273, 0..127) */
#define IRIS_COLOR_PRIMARIES_MASK       0x7f000000u
#define IRIS_COLOR_FLAG_EXACT_CICP      0x80000000u
#define IRIS_COLOR_PACK(full, cs, is10) \
	(((full) ? IRIS_COLOR_RANGE_FULL : 0u) | \
	 (((uint32_t)(cs) & 7u) << IRIS_COLOR_SPACE_SHIFT) | \
	 ((is10) ? IRIS_COLOR_FLAG_10BIT_P010 : 0u))
#define IRIS_COLOR_PACK_CICP(full, cs, is10, prim, xfer, mat) \
	(IRIS_COLOR_PACK((full), (cs), (is10)) | \
	 IRIS_COLOR_FLAG_EXACT_CICP | \
	 (((uint32_t)(mat) & 0xffu) << IRIS_COLOR_MATRIX_SHIFT) | \
	 (((uint32_t)(xfer) & 0xffu) << IRIS_COLOR_TRANSFER_SHIFT) | \
	 (((uint32_t)(prim) & 0x7fu) << IRIS_COLOR_PRIMARIES_SHIFT))

/* HEVC profile selectors. */
#define IRIS_HEVC_PROFILE_MAIN          0u
#define IRIS_HEVC_PROFILE_MAIN10        1u

/* Decoder frame flags */
#define IRIS_FRAME_DECODED              0x01u
#define IRIS_FRAME_CORRUPT              0x02u
#define IRIS_FRAME_NEED_MORE            0x04u
#define IRIS_FRAME_DRAIN                0x08u
#define IRIS_FRAME_POLL                 0x10u
#define IRIS_FRAME_MORE_READY           0x20u   /* Out: additional decoded frame(s) queued in kernel FIFO */
#define IRIS_FRAME_SYNC                 0x40u   /* In: synchronous VT decode (extended bounded wait before NEED_MORE) */

typedef struct __attribute__((aligned(8))) XuanyuanIrisDeviceInfo {
    uint32_t version;
    uint32_t flags;
    uint32_t codecs_mask;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t fw_size;
} XuanyuanIrisDeviceInfo;

typedef struct __attribute__((aligned(8))) XuanyuanIrisSessionParams {
    uint32_t codec_type;
    uint32_t width;
    uint32_t height;
    uint32_t session_id;        /* Output */
    uint32_t domain;
    uint32_t fps;               /* Optional workload hint */
    uint32_t reserved0[3];
    uint32_t color_full_range;  /* Packed IRIS_COLOR_* field */
    uint32_t profile;
    uint32_t reserved1;
} XuanyuanIrisSessionParams;

typedef struct __attribute__((aligned(8))) XuanyuanIrisDecodeFrame {
    uint32_t session_id;
    uint32_t input_len;
    uint64_t input_user_addr;
    uint64_t in_tag;
    uint64_t out_tag;            /* Output frame token */
    uint64_t out_user_y;
    uint64_t out_user_uv;
    uint32_t out_stride;         /* Destination bytes per row */
    uint32_t flags;
} XuanyuanIrisDecodeFrame;

#ifdef __cplusplus
#define IRIS_ABI_ASSERT static_assert
#else
#define IRIS_ABI_ASSERT _Static_assert
#endif
IRIS_ABI_ASSERT(sizeof(XuanyuanIrisDeviceInfo) == 24 && __alignof__(XuanyuanIrisDeviceInfo) == 8, "Iris info ABI");
IRIS_ABI_ASSERT(sizeof(XuanyuanIrisSessionParams) == 48 && __alignof__(XuanyuanIrisSessionParams) == 8, "Iris session ABI");
IRIS_ABI_ASSERT(sizeof(XuanyuanIrisDecodeFrame) == 56 && __alignof__(XuanyuanIrisDecodeFrame) == 8, "Iris frame ABI");
#undef IRIS_ABI_ASSERT
