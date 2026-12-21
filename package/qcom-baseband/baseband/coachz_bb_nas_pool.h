/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef COACHZ_BB_NAS_POOL_H
#define COACHZ_BB_NAS_POOL_H

#include "coachz_bb_data.h"
#include "coachz_bb_qmux.h"

#define CBQ_NAS_POOL_SUBS 2u
#define CBQ_NAS_POOL_PORT(sub) (CBQ_PORT_BASE + CBQ_MAX_CLIENTS + (uint32_t)(sub))
#define CBN_INFLIGHT 64u
#define CBN_IND_REGISTER 0x0003u
#define CBN_BIND_SUBSCRIPTION 0x0045u

enum cbn_bound_state { CBN_UNBOUND, CBN_BINDING, CBN_BOUND };

struct cbn_client { uint8_t sub, bound; };
struct cbn_txn {
    uint8_t used, channel, cid, is_bind;
    uint16_t slot, pool_txn, host_txn;
};
struct cbn_pool {
    uint8_t bound_state, count, rebind_pending, ind_replay_pending;
    uint16_t next_txn;
    uint32_t ind_reg_mask[4];
    uint32_t saved_ind_reg_mask[4];
    /* Packed in send order. A full pool evicts the oldest outstanding request. */
    struct cbn_txn inflight[CBN_INFLIGHT];
};
struct cbn_state {
    struct cbn_client client[CBQ_MAX_CLIENTS];
    struct cbn_pool pool[CBQ_NAS_POOL_SUBS];
};

static inline int cbn_port(uint32_t port)
{
    return port - CBQ_NAS_POOL_PORT(0) < CBQ_NAS_POOL_SUBS;
}
static inline int cbn_host_client(const struct cbq_client *client)
{
    return client->used && client->channel < CBQ_CHANNELS && client->service == CBD_SVC_NAS;
}
static inline void cbn_client_init(struct cbn_state *nas, unsigned slot)
{
    nas->client[slot] = (struct cbn_client){ 0, 0 };
}
static inline void cbn_reset(struct cbn_state *nas)
{
    __builtin_memset(nas->client, 0, sizeof nas->client);
    for (unsigned sub = 0; sub < CBQ_NAS_POOL_SUBS; sub++) {
        /* Keep the sequence across server changes so delayed replies miss the new table. */
        struct cbn_pool *pool = &nas->pool[sub];
        pool->bound_state = CBN_UNBOUND;
        pool->count = 0;
        pool->rebind_pending = 0;
        pool->ind_replay_pending = 0;
        __builtin_memset(pool->ind_reg_mask, 0, sizeof pool->ind_reg_mask);
        __builtin_memset(pool->saved_ind_reg_mask, 0, sizeof pool->saved_ind_reg_mask);
        __builtin_memset(pool->inflight, 0, sizeof pool->inflight);
    }
}

/* Preserve host client subscription bindings across NAS server bounce/reset and arm auto-rebind. */
static inline void cbn_reset_preserve_clients(struct cbn_state *nas, const struct cbq_bridge *bridge)
{
    for (unsigned sub = 0; sub < CBQ_NAS_POOL_SUBS; sub++) {
        struct cbn_pool *pool = &nas->pool[sub];
        int has_client = 0;
        for (unsigned slot = 0; slot < CBQ_MAX_CLIENTS; slot++) {
            if (cbn_host_client(&bridge->client[slot]) && nas->client[slot].bound && nas->client[slot].sub == sub) {
                has_client = 1;
                break;
            }
        }
        int has_mask = 0;
        for (unsigned w = 0; w < 4; w++) {
            if (pool->ind_reg_mask[w]) {
                pool->saved_ind_reg_mask[w] |= pool->ind_reg_mask[w];
                has_mask = 1;
            }
        }
        const int was_active = (pool->bound_state != CBN_UNBOUND) || has_client;
        pool->bound_state = CBN_UNBOUND;
        pool->count = 0;
        pool->rebind_pending = was_active ? 1u : 0u;
        pool->ind_replay_pending = (was_active && has_mask) ? 1u : 0u;
        __builtin_memset(pool->ind_reg_mask, 0, sizeof pool->ind_reg_mask);
        __builtin_memset(pool->inflight, 0, sizeof pool->inflight);
    }
}

static inline void cbn_take(struct cbn_pool *pool, unsigned index)
{
    --pool->count;
    if (index < pool->count)
        __builtin_memmove(&pool->inflight[index], &pool->inflight[index + 1],
            (pool->count - index) * sizeof pool->inflight[0]);
    pool->inflight[pool->count].used = 0;
}

/* Shared ports and their bindings outlive the clients using them. */
static inline void cbn_clear_unused_ind_reg(struct cbn_state *nas, const struct cbq_bridge *bridge, unsigned sub)
{
    for (unsigned slot = 0; slot < CBQ_MAX_CLIENTS; slot++)
        if (cbn_host_client(&bridge->client[slot]) && nas->client[slot].sub == sub) return;
    struct cbn_pool *pool = &nas->pool[sub];
    __builtin_memset(pool->ind_reg_mask, 0, sizeof pool->ind_reg_mask);
}

static inline void cbn_release_pending(struct cbn_state *nas, struct cbq_bridge *bridge)
{
    for (unsigned slot = 0; slot < CBQ_MAX_CLIENTS; slot++) {
        struct cbq_client *client = &bridge->client[slot];
        if (!client->release_pending || client->channel >= CBQ_CHANNELS || client->service != CBD_SVC_NAS)
            continue;
        client->release_pending = 0;  /* the host slot never owned a QRTR port */
        cbn_client_init(nas, slot);
    }
    for (unsigned sub = 0; sub < CBQ_NAS_POOL_SUBS; sub++) {
        struct cbn_pool *pool = &nas->pool[sub];
        cbn_clear_unused_ind_reg(nas, bridge, sub);
        for (unsigned i = 0; i < pool->count;) {
            struct cbn_txn *txn = &pool->inflight[i];
            if (txn->slot == CBQ_MAX_CLIENTS || cbn_host_client(&bridge->client[txn->slot])) {
                i++;
            } else if (txn->is_bind) {
                /* A released caller's bind can still establish the shared port. */
                txn->slot = CBQ_MAX_CLIENTS;
                i++;
            } else {
                cbn_take(pool, i);
            }
        }
    }
}

/* Stage subscription flags in send order. The caller commits them only after queuing the SDU. */
static inline unsigned cbn_merge_ind_reg(const struct cbn_pool *pool, uint8_t *sdu, uint32_t n, uint32_t next_mask[4])
{
    __builtin_memcpy(next_mask, pool->ind_reg_mask, sizeof pool->ind_reg_mask);
    if (!cbd_sdu_ok(sdu, n) || CBQ_SDU_HDR + cbd_rd16(sdu + 5) != n ||
        sdu[0] != CBQ_QMI_REQUEST || cbd_rd16(sdu + 3) != CBN_IND_REGISTER)
        return 0;

    unsigned merged = 0;
    for (uint32_t at = CBQ_SDU_HDR; at < n;) {
        const uint32_t type = sdu[at], len = cbd_rd16(sdu + at + 1);
        if (type < 0x80u && len == 1u) {
            const uint32_t word = type >> 5, bit = 1u << (type & 31u);
            if (sdu[at + 3u]) {
                next_mask[word] |= bit;
            } else if (next_mask[word] & bit) {
                sdu[at + 3u] = 1u;
                merged++;
            }
        }
        at += 3u + len;
    }
    return merged;
}

static inline void cbn_commit_ind_reg(struct cbn_pool *pool, const uint32_t next_mask[4])
{
    __builtin_memcpy(pool->ind_reg_mask, next_mask, sizeof pool->ind_reg_mask);
}

static inline int cbn_find(const struct cbn_pool *pool, uint16_t txn)
{
    for (unsigned i = 0; i < pool->count; i++)
        if (pool->inflight[i].used && pool->inflight[i].pool_txn == txn) return (int)i;
    return -1;
}

struct cbn_request {
    uint16_t pool_txn, host_txn, error;
    uint8_t sub, is_bind;
};

/* The caller has validated and filtered the SDU. A zero pool_txn calls for a local reply. */
static inline struct cbn_request cbn_prepare(struct cbn_state *nas, unsigned slot, uint8_t *sdu, uint32_t n)
{
    struct cbn_request r = { 0, cbd_rd16(sdu + 1), 0, 0, 0 };
    const struct cbn_client *client = &nas->client[slot];
    r.sub = client->bound && client->sub < CBQ_NAS_POOL_SUBS ? client->sub : 0;
    if (cbd_rd16(sdu + 3) == CBN_BIND_SUBSCRIPTION) {
        uint32_t len = 0;
        const uint8_t *v = cbd_find(sdu, n, 0x01, &len);
        if (!v || (len != 1u && len != 4u)) {
            r.error = CBQ_ERR_MISSING_ARGUMENT;
            return r;
        }
        const uint32_t sub = len == 4u ? cbd_rd32(v) : v[0];
        if (sub >= CBQ_NAS_POOL_SUBS) {
            r.error = CBQ_ERR_NOT_SUPPORTED;
            return r;
        }
        r.sub = (uint8_t)sub;
        if (nas->pool[sub].bound_state == CBN_BOUND) {
            nas->client[slot] = (struct cbn_client){ r.sub, 1 };
            return r;
        }
        r.is_bind = 1;
    }

    const struct cbn_pool *pool = &nas->pool[r.sub];
    r.pool_txn = pool->next_txn;
    do {
        if (++r.pool_txn == 0) r.pool_txn = 1;
    } while (cbn_find(pool, r.pool_txn) >= 0);
    cbd_wr16(sdu + 1, r.pool_txn);
    return r;
}

/* Commit only after QRTR TX has been queued, so queue failure leaves the pool retryable. */
static inline void cbn_commit(struct cbn_state *nas, const struct cbq_result *host, const struct cbn_request *request)
{
    const uint16_t slot = (uint16_t)(host->local_port - CBQ_PORT_BASE);
    struct cbn_pool *pool = &nas->pool[request->sub];
    if (pool->count == CBN_INFLIGHT) {
        if (pool->inflight[0].is_bind && pool->bound_state == CBN_BINDING) pool->bound_state = CBN_UNBOUND;
        cbn_take(pool, 0);
    }
    if (request->is_bind) {
        nas->client[slot] = (struct cbn_client){ request->sub, 1 };
        pool->bound_state = CBN_BINDING;
    }
    pool->next_txn = request->pool_txn;
    pool->inflight[pool->count++] = (struct cbn_txn){
        1, host->channel, host->cid, request->is_bind, slot, request->pool_txn, request->host_txn
    };
}

static inline int cbn_rx_ok(const struct cbq_bridge *bridge, uint32_t node, uint32_t port,
    const uint8_t *sdu, uint32_t n, uint32_t room)
{
    const struct cbq_server *server = cbq_server_find(bridge, CBD_SVC_NAS);
    return server && server->node == node && server->port == port &&
        room >= CBQ_HDR && n <= room - CBQ_HDR && n <= UINT16_MAX - (CBQ_HDR - 1u) &&
        cbd_sdu_ok(sdu, n) && CBQ_SDU_HDR + cbd_rd16(sdu + 5) == n &&
        (sdu[0] == CBQ_QMI_RESPONSE || sdu[0] == CBQ_QMI_INDICATION);
}

static inline uint32_t cbn_frame(uint8_t cid, const uint8_t *sdu, uint32_t n, uint8_t *out)
{
    cbq_frame_header(out, n, CBD_SVC_NAS, cid);
    __builtin_memcpy(out + CBQ_HDR, sdu, n);
    return CBQ_HDR + n;
}

/* Consume a validated response. Restore the original channel, CID and transaction. */
static inline uint32_t cbn_response(struct cbn_state *nas, const struct cbq_bridge *bridge, unsigned sub,
    const uint8_t *sdu, uint32_t n, uint32_t error, uint8_t *out, uint8_t *channel)
{
    struct cbn_pool *pool = &nas->pool[sub];
    const int index = cbn_find(pool, cbd_rd16(sdu + 1));
    if (index < 0) return 0;
    const struct cbn_txn txn = pool->inflight[index];
    if (txn.is_bind && cbd_rd16(sdu + 3) != CBN_BIND_SUBSCRIPTION) return 0;
    cbn_take(pool, (unsigned)index);
    if (txn.is_bind) {
        if (!error) pool->bound_state = CBN_BOUND;
        else if (pool->bound_state != CBN_BOUND) pool->bound_state = CBN_UNBOUND;
    }
    if (txn.slot >= CBQ_MAX_CLIENTS) return 0;
    const struct cbq_client *client = &bridge->client[txn.slot];
    if (!cbn_host_client(client) || client->channel != txn.channel || client->cid != txn.cid)
        return 0;
    const uint32_t size = cbn_frame(txn.cid, sdu, n, out);
    cbd_wr16(out + CBQ_HDR + 1, txn.host_txn);
    *channel = txn.channel;
    return size;
}

static inline uint32_t cbn_indication(const struct cbn_state *nas, const struct cbq_bridge *bridge,
    unsigned sub, unsigned slot, const uint8_t *sdu, uint32_t n, uint8_t *out)
{
    const struct cbq_client *client = &bridge->client[slot];
    if (!cbn_host_client(client) || nas->client[slot].sub != sub) return 0;
    return cbn_frame(client->cid, sdu, n, out);
}

/* Build an internal QMI NAS_BIND_SUBSCRIPTION (0x0045) request to re-establish shared port binding. */
static inline uint32_t cbn_build_rebind(struct cbn_state *nas, unsigned sub, uint8_t sdu[14])
{
    if (sub >= CBQ_NAS_POOL_SUBS) return 0;
    struct cbn_pool *pool = &nas->pool[sub];
    uint16_t txn = pool->next_txn;
    do {
        if (++txn == 0) txn = 1;
    } while (cbn_find(pool, txn) >= 0);
    if (pool->count == CBN_INFLIGHT) cbn_take(pool, 0);
    pool->next_txn = txn;
    pool->bound_state = CBN_BINDING;
    pool->rebind_pending = 0;
    pool->inflight[pool->count++] = (struct cbn_txn){
        1, 0, 0, 1, CBQ_MAX_CLIENTS, txn, 0
    };
    sdu[0] = CBQ_QMI_REQUEST;
    cbd_wr16(sdu + 1, txn);
    cbd_wr16(sdu + 3, CBN_BIND_SUBSCRIPTION);
    cbd_wr16(sdu + 5, 7u); /* TLV 0x01: 1B type + 2B len + 4B sub */
    sdu[7] = 0x01u;
    cbd_wr16(sdu + 8, 4u);
    cbd_wr32(sdu + 10, sub);
    return 14u;
}

#endif /* COACHZ_BB_NAS_POOL_H */
