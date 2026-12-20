// SPDX-License-Identifier: BSD-2-Clause-Patent
// Edge-origin semantics follow the ShengHidInput and Pagani digitizer ports.
// See LICENSE.TouchHidReport for the inherited layout notice.
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum {
    TOUCH_EDGE_COORD_MAX = 65536,
    TOUCH_EDGE_CONTACTS = 10,
    TOUCH_EDGE_BORDER_PX = 48,
};

// Retain the initial edge classification through the last lift for this ID.
static inline bool touch_hid_edge(uint32_t *mask, unsigned id, bool changed, bool down,
                                  int32_t x, int32_t y, int32_t borderX, int32_t borderY)
{
    if (id >= TOUCH_EDGE_CONTACTS)
        return false;
    uint32_t bit = 1u << id;
    if (!changed)
        return down && (__atomic_load_n(mask, __ATOMIC_RELAXED) & bit);
    if (!down)
        return (__atomic_fetch_and(mask, ~bit, __ATOMIC_RELAXED) & bit) != 0;

    bool valid = x >= 0 && x <= TOUCH_EDGE_COORD_MAX && y >= 0 && y <= TOUCH_EDGE_COORD_MAX;
    bool edge = valid && (x < borderX || x > TOUCH_EDGE_COORD_MAX - borderX ||
                          y < borderY || y > TOUCH_EDGE_COORD_MAX - borderY);
    if (edge)
        __atomic_fetch_or(mask, bit, __ATOMIC_RELAXED);
    else
        __atomic_fetch_and(mask, ~bit, __ATOMIC_RELAXED);
    return edge;
}
