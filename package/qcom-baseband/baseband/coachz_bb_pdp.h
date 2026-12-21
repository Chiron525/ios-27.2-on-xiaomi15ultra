/* SPDX-License-Identifier: BSD-2-Clause */
/* WDS lifecycle observation, not a dialler. Wire facts: libqmi data/qmi-service-wds.json.
 * Four native contexts use mux 1..4; IPv4 and IPv6 have distinct WDS clients on the same mux.
 * The control bridge owns this state under its lock. DAD targets are cached per active IPv6 mux. */
#ifndef COACHZ_BB_PDP_H
#define COACHZ_BB_PDP_H
#include "coachz_bb_data.h"
#include "coachz_bb_qmux.h"
#define CBP_INTERFACES 4u
#define CBP_START 0x20u
#define CBP_STOP 0x21u
#define CBP_STATUS 0x22u
#define CBP_SETTINGS 0x2du
#define CBP_FAMILY 0x4du
#define CBP_ERR_NO_EFFECT 0x1au
#define CBP_SETTINGS_IPV4 0x01u
#define CBP_SETTINGS_IPV6 0x02u
#define CBP_SETTINGS_IPV4_DNS 0x04u
#define CBP_SETTINGS_IPV6_DNS 0x08u
#define CBP_DAD_COMPLETE_IND 0x5561u
#define CBP_DAD_CACHE_MAX 4u
#define CBP_DAD_FRAME_SIZE 33u

struct cbp_dad_cache {
    uint8_t addrs[CBP_DAD_CACHE_MAX][16];
    uint8_t count, next;
};
static inline int cbp_ipv6_global_unicast(const uint8_t addr[16])
{
    if (!addr || addr[0] == 0xffu || (addr[0] == 0xfeu && (addr[1] & 0xc0u) == 0x80u)) return 0;
    uint8_t prefix = 0;
    for (uint32_t i = 0; i < 15u; i++) prefix |= addr[i];
    return prefix != 0u || addr[15] > 1u;
}
static inline int cbp_parse_ipv6_dad_ns(const uint8_t *pkt, uint32_t len, uint8_t out_target[16])
{
    if (!pkt || !out_target || len < 64u || (pkt[0] >> 4) != 6u || pkt[6] != 58u) return 0;
    const uint32_t pay_len = ((uint32_t)pkt[4] << 8) | pkt[5];
    if (pay_len < 24u || 40u + pay_len > len || pkt[40] != 135u || pkt[41] != 0u) return 0;

    for (uint32_t i = 8u; i < 24u; i++)
        if (pkt[i]) return 0;
    static const uint8_t solicited_prefix[13] = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xff };
    const uint8_t *target = pkt + 48u;
    for (uint32_t i = 0; i < sizeof solicited_prefix; i++)
        if (pkt[24u + i] != solicited_prefix[i]) return 0;
    for (uint32_t i = 13u; i < 16u; i++)
        if (pkt[24u + i] != target[i]) return 0;
    if (!cbp_ipv6_global_unicast(target)) return 0;

    for (uint32_t i = 0; i < 16u; i++) out_target[i] = target[i];
    return 1;
}
static inline void cbp_dad_record(struct cbp_dad_cache *c, const uint8_t target[16])
{
    for (uint32_t i = 0; i < c->count; i++) {
        uint32_t j = 0;
        while (j < 16u && c->addrs[i][j] == target[j]) j++;
        if (j == 16u) return;
    }
    const uint32_t slot = c->count < CBP_DAD_CACHE_MAX ? c->count++ : c->next;
    for (uint32_t i = 0; i < 16u; i++) c->addrs[slot][i] = target[i];
    c->next = (uint8_t)((slot + 1u) % CBP_DAD_CACHE_MAX);
}
static inline uint32_t cbp_build_dad_complete(uint8_t cid, const uint8_t target[16], uint8_t *out, uint32_t room)
{
    if (!target || !out || room < CBP_DAD_FRAME_SIZE) return 0;
    uint8_t value[17], tlv[20];
    for (uint32_t i = 0; i < 16u; i++) value[i] = target[i];
    value[16] = 64u;
    const uint32_t len = cbd_tlv(tlv, sizeof tlv, 0x01, value, sizeof value);
    return cbq_private_indication(CBP_DAD_COMPLETE_IND, CBD_SVC_WDS, cid, tlv, len, out, room);
}
struct cbp_client {
    uint16_t bind_txn, family_txn, start_txn, stop_txn, settings_txn;
    uint8_t bind_pending, family_pending, start_pending, stop_pending, settings_pending;
    uint8_t mux, next_mux, family, next_family, start_family, active, settings;
    uint32_t handle;
};
static inline uint32_t cbp_family_bit(uint32_t family) { return family == 4u ? 1u : family == 6u ? 2u : 0u; }
static inline uint32_t cbp_byte(const uint8_t *sdu, uint32_t n, uint32_t type)
{
    uint32_t len = 0;
    const uint8_t *v = cbd_find(sdu, n, type, &len);
    return v && len == 1u ? *v : 0u;
}
static inline int cbp_mux_ok(uint32_t mux) { return mux >= 1u && mux <= CBP_INTERFACES; }
static inline int cbp_has_field(const uint8_t *sdu, uint32_t n, uint32_t type, uint32_t expected)
{
    uint32_t size = 0;
    return cbd_find(sdu, n, type, &size) && size == expected;
}
static inline int cbp_observe(struct cbp_client *c, const uint8_t *sdu, uint32_t n)
{
    if (!cbd_sdu_ok(sdu, n)) return 0;
    const uint32_t id = cbd_rd16(sdu + 3), txn = cbd_rd16(sdu + 1);
    if (sdu[0] == 0u) {
        if (id == CBD_WDS_BIND_MUX_DATA_PORT) {
            c->bind_txn = (uint16_t)txn;
            c->next_mux = (uint8_t)cbp_byte(sdu, n, 0x11);
            c->bind_pending = 1;
        } else if (id == CBP_FAMILY) {
            c->family_txn = (uint16_t)txn;
            c->next_family = (uint8_t)cbp_byte(sdu, n, 1);
            c->family_pending = 1;
        } else if (id == CBP_START) {
            c->start_txn = (uint16_t)txn;
            c->start_pending = 1;
            c->start_family = (uint8_t)cbp_byte(sdu, n, 0x19);
        } else if (id == CBP_SETTINGS) {
            c->settings_txn = (uint16_t)txn;
            c->settings_pending = 1;
        } else if (id == CBP_STOP) {
            c->stop_txn = (uint16_t)txn;
            c->stop_pending = 1;
        } else return 0;
        return 1;
    }
    if (sdu[0] == 2u) {
        const uint32_t error = cbd_error(sdu, n);
        if (id == CBD_WDS_BIND_MUX_DATA_PORT && c->bind_pending && txn == c->bind_txn) {
            c->bind_pending = 0;
            if (!error) { c->mux = c->next_mux; c->active = c->settings = 0; c->handle = 0; }
        } else if (id == CBP_FAMILY && c->family_pending && txn == c->family_txn) {
            c->family_pending = 0;
            if (!error && cbp_family_bit(c->next_family)) c->family = c->next_family;
        } else if (id == CBP_START && c->start_pending && txn == c->start_txn) {
            c->start_pending = 0;
            if (!error || error == CBP_ERR_NO_EFFECT) {
                const uint32_t handle = cbd_u32(sdu, n, 1);
                if (handle != 0xffffffffu || error == CBP_ERR_NO_EFFECT) {
                    if (handle != 0xffffffffu) c->handle = handle;
                    if (cbp_family_bit(c->start_family)) c->family = c->start_family;
                    c->active = 1;
                }
            }
        } else if (id == CBP_STOP && c->stop_pending && txn == c->stop_txn) {
            c->stop_pending = 0;
            if (!error) { c->active = c->settings = 0; c->handle = 0; }
        } else if (id == CBP_SETTINGS && c->settings_pending && txn == c->settings_txn) {
            c->settings_pending = 0;
            if (!error) {
                const uint32_t family = cbp_byte(sdu, n, 0x2b);
                if (cbp_family_bit(family)) c->family = (uint8_t)family;
                c->settings = 0;
                if (cbp_has_field(sdu, n, 0x1e, 4u)) c->settings |= CBP_SETTINGS_IPV4;
                if (cbp_has_field(sdu, n, 0x25, 17u)) c->settings |= CBP_SETTINGS_IPV6;
                if (cbp_has_field(sdu, n, 0x15, 4u) || cbp_has_field(sdu, n, 0x16, 4u))
                    c->settings |= CBP_SETTINGS_IPV4_DNS;
                if (cbp_has_field(sdu, n, 0x27, 16u) || cbp_has_field(sdu, n, 0x28, 16u))
                    c->settings |= CBP_SETTINGS_IPV6_DNS;
            }
        } else if (id == CBP_STATUS && !error) {
            const uint32_t status = cbp_byte(sdu, n, 1);
            if (status < 1u || status > 2u) return 0;
            c->active = status == 2u;
            if (!c->active) { c->settings = 0; c->handle = 0; }
        } else return 0;
        return 1;
    }
    if (sdu[0] == 4u && id == CBP_STATUS) {
        uint32_t len;
        const uint8_t *v = cbd_find(sdu, n, 1, &len);
        if (!v || len != 2u || v[0] < 1u || v[0] > 2u) return 0;
        const uint32_t family = cbp_byte(sdu, n, 0x12);
        if (cbp_family_bit(family) && family != c->family && c->active) return 0;
        if (cbp_family_bit(family)) c->family = (uint8_t)family;
        c->active = v[0] == 2u;
        if (!c->active) { c->settings = 0; c->handle = 0; }
        return 1;
    }
    return 0;
}
/* A disconnect on one address family must not tear down the other family's interface. */
static inline uint32_t cbp_active_families(const struct cbp_client *clients, uint32_t n, uint32_t mux)
{
    uint32_t mask = 0;
    for (uint32_t i = 0; i < n; i++)
        if (clients[i].mux == mux && clients[i].active) mask |= cbp_family_bit(clients[i].family);
    return mask;
}
#endif
