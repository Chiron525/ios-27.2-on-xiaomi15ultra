// SPDX-License-Identifier: BSD-2-Clause
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

#include "QcomBaseband.h"

#include "coachz_bb_channels.h"
#include "coachz_bb_esim.h"
#include "coachz_bb_mav25.h"
#include "coachz_bb_nas_pool.h"
#include "coachz_bb_qmi_top.h"
#include "coachz_bb_pdp.h"

static cbq_bridge bb_qmux;
static cbn_state bb_nas;
static cbp_client bb_pdp_clients[CBQ_MAX_CLIENTS];
static uint32_t bb_pdp_owners[CBQ_MAX_CLIENTS];
static cbe bb_esim;
static cbd_setup bb_data;
static cbm_uim_cards bb_cards;
static uint8_t bb_out[512], bb_filtered[512], bb_fix[512], bb_wda_reply[512];
static uint32_t bb_wda_reply_size;
static int bb_uim_slot = -1;
static int *bb_lock = &bb_uim_slot;
static unsigned bb_nas_bind_requests, bb_nas_bind_replies, bb_uim_map_events, bb_uim_prov_replies;
static uint8_t bb_uim_map_seen, bb_provision_slot[CBM_SIM_SLOTS];
static coachz_baseband_stats bb_stats;
static bool bb_initialized;
static bool lock_held;
static struct { uint32_t sent_at; uint16_t txn; uint8_t cid, channel, pending; } bb_profiles[CBQ_MAX_CLIENTS];

static void IOLockLock(int *) { assert(!lock_held); lock_held = true; }
static void IOLockUnlock(int *) { assert(lock_held); lock_held = false; }
static std::string nas_rat_log;
static unsigned nas_rat_log_lines;
static void kprintf(const char *fmt, ...)
{
    if (strstr(fmt, "XGPU XBB NAS33 ") != fmt) return;
    assert(lock_held);
    char line[160];
    va_list args;
    va_start(args, fmt);
    const int len = vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    assert(len > 0 && static_cast<size_t>(len) < sizeof line);
    nas_rat_log.append(line, len);
    ++nas_rat_log_lines;
}
static void bb_trace(const char *, unsigned, unsigned, unsigned, const uint8_t *, uint32_t) {}
int coachz_baseband_enabled() { return 1; }
static void bb_init() { assert(bb_initialized && bb_lock); }
constexpr uint32_t BB_TX = 4;
static struct { uint32_t local_port, len; uint8_t *data; } bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count;
static void IOFreeData(void *, size_t) { assert(lock_held); }
static void bb_data_reset() { assert(lock_held); }
static void bb_clear_sim_state() { assert(lock_held); }
static void bb_data_step() {}
static void bb_provision_step() {}
static uint32_t bb_now_ms() { return 0; }

static bool tx_accept = true;
static uint8_t tx_bytes[512];
static uint32_t tx_port, tx_len, local_error;
static unsigned activation_frames, ims_frames;
static uint8_t ims_voice_mask;
static uint16_t ims_txn;
static uint8_t host_nas_sdu[sizeof bb_out];
static uint32_t host_nas_len;

static bool bb_queue_tx(uint32_t port, uint32_t, uint32_t, const uint8_t *sdu, uint32_t len)
{
    assert(len <= sizeof tx_bytes);
    tx_port = port;
    tx_len = len;
    memcpy(tx_bytes, sdu, len);
    return tx_accept;
}

struct HostWdsFrame {
    uint32_t channel, len;
    uint8_t bytes[CBP_DAD_FRAME_SIZE];
};
static HostWdsFrame host_wds_frames[8];
static unsigned host_wds_count;
static bool capture_wds, host_wds_accept = true;

static bool bb_push(uint32_t channel, const uint8_t *frame, uint32_t len)
{
    if (len < CBQ_HDR + CBQ_SDU_HDR) return true;
    if (capture_wds && frame[4] == CBD_SVC_WDS) {
        assert(lock_held);
        if (!host_wds_accept) return false;
        assert(host_wds_count < sizeof host_wds_frames / sizeof host_wds_frames[0]);
        auto &entry = host_wds_frames[host_wds_count++];
        assert(len <= sizeof entry.bytes);
        entry.channel = channel;
        entry.len = len;
        memcpy(entry.bytes, frame, len);
    }
    const uint8_t *sdu = frame + CBQ_HDR;
    if (sdu[0] == CBQ_QMI_RESPONSE) local_error = cbd_error(sdu, len - CBQ_HDR);
    const uint16_t msg = cbd_rd16(sdu + 3);
    if (frame[4] == CBD_SVC_NAS) {
        host_nas_len = len - CBQ_HDR;
        assert(host_nas_len <= sizeof host_nas_sdu);
        memcpy(host_nas_sdu, sdu, host_nas_len);
    }
    if (frame[4] == CBD_SVC_NAS && (msg == CBM_NAS_GET_IMS_PREF || msg == CBM_NAS_IMS_PREF_IND)) {
        uint32_t tlv_len = 0;
        const auto *v = cbd_find(sdu, len - CBQ_HDR, msg == CBM_NAS_GET_IMS_PREF ? 0x10 : 0x01, &tlv_len);
        if (v && tlv_len == 9u) {
            ++ims_frames;
            ims_voice_mask = v[1];
            ims_txn = cbd_rd16(sdu + 1);
        }
    }
    if (frame[4] == CBD_SVC_BSP && cbd_rd16(sdu + 3) == CBD_BSP_ACTIVATION_REGISTER)
        activation_frames++;
    return true;
}

static bool bb_to_modem(const cbq_result &route, const uint8_t *sdu)
{
    assert(route.service == CBD_SVC_WDS || route.service == CBM_SVC_VOICE || route.service == CBM_SVC_WMS);
    return bb_queue_tx(route.local_port, route.node, route.port, sdu, route.len);
}

using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnUnsupported = 2;

struct IOExternalMethodArguments {
    const uint64_t *scalarInput;
    uint64_t *scalarOutput;
    uint32_t scalarInputCount, scalarOutputCount;
    const void *structureInput;
    size_t structureInputSize;
    void *structureOutput;
    size_t structureOutputSize, structureOutputDescriptorSize;
};

static IOReturn bb_appender_status(IOExternalMethodArguments *args, bool enabled)
{
    assert(!lock_held);
    if (args->structureOutputSize) static_cast<uint8_t *>(args->structureOutput)[0] = enabled;
    return kIOReturnSuccess;
}

static IOReturn bb_pdp_block(uint32_t, bool)
{
    assert(!lock_held);
    return kIOReturnSuccess;
}

using IOLock = int;
using errno_t = int;
using mbuf_t = void *;
struct TestIfnet { void *softc; uint32_t mtu, flags; };
using ifnet_t = TestIfnet *;
struct ifreq {
    int ifr_mtu, ifr_intval;
    struct { uint32_t ifdm_current, ifdm_min, ifdm_max; } ifr_devmtu;
};
enum : unsigned long {
    SIOCGIFDEVMTU, SIOCSIFMTU, SIOCSIFADDR, SIOCSIFFLAGS, SIOCSIFDSTADDR, SIOCADDMULTI, SIOCDELMULTI,
};
#define SIOCSIFCONGESTEDLINK 226ul
#define SIOCGIFCONGESTEDLINK 227ul
constexpr uint32_t IFF_UP = 0x1, IFF_RUNNING = 0x40, IFF_MULTICAST = 0x8000;
static uint32_t ifnet_mtu(ifnet_t ifp) { return ifp->mtu; }
static void *ifnet_softc(ifnet_t ifp) { return ifp->softc; }
static errno_t ifnet_set_mtu(ifnet_t ifp, uint32_t mtu) { ifp->mtu = mtu; return 0; }
static errno_t ifnet_set_flags(ifnet_t ifp, uint32_t flags, uint32_t mask)
{
    ifp->flags = (ifp->flags & ~mask) | (flags & mask);
    return 0;
}

#include "mav25_production.inc"

struct Sdu {
    uint8_t bytes[128] = {};
    uint32_t len;
    Sdu(uint8_t type, uint16_t message, uint16_t txn = 1, unsigned error = 0)
        : len(cbd_request(bytes, txn, message, type == CBQ_QMI_RESPONSE ? cbq_tlv_result(bytes + CBQ_SDU_HDR, error) : 0))
    {
        bytes[0] = type;
    }

    void add(uint8_t type, std::initializer_list<uint8_t> value)
    {
        const auto size = cbd_tlv(bytes + len, sizeof bytes - len, type, value.begin(), value.size());
        assert(size);
        len += size;
        cbd_wr16(bytes + 5, len - CBQ_SDU_HDR);
    }
};

static cbq_result host_client(uint8_t service, uint8_t channel, bool bound = false)
{
    const int slot = cbq_client_alloc(&bb_qmux, channel, service);
    assert(slot >= 0);
    if (bound) bb_nas.client[slot] = {1, 1};
    return { CBQ_TO_MODEM, 0, 3, 0x141, CBQ_PORT_BASE + unsigned(slot), channel, service, bb_qmux.client[slot].cid };
}

static void send(cbq_result route, const Sdu &sdu)
{
    route.len = sdu.len;
    IOLockLock(bb_lock);
    bb_mav25_request(route.channel, route, sdu.bytes);
    IOLockUnlock(bb_lock);
}

static void receive(uint32_t port, const Sdu &sdu)
{
    assert(coachz_baseband_qrtr(port, 3, 0x141, sdu.bytes, sdu.len));
}

static void expect_log(const char *expected, bb_diag_buffer &log = bb_diag_log)
{
    assert(strcmp(log.text, expected) == 0 && log.used == strlen(expected));
    log.used = 0;
    log.text[0] = '\0';
}

static unsigned forwarded_flag(unsigned tag)
{
    uint32_t len = 0;
    const uint8_t *v = cbd_find(tx_bytes, tx_len, tag, &len);
    assert(v && len == 1);
    return v[0];
}

static void test_nas_tx()
{
    const auto sub0 = host_client(CBD_SVC_NAS, 0);
    const auto other = host_client(CBD_SVC_NAS, 1);
    const auto sub1 = host_client(CBD_SVC_NAS, 1, true);
    bb_nas_config_requests[0] = 4;

    Sdu enable(CBQ_QMI_REQUEST, CBN_IND_REGISTER);
    enable.add(0x12, {1});
    enable.add(0x18, {1});
    send(sub0, enable);
    assert(forwarded_flag(0x12) == 1 && forwarded_flag(0x18) == 1);
    assert(tx_port == CBQ_NAS_POOL_PORT(0));

    Sdu disable(CBQ_QMI_REQUEST, CBN_IND_REGISTER);
    disable.add(0x12, {0});
    disable.add(0x18, {0});
    send(sub1, disable);
    assert(forwarded_flag(0x12) == 0 && forwarded_flag(0x18) == 0);
    assert(tx_port == CBQ_NAS_POOL_PORT(1));

    const auto before_failure = bb_nas.pool[0];
    Sdu dropped(CBQ_QMI_REQUEST, CBN_IND_REGISTER);
    dropped.add(0x18, {0});
    dropped.add(0x19, {1});
    tx_accept = false;
    send(other, dropped);
    assert(local_error == CBE_ERR_DEVICE_IN_USE && forwarded_flag(0x18) == 1);
    assert(bb_nas.pool[0].count == before_failure.count && bb_nas.pool[0].next_txn == before_failure.next_txn);
    assert(memcmp(bb_nas.pool[0].ind_reg_mask, before_failure.ind_reg_mask, sizeof before_failure.ind_reg_mask) == 0);
    expect_log("");

    tx_accept = true;
    send(sub1, enable);
    send(sub1, disable);
    assert(tx_port == CBQ_NAS_POOL_PORT(1) && forwarded_flag(0x12) == 1 && forwarded_flag(0x18) == 1);

    disable.add(0x19, {0});
    disable.add(0xa5, {0xa1, 0xb2, 0xc3, 0xd4});
    for (unsigned i = 0; i < 6; i++) {
        send(other, disable);
        assert(tx_port == CBQ_NAS_POOL_PORT(0));
        assert(forwarded_flag(0x12) == 1 && forwarded_flag(0x18) == 1 && forwarded_flag(0x19) == 0);
        uint32_t len = 0;
        assert(!cbd_find(tx_bytes, tx_len, 0xa5, &len));
    }
    assert(bb_nas_merge_events == 4);
    expect_log("NAS3 merge s=1 n=2; NAS3 merge s=0 n=2; NAS3 merge s=0 n=2; NAS3 merge s=0 n=2");

    Sdu bind(CBQ_QMI_REQUEST, CBN_BIND_SUBSCRIPTION);
    bind.add(0x01, {1});
    bb_nas_bind_requests = 8;
    tx_accept = false;
    send(sub0, bind);
    assert(bb_nas.client[sub0.local_port - CBQ_PORT_BASE].sub == 0);
    assert(bb_nas.pool[0].ind_reg_mask[0] == before_failure.ind_reg_mask[0]);

    tx_accept = true;
    send(sub0, bind);
    assert(bb_nas.client[sub0.local_port - CBQ_PORT_BASE].sub == 1);
    assert(bb_nas.pool[0].ind_reg_mask[0] == before_failure.ind_reg_mask[0]);
    bb_nas.pool[1].bound_state = CBN_BOUND;
    send(other, bind);
    assert(bb_nas.client[other.local_port - CBQ_PORT_BASE].sub == 1);
    assert(bb_nas.pool[0].ind_reg_mask[0] == 0 && bb_nas.pool[1].ind_reg_mask[0] == before_failure.ind_reg_mask[0]);
    expect_log("");
}

static void test_nas_rx()
{
    Sdu stray(CBQ_QMI_RESPONSE, 0x0051u);
    receive(CBQ_NAS_POOL_PORT(0), stray);
    Sdu signal(CBQ_QMI_INDICATION, 0x0051u);
    signal.add(0x10, {0xa1, 0xb2, 0xc3, 0xd4});
    for (unsigned i = 0; i < 6; i++) receive(CBQ_NAS_POOL_PORT(i % 2), signal);
    assert(bb_nas_sig_events == 2);
    expect_log("NAS51 i s=0; NAS51 i s=1");

    for (const auto type : {CBQ_QMI_RESPONSE, CBQ_QMI_INDICATION}) {
        for (const auto msg : {0x0024u, type == CBQ_QMI_RESPONSE ? 0x004du : 0x004eu}) {
            Sdu status(type, msg);
            if (msg == 0x0024u) status.add(0x01, {1, 0, 0, 0, 0});
            else status.add(0x14, {1, 0, 0});
            for (unsigned i = 0; i < 6; i++) receive(CBQ_NAS_POOL_PORT(i % 2), status);
            char expected[192];
            const char *label = type == CBQ_QMI_RESPONSE ? "r" : "i";
            snprintf(expected, sizeof expected, "NAS%x %s s=0 e=0 st=1; NAS%x %s s=1 e=0 st=1; "
                     "NAS%x %s s=0 e=0 st=1; NAS%x %s s=1 e=0 st=1", msg, label, msg, label, msg, label, msg, label);
            expect_log(expected);
        }
    }
    for (unsigned seen : bb_nas_status_events) assert(seen == 4);
}

static void test_activation()
{
    const auto uim = host_client(CBD_SVC_UIM, 0);
    const auto bsp = host_client(CBD_SVC_BSP, 1);
    bb_act_known = 1;
    bb_act_cid = bsp.cid;
    bb_act_channel = CBH_QMUX2;
    bb_cards.present_mask = 3;
    for (unsigned i = 0; i < 6; i++) {
        const bool iccid = i == 0 || i == 2 || i >= 4;
        const uint8_t slot = i < 2 ? 0 : 1;
        bb_sim_reads[0] = { 1, uim.channel, uim.cid, slot, uint16_t(i + 1),
                            uint16_t(iccid ? CBD_EF_ICCID : CBD_EF_IMSI) };
        Sdu reply(CBQ_QMI_RESPONSE, CBD_UIM_READ_TRANSPARENT, uint16_t(i + 1));
        if (iccid) reply.add(0x11, {10, 0, 0x21, 0x43, 0x65, 0x87, 0x09, 0x21, 0x43, 0x65, 0x87,
                                   uint8_t(i < 5 ? 0x09 : 0x10)});
        else reply.add(0x11, {5, 0, 4, 0x11, 0x32, 0x54, 0x76});
        receive(uim.local_port, reply);
        // Iteration 4 repeats the same read. Iteration 5 changes the data after the log quota.
        assert(activation_frames == (i < 4 ? i + 1 : i));
    }
    assert(bb_act_events == 4);
    expect_log("ACT s1=1/0 s2=0/0; ACT s1=1/1 s2=0/0; ACT s1=1/1 s2=1/0; ACT s1=1/1 s2=1/1");
}

static void test_dsd()
{
    const auto host = host_client(CBM_SVC_DSD, 0);
    const auto internal = host_client(CBM_SVC_DSD, CBQ_INTERNAL);
    Sdu get(CBQ_QMI_RESPONSE, 0x004fu);
    get.add(0x10, {3, 0, 0, 0});
    receive(internal.local_port, get);
    receive(host.local_port, Sdu(CBQ_QMI_REQUEST, 0x0050u));
    receive(host.local_port, Sdu(CBQ_QMI_RESPONSE, 0x0050u));
    receive(host.local_port, Sdu(CBQ_QMI_INDICATION, 0x004eu));
    expect_log("");

    Sdu change(CBQ_QMI_RESPONSE, 0x004eu, 1, 0x5f);
    change.add(0x10, {2});
    Sdu fallback(CBQ_QMI_INDICATION, 0x0050u);
    fallback.add(0x01, {1});
    Sdu primary(CBQ_QMI_INDICATION, 0x0050u);
    primary.add(0x01, {1});
    primary.add(0x10, {2});
    for (const auto *sdu : {&get, &change, &fallback, &primary, &get})
        receive(host.local_port, *sdu);
    assert(bb_dsd_events == 4);
    expect_log("DSD4f r dds=3 e=0; DSD4e r dds=-1 e=5f; DSD50 i dds=1 e=0; DSD50 i dds=2 e=0");

    bb_dsd_events = 0;
    Sdu outside(CBQ_QMI_RESPONSE, 0x004fu);
    outside.add(0x10, {0xa1, 0xb2, 0xc3, 0xd4});
    Sdu wrong_width(CBQ_QMI_INDICATION, 0x0050u);
    wrong_width.add(0x10, {2, 0});
    wrong_width.add(0x01, {1});
    Sdu wrong_tag(CBQ_QMI_RESPONSE, 0x004fu);
    wrong_tag.add(0x01, {1});
    Sdu fallback_le(CBQ_QMI_INDICATION, 0x0050u);
    fallback_le.add(0x01, {0, 0, 0, 0});
    for (const auto *sdu : {&outside, &wrong_width, &wrong_tag, &fallback_le})
        receive(host.local_port, *sdu);
    expect_log("DSD4f r dds=-1 e=0; DSD50 i dds=-1 e=0; DSD4f r dds=-1 e=0; DSD50 i dds=0 e=0");
}

static void test_wds()
{
    const auto host = host_client(CBD_SVC_WDS, 0);
    const auto internal = host_client(CBD_SVC_WDS, CBQ_INTERNAL);
    for (unsigned i = 0; i < 16; i++) {
        send(host, Sdu(CBQ_QMI_REQUEST, 0x00af));
        receive(host.local_port, Sdu(CBQ_QMI_RESPONSE, 0x00af, 1, 0x5f));
    }
    send(internal, Sdu(CBQ_QMI_REQUEST, CBP_START));
    receive(host.local_port, Sdu(CBQ_QMI_INDICATION, CBP_START));
    assert(!bb_wds_diag_reqs && !bb_wds_diag_resps && !bb_wds_call_reqs && !bb_wds_call_resps);
    expect_log("");
    expect_log("", bb_wds_call_log);

    Sdu start(CBQ_QMI_REQUEST, CBP_START);
    start.add(0x14, {0xa1, 0xb2, 0xc3, 0xd4});
    start.add(0x90, {0xa1, 0xb2, 0xc3});
    send(host, start);
    Sdu start_reply(CBQ_QMI_RESPONSE, CBP_START, 1, 0x5f);
    start_reply.add(0x1f, {0xa1, 0xb2, 0xc3, 0xd4});
    receive(host.local_port, start_reply);
    expect_log("WDS20 req r=[14:4,90:3] f=[14:4]; WDS20 r e=5f", bb_wds_call_log);

    Sdu reset_profile(CBQ_QMI_REQUEST, CBM_WDS_RESET_MODIFY_PROFILE);
    reset_profile.add(0x01, {0xa1, 0xb2});
    reset_profile.add(0x14, {0xc3, 0xd4});
    tx_accept = false;
    send(host, reset_profile);
    assert(cbd_rd16(tx_bytes + 3) == CBM_WDS_MODIFY_PROFILE);
    assert(local_error == CBE_ERR_DEVICE_IN_USE);
    tx_accept = true;
    expect_log("WDSc7 req r=[01:2,14:2] f=[01:2,14:2]; WDSc7 l e=17");

    Sdu vendor(CBQ_QMI_REQUEST, CBD_VENDOR_REPORTING);
    vendor.add(0xaf, {0xa1});
    send(host, vendor);
    assert(local_error == 0);
    Sdu malformed(CBQ_QMI_REQUEST, 0x21);
    malformed.add(0x14, {0xa1, 0xb2});
    cbd_wr16(malformed.bytes + CBQ_SDU_HDR + 1, 0xffff);
    send(host, malformed);
    assert(local_error == CBQ_ERR_MALFORMED_MESSAGE);
    expect_log("WDS555b req r=[af:1] f=[]; WDS555b l e=0");
    expect_log("WDS21 req r=[] f=[]; WDS21 l e=1", bb_wds_call_log);

    bb_wds_diag_reqs = bb_wds_diag_resps = 0;
    bb_wds_call_reqs = bb_wds_call_resps = 0;

    std::string expected;
    for (unsigned i = 0; i < 16; i++) {
        const auto msg = static_cast<uint16_t>(i % 2 ? 0x00a2 : 0x004d);
        send(host, Sdu(CBQ_QMI_REQUEST, msg));
        receive(host.local_port, Sdu(CBQ_QMI_RESPONSE, msg));
        if (i < 12) {
            char tokens[64];
            snprintf(tokens, sizeof tokens, "%sWDS%x req r=[] f=[]; WDS%x r e=0",
                     i ? "; " : "", unsigned(msg), unsigned(msg));
            expected += tokens;
        }
    }
    assert(bb_wds_diag_reqs == 12 && bb_wds_diag_resps == 12);
    expect_log(expected.c_str());
    assert(!bb_wds_call_reqs && !bb_wds_call_resps);

    const std::string full_generic(BB_DIAG_LOG_CAPACITY - 1u, 'x');
    IOLockLock(bb_lock);
    bb_diag_log.append("%s", full_generic.c_str());
    IOLockUnlock(bb_lock);

    // Exhaust the generic quota and bytes before exercising all four lifecycle messages.
    constexpr unsigned messages[] = {CBP_START, CBP_STOP, CBP_STATUS, CBP_SETTINGS};
    const std::string tags = "10:1,11:1,12:1,13:1";
    expected.clear();
    for (unsigned i = 0; i < 12; i++) {
        const auto msg = messages[i % 4];
        Sdu request(CBQ_QMI_REQUEST, msg);
        for (unsigned tag = 0x10; tag < 0x16; tag++) request.add(tag, {0});
        send(host, request);
        receive(host.local_port, Sdu(CBQ_QMI_RESPONSE, msg, 1, 0xffff));
        if (i < BB_WDS_CALL_DIAG_LIMIT) {
            char tokens[96];
            snprintf(tokens, sizeof tokens, "%sWDS%x req r=[%s] f=[%s]; WDS%x r e=ffff",
                     i ? "; " : "", msg, tags.c_str(), tags.c_str(), msg);
            expected += tokens;
        }
    }
    assert(bb_wds_call_reqs == 8 && bb_wds_call_resps == 8);
    const std::string prefix = "DIAG: " + full_generic + "; " + expected +
        " vd=0/ffff ve=0 vi=0/-1/-1 wms=0/0/0/ffff/-1\nAPP:";
    char out[COACHZ_BB_QMI_LOG_CAPACITY];
    coachz_baseband_get_qmi_log(out, sizeof out);
    assert(std::string(out).compare(0, prefix.size(), prefix) == 0);
    expect_log(expected.c_str(), bb_wds_call_log);
    expect_log(full_generic.c_str());
}

static std::string read_qmi()
{
    char out[COACHZ_BB_QMI_LOG_CAPACITY];
    const size_t size = coachz_baseband_get_qmi_log(out, sizeof out);
    assert(!lock_held && size == strlen(out));
    return std::string(out, size);
}

static const std::string voice_wms_default = " vd=0/ffff ve=0 vi=0/-1/-1 wms=0/0/0/ffff/-1";

static const std::string radio_default =
    "RAD: s0(4e=0 4d=0 lte=-1/-1/-1/-1/-1/-1/-1 nr=-1/-1/-1/-1/-1/-1/-1 dc=-1/-1 33=0/0/-1 d=-1 m=-1 e=-1 n=-1 dur=-1 d=[] t=[] q=[] nd=-1/-1/-1 m33=-1 m34=-1 ims=0) "
    "s1(4e=0 4d=0 lte=-1/-1/-1/-1/-1/-1/-1 nr=-1/-1/-1/-1/-1/-1/-1 dc=-1/-1 33=0/0/-1 d=-1 m=-1 e=-1 n=-1 dur=-1 d=[] t=[] q=[] nd=-1/-1/-1 m33=-1 m34=-1 ims=0) a5=0[] vd=0/ffff ve=0 vi=0/-1/-1 wms=0/0/0/ffff/-1 dad=0\n";

static std::string radio_line()
{
    const auto log = read_qmi();
    const auto start = log.find("\nRAD: ");
    assert(start != std::string::npos);
    assert(log.rfind("\nAPP: ", start) != std::string::npos);
    return log.substr(start + 1, log.find('\n', start + 1) - start);
}

static void test_radio()
{
    IOLockLock(bb_lock);
    bb_nas_reset();
    IOLockUnlock(bb_lock);
    assert(radio_line() == radio_default);

    const auto s0 = host_client(CBD_SVC_NAS, 0);
    const auto s1 = host_client(CBD_SVC_NAS, 1, true);
    const auto wds = host_client(CBD_SVC_WDS, 1);
    bb_nas_config_requests[1] = bb_nas_config_replies[1] = 4;
    const auto p0 = CBQ_NAS_POOL_PORT(0), p1 = CBQ_NAS_POOL_PORT(1);

    Sdu local(CBQ_QMI_REQUEST, 0x0033u);
    local.add(0xa5, {'p', 'r', 'i', 'v'});
    send(s0, local);
    send(s1, local);

    Sdu req(CBQ_QMI_REQUEST, 0x0033u);
    req.add(0x10, {1});
    req.add(0x11, {0x1f, 0x94});
    req.add(0x16, {0, 'X', 'M', 'C', 'C', 'M', 'N', 'C'});
    req.add(0x17, {1});
    req.add(0x18, {2, 1, 0, 0});
    req.add(0xa8, {'V', 'E', 'N', 'D', 'O', 'R'});
    tx_accept = false;
    send(s1, req);
    tx_accept = true;
    const auto after_local_and_failed = radio_line();
    assert(after_local_and_failed.find("33=0/1/-1 d=-1 m=-1 e=-1 n=-1 dur=-1 d=[] t=[] q=[]") != std::string::npos);
    send(s1, req);
    uint32_t vendor_len = 0;
    assert(!cbd_find(tx_bytes, tx_len, 0xa8u, &vendor_len));
    const auto txn = cbd_rd16(tx_bytes + 1);
    receive(p1, Sdu(CBQ_QMI_RESPONSE, 0x0033u, txn, 0x5f));
    assert(radio_line().find("33=1/1/95 d=258 m=941f e=1 n=0 dur=1 d=[258] t=[] q=[10:1,11:2,16:8,17:1,18:4]")
           != std::string::npos);

    Sdu ind(CBQ_QMI_INDICATION, 0x004eu);
    ind.add(0x14, {2, 3, 1});
    ind.add(0x18, {1, 9, 1, 9, 1, 9, 1, 9}); // WCDMA, independent of LTE.
    ind.add(0x19, {1, 3, 1, 2, 1, 4, 1, 0, 'O', 'P', 'A', 'Q', 'U', 'E'});
    ind.add(0x4c, {4, 2, 0});
    ind.add(0x4d, {1, 2, 1, 3, 1, 1, 1, 1, 'O', 'P', 'A', 'Q', 'U', 'E'});
    ind.add(0x50, {1, 'Z'});
    ind.add(0x51, {0});
    for (unsigned i = 0; i < 6; i++) receive(p1, ind);
    assert(radio_line().find("t=[14:3,18:8,19:14,4c:3,4d:14,50:2,51:1]") != std::string::npos);

    Sdu rsp(CBQ_QMI_RESPONSE, 0x004du);
    rsp.add(0x14, {1, 2, 0});
    rsp.add(0x19, {1, 2, 0, 99, 1, 2, 1, 1});
    rsp.add(0x4a, {3, 1, 1});
    rsp.add(0x4b, {1, 1, 1, 2});
    rsp.add(0x4e, {0});
    rsp.add(0x4f, {1});
    receive(p0, rsp);

    Sdu failed(CBQ_QMI_RESPONSE, 0x004du, 1, 0x5f);
    failed.add(0x14, {99, 99, 'Z'});
    const auto before_failed = radio_line();
    receive(p1, failed);
    Sdu malformed = ind;
    cbd_wr16(malformed.bytes + CBQ_SDU_HDR + 1, UINT16_MAX);
    receive(p1, malformed);
    assert(radio_line() == before_failed);

    Sdu partial(CBQ_QMI_INDICATION, 0x004eu);
    partial.add(0x14, {99, 99});
    partial.add(0x18, {1, 9, 1, 9, 1, 9, 1, 9});
    partial.add(0x19, {0, 99});
    partial.add(0x4d, {0, 99, 0, 99, 0, 99, 0});
    partial.add(0x4e, {99}); // Response tag has a different meaning on the indication.
    partial.add(0x51, {});
    receive(p1, partial);

    Sdu wds_ind(CBQ_QMI_INDICATION, 0x00a5u);
    wds_ind.add(0x10, {'T', 'E', 'S', 'T'});
    wds_ind.add(0x11, {'Z'});
    for (unsigned i = 0; i < 7; i++) receive(wds.local_port, wds_ind);
    receive(wds.local_port, Sdu(CBQ_QMI_RESPONSE, 0x00a5u));
    assert(radio_line() ==
        "RAD: s0(4e=0 4d=1 lte=1/2/0/2/-1/2/1 nr=3/1/1/1/2/-1/-1 dc=0/1"
        " 33=0/1/-1 d=-1 m=-1 e=-1 n=-1 dur=-1 d=[] t=[02:4,14:3,19:8,4a:3,4b:4,4e:1,4f:1] q=[] nd=-1/-1/-1 m33=-1 m34=-1 ims=0) "
        "s1(4e=7 4d=0 lte=2/3/1/3/2/4/0 nr=4/2/0/2/-1/1/1 dc=1/0"
        " 33=1/1/95 d=258 m=941f e=1 n=0 dur=1 d=[258] t=[14:2,18:8,19:2,4d:7,4e:1,51:0]"
        " q=[10:1,11:2,16:8,17:1,18:4] nd=-1/-1/-1 m33=941f m34=-1 ims=0) a5=7[10:4,11:1] vd=0/ffff ve=0 vi=0/-1/-1 wms=0/0/0/ffff/-1 dad=0\n");

    Sdu many_info_tags(CBQ_QMI_INDICATION, 0x004eu);
    for (uint8_t tag : {0x21, 0x26, 0x2a, 0x2b, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35})
        many_info_tags.add(tag, {'Z'});
    receive(p1, many_info_tags);
    assert(radio_line().find("t=[21:1,26:1,2a:1,2b:1,30:1,31:1,32:1,33:1,34:1]") != std::string::npos);

    // The modem route permits padding and can pass malformed TLVs to the observer.
    Sdu bad = wds_ind;
    cbd_wr16(bad.bytes + CBQ_SDU_HDR + 1, 100);
    receive(wds.local_port, bad);
    assert(radio_line().find("a5=8[]") != std::string::npos);
    wds_ind.bytes[wds_ind.len++] = 0xfe;
    receive(wds.local_port, wds_ind);
    assert(radio_line().find("a5=9[10:4,11:1]") != std::string::npos);

    Sdu many_tags(CBQ_QMI_INDICATION, 0x00a5u);
    for (uint8_t tag = 0x10; tag < 0x18; ++tag) many_tags.add(tag, {});
    receive(wds.local_port, many_tags);
    assert(radio_line().find("a5=10[10:0,11:0,12:0,13:0,14:0,15:0]") != std::string::npos);

    Sdu short_req(CBQ_QMI_REQUEST, 0x0033u);
    short_req.add(0x10, {1, 2});
    short_req.add(0x11, {1});
    short_req.add(0x16, {});
    short_req.add(0x17, {1, 2});
    short_req.add(0x18, {2, 1, 0});
    send(s1, short_req);
    receive(p1, Sdu(CBQ_QMI_RESPONSE, 0x0033u, cbd_rd16(tx_bytes + 1)));
    assert(radio_line().find("33=2/1/0 d=258 m=941f e=1 n=0 dur=1 d=[258]") != std::string::npos);

    Sdu manual(CBQ_QMI_REQUEST, 0x0033u);
    manual.add(0x16, {1, 'X', 'M', 'C', 'C', 'M', 'N', 'C'});
    send(s1, manual);
    assert(radio_line().find("33=3/1/0 d=258 m=941f e=1 n=1 dur=1 d=[258]") != std::string::npos);

    Sdu duration(CBQ_QMI_REQUEST, 0x0033u);
    duration.add(0x17, {0});
    send(s1, duration);
    assert(radio_line().find("33=4/1/0 d=258 m=941f e=1 n=1 dur=0 d=[258]") != std::string::npos);

    for (uint8_t domain : {5, 2, 3, 4, 0, 1, 6}) {
        Sdu domain_req(CBQ_QMI_REQUEST, 0x0033u);
        domain_req.add(0x18, {domain, 0, 0, 0});
        send(s1, domain_req);
        if (domain == 5) send(s0, domain_req);
    }
    Sdu many_req_tags(CBQ_QMI_REQUEST, 0x0033u);
    for (uint8_t tag = 0x20; tag < 0x28; ++tag) many_req_tags.add(tag, {});
    send(s1, many_req_tags);
    const auto with_history = radio_line();
    assert(with_history.find("33=1/1/-1 d=5 m=-1 e=-1 n=-1 dur=-1 d=[5]") != std::string::npos);
    assert(with_history.find("33=12/1/0 d=6 m=941f e=1 n=1 dur=0 d=[258,5,2,3,4,0]") != std::string::npos);
    assert(with_history.find("q=[20:0,21:0,22:0,23:0,24:0,25:0]") != std::string::npos);
    send(s1, local);
    assert(radio_line().find("33=12/2/0 d=6 m=941f e=1 n=1 dur=0 d=[258,5,2,3,4,0]") != std::string::npos);
    assert(radio_line().find("q=[20:0,21:0,22:0,23:0,24:0,25:0]") != std::string::npos);
    const auto log = read_qmi();
    for (const char *payload : {"XMCCMNC", "584d43434d4e43", "19800", "17219", "20045", "OPAQUE", "VENDOR", "TEST"})
        assert(log.find(payload) == std::string::npos);

    IOLockLock(bb_lock);
    auto &r = bb_radio.sub[1];
    r.nas4d_cnt = r.nas4e_cnt = r.n33_tx = r.n33_loc = bb_radio.wds_a5_cnt = UINT32_MAX;
    IOLockUnlock(bb_lock);
    receive(p1, ind);
    receive(p1, rsp);
    send(s1, local);
    send(s1, req);
    receive(wds.local_port, wds_ind);
    assert(r.nas4d_cnt == UINT32_MAX && r.nas4e_cnt == UINT32_MAX && r.n33_tx == UINT32_MAX &&
           r.n33_loc == UINT32_MAX && bb_radio.wds_a5_cnt == UINT32_MAX);

    IOLockLock(bb_lock);
    bb_nas_reset();
    IOLockUnlock(bb_lock);
    assert(radio_line() == radio_default);
}

static void test_appender()
{
    uint64_t input[2] = {1, 0};
    uint64_t output = 0;
    uint8_t status = 0;
    for (unsigned selector = 0; selector <= 20; selector++) {
        IOExternalMethodArguments args = {input, &output, 2, 1, nullptr, 0, &status, 1, 0};
        assert(bb_mav25_appender(selector, &args) == kIOReturnSuccess && !lock_held);
        if (selector == 3) assert(output == 1);
        if (selector == 7) assert(status == 1);
    }
    assert(read_qmi() == "DIAG:" + voice_wms_default + "\nAPP: mask=0x1fffff en=1 calls=21\n" + radio_default + "TAIL: \nQMI: ");

    IOExternalMethodArguments args = {input, &output, 0, 1, nullptr, 0, nullptr, 0, 0};
    assert(bb_mav25_appender(3, &args) == kIOReturnSuccess && output == 0);
    assert(bb_mav25_appender(31, &args) == kIOReturnUnsupported);
    assert(bb_mav25_appender(32, &args) == kIOReturnUnsupported);
    assert(read_qmi() == "DIAG:" + voice_wms_default + "\nAPP: mask=0x801fffff en=0 calls=24\n" + radio_default + "TAIL: \nQMI: ");
}

static void test_pdp_ioctl()
{
    static IOLock pdp_lock;
    bb_pdp_lock = &pdp_lock;
    bb_pdp_initialized = 1;
    bb_pdp_if pdp = {}, other_pdp = {};
    TestIfnet iface = {&pdp, 1492, IFF_MULTICAST}, other_iface = {&other_pdp, 1492, 0};
    ifreq req = {};

    assert(bb_pdp_ioctl(&iface, SIOCGIFDEVMTU, nullptr) == EINVAL);
    assert(bb_pdp_ioctl(&iface, SIOCGIFDEVMTU, &req) == 0);
    assert(req.ifr_devmtu.ifdm_current == 1492 && req.ifr_devmtu.ifdm_min == 1280 &&
           req.ifr_devmtu.ifdm_max == 1492);
    assert(bb_pdp_ioctl(&iface, SIOCSIFMTU, nullptr) == EINVAL);
    for (int mtu : {1279, 1280, 1492, 1493}) {
        const auto previous = iface.mtu;
        req.ifr_mtu = mtu;
        const bool valid = mtu == 1280 || mtu == 1492;
        assert(bb_pdp_ioctl(&iface, SIOCSIFMTU, &req) == (valid ? 0 : EINVAL));
        assert(iface.mtu == (valid ? uint32_t(mtu) : previous));
        assert(bb_pdp_ioctl(&iface, SIOCGIFDEVMTU, &req) == 0);
        assert(req.ifr_devmtu.ifdm_current == iface.mtu);
    }
    assert(bb_pdp_ioctl(&iface, SIOCSIFADDR, nullptr) == 0);
    assert(iface.flags == (IFF_UP | IFF_RUNNING | IFF_MULTICAST));
    assert(bb_pdp_ioctl(&iface, SIOCADDMULTI, nullptr) == 0);
    assert(bb_pdp_ioctl(&iface, SIOCDELMULTI, nullptr) == 0);
    assert(bb_pdp_ioctl(&iface, SIOCGIFCONGESTEDLINK, nullptr) == EINVAL);
    assert(bb_pdp_ioctl(&iface, SIOCSIFCONGESTEDLINK, nullptr) == 0);
    req.ifr_intval = -9;
    assert(bb_pdp_ioctl(&iface, SIOCSIFCONGESTEDLINK, &req) == 0);
    assert(bb_pdp_ioctl(&iface, SIOCSIFCONGESTEDLINK, nullptr) == 0);
    assert(bb_pdp_ioctl(&iface, SIOCGIFCONGESTEDLINK, &req) == 0 && req.ifr_intval == 1);
    assert(bb_pdp_ioctl(&other_iface, SIOCGIFCONGESTEDLINK, &req) == 0 && req.ifr_intval == 0);
    assert(bb_pdp_ioctl(&iface, SIOCSIFCONGESTEDLINK, &req) == 0);
    assert(bb_pdp_ioctl(&iface, SIOCGIFCONGESTEDLINK, &req) == 0 && req.ifr_intval == 0);
    assert(read_qmi().find("uioctl=") == std::string::npos);

    assert(bb_pdp_ioctl(&iface, UINT32_MAX, nullptr) == EOPNOTSUPP);
    assert(bb_pdp_ioctl(&other_iface, UINT32_MAX, nullptr) == EOPNOTSUPP);
    assert(read_qmi().find(" uioctl=2[ffffffff]\n") != std::string::npos);
    for (unsigned i = 1; i < 10; i++)
        assert(bb_pdp_ioctl(&iface, UINT32_MAX - i, nullptr) == EOPNOTSUPP);
    assert(read_qmi().find(" uioctl=11[ffffffff,fffffffe,fffffffd,fffffffc,fffffffb,fffffffa,fffffff9,fffffff8]\n") !=
           std::string::npos);

    // Exercise the maximum-width count alongside full DIAG, TOP and TAIL sections.
    bb_pdp_ioctl_stats.calls = UINT32_MAX - 1;
    assert(bb_pdp_ioctl(&iface, UINT32_MAX, nullptr) == EOPNOTSUPP);
    assert(bb_pdp_ioctl(&iface, UINT32_MAX, nullptr) == EOPNOTSUPP);
    assert(bb_pdp_ioctl_stats.calls == UINT32_MAX);
}

static void test_qmi_log()
{
    char sentinel = 'x';
    assert(coachz_baseband_get_qmi_log(nullptr, 64) == 0);
    assert(coachz_baseband_get_qmi_log(&sentinel, 0) == 0 && sentinel == 'x');
    assert(coachz_baseband_get_qmi_log(&sentinel, 1) == 0 && sentinel == '\0');
    assert(read_qmi().empty());
    bb_initialized = true;
    assert(read_qmi() == "DIAG:" + voice_wms_default + "\nAPP: mask=0x0 en=0 calls=0\n" + radio_default + "TAIL: \nQMI: ");
    test_appender();

    IOLockLock(bb_lock);
    bb_diag_log.append("WDS20 r e=5f");
    std::string head, tail;
    constexpr char directions[] = {'H', 'L', 'M', 'C'};
    constexpr unsigned types[] = {0, 0, 4, 2};
    for (unsigned i = 0; i < 100; i++) {
        const unsigned event = i % 4;
        const unsigned msg = 0x100 + i;
        const unsigned error = event == 1 || event == 3 ? i : 0;
        bb_qmi_log_append(directions[event], event, msg, types[event], error);
        char token[32];
        if (error) snprintf(token, sizeof token, "%c%x:%x/%u!%x", directions[event], event, msg, types[event], error);
        else snprintf(token, sizeof token, "%c%x:%x/%u", directions[event], event, msg, types[event]);
        if (i >= 36) {
            if (!tail.empty()) tail += ' ';
            tail += token;
        }
        head += token;
        head += ' ';
    }
    IOLockUnlock(bb_lock);
    const std::string prefix = "DIAG: WDS20 r e=5f" + voice_wms_default + "\nAPP: mask=0x801fffff en=0 calls=24\n";
    const std::string expected = prefix + radio_default + "TAIL: " + tail + "\nQMI: " + head;
    assert(read_qmi() == expected);

    for (size_t cap : {1u, 2u, 25u, 72u, 120u}) {
        char out[121];
        memset(out, 'x', sizeof out);
        assert(coachz_baseband_get_qmi_log(out, cap) == cap - 1);
        assert(std::string(out) == expected.substr(0, cap - 1) && out[cap] == 'x');
    }

    test_pdp_ioctl();

    // Fill DIAG and the startup trace, then overwrite the full ring with maximum-width tokens.
    const std::string diag(BB_DIAG_LOG_CAPACITY - 1, '1');
    const std::string calls(BB_WDS_CALL_LOG_CAPACITY - 1, '2');
    IOLockLock(bb_lock);
    bb_diag_log.used = 0;
    bb_diag_log.append("%s", diag.c_str());
    bb_wds_call_log.append("%s", calls.c_str());
    for (unsigned i = 0; i < 300; i++) bb_qmi_log_append('M', 0xff, 0xffff, 255, 0xffff);
    const std::string startup(bb_qmi_log);
    for (unsigned i = 0; i < BB_QMI_TOP_REPORT; i++)
        bb_qmi_tops[i] = {UINT32_MAX, uint16_t(0xffff - i), 0xffff, 'M', 0xff, 255, 1};
    bb_qmi_log_append('L', 0xff, 0xfffe, 255, 0xffff);
    for (auto &r : bb_radio.sub) {
        r.lte = r.nr = {255, 255, 255, 255, 255, 255, 255};
        r.nas4e_cnt = r.nas4d_cnt = r.n33_tx = r.n33_loc = UINT32_MAX;
        r.n33_dom = UINT32_MAX;
        r.n33_mode = r.n33_err = r.n34_mode = UINT16_MAX;
        r.n33_nr_req = r.n33_nr_sent = INT32_MIN;
        r.n34_nr_dis = INT32_MIN;
        r.ims_fix = UINT32_MAX;
        r.endc = r.dcnr = r.n33_em = r.n33_ns = r.n33_dur = UINT8_MAX;
        r.n33_domain_count = BB_RAD_DOMAIN_HISTORY_COUNT;
        for (auto &domain : r.n33_domains) domain = UINT32_MAX;
        strcpy(r.nas4e_tags, "14:3,19:45,21:1,26:1,2a:4,2b:4,4c:3,4d:255,50:1");
        strcpy(r.n33_tags, "10:1,11:2,16:8,17:1,18:4,20:255");
    }
    bb_radio.wds_a5_cnt = UINT32_MAX;
    strncpy(bb_radio.wds_a5_tags, "10:4,11:4,12:4,13:4,14:4,15:999", sizeof bb_radio.wds_a5_tags);
    bb_appender_calls = UINT32_MAX;
    bb_appender_sel_mask = UINT32_MAX;
    bb_appender_en = UINT8_MAX;
    IOLockUnlock(bb_lock);
    assert(startup == bb_qmi_log && startup.size() >= sizeof bb_qmi_log - 32);
    const std::string token = "Mff:ffff/255!ffff";
    tail.clear();
    for (unsigned i = 0; i < 63; i++) tail += token + " ";
    tail += "Lff:fffe/255!ffff";
    const std::string top = token + "=4294967295 Mff:fffe/255!ffff=4294967295 Mff:fffd/255!ffff=4294967295 "
                             "Mff:fffc/255!ffff=4294967295 Mff:fffb/255!ffff=4294967295 Mff:fffa/255!ffff=4294967295";
    const std::string full_sub =
        "(4e=4294967295 4d=4294967295 lte=255/255/255/255/255/255/255 nr=255/255/255/255/255/255/255"
        " dc=255/255 33=4294967295/4294967295/65535 d=4294967295 m=ffff e=255 n=255 dur=255"
        " d=[4294967295,4294967295,4294967295,4294967295,4294967295,4294967295]"
        " t=[14:3,19:45,21:1,26:1,2a:4,2b:4,4c:3,4d:255,50:1] q=[10:1,11:2,16:8,17:1,18:4,20:255]"
        " nd=-2147483648/-2147483648/-2147483648 m33=ffff m34=ffff ims=4294967295)";
    const std::string full_radio = "RAD: s0" + full_sub + " s1" + full_sub
        + " a5=4294967295[10:4,11:4,12:4,13:4,14:4,15:999]";
    const std::string max_dad = " dad=4294967295";
    assert(full_radio.size() + max_dad.size() + 2 == BB_RAD_LOG_CAPACITY);
    IOLockLock(bb_lock);
    bb_dad_5561_tx = UINT32_MAX;
    bb_radio.voice_dial = bb_radio.voice_end = bb_radio.voice_ind = UINT32_MAX;
    bb_radio.voice_state = bb_radio.voice_type = UINT8_MAX;
    bb_radio.wms_tx = bb_radio.wms_injected = bb_radio.wms_ok = UINT32_MAX;
    bb_radio.wms_error = UINT16_MAX;
    bb_radio.wms_message_id = UINT32_MAX;
    IOLockUnlock(bb_lock);
    const std::string max_voice_wms = " vd=4294967295/ffff ve=4294967295 vi=4294967295/255/255"
        " wms=4294967295/4294967295/4294967295/ffff/4294967295";
    assert(max_voice_wms.size() + 1 == BB_RAD_CALL_CAPACITY);
    const std::string full_prefix = "DIAG: " + diag + "; " + calls + max_voice_wms + "\nAPP: mask=0xffffffff en=255 calls=4294967295"
        " uioctl=4294967295[ffffffff,fffffffe,fffffffd,fffffffc,fffffffb,fffffffa,fffffff9,fffffff8]\n" + full_radio + max_voice_wms + max_dad + "\nTOP: " +
        top + "\nTAIL: " + tail + "\nQMI: ";
    assert(full_prefix.size() + 32u < COACHZ_BB_QMI_LOG_CAPACITY);
    assert(read_qmi() == (full_prefix + startup).substr(0, COACHZ_BB_QMI_LOG_CAPACITY - 1));
    char bounded[COACHZ_BB_QMI_LOG_CAPACITY + 1];
    bounded[COACHZ_BB_QMI_LOG_CAPACITY] = 'x';
    assert(coachz_baseband_get_qmi_log(bounded, COACHZ_BB_QMI_LOG_CAPACITY) == COACHZ_BB_QMI_LOG_CAPACITY - 1);
    assert(bounded[COACHZ_BB_QMI_LOG_CAPACITY - 1] == '\0' && bounded[COACHZ_BB_QMI_LOG_CAPACITY] == 'x');

    bb_pdp_ioctl_stats = {};
    IOLockLock(bb_lock);
    bb_dad_5561_tx = 0;
    bb_diag_log.used = 0;
    bb_diag_log.text[0] = '\0';
    bb_wds_call_log.used = 0;
    bb_wds_call_log.text[0] = '\0';
    bb_radio = {};
    IOLockUnlock(bb_lock);
}

static void test_tail_after_modem_loss()
{
    // Start a fresh trace with room left for offline traffic in QMI and TOP.
    IOLockLock(bb_lock);
    bb_qmi_tail_head = bb_qmi_tail_count = bb_qmi_log_len = 0;
    bb_qmi_log[0] = '\0';
    memset(bb_qmi_tops, 0, sizeof bb_qmi_tops);
    bb_qmi_top_replace_next = 0;
    IOLockUnlock(bb_lock);

    coachz_baseband_del_server(BB_SVC_DMS, 3, 0x143); // No announcement yet.
    coachz_baseband_new_server(BB_SVC_DMS, 1, 3, 0x143);
    coachz_baseband_del_server(BB_SVC_DMS, 3, 0x143); // No traffic yet.
    assert(!bb_tail_frozen);
    coachz_baseband_new_server(BB_SVC_DMS, 1, 3, 0x143);
    coachz_baseband_new_server(BB_SVC_DMS, 0x101, 3, 0x144);
    IOLockLock(bb_lock);
    bb_stats.tx = 256;
    std::string tail;
    for (unsigned i = 0; i < 100; i++) {
        bb_qmi_log_append('H', CBD_SVC_WDS, 0x100 + i, 0, 0);
        if (i >= 36) {
            char token[16];
            snprintf(token, sizeof token, "%sH1:%x/0", tail.empty() ? "" : " ", 0x100 + i);
            tail += token;
        }
    }
    IOLockUnlock(bb_lock);

    coachz_baseband_del_server(BB_SVC_DMS, 3, 0x143);
    coachz_baseband_del_server(BB_SVC_DMS, 3, 0x145); // Unrelated endpoint.
    assert(!bb_tail_frozen);
    coachz_baseband_del_server(BB_SVC_DMS, 3, 0x144);
    assert(bb_tail_frozen);
    const auto offline = host_client(0xe7, 0);
    const Sdu request(CBQ_QMI_REQUEST, 4);
    IOLockLock(bb_lock);
    for (unsigned i = 0; i < 80; i++)
        bb_local_reply(offline.channel, offline, request.bytes, 0x5e);
    IOLockUnlock(bb_lock);

    std::string log = read_qmi();
    assert(log.find("\nTOP: Le7:4/0!5e=80\nTAIL: " + tail + "\nQMI: ") != std::string::npos);
    assert(log.find("Le7:4/0!5e ", log.find("\nQMI: ")) != std::string::npos);

    coachz_baseband_new_server(BB_SVC_DMS, 1, 3, 0x143);
    assert(!bb_tail_frozen);
    IOLockLock(bb_lock);
    bb_qmi_log_append('M', BB_SVC_DMS, 0x2d, CBQ_QMI_RESPONSE, 0);
    IOLockUnlock(bb_lock);
    tail.erase(0, tail.find(' ') + 1);
    tail += " M2:2d/2";
    assert(read_qmi().find("\nTAIL: " + tail + "\nQMI: ") != std::string::npos);
}

static void test_standalone_5g()
{
    IOLockLock(bb_lock);
    bb_nas_reset();
    IOLockUnlock(bb_lock);
    const auto host = host_client(CBD_SVC_NAS, 1, true);
    host_client(CBD_SVC_NAS, 0, true);
    const auto port = CBQ_NAS_POOL_PORT(1);

    Sdu preference(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
    preference.add(0x17, {0});
    preference.add(CBM_NAS_TLV_NR_DISABLE_MODE, {1, 0, 0, 0});
    tx_accept = false;
    send(host, preference);
    assert(bb_radio.sub[1].n33_nr_req == -1);
    tx_accept = true;
    send(host, preference);
    uint32_t len = 0;
    const auto *nr_disable = cbd_find(tx_bytes, tx_len, CBM_NAS_TLV_NR_DISABLE_MODE, &len);
    assert(tx_port == port && nr_disable && len == 4u && cbd_rd32(nr_disable) == 0);
    assert(forwarded_flag(0x17) == 0);
    receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1)));

    send(host, Sdu(CBQ_QMI_REQUEST, CBM_NAS_GET_SYS_SEL_PREF));
    Sdu selection(CBQ_QMI_RESPONSE, CBM_NAS_GET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1));
    selection.add(0x11, {0x1f, 0x94});
    selection.add(CBM_NAS_TLV_NR_DISABLE_MODE, {0, 0, 0, 0});
    receive(port, selection);
    assert(radio_line().find("nd=1/0/0 m33=941f m34=941f ims=0") != std::string::npos);
    assert(bb_radio.sub[0].n33_nr_req == -1 && bb_radio.sub[0].n34_nr_dis == -1);

    Sdu lte(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
    lte.add(CBM_NAS_TLV_MODE_PREF, {0x1c, 0});
    lte.add(CBM_NAS_TLV_NR_DISABLE_MODE, {1, 0, 0, 0});
    send(host, lte);
    assert(bb_radio.sub[1].n33_mode == 0x1c && bb_radio.sub[1].n33_nr_sent == 1);
    receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1)));

    Sdu nr(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
    nr.add(CBM_NAS_TLV_MODE_PREF, {0x5c, 0});
    send(host, nr);
    assert(tx_len == nr.len + 7u);
    nr_disable = cbd_find(tx_bytes, tx_len, CBM_NAS_TLV_NR_DISABLE_MODE, &len);
    assert(nr_disable && len == 4u && cbd_rd32(nr_disable) == 0u);
    assert(bb_radio.sub[1].n33_mode == 0x5c && bb_radio.sub[1].n33_nr_req == -2);
    receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1)));

    send(host, Sdu(CBQ_QMI_REQUEST, CBM_NAS_GET_IMS_PREF, 0x321));
    Sdu reply(CBQ_QMI_RESPONSE, CBM_NAS_GET_IMS_PREF, cbd_rd16(tx_bytes + 1));
    reply.add(0x10, {CBM_NAS_SYS_MODE_NR5G, 2, 0, 0, 0, 0, 0, 0, 0});
    ims_frames = 0;
    receive(port, reply);
    assert(ims_frames == 1 && ims_voice_mask == 3 && ims_txn == 0x321);
    const auto *original = cbd_find(reply.bytes, reply.len, 0x10, &len);
    assert(original && len == 9u && original[1] == 2);

    Sdu indication(CBQ_QMI_INDICATION, CBM_NAS_IMS_PREF_IND);
    indication.add(0x01, {CBM_NAS_SYS_MODE_LTE, 4, 0, 0, 0, 0, 0, 0, 0});
    receive(port, indication);
    assert(ims_frames == 3 && ims_voice_mask == 5);
    assert(radio_line().find("nd=-2/0/0 m33=5c m34=941f ims=2") != std::string::npos);
    assert(bb_radio.sub[0].ims_fix == 0 && bb_radio.sub[1].ims_fix == 2);
}

static void test_nas_ims_error_replies()
{
    IOLockLock(bb_lock);
    bb_nas_reset();
    IOLockUnlock(bb_lock);
    const auto host = host_client(CBD_SVC_NAS, 1, true);
    const auto port = CBQ_NAS_POOL_PORT(1);
    const auto &radio = bb_radio.sub[1];
    const uint16_t txn = 0x5432;

    const auto exchange = [&](uint16_t msg, unsigned error) {
        send(host, Sdu(CBQ_QMI_REQUEST, msg, txn));
        assert(tx_port == port && cbd_rd16(tx_bytes + 3) == msg);
        host_nas_len = 0;
        receive(port, Sdu(CBQ_QMI_RESPONSE, msg, cbd_rd16(tx_bytes + 1), error));
        assert(host_nas_len && cbd_sdu_ok(host_nas_sdu, host_nas_len));
        assert(host_nas_sdu[0] == CBQ_QMI_RESPONSE && cbd_rd16(host_nas_sdu + 1) == txn);
        assert(cbd_rd16(host_nas_sdu + 3) == msg);
    };

    assert(radio.lte.srv == -1 && radio.nr.srv == -1 && radio.ims_fix == 0);
    for (uint8_t mode : {0x08, 0x0c}) {
        if (mode == 0x0c) {
            Sdu sys_info(CBQ_QMI_INDICATION, 0x004e);
            sys_info.add(0x4c, {2, 2, 1});
            receive(port, sys_info);
            assert(radio.nr.srv == 2);
        }
        const auto fixes = radio.ims_fix;
        exchange(CBM_NAS_GET_IMS_PREF, 0x0003);
        assert(host_nas_len == 26 && cbd_error(host_nas_sdu, host_nas_len) == 0);
        uint32_t len = 0;
        const auto *pref = cbd_find(host_nas_sdu, host_nas_len, 0x10, &len);
        const uint8_t expected[] = {mode, 3, 0, 0, 0, 0, 0, 0, 0};
        assert(pref && len == sizeof expected && memcmp(pref, expected, len) == 0);
        assert(radio.ims_fix == fixes + 1);
    }
    exchange(CBM_NAS_GET_IMS_PREF, 0x0005);
    assert(host_nas_len == 14 && cbd_error(host_nas_sdu, host_nas_len) == 0x0005);
    for (uint16_t msg : {0x00e6, 0x00a1}) {
        exchange(msg, 0x005e);
        assert(host_nas_len == 14 && cbd_error(host_nas_sdu, host_nas_len) == 0);
    }
    assert(radio.ims_fix == 2 && bb_radio.sub[0].ims_fix == 0);
}

static void test_apple_enable_nr_forwarding()
{
    IOLockLock(bb_lock);
    bb_nas_reset();
    IOLockUnlock(bb_lock);
    const auto host = host_client(CBD_SVC_NAS, 1, true);
    const auto port = CBQ_NAS_POOL_PORT(1);
    const auto &radio = bb_radio.sub[1];

    for (uint8_t enabled : {0, 1}) {
        Sdu request(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
        request.add(CBM_NAS_TLV_APPLE_ENABLE_NR, {enabled});
        request.add(0xa6, {0, 0, 0, 0, 0});
        send(host, request);

        const uint8_t mode = enabled ? 0x5c : 0x1c;
        const uint32_t tlv_bytes = enabled ? 16u : 9u;
        const uint8_t expected[] = {CBM_NAS_TLV_MODE_PREF, 2, 0, mode, 0,
                                    CBM_NAS_TLV_CHANGE_DURATION, 1, 0, 0,
                                    CBM_NAS_TLV_NR_DISABLE_MODE, 4, 0, 0, 0, 0, 0};
        assert(tx_port == port && tx_len == CBQ_SDU_HDR + tlv_bytes);
        assert(tx_bytes[0] == CBQ_QMI_REQUEST && cbd_rd16(tx_bytes + 3) == CBM_NAS_SET_SYS_SEL_PREF);
        assert(cbd_rd16(tx_bytes + 5) == tlv_bytes);
        assert(memcmp(tx_bytes + CBQ_SDU_HDR, expected, tlv_bytes) == 0);
        assert(radio.n33_tx == 1u + enabled && radio.n33_loc == 0);
        assert(radio.n33_mode == mode && radio.n33_nr_sent == (enabled ? 0 : -1));
        assert(radio.n33_nr_req == (enabled ? -2 : -3) && radio.n33_dur == 0);
        receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1)));
        assert(radio.n33_err == 0);

        Sdu applied(CBQ_QMI_INDICATION, CBM_NAS_GET_SYS_SEL_PREF);
        const uint8_t applied_disable = enabled ? 0 : 1;
        applied.add(CBM_NAS_TLV_MODE_PREF, {mode, 0});
        applied.add(CBM_NAS_TLV_NR_DISABLE_MODE, {applied_disable, 0, 0, 0});
        receive(port, applied);
        assert(radio.n34_mode == mode && radio.n34_nr_dis == applied_disable);
        assert(radio_line().find(enabled ? "m34=5c" : "m34=1c") != std::string::npos);
        assert(bb_radio.sub[0].n34_mode == -1 && bb_radio.sub[0].n34_nr_dis == -1);
    }

    assert(nas_rat_log.find(
        "NAS33 req s=1 apple_enable_nr=0 mode=1c nr_sent=-1 dur=0 tags=[11:2,17:1]\n"
        "XGPU XBB NAS33 r s=1 e=0\n"
        "XGPU XBB NAS33 req s=1 apple_enable_nr=1 mode=5c nr_sent=0 dur=0 tags=[11:2,17:1,2e:4]\n"
        "XGPU XBB NAS33 r s=1 e=0\n") != std::string::npos);

    send(host, Sdu(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF));
    assert(radio.n33_tx == 2 && radio.n33_loc == 1);

    Sdu malformed(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
    malformed.add(CBM_NAS_TLV_APPLE_ENABLE_NR, {0});
    malformed.add(CBM_NAS_TLV_CHANGE_DURATION, {1, 0});
    tx_len = 0;
    send(host, malformed);
    assert(local_error == CBQ_ERR_MALFORMED_MESSAGE && tx_len == 0 && radio.n33_tx == 2);

    Sdu standard(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
    standard.add(CBM_NAS_TLV_CHANGE_DURATION, {0});
    send(host, standard);
    const unsigned before_standard_reply = nas_rat_log_lines;
    receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1)));
    assert(nas_rat_log_lines == before_standard_reply);
    send(host, standard);
    receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1), 0x30u));
    assert(nas_rat_log.find("NAS33 r s=1 e=30\n") != std::string::npos);

    Sdu repeated(CBQ_QMI_REQUEST, CBM_NAS_SET_SYS_SEL_PREF);
    repeated.add(CBM_NAS_TLV_APPLE_ENABLE_NR, {1});
    for (unsigned i = 0; i < 24u; ++i) {
        send(host, repeated);
        receive(port, Sdu(CBQ_QMI_RESPONSE, CBM_NAS_SET_SYS_SEL_PREF, cbd_rd16(tx_bytes + 1)));
    }
    assert(nas_rat_log_lines == 24u);
}

static void test_voice_wms()
{
    const auto voice = host_client(CBM_SVC_VOICE, 0);
    const auto wms = host_client(CBM_SVC_WMS, 0);
    Sdu dial(CBQ_QMI_REQUEST, CBM_VOICE_DIAL_CALL);
    dial.add(0x01, {'T', 'E', 'S', 'T'});
    dial.add(0x60, {1});
    dial.add(0x61, {1});
    send(voice, dial);
    uint32_t len = 0;
    assert(cbd_find(tx_bytes, tx_len, 0x01, &len) && len == 4);
    assert(!cbd_find(tx_bytes, tx_len, 0x60, &len) && !cbd_find(tx_bytes, tx_len, 0x61, &len));
    receive(voice.local_port, Sdu(CBQ_QMI_RESPONSE, CBM_VOICE_DIAL_CALL, 1, 0x10));
    send(voice, Sdu(CBQ_QMI_REQUEST, CBM_VOICE_END_CALL));
    Sdu calls(CBQ_QMI_INDICATION, CBM_VOICE_ALL_CALL_STATUS_IND);
    calls.add(0x01, {1, 7, 3, 2, 1, 4, 0, 0});
    calls.add(0x10, {'T', 'E', 'S', 'T'});
    receive(voice.local_port, calls);

    Sdu sms(CBQ_QMI_REQUEST, CBM_WMS_RAW_SEND);
    sms.add(0x01, {0, 0, 0});
    tx_accept = false;
    send(wms, sms);
    assert(bb_radio.wms_tx == 0 && bb_radio.wms_injected == 0);
    tx_accept = true;
    send(wms, sms);
    const auto *nas = cbd_find(tx_bytes, tx_len, 0x13, &len);
    assert(nas && len == 1 && nas[0] == 0);
    sms.add(0x13, {1});
    send(wms, sms);
    const auto *ims = cbd_find(tx_bytes, tx_len, 0x13, &len);
    assert(ims && len == 1 && ims[0] == 1);
    Sdu sent(CBQ_QMI_RESPONSE, CBM_WMS_RAW_SEND);
    sent.add(0x01, {0xab, 0x12});
    receive(wms.local_port, sent);
    const char expected[] = "vd=1/10 ve=1 vi=1/3/2 wms=2/1/1/0/4779";
    const auto log = read_qmi();
    assert(log.find(expected) < log.find("\nAPP:"));
    assert(radio_line().find(expected) != std::string::npos);
    assert(log.find("TEST") == std::string::npos);
}

static void test_wds_proxy_dad()
{
    const auto ims = host_client(CBD_SVC_WDS, 0);
    const auto other = host_client(CBD_SVC_WDS, 1);
    const auto v4 = host_client(CBD_SVC_WDS, 0);
    const auto stale = host_client(CBD_SVC_WDS, 0);
    const auto other_mux = host_client(CBD_SVC_WDS, 1);
    const auto configure = [](const cbq_result &client, uint8_t mux, uint8_t family) {
        const uint32_t slot = client.local_port - CBQ_PORT_BASE;
        bb_pdp_owners[slot] = 1u + client.cid + (uint32_t(client.channel) << 8);
        auto &pdp = bb_pdp_clients[slot];
        pdp.mux = mux;
        pdp.family = family;
        pdp.active = 1;
    };
    configure(ims, 2, 6);
    configure(other, 2, 6);
    configure(v4, 2, 4);
    configure(stale, 2, 6);
    bb_pdp_owners[stale.local_port - CBQ_PORT_BASE] = 0;
    configure(other_mux, 3, 6);

    const uint8_t target[16] = { 0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3 };
    const auto expect_ind = [&](unsigned index, const cbq_result &client) {
        const auto &entry = host_wds_frames[index];
        assert(entry.channel == (client.channel ? CBH_QMUX2 : CBH_QMUX1));
        uint8_t expected[CBP_DAD_FRAME_SIZE];
        assert(cbp_build_dad_complete(client.cid, target, expected, sizeof expected) == entry.len);
        assert(!memcmp(entry.bytes, expected, entry.len));
    };
    capture_wds = true;
    bb_pdp_notify_ipv6_dad(2, target);
    assert(host_wds_count == 2 && bb_dad_5561_tx == 2);
    expect_ind(0, ims);
    expect_ind(1, other);

    const Sdu settings(CBQ_QMI_RESPONSE, CBP_SETTINGS);
    receive(other.local_port, settings);
    assert(host_wds_count == 4 && bb_dad_5561_tx == 3);
    assert(host_wds_frames[2].channel == CBH_QMUX2);
    assert(!memcmp(host_wds_frames[2].bytes + CBQ_HDR, settings.bytes, settings.len));
    expect_ind(3, other);
    assert(radio_line().find(" dad=3\n") != std::string::npos);
    assert(read_qmi().find("L1:5561/4") != std::string::npos);

    receive(other.local_port, Sdu(CBQ_QMI_RESPONSE, CBP_SETTINGS, 1, CBQ_ERR_NOT_SUPPORTED));
    receive(v4.local_port, settings);
    assert(host_wds_count == 6 && bb_dad_5561_tx == 3);
    host_wds_accept = false;
    receive(other.local_port, settings);
    assert(host_wds_count == 6 && bb_dad_5561_tx == 3);
    host_wds_accept = true;

    host_wds_count = 0;
    const Sdu stop(CBQ_QMI_RESPONSE, CBP_STOP);
    for (const auto &client : {ims, other}) {
        auto &pdp = bb_pdp_clients[client.local_port - CBQ_PORT_BASE];
        pdp.stop_pending = 1;
        pdp.stop_txn = 1;
        receive(client.local_port, stop);
        assert(bb_pdp_dad[1].count == (client.channel == 0 ? 1u : 0u));
    }
    configure(ims, 2, 6);
    receive(ims.local_port, settings);
    assert(host_wds_count == 3 && bb_dad_5561_tx == 3);

    bb_dad_5561_tx = UINT32_MAX;
    bb_pdp_notify_ipv6_dad(2, target);
    assert(host_wds_count == 4 && bb_dad_5561_tx == UINT32_MAX);
    capture_wds = false;
    puts("PASS live WDS Proxy-DAD routing, replay order, cache lifetime and counters");
}

int main()
{
    cbq_init(&bb_qmux);
    bb_qmux.mav25 = 1;
    test_qmi_log();
    for (auto service : {CBD_SVC_NAS, CBD_SVC_UIM, CBM_SVC_DSD, CBD_SVC_WDS, CBM_SVC_VOICE, CBM_SVC_WMS})
        assert(cbq_server_new(&bb_qmux, service, 1, 3, 0x141));
    test_nas_tx();
    test_nas_rx();
    test_activation();
    test_dsd();
    test_wds();
    test_radio();
    test_tail_after_modem_loss();
    test_standalone_5g();
    test_nas_ims_error_replies();
    test_apple_enable_nr_forwarding();
    test_voice_wms();
    test_wds_proxy_dad();
    puts("Mav25 production request and diagnostic checks passed");
}
