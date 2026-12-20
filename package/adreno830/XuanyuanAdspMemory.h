// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>

// Reserved ADSP memory can be mapped as Device memory by XNU. Keep the
// stores naturally aligned and handle the head and tail a byte at a time.
template<bool Zero>
inline void xuanyuan_adsp_write_memory(volatile uint8_t *destination, const uint8_t *source, size_t bytes)
{
    static_assert(alignof(uint32_t) == 4);
    auto writeByte = [&] {
        if constexpr (Zero) *destination++ = 0;
        else *destination++ = *source++;
        --bytes;
    };
    while (bytes && (reinterpret_cast<uintptr_t>(destination) & 3)) writeByte();
    auto *words = reinterpret_cast<volatile uint32_t *>(destination);
    while (bytes >= sizeof(*words)) {
        uint32_t value = 0;
        if constexpr (!Zero) {
            __builtin_memcpy(&value, source, sizeof(value));
            source += sizeof(value);
        }
        *words++ = value;
        bytes -= sizeof(*words);
    }
    destination = reinterpret_cast<volatile uint8_t *>(words);
    while (bytes) writeByte();
}
