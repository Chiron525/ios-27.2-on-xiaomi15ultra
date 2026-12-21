/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_COMPRESSED_ROOT_SLOTS_H
#define XUANYUAN_COMPRESSED_ROOT_SLOTS_H

#include "CompressedRoot.h"

#define CR_DECODED_CACHE_CAPACITY 64u

typedef struct {
    uint64_t accessed[CR_DECODED_CACHE_CAPACITY];
    uint64_t clock;
    uint64_t hits;
    uint64_t misses;
} cr_slot_usage;

/* The caller serializes the slots and their shared decompression input. */
static inline int cr_read_cached(const cr_volume *volume, const struct vr_view *policy,
    const struct vr_crypto *crypto, cr_transport_read transport, void *state,
    uint64_t offset, void *output, size_t count, cr_cache *slots, unsigned slot_count, cr_slot_usage *usage)
{
    if (!volume || !slots || !slot_count || slot_count > CR_DECODED_CACHE_CAPACITY ||
        !usage || (!output && count) ||
        offset > volume->image_bytes || count > volume->image_bytes - offset) {
        return -1;
    }
    if (slot_count == 1 || count == 0) {
        return cr_read(volume, policy, crypto, transport, state, offset, output, count, slots);
    }

    uint8_t *destination = (uint8_t *)output;
    while (count) {
        uint64_t chunk = offset / CR_CHUNK_BYTES;
        size_t available = CR_CHUNK_BYTES - (size_t)(offset % CR_CHUNK_BYTES);
        size_t take = count < available ? count : available;
        unsigned best = 0;
        int hit = 0;
        for (unsigned i = 0; i < slot_count; ++i) {
            if (slots[i].volume == volume && slots[i].policy == policy &&
                slots[i].crypto == crypto && slots[i].chunk == chunk) {
                best = i;
                hit = 1;
                break;
            }
            if (!slots[i].volume || (slots[best].volume && usage->accessed[i] < usage->accessed[best]))
                best = i;
        }
        if (hit)
            ++usage->hits;
        else
            ++usage->misses;
        cr_cache *slot = &slots[best];
        if (cr_read(volume, policy, crypto, transport, state, offset, destination, take, slot)) {
            usage->accessed[best] = 0;
            return -1;
        }
        usage->accessed[best] = ++usage->clock;
        destination += take;
        offset += take;
        count -= take;
    }
    return 0;
}

#endif
