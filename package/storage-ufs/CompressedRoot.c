/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CompressedRoot.h"

#ifdef KERNEL
#include <kern/kalloc.h>
#include <libkern/zlib.h>
#include <libsa/string.h>

static voidpf cr_zalloc(voidpf opaque, uInt items, uInt size)
{
    (void)opaque;
    if (size && (size_t)items > (SIZE_MAX - 16) / size) {
        return Z_NULL;
    }
    size_t bytes = (size_t)items * size + 16;
    uint8_t *block = kalloc_data(bytes, Z_WAITOK | Z_ZERO);
    if (!block) {
        return Z_NULL;
    }
    memcpy(block, &bytes, sizeof(bytes));
    return block + 16;
}

static void cr_zfree(voidpf opaque, voidpf address)
{
    (void)opaque;
    if (!address) {
        return;
    }
    uint8_t *block = (uint8_t *)address - 16;
    size_t bytes = 0;
    memcpy(&bytes, block, sizeof(bytes));
    kfree_data(block, bytes);
}

static void *cr_alloc_zstream(void)
{
    return kalloc_data(sizeof(z_stream), Z_WAITOK | Z_ZERO);
}

static void cr_free_zstream(void *p)
{
    if (p) {
        kfree_data(p, sizeof(z_stream));
    }
}
#else
#include <stdlib.h>
#include <zlib.h>
#include <string.h>

static void *cr_alloc_zstream(void)
{
    return calloc(1, sizeof(z_stream));
}

static void cr_free_zstream(void *p)
{
    free(p);
}
#endif

static inline uint64_t cr_ticks(void)
{
#ifdef __aarch64__
    uint64_t v = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

void cr_inflate_free(void *zstream_slot)
{
    z_stream *stream = (z_stream *)zstream_slot;
    if (stream) {
        inflateEnd(stream);
        cr_free_zstream(stream);
    }
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static uint64_t aligned(uint64_t bytes)
{
    return (bytes + CR_SECTOR_BYTES - 1) & ~(uint64_t)(CR_SECTOR_BYTES - 1);
}

int cr_open(cr_volume *volume, const uint8_t header[CR_SECTOR_BYTES],
            const uint8_t *index, size_t index_bytes, uint64_t backing_bytes,
            const struct vr_view *policy)
{
    if (!volume || !header || !index || !policy || !policy->hashes ||
        memcmp(header, "XNUCMP01", 8) != 0 || le32(header + 8) != 1 ||
        le32(header + 12) != CR_CHUNK_BYTES) {
        return -1;
    }
    const uint64_t image_bytes = le64(header + 16);
    const uint64_t stored_bytes = le64(header + 24);
    const uint64_t payload_offset = le64(header + 32);
    const uint64_t chunks = le64(header + 40);
    if (image_bytes == 0 || image_bytes != policy->image_bytes ||
        image_bytes % CR_SECTOR_BYTES || chunks > UINT32_MAX ||
        chunks != (image_bytes - 1) / CR_CHUNK_BYTES + 1 ||
        index_bytes != chunks * CR_ENTRY_BYTES ||
        payload_offset != aligned(CR_SECTOR_BYTES + index_bytes) ||
        stored_bytes > backing_bytes || payload_offset > stored_bytes) {
        return -1;
    }
    uint64_t cursor = payload_offset;
    for (uint32_t i = 0; i < chunks; ++i) {
        const uint8_t *entry = index + (uint64_t)i * CR_ENTRY_BYTES;
        const uint64_t remaining = image_bytes - (uint64_t)i * CR_CHUNK_BYTES;
        const uint32_t decoded = remaining < CR_CHUNK_BYTES ? (uint32_t)remaining : CR_CHUNK_BYTES;
        const uint32_t stored = le32(entry + 8);
        const uint32_t codec = le32(entry + 12);
        if (le64(entry) != cursor || !stored || codec > 1 ||
            (codec ? stored >= decoded : stored != decoded) ||
            aligned(stored) > stored_bytes - cursor) {
            return -1;
        }
        cursor += aligned(stored);
    }
    if (cursor != stored_bytes) {
        return -1;
    }
    *volume = (cr_volume){ index, image_bytes, stored_bytes, (uint32_t)chunks };
    return 0;
}

static inline __attribute__((always_inline)) int read_chunk(const cr_volume *volume, const struct vr_view *policy,
                      const struct vr_crypto *crypto, cr_transport_read transport,
                      void *state, uint64_t chunk, uint32_t expected, cr_cache *cache,
                      cr_verified_map *verified, void **zstream_slot,
                      uint64_t *inflate_ticks, uint64_t *verify_ticks)
{
    const uint8_t *entry = volume->index + chunk * CR_ENTRY_BYTES;
    const uint32_t stored = le32(entry + 8);
    const uint32_t codec = le32(entry + 12);
    cache->volume = NULL;
    if (transport(state, le64(entry), codec ? cache->input : cache->decoded, (size_t)aligned(stored))) {
        return -1;
    }
    if (codec) {
        const uint64_t t0 = inflate_ticks ? cr_ticks() : 0;
        uint8_t *in = cache->input;
        // Sector integrity is covered by vr_verify_block. Skip the zlib
        // wrapper and Adler-32 trailer for ordinary deflate streams.
        const int use_raw = stored >= 6u && (in[0] & 0x0fu) == 8u &&
            (in[0] >> 4) <= 7u &&
            ((((unsigned)in[0] << 8) | (unsigned)in[1]) % 31u) == 0u &&
            (in[1] & 0x20u) == 0u;
        const uint32_t input_size = use_raw ? stored - 6u : stored;
        void **raw_slot = use_raw ? zstream_slot : NULL;
        z_stream temporary = {0};
        z_stream *stream = &temporary;

        if (raw_slot && *raw_slot) {
            stream = (z_stream *)*raw_slot;
            // inflateReset preserves the raw windowBits used at setup.
            if (inflateReset(stream) != Z_OK) {
                cr_inflate_free(stream);
                *raw_slot = NULL;
            }
        }
        if (!raw_slot || !*raw_slot) {
            if (raw_slot) {
                stream = (z_stream *)cr_alloc_zstream();
                if (!stream)
                    return -1;
            }
#ifdef KERNEL
            stream->zalloc = cr_zalloc;
            stream->zfree = cr_zfree;
#endif
            const int init = use_raw ? inflateInit2(stream, -15) : inflateInit(stream);
            if (init != Z_OK) {
                if (raw_slot)
                    cr_free_zstream(stream);
                return -1;
            }
            if (raw_slot)
                *raw_slot = stream;
        }

        stream->next_in = use_raw ? in + 2 : in;
        stream->avail_in = input_size;
        stream->next_out = cache->decoded;
        stream->avail_out = expected;
        const int result = inflate(stream, Z_FINISH);
        int valid = result == Z_STREAM_END && stream->total_in == input_size &&
            stream->total_out == expected;
        if (!raw_slot) {
            const int end = inflateEnd(stream);
            valid = valid && end == Z_OK;
        } else if (!valid) {
            cr_inflate_free(stream);
            *raw_slot = NULL;
        }
        if (inflate_ticks)
            *inflate_ticks += cr_ticks() - t0;
        if (!valid)
            return -1;
    }
    const uint64_t first = chunk * (CR_CHUNK_BYTES / CR_SECTOR_BYTES);
    if (verified) {
        memset(verified, 0, sizeof(*verified));
    } else {
        const uint64_t vt0 = verify_ticks ? cr_ticks() : 0;
        for (uint32_t pos = 0; pos < expected; pos += CR_SECTOR_BYTES) {
            if (vr_verify_block(policy, first + pos / CR_SECTOR_BYTES,
                                (const uint8_t *)cache->decoded + pos, CR_SECTOR_BYTES, crypto) != VR_OK) {
                if (verify_ticks) *verify_ticks += cr_ticks() - vt0;
                return -1;
            }
        }
        if (verify_ticks) {
            *verify_ticks += cr_ticks() - vt0;
        }
    }
    cache->volume = volume;
    cache->policy = policy;
    cache->crypto = crypto;
    cache->chunk = chunk;
    return 0;
}

static inline __attribute__((always_inline)) int cr_read_demand_impl(const cr_volume *volume, const struct vr_view *policy,
                        const struct vr_crypto *crypto, cr_transport_read transport, void *state,
                        uint64_t offset, void *output, size_t count, cr_cache *cache,
                        cr_verified_map *verified, void **zstream_slot,
                        uint64_t *inflate_ticks, uint64_t *verify_ticks)
{
    if (!volume || !volume->index || !policy || policy->image_bytes != volume->image_bytes ||
        !transport || !crypto || !cache || !cache->input || !cache->decoded ||
        (!output && count) || offset > volume->image_bytes || count > volume->image_bytes - offset) {
        return -1;
    }
    uint8_t *destination = output;
    while (count) {
        const uint64_t chunk = offset / CR_CHUNK_BYTES;
        const uint64_t base = chunk * CR_CHUNK_BYTES;
        const uint64_t remaining = volume->image_bytes - base;
        const uint32_t expected = remaining < CR_CHUNK_BYTES ? (uint32_t)remaining : CR_CHUNK_BYTES;
        if ((cache->volume != volume || cache->policy != policy || cache->crypto != crypto || cache->chunk != chunk) &&
            read_chunk(volume, policy, crypto, transport, state, chunk, expected, cache, verified,
                       zstream_slot, inflate_ticks, verify_ticks)) {
            return -1;
        }
        const size_t within = (size_t)(offset - base);
        const size_t available = expected - within;
        const size_t take = count < available ? count : available;
        if (verified) {
            const uint64_t first = base / CR_SECTOR_BYTES;
            const size_t last = (within + take - 1) / CR_SECTOR_BYTES;
            const uint64_t vt0 = verify_ticks ? cr_ticks() : 0;
            for (size_t sector = within / CR_SECTOR_BYTES; sector <= last; ++sector) {
                uint64_t *word = &verified->words[sector / 64];
                const uint64_t mask = UINT64_C(1) << (sector % 64);
                if (*word & mask) {
                    continue;
                }
                const uint8_t *block = (const uint8_t *)cache->decoded + sector * CR_SECTOR_BYTES;
                if (vr_verify_block(policy, first + sector, block, CR_SECTOR_BYTES, crypto) != VR_OK) {
                    cache->volume = NULL;
                    if (verify_ticks) *verify_ticks += cr_ticks() - vt0;
                    return -1;
                }
                *word |= mask;
            }
            if (verify_ticks) {
                *verify_ticks += cr_ticks() - vt0;
            }
        }
        memcpy(destination, (const uint8_t *)cache->decoded + within, take);
        destination += take;
        offset += take;
        count -= take;
    }
    return 0;
}

int cr_read_demand(const cr_volume *volume, const struct vr_view *policy, const struct vr_crypto *crypto,
                   cr_transport_read transport, void *state, uint64_t offset,
                   void *output, size_t count, cr_cache *cache, cr_verified_map *verified)
{
    return cr_read_demand_impl(volume, policy, crypto, transport, state, offset, output, count, cache, verified,
                               NULL, NULL, NULL);
}

int cr_read(const cr_volume *volume, const struct vr_view *policy, const struct vr_crypto *crypto,
            cr_transport_read transport, void *state, uint64_t offset,
            void *output, size_t count, cr_cache *cache)
{
    return cr_read_demand(volume, policy, crypto, transport, state, offset, output, count, cache, NULL);
}

int cr_read_demand_fast(const cr_volume *volume, const struct vr_view *policy, const struct vr_crypto *crypto,
                        cr_transport_read transport, void *state, uint64_t offset,
                        void *output, size_t count, cr_cache *cache, cr_verified_map *verified,
                        void **zstream_slot, uint64_t *inflate_ticks, uint64_t *verify_ticks)
{
    return cr_read_demand_impl(volume, policy, crypto, transport, state, offset, output, count, cache, verified,
                               zstream_slot, inflate_ticks, verify_ticks);
}

int cr_decode_chunk_raw(const cr_volume *volume, const struct vr_view *policy,
                        const struct vr_crypto *crypto, cr_transport_read transport,
                        void *state, uint64_t chunk, void *input_buf, void *decoded_buf,
                        void **zstream_slot, uint64_t *inflate_ticks, uint64_t *verify_ticks,
                        unsigned verify_on_read)
{
    if (!volume || !volume->index || !policy || policy->image_bytes != volume->image_bytes ||
        !transport || !crypto || !input_buf || !decoded_buf || chunk >= volume->chunks) {
        return -1;
    }
    const uint64_t base = chunk * CR_CHUNK_BYTES;
    const uint64_t remaining = volume->image_bytes - base;
    const uint32_t expected = remaining < CR_CHUNK_BYTES ? (uint32_t)remaining : CR_CHUNK_BYTES;
    cr_cache tmp = { input_buf, decoded_buf, NULL, NULL, NULL, 0 };
    cr_verified_map dummy_vmap;
    return read_chunk(volume, policy, crypto, transport, state, chunk, expected, &tmp,
                      verify_on_read ? &dummy_vmap : NULL, zstream_slot,
                      inflate_ticks, verify_ticks);
}

int cr_verify_range_atomic(const cr_volume *volume, const struct vr_view *policy,
                           const struct vr_crypto *crypto, uint64_t chunk,
                           const void *decoded_buf, size_t within, size_t take,
                           cr_verified_map *verified, uint64_t *verify_ticks)
{
    if (!volume || !policy || !crypto || !decoded_buf || !verified || take == 0) {
        return -1;
    }
    const uint64_t first = (chunk * CR_CHUNK_BYTES) / CR_SECTOR_BYTES;
    const size_t last = (within + take - 1) / CR_SECTOR_BYTES;
    const uint64_t vt0 = verify_ticks ? cr_ticks() : 0;
    for (size_t sector = within / CR_SECTOR_BYTES; sector <= last; ++sector) {
        uint64_t *word = &verified->words[sector / 64];
        const uint64_t mask = UINT64_C(1) << (sector % 64);
        if (__atomic_load_n(word, __ATOMIC_ACQUIRE) & mask) {
            continue;
        }
        const uint8_t *block = (const uint8_t *)decoded_buf + sector * CR_SECTOR_BYTES;
        if (vr_verify_block(policy, first + sector, block, CR_SECTOR_BYTES, crypto) != VR_OK) {
            if (verify_ticks) *verify_ticks += cr_ticks() - vt0;
            return -1;
        }
        __atomic_fetch_or(word, mask, __ATOMIC_RELEASE);
    }
    if (verify_ticks) {
        *verify_ticks += cr_ticks() - vt0;
    }
    return 0;
}
