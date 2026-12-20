/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UNIXNU_COMPRESSED_ROOT_H
#define UNIXNU_COMPRESSED_ROOT_H

#include <stddef.h>
#include <stdint.h>
#include "verified_root.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CR_SECTOR_BYTES 4096u
#define CR_CHUNK_BYTES (1024u * 1024u)
#define CR_ENTRY_BYTES 16u

typedef struct {
    const uint8_t *index;
    uint64_t image_bytes;
    uint64_t stored_bytes;
    uint32_t chunks;
} cr_volume;

/* Read aligned transport bytes. Return zero only after filling the whole buffer. */
typedef int (*cr_transport_read)(void *, uint64_t, void *, size_t);

/* The header and index stay immutable while the media object is online. */
int cr_open(cr_volume *, const uint8_t header[CR_SECTOR_BYTES],
            const uint8_t *, size_t, uint64_t backing_bytes,
            const struct vr_view *policy);

typedef struct {
    void *input;
    void *decoded;
    const cr_volume *volume;
    const struct vr_view *policy;
    const struct vr_crypto *crypto;
    uint64_t chunk;
} cr_cache;

typedef struct {
    uint64_t words[CR_CHUNK_BYTES / CR_SECTOR_BYTES / 64u];
} cr_verified_map;

/* Give each cache its own zeroed map and use this API consistently for that cache. */
int cr_read_demand(const cr_volume *, const struct vr_view *, const struct vr_crypto *,
                   cr_transport_read, void *, uint64_t offset, void *, size_t count,
                   cr_cache *, cr_verified_map *);

int cr_read_demand_fast(const cr_volume *, const struct vr_view *, const struct vr_crypto *,
                        cr_transport_read, void *, uint64_t offset, void *, size_t count,
                        cr_cache *, cr_verified_map *, void **zstream_slot,
                        uint64_t *inflate_ticks, uint64_t *verify_ticks);

void cr_inflate_free(void *zstream_slot);

int cr_decode_chunk_raw(const cr_volume *, const struct vr_view *, const struct vr_crypto *,
                        cr_transport_read, void *state, uint64_t chunk,
                        void *input_buf, void *decoded_buf, void **zstream_slot,
                        uint64_t *inflate_ticks, uint64_t *verify_ticks,
                        unsigned verify_on_read);

int cr_verify_range_atomic(const cr_volume *, const struct vr_view *, const struct vr_crypto *,
                           uint64_t chunk, const void *decoded_buf,
                           size_t within, size_t take, cr_verified_map *verified,
                           uint64_t *verify_ticks);

/* Zero-initialize the cache, set input and decoded to separate 1 MiB buffers,
 * and serialize reads using this cache. Reset it when changing the backing media. */
int cr_read(const cr_volume *, const struct vr_view *, const struct vr_crypto *,
            cr_transport_read, void *, uint64_t offset, void *, size_t, cr_cache *);

#ifdef __cplusplus
}
#endif

#endif
