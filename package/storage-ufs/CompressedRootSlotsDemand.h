/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_COMPRESSED_ROOT_SLOTS_H
#define XUANYUAN_COMPRESSED_ROOT_SLOTS_H

#include "CompressedRoot.h"

#define CR_DECODED_CACHE_CAPACITY 4096u
#define CR_MAX_CHUNKS 16384u
#define CR_MAX_WORKERS 8u

typedef void *(*cr_alloc_chunk_fn)(void *context);

typedef struct {
    void *input;
    void *decoded;
    void *zstream;
    uint64_t chunk;
    uint8_t busy;
} cr_inflate_worker;

typedef struct {
    int16_t chunk_to_slot[CR_MAX_CHUNKS];
    uint8_t ref[CR_DECODED_CACHE_CAPACITY];
    uint16_t pin[CR_DECODED_CACHE_CAPACITY];
    uint32_t clock_hand;
    uint32_t allocated_slots;
    void *zstream;
    cr_inflate_worker workers[CR_MAX_WORKERS];
    uint32_t active_workers;
    uint32_t inflight_waiters;
    uint32_t worker_waiters;
    uint32_t pin_waiters;
    uint64_t inflight_waits;
    uint64_t max_parallel;
    uint64_t hits;
    uint64_t misses;
    uint64_t alloc_failures;
    uint64_t inflate_ticks;
    uint64_t verify_ticks;
    unsigned verify_on_read;
    cr_verified_map verified[CR_DECODED_CACHE_CAPACITY];
} cr_slot_usage;

/* The caller serializes the slots and their shared decompression input. */
static inline int cr_read_cached(const cr_volume *volume, const struct vr_view *policy,
    const struct vr_crypto *crypto, cr_transport_read transport, void *state,
    uint64_t offset, void *output, size_t count, cr_cache *slots, unsigned slot_count,
    cr_slot_usage *usage, cr_alloc_chunk_fn alloc_fn)
{
    if (!volume || !slots || !slot_count || slot_count > CR_DECODED_CACHE_CAPACITY ||
        !usage || (!output && count) ||
        offset > volume->image_bytes || count > volume->image_bytes - offset) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    if (slot_count == 1) {
        return cr_read_demand_fast(volume, policy, crypto, transport, state, offset, output, count, slots,
                                   usage->verify_on_read ? &usage->verified[0] : NULL,
                                   &usage->zstream, &usage->inflate_ticks, &usage->verify_ticks);
    }

    if (usage->allocated_slots == 0) {
        usage->allocated_slots = 1;
    }

    uint8_t *destination = (uint8_t *)output;
    while (count) {
        uint64_t chunk = offset / CR_CHUNK_BYTES;
        size_t available = CR_CHUNK_BYTES - (size_t)(offset % CR_CHUNK_BYTES);
        size_t take = count < available ? count : available;
        unsigned best = 0;
        int hit = 0;
        if (chunk < CR_MAX_CHUNKS) {
            int16_t mapped = usage->chunk_to_slot[chunk];
            if (mapped >= 0 && (unsigned)mapped < usage->allocated_slots) {
                cr_cache *candidate = &slots[mapped];
                if (candidate->volume == volume && candidate->policy == policy &&
                    candidate->crypto == crypto && candidate->chunk == chunk) {
                    best = (unsigned)mapped;
                    hit = 1;
                }
            }
        }
        if (hit) {
            ++usage->hits;
        } else {
            ++usage->misses;
            if (usage->allocated_slots == 1 && slots[0].volume == NULL) {
                best = 0;
            } else if (usage->allocated_slots < slot_count && alloc_fn) {
                void *decoded = alloc_fn(state);
                if (decoded) {
                    best = usage->allocated_slots++;
                    slots[best].input = slots[0].input;
                    slots[best].decoded = decoded;
                    slots[best].volume = NULL;
                } else {
                    ++usage->alloc_failures;
                }
            }
            if (slots[best].volume != NULL || best == 0) {
                if (!(usage->allocated_slots == 1 && slots[0].volume == NULL) &&
                    !(best > 0 && slots[best].volume == NULL)) {
                    for (;;) {
                        unsigned h = usage->clock_hand;
                        if (h >= usage->allocated_slots) {
                            h = 0;
                        }
                        usage->clock_hand = (h + 1u < usage->allocated_slots) ? (h + 1u) : 0u;
                        if (slots[h].volume == NULL || usage->ref[h] == 0) {
                            best = h;
                            break;
                        }
                        usage->ref[h] = 0;
                    }
                    if (slots[best].volume != NULL && slots[best].chunk < CR_MAX_CHUNKS) {
                        if (usage->chunk_to_slot[slots[best].chunk] == (int16_t)best) {
                            usage->chunk_to_slot[slots[best].chunk] = -1;
                        }
                    }
                }
            }
        }
        cr_cache *slot = &slots[best];
        cr_verified_map *verified = usage->verify_on_read ? &usage->verified[best] : NULL;
        if (cr_read_demand_fast(volume, policy, crypto, transport, state, offset, destination, take,
                                slot, verified, &usage->zstream, &usage->inflate_ticks, &usage->verify_ticks)) {
            usage->ref[best] = 0;
            if (chunk < CR_MAX_CHUNKS && usage->chunk_to_slot[chunk] == (int16_t)best) {
                usage->chunk_to_slot[chunk] = -1;
            }
            return -1;
        }
        if (chunk < CR_MAX_CHUNKS) {
            usage->chunk_to_slot[chunk] = (int16_t)best;
        }
        usage->ref[best] = 1;
        destination += take;
        offset += take;
        count -= take;
    }
    return 0;
}

#endif
