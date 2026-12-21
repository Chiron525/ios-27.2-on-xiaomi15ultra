/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>

#include "coachz_bb_channels.h"
#include "coachz_bb_control.h"
#include "coachz_bb_mav25.h"
#include "coachz_bb_nas_pool.h"
#include "coachz_bb_qmi_top.h"

static void test_control(void)
{
    struct cbc_state control;
    cbc_init(&control);
    control.mav25 = 1;
    uint64_t input[2] = { 1, 42 }, output;
    const uint64_t supported = (1ull << 0) | (1ull << 1) | (1ull << 2) | (1ull << 3) | (1ull << 6) | (1ull << 8) |
        (1ull << 11) | (1ull << 15) | (1ull << 16) | (1ull << 17) | (1ull << 18) | (1ull << 19) |
        (1ull << 20) | (1ull << 21) | (1ull << 22) | (1ull << 23) | (1ull << 24) | (1ull << 25) |
        (1ull << 26) | (1ull << 27) | (1ull << 28) | (1ull << 29) | (1ull << 30) | (1ull << 31) |
        (1ull << 32) | (1ull << 33) | (1ull << 34) | (1ull << 35) | (1ull << 42) | (1ull << 43) |
        (1ull << 45) | (1ull << 49) | (1ull << 50);
    for (uint32_t selector = 0; selector <= 50; selector++) {
        uint32_t count = 1;
        assert(cbc_call(&control, selector, input, 2, &output, &count) ==
            ((supported & (1ull << selector)) ? CBC_OK : CBC_UNSUPPORTED));
    }
    uint32_t count = 1;
    assert(cbc_call(&control, CBC_GET_CPMS_POLICY, 0, 0, &output, &count) == CBC_OK);
    assert(output == 1 && count == 1);
    control.in_reset = 1;
    count = 1;
    assert(cbc_call(&control, CBC_GET_RESET, 0, 0, &output, &count) == CBC_OK && output == 1);
    assert(CBH_PUBLISHED == 18 && cbh_interface_methods[7].async_args == 0);
}

static void test_service_policy(void)
{
    struct cbq_bridge bridge;
    cbq_init(&bridge);
    assert(!cbq_private_service(&bridge, 0xed));
    bridge.mav25 = 1;
    assert(cbq_private_service(&bridge, 0x52));
    for (uint32_t service = 0xe1; service <= 0xed; service++)
        assert(cbq_private_service(&bridge, service));
    assert(!cbq_private_service(&bridge, 0xee));
    assert(cbm_private_ok(CBM_SVC_AUDIO, 0x0038));
    assert(cbm_private_ok(CBD_SVC_BSP, 0xe00f));
    assert(!cbm_private_ok(CBD_SVC_BSP, 0xffff));
    assert(!cbm_private_ok(0xe3, 0xe00f));
    assert(cbm_private_ok(0xe5, 0x0800));
    assert(!cbm_private_ok(0xe5, 0x0001));
    assert(cbm_private_ok(0xe6, 0x0001));
    assert(!cbm_private_ok(0xe6, 0x0800));
    assert(cbm_private_ok(CBM_SVC_ELQM, 0x0001u) == 1);
    assert(cbm_private_ok(CBM_SVC_ELQM, 0x0003u) == 1);
    assert(cbm_private_ok(CBM_SVC_ELQM, 0x0004u) == 0);

    const int elqm_slot = cbq_client_alloc(&bridge, 0, CBM_SVC_ELQM);
    assert(elqm_slot >= 0);
    const uint8_t cid = bridge.client[elqm_slot].cid;
    const uint8_t registration[] = {CBQ_IF_TYPE, CBQ_HDR + CBQ_SDU_HDR - 1, 0, 0, CBM_SVC_ELQM, cid,
                                    CBQ_QMI_REQUEST, 0x42, 0, 0x01, 0, 0, 0};
    uint8_t reply[32];
    const struct cbq_result route = cbq_from_host(&bridge, 0, registration, sizeof registration, reply, sizeof reply);
    assert(route.kind == CBQ_PRIVATE && route.service == CBM_SVC_ELQM && route.cid == cid);
    const uint8_t *request = registration + CBQ_HDR;
    assert(cbm_private_ok(route.service, cbd_rd16(request + 3)));
    const uint32_t length = cbq_private_answer(request, route.service, route.cid, 0, NULL, 0, reply, sizeof reply);
    const uint8_t expected[] = {CBQ_IF_TYPE, 19, 0, 0x80, CBM_SVC_ELQM, cid,
                                CBQ_QMI_RESPONSE, 0x42, 0, 0x01, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0};
    assert(length == sizeof expected && memcmp(reply, expected, sizeof expected) == 0);

    const struct {
        uint32_t service, message;
        enum cbm_request_policy policy;
    } cases[] = {
        { 0x24, 0x0027, CBM_UNSUPPORTED }, { 0x24, 0x0026, CBM_FORWARD },
        { 0x03, 0x1007, CBM_NAS_UAC_OK }, { 0x03, 0x1008, CBM_OK },
        { 0x03, 0x00e2, CBM_OK }, { 0x03, 0x010b, CBM_OK },
        { 0x03, 0x00eb, CBM_UNSUPPORTED }, { 0x03, 0x00ec, CBM_UNSUPPORTED },
        { 0x03, 0x00a1, CBM_FORWARD }, { 0x03, 0x00e6, CBM_FORWARD },
        { 0x03, 0x1001, CBM_FORWARD }, { 0x03, 0x1009, CBM_FORWARD },
        { 0x03, 0x5555, CBM_FORWARD }, { 0x03, 0x557d, CBM_FORWARD },
        { 0x01, 0x00cd, CBM_UNSUPPORTED }, { 0x01, 0x00c7, CBM_MODIFY_PROFILE },
        { 0x01, 0x00b1, CBM_UNSUPPORTED }, { 0x01, 0x00e1, CBM_UNSUPPORTED },
        { 0x01, 0x0128, CBM_UNSUPPORTED }, { 0x01, 0x0129, CBM_UNSUPPORTED },
        { 0x01, 0x00e4, CBM_FORWARD }, { 0x01, 0x00e9, CBM_FORWARD },
        { 0x01, 0x5555, CBM_FORWARD }, { 0x01, 0x5573, CBM_FORWARD },
        { 0x01, 0x0020, CBM_FORWARD }, { 0x01, 0x00a2, CBM_FORWARD },
        { 0x0b, 0x006e, CBM_MAP_SESSION }, { 0x0b, 0x0038, CBM_FORWARD },
        { 0x0b, 0x5557, CBM_FORWARD }, { 0x0b, 0x5560, CBM_FORWARD },
        { 0x2a, 0x554f, CBM_FORWARD }, { 0x2a, 0x5554, CBM_FORWARD },
        { 0x09, 0x5562, CBM_OK }, { 0x09, 0x5563, CBM_FORWARD },
        { 0x02, 0x5562, CBM_FORWARD },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
        assert(cbm_request(cases[i].service, cases[i].message) == cases[i].policy);

    const uint8_t nas_ok[0x557c - 0x5556 + 1] = {
        [0x555b - 0x5556] = 1, [0x5562 - 0x5556] = 1, [0x556a - 0x5556] = 1,
        [0x5576 - 0x5556] = 1, [0x5577 - 0x5556] = 1, [0x5578 - 0x5556] = 1,
    };
    const uint8_t wds_ok[0x5572 - 0x5556 + 1] = {
        [0x555b - 0x5556] = 1, [0x5566 - 0x5556] = 1, [0x5568 - 0x5556] = 1,
        [0x5569 - 0x5556] = 1, [0x5570 - 0x5556] = 1,
    };
    for (unsigned i = 0; i < sizeof nas_ok; i++)
        assert(cbm_request(0x03, 0x5556 + i) == (nas_ok[i] ? CBM_OK : CBM_UNSUPPORTED));
    for (unsigned i = 0; i < sizeof wds_ok; i++)
        assert(cbm_request(0x01, 0x5556 + i) == (wds_ok[i] ? CBM_OK : CBM_UNSUPPORTED));
    for (unsigned message = 0x1002; message <= 0x1006; message++)
        assert(cbm_request(0x03, message) == CBM_UNSUPPORTED);
    for (unsigned message = 0x00e5; message <= 0x00e8; message++)
        assert(cbm_request(0x01, message) == CBM_UNSUPPORTED);
    for (unsigned message = 0x5558; message <= 0x555f; message++)
        assert(cbm_request(0x0b, message) == CBM_UNSUPPORTED);
    for (unsigned message = 0x5550; message <= 0x5553; message++)
        assert(cbm_request(0x2a, message) == CBM_UNSUPPORTED);
}

static void test_vendor_filter(void)
{
    uint8_t sdu[64] = { CBQ_QMI_REQUEST, 0x65, 0x43, 0x30, 0 };
    uint8_t filtered[64];
    const uint8_t value = 7;
    uint32_t size = CBQ_SDU_HDR;
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x01, &value, 1);
    for (uint8_t type = 0xa0; type <= 0xa4; type++)
        size += cbd_tlv(sdu + size, sizeof sdu - size, type, &value, 1);
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x90, &value, 1);
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x82, &value, 1);
    cbd_wr16(sdu + 5, size - CBQ_SDU_HDR);

    const uint32_t nas_size = cbm_filter(CBD_SVC_NAS, sdu, size, filtered, sizeof filtered);
    assert(nas_size == size - 20 && cbd_rd16(filtered + 5) == nas_size - CBQ_SDU_HDR);
    assert(cbd_rd16(filtered + 1) == 0x4365 && cbd_rd16(filtered + 3) == 0x0030);
    uint32_t len = 0;
    assert(cbd_find(filtered, nas_size, 0x90, &len) && len == 1);
    assert(cbd_find(filtered, nas_size, 0x82, &len) && len == 1);

    const uint32_t wds_size = cbm_filter(CBD_SVC_WDS, sdu, size, filtered, sizeof filtered);
    assert(wds_size == size - 12 && cbd_rd16(filtered + 5) == wds_size - CBQ_SDU_HDR);
    assert(!cbd_find(filtered, wds_size, 0x90, &len));
    assert(!cbd_find(filtered, wds_size, 0xa1, &len));
    assert(!cbd_find(filtered, wds_size, 0xa2, &len));
    assert(cbd_find(filtered, wds_size, 0x82, &len) && len == 1);

    assert(!cbm_filter(CBD_SVC_WDS, sdu, size + 1, filtered, sizeof filtered));
    sdu[size - 3] = 0xff;
    assert(!cbm_filter(CBD_SVC_WDS, sdu, size, filtered, sizeof filtered));
}

static void test_nas_config_filter(void)
{
    static const struct {
        uint16_t message;
        uint8_t tags[4], lengths[4], count;
    } cases[] = {
        {0x0033, {0xa8}, {1}, 1},
        {0x0033, {0xa5, 0xa4, 0xa6}, {1, 1, 5}, 3},
        {0x0033, {0xd0, 0x13}, {1, 1}, 2},
        {0x0003, {0xa0, 0x13, 0x18, 0xd0}, {1, 1, 1, 1}, 4},
        {0x0003, {0xa5, 0xa8, 0xd0}, {1, 1, 1}, 3},
    };
    const uint8_t value[5] = {7, 6, 5, 4, 3};
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t sdu[32] = {CBQ_QMI_REQUEST, 0x65, 0x43}, filtered[32], expected[32];
        uint32_t size = CBQ_SDU_HDR, kept = CBQ_SDU_HDR;
        cbd_wr16(sdu + 3, cases[i].message);
        memcpy(expected, sdu, CBQ_SDU_HDR);
        for (unsigned j = 0; j < cases[i].count; j++) {
            const uint8_t tag = cases[i].tags[j], length = cases[i].lengths[j];
            size += cbd_tlv(sdu + size, sizeof sdu - size, tag, value, length);
            if (tag == 0x13 || tag == 0x18)
                kept += cbd_tlv(expected + kept, sizeof expected - kept, tag, value, length);
        }
        cbd_wr16(sdu + 5, size - CBQ_SDU_HDR);
        cbd_wr16(expected + 5, kept - CBQ_SDU_HDR);
        assert(cbm_filter(CBD_SVC_NAS, sdu, size, filtered, sizeof filtered) == kept);
        assert(memcmp(filtered, expected, kept) == 0);
        assert((kept == CBQ_SDU_HDR) == (i < 2 || i == 4));
    }
}

static void test_activation(void)
{
    struct cbm_sim_identity sim[CBM_SIM_SLOTS] = {0};
    sim[0].iccid_known = sim[0].imsi_known = sim[1].iccid_known = sim[1].imsi_known = 1;
    sim[1].iccid[0] = 0x21;
    uint8_t payload[96], frame[128];
    uint32_t size = cbm_activation(sim, 3, payload, sizeof payload);
    assert(size == sizeof payload);
    uint32_t n = cbq_private_indication(CBD_BSP_ACTIVATION_REGISTER, CBD_SVC_BSP, 1,
        payload, size, frame, sizeof frame);
    assert(n == CBQ_HDR + CBQ_SDU_HDR + size && frame[CBQ_HDR] == CBQ_QMI_INDICATION);
    uint32_t len = 0;
    assert(CBD_PROVISIONED == 2u && CBD_CARD_PROVISIONED == 3u);
    const uint8_t *legacy_provisioned = cbd_find(frame + CBQ_HDR, n - CBQ_HDR, 0x4f, &len);
    assert(legacy_provisioned && len == 1 && legacy_provisioned[0] == CBD_PROVISIONED);
    const uint8_t *slot1_provisioned = cbd_find(frame + CBQ_HDR, n - CBQ_HDR, 0x50, &len);
    assert(slot1_provisioned && len == 1 && slot1_provisioned[0] == CBD_CARD_PROVISIONED);
    const uint8_t *slot2_provisioned = cbd_find(frame + CBQ_HDR, n - CBQ_HDR, 0x51, &len);
    assert(slot2_provisioned && len == 1 && slot2_provisioned[0] == CBD_CARD_PROVISIONED);
    const uint8_t *slot2 = cbd_find(frame + CBQ_HDR, n - CBQ_HDR, 0x46, &len);
    assert(slot2 && len == CBD_ICCID_BYTES && slot2[0] == 0x21);
    assert(cbd_find(frame + CBQ_HDR, n - CBQ_HDR, 0x47, &len) && len == CBD_IMSI_BYTES);
    assert(cbm_chip_info(payload, sizeof payload) == 22);
    assert(cbd_rd32(payload + 3) == CBM_CHIP_ID);
    assert(cbd_rd32(payload + 7) == CBM_SERIAL);
    assert(payload[11] == 0x10);
}

static void test_uim_cards(void)
{
    uint8_t sdu[128] = { CBQ_QMI_INDICATION, 0, 0, 0x32, 0 };
    uint8_t legacy[] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2,
        1, 2, 0, 0, 0, 1,                   /* Slot 1 with a ready USIM. */
        2, 7, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0,
        1, 2, 0, 0, 0, 1,                   /* Slot 2 with a detected USIM. */
        2, 1, 0, 0, 0, 0, 2, 0x01, 0x02, 0, 2, 0, 0, 0, 0, 0,
    };
    uint32_t size = CBQ_SDU_HDR;
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x10, legacy, sizeof legacy);
    cbd_wr16(sdu + 5, size - CBQ_SDU_HDR);
    struct cbm_uim_cards cards;
    assert(cbm_uim_card_status(&cards, sdu, size));
    assert(cards.present_mask == 3 && cards.ready_mask == 1);
    uint8_t provision[49];
    for (uint8_t session = 0; session <= 2; session += 2) {
        const uint32_t n = cbm_uim_provision(&cards, 2, session, 0x20, provision, sizeof provision);
        assert(n && cbd_sdu_ok(provision, n) && cbd_rd16(provision + 5) == n - CBQ_SDU_HDR);
        assert(provision[0] == CBQ_QMI_REQUEST && cbd_rd16(provision + 1) == 0x20);
        assert(cbd_rd16(provision + 3) == CBM_UIM_PROVISION);
        uint32_t len = 0;
        const uint8_t *change = cbd_find(provision, n, 0x01, &len);
        assert(change && len == 2 && change[0] == session && change[1] == 1);
        const uint8_t *app = cbd_find(provision, n, 0x10, &len);
        assert(app && len == 4 && app[0] == 2 && app[1] == 2);
        assert(memcmp(app + 2, cards.app[1].aid, cards.app[1].aid_len) == 0);
    }
    assert(!cbm_uim_provision(&cards, 1, 0, 0x20, provision, sizeof provision));
    cards.secondary = 0x0100;
    assert(!cbm_uim_provision(&cards, 2, 2, 0x20, provision, sizeof provision));

    const uint8_t invalid[] = { 2, 1, 0 };
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x11, invalid, sizeof invalid);
    cbd_wr16(sdu + 5, size - CBQ_SDU_HDR);
    assert(cbm_uim_card_status(&cards, sdu, size));
    assert(cards.present_mask == 1 && !cards.app[1].aid_len);
    assert(!cbm_uim_card_status(&cards, sdu, size - 1));

    const uint8_t busy[] = { 2, 0, 1 };
    sdu[0] = CBQ_QMI_RESPONSE;
    cbd_wr16(sdu + 3, 0x002f);
    size = CBQ_SDU_HDR + cbq_tlv_result(sdu + CBQ_SDU_HDR, 0);
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x10, legacy, sizeof legacy);
    size += cbd_tlv(sdu + size, sizeof sdu - size, 0x15, busy, sizeof busy);
    cbd_wr16(sdu + 5, size - CBQ_SDU_HDR);
    assert(cbm_uim_card_status(&cards, sdu, size));
    assert(cards.present_mask == 3 && cards.ready_mask == 1 && !cards.app[1].aid_len);
}

static void test_uim_card_layout(void)
{
    const uint8_t cases[][4] = {
        /* state, replace, PIN, eligible */
        {1, 0, 0, 1}, {1, 0, 2, 1}, {1, 0, 3, 1},
        {1, 0, 1, 0}, {1, 0, 4, 0}, {1, 0, 5, 0}, {1, 0, 6, 0}, {1, 0, 255, 0},
        {1, 1, 0, 1}, {1, 1, 2, 1}, {1, 1, 3, 1},
        {1, 1, 1, 0}, {1, 1, 4, 0}, {1, 1, 5, 0}, {1, 2, 2, 0}, {1, 255, 2, 0},
        {0, 0, 0, 0}, {2, 0, 2, 0}, {3, 0, 2, 0}, {4, 0, 2, 0},
        {5, 0, 2, 0}, {6, 0, 2, 0}, {7, 0, 2, 0}, {8, 0, 2, 0},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const uint8_t state = cases[i][0], replace = cases[i][1], pin = cases[i][2];
        const uint8_t upin = replace == 1 ? pin : 4;
        const uint8_t app_pin = replace == 1 ? 1 : pin;
        const uint8_t slot[] = {
            1, upin, 0, 0, 0, 3,
            1, 2, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0,                      /* SIM */
            2, state, 0, 0, 0, 0, 1, 0x12, replace, app_pin, 0, 0, 0, 0, 0, /* Preferred USIM */
            2, 2, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,                      /* Later USIM */
        };
        const uint8_t header[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, CBM_SIM_SLOTS};
        uint8_t layout[sizeof header + CBM_SIM_SLOTS * sizeof slot];
        memcpy(layout, header, sizeof header);
        for (unsigned role = 0; role < CBM_SIM_SLOTS; role++)
            memcpy(layout + sizeof header + role * sizeof slot, slot, sizeof slot);
        struct cbm_uim_cards cards;
        assert(cbm_uim_card_layout(&cards, layout, sizeof layout, 0));
        assert(cards.present_mask == 3 && cards.ready_mask == (state == 7 ? 3 : 0));
        for (unsigned role = 0; role < CBM_SIM_SLOTS; role++) {
            const struct cbm_uim_app *app = &cards.app[role];
            assert(app->type == 2 && app->state == state && app->pin == pin);
            assert(app->aid_len == cases[i][3]);
        }
    }
}

static void test_uim_mapping(void)
{
    const struct {
        uint8_t mapping[2], mapping_len, alternate, alternate_len, session, slot;
    } cases[] = {
        {{2, 2}, 2, 1, 1, 2, 2},
        {{0, 0}, 1, 2, 1, 0, 2},
        {{2, 0}, 1, 0, 0, 2, 1},
        {{0, 0}, 0, 2, 1, 0xff, 2},
        {{0, 0}, 0, 0, 0, 0xff, 1},
        {{7, 0}, 2, 2, 1, 7, 0},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t sdu[16];
        uint32_t size = CBQ_SDU_HDR;
        size += cbd_tlv(sdu + size, sizeof sdu - size, 0x01, cases[i].mapping, cases[i].mapping_len);
        if (cases[i].alternate_len)
            size += cbd_tlv(sdu + size, sizeof sdu - size, 0x10, &cases[i].alternate, cases[i].alternate_len);
        cbd_request(sdu, 1, CBM_UIM_MAP_SESSION, size - CBQ_SDU_HDR);
        const struct cbm_uim_map map = cbm_uim_map_session(sdu, size);
        assert(map.session == cases[i].session && map.slot == cases[i].slot);
        const struct cbm_uim_map malformed = cbm_uim_map_session(sdu, size - 1);
        assert(malformed.session == 0xff && malformed.slot == 1);
    }

    struct cbm_uim_cards cards = { .primary = 0xffff, .secondary = 0xffff };
    cards.app[1].aid_len = 1;
    uint8_t slots[CBM_SIM_SLOTS] = {0};
    assert(!cbm_uim_fallback_slot(&cards, slots, 0, 0));
    assert(cbm_uim_fallback_slot(&cards, slots, 0, 1) == 2);
    assert(!cbm_uim_fallback_slot(&cards, slots, 2, 1));
    slots[0] = 2;
    assert(!cbm_uim_fallback_slot(&cards, slots, 0, 1));
    slots[0] = 1;
    slots[1] = 1;
    assert(!cbm_uim_fallback_slot(&cards, slots, 0, 1));
    slots[1] = 0;
    cards.ready_mask = 2;
    assert(!cbm_uim_fallback_slot(&cards, slots, 0, 1));
    cards.ready_mask = 0;
    cards.secondary = 0x0100;
    assert(!cbm_uim_fallback_slot(&cards, slots, 0, 1));
}

static void test_qmi_top(void)
{
    struct bb_qmi_top tops[BB_QMI_TOP_ENTRIES] = {0};
    const struct bb_qmi_top *selected[BB_QMI_TOP_REPORT];
    uint8_t replace_next = 0;
    for (unsigned msg = 0; msg < BB_QMI_TOP_ENTRIES; msg++)
        bb_qmi_top_add(tops, &replace_next, 'H', 2, msg, 0, 0);
    assert(!bb_qmi_top_select(tops, selected));

    for (unsigned i = 1; i < 24; i++) bb_qmi_top_add(tops, &replace_next, 'H', 2, 31, 0, 0);
    assert(!bb_qmi_top_select(tops, selected));
    bb_qmi_top_add(tops, &replace_next, 'H', 2, 31, 0, 0);
    assert(bb_qmi_top_select(tops, selected) == 1 && selected[0]->msg == 31 && selected[0]->count == 25);

    for (unsigned msg = 0x80; msg <= 0x86; msg++) {
        for (unsigned i = 0; i < msg - 0x65; i++) bb_qmi_top_add(tops, &replace_next, 'L', 0xb, msg, 0, 0x5e);
    }
    assert(bb_qmi_top_select(tops, selected) == BB_QMI_TOP_REPORT);
    for (unsigned i = 0; i < BB_QMI_TOP_REPORT; i++) {
        assert(selected[i]->msg == 0x86 - i && selected[i]->count == 33 - i);
        assert(selected[i]->dir == 'L' && selected[i]->svc == 0xb && selected[i]->error == 0x5e);
    }

    for (unsigned i = 0; i < 50; i++) {
        bb_qmi_top_add(tops, &replace_next, 'H', 2, 0x2e, 0, 0);
        bb_qmi_top_add(tops, &replace_next, 'M', 2, 0x2e, 2, 0);
    }
    assert(bb_qmi_top_select(tops, selected) == BB_QMI_TOP_REPORT);
    assert(selected[0]->dir == 'H' && selected[1]->dir == 'M');
    assert(selected[0]->count == 50 && selected[1]->count == 50);

    /* All five fields distinguish traffic, and a table of repeated keys is retained. */
    memset(tops, 0, sizeof tops);
    for (unsigned i = 0; i < BB_QMI_TOP_ENTRIES; i++) {
        bb_qmi_top_add(tops, &replace_next, 'M', 0xb, 0x38, 2, i);
        bb_qmi_top_add(tops, &replace_next, 'M', 0xb, 0x38, 2, i);
    }
    bb_qmi_top_add(tops, &replace_next, 'H', 0xb, 0x38, 2, 0);
    bb_qmi_top_add(tops, &replace_next, 'M', 2, 0x38, 2, 0);
    bb_qmi_top_add(tops, &replace_next, 'M', 0xb, 0x39, 2, 0);
    bb_qmi_top_add(tops, &replace_next, 'M', 0xb, 0x38, 4, 0);
    bb_qmi_top_add(tops, &replace_next, 'M', 0xb, 0x38, 2, 0x5e);
    for (unsigned i = 0; i < BB_QMI_TOP_ENTRIES; i++)
        assert(tops[i].count == 2 && tops[i].error == i);

    tops[0].count = tops[BB_QMI_TOP_ENTRIES - 1].count = UINT32_MAX;
    bb_qmi_top_add(tops, &replace_next, 'M', 0xb, 0x38, 2, 0);
    assert(bb_qmi_top_select(tops, selected) == 2);
    assert(selected[0] == &tops[0] && selected[1] == &tops[BB_QMI_TOP_ENTRIES - 1]);
    assert(selected[0]->count == UINT32_MAX);
}

static struct cbq_result nas_ctl(struct cbq_bridge *bridge, unsigned channel, unsigned message,
    const uint8_t *arg, uint32_t len, unsigned error)
{
    uint8_t frame[32], reply[32];
    uint8_t *sdu = frame + CBQ_HDR;
    const uint32_t tlvs = len ? cbd_tlv(sdu + CBQ_CTL_HDR, sizeof frame - CBQ_HDR - CBQ_CTL_HDR, 1, arg, len) : 0;
    cbq_frame_header(frame, CBQ_CTL_HDR + tlvs, 0, 0);
    frame[3] = 0;
    sdu[0] = 0;
    sdu[1] = 1;
    cbq_wr16(sdu + 2, message);
    cbq_wr16(sdu + 4, tlvs);
    const struct cbq_result r = cbq_from_host(bridge, channel, frame, CBQ_HDR + CBQ_CTL_HDR + tlvs, reply, sizeof reply);
    assert(r.kind == CBQ_TO_HOST && r.channel == channel);
    assert(cbq_rd16(reply + CBQ_HDR + CBQ_CTL_HDR + 5) == error);
    return r;
}

static void test_client_capacity(void)
{
    struct cbq_bridge bridge;
    const uint8_t services[] = { 0x01, 0x02, 0x03, 0x05, 0x09, 0x0b, 0x11, 0x1a, 0x24, 0x2a, 0xe1 };
    cbq_init(&bridge);
    bridge.mav25 = 1;
    for (unsigned i = 0; i < sizeof services; i++)
        assert(cbq_server_new(&bridge, services[i], 1, 3, 0x100 + i));

    for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++) {
        const uint8_t service = services[i < 120 ? i % sizeof services : 0];
        const unsigned channel = i < 120 ? i % CBQ_CHANNELS : 0;
        const struct cbq_result r = nas_ctl(&bridge, channel, CBQ_CTL_GET_CLIENT_ID, &service, 1, 0);
        assert(r.local_port == CBQ_PORT_BASE + i && r.service == service && r.cid > 0 && r.cid < 255);
        assert(cbq_client_find(&bridge, channel, service, r.cid) == (int)i);
    }
    assert(!nas_ctl(&bridge, 0, CBQ_CTL_GET_CLIENT_ID, services, 1, CBQ_ERR_CLIENT_IDS_EXHAUSTED).local_port);

    cbq_init(&bridge);
    assert(cbq_server_new(&bridge, services[0], 1, 3, 0x100));
    bridge.last_cid[0][services[0]] = 253;
    for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++) {
        const struct cbq_result r = nas_ctl(&bridge, 0, CBQ_CTL_GET_CLIENT_ID, services, 1, 0);
        assert(r.cid == (i == 0 ? 254 : i));
    }
}

static struct cbn_request nas_request(struct cbn_state *nas, const struct cbq_result *client,
    uint16_t msg, uint16_t txn, const uint8_t *arg, unsigned len, int queued)
{
    uint8_t sdu[24], filtered[sizeof sdu];
    const uint32_t body = arg ? cbd_tlv(sdu + CBQ_SDU_HDR, sizeof sdu - CBQ_SDU_HDR, 1, arg, len) : 0;
    const uint32_t n = cbd_request(sdu, txn, msg, body);
    assert(cbm_request(client->service, msg) == CBM_FORWARD);
    assert(cbm_filter(client->service, sdu, n, filtered, sizeof filtered) == n);
    const struct cbn_request r = cbn_prepare(nas, client->local_port - CBQ_PORT_BASE, filtered, n);
    assert(r.host_txn == txn && cbd_rd16(sdu + 1) == txn);
    assert(cbd_rd16(filtered + 1) == (r.pool_txn ? r.pool_txn : txn));
    if (r.pool_txn && queued) cbn_commit(nas, client, &r);
    return r;
}

static void nas_response(struct cbn_state *nas, const struct cbq_bridge *bridge, struct cbn_request r,
    unsigned msg, unsigned error, const struct cbq_result *client)
{
    uint8_t sdu[CBQ_SDU_HDR + 7], out[CBQ_HDR + sizeof sdu];
    const uint32_t n = cbd_request(sdu, r.pool_txn, msg, cbq_tlv_result(sdu + CBQ_SDU_HDR, error));
    sdu[0] = CBQ_QMI_RESPONSE;
    uint8_t channel = 0xff;
    assert(cbn_rx_ok(bridge, 3, 0x141, sdu, n, sizeof out));
    const uint32_t len = cbn_response(nas, bridge, r.sub, sdu, n, cbd_error(sdu, n), out, &channel);
    if (!client) {
        assert(!len && channel == 0xff);
        return;
    }
    assert(len == sizeof out && channel == client->channel);
    assert(out[0] == CBQ_IF_TYPE && cbq_rd16(out + 1) == len - 1u && out[3] == CBQ_FLAG_SERVICE);
    assert(out[4] == CBD_SVC_NAS && out[5] == client->cid);
    assert(out[CBQ_HDR] == CBQ_QMI_RESPONSE && cbd_rd16(out + CBQ_HDR + 1) == r.host_txn);
    assert(cbd_rd16(out + CBQ_HDR + 3) == msg && cbd_error(out + CBQ_HDR, n) == error);
}

static void test_nas_pool(void)
{
    struct cbq_bridge bridge;
    struct cbn_state nas = { 0 };
    const uint8_t service = CBD_SVC_NAS, wds = CBD_SVC_WDS;
    const uint8_t sub0[] = { 0 }, sub1[] = { 1, 0, 0, 0 }, sub2[] = { 2 }, wide[] = { 0, 1, 0, 0 };
    struct cbq_result client[16];
    struct cbn_request request[16];
    cbq_init(&bridge);
    bridge.mav25 = 1;
    assert(cbq_server_new(&bridge, service, 1, 3, 0x141));
    assert(cbq_server_new(&bridge, wds, 1, 3, 0x140));
    for (unsigned i = 0; i < 16; i++) {
        client[i] = nas_ctl(&bridge, i % 2, CBQ_CTL_GET_CLIENT_ID, &service, 1, 0);
        cbn_client_init(&nas, client[i].local_port - CBQ_PORT_BASE);
    }
    assert(client[0].cid == client[1].cid && client[0].channel != client[1].channel);
    assert(cbq_client_alloc(&bridge, CBQ_INTERNAL, service) == 16);
    assert(cbq_client_alloc(&bridge, 0, wds) == 17);
    assert(CBQ_NAS_POOL_PORT(0) == 0x41c0 && CBQ_NAS_POOL_PORT(1) == 0x41c1);
    assert(!cbn_port(CBQ_NAS_POOL_PORT(0) - 1) && cbn_port(CBQ_NAS_POOL_PORT(0)));
    assert(cbn_port(CBQ_NAS_POOL_PORT(1)) && !cbn_port(CBQ_NAS_POOL_PORT(2)));

    const struct { const uint8_t *arg; unsigned len, error; } invalid[] = {
        { 0, 0, CBQ_ERR_MISSING_ARGUMENT }, { sub1, 2, CBQ_ERR_MISSING_ARGUMENT },
        { sub2, 1, CBQ_ERR_NOT_SUPPORTED }, { wide, 4, CBQ_ERR_NOT_SUPPORTED },
    };
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        struct cbn_request r = nas_request(&nas, &client[0], CBN_BIND_SUBSCRIPTION, 1, invalid[i].arg, invalid[i].len, 1);
        assert(!r.pool_txn && r.error == invalid[i].error && !nas.client[0].bound);
    }
    const struct cbn_request default_sub = nas_request(&nas, &client[0], 0x004f, 3, 0, 0, 1);
    assert(default_sub.sub == 0 && default_sub.pool_txn == 1 && !nas.client[0].bound);
    nas_response(&nas, &bridge, default_sub, 0x004f, 0, &client[0]);

    const struct cbn_request not_queued = nas_request(&nas, &client[0], CBN_BIND_SUBSCRIPTION, 3, sub1, 4, 0);
    assert(not_queued.pool_txn == 1 && !nas.pool[1].count && nas.pool[1].bound_state == CBN_UNBOUND);
    assert(!nas.client[0].bound);
    const struct cbn_request bind0 = nas_request(&nas, &client[0], CBN_BIND_SUBSCRIPTION, 4, sub0, 1, 1);
    const struct cbn_request bind1 = nas_request(&nas, &client[8], CBN_BIND_SUBSCRIPTION, 4, sub1, 4, 1);
    assert(bind0.is_bind && bind0.sub == 0 && bind1.is_bind && bind1.sub == 1);
    assert(nas.pool[1].bound_state == CBN_BINDING);

    const struct cbn_request concurrent = nas_request(&nas, &client[1], CBN_BIND_SUBSCRIPTION, 4, sub0, 1, 1);
    assert(concurrent.is_bind && concurrent.sub == 0 && concurrent.pool_txn != bind0.pool_txn);
    assert(nas.pool[0].count == 2 && nas.pool[0].bound_state == CBN_BINDING);
    nas_response(&nas, &bridge, bind0, CBN_BIND_SUBSCRIPTION, 0, &client[0]);
    assert(nas.pool[0].count == 1 && nas.pool[0].bound_state == CBN_BOUND);
    nas_response(&nas, &bridge, concurrent, CBN_BIND_SUBSCRIPTION, 0x5f, &client[1]);
    assert(nas.pool[0].count == 0 && nas.pool[0].bound_state == CBN_BOUND);

    nas_response(&nas, &bridge, bind1, CBN_BIND_SUBSCRIPTION, CBQ_ERR_CLIENT_IDS_EXHAUSTED, &client[8]);
    assert(nas.pool[1].bound_state == CBN_UNBOUND);
    const struct cbn_request retry = nas_request(&nas, &client[9], CBN_BIND_SUBSCRIPTION, 5, sub1, 4, 1);
    assert(retry.pool_txn != bind1.pool_txn);
    nas_response(&nas, &bridge, retry, 0x004f, 0, 0);
    assert(nas.pool[1].bound_state == CBN_BINDING);
    nas_response(&nas, &bridge, retry, CBN_BIND_SUBSCRIPTION, 0, &client[9]);
    assert(nas.pool[0].bound_state == CBN_BOUND && nas.pool[1].bound_state == CBN_BOUND);

    for (unsigned i = 0; i < 16; i++) {
        const struct cbn_request cached = nas_request(&nas, &client[i], CBN_BIND_SUBSCRIPTION, 6,
            i < 8 ? sub0 : sub1, i < 8 ? 1 : 4, 1);
        assert(!cached.pool_txn && !cached.error && nas.client[i].bound && nas.client[i].sub == i / 8);
        request[i] = nas_request(&nas, &client[i], 0x004f, (uint16_t)(0x100 + i / 2), 0, 0, 1);
        assert(request[i].sub == i / 8 && request[i].pool_txn);
    }
    assert(nas.pool[0].count == 8 && nas.pool[1].count == 8);
    for (unsigned i = 16; i-- > 0;)
        nas_response(&nas, &bridge, request[i], 0x004f, 0, &client[i]);
    nas_response(&nas, &bridge, request[0], 0x004f, 0, 0);

    const struct cbn_request released = nas_request(&nas, &client[8], 0x004f, 99, 0, 0, 1);
    const uint8_t release_arg[] = { service, client[8].cid };
    (void)nas_ctl(&bridge, client[8].channel, CBQ_CTL_RELEASE_CLIENT_ID, release_arg, sizeof release_arg, 0);
    cbn_release_pending(&nas, &bridge);
    assert(!cbq_next_release(&bridge) && !nas.client[8].bound && nas.pool[1].bound_state == CBN_BOUND);
    bridge.last_cid[client[8].channel][service] = client[8].cid - 1;
    const struct cbq_result replacement = nas_ctl(&bridge, client[8].channel, CBQ_CTL_GET_CLIENT_ID, &service, 1, 0);
    assert(replacement.local_port == client[8].local_port && replacement.cid == client[8].cid);
    nas_response(&nas, &bridge, released, 0x004f, 0, 0);

    const uint8_t release_wds[] = { wds, bridge.client[17].cid };
    (void)nas_ctl(&bridge, 0, CBQ_CTL_RELEASE_CLIENT_ID, release_wds, sizeof release_wds, 0);
    cbn_release_pending(&nas, &bridge);
    assert(cbq_next_release(&bridge) == CBQ_PORT_BASE + 17 && !cbq_next_release(&bridge));

    uint8_t sdu[CBQ_SDU_HDR + 1], out[CBQ_HDR + sizeof sdu];
    const uint32_t n = cbd_request(sdu, 0, 0x004f, 0);
    sdu[0] = CBQ_QMI_INDICATION;
    assert(cbn_rx_ok(&bridge, 3, 0x141, sdu, n, sizeof out));
    assert(!cbn_rx_ok(&bridge, 4, 0x141, sdu, n, sizeof out));
    assert(!cbn_rx_ok(&bridge, 3, 0x140, sdu, n, sizeof out));
    assert(!cbn_rx_ok(&bridge, 3, 0x141, sdu, n - 1, sizeof out));
    assert(!cbn_rx_ok(&bridge, 3, 0x141, sdu, n + 1, sizeof out));
    assert(!cbn_rx_ok(&bridge, 3, 0x141, sdu, n, CBQ_HDR));
    for (unsigned sub = 0; sub < CBQ_NAS_POOL_SUBS; sub++) {
        unsigned count = 0;
        for (unsigned slot = 0; slot < CBQ_MAX_CLIENTS; slot++) {
            const uint32_t size = cbn_indication(&nas, &bridge, sub, slot, sdu, n, out);
            assert((size != 0) == (sub == 0 ? slot <= 8 : slot > 8 && slot < 16));
            if (size) {
                assert(size == CBQ_HDR + n && out[4] == service && out[5] == bridge.client[slot].cid);
                assert(out[CBQ_HDR] == CBQ_QMI_INDICATION && cbd_rd16(out + CBQ_HDR + 3) == 0x004f);
                count++;
            }
        }
        assert(count == (sub == 0 ? 9 : 7));
    }

    const struct cbn_request stale = nas_request(&nas, &client[15], 0x004f, 0x123, 0, 0, 1);
    cbq_server_del(&bridge, service, 3, 0x141);
    assert(!cbn_rx_ok(&bridge, 3, 0x141, sdu, n, sizeof out));
    cbn_reset(&nas);
    assert(!nas.pool[0].count && !nas.pool[1].count && !nas.client[15].bound && !nas.client[15].sub);
    assert(nas.pool[0].bound_state == CBN_UNBOUND && nas.pool[1].bound_state == CBN_UNBOUND);
    assert(cbq_server_new(&bridge, service, 1, 3, 0x141));
    const struct cbn_request rebound = nas_request(&nas, &client[15], CBN_BIND_SUBSCRIPTION, 0x124, sub1, 4, 1);
    assert(rebound.pool_txn != stale.pool_txn && rebound.is_bind);
    nas_response(&nas, &bridge, stale, 0x004f, 0, 0);
    (void)nas_ctl(&bridge, 1, CBQ_CTL_SYNC, 0, 0, 0);
    cbn_release_pending(&nas, &bridge);
    assert(!cbq_next_release(&bridge) && !nas.client[15].bound);
    nas_response(&nas, &bridge, rebound, CBN_BIND_SUBSCRIPTION, 0, 0);
    assert(nas.pool[1].bound_state == CBN_BOUND);
}

static void test_nas_ind_reg(void)
{
    struct cbn_state nas = { 0 };
    struct cbq_bridge bridge;
    cbq_init(&bridge);
    const int sub0a = cbq_client_alloc(&bridge, 0, CBD_SVC_NAS);
    const int sub0b = cbq_client_alloc(&bridge, 1, CBD_SVC_NAS);
    const int sub1 = cbq_client_alloc(&bridge, 1, CBD_SVC_NAS);
    assert(sub0a >= 0 && sub0b >= 0 && sub1 >= 0);
    nas.client[sub1] = (struct cbn_client){ 1, 1 };
    nas.pool[0].bound_state = nas.pool[1].bound_state = CBN_BOUND;

    uint8_t sdu[64];
    uint32_t next[4];
    const uint32_t zero[4] = { 0 };
    const uint8_t flags[] = {
        0x12, 1, 0, 1, 0x18, 1, 0, 1, 0x20, 1, 0, 1, 0x40, 1, 0, 1, 0x7f, 1, 0, 1,
        0x80, 1, 0, 1, 0x22, 2, 0, 1, 1,
    };
    memcpy(sdu + CBQ_SDU_HDR, flags, sizeof flags);
    const uint32_t n = cbd_request(sdu, 1, CBN_IND_REGISTER, sizeof flags);
    assert(cbn_merge_ind_reg(&nas.pool[0], sdu, n, next) == 0);
    assert(!memcmp(sdu + CBQ_SDU_HDR, flags, sizeof flags));
    assert(!memcmp(nas.pool[0].ind_reg_mask, zero, sizeof zero));
    const uint32_t enabled[] = { (1u << 0x12) | (1u << 0x18), 1u, 1u, 1u << 31 };
    assert(!memcmp(next, enabled, sizeof enabled));
    cbn_commit_ind_reg(&nas.pool[0], next);

    const uint8_t later[] = {
        0x12, 1, 0, 1, 0x18, 1, 0, 0, 0x20, 1, 0, 0, 0x40, 1, 0, 0, 0x7f, 1, 0, 0,
        0x80, 1, 0, 0, 0x22, 1, 0, 0, 0x18, 2, 0, 0, 0,
    };
    memcpy(sdu + CBQ_SDU_HDR, later, sizeof later);
    const uint32_t len = cbd_request(sdu, 2, CBN_IND_REGISTER, sizeof later);
    assert(cbn_merge_ind_reg(&nas.pool[1], sdu, len, next) == 0);
    assert(!memcmp(sdu + CBQ_SDU_HDR, later, sizeof later));
    assert(cbn_merge_ind_reg(&nas.pool[0], sdu, len, next) == 4);
    for (unsigned at = 3; at < 20; at += 4) assert(sdu[CBQ_SDU_HDR + at] == 1);
    assert(!memcmp(sdu + CBQ_SDU_HDR + 20, later + 20, sizeof later - 20));
    assert(!memcmp(next, enabled, sizeof enabled));

    memcpy(sdu + CBQ_SDU_HDR, later, sizeof later);
    assert(cbn_merge_ind_reg(&nas.pool[0], sdu, len - 1, next) == 0);
    assert(cbn_merge_ind_reg(&nas.pool[0], sdu, len + 1, next) == 0);
    sdu[0] = CBQ_QMI_RESPONSE;
    assert(cbn_merge_ind_reg(&nas.pool[0], sdu, len, next) == 0);
    cbd_request(sdu, 3, 0x0033, sizeof later);
    assert(cbn_merge_ind_reg(&nas.pool[0], sdu, len, next) == 0);
    assert(!memcmp(sdu + CBQ_SDU_HDR, later, sizeof later));
    assert(!memcmp(next, enabled, sizeof enabled));

    cbq_client_free(&bridge, (unsigned)sub0a);
    cbn_release_pending(&nas, &bridge);
    assert(!memcmp(nas.pool[0].ind_reg_mask, enabled, sizeof enabled));
    cbn_commit_ind_reg(&nas.pool[1], enabled);
    cbq_client_free(&bridge, (unsigned)sub0b);
    cbn_release_pending(&nas, &bridge);
    assert(!memcmp(nas.pool[0].ind_reg_mask, zero, sizeof zero));
    assert(nas.pool[0].bound_state == CBN_BOUND);
    assert(!memcmp(nas.pool[1].ind_reg_mask, enabled, sizeof enabled));
    cbn_reset(&nas);
    assert(!memcmp(nas.pool[1].ind_reg_mask, zero, sizeof zero));
}

static void test_nas_pool_transactions(void)
{
    struct cbq_bridge bridge;
    struct cbn_state nas = { 0 };
    const uint8_t service = CBD_SVC_NAS;
    cbq_init(&bridge);
    assert(cbq_server_new(&bridge, service, 1, 3, 0x141));
    const struct cbq_result client = nas_ctl(&bridge, 0, CBQ_CTL_GET_CLIENT_ID, &service, 1, 0);
    const struct cbn_request oldest = nas_request(&nas, &client, 0x004f, 1, 0, 0, 1);
    nas.pool[0].next_txn = 0xfffe;
    const struct cbn_request wrap = nas_request(&nas, &client, 0x004f, 2, 0, 0, 1);
    const struct cbn_request after = nas_request(&nas, &client, 0x004f, 3, 0, 0, 1);
    assert(oldest.pool_txn == 1 && wrap.pool_txn == 0xffff && after.pool_txn == 2);
    for (unsigned i = 3; i < CBN_INFLIGHT; i++)
        assert(nas_request(&nas, &client, 0x004f, (uint16_t)i, 0, 0, 1).pool_txn);
    assert(nas.pool[0].count == CBN_INFLIGHT);
    const struct cbn_request overflow = nas_request(&nas, &client, 0x004f, 0xabc, 0, 0, 1);
    assert(nas.pool[0].count == CBN_INFLIGHT);
    nas_response(&nas, &bridge, oldest, 0x004f, 0, 0);
    nas_response(&nas, &bridge, wrap, 0x004f, 0, &client);
    nas_response(&nas, &bridge, overflow, 0x004f, 0, &client);
    assert(nas.pool[0].count == CBN_INFLIGHT - 2);
}

static void test_nas_enable_5g_sa(void)
{
    const uint8_t request[] = {CBQ_QMI_REQUEST, 0x42, 0, 0x33, 0, 11, 0,
                               0x17, 1, 0, 1, 0x2e, 4, 0, 1, 0, 0, 0};
    uint8_t sdu[sizeof request], expected[sizeof request];
    const uint32_t modes[] = {0, 1, 2, 3, 0x12345678u, UINT32_MAX};
    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        const uint32_t mode = modes[i];
        const uint32_t sent_mode = mode == 1u ? 0u : mode;
        int32_t orig = -2, sent = -2;
        memcpy(sdu, request, sizeof sdu);
        memcpy(expected, request, sizeof expected);
        cbd_wr32(sdu + 14, mode);
        cbd_wr32(expected + 14, sent_mode);
        assert(cbm_nas_enable_5g_sa(sdu, sizeof sdu, &orig, &sent) == (mode == 1u));
        assert(orig == (int32_t)mode && sent == (int32_t)sent_mode);
        assert(memcmp(sdu, expected, sizeof sdu) == 0);
    }
    memcpy(sdu, request, sizeof sdu);
    assert(cbm_nas_enable_5g_sa(sdu, sizeof sdu, NULL, NULL));
    assert(!cbm_nas_enable_5g_sa(sdu, sizeof sdu, NULL, NULL));

    const struct {
        unsigned byte;
        uint8_t value;
        uint32_t size;
        uint8_t tlv_len;
    } rejected[] = {
        {0, CBQ_QMI_RESPONSE, sizeof sdu, 4},
        {3, 0x34, sizeof sdu, 4},
        {5, 10, sizeof sdu - 1, 3}, /* Well-formed TLV, wrong value length. */
        {5, 4, sizeof sdu, 4},      /* Trailing bytes beyond the declared SDU. */
        {11, 0x2d, sizeof sdu, 4},
        {5, 11, sizeof sdu, 5},     /* TLV overruns the declared SDU. */
        {0, CBQ_QMI_REQUEST, CBQ_SDU_HDR - 1, 4},
        {0, CBQ_QMI_REQUEST, sizeof sdu - 1, 4},
    };
    for (unsigned i = 0; i < sizeof rejected / sizeof rejected[0]; ++i) {
        memcpy(sdu, request, sizeof sdu);
        sdu[rejected[i].byte] = rejected[i].value;
        sdu[12] = rejected[i].tlv_len;
        memcpy(expected, sdu, sizeof expected);
        int32_t orig = -1, sent = -1;
        assert(!cbm_nas_enable_5g_sa(sdu, rejected[i].size, &orig, &sent));
        assert(orig == -1 && sent == -1 && memcmp(sdu, expected, sizeof sdu) == 0);
    }
}

static void test_nas_patch_ims_pref(void)
{
    const struct {
        uint8_t kind, tag, system;
        uint16_t message, error;
        uint64_t mask;
        int patched;
    } cases[] = {
        {CBQ_QMI_RESPONSE,   0x10, 0x0c, 0x73, 0,    0x02, 1},
        {CBQ_QMI_INDICATION, 0x01, 0x08, 0x74, 0,    0x04, 1},
        {CBQ_QMI_RESPONSE,   0x10, 0x08, 0x73, 0, 1ull << 63, 1},
        {CBQ_QMI_RESPONSE,   0x10, 0x0c, 0x73, 0,    0x00, 0},
        {CBQ_QMI_RESPONSE,   0x10, 0x0c, 0x73, 0,    0x03, 0},
        {CBQ_QMI_RESPONSE,   0x10, 0x04, 0x73, 0,    0x02, 0},
        {CBQ_QMI_RESPONSE,   0x10, 0x0c, 0x73, 0x5f, 0x02, 0},
        {CBQ_QMI_RESPONSE,   0x01, 0x0c, 0x73, 0,    0x02, 0},
        {CBQ_QMI_INDICATION, 0x10, 0x0c, 0x74, 0,    0x02, 0},
        {CBQ_QMI_INDICATION, 0x01, 0x0c, 0x73, 0,    0x02, 0},
        {CBQ_QMI_REQUEST,    0x01, 0x0c, 0x74, 0,    0x02, 0},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        uint8_t sdu[32] = {}, expected[sizeof sdu];
        uint32_t body = cases[i].kind == CBQ_QMI_RESPONSE ?
            cbq_tlv_result(sdu + CBQ_SDU_HDR, cases[i].error) : 0u;
        uint8_t value[9] = {cases[i].system};
        cbd_wr32(value + 1, (uint32_t)cases[i].mask);
        cbd_wr32(value + 5, (uint32_t)(cases[i].mask >> 32));
        const uint32_t at = CBQ_SDU_HDR + body;
        body += cbd_tlv(sdu + at, sizeof sdu - at, cases[i].tag, value, sizeof value);
        const uint32_t size = cbd_request(sdu, 0x42, cases[i].message, body);
        sdu[0] = cases[i].kind;
        memcpy(expected, sdu, sizeof expected);
        assert(!cbm_nas_patch_ims_pref(sdu, size - 1));
        assert(!cbm_nas_patch_ims_pref(sdu, size + 1));
        assert(memcmp(sdu, expected, sizeof sdu) == 0);

        if (cases[i].patched) expected[at + 4] |= 1u;
        assert(cbm_nas_patch_ims_pref(sdu, size) == cases[i].patched);
        assert(memcmp(sdu, expected, sizeof sdu) == 0);
    }

    uint8_t short_ind[] = {CBQ_QMI_INDICATION, 0, 0, 0x74, 0, 11, 0,
                           0x01, 8, 0, 0x0c, 2, 0, 0, 0, 0, 0, 0};
    uint8_t original[sizeof short_ind];
    memcpy(original, short_ind, sizeof original);
    assert(!cbm_nas_patch_ims_pref(short_ind, sizeof short_ind));
    assert(memcmp(short_ind, original, sizeof original) == 0);
}

static void test_nas_synth_ims_pref(void)
{
    uint8_t failed[] = {CBQ_QMI_RESPONSE, 0x34, 0x12, 0x73, 0, 7, 0, 0x02, 4, 0, 1, 0, 3, 0};
    uint8_t expected[] = {CBQ_QMI_RESPONSE, 0x34, 0x12, 0x73, 0, 19, 0, 0x02, 4, 0, 0, 0, 0, 0,
                          0x10, 9, 0, 0x08, 0x03, 0, 0, 0, 0, 0, 0, 0};
    uint8_t out[sizeof expected];
    assert(cbm_nas_synth_ims_pref(failed, sizeof failed, CBM_NAS_SYS_MODE_LTE, out, sizeof out) == sizeof out);
    assert(memcmp(out, expected, sizeof out) == 0);
    expected[17] = 0x0c;
    assert(cbm_nas_synth_ims_pref(failed, sizeof failed, CBM_NAS_SYS_MODE_NR5G, out, sizeof out) == sizeof out);
    assert(memcmp(out, expected, sizeof out) == 0);

    assert(!cbm_nas_synth_ims_pref(failed, sizeof failed, CBM_NAS_SYS_MODE_LTE, out, sizeof out - 1));
    assert(!cbm_nas_synth_ims_pref(failed, sizeof failed - 1, CBM_NAS_SYS_MODE_LTE, out, sizeof out));
    assert(!cbm_nas_synth_ims_pref(failed, sizeof failed, 0x04, out, sizeof out));
    assert(!cbm_nas_synth_ims_pref(NULL, sizeof failed, CBM_NAS_SYS_MODE_LTE, out, sizeof out));
    assert(!cbm_nas_synth_ims_pref(failed, sizeof failed, CBM_NAS_SYS_MODE_LTE, NULL, sizeof out));
    failed[12] = 0x05;
    assert(!cbm_nas_synth_ims_pref(failed, sizeof failed, CBM_NAS_SYS_MODE_LTE, out, sizeof out));
    assert(memcmp(out, expected, sizeof out) == 0);
}

static void test_voice_dial_filter(void)
{
    uint8_t sdu[] = {CBQ_QMI_REQUEST, 1, 0, CBM_VOICE_DIAL_CALL, 0, 24, 0,
                     0x01, 1, 0, 7, 0x10, 1, 0, 1, 0x60, 1, 0, 2,
                     0x11, 1, 0, 3, 0x61, 1, 0, 4, 0x14, 1, 0, 5};
    const uint8_t expected[] = {CBQ_QMI_REQUEST, 1, 0, CBM_VOICE_DIAL_CALL, 0, 16, 0,
                                0x01, 1, 0, 7, 0x10, 1, 0, 1, 0x11, 1, 0, 3, 0x14, 1, 0, 5};
    uint8_t out[sizeof sdu];
    assert(cbm_vendor_tlv(CBM_SVC_VOICE, CBM_VOICE_DIAL_CALL, 0x60));
    assert(cbm_vendor_tlv(CBM_SVC_VOICE, CBM_VOICE_DIAL_CALL, 0x61));
    assert(!cbm_vendor_tlv(CBM_SVC_VOICE, CBM_VOICE_END_CALL, 0x60));
    assert(!cbm_vendor_tlv(CBM_SVC_WMS, CBM_WMS_RAW_SEND, 0x61));
    assert(cbm_filter(CBM_SVC_VOICE, sdu, sizeof sdu, out, sizeof out) == sizeof expected);
    assert(memcmp(out, expected, sizeof expected) == 0);
    assert(cbm_filter(CBM_SVC_WMS, sdu, sizeof sdu, out, sizeof out) == sizeof sdu);
    assert(memcmp(out, sdu, sizeof sdu) == 0);
    sdu[3] = CBM_VOICE_END_CALL;
    assert(cbm_filter(CBM_SVC_VOICE, sdu, sizeof sdu, out, sizeof out) == sizeof sdu);
    assert(memcmp(out, sdu, sizeof sdu) == 0);
}

static void test_nas_select_5g_sa(void)
{
    const struct { int mode, previous, nr, last_nr, sent; } cases[] = {
        {0x5c, -1, 1, -1, 0}, {-1, -1, 1, -1, 0}, {0x1c, 0x5c, 1, -1, 1},
        {0x1c, 0x5c, 3, -1, 3}, {-1, 0x1c, 1, -1, 1}, {0x5c, 0x1c, -1, 3, 0},
        {0x5c, 0x1c, -1, 1, 0}, {0x5c, 0x1c, -1, 2, 0}, {0x5c, 0x1c, -1, -1, 0},
        {0x5c, 0x1c, -1, 0, -1}, {-1, 0x5c, -1, 3, -1}, {0x1c, 0x5c, -1, 3, -1},
        {0x5c, -1, 0, 3, 0}, {0x5c, -1, 2, 3, 2}, {0x5c, -1, 3, 3, 3},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        uint8_t sdu[24] = {CBQ_QMI_REQUEST, 1, 0, CBM_NAS_SET_SYS_SEL_PREF, 0};
        uint32_t n = CBQ_SDU_HDR;
        if (cases[i].nr >= 0)
            n += cbd_tlv_u32(sdu + n, sizeof sdu - n, CBM_NAS_TLV_NR_DISABLE_MODE, cases[i].nr);
        if (cases[i].mode >= 0) {
            const uint8_t mode[] = {(uint8_t)cases[i].mode, 0};
            n += cbd_tlv(sdu + n, sizeof sdu - n, CBM_NAS_TLV_MODE_PREF, mode, sizeof mode);
        }
        cbd_wr16(sdu + 5, n - CBQ_SDU_HDR);
        int32_t mode = -1, orig = -1, sent = -1;
        const int append = cases[i].nr < 0 && cases[i].sent == 0;
        if (append) {
            assert(cbm_nas_select_5g_sa(sdu, n, n + 6, cases[i].previous, cases[i].last_nr, &mode, &orig, &sent) == n);
            assert(orig == -1 && sent == -1 && cbd_rd16(sdu + 5) == n - CBQ_SDU_HDR);
        }
        const uint32_t size = cbm_nas_select_5g_sa(sdu, n, sizeof sdu, cases[i].previous, cases[i].last_nr,
                                                   &mode, &orig, &sent);
        assert(size == n + (append ? 7u : 0u) && cbd_rd16(sdu + 5) == size - CBQ_SDU_HDR);
        assert(mode == cases[i].mode && orig == (append ? -2 : cases[i].nr) && sent == cases[i].sent);
        uint32_t len = 0;
        const uint8_t *nr = cbd_find(sdu, size, CBM_NAS_TLV_NR_DISABLE_MODE, &len);
        if (sent < 0) assert(!nr);
        else assert(nr && len == 4 && cbd_rd32(nr) == (uint32_t)sent);
    }
}

static void test_nas_apple_enable_nr(void)
{
    uint8_t raw[] = {CBQ_QMI_REQUEST, 0x42, 0, CBM_NAS_SET_SYS_SEL_PREF, 0, 12, 0,
                     CBM_NAS_TLV_APPLE_ENABLE_NR, 1, 0, 0, 0xa6, 5, 0, 0, 0, 0, 0, 0};
    uint8_t out[24];
    const struct { uint8_t enable; int32_t previous, last_nr, mode, orig, sent; } cases[] = {
        {0, -1, -1, 0x1c, -3, -1},
        {1, 0x1c, 3, 0x5c, -2, 0},
        {0x80, 0x10, 3, 0x50, -2, 0},
        {1, 0x04, 1, 0x54, -2, 0},
        {0, 0x44, 0, 0x14, -3, -1},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        raw[10] = cases[i].enable;
        const int enable = cbm_nas_apple_enable_nr(raw, sizeof raw);
        assert(enable == (cases[i].enable != 0));
        const uint32_t n = cbm_filter(CBD_SVC_NAS, raw, sizeof raw, out, sizeof out);
        assert(n == CBQ_SDU_HDR && cbm_nas_apple_enable_nr(out, n) == -1);

        const uint8_t tlv_bytes = enable ? 16u : 9u;
        int32_t mode = -1, orig = -1, sent = -1;
        assert(cbm_nas_select_5g_sa_ex(out, n, n + tlv_bytes - 1u, cases[i].previous, cases[i].last_nr,
                                      enable, &mode, &orig, &sent) == 0);
        assert(mode == -1 && orig == -1 && sent == -1 && cbd_rd16(out + 5) == 0);
        assert(cbm_nas_select_5g_sa_ex(out, n, n + tlv_bytes, cases[i].previous, cases[i].last_nr,
                                      enable, &mode, &orig, &sent) == n + tlv_bytes);
        const uint8_t expected[] = {CBQ_QMI_REQUEST, 0x42, 0, CBM_NAS_SET_SYS_SEL_PREF, 0, tlv_bytes, 0,
            CBM_NAS_TLV_MODE_PREF, 2, 0, (uint8_t)cases[i].mode, 0,
            CBM_NAS_TLV_CHANGE_DURATION, 1, 0, 0,
            CBM_NAS_TLV_NR_DISABLE_MODE, 4, 0, 0, 0, 0, 0};
        assert(memcmp(out, expected, n + tlv_bytes) == 0);
        assert(mode == cases[i].mode && orig == cases[i].orig && sent == cases[i].sent);
    }

    assert(cbm_nas_apple_enable_nr(NULL, sizeof raw) == -1);
    assert(cbm_nas_apple_enable_nr(raw, CBQ_SDU_HDR - 1) == -1);
    assert(cbm_nas_apple_enable_nr(raw, sizeof raw - 1) == -1);
    assert(cbm_nas_apple_enable_nr(raw, sizeof raw + 1) == -1);
    raw[0] = CBQ_QMI_RESPONSE;
    assert(cbm_nas_apple_enable_nr(raw, sizeof raw) == -1);
    raw[0] = CBQ_QMI_REQUEST;
    raw[3] = CBM_NAS_GET_SYS_SEL_PREF;
    assert(cbm_nas_apple_enable_nr(raw, sizeof raw) == -1);
    raw[3] = CBM_NAS_SET_SYS_SEL_PREF;
    raw[12] = 6;
    assert(cbm_nas_apple_enable_nr(raw, sizeof raw) == -1);
    const uint8_t wrong_len[] = {CBQ_QMI_REQUEST, 1, 0, CBM_NAS_SET_SYS_SEL_PREF, 0, 5, 0,
                                 CBM_NAS_TLV_APPLE_ENABLE_NR, 2, 0, 0, 0};
    assert(cbm_nas_apple_enable_nr(wrong_len, sizeof wrong_len) == -1);

    uint8_t standard[] = {CBQ_QMI_REQUEST, 1, 0, CBM_NAS_SET_SYS_SEL_PREF, 0, 16, 0,
                          CBM_NAS_TLV_MODE_PREF, 2, 0, 0x44, 0x80,
                          CBM_NAS_TLV_NR_DISABLE_MODE, 4, 0, 3, 0, 0, 0,
                          CBM_NAS_TLV_CHANGE_DURATION, 1, 0, 1};
    int32_t mode = -1, orig = -1, sent = -1;
    assert(cbm_nas_select_5g_sa_ex(standard, sizeof standard, sizeof standard, 0x5c, 1,
                                  0, &mode, &orig, &sent) == sizeof standard);
    assert(mode == 0x8014 && orig == 3 && sent == 1);
    assert(cbd_rd16(standard + 10) == mode && cbd_rd32(standard + 15) == (uint32_t)sent && standard[22] == 0);
    assert(cbm_nas_select_5g_sa_ex(standard, sizeof standard, sizeof standard, 0x5c, 3,
                                  1, &mode, &orig, &sent) == sizeof standard);
    assert(mode == 0x8054 && orig == 1 && sent == 0);
    assert(cbd_rd16(standard + 10) == mode && cbd_rd32(standard + 15) == (uint32_t)sent && standard[22] == 0);

    // A full on-wire payload must reject the update even with extra buffer space.
    uint8_t full[CBQ_SDU_HDR + UINT16_MAX + 16u] = {0};
    const uint32_t size = cbd_request(full, 1, CBM_NAS_SET_SYS_SEL_PREF, UINT16_MAX);
    full[CBQ_SDU_HDR] = 0x18u;
    cbd_wr16(full + CBQ_SDU_HDR + 1u, UINT16_MAX - 3u);
    assert(cbd_sdu_ok(full, size));
    assert(cbm_nas_select_5g_sa_ex(full, size, sizeof full, -1, -1, 1, NULL, NULL, NULL) == 0);
    assert(cbd_rd16(full + 5) == UINT16_MAX && full[size] == 0);
}

static void test_wms_nas_sms(void)
{
    uint8_t sdu[20] = {CBQ_QMI_REQUEST, 1, 0, CBM_WMS_RAW_SEND, 0, 5, 0, 1, 2, 0, 0x31, 0x42};
    const uint32_t n = 12;
    int injected = -1;
    assert(cbm_wms_ensure_nas_sms(sdu, n, n + 3, &injected) == n && !injected && cbd_rd16(sdu + 5) == 5);
    assert(cbm_wms_ensure_nas_sms(sdu, n, sizeof sdu, &injected) == n + 4 && injected == 1);
    assert(cbd_rd16(sdu + 5) == 9 && sdu[n] == 0x13 && cbd_rd16(sdu + n + 1) == 1 && sdu[n + 3] == 0);
    for (uint8_t i = 0; i <= 1; ++i) {
        sdu[n + 3] = i;
        assert(cbm_wms_ensure_nas_sms(sdu, n + 4, sizeof sdu, &injected) == n + 4 && !injected && sdu[n + 3] == i);
    }
    cbd_wr16(sdu + 5, 5);
    assert(cbm_wms_ensure_nas_sms(sdu, n + 1, sizeof sdu, &injected) == n + 1 && !injected);
    assert(cbm_wms_ensure_nas_sms(sdu, n - 1, sizeof sdu, &injected) == n - 1 && !injected);
    sdu[3] = 0x21;
    assert(cbm_wms_ensure_nas_sms(sdu, n, sizeof sdu, &injected) == n && !injected && cbd_rd16(sdu + 5) == 5);
    assert(cbm_wms_ensure_nas_sms(NULL, 99, sizeof sdu, &injected) == 99 && !injected);
}

int main(void)
{
    test_control();
    test_service_policy();
    test_vendor_filter();
    test_nas_config_filter();
    test_nas_enable_5g_sa();
    test_nas_select_5g_sa();
    test_nas_apple_enable_nr();
    test_voice_dial_filter();
    test_wms_nas_sms();
    test_nas_patch_ims_pref();
    test_nas_synth_ims_pref();
    test_activation();
    test_uim_cards();
    test_uim_card_layout();
    test_uim_mapping();
    test_qmi_top();
    test_client_capacity();
    test_nas_pool();
    test_nas_ind_reg();
    test_nas_pool_transactions();
    puts("coachz Mav25 baseband models passed");
    return 0;
}
