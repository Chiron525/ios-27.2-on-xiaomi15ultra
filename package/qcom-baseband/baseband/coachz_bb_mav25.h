/* SPDX-License-Identifier: BSD-2-Clause */
/* Mav25 QMI compatibility over a standard Qualcomm modem transport. */
#ifndef COACHZ_BB_MAV25_H
#define COACHZ_BB_MAV25_H

#include <stddef.h>

#include "coachz_bb_data.h"
#include "coachz_bb_qmux.h"

#define CBM_CHIP_ID 0x001f30e1u
#define CBM_SERIAL 0x5a17c0deu
#define CBM_SERIAL64 0x5a17c0de20260025ull
#define CBM_SVC_AUDIO 0xe1u
#define CBM_SVC_PDC 0x24u
#define CBM_SVC_DSD 0x2au
#define CBM_SVC_WMS 0x05u
#define CBM_WMS_RAW_SEND 0x0020u
#define CBM_SVC_VOICE 0x09u
#define CBM_VOICE_DIAL_CALL 0x0020u
#define CBM_VOICE_END_CALL 0x0021u
#define CBM_VOICE_ALL_CALL_STATUS_IND 0x002eu
#define CBM_SVC_MAVIMS 0xe6u
#define CBM_SVC_MFSE 0xe5u
#define CBM_SVC_ELQM 0xe7u
#define CBM_NAS_SET_SYS_SEL_PREF 0x0033u
#define CBM_NAS_GET_SYS_SEL_PREF 0x0034u
#define CBM_NAS_GET_IMS_PREF 0x0073u
#define CBM_NAS_IMS_PREF_IND 0x0074u
#define CBM_NAS_TLV_MODE_PREF 0x11u
#define CBM_NAS_TLV_CHANGE_DURATION 0x17u
#define CBM_NAS_TLV_NR_DISABLE_MODE 0x2eu
#define CBM_NAS_TLV_APPLE_ENABLE_NR 0xa5u
#define CBM_NAS_CHANGE_DURATION_POWER_CYCLE 0x00u
#define CBM_NAS_MODE_LTE 0x0010u
#define CBM_NAS_MODE_NR5G 0x0040u
#define CBM_NAS_DEFAULT_MODE_PREF 0x005cu
#define CBM_NAS_SYS_MODE_LTE 0x08u
#define CBM_NAS_SYS_MODE_NR5G 0x0cu
#define CBM_WDS_MODIFY_PROFILE 0x0028u
#define CBM_WDS_RESET_MODIFY_PROFILE 0x00c7u
#define CBM_UIM_PROVISION 0x0038u
#define CBM_UIM_MAP_SESSION 0x006eu
#define CBM_SIM_SLOTS 2u

enum cbm_request_policy {
    CBM_FORWARD, CBM_UNSUPPORTED, CBM_MODIFY_PROFILE, CBM_MAP_SESSION, CBM_OK, CBM_NAS_UAC_OK
};

static inline enum cbm_request_policy cbm_request(uint32_t service, uint32_t message)
{
    switch (service) {
    case CBM_SVC_PDC:
        if (message == 0x0027u) return CBM_UNSUPPORTED;
        break;
    case CBD_SVC_NAS:
        if (message == 0x1007u) return CBM_NAS_UAC_OK;
        if (message == 0x00e2u || message == 0x010bu || message == 0x1008u ||
            message == 0x555bu || message == 0x5562u || message == 0x556au ||
            message == 0x5576u || message == 0x5577u || message == 0x5578u)
            return CBM_OK;
        if ((message >= 0x5556u && message <= 0x557cu) || message == 0x00ebu ||
            message == 0x00ecu || (message >= 0x1002u && message <= 0x1006u))
            return CBM_UNSUPPORTED;
        break;
    case CBD_SVC_WDS:
        /* DeleteAllProfiles: QMIProfileManager handles the unsupported response. */
        if (message == 0x00cdu) return CBM_UNSUPPORTED;
        if (message == CBM_WDS_RESET_MODIFY_PROFILE) return CBM_MODIFY_PROFILE;
        if (message == 0x555bu || message == 0x5566u || message == 0x5568u ||
            message == 0x5569u || message == 0x5570u)
            return CBM_OK;
        if ((message >= 0x5556u && message <= 0x5572u) || message == 0x00b1u || message == 0x00e1u ||
            (message >= 0x00e5u && message <= 0x00e8u) || message == 0x0128u || message == 0x0129u)
            return CBM_UNSUPPORTED;
        break;
    case CBD_SVC_UIM:
        if (message == CBM_UIM_MAP_SESSION) return CBM_MAP_SESSION;
        if (message >= 0x5558u && message <= 0x555fu) return CBM_UNSUPPORTED;
        break;
    case CBM_SVC_DSD:
        if (message >= 0x5550u && message <= 0x5553u) return CBM_UNSUPPORTED;
        break;
    case CBM_SVC_VOICE:
        if (message == 0x5562u) return CBM_OK;
        break;
    }
    return CBM_FORWARD;
}

static inline int cbm_private_ok(uint32_t service, uint32_t message)
{
    if (service == CBM_SVC_AUDIO) return 1;
    if (service == CBM_SVC_MAVIMS) return message == 0x0001u;
    if (service == CBM_SVC_MFSE) return message == 0x0800u;
    if (service == CBM_SVC_ELQM) return message == 0x0001u || message == 0x0003u;
    if (service != CBD_SVC_BSP) return 0;
    switch (message) {
    case 0x8801u: case 0x8802u: case 0xe009u: case 0xe00fu: case 0xe014u: case 0xe018u: case 0xe029u:
        return 1;
    default:
        return 0;
    }
}

static inline int cbm_vendor_tlv(uint32_t service, uint32_t message, uint8_t type)
{
    if (service == CBM_SVC_VOICE && message == CBM_VOICE_DIAL_CALL)
        return type == 0x60u || type == 0x61u;
    if (service == CBD_SVC_NAS) {
        switch (type) {
        case 0xa0u: case 0xa1u: case 0xa2u: case 0xa3u: case 0xa4u: case CBM_NAS_TLV_APPLE_ENABLE_NR: case 0xa6u:
        case 0xa8u: case 0xafu: case 0xb0u: case 0xb2u: case 0xc0u: case 0xd0u: case 0xd1u: case 0xe0u:
            return 1;
        default:
            return 0;
        }
    }
    if (service == CBD_SVC_WDS) {
        switch (type) {
        case 0x90u: case 0x91u: case 0x9bu: case 0x9cu: case 0xa1u: case 0xa2u: case 0xaau: case 0xaeu:
        case 0xafu: case 0xbdu: case 0xc1u: case 0xc2u: case 0xd0u: case 0xd1u: case 0xddu:
            return 1;
        default:
            return 0;
        }
    }
    return 0;
}

/* Return a complete filtered SDU. Validate before copying so a malformed request never reaches QRTR. */
static inline uint32_t cbm_filter(uint32_t service, const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
    if (!sdu || !cbd_sdu_ok(sdu, n) || CBQ_SDU_HDR + cbd_rd16(sdu + 5) != n || n > room) return 0;
    __builtin_memcpy(out, sdu, CBQ_SDU_HDR);
    const uint32_t message = cbd_rd16(sdu + 3u);
    uint32_t write = CBQ_SDU_HDR;
    for (uint32_t at = CBQ_SDU_HDR; at < n;) {
        const uint32_t tlv_len = 3u + cbd_rd16(sdu + at + 1);
        if (!cbm_vendor_tlv(service, message, sdu[at])) {
            __builtin_memcpy(out + write, sdu + at, tlv_len);
            write += tlv_len;
        }
        at += tlv_len;
    }
    cbd_wr16(out + 5, write - CBQ_SDU_HDR);
    return write;
}

static inline int cbm_nas_apple_enable_nr(const uint8_t *sdu, uint32_t n)
{
    if (!sdu || n < CBQ_SDU_HDR || CBQ_SDU_HDR + cbd_rd16(sdu + 5u) != n ||
        sdu[0] != CBQ_QMI_REQUEST || cbd_rd16(sdu + 3u) != CBM_NAS_SET_SYS_SEL_PREF) return -1;
    uint32_t len = 0;
    const uint8_t *enable_nr = cbd_find(sdu, n, CBM_NAS_TLV_APPLE_ENABLE_NR, &len);
    return enable_nr && len == 1u ? enable_nr[0] != 0 : -1;
}

/* Respect the subscription's RAT selection, including requests split across NAS transactions.
 * Return zero if an Apple RAT request cannot be translated as a complete, volatile update. */
static inline uint32_t cbm_nas_select_5g_sa_ex(uint8_t *sdu, uint32_t n, uint32_t room,
    int32_t last_mode_pref, int32_t last_nr_sent, int apple_enable_nr,
    int32_t *mode_out, int32_t *orig_out, int32_t *sent_out)
{
    if (!sdu || !cbd_sdu_ok(sdu, n) || CBQ_SDU_HDR + cbd_rd16(sdu + 5u) != n ||
        sdu[0] != CBQ_QMI_REQUEST || cbd_rd16(sdu + 3u) != CBM_NAS_SET_SYS_SEL_PREF) return n;

    if (apple_enable_nr >= 0) {
        uint8_t *pref = NULL, *duration = NULL, *nr = NULL;
        for (uint32_t at = CBQ_SDU_HDR; at < n;) {
            const uint32_t len = cbd_rd16(sdu + at + 1u);
            uint8_t **value = NULL;
            uint32_t expected = 0;
            switch (sdu[at]) {
            case CBM_NAS_TLV_MODE_PREF: value = &pref; expected = 2u; break;
            case CBM_NAS_TLV_CHANGE_DURATION: value = &duration; expected = 1u; break;
            case CBM_NAS_TLV_NR_DISABLE_MODE: value = &nr; expected = 4u; break;
            }
            if (value) {
                if (*value || len != expected) return 0;
                *value = sdu + at + 3u;
            }
            at += 3u + len;
        }

        // Reserve all required TLVs before changing the packet. Every Apple RAT switch is volatile.
        const uint32_t extra = (pref ? 0u : 5u) + (duration ? 0u : 4u) + (apple_enable_nr && !nr ? 7u : 0u);
        if (room < n || room - n < extra || cbd_rd16(sdu + 5u) > UINT16_MAX - extra) return 0;

        const uint16_t base_mode = pref ? cbd_rd16(pref) :
            (last_mode_pref >= 0 ? (uint16_t)last_mode_pref : CBM_NAS_DEFAULT_MODE_PREF);
        const uint16_t want_mode = apple_enable_nr ? (base_mode | CBM_NAS_MODE_NR5G | CBM_NAS_MODE_LTE) :
            ((base_mode & ~CBM_NAS_MODE_NR5G) | CBM_NAS_MODE_LTE);
        if (pref) {
            cbd_wr16(pref, want_mode);
        } else {
            uint8_t mode[2];
            cbd_wr16(mode, want_mode);
            n += cbd_tlv(sdu + n, room - n, CBM_NAS_TLV_MODE_PREF, mode, sizeof mode);
        }

        const uint8_t power_cycle = CBM_NAS_CHANGE_DURATION_POWER_CYCLE;
        if (duration) *duration = power_cycle;
        else n += cbd_tlv(sdu + n, room - n, CBM_NAS_TLV_CHANGE_DURATION, &power_cycle, sizeof power_cycle);

        // The LTE-only mode mask disables NR when the incoming request has no NR Disable Mode.
        const int32_t original = nr ? (int32_t)cbd_rd32(nr) : (apple_enable_nr ? -2 : -3);
        const int32_t sent = apple_enable_nr ? 0 : (nr ? 1 : -1);
        if (nr) cbd_wr32(nr, (uint32_t)sent);
        else if (apple_enable_nr) n += cbd_tlv_u32(sdu + n, room - n, CBM_NAS_TLV_NR_DISABLE_MODE, 0u);

        cbd_wr16(sdu + 5u, n - CBQ_SDU_HDR);
        if (mode_out) *mode_out = want_mode;
        if (orig_out) *orig_out = original;
        if (sent_out) *sent_out = sent;
        return n;
    }

    uint32_t len = 0;
    const uint8_t *pref = cbd_find(sdu, n, CBM_NAS_TLV_MODE_PREF, &len);
    if (pref && len != 2u) return n;
    const int32_t mode_pref = pref ? (int32_t)cbd_rd16(pref) : last_mode_pref;
    if (pref && mode_out) *mode_out = mode_pref;
    const int nr_allowed = mode_pref < 0 || (mode_pref & CBM_NAS_MODE_NR5G) != 0;

    const uint8_t *nr = cbd_find(sdu, n, CBM_NAS_TLV_NR_DISABLE_MODE, &len);
    if (nr) {
        if (len != 4u) return n;
        const uint32_t mode = cbd_rd32(nr);
        const int enable = nr_allowed && mode == 1u;
        if (orig_out) *orig_out = (int32_t)mode;
        if (enable) cbd_wr32(sdu + (nr - sdu), 0u);
        if (sent_out) *sent_out = enable ? 0 : (int32_t)mode;
        return n;
    }

    if (!pref || !nr_allowed || last_nr_sent == 0 || room < n + 7u ||
        cbd_rd16(sdu + 5u) > UINT16_MAX - 7u) return n;
    cbd_tlv_u32(sdu + n, room - n, CBM_NAS_TLV_NR_DISABLE_MODE, 0u);
    cbd_wr16(sdu + 5u, n + 7u - CBQ_SDU_HDR);
    if (orig_out) *orig_out = -2;
    if (sent_out) *sent_out = 0;
    return n + 7u;
}

static inline uint32_t cbm_nas_select_5g_sa(uint8_t *sdu, uint32_t n, uint32_t room,
    int32_t last_mode_pref, int32_t last_nr_sent, int32_t *mode_out, int32_t *orig_out, int32_t *sent_out)
{
    return cbm_nas_select_5g_sa_ex(sdu, n, room, last_mode_pref, last_nr_sent, -1, mode_out, orig_out, sent_out);
}

static inline int cbm_nas_enable_5g_sa(uint8_t *sdu, uint32_t n, int32_t *orig_out, int32_t *sent_out)
{
    // A present TLV leaves equal outputs or reports the 1-to-0 rewrite.
    int32_t orig = -1, sent = -2;
    (void)cbm_nas_select_5g_sa(sdu, n, n, -1, -1, NULL, &orig, &sent);
    if (orig != -1 || sent != -2) {
        if (orig_out) *orig_out = orig;
        if (sent_out) *sent_out = sent;
    }
    return orig == 1 && sent == 0;
}

static inline uint32_t cbm_wms_ensure_nas_sms(uint8_t *sdu, uint32_t n, uint32_t room, int *injected_out)
{
    if (injected_out) *injected_out = 0;
    if (!sdu || !cbd_sdu_ok(sdu, n) || CBQ_SDU_HDR + cbd_rd16(sdu + 5u) != n ||
        sdu[0] != CBQ_QMI_REQUEST || cbd_rd16(sdu + 3u) != CBM_WMS_RAW_SEND) return n;

    uint32_t len = 0;
    if (cbd_find(sdu, n, 0x13u, &len) || room < n + 4u ||
        cbd_rd16(sdu + 5u) > UINT16_MAX - 4u) return n;
    const uint8_t nas = 0;
    cbd_tlv(sdu + n, room - n, 0x13u, &nas, sizeof nas);
    cbd_wr16(sdu + 5u, n + 4u - CBQ_SDU_HDR);
    if (injected_out) *injected_out = 1;
    return n + 4u;
}

/* Supply Voice | SMS when the modem cannot return the IMS preference. */
static inline uint32_t cbm_nas_synth_ims_pref(const uint8_t *sdu, uint32_t n, uint8_t sys_mode,
    uint8_t *out, uint32_t room)
{
    if (!sdu || !out || room < 26u ||
        (sys_mode != CBM_NAS_SYS_MODE_LTE && sys_mode != CBM_NAS_SYS_MODE_NR5G) ||
        !cbd_sdu_ok(sdu, n) || sdu[0] != CBQ_QMI_RESPONSE ||
        cbd_rd16(sdu + 3u) != CBM_NAS_GET_IMS_PREF || cbd_error(sdu, n) != 0x0003u) return 0;

    const uint8_t pref[9] = {sys_mode, 0x03u, 0, 0, 0, 0, 0, 0, 0};
    const uint32_t size = cbd_request(out, cbd_rd16(sdu + 1u), CBM_NAS_GET_IMS_PREF, 19u);
    out[0] = CBQ_QMI_RESPONSE;
    cbq_tlv_result(out + CBQ_SDU_HDR, 0);
    cbd_tlv(out + 14u, room - 14u, 0x10u, pref, sizeof pref);
    return size;
}

/* Restore the missing IMS Voice capability bit on LTE and NR. */
static inline int cbm_nas_patch_ims_pref(uint8_t *sdu, uint32_t n)
{
    if (!sdu || !cbd_sdu_ok(sdu, n) || CBQ_SDU_HDR + cbd_rd16(sdu + 5) != n) return 0;

    const uint32_t msg = cbd_rd16(sdu + 3u);
    uint8_t target_tlv;
    if (sdu[0] == CBQ_QMI_RESPONSE && msg == CBM_NAS_GET_IMS_PREF && !cbd_error(sdu, n))
        target_tlv = 0x10u;
    else if (sdu[0] == CBQ_QMI_INDICATION && msg == CBM_NAS_IMS_PREF_IND)
        target_tlv = 0x01u;
    else
        return 0;

    for (uint32_t at = CBQ_SDU_HDR; at < n; at += 3u + cbd_rd16(sdu + at + 1u)) {
        if (sdu[at] != target_tlv || cbd_rd16(sdu + at + 1u) != 9u) continue;
        uint8_t *v = sdu + at + 3u;
        if (v[0] != CBM_NAS_SYS_MODE_LTE && v[0] != CBM_NAS_SYS_MODE_NR5G) return 0;
        const uint64_t mask = (uint64_t)cbd_rd32(v + 1u) | ((uint64_t)cbd_rd32(v + 5u) << 32);
        if (!mask || (mask & 1ull)) return 0;
        v[1] |= 1u;
        return 1;
    }
    return 0;
}

static inline uint32_t cbm_chip_info(uint8_t *out, uint32_t room)
{
    if (room < 22u) return 0;
    uint8_t serial[8];
    cbd_wr32(serial, (uint32_t)CBM_SERIAL64);
    cbd_wr32(serial + 4, (uint32_t)(CBM_SERIAL64 >> 32));
    const uint32_t size = cbd_bsp_chip_info(CBM_CHIP_ID, CBM_SERIAL, out, room);
    return size + cbd_tlv(out + size, room - size, 0x10, serial, sizeof serial);
}

struct cbm_sim_identity {
    uint8_t iccid[CBD_ICCID_BYTES], imsi[CBD_IMSI_BYTES];
    uint8_t iccid_known, imsi_known;
};

static inline uint32_t cbm_activation(const struct cbm_sim_identity sim[CBM_SIM_SLOTS], uint32_t slot_mask,
    uint8_t *out, uint32_t room)
{
    const uint8_t card_provisioned = CBD_CARD_PROVISIONED, accepted = CBD_ACCEPTED, no = 0;
    /* Reserve the largest possible reply before appending variable length fields. */
    if (room < 96u) return 0;
    uint32_t size = cbd_activation_state(out, room, sim[0].iccid_known ? sim[0].iccid : NULL,
        sim[0].imsi_known ? sim[0].imsi : NULL);
    if (!sim[0].iccid_known && sim[0].imsi_known)
        size += cbd_tlv(out + size, room - size, 0x43, sim[0].imsi, CBD_IMSI_BYTES);
    if ((slot_mask & 2u) || sim[1].iccid_known || sim[1].imsi_known)
        size += cbd_tlv(out + size, room - size, 0x51, &card_provisioned, 1);
    size += cbd_tlv(out + size, room - size, 0x53, &accepted, 1);
    size += cbd_tlv(out + size, room - size, 0x54, &accepted, 1);
    size += cbd_tlv(out + size, room - size, 0x58, &no, 1);
    size += cbd_tlv(out + size, room - size, 0x59, &no, 1);
    size += cbd_tlv(out + size, room - size, 0x63, &no, 1);
    size += cbd_tlv(out + size, room - size, 0x64, &no, 1);
    if (sim[1].iccid_known) size += cbd_tlv(out + size, room - size, 0x46, sim[1].iccid, CBD_ICCID_BYTES);
    if (sim[1].imsi_known) size += cbd_tlv(out + size, room - size, 0x47, sim[1].imsi, CBD_IMSI_BYTES);
    return size;
}

/* Session type in UIM ReadTransparent TLV 0x01: GW primary/secondary and card slots 1/2. */
static inline uint32_t cbm_sim_slot(const uint8_t *sdu, uint32_t n)
{
    uint32_t len = 0;
    const uint8_t *session = cbd_find(sdu, n, 0x01, &len);
    return session && len >= 1u && (session[0] == 2u || session[0] == 7u) ? 1u : 0u;
}

struct cbm_uim_map { uint8_t session, slot; };

static inline struct cbm_uim_map cbm_uim_map_session(const uint8_t *sdu, uint32_t n)
{
    uint32_t size = 0;
    const uint8_t *mapping = cbd_find(sdu, n, 0x01, &size);
    struct cbm_uim_map map = { mapping && size >= 1u ? mapping[0] : (uint8_t)0xffu, 1u };
    if (mapping && size >= 2u) {
        map.slot = mapping[1];
    } else {
        const uint8_t *slot = cbd_find(sdu, n, 0x10, &size);
        if (slot && size >= 1u) map.slot = slot[0];
    }
    return map;
}

struct cbm_uim_app { uint8_t aid[32], aid_len; uint8_t type, state, pin; };
struct cbm_uim_cards {
    struct cbm_uim_app app[CBM_SIM_SLOTS];
    uint16_t primary, secondary;
    uint8_t present_mask, ready_mask;
};

static inline int cbm_uim_card_layout(struct cbm_uim_cards *cards, const uint8_t *p, uint32_t n, int extended)
{
    struct cbm_uim_cards parsed;
    __builtin_memset(&parsed, 0, sizeof parsed);
    uint32_t at = 0;
    parsed.primary = parsed.secondary = 0xffffu;
    if (extended) {
        for (unsigned role = 0; role < 2; role++) {
            if (at >= n) return 0;
            const uint32_t entries = p[at++];
            if (entries > 5u || entries * 2u > n - at) return 0;
            if (role == 0 && entries >= 1u) parsed.primary = cbd_rd16(p + at);
            if (role == 0 && entries >= 2u) parsed.secondary = cbd_rd16(p + at + 2);
            at += entries * 2u;
        }
    } else {
        if (n < 9u) return 0;
        parsed.primary = cbd_rd16(p);
        parsed.secondary = cbd_rd16(p + 4);
        at = 8;
    }
    if (at >= n) return 0;
    const uint32_t slots = p[at++];
    if (slots > (extended ? 5u : CBM_SIM_SLOTS)) return 0;
    for (uint32_t slot = 0; slot < slots; slot++) {
        if (n - at < 6u) return 0;
        const uint8_t present = p[at] == 1u && p[at + 4] == 0u;
        const uint8_t upin = p[at + 1];
        const uint32_t apps = p[at + 5];
        if (apps > (extended ? 20u : 8u)) return 0;
        at += 6u;
        if (present && slot < CBM_SIM_SLOTS) parsed.present_mask |= 1u << slot;
        for (uint32_t a = 0; a < apps; a++) {
            if (n - at < 14u) return 0;
            const uint32_t aid_len = p[at + 6];
            if (aid_len > 32u || n - at < 14u + aid_len) return 0;
            const uint32_t type = p[at], state = p[at + 1], replace = p[at + 7 + aid_len];
            const uint32_t pin = replace == 1u ? upin : p[at + 8 + aid_len];
            if (present && slot < CBM_SIM_SLOTS && (type == 1u || type == 2u)) {
                struct cbm_uim_app *app = &parsed.app[slot];
                if (!app->type || (app->type == 1u && type == 2u)) {
                    app->type = (uint8_t)type;
                    app->state = (uint8_t)state;
                    app->pin = (uint8_t)pin;
                }
                if (state == 7u) parsed.ready_mask |= 1u << slot;
                if (type == 2u && state == 1u && replace <= 1u && (pin == 0u || pin == 2u || pin == 3u) &&
                    aid_len && !app->aid_len) {
                    app->aid_len = (uint8_t)aid_len;
                    __builtin_memcpy(app->aid, p + at + 7, aid_len);
                }
            }
            at += 14u + aid_len;
        }
    }
    if (at != n) return 0;
    *cards = parsed;
    return 1;
}

static inline int cbm_uim_slot_flag(const uint8_t *v, uint32_t n, unsigned slot, uint8_t expected)
{
    if (!v) return 1;
    if (!n || v[0] > 5u || n != 1u + v[0]) return 0;
    return slot >= v[0] || v[slot + 1] == expected;
}

static inline int cbm_uim_card_status(struct cbm_uim_cards *cards, const uint8_t *sdu, uint32_t n)
{
    if (!cbd_sdu_ok(sdu, n)) return 0;
    const uint32_t message = cbd_rd16(sdu + 3);
    const int indication = sdu[0] == CBQ_QMI_INDICATION && message == 0x0032u;
    if (!indication && (sdu[0] != CBQ_QMI_RESPONSE || message != 0x002fu || cbd_error(sdu, n))) return 0;
    uint32_t size = 0, valid_size = 0, busy_size = 0;
    const uint8_t *value = cbd_find(sdu, n, indication ? 0x12u : 0x13u, &size);
    const int extended = value != NULL;
    if (!value) value = cbd_find(sdu, n, 0x10, &size);
    if (!value || !cbm_uim_card_layout(cards, value, size, extended)) return 0;
    const uint8_t *valid = cbd_find(sdu, n, indication ? 0x11u : 0x12u, &valid_size);
    const uint8_t *busy = indication ? NULL : cbd_find(sdu, n, 0x15u, &busy_size);
    for (unsigned slot = 0; slot < CBM_SIM_SLOTS; slot++) {
        if (!cbm_uim_slot_flag(valid, valid_size, slot, 1u)) {
            cards->present_mask &= ~(1u << slot);
            cards->ready_mask &= ~(1u << slot);
            cards->app[slot].aid_len = 0;
        }
        if (!cbm_uim_slot_flag(busy, busy_size, slot, 0u)) cards->app[slot].aid_len = 0;
    }
    return 1;
}

/* A mapping request permits fallback to the physical slot corresponding to the GW role. */
static inline uint8_t cbm_uim_fallback_slot(const struct cbm_uim_cards *cards,
    const uint8_t slots[CBM_SIM_SLOTS], uint8_t sent, unsigned role)
{
    const uint8_t slot = (uint8_t)(role + 1u);
    if (slots[role] || (sent & (1u << role)) || !cards->app[role].aid_len ||
        (cards->ready_mask & (1u << role)) || (role ? cards->secondary : cards->primary) != 0xffffu ||
        slots[1u - role] == slot)
        return 0;
    return slot;
}

static inline uint32_t cbm_uim_provision(const struct cbm_uim_cards *cards, uint8_t slot, uint8_t session,
    uint16_t txn, uint8_t *out, uint32_t room)
{
    if (room < 49u || !slot || slot > CBM_SIM_SLOTS || (session != 0u && session != 2u)) return 0;
    const struct cbm_uim_app *app = &cards->app[slot - 1u];
    if ((session ? cards->secondary : cards->primary) != 0xffffu || !app->aid_len || app->aid_len > sizeof app->aid)
        return 0;
    const uint8_t change[2] = { session, 1u };
    uint8_t info[34] = { slot, app->aid_len };
    __builtin_memcpy(info + 2, app->aid, app->aid_len);
    out[0] = CBQ_QMI_REQUEST;
    cbd_wr16(out + 1, txn);
    cbd_wr16(out + 3, CBM_UIM_PROVISION);
    uint32_t size = CBQ_SDU_HDR;
    size += cbd_tlv(out + size, room - size, 0x01, change, sizeof change);
    size += cbd_tlv(out + size, room - size, 0x10, info, 2u + app->aid_len);
    cbd_wr16(out + 5, size - CBQ_SDU_HDR);
    return size;
}

#endif /* COACHZ_BB_MAV25_H */
