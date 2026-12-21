/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef COACHZ_BB_QMI_TOP_H
#define COACHZ_BB_QMI_TOP_H

#include <stdint.h>

#define BB_QMI_TOP_ENTRIES 32u
#define BB_QMI_TOP_REPORT 6u
#define BB_QMI_TOP_MIN 25u

struct bb_qmi_top { uint32_t count; uint16_t msg, error; uint8_t dir, svc, type, used; };

static inline void bb_qmi_top_add(struct bb_qmi_top tops[BB_QMI_TOP_ENTRIES],
    uint8_t *replace_next, uint8_t dir, uint8_t svc, uint16_t msg, uint8_t type, uint16_t error)
{
    const struct bb_qmi_top sample = { 1u, msg, error, dir, svc, type, 1u };
    for (unsigned i = 0; i < BB_QMI_TOP_ENTRIES; i++) {
        struct bb_qmi_top *entry = &tops[i];
        if (!entry->used) {
            *entry = sample;
            return;
        }
        if (entry->dir == dir && entry->svc == svc && entry->msg == msg &&
            entry->type == type && entry->error == error) {
            if (entry->count != UINT32_MAX) entry->count++;
            return;
        }
    }
    // Rotate through singletons so alternating new keys can survive long enough to repeat.
    for (unsigned i = 0; i < BB_QMI_TOP_ENTRIES; i++) {
        const unsigned at = (*replace_next + i) % BB_QMI_TOP_ENTRIES;
        if (tops[at].count == 1u) {
            tops[at] = sample;
            *replace_next = (uint8_t)((at + 1u) % BB_QMI_TOP_ENTRIES);
            return;
        }
    }
}

static inline unsigned bb_qmi_top_select(const struct bb_qmi_top tops[BB_QMI_TOP_ENTRIES],
    const struct bb_qmi_top *selected[BB_QMI_TOP_REPORT])
{
    uint32_t seen = 0;
    unsigned count = 0;
    for (; count < BB_QMI_TOP_REPORT; count++) {
        unsigned best = BB_QMI_TOP_ENTRIES;
        uint32_t best_count = BB_QMI_TOP_MIN - 1u;
        for (unsigned i = 0; i < BB_QMI_TOP_ENTRIES; i++) {
            if (!(seen & (1u << i)) && tops[i].used && tops[i].count > best_count) {
                best = i;
                best_count = tops[i].count;
            }
        }
        if (best == BB_QMI_TOP_ENTRIES) break;
        seen |= 1u << best;
        selected[count] = &tops[best];
    }
    return count;
}

#endif /* COACHZ_BB_QMI_TOP_H */
