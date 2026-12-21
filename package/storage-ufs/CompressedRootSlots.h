/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef XUANYUAN_COMPRESSED_ROOT_SLOTS_H
#define XUANYUAN_COMPRESSED_ROOT_SLOTS_H

#include "CompressedRoot.h"

/* The caller serializes the slots and their shared decompression input. */
static inline int cr_read_cached(const cr_volume *volume, const struct vr_view *policy,
    const struct vr_crypto *crypto, cr_transport_read transport, void *state,
    uint64_t offset, void *output, size_t count, cr_cache *slots, unsigned slot_count)
{
    if (!volume || !slots || !slot_count || (!output && count) ||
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
        cr_cache *slot = &slots[chunk % slot_count];
        if (cr_read(volume, policy, crypto, transport, state, offset, destination, take, slot)) {
            return -1;
        }
        destination += take;
        offset += take;
        count -= take;
    }
    return 0;
}

#endif
