// SPDX-License-Identifier: BSD-2-Clause-Patent
// The digitizer descriptor follows the NativeHidInput layout used by Pagani.
// See LICENSE.TouchHidReport for its notice.
#pragma once

#include <stddef.h>
#include <stdint.h>

struct touch_v1_contact {unsigned active,classification,x,y,pressure,width_x,width_y;};
struct touch_v1_frame {unsigned objects,contacts,active_mask,gesture;struct touch_v1_contact contact[10];};

enum {
    TOUCH_HID_X_MAX = 1439,
    TOUCH_HID_Y_MAX = 3199,
    TOUCH_HID_AXIS_MAX = 32767,
    TOUCH_HID_CONTACTS = 10,
    TOUCH_HID_REPORT_ID = 3,
    TOUCH_HID_CONTACT_BYTES = 6,
    TOUCH_HID_REPORT_BYTES = 2 + TOUCH_HID_CONTACTS * TOUCH_HID_CONTACT_BYTES
};

#define TOUCH_HID_FINGER \
    0x09, 0x22, 0xa1, 0x02, /* Finger logical collection */ \
    0x09, 0x42, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 1, 0x81, 2, /* Tip */ \
    0x09, 0x47, 0x81, 2, /* Confidence */ \
    0x75, 6, 0x95, 1, 0x81, 3, /* Six bits of padding */ \
    0x09, 0x51, 0x75, 8, 0x95, 1, 0x15, 0, 0x25, TOUCH_HID_CONTACTS - 1, 0x81, 2, \
    0x05, 1, 0x09, 0x30, 0x15, 0, 0x26, 0xff, 0x7f, 0x75, 16, 0x95, 1, 0x81, 2, \
    0x09, 0x31, 0x81, 2, 0x05, 0x0d, 0xc0,

static const uint8_t touch_hid_descriptor[] = {
    0x05, 0x0d, 0x09, 4, 0xa1, 1, 0x85, TOUCH_HID_REPORT_ID,
    TOUCH_HID_FINGER TOUCH_HID_FINGER TOUCH_HID_FINGER TOUCH_HID_FINGER TOUCH_HID_FINGER
    TOUCH_HID_FINGER TOUCH_HID_FINGER TOUCH_HID_FINGER TOUCH_HID_FINGER TOUCH_HID_FINGER
    0x09, 0x54, 0x75, 8, 0x95, 1, 0x15, 0, 0x25, TOUCH_HID_CONTACTS, 0x81, 2, 0xc0
};

#undef TOUCH_HID_FINGER

// Each slot released since the last accepted report keeps its ID and position.
static inline int touch_hid_encode(const struct touch_v1_frame *current,
    const struct touch_v1_frame *previous, uint8_t *report, size_t size)
{
    if (!current || !previous || !report || size != TOUCH_HID_REPORT_BYTES)
        return -22;

    uint8_t encoded[TOUCH_HID_REPORT_BYTES] = { TOUCH_HID_REPORT_ID };
    unsigned count = 0;
    for (unsigned id = 0; id < TOUCH_HID_CONTACTS; ++id) {
        const struct touch_v1_contact *now = &current->contact[id];
        const struct touch_v1_contact *old = &previous->contact[id];
        if (!now->active && !old->active)
            continue;

        const struct touch_v1_contact *point = now->active ? now : old;
        if (point->x > TOUCH_HID_X_MAX || point->y > TOUCH_HID_Y_MAX)
            return -71;
        unsigned x = (point->x * TOUCH_HID_AXIS_MAX + TOUCH_HID_X_MAX / 2) / TOUCH_HID_X_MAX;
        unsigned y = (point->y * TOUCH_HID_AXIS_MAX + TOUCH_HID_Y_MAX / 2) / TOUCH_HID_Y_MAX;
        uint8_t *finger = encoded + 1 + count * TOUCH_HID_CONTACT_BYTES;
        finger[0] = now->active ? 3 : 2;
        finger[1] = (uint8_t)id;
        finger[2] = (uint8_t)x;
        finger[3] = (uint8_t)(x >> 8);
        finger[4] = (uint8_t)y;
        finger[5] = (uint8_t)(y >> 8);
        ++count;
    }
    encoded[TOUCH_HID_REPORT_BYTES - 1] = (uint8_t)count;
    for (unsigned i = 0; i < TOUCH_HID_REPORT_BYTES; ++i)
        report[i] = encoded[i];
    return 0;
}
