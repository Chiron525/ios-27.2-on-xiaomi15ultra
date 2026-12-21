// SPDX-License-Identifier: BSD-2-Clause
// The cellular bridge: the IOKit side of Apple's PCIe baseband (AppleBaseband, AppleBasebandPCIControl and one
// AppleBasebandPCIInterface per channel, with the user-client classes the sandbox knows them by) over this SoC's modem. ABM and
// BBUpdater talk to these as to an MHI modem; the QMUX channels go to the modem's QMI services over QRTR (coachz_bb_qmux.h), the
// sahara channel is answered by a device end that reads and drops the firmware it is offered (coachz_bb_sahara.h), and the board
// methods are answered by coachz_bb_control.h. Started only with /chosen/coachz-baseband (tools/xnu_screen.py --baseband).
//
// Threads: the Wi-Fi thread owns QRTR (bsd/dev/coachz_wifi.c): it hands modem messages to coachz_baseband_qrtr and sends what
// coachz_baseband_poll gives it. User threads only queue. One lock covers the bridge state and the queues; user memory is copied
// outside it, and asynchronous reads complete on a thread call.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread_call.h>
#include <kern/clock.h>

#include "QcomBaseband.h"
#include "coachz_bb_qmux.h"
#include "coachz_bb_sahara.h"
#include "coachz_bb_control.h"
#include "coachz_bb_channels.h"
#include "coachz_bb_data.h"
#include "coachz_bb_pdp.h"
#include "coachz_bb_esim.h"
#include "coachz_bb_mav25.h"
#if CBD_SM8750_DATA
#include <stdarg.h>
#include "coachz_bb_nas_pool.h"
#include "coachz_bb_qmi_top.h"
#endif

#define BB_FRAME_MAX (64u * 1024u)       // one read or write: a QMUX frame, a SAHARA packet or a READ_DATA answer
// Frames waiting for ABM, per channel. At boot the 53 clients' registrations and indications arrive faster than ABM reads; with 64 the
// queue overflowed every boot (5 to 22 frames), a lost VOICE answer made CommCenter reset the baseband (ATCS_TIMEOUT) and lost UIM and
// NAS frames left the SIM and registration state stale until the SIM was reinserted. A dropped frame is a lost answer: keep room.
#define BB_QUEUE 1024u
#define BB_READS 8u                      // asynchronous reads waiting for a frame, per channel
#define BB_TX 128u                        // QMI messages waiting for the Wi-Fi thread
#define BB_SYNC_READ_SECONDS 30u

// Which SAHARA images the device end asks for. SBL1 (Qualcomm image id 0x15) is the first image a boot loader requests; the rest of
// a Mav16 boot (rpm, tz, apps, acdb, mba, qdsp6sw in the bbfw) follow once BBUpdater's log shows how it takes this one.
static const uint32_t bb_sahara_images[] = { 0x15 };

namespace {
struct bb_frame { uint32_t len; uint8_t *data; };
struct bb_read { OSAsyncReference64 reference; IOMemoryDescriptor *memory; uint32_t len; void *owner; };
struct bb_channel {
  bb_frame frames[BB_QUEUE];
  uint32_t head, count;
  bb_read reads[BB_READS];
  uint32_t reads_waiting;
  void *owner;
  uint32_t opens, frames_in, frames_out, frames_dropped, bytes_in, bytes_out;
};
struct bb_tx { uint32_t local_port, node, port, len; uint8_t *data; };
}

static IOLock *bb_lock;
static thread_call_t bb_complete_call;
static struct cbq_bridge bb_qmux;
static struct cbs_device bb_sahara;
static struct cbc_state bb_control;
static bb_channel bb_ch[CBH_PUBLISHED];
static bb_tx bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped;
static void (*bb_send)(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length);
static void (*bb_del_client)(uint32_t local_port);
static int bb_published, bb_initialized;
static uint32_t bb_private_seen[64], bb_private_count, bb_ctl_logged;
static uint8_t bb_out[BB_FRAME_MAX];     // answers built under the lock
static struct cbp_client bb_pdp_clients[CBQ_MAX_CLIENTS];
static uint32_t bb_pdp_owners[CBQ_MAX_CLIENTS];
static cbp_dad_cache bb_pdp_dad[CBP_INTERFACES]; // protected by bb_lock
static uint32_t bb_dad_5561_tx;
static struct cbd_setup bb_data;         // the data port setup ModemManager runs for IPA (coachz_bb_data.h)
static int bb_data_slot[2] = { -1, -1 }; // the bridge's own DPM and WDA clients
static constexpr unsigned BB_PDP_UNSUPPORTED_IOCTL_SLOTS = 8u;
#if CBD_SM8750_DATA
extern "C" bool coachz_modem_ipa_link_ready(void);
extern "C" void kprintf(const char *, ...);
static struct cbn_state bb_nas;         // shared NAS ports, protected by bb_lock

static constexpr unsigned BB_RAD_DOMAIN_HISTORY_COUNT = 6u;
static constexpr size_t BB_RAD_DOMAIN_HISTORY_CAPACITY =
    BB_RAD_DOMAIN_HISTORY_COUNT * sizeof("4294967295"); // Digits, commas and NUL.
struct bb_radio_service {
  int16_t srv = -1, true_srv = -1, pref = -1, dom = -1, cap = -1, roam = -1, forb = -1;
};
struct bb_radio_sub {
  bb_radio_service lte, nr;
  uint32_t nas4e_cnt = 0, nas4d_cnt = 0, n33_tx = 0, n33_loc = 0;
  int64_t n33_dom = -1;
  int32_t n33_mode = -1, n33_err = -1;
  int32_t n33_nr_req = -1, n33_nr_sent = -1, n34_mode = -1, n34_nr_dis = -1;
  uint32_t ims_fix = 0;
  int16_t n33_em = -1, n33_ns = -1, n33_dur = -1, endc = -1, dcnr = -1;
  uint32_t n33_domains[BB_RAD_DOMAIN_HISTORY_COUNT] = {};
  unsigned n33_domain_count = 0;
  bool n33_apple_rat = false;
  char nas4e_tags[48] = {}, n33_tags[32] = {};
};
struct bb_radio_state {
  bb_radio_sub sub[CBQ_NAS_POOL_SUBS];
  uint32_t voice_dial = 0, voice_end = 0, voice_ind = 0;
  uint32_t voice_error = 0xffffu;
  int16_t voice_state = -1, voice_type = -1;
  uint32_t wms_tx = 0, wms_injected = 0, wms_ok = 0, wms_error = 0xffffu;
  int64_t wms_message_id = -1;
  uint32_t wds_a5_cnt = 0;
  char wds_a5_tags[32] = {};
};
static bb_radio_state bb_radio; // protected by bb_lock
// Maximum decimal or hex widths of the wire fields, including the terminating NUL.
static constexpr size_t BB_RAD_SA_CAPACITY = sizeof(" nd=-2147483648/-2147483648/-2147483648 m33=ffff m34=ffff ims=4294967295");
static constexpr size_t BB_RAD_SUB_CAPACITY = sizeof(
    "s0(4e=4294967295 4d=4294967295 lte=255/255/255/255/255/255/255 nr=255/255/255/255/255/255/255"
    " dc=255/255 33=4294967295/4294967295/65535 d=4294967295 m=ffff e=255 n=255 dur=255 d=[] t=[] q=[])") +
    (BB_RAD_DOMAIN_HISTORY_CAPACITY - 1u) + (sizeof bb_radio_sub::nas4e_tags - 1u) +
    (sizeof bb_radio_sub::n33_tags - 1u) + (BB_RAD_SA_CAPACITY - 1u);
static constexpr size_t BB_RAD_LOG_CAPACITY = sizeof("RAD:   a5=4294967295[] dad=4294967295\n") +
    CBQ_NAS_POOL_SUBS * (BB_RAD_SUB_CAPACITY - 1u) + sizeof bb_radio.wds_a5_tags - 1u;
static constexpr size_t BB_RAD_CALL_CAPACITY = sizeof(
    " vd=4294967295/ffff ve=4294967295 vi=4294967295/255/255"
    " wms=4294967295/4294967295/4294967295/ffff/4294967295");
static_assert(CBQ_NAS_POOL_SUBS == 2u);
static uint32_t bb_wds_diag_events, bb_data_diag_replies;
static uint32_t bb_dad_log_count;
// Independent boot-lifetime quotas under bb_lock. The byte budget also bounds the retained entries.
static constexpr uint8_t BB_SVC_DMS = 0x02u;
static unsigned bb_dms_get_replies, bb_dms_set_requests, bb_dms_set_replies;
static unsigned bb_nas_bind_requests, bb_nas_bind_replies;
static unsigned bb_nas_resets, bb_nas_rebinds, bb_data_resets_cnt;
static unsigned bb_nas_merge_events, bb_nas_sig_events, bb_act_events, bb_dsd_events;
static unsigned bb_nas_config_requests[2], bb_nas_config_replies[2]; // indication registration, system selection
static unsigned bb_nas_rat_requests, bb_nas_rat_replies;
static constexpr unsigned BB_NAS_RAT_DIAG_LIMIT = 12u; // Per direction, 24 lines per boot.
static unsigned bb_nas_status_events[4]; // serving-system reply, serving-system indication, system-info reply and indication
static unsigned bb_wds_diag_reqs, bb_wds_diag_resps, bb_uim_card_events;
static unsigned bb_wds_call_reqs, bb_wds_call_resps;
static constexpr unsigned BB_WDS_CALL_DIAG_LIMIT = 8u;
static unsigned bb_uim_map_events, bb_uim_prov_events, bb_uim_prov_replies;
// Leave room for live radio state and startup tokens while retaining the WDS lifecycle budget.
static constexpr size_t BB_DIAG_LOG_CAPACITY = 992u;
// A uint32_t call count, followed by eight uint32_t hex commands separated by commas.
static constexpr size_t BB_PDP_IOCTL_LOG_CAPACITY =
    sizeof(" uioctl=4294967295[") + BB_PDP_UNSUPPORTED_IOCTL_SLOTS * (sizeof("ffffffff,") - 1u);
// Reserve space for eight requests (two compact tag lists) and eight replies.
static constexpr size_t BB_WDS_CALL_LOG_CAPACITY = 672u;
static constexpr size_t BB_WDS_CALL_TAG_CAPACITY = 22u;
static_assert(BB_WDS_CALL_DIAG_LIMIT * (2u * (BB_WDS_CALL_TAG_CAPACITY - 1u) +
              sizeof("; WDS20 req r=[] f=[]") - 1u + sizeof("; WDS20 r e=ffff") - 1u) + 1u <=
              BB_WDS_CALL_LOG_CAPACITY);
struct bb_diag_buffer {
  char *text;
  size_t capacity, used;
  void append(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};
static char bb_diag_text[BB_DIAG_LOG_CAPACITY], bb_wds_call_text[BB_WDS_CALL_LOG_CAPACITY];
static bb_diag_buffer bb_diag_log = {bb_diag_text, sizeof bb_diag_text, 0};
static bb_diag_buffer bb_wds_call_log = {bb_wds_call_text, sizeof bb_wds_call_text, 0};
static char bb_qmi_log[COACHZ_BB_QMI_LOG_CAPACITY];
static uint32_t bb_qmi_log_len;
static bb_qmi_top bb_qmi_tops[BB_QMI_TOP_ENTRIES];
static uint8_t bb_qmi_top_replace_next;
struct bb_qmi_event { uint16_t msg, error; uint8_t dir, svc, type; };
static constexpr unsigned BB_QMI_TAIL_ENTRIES = 64u;
static constexpr size_t BB_QMI_TOP_CAPACITY = BB_QMI_TOP_REPORT * 32u;
static bb_qmi_event bb_qmi_tail[BB_QMI_TAIL_ENTRIES];
static unsigned bb_qmi_tail_head, bb_qmi_tail_count;
static bool bb_modem_seen, bb_tail_frozen;
// The longest token is 17 characters ("Mff:ffff/255!ffff") plus a separator or NUL.
static char bb_qmi_tail_text[BB_QMI_TAIL_ENTRIES * 18u];
// Reserve room for APP and the line labels before the startup QMI tokens.
static_assert(BB_DIAG_LOG_CAPACITY + BB_WDS_CALL_LOG_CAPACITY + BB_QMI_TOP_CAPACITY +
              sizeof bb_qmi_tail_text + 96u + BB_PDP_IOCTL_LOG_CAPACITY + BB_RAD_LOG_CAPACITY + 2u * (BB_RAD_CALL_CAPACITY - 1u) + 32u <
              COACHZ_BB_QMI_LOG_CAPACITY);
static uint32_t bb_appender_sel_mask, bb_appender_calls;
static uint8_t bb_appender_en;
struct bb_data_request { cbq_result route; uint8_t *sdu; uint32_t held_at; };
static bb_data_request bb_data_held[BB_TX];
static uint32_t bb_data_held_count, bb_data_sent_at;
static bool bb_data_link_ready;
static uint8_t bb_wda_reply[256];
static uint32_t bb_wda_reply_size;
#endif
static uint32_t bb_endpoint_fixes, bb_activations;
static uint8_t bb_fix[2048];
static uint8_t bb_filtered[BB_FRAME_MAX];
static struct coachz_baseband_stats bb_stats;
static uint32_t bb_bootstage, bb_pdp_count;
static struct cbm_uim_cards bb_cards;
static uint8_t bb_provision_slot[CBM_SIM_SLOTS], bb_provision_sent;
static uint16_t bb_provision_txn;
static uint8_t bb_uim_map_seen;
struct bb_profile_request { uint32_t sent_at; uint16_t txn; uint8_t cid, channel, pending; };
static bb_profile_request bb_profiles[CBQ_MAX_CLIENTS];
static struct cbe bb_esim;
static int bb_uim_slot = -1;
static bb_tx bb_uim_held[BB_TX];
static uint32_t bb_uim_head, bb_uim_count;
static uint8_t bb_uim_cid[BB_TX];
static uint8_t *bb_esim_in, *bb_esim_resp;
#define BB_ESIM_BYTES (1024u * 1024u)

static uint32_t bb_now_ms(void)
{
  uint64_t ticks, ns;
  clock_get_uptime(&ticks);
  absolutetime_to_nanoseconds(ticks, &ns);
  return (uint32_t)(ns / 1000000u);
}

// ------------------------------------------------------------------ device tree
static OSData *bb_chosen(const char *path, const char *key)
{
  IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
  if (!entry) return nullptr;
  OSData *value = OSDynamicCast(OSData, entry->getProperty(key));
  if (value) value->retain();
  entry->release();
  return value;
}

enum bb_mode { BB_MODE_DISABLED, BB_MODE_COACHZ, BB_MODE_MAV25 };

static bb_mode bb_device_mode()
{
  static int cached = -1;
  int mode = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (mode < 0) {
    OSData *value = bb_chosen("/chosen", "coachz-baseband");
    uint32_t on = 0;
    if (value && value->getLength() == sizeof on) memcpy(&on, value->getBytesNoCopy(), sizeof on);
    OSSafeReleaseNULL(value);
    if (on) {
      mode = BB_MODE_COACHZ;
    } else {
      IORegistryEntry *baseband = IORegistryEntry::fromPath("/baseband", gIODTPlane);
      mode = baseband ? BB_MODE_MAV25 : BB_MODE_DISABLED;
      OSSafeReleaseNULL(baseband);
    }
    __atomic_store_n(&cached, mode, __ATOMIC_RELEASE);
  }
  return static_cast<bb_mode>(mode);
}

extern "C" int coachz_baseband_enabled(void)
{
  return bb_device_mode() != BB_MODE_DISABLED;
}

// ------------------------------------------------------------------ queues (bb_lock held)
static void bb_complete(thread_call_param_t, thread_call_param_t);

static void bb_init(void)
{
  if (bb_lock) return;
  bb_lock = IOLockAlloc();
  if (!bb_lock) return;
  bb_complete_call = thread_call_allocate(bb_complete, nullptr);
  cbq_init(&bb_qmux);
  bb_qmux.mav25 = bb_device_mode() == BB_MODE_MAV25;
  if (!bb_qmux.mav25) {
    bb_esim_in = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
    bb_esim_resp = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
    cbe_init(&bb_esim, bb_esim_in, bb_esim_in ? BB_ESIM_BYTES : 0,
             bb_esim_resp, bb_esim_resp ? BB_ESIM_BYTES : 0);
    // Read-only eUICC answers (coachz_bb_esim.h): preserve 16 KiB per entry.
    const uint32_t cache_bytes = CBE_CACHE_ENTRIES * 16384u;
    uint8_t *cache = static_cast<uint8_t *>(IOMallocData(cache_bytes));
    cbe_set_cache(&bb_esim, cache, cache ? cache_bytes : 0);
  }
  cbc_init(&bb_control);
  bb_control.mav25 = bb_qmux.mav25;
  bb_control.in_reset = bb_control.mav25 && __atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE) == 0;
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
  __atomic_store_n(&bb_initialized, 1, __ATOMIC_RELEASE);
}

// Probe: QMI header fields of each message (service, type, message, transaction, length, QMI error), never TLV contents, so no APN,
// ICCID, APDU or address reaches the log. UIM, VINYL and WDS print every message; other services the first 6 of a kind, then each
// power of two. A budget keeps the log ring from filling; the periodic report says how many lines it held back.
#define BB_TRACE_KINDS 512u
#define BB_TRACE_BUDGET 6000u
static uint64_t bb_trace_key[BB_TRACE_KINDS];
static uint32_t bb_trace_count[BB_TRACE_KINDS], bb_trace_lines, bb_trace_held;
static void bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
  if (!service || n < 7u) return;   // CTL has its own SDU layout and its own lines
  const uint32_t type = sdu[0], txn = cbd_rd16(sdu + 1), message = cbd_rd16(sdu + 3);
  const uint32_t error = type == 2u ? (cbd_sdu_ok(sdu, n) ? cbd_error(sdu, n) : 0xfffeu) : 0u;
  const uint64_t key = 1u + ((uint64_t)((uint32_t)dir[0] << 8 | (uint32_t)dir[4]) << 48 |(uint64_t)service << 40 | (uint64_t)type << 32 |
    (uint64_t)message << 16 | error);
  uint32_t count = 0;
  for (uint32_t i = 0, at = (uint32_t)(key * 0x9e3779b97f4a7c15ull >> 55) % BB_TRACE_KINDS; i < BB_TRACE_KINDS; i++, at = (at + 1) % BB_TRACE_KINDS) {
    if (bb_trace_key[at] != key && bb_trace_key[at]) continue;
    bb_trace_key[at] = key;
    count = ++bb_trace_count[at];
    break;
  }
  const bool always = service == CBE_SVC_UIM || service == CBE_SVC_VINYL || service == CBD_SVC_WDS;
  if (!always && count > 6u && (count & (count - 1u))) return;
  if (bb_trace_lines >= BB_TRACE_BUDGET) { bb_trace_held++; return; }
  bb_trace_lines++;
  printf("COACHZ qmi: %s ch %u svc 0x%x cid %u type %u msg 0x%x txn %u len %u err 0x%x n %u t %u\n",
         dir, channel, service, cid, type, message, txn, n, error, count, bb_now_ms());
}
// A QMUX frame (I/F type 1, length, flags, service, client id, then the SDU).
static void bb_trace_frame(const char *dir, uint32_t channel, const uint8_t *frame, uint32_t len)
{
  if (len >= CBQ_HDR + 7u && frame[0] == 1u) bb_trace(dir, channel, frame[4], frame[5], frame + CBQ_HDR, len - CBQ_HDR);
}

#if CBD_SM8750_DATA
// bb_lock is held. Preserve complete startup entries when the buffer fills.
[[clang::noinline]] void bb_diag_buffer::append(const char *fmt, ...)
{
  char *next = text + used;
  const size_t room = capacity - used;
  const size_t separator = used ? 2u : 0u;
  if (room <= separator + 1u) return;

  va_list args;
  va_start(args, fmt);
  const int n = vsnprintf(next + separator, room - separator, fmt, args);
  va_end(args);
  if (n <= 0 || static_cast<size_t>(n) >= room - separator) {
    *next = '\0';
    return;
  }
  if (separator) {
    next[0] = ';';
    next[1] = ' ';
  }
  used += separator + static_cast<size_t>(n);
}

static bool bb_diag_take(unsigned &count, unsigned limit)
{
  if (count >= limit) return false;
  ++count;
  return true;
}

// The caller supplies a validated complete SDU. Inspect TLV headers only.
static void bb_fmt_tlv_tags(const uint8_t *sdu, uint32_t len, char *buf, size_t cap)
{
  if (!cap) return;
  buf[0] = '\0';
  size_t used = 0;
  for (uint32_t at = CBQ_SDU_HDR; at < len;) {
    const unsigned size = cbd_rd16(sdu + at + 1);
    const size_t room = cap - used;
    const int n = snprintf(buf + used, room, "%s%02x:%u", used ? "," : "",
                           static_cast<unsigned>(sdu[at]), size);
    if (n < 0 || static_cast<size_t>(n) >= room) {
      buf[used] = '\0'; // Keep only complete tag:length entries.
      return;
    }
    used += static_cast<size_t>(n);
    at += 3u + size;
  }
}

static void bb_radio_count(uint32_t &count)
{
  if (count < UINT32_MAX) ++count;
}

static void bb_radio_read_service(bb_radio_service &radio, const uint8_t *sdu, uint32_t size,
                                  unsigned status_tag, unsigned info_tag)
{
  uint32_t len = 0;
  if (const auto *v = cbd_find(sdu, size, status_tag, &len); v && len == 3u) {
    radio.srv = v[0];
    radio.true_srv = v[1];
    radio.pref = v[2];
  }
  if (const auto *v = cbd_find(sdu, size, info_tag, &len); v && len >= 2u) {
    if (v[0]) radio.dom = v[1];
    if (len >= 4u) radio.cap = v[2] ? v[3] : -1;
    if (len >= 6u && v[4]) radio.roam = v[5];
    if (len >= 8u && v[6]) radio.forb = v[7];
  }
}

[[clang::noinline]] static void bb_radio_sys_info(bb_radio_sub &radio, const uint8_t *sdu, uint32_t size,
                                                 bool response)
{
  bb_radio_count(response ? radio.nas4d_cnt : radio.nas4e_cnt);
  bb_fmt_tlv_tags(sdu, size, radio.nas4e_tags, sizeof radio.nas4e_tags);
  bb_radio_read_service(radio.lte, sdu, size, 0x14u, 0x19u);
  bb_radio_read_service(radio.nr, sdu, size, response ? 0x4au : 0x4cu, response ? 0x4bu : 0x4du);
  uint32_t len = 0;
  if (const auto *v = cbd_find(sdu, size, response ? 0x4eu : 0x50u, &len); v && len)
    radio.endc = v[0];
  if (const auto *v = cbd_find(sdu, size, response ? 0x4fu : 0x51u, &len); v && len)
    radio.dcnr = v[0];
}

[[clang::noinline]] static void bb_radio_n33_queued(unsigned sub, uint32_t size, int32_t mode, int32_t nr_req, int32_t nr_sent)
{
  auto &radio = bb_radio.sub[sub];
  bb_radio_count(radio.n33_tx);
  if (nr_req >= 0 || nr_req == -2 || nr_req == -3) {
    radio.n33_nr_req = nr_req;
    radio.n33_nr_sent = nr_sent;
  }
  uint32_t len = 0;
  if (const auto *v = cbd_find(bb_filtered, size, 0x18u, &len); v && len == 4u) {
    const uint32_t domain = cbd_rd32(v);
    radio.n33_dom = domain;
    if (radio.n33_domain_count < BB_RAD_DOMAIN_HISTORY_COUNT)
      radio.n33_domains[radio.n33_domain_count++] = domain;
  }
  if (mode >= 0) radio.n33_mode = mode;
  if (const auto *v = cbd_find(bb_filtered, size, 0x10u, &len); v && len == 1u)
    radio.n33_em = v[0];
  // Network Selection Preference also carries network identifiers. Read only its mode byte.
  if (const auto *v = cbd_find(bb_filtered, size, 0x16u, &len); v && len)
    radio.n33_ns = v[0];
  if (const auto *v = cbd_find(bb_filtered, size, CBM_NAS_TLV_CHANGE_DURATION, &len); v && len == 1u)
    radio.n33_dur = v[0];
  bb_fmt_tlv_tags(bb_filtered, size, radio.n33_tags, sizeof radio.n33_tags);
}

[[clang::noinline]] static void bb_fmt_radio_sub(unsigned sub, char (&out)[BB_RAD_SUB_CAPACITY])
{
  const auto &r = bb_radio.sub[sub];
  const auto &lte = r.lte, &nr = r.nr;
  char domains[BB_RAD_DOMAIN_HISTORY_CAPACITY] = {};
  size_t used = 0;
  for (unsigned i = 0; i < r.n33_domain_count; ++i)
    used += snprintf(domains + used, sizeof domains - used, "%s%u", i ? "," : "", r.n33_domains[i]);

  char sa[BB_RAD_SA_CAPACITY] = {};
  if (bb_qmux.mav25)
    snprintf(sa, sizeof sa, " nd=%d/%d/%d m33=%s%x m34=%s%x ims=%u",
             r.n33_nr_req, r.n33_nr_sent, r.n34_nr_dis,
             r.n33_mode < 0 ? "-" : "", static_cast<unsigned>(r.n33_mode < 0 ? 1 : r.n33_mode),
             r.n34_mode < 0 ? "-" : "", static_cast<unsigned>(r.n34_mode < 0 ? 1 : r.n34_mode),
             r.ims_fix);
  snprintf(out, sizeof out,
           "s%u(4e=%u 4d=%u lte=%d/%d/%d/%d/%d/%d/%d nr=%d/%d/%d/%d/%d/%d/%d dc=%d/%d"
           " 33=%u/%u/%d d=%lld m=%s%x e=%d n=%d dur=%d d=[%s] t=[%s] q=[%s]%s)",
           sub, r.nas4e_cnt, r.nas4d_cnt, lte.srv, lte.true_srv, lte.pref, lte.dom, lte.cap, lte.roam, lte.forb,
           nr.srv, nr.true_srv, nr.pref, nr.dom, nr.cap, nr.roam, nr.forb, r.endc, r.dcnr,
           r.n33_tx, r.n33_loc, r.n33_err, static_cast<long long>(r.n33_dom),
           r.n33_mode < 0 ? "-" : "", static_cast<unsigned>(r.n33_mode < 0 ? 1 : r.n33_mode),
           r.n33_em, r.n33_ns, r.n33_dur, domains, r.nas4e_tags, r.n33_tags, sa);
}

[[clang::noinline]] static void bb_log_uim_map(const cbm_uim_map &map, const uint8_t *sdu, uint32_t len)
{
  char tags[144];
  bb_fmt_tlv_tags(sdu, len, tags, sizeof tags);
  bb_diag_log.append("UIM6e s=%u sl=%u [%s]", map.session, map.slot, tags);
}

static int bb_dms_mode(const uint8_t *sdu, uint32_t len)
{
  uint32_t size = 0;
  const uint8_t *mode = cbd_find(sdu, len, 0x01, &size);
  return mode && size == 1u && (mode[0] <= 7u || mode[0] == 0xffu) ? mode[0] : -1;
}

[[clang::noinline]] static void bb_log_dms_request(const uint8_t *sdu, uint32_t len)
{
  char tags[144];
  bb_fmt_tlv_tags(sdu, len, tags, sizeof tags);
  bb_diag_log.append("DMS2e req op=%d [%s]", bb_dms_mode(sdu, len), tags);
}

static bool bb_wds_call_message(unsigned msg)
{
  return msg == CBP_START || msg == CBP_STOP || msg == CBP_STATUS || msg == CBP_SETTINGS;
}

[[clang::noinline]] static void bb_log_wds_request(unsigned msg,
    const uint8_t *sdu, uint32_t size, const uint8_t *filtered, uint32_t filtered_size)
{
  if (msg == 0x00afu) return;
  const bool call = bb_wds_call_message(msg);
  if (!bb_diag_take(call ? bb_wds_call_reqs : bb_wds_diag_reqs, call ? BB_WDS_CALL_DIAG_LIMIT : 12u))
    return;
  char raw[144], filt[144];
  const size_t tag_capacity = call ? BB_WDS_CALL_TAG_CAPACITY : sizeof raw;
  bb_fmt_tlv_tags(sdu, size, raw, tag_capacity);
  bb_fmt_tlv_tags(filtered, filtered_size, filt, tag_capacity);
  auto &log = call ? bb_wds_call_log : bb_diag_log;
  log.append("WDS%x req r=[%s] f=[%s]", msg, raw, filt);
}

static void bb_log_wds_response(unsigned msg, const char *direction, unsigned error)
{
  if (msg == 0x00afu) return;
  const bool call = bb_wds_call_message(msg);
  if (!bb_diag_take(call ? bb_wds_call_resps : bb_wds_diag_resps, call ? BB_WDS_CALL_DIAG_LIMIT : 12u))
    return;
  auto &log = call ? bb_wds_call_log : bb_diag_log;
  log.append("WDS%x %s e=%x", msg, direction, error);
}

static void bb_log_control_response(unsigned service, unsigned msg, const uint8_t *sdu, uint32_t len,
    uint32_t error)
{
  if (service == BB_SVC_DMS) {
    if (msg == 0x002du && bb_diag_take(bb_dms_get_replies, 3u)) {
      const int mode = error ? -1 : bb_dms_mode(sdu, len);
      uint32_t off_size = 0, hwr_size = 0;
      const uint8_t *off = mode == 3 ? cbd_find(sdu, len, 0x10, &off_size) : nullptr;
      const uint8_t *hwr = error ? nullptr : cbd_find(sdu, len, 0x11, &hwr_size);
      const int reason = off && off_size == 2u ? cbd_rd16(off) : -1;
      bb_diag_log.append("DMS2d op=%d off=%d hwr=%d e=%x", mode, reason <= 0x0f ? reason : -1,
                         hwr && hwr_size == 1u && hwr[0] <= 1u ? hwr[0] : -1, error);
    } else if (msg == 0x002eu && bb_diag_take(bb_dms_set_replies, 3u)) {
      bb_diag_log.append("DMS2e e=%x", error);
    }
  } else if (service == CBD_SVC_WDS) {
    bb_log_wds_response(msg, "r", error);
  }
}

[[clang::noinline]] static void bb_log_nas_request(unsigned msg, unsigned sub,
    const uint8_t *sdu, uint32_t size, const uint8_t *filtered, uint32_t filtered_size)
{
  char raw[144], filt[144];
  bb_fmt_tlv_tags(sdu, size, raw, sizeof raw);
  bb_fmt_tlv_tags(filtered, filtered_size, filt, sizeof filt);
  bb_diag_log.append("NAS%x req s=%u r=[%s] f=[%s]", msg, sub, raw, filt);
}

static int bb_nas_status(unsigned msg, const uint8_t *sdu, uint32_t len)
{
  uint32_t size = 0;
  if (msg == 0x0024u) {
    const uint8_t *serving = cbd_find(sdu, len, 0x01, &size);
    return serving && size >= 5u && size == 5u + serving[4] && serving[0] <= 4u ? serving[0] : -1;
  }
  // Only service-status TLVs. The Get System Info reply and System Info indication use different tags.
  const bool response = sdu[0] == CBQ_QMI_RESPONSE;
  if ((msg != 0x004du || !response) && (msg != 0x004eu || sdu[0] != CBQ_QMI_INDICATION)) return -1;
  const unsigned nr = response ? 0x4au : 0x4cu;
  const unsigned td = response ? 0x24u : 0x25u;
  const unsigned tags[] = { 0x14u, nr, td, 0x13u, 0x12u, 0x11u, 0x10u }; // LTE, NR5G, TD-SCDMA, WCDMA, GSM, HDR, CDMA
  for (const unsigned tag : tags) {
    const uint8_t *status = cbd_find(sdu, len, tag, &size);
    const unsigned expected_size = tag <= 0x11u ? 2u : 3u;
    if (status && size == expected_size && status[0] <= 4u) return status[0];
  }
  return -1;
}

// bb_lock is held. Count traffic for the full boot while keeping the startup sequence.
static void bb_fmt_qmi_top(char *out, size_t cap)
{
  const bb_qmi_top *selected[BB_QMI_TOP_REPORT];
  const unsigned count = bb_qmi_top_select(bb_qmi_tops, selected);
  size_t used = 0;
  for (unsigned i = 0; i < count; i++) {
    const auto &entry = *selected[i];
    const char *separator = used ? " " : "";
    const int n = entry.error
      ? snprintf(out + used, cap - used, "%s%c%x:%x/%u!%x=%u", separator, entry.dir, entry.svc, entry.msg,
                 entry.type, entry.error, entry.count)
      : snprintf(out + used, cap - used, "%s%c%x:%x/%u=%u", separator, entry.dir, entry.svc, entry.msg,
                 entry.type, entry.count);
    if (n < 0 || static_cast<size_t>(n) >= cap - used) break;
    used += static_cast<size_t>(n);
  }
  out[used] = '\0';
}

static int bb_fmt_qmi_token(char *out, size_t cap, const char *separator, char dir, uint32_t svc,
    uint32_t msg, uint32_t type, uint32_t error)
{
  return error ? snprintf(out, cap, "%s%c%x:%x/%u!%x", separator, dir, svc, msg, type, error)
               : snprintf(out, cap, "%s%c%x:%x/%u", separator, dir, svc, msg, type);
}

// bb_lock is held. The head is the next slot to overwrite.
static void bb_fmt_qmi_tail()
{
  size_t used = 0;
  const unsigned oldest = (bb_qmi_tail_head + BB_QMI_TAIL_ENTRIES - bb_qmi_tail_count) % BB_QMI_TAIL_ENTRIES;
  for (unsigned i = 0; i < bb_qmi_tail_count; i++) {
    const auto &entry = bb_qmi_tail[(oldest + i) % BB_QMI_TAIL_ENTRIES];
    const size_t room = sizeof bb_qmi_tail_text - used;
    const int n = bb_fmt_qmi_token(bb_qmi_tail_text + used, room, used ? " " : "",
                                   entry.dir, entry.svc, entry.msg, entry.type, entry.error);
    if (n < 0 || static_cast<size_t>(n) >= room) break;
    used += static_cast<size_t>(n);
  }
  bb_qmi_tail_text[used] = '\0';
}

static void bb_qmi_log_append(char dir, uint32_t svc, uint32_t msg, uint32_t type, uint32_t err)
{
  const bb_qmi_event event = { static_cast<uint16_t>(msg), static_cast<uint16_t>(err),
                              static_cast<uint8_t>(dir), static_cast<uint8_t>(svc), static_cast<uint8_t>(type) };
  if (!bb_tail_frozen) {
    bb_qmi_tail[bb_qmi_tail_head] = event;
    bb_qmi_tail_head = (bb_qmi_tail_head + 1u) % BB_QMI_TAIL_ENTRIES;
    if (bb_qmi_tail_count < BB_QMI_TAIL_ENTRIES) ++bb_qmi_tail_count;
  }
  bb_qmi_top_add(bb_qmi_tops, &bb_qmi_top_replace_next, event.dir, event.svc, event.msg, event.type, event.error);
  if (bb_qmi_log_len >= sizeof(bb_qmi_log) - 32) return;
  char *next = bb_qmi_log + bb_qmi_log_len;
  const size_t room = sizeof(bb_qmi_log) - bb_qmi_log_len;
  const int n = bb_fmt_qmi_token(next, room, "", dir, svc, msg, type, err);
  if (n > 0 && static_cast<size_t>(n) < room - 1u) {
    next[n] = ' ';
    next[n + 1] = '\0';
    bb_qmi_log_len += static_cast<uint32_t>(n + 1);
  } else *next = '\0';
}

static void bb_qmi_log_ctl_failure(const uint8_t *request, const uint8_t *reply)
{
  if (cbq_rd16(request + 2) != CBQ_CTL_GET_CLIENT_ID) return;

  uint32_t result_len = 0;
  const uint8_t *result = cbq_tlv(reply + CBQ_CTL_HDR, cbq_rd16(reply + 4), 0x02, &result_len);
  if (!result || result_len != 4u || !cbq_rd16(result)) return;

  uint32_t service_len = 0;
  const uint8_t *service = cbq_tlv(request + CBQ_CTL_HDR, cbq_rd16(request + 4), 0x01, &service_len);
  bb_qmi_log_append('C', service && service_len ? service[0] : 0u, CBQ_CTL_GET_CLIENT_ID,
                    CBQ_QMI_RESPONSE, cbq_rd16(result + 2));
}
#endif

static bool bb_push(uint32_t channel, const uint8_t *data, uint32_t len)
{
  if (channel == CBH_QMUX1 || channel == CBH_QMUX2) bb_trace_frame("to-host", channel == CBH_QMUX1 ? 1u : 2u, data, len);
  bb_channel *c = &bb_ch[channel];
  uint8_t *copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || c->count == BB_QUEUE) {
    if (copy) IOFreeData(copy, len);
    // Probe: which answer was lost (header fields only).
    if (c->frames_dropped < 32u)
      printf("COACHZ baseband: dropped frame for ABM on channel %u (%s, %u queued, %u bytes) svc 0x%x type %u msg 0x%x\n", channel,
             copy ? "queue full" : "no memory", c->count, len, len > 4 ? data[4] : 0u, len > CBQ_HDR ? data[CBQ_HDR] : 0u,
             len > CBQ_HDR + 4 ? (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8) : 0u);
    c->frames_dropped++;
    return false;
  }
  memcpy(copy, data, len);
  c->frames[(c->head + c->count++) % BB_QUEUE] = { len, copy };
  c->frames_out++;
  c->bytes_out += len;
  IOLockWakeup(bb_lock, c, false);
  if (c->reads_waiting && bb_complete_call) thread_call_enter(bb_complete_call);
  return true;
}

static void bb_push_local_reply(uint32_t channel, const uint8_t *frame, uint32_t len)
{
  if (!len) return;
#if CBD_SM8750_DATA
  const uint8_t *sdu = frame + CBQ_HDR;
  if (len >= CBQ_HDR + CBQ_SDU_HDR && sdu[0] == CBQ_QMI_RESPONSE) {
    const unsigned service = frame[4];
    const unsigned msg = cbd_rd16(sdu + 3);
    const unsigned error = cbd_error(sdu, len - CBQ_HDR);
    bb_qmi_log_append('L', service, msg, CBQ_QMI_REQUEST, error);
    if (service == CBD_SVC_WDS) bb_log_wds_response(msg, "l", error);
  }
#endif
  bb_push(channel, frame, len);
}

static bb_frame bb_pop(uint32_t channel)
{
  bb_channel *c = &bb_ch[channel];
  bb_frame f = { 0, nullptr };
  if (!c->count) return f;
  f = c->frames[c->head];
  c->head = (c->head + 1) % BB_QUEUE;
  c->count--;
  return f;
}

static void bb_flush(uint32_t channel)
{
  for (bb_frame f = bb_pop(channel); f.data; f = bb_pop(channel)) IOFreeData(f.data, f.len);
}

// A QMI message for the modem, sent by the Wi-Fi thread from coachz_baseband_poll.
static bool bb_queue_tx(uint32_t local_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t len)
{
  uint8_t *copy = len ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || bb_tx_count == BB_TX) {
    if (copy) IOFreeData(copy, len);
    bb_tx_dropped++;
    return false;
  }
  memcpy(copy, data, len);
  bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = { local_port, node, port, len, copy };
#if CBD_SM8750_DATA
  if (bb_qmux.mav25 && cbn_port(local_port) && len >= CBQ_SDU_HDR && data[0] == CBQ_QMI_REQUEST)
    bb_qmi_log_append('H', CBD_SVC_NAS, cbd_rd16(data + 3), CBQ_QMI_REQUEST, 0);
#endif
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].used) {
    const auto &client = bb_qmux.client[slot];
#if CBD_SM8750_DATA
    if (len >= CBQ_SDU_HDR && data[0] == CBQ_QMI_REQUEST)
      bb_qmi_log_append('H', client.service, cbd_rd16(data + 3), CBQ_QMI_REQUEST, 0);
#endif
    if (client.channel == CBQ_INTERNAL)
      bb_trace("int-tx", 0, client.service, client.cid, data, len);
  }
  return true;
}

// BBUEUR13Loader pushes the SBL with SendImage on pbl, frees that transport, opens sahara and waits 40 s for the loaded SBL's HELLO there. So the
// HELLO goes out when sahara opens after a SendImage.
static bool bb_boot_image_sent;

static void bb_sahara_restart(void)
{
  struct cbs_out o;
  bb_flush(CBH_SAHARA);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
  cbs_start(&bb_sahara, &o);
  for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
  printf("COACHZ baseband: sahara hello\n");
}

static void bb_private_note(uint32_t service, uint32_t message)
{
  const uint32_t key = service << 16 | (message & 0xffff);
  for (uint32_t i = 0; i < bb_private_count; i++)
    if (bb_private_seen[i] == key) return;
  if (bb_private_count < 64) bb_private_seen[bb_private_count++] = key;
  printf("COACHZ baseband: private QMI service 0x%x message 0x%x answered not supported\n", service, message);
}

// ------------------------------------------------------------------ data port setup (bb_lock held)
static bool bb_data_ready(void)
{
  return bb_data.step == CBD_DONE && !bb_data.dpm_error && cbd_wda_usable(&bb_data);
}

static void bb_data_step(void)
{
  uint8_t sdu[128];
  uint32_t service = 0;
  const uint32_t n = cbd_next(&bb_data, sdu, sizeof sdu, &service);
  if (!n) {
    printf("COACHZ baseband: data port: DPM open %s 0x%x; WDA set data format error 0x%x, link %d, uplink %d, downlink %d (asked %u), %d datagrams, %d bytes\n",
           !bb_data.has_dpm ? "skipped" : bb_data.dpm_error ? "failed" : "succeeded",
           bb_data.dpm_error, bb_data.wda_error, (int)bb_data.llp, (int)bb_data.ul_dap,
           (int)bb_data.dl_dap, cbd_daps[bb_data.dap_index], (int)bb_data.dl_datagrams, (int)bb_data.dl_size);
    return;
  }
  int *slot = &bb_data_slot[service == CBD_SVC_DPM ? 0 : 1];
  if (*slot < 0) *slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, service);
  const struct cbq_server *server = cbq_server_find(&bb_qmux, service);
  if (*slot < 0 || !server) {
    printf("COACHZ baseband: data port: no client for service %u\n", service);
    bb_data.step = CBD_DONE;
    return;
  }
  if (!bb_queue_tx(CBQ_PORT_BASE + (uint32_t)*slot, server->node, server->port, sdu, n)) {
    bb_data.step = CBD_DONE;
    return;
  }
#if CBD_SM8750_DATA
  bb_data_sent_at = bb_now_ms();
#endif
}

static void bb_data_start(void)
{
  if (bb_data.step != CBD_IDLE) return;
  bb_data.has_dpm = cbq_server_find(&bb_qmux, CBD_SVC_DPM) != nullptr;
  bb_data.has_wda = cbq_server_find(&bb_qmux, CBD_SVC_WDA) != nullptr;
  bb_data_step();
}

#if CBD_SM8750_DATA
static void bb_nas_reset();
static void bb_data_reset(void)
{
  bb_data_resets_cnt++;
  const uint32_t txn = bb_data.txn;
  bb_data = {};
  bb_data.txn = txn;
  bb_wda_reply_size = 0;
}

static void bb_local_reply(uint32_t, const struct cbq_result &, const uint8_t *, uint32_t);

static bool bb_data_gate(const struct cbq_result &r, const uint8_t *sdu)
{
  const uint32_t message = cbd_rd16(sdu + 3);
  const bool set_format = r.service == CBD_SVC_WDA && message == CBD_WDA_SET_DATA_FORMAT;
  const bool needs_ipa = set_format ||
    (r.service == CBD_SVC_QOS && message == CBD_QOS_BIND_DATA_PORT) ||
    (r.service == CBD_SVC_WDS && (message == CBD_WDS_BIND_MUX_DATA_PORT || message == CBP_START));
  if (!needs_ipa) return false;

  const uint32_t channel = r.channel ? CBH_QMUX2 : CBH_QMUX1;
  if (bb_data_ready()) {
    if (!set_format) return false;
    // WDA controls the shared IPA port. Return the modem's accepted format to each
    // host client using its transaction, keeping the wire and data plane in sync.
    if (bb_wda_reply_size) {
      cbq_frame_header(bb_out, bb_wda_reply_size, r.service, r.cid);
      memcpy(bb_out + CBQ_HDR, bb_wda_reply, bb_wda_reply_size);
      cbd_wr16(bb_out + CBQ_HDR + 1, cbd_rd16(sdu + 1));
      bb_push_local_reply(channel, bb_out, CBQ_HDR + bb_wda_reply_size);
    } else bb_local_reply(channel, r, sdu, CBE_ERR_DEVICE_IN_USE);
    return true;
  }

  const uint32_t now = bb_now_ms();
  if (bb_data.step == CBD_DONE && bb_data_link_ready && now - bb_data_sent_at >= 3000u) {
    if (bb_data.dpm_error) bb_data_reset();
    else {
      // Retry format negotiation on demand, retaining the successfully opened port.
      bb_data.step = CBD_DPM;
      bb_data_step();
    }
  }
  if (bb_data.step != CBD_DONE && bb_data_held_count < BB_TX) {
    auto *copy = static_cast<uint8_t *>(IOMallocData(r.len));
    if (copy) {
      memcpy(copy, sdu, r.len);
      bb_data_held[bb_data_held_count++] = { r, copy, now };
      return true;
    }
  }
  bb_local_reply(channel, r, sdu, CBE_ERR_DEVICE_IN_USE);
  return true;
}
#endif

// bb_lock held. Validate the WDS owner of each client slot before using its state.
static void bb_pdp_active(uint32_t (&active)[CBP_INTERFACES])
{
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; i++) {
    const auto &client = bb_qmux.client[i];
    const auto &pdp = bb_pdp_clients[i];
    if (client.used && client.service == CBD_SVC_WDS && pdp.active && cbp_mux_ok(pdp.mux) &&
        bb_pdp_owners[i] == (1u + client.cid + (uint32_t(client.channel) << 8)))
      active[pdp.mux - 1u] |= cbp_family_bit(pdp.family);
  }
  for (uint32_t i = 0; i < CBP_INTERFACES; i++)
    if (!(active[i] & cbp_family_bit(6))) bb_pdp_dad[i] = {};
}

// bb_lock held. Only count indications accepted by the host queue.
static bool bb_pdp_push_dad(uint32_t channel, uint8_t cid, const uint8_t target[16])
{
  uint8_t frame[CBP_DAD_FRAME_SIZE];
  const uint32_t len = cbp_build_dad_complete(cid, target, frame, sizeof frame);
  if (!len || !bb_push(channel, frame, len)) return false;
#if CBD_SM8750_DATA
  bb_qmi_log_append('L', CBD_SVC_WDS, CBP_DAD_COMPLETE_IND, CBQ_QMI_INDICATION, 0);
#endif
  if (bb_dad_5561_tx != UINT32_MAX) bb_dad_5561_tx++;
  return true;
}

// Called by PDP polling after it has released bb_pdp_lock.
static void bb_pdp_notify_ipv6_dad(uint32_t mux_id, const uint8_t target[16])
{
  if (!cbp_mux_ok(mux_id) || !cbp_ipv6_global_unicast(target)) return;
  IOLockLock(bb_lock);
  uint32_t active[CBP_INTERFACES] = {};
  if (bb_qmux.mav25) bb_pdp_active(active);
  if (!(active[mux_id - 1u] & cbp_family_bit(6))) {
    IOLockUnlock(bb_lock);
    return;
  }

  cbp_dad_record(&bb_pdp_dad[mux_id - 1u], target);
  [[maybe_unused]] uint32_t sent = 0;
  for (uint32_t s = 0; s < CBQ_MAX_CLIENTS; s++) {
    const auto &client = bb_qmux.client[s];
    const auto &pdp = bb_pdp_clients[s];
    if (client.used && client.service == CBD_SVC_WDS && pdp.active && pdp.mux == mux_id && pdp.family == 6 &&
        bb_pdp_owners[s] == (1u + client.cid + (uint32_t(client.channel) << 8)) &&
        bb_pdp_push_dad(client.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, client.cid, target))
      sent++;
  }
#if CBD_SM8750_DATA
  const bool log = sent && bb_diag_take(bb_dad_log_count, 8u);
#endif
  IOLockUnlock(bb_lock);
#if CBD_SM8750_DATA
  if (log) kprintf("XGPU XBB DAD mux=%u sent=%u\n", mux_id, sent);
#endif
}

// CommCenter owns WDS, addresses and DNS. Observe wire lifecycle and field presence.
static void bb_pdp_note(uint32_t local_port, uint32_t cid, uint32_t channel, const uint8_t *sdu, uint32_t n)
{
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot >= CBQ_MAX_CLIENTS || !cbd_sdu_ok(sdu, n)) return;
  const uint32_t owner = 1u + cid + (channel << 8);
  if (bb_pdp_owners[slot] != owner) {
    bzero(&bb_pdp_clients[slot], sizeof bb_pdp_clients[slot]);
    bb_pdp_clients[slot].family = 4; // WDS default family, overridden by Set IP Family or Start Network
    bb_pdp_owners[slot] = owner;
  }
  cbp_client &c = bb_pdp_clients[slot];
  const uint32_t message = cbd_rd16(sdu + 3);
  const uint32_t error = sdu[0] == 2 ? cbd_error(sdu, n) : 0;
  const uint32_t ipv6_mux = c.active && c.family == 6 ? c.mux : 0;
  const bool observed = cbp_observe(&c, sdu, n);
  if (ipv6_mux && (!c.active || c.family != 6 || c.mux != ipv6_mux)) {
    uint32_t active[CBP_INTERFACES] = {};
    bb_pdp_active(active);
  }
  const bool start_failed = message == CBP_START && error && error != CBP_ERR_NO_EFFECT;
  const bool disconnected = sdu[0] == 4 && message == CBP_STATUS && !c.active;
#if CBD_SM8750_DATA
  const bool log_event = bb_wds_diag_events < 32u && (observed || start_failed || (sdu[0] == 2 && error));
  if (log_event) {
    bb_wds_diag_events++;
    kprintf("XGPU XBB WDS t=%u msg=0x%x mux=%u fam=%u act=%u err=0x%x mask=0x%x\n",
      sdu[0], message, c.mux, c.family, c.active, error, c.settings);
  }
#endif
  if (observed)
    printf("COACHZ pdp: WDS type %u message 0x%x txn %u mux %u family %u active %u error %u settings-mask 0x%x\n",
      sdu[0], message, cbd_rd16(sdu + 1), c.mux, c.family, c.active, error, c.settings);
  if (start_failed || disconnected) {
    // libqmi WDS 0x20 responses and 0x22 indications use the same call-end TLVs.
    uint32_t reason_size = 0, verbose_size = 0;
    const uint8_t *reason = cbd_find(sdu, n, 0x10, &reason_size);
    const uint8_t *verbose = cbd_find(sdu, n, 0x11, &verbose_size);
    const bool has_reason = reason && reason_size == 2u;
    const bool has_verbose = verbose && verbose_size == 4u;
    const uint32_t reason_code = has_reason ? cbd_rd16(reason) : 0u;
    const uint32_t verbose_type = has_verbose ? cbd_rd16(verbose) : 0u;
    const int verbose_code = has_verbose ? static_cast<int16_t>(cbd_rd16(verbose + 2)) : 0;
    printf("COACHZ pdp: %s cid %u channel %u mux %u family %u reason-present %u reason %u verbose-present %u type %u code %d\n",
      start_failed ? "start failed" : "disconnected", cid, channel, c.mux, c.family, has_reason, reason_code,
      has_verbose, verbose_type, verbose_code);
#if CBD_SM8750_DATA
    if (log_event)
      kprintf("XGPU XBB PDP %s mux=%u fam=%u rsn=%u vt=%u vc=%d\n",
        start_failed ? "fail" : "disc", c.mux, c.family, reason_code, verbose_type, verbose_code);
#endif
  }
}

static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu);

// A request for the modem, with the data port named as this modem has it.
static bool bb_to_modem(const struct cbq_result &r, const uint8_t *sdu)
{
#if CBD_SM8750_DATA
  if (bb_data_gate(r, sdu)) return true;
#endif
  if (r.service == CBD_SVC_WDS) bb_pdp_note(r.local_port, r.cid, r.channel, sdu, r.len);
  bb_sim_request(r, sdu);
  if (r.service == CBE_SVC_UIM && bb_esim.route_failed) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_INTERNAL, nullptr, 0, bb_out, sizeof bb_out);
    bb_push_local_reply(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return false;
  }
  if (r.service == CBE_SVC_UIM && bb_esim_in && bb_esim_resp &&
      (bb_esim.freeze || (!bb_esim.slots.known && r.len >= 7 && cbd_rd16(sdu + 3) == CBE_UIM_GET_CARD_STATUS))) {
    uint8_t *copy = bb_uim_count < BB_TX ? static_cast<uint8_t *>(IOMallocData(r.len)) : nullptr;
    if (copy) {
      memcpy(copy, sdu, r.len);
      const uint32_t slot = (bb_uim_head + bb_uim_count++) % BB_TX;
      bb_uim_held[slot] = { r.local_port, r.node, r.port, r.len, copy };
      bb_uim_cid[slot] = r.cid;
    } else {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_DEVICE_IN_USE, nullptr, 0, bb_out, sizeof bb_out);
      bb_push_local_reply(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    }
    return copy != nullptr;
  }
  if (bb_qmux.mav25 && !CBD_SM8750_DATA)
    return bb_queue_tx(r.local_port, r.node, r.port, sdu, r.len);
  const struct cbd_fix f = cbd_endpoint_fix(r.service, sdu, r.len, bb_fix, sizeof bb_fix);
  if (!f.len) return bb_queue_tx(r.local_port, r.node, r.port, sdu, r.len);
  if (bb_endpoint_fixes++ < 8) {
    const uint32_t message = cbd_rd16(sdu + 3);
    printf("COACHZ baseband: data port: service %u message 0x%x endpoint %u/%u %s %u/%u\n", r.service, message,
           f.before_type, f.before_interface, f.inserted ? "added as" : "now", CBD_EP_EMBEDDED, CBD_EP_INTERFACE);
#if CBD_SM8750_DATA
    kprintf("XGPU XBB EPFIX svc=%u msg=0x%x %u/%u->%u/%u\n", r.service, message,
           f.before_type, f.before_interface, CBD_EP_EMBEDDED, CBD_EP_INTERFACE);
#endif
  }
  return bb_queue_tx(r.local_port, r.node, r.port, bb_fix, f.len);
}

#if CBD_SM8750_DATA
static void bb_data_poll(bool link_ready)
{
  if (bb_data_link_ready && !link_ready) {
    bb_data_reset();
    bzero(bb_pdp_clients, sizeof bb_pdp_clients);
    bzero(bb_pdp_owners, sizeof bb_pdp_owners);
    bzero(bb_pdp_dad, sizeof bb_pdp_dad);
  }
  bb_data_link_ready = link_ready;
  const uint32_t now = bb_now_ms();

  if (link_ready && bb_data.step == CBD_IDLE &&
      cbq_server_find(&bb_qmux, CBD_SVC_DPM) && cbq_server_find(&bb_qmux, CBD_SVC_WDA)) bb_data_start();

  if ((bb_data.step == CBD_DPM || bb_data.step == CBD_WDA) && now - bb_data_sent_at >= 3000u) {
    if (bb_data.step == CBD_DPM) {
      bb_data.step = CBD_DONE;
      printf("COACHZ baseband: data port: DPM open timed out\n");
    } else {
      bb_data.wda_error = 0xffffu;
      bb_data_step();
    }
  }

  const bool configured = bb_data_ready();
  uint32_t count = 0;
  for (uint32_t i = 0; i < bb_data_held_count; i++) {
    auto request = bb_data_held[i];
    auto &r = request.route;
    const auto &client = bb_qmux.client[r.local_port - CBQ_PORT_BASE];
    const auto *server = cbq_server_find(&bb_qmux, r.service);
    if (client.used && client.service == r.service && client.channel == r.channel && client.cid == r.cid) {
      if (configured && server && bb_tx_count < BB_TX) {
        r.node = server->node;
        r.port = server->port;
        bb_to_modem(r, request.sdu);
      } else if ((bb_data.step == CBD_DONE && !configured) || now - request.held_at >= 10000u) {
        bb_local_reply(r.channel ? CBH_QMUX2 : CBH_QMUX1, r, request.sdu, CBE_ERR_DEVICE_IN_USE);
      } else {
        bb_data_held[count++] = request;
        continue;
      }
    }
    IOFreeData(request.sdu, r.len);
  }
  bb_data_held_count = count;
}
#endif

// eSIM control runs on the same QRTR owner as the other QMI traffic (bb_lock held).
// Only explicit VINYL commands may switch slots or send an APDU. Idle discovery reads slot status.
static void bb_esim_step(void)
{
  if (!bb_esim_in || !bb_esim_resp) return;
  const struct cbq_server *server = cbq_server_find(&bb_qmux, CBE_SVC_UIM);
  if (!server) return;
  if (bb_uim_slot < 0) bb_uim_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBE_SVC_UIM);
  if (bb_uim_slot < 0) return;
  const uint32_t now = bb_now_ms();
  while (!bb_esim.freeze && !bb_esim.route_failed && (bb_esim.slots.known || (bb_esim.step == CBE_S_IDLE && bb_esim.txn)) &&
         bb_uim_count && bb_tx_count < BB_TX) {
    bb_tx &held = bb_uim_held[bb_uim_head];
    const uint32_t index = held.local_port - CBQ_PORT_BASE;
    if (index < CBQ_MAX_CLIENTS && bb_qmux.client[index].used && bb_qmux.client[index].service == CBE_SVC_UIM &&
        bb_qmux.client[index].cid == bb_uim_cid[bb_uim_head]) {
      bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = held;
    } else IOFreeData(held.data, held.len);
    bb_uim_head = (bb_uim_head + 1) % BB_TX; bb_uim_count--;
  }
  for (uint32_t i = 0; i < CBE_JOBS; i++) {
    struct cbe_job *j = &bb_esim.job[i];
    if (j->state && cbq_client_find(&bb_qmux, j->channel, CBE_SVC_VINYL, j->cid) < 0) {
      if ((int)i == bb_esim.active) cbe_finish(&bb_esim, 1, CBE_R_INACTIVE, 0, now);
      else j->state = CBE_J_FREE;
    }
  }
  if (bb_esim.session && bb_esim.active < 0 &&
      cbq_client_find(&bb_qmux, bb_esim.session_channel, CBE_SVC_VINYL, bb_esim.session_cid) < 0)
    cbe_session_release(&bb_esim, now, 2);
  cbe_tick(&bb_esim, now);
  if (bb_esim.req_len) {
    const uint32_t queued = bb_tx_count;
    bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_uim_slot, server->node, server->port, bb_esim.req, bb_esim.req_len);
    if (bb_tx_count != queued) bb_esim.req_len = 0;
  }
  for (uint32_t i = 0; i < 4 && bb_esim.done_pending; i++) {
    const struct cbe_job *done = &bb_esim.done;
    if (cbq_client_find(&bb_qmux, done->channel, CBE_SVC_VINYL, done->cid) < 0) {
      if (bb_esim.step == CBE_S_IDLE) bb_esim.done_pending = 0;
      break;
    }
    const uint32_t channel = done->channel ? CBH_QMUX2 : CBH_QMUX1;
    if (bb_ch[channel].count == BB_QUEUE) break;
    const uint32_t chunk = bb_esim.done_chunk, pending = bb_esim.done_pending, queued = bb_ch[channel].count;
    uint8_t qmux = 0;
    const uint32_t n = cbe_output(&bb_esim, &qmux, bb_out, sizeof bb_out);
    if (!n) break;
    bb_push_local_reply(channel, bb_out, n);
    if (bb_ch[channel].count == queued) { bb_esim.done_chunk = chunk; bb_esim.done_pending = (uint8_t)pending; break; }
  }
  struct cbe_event event;
  while (cbe_take_event(&bb_esim, &event))
    printf("COACHZ baseband: esim event %u a%u b%u c%u d%u e%u\n", event.kind, event.a, event.b, event.c, event.d, event.e);
}

// The BSP subscription is retained until its client releases the ID. SIM identities are used only on the wire.
static struct cbm_sim_identity bb_sim_identity[CBM_SIM_SLOTS];
static uint8_t bb_act_known, bb_act_channel, bb_act_cid;
static void bb_activation_indicate(void)
{
  if (!bb_act_known) return;
  if (cbq_client_find(&bb_qmux, bb_act_channel == CBH_QMUX2, CBD_SVC_BSP, bb_act_cid) < 0) {
    bb_act_known = 0;
    return;
  }
  uint8_t tlvs[128];
  const auto &sim = bb_sim_identity[0];
  const uint32_t t = bb_qmux.mav25 ? cbm_activation(bb_sim_identity, bb_cards.present_mask, tlvs, sizeof tlvs) :
    cbd_activation_state(tlvs, sizeof tlvs, sim.iccid_known ? sim.iccid : nullptr, sim.imsi_known ? sim.imsi : nullptr);
  const uint32_t n = cbq_private_indication(CBD_BSP_ACTIVATION_REGISTER, CBD_SVC_BSP, bb_act_cid, tlvs, t, bb_out, sizeof bb_out);
  if (n) bb_push(bb_act_channel, bb_out, n);
}

// CommCenter's own EF_ICCID and EF_IMSI reads: the request's client, transaction and file, so the answer can be recognized. Never logged.
struct bb_sim_read { uint8_t used, channel, cid, slot; uint16_t txn, file; };
static bb_sim_read bb_sim_reads[8];
static uint32_t bb_sim_next;

static void bb_clear_sim_state()
{
  bzero(&bb_cards, sizeof bb_cards);
  bzero(bb_sim_identity, sizeof bb_sim_identity);
  bzero(bb_sim_reads, sizeof bb_sim_reads);
  bzero(bb_provision_slot, sizeof bb_provision_slot);
  bb_provision_sent = 0;
  bb_uim_map_seen = 0;
}
static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != CBD_SVC_UIM) return;
  const uint32_t file = cbd_uim_read_file(sdu, r.len);
  if (file != CBD_EF_ICCID && file != CBD_EF_IMSI) return;
  const uint8_t slot = bb_qmux.mav25 ? static_cast<uint8_t>(cbm_sim_slot(sdu, r.len)) : 0;
  bb_sim_reads[bb_sim_next++ % 8] = { 1, r.channel, r.cid, slot, cbd_rd16(sdu + 1), (uint16_t)file };
}
static void bb_sim_answer(const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  if (r.service != CBD_SVC_UIM || n < 7u || sdu[0] != 2u || cbd_rd16(sdu + 3) != CBD_UIM_READ_TRANSPARENT) return;
  for (auto &q : bb_sim_reads) {
    if (!q.used || q.channel != r.channel || q.cid != r.cid || q.txn != cbd_rd16(sdu + 1)) continue;
    q.used = 0;
    uint8_t ef[16], value[CBD_ICCID_BYTES];
    const uint32_t len = cbd_uim_read_content(sdu, n, ef, sizeof ef);
    const bool iccid = q.file == CBD_EF_ICCID;
    if (iccid ? !cbd_iccid_from_ef(ef, len, value) : !cbd_imsi_from_ef(ef, len, value)) return;
    auto &sim = bb_sim_identity[q.slot];
    uint8_t *have = iccid ? sim.iccid : sim.imsi, *known = iccid ? &sim.iccid_known : &sim.imsi_known;
    const uint32_t size = iccid ? CBD_ICCID_BYTES : CBD_IMSI_BYTES;
    if (*known && !memcmp(value, have, size)) return;
    memcpy(have, value, size); *known = 1;
    printf("COACHZ baseband: slot %u %s read from the card, activation indication %s\n", q.slot + 1u,
           iccid ? "ICCID" : "IMSI", bb_act_known ? "updated" : "waits for registration");
    bb_activation_indicate();
#if CBD_SM8750_DATA
    if (bb_diag_take(bb_act_events, 4u)) {
      const auto &s1 = bb_sim_identity[0], &s2 = bb_sim_identity[1];
      bb_diag_log.append("ACT s1=%u/%u s2=%u/%u", unsigned(s1.iccid_known != 0), unsigned(s1.imsi_known != 0),
                         unsigned(s2.iccid_known != 0), unsigned(s2.imsi_known != 0));
    }
#endif
    return;
  }
}

// A private request the bridge answers itself: 1 when it did.
static int bb_private_answer(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu)
{
  const uint32_t message = (uint32_t)(sdu[3] | sdu[4] << 8);
  if (!bb_qmux.mav25 && r.service == CBE_SVC_VINYL) {
    const uint32_t n = bb_esim_in && bb_esim_resp ?
      cbe_host(&bb_esim, r.channel, r.cid, sdu, r.len, bb_out, sizeof bb_out, bb_now_ms()) :
      cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_NO_MEMORY, nullptr, 0, bb_out, sizeof bb_out);
    if (!n) return 0;
    if (n != CBE_DEFERRED) bb_push_local_reply(channel, bb_out, n);
    return 1;
  }
  // Carrier bundle files (coachz_bb_data.h): accepted and dropped, each segment acknowledged with the next segment number.
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SEND_FILE) {
    struct cbd_file_segment f;
    if (!cbd_bsp_file_segment(sdu, r.len, &f)) return 0;
    uint8_t tlvs[8];
    const uint32_t t = cbd_bsp_file_answer(&f, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    bb_push_local_reply(channel, bb_out, n);
    if (f.segment + 1u == f.count) {
      // The file is complete: report it received as an Apple modem does (FileTransferStatus), or CommCenter times out after 22 s.
      uint8_t done[12];
      const uint32_t d = cbd_bsp_file_done(&f, done, sizeof done);
      const uint32_t m = cbq_private_indication(CBD_BSP_FILE_TRANSFER_STATUS, r.service, r.cid, done, d, bb_out, sizeof bb_out);
      if (m) bb_push(channel, bb_out, m);
      printf("COACHZ baseband: carrier file type %u taken (%u segments, last %u bytes), dropped, transfer status sent\n", f.type, f.count, f.bytes);
    }
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_CHIP_INFO) {
    uint8_t tlvs[24];
    const uint32_t t = bb_qmux.mav25 ? cbm_chip_info(tlvs, sizeof tlvs) :
      cbd_bsp_chip_info(CBS_CHIP_ID, CBS_SERIAL, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    bb_push_local_reply(channel, bb_out, n);
    return 1;
  }
  if ((r.service == CBD_SVC_BSP && message == CBD_BSP_SET_CONFIG) ||
      (bb_qmux.mav25 && cbm_private_ok(r.service, message))) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    bb_push_local_reply(channel, bb_out, n);
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_ACTIVATION_REGISTER) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, 0, 0, bb_out, sizeof bb_out);
    bb_push_local_reply(channel, bb_out, n);
    bb_act_known = 1; bb_act_channel = (uint8_t)channel; bb_act_cid = r.cid;
    bb_activation_indicate();
    if (bb_activations++ < 4)
      printf("COACHZ baseband: activation register answered, SIM present mask 0x%x\n", bb_cards.present_mask);
    return 1;
  }
  return 0;
}

static void bb_provision_role(const cbq_server &server, unsigned role)
{
  if (!bb_provision_slot[role] || (bb_provision_sent & (1u << role)) || bb_tx_count == BB_TX) return;
  uint8_t sdu[49];
  const uint16_t txn = bb_provision_txn + 1u;
  const uint8_t session = static_cast<uint8_t>(role * 2u);
  const uint8_t slot = bb_provision_slot[role];
  const uint32_t n = cbm_uim_provision(&bb_cards, slot, session, txn, sdu, sizeof sdu);
  if (!n) return;
  if (bb_uim_slot < 0) bb_uim_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBD_SVC_UIM);
  if (bb_uim_slot < 0) return;
  if (bb_queue_tx(CBQ_PORT_BASE + static_cast<uint32_t>(bb_uim_slot), server.node, server.port, sdu, n)) {
    bb_provision_txn = txn;
    bb_provision_sent |= 1u << role;
#if CBD_SM8750_DATA
    if (bb_diag_take(bb_uim_prov_events, 4u)) bb_diag_log.append("UIM38 sl=%u ses=%u", slot, session);
#endif
  }
}

static void bb_provision_step()
{
  const auto *server = cbq_server_find(&bb_qmux, CBD_SVC_UIM);
  if (!server || bb_tx_count == BB_TX) return;
  for (unsigned role = 0; role < CBM_SIM_SLOTS; role++) bb_provision_role(*server, role);

  if (!bb_uim_map_seen) return;
  for (unsigned role = 0; role < CBM_SIM_SLOTS; role++) {
    const uint8_t slot = cbm_uim_fallback_slot(&bb_cards, bb_provision_slot, bb_provision_sent, role);
    if (!slot) continue;
    bb_provision_slot[role] = slot;
    bb_provision_role(*server, role);
  }
}

static void bb_local_reply(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu, uint32_t error)
{
  bb_stats.private_requests++;
  const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, error, nullptr, 0, bb_out, sizeof bb_out);
  bb_push_local_reply(channel, bb_out, n);
}

static void bb_mav25_request(uint32_t channel, struct cbq_result r, const uint8_t *sdu)
{
  const uint16_t message = cbd_rd16(sdu + 3);
  const auto policy = cbm_request(r.service, message);
  const int apple_enable_nr = (r.service == CBD_SVC_NAS && message == CBM_NAS_SET_SYS_SEL_PREF) ?
    cbm_nas_apple_enable_nr(sdu, r.len) : -1;
  uint32_t len = cbm_filter(r.service, sdu, r.len, bb_filtered, sizeof bb_filtered);
#if CBD_SM8750_DATA
  if (r.service == CBD_SVC_WDS && r.channel != CBQ_INTERNAL)
    bb_log_wds_request(message, sdu, len ? r.len : 0u, bb_filtered, len);
#endif
  // UIM map acknowledgements also cover malformed TLVs. A zero length disables TLV parsing.
  if (!len && policy != CBM_MAP_SESSION) {
    bb_local_reply(channel, r, sdu, CBQ_ERR_MALFORMED_MESSAGE);
    return;
  }
  switch (policy) {
  case CBM_OK:
    bb_local_reply(channel, r, sdu, 0);
    return;
  case CBM_NAS_UAC_OK: {
    uint8_t tlv[7];
    const uint32_t tlv_len = cbd_tlv_u32(tlv, sizeof tlv, 0x11, 1u);
    bb_stats.private_requests++;
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlv, tlv_len, bb_out, sizeof bb_out);
    bb_push_local_reply(channel, bb_out, n);
    return;
  }
  case CBM_UNSUPPORTED:
    bb_local_reply(channel, r, sdu, CBQ_ERR_NOT_SUPPORTED);
    return;
  case CBM_MAP_SESSION: {
    const auto map = cbm_uim_map_session(sdu, len);
#if CBD_SM8750_DATA
    if (bb_diag_take(bb_uim_map_events, 6u)) bb_log_uim_map(map, sdu, len);
#endif
    bb_local_reply(channel, r, sdu, 0);
    bb_uim_map_seen = 1;
    if ((map.session == 0u || map.session == 2u) && map.slot >= 1u && map.slot <= CBM_SIM_SLOTS)
      bb_provision_slot[map.session / 2u] = map.slot;
    bb_provision_step();
    return;
  }
  case CBM_MODIFY_PROFILE: {
    uint32_t size = 0;
    const uint8_t *profile = cbd_find(bb_filtered, len, 0x01, &size);
    if (!profile || size != 2u) {
      bb_local_reply(channel, r, sdu, CBQ_ERR_NOT_SUPPORTED);
      return;
    }
    auto &pending = bb_profiles[r.local_port - CBQ_PORT_BASE];
    const uint32_t now = bb_now_ms();
    if (pending.pending && pending.cid == r.cid && pending.channel == r.channel && now - pending.sent_at < 30000u) {
      bb_local_reply(channel, r, sdu, CBE_ERR_DEVICE_IN_USE);
      return;
    }
    cbd_wr16(bb_filtered + 3, CBM_WDS_MODIFY_PROFILE);
    if (!bb_queue_tx(r.local_port, r.node, r.port, bb_filtered, len)) {
      bb_local_reply(channel, r, sdu, CBE_ERR_DEVICE_IN_USE);
      return;
    }
    pending = { now, cbd_rd16(sdu + 1), r.cid, r.channel, 1 };
    return;
  }
  case CBM_FORWARD:
    break;
  }
  if (r.service == CBD_SVC_NAS && (message == CBM_NAS_SET_SYS_SEL_PREF || message == 0x0003u) &&
      len == CBQ_SDU_HDR && r.len > CBQ_SDU_HDR &&
      (apple_enable_nr < 0 || !CBD_SM8750_DATA || r.channel == CBQ_INTERNAL)) {
#if CBD_SM8750_DATA
    if (r.channel != CBQ_INTERNAL) {
      const auto &client = bb_nas.client[r.local_port - CBQ_PORT_BASE];
      const unsigned sub = client.bound && client.sub < CBQ_NAS_POOL_SUBS ? client.sub : 0;
      if (message == CBM_NAS_SET_SYS_SEL_PREF) bb_radio_count(bb_radio.sub[sub].n33_loc);
      if (bb_diag_take(bb_nas_config_requests[message == CBM_NAS_SET_SYS_SEL_PREF], 4u))
        bb_log_nas_request(message, sub, sdu, r.len, bb_filtered, len);
    }
#endif
    bb_local_reply(channel, r, sdu, 0);
    return;
  }
#if CBD_SM8750_DATA
  if (r.service == CBD_SVC_NAS && r.channel != CBQ_INTERNAL) {
    const unsigned slot = r.local_port - CBQ_PORT_BASE;
    const unsigned old_sub = bb_nas.client[slot].sub;
    const auto request = cbn_prepare(&bb_nas, slot, bb_filtered, len);
    auto &pool = bb_nas.pool[request.sub];
    uint32_t next_ind_mask[4];
    const bool merge_ind_reg = message == CBN_IND_REGISTER && request.pool_txn;
    const unsigned merged = merge_ind_reg ? cbn_merge_ind_reg(&pool, bb_filtered, len, next_ind_mask) : 0;
    int32_t mode = -1, nr_req = -1, nr_sent = -1;
    if (message == CBM_NAS_SET_SYS_SEL_PREF && request.pool_txn) {
      auto &radio = bb_radio.sub[request.sub];
      len = cbm_nas_select_5g_sa_ex(bb_filtered, len, sizeof bb_filtered, radio.n33_mode,
                                    radio.n33_nr_sent, apple_enable_nr, &mode, &nr_req, &nr_sent);
      if (!len) {
        bb_local_reply(channel, r, sdu, CBQ_ERR_MALFORMED_MESSAGE);
        return;
      }
      if (len == CBQ_SDU_HDR) {
        bb_radio_count(radio.n33_loc);
        bb_local_reply(channel, r, sdu, 0);
        return;
      }
    }
    const bool queued = request.pool_txn && bb_queue_tx(CBQ_NAS_POOL_PORT(request.sub), r.node, r.port, bb_filtered, len);
    const uint32_t error = request.pool_txn && !queued ? CBE_ERR_DEVICE_IN_USE : request.error;
    if (message == CBN_BIND_SUBSCRIPTION && bb_diag_take(bb_nas_bind_requests, 8u)) {
      bb_diag_log.append("NAS45 req s=%u sl=%u c=%u e=%x", request.sub, slot,
                         !request.pool_txn && !error, error);
    } else if ((message == CBN_IND_REGISTER || message == CBM_NAS_SET_SYS_SEL_PREF) &&
               bb_diag_take(bb_nas_config_requests[message == CBM_NAS_SET_SYS_SEL_PREF], 4u)) {
      bb_log_nas_request(message, request.sub, sdu, r.len, bb_filtered, len);
    }
    if (queued) {
      if (message == CBM_NAS_SET_SYS_SEL_PREF) {
        auto &radio = bb_radio.sub[request.sub];
        bb_radio_n33_queued(request.sub, len, mode, nr_req, nr_sent);
        radio.n33_apple_rat = apple_enable_nr >= 0;
        if (radio.n33_apple_rat && bb_diag_take(bb_nas_rat_requests, BB_NAS_RAT_DIAG_LIMIT))
          kprintf("XGPU XBB NAS33 req s=%u apple_enable_nr=%d mode=%x nr_sent=%d dur=%d tags=[%s]\n",
                  unsigned(request.sub), apple_enable_nr, unsigned(mode), nr_sent, radio.n33_dur, radio.n33_tags);
      }
      cbn_commit(&bb_nas, &r, &request);
      if (merge_ind_reg) cbn_commit_ind_reg(&pool, next_ind_mask);
      if (merged && bb_diag_take(bb_nas_merge_events, 4u))
        bb_diag_log.append("NAS3 merge s=%u n=%u", unsigned(request.sub), merged);
    } else bb_local_reply(channel, r, sdu, error);
    if (bb_nas.client[slot].sub != old_sub)
      cbn_clear_unused_ind_reg(&bb_nas, &bb_qmux, old_sub);
    return;
  }
  const bool tracked = bb_qmux.mav25 && bb_filtered[0] == CBQ_QMI_REQUEST;
  const bool raw_sms = tracked && r.service == CBM_SVC_WMS && message == CBM_WMS_RAW_SEND;
  int injected = 0;
  if (raw_sms) len = cbm_wms_ensure_nas_sms(bb_filtered, len, sizeof bb_filtered, &injected);
#endif
  r.len = len;
  [[maybe_unused]] const bool queued = bb_to_modem(r, bb_filtered);
#if CBD_SM8750_DATA
  if (!queued || !tracked) return;
  if (r.service == CBM_SVC_VOICE && message == CBM_VOICE_DIAL_CALL)
    bb_radio_count(bb_radio.voice_dial);
  if (r.service == CBM_SVC_VOICE && message == CBM_VOICE_END_CALL)
    bb_radio_count(bb_radio.voice_end);
  if (raw_sms) {
    bb_radio_count(bb_radio.wms_tx);
    if (injected) bb_radio_count(bb_radio.wms_injected);
  }
#endif
}

// One write from ABM on a channel, after its bytes were copied in.
static void bb_host_write(uint32_t channel, const uint8_t *data, uint32_t len)
{
  bb_channel *c = &bb_ch[channel];
  c->frames_in++;
  c->bytes_in += len;
  if (channel == CBH_SAHARA) {
    const enum cbs_state before = bb_sahara.state;
    for (uint32_t at = 0; at < len && bb_sahara.state != CBS_FAILED;) {
      struct cbs_out o;
      const uint32_t used = cbs_receive(&bb_sahara, data + at, len - at, &o);
      for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
      if (!used) break;
      at += used;
    }
    if (bb_sahara.state != before && bb_sahara.state == CBS_COMMAND)
      printf("COACHZ baseband: sahara command mode\n");
    if (bb_sahara.state != before && (bb_sahara.state == CBS_FINISHED || bb_sahara.state == CBS_FAILED || bb_sahara.state == CBS_WAIT_DONE))
      printf("COACHZ baseband: sahara %s, image %u of %u (id 0x%x), host mode %u status %u, last command %u, %u requests, %llu bytes\n",
             bb_sahara.state == CBS_FINISHED ? "finished" : bb_sahara.state == CBS_FAILED ? "failed" : "image read",
             bb_sahara.image_index + 1, bb_sahara.image_count, bb_sahara.images[bb_sahara.image_index], bb_sahara.host_mode,
             bb_sahara.host_status, bb_sahara.last_command, bb_sahara.requests, bb_sahara.bytes);
    return;
  }
  if (channel != CBH_QMUX1 && channel != CBH_QMUX2) return;   // counted above, nothing behind it yet
  const uint32_t qmux = channel == CBH_QMUX1 ? 0 : 1;
  bb_trace_frame("host", qmux + 1u, data, len);
  const struct cbq_result r = cbq_from_host(&bb_qmux, qmux, data, len, bb_out, sizeof bb_out);
  switch (r.kind) {
  case CBQ_TO_HOST:
#if CBD_SM8750_DATA
    if (!r.local_port) bb_qmi_log_ctl_failure(data + CBQ_HDR, bb_out + CBQ_HDR);
#endif
    if (bb_qmux.mav25) {
      const uint16_t message = cbq_rd16(data + CBQ_HDR + 2);
      if (message == CBQ_CTL_RELEASE_CLIENT_ID || message == CBQ_CTL_SYNC) {
#if CBD_SM8750_DATA
        cbn_release_pending(&bb_nas, &bb_qmux);
#endif
        uint32_t active[CBP_INTERFACES] = {};
        bb_pdp_active(active);
      }
    }
    bb_push(channel, bb_out, r.len);
    // The first WDS client ABM takes: set the data port up as ModemManager does before its first bind.
    if (r.local_port && cbq_rd16(data + CBQ_HDR + 2) == CBQ_CTL_GET_CLIENT_ID) {
      const uint32_t slot = r.local_port - CBQ_PORT_BASE;
      bb_profiles[slot] = {};
#if CBD_SM8750_DATA
      if (bb_qmux.mav25 && r.service == CBD_SVC_NAS) cbn_client_init(&bb_nas, slot);
#endif
      if (r.service == CBD_SVC_WDS) {
        bb_pdp_clients[slot] = {};
        bb_pdp_owners[slot] = 0;
      }
      if (!CBD_SM8750_DATA && !bb_qmux.mav25 && r.service == CBD_SVC_WDS) bb_data_start();
    }
    if (bb_qmux.ctl_other != bb_ctl_logged) {
      bb_ctl_logged = bb_qmux.ctl_other;
      printf("COACHZ baseband: CTL message 0x%x accepted without action\n", (uint32_t)(data[CBQ_HDR + 2] | data[CBQ_HDR + 3] << 8));
    }
    break;
  case CBQ_TO_MODEM:
  {
    const uint8_t *sdu = data + CBQ_HDR;
    // Mav25 handles complete WDS report requests locally after logging the request headers.
    const bool complete_wds = CBD_SM8750_DATA && bb_qmux.mav25 && r.service == CBD_SVC_WDS &&
                              CBQ_SDU_HDR + cbd_rd16(sdu + 5) == r.len;
    if (!complete_wds && cbd_vendor_reporting(r.service, sdu, r.len)) {
      bb_local_reply(channel, r, sdu, 0);
      break;
    }
#if CBD_SM8750_DATA
    if (r.service == BB_SVC_DMS && cbd_rd16(sdu + 3) == 0x002eu &&
        CBQ_SDU_HDR + cbd_rd16(sdu + 5) == r.len && cbd_sdu_ok(sdu, r.len) &&
        bb_diag_take(bb_dms_set_requests, 3u))
      bb_log_dms_request(sdu, r.len);
#endif
    if (bb_qmux.mav25) bb_mav25_request(channel, r, sdu);
    else bb_to_modem(r, sdu);
    break;
  }
  case CBQ_PRIVATE: {
    bb_stats.private_requests++;
    const uint8_t *sdu = data + CBQ_HDR;
    if (bb_qmux.mav25 && (!cbd_sdu_ok(sdu, r.len) || CBQ_SDU_HDR + cbd_rd16(sdu + 5) != r.len)) {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBQ_ERR_MALFORMED_MESSAGE, nullptr, 0, bb_out, sizeof bb_out);
      bb_push_local_reply(channel, bb_out, n);
      break;
    }
    if (bb_private_answer(channel, r, sdu)) break;
    bb_private_note(r.service, (uint32_t)(sdu[3] | sdu[4] << 8));
    const uint32_t n = cbq_private_unsupported(sdu, r.service, r.cid, bb_out, sizeof bb_out);
    bb_push_local_reply(channel, bb_out, n);
    break;
  }
  case CBQ_DROP:
    break;
  }
}

// ------------------------------------------------------------------ asynchronous completions
// IOUserClient::sendAsyncResult64 is a protected static; this never-instantiated subclass only forwards to it.
class CoachzBasebandAsync : public IOUserClient {
public:
  static IOReturn send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
  {
    return sendAsyncResult64(reference, result, args, count);
  }
};

static void bb_finish_read(bb_read *read, IOReturn result, const uint8_t *data, uint32_t len)
{
  io_user_reference_t args[1] = { 0 };
  if (data && read->memory) {
    const uint32_t n = len < read->len ? len : read->len;
    args[0] = read->memory->writeBytes(0, data, n);
    if (len > read->len) result = kIOReturnOverrun;
  }
  if (read->memory) {
    read->memory->complete();
    read->memory->release();
    read->memory = nullptr;
  }
  CoachzBasebandAsync::send(read->reference, result, args, 1);
}

static void bb_complete(thread_call_param_t, thread_call_param_t)
{
  for (;;) {
    bb_read read;
    bb_frame frame = { 0, nullptr };
    bool found = false;
    IOLockLock(bb_lock);
    for (uint32_t c = 0; c < CBH_PUBLISHED && !found; c++) {
      bb_channel *ch = &bb_ch[c];
      if (!ch->reads_waiting || !ch->count) continue;
      read = ch->reads[0];
      memmove(&ch->reads[0], &ch->reads[1], (--ch->reads_waiting) * sizeof ch->reads[0]);
      frame = bb_pop(c);
      found = true;
    }
    IOLockUnlock(bb_lock);
    if (!found) return;
    bb_finish_read(&read, kIOReturnSuccess, frame.data, frame.len);
    IOFreeData(frame.data, frame.len);
  }
}

// Every read a client has waiting ends with `result` (close, abort).
static void bb_abort_reads(uint32_t channel, void *owner, IOReturn result)
{
  bb_read ended[BB_READS];
  uint32_t n = 0;
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[channel];
  for (uint32_t i = 0; i < ch->reads_waiting;) {
    if (!owner || ch->reads[i].owner == owner) {
      ended[n++] = ch->reads[i];
      memmove(&ch->reads[i], &ch->reads[i + 1], (--ch->reads_waiting - i) * sizeof ch->reads[0]);
    } else {
      i++;
    }
  }
  IOLockWakeup(bb_lock, ch, false);
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) bb_finish_read(&ended[i], result, nullptr, 0);
}

// ------------------------------------------------------------------ user memory
static uint8_t *bb_copy_in(task_t task, mach_vm_address_t address, uint32_t len)
{
  if (!len || len > BB_FRAME_MAX) return nullptr;
  IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, len, kIODirectionOut, task);
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(len));
  bool ok = memory && copy && memory->prepare() == kIOReturnSuccess;
  if (ok) {
    ok = memory->readBytes(0, copy, len) == len;
    memory->complete();
  }
  OSSafeReleaseNULL(memory);
  if (!ok && copy) {
    IOFreeData(copy, len);
    copy = nullptr;
  }
  return copy;
}

static bool bb_async(IOExternalMethodArguments *args) { return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference; }

static void bb_reply(IOExternalMethodArguments *args, IOReturn result, uint32_t count, uint64_t a = 0, uint64_t b = 0)
{
  io_user_reference_t values[2] = { a, b };
  OSAsyncReference64 reference;
  memset(reference, 0, sizeof reference);
  memcpy(reference, args->asyncReference, sizeof(io_user_reference_t) *
         (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
  CoachzBasebandAsync::send(reference, result, values, count);
}

// ------------------------------------------------------------------ AppleBasebandPCIInterface
class AppleBasebandPCIUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIUserClient)
  task_t fTask;
  uint32_t fChannel;
public:
  bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
  {
    fTask = task;
    return IOUserClient::initWithTask(task, security, type, properties);
  }
  void setChannel(uint32_t channel) { fChannel = channel; }
  IOReturn clientClose() override
  {
    closeChannel();
    terminate();
    return kIOReturnSuccess;
  }
  void closeChannel()
  {
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    IOLockLock(bb_lock);
    if (bb_ch[fChannel].owner == this) bb_ch[fChannel].owner = nullptr;
    IOLockUnlock(bb_lock);
  }
  IOReturn write(IOExternalMethodArguments *args);
  IOReturn read(IOExternalMethodArguments *args);
  IOReturn readRegister(IOExternalMethodArguments *args);
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(AppleBasebandPCIUserClient, IOUserClient)

IOReturn AppleBasebandPCIUserClient::write(IOExternalMethodArguments *args)
{
  uint8_t *copy = nullptr;
  uint32_t len = 0;
  if (bb_async(args)) {
    if (args->scalarInputCount < 2) return kIOReturnBadArgument;
    len = (uint32_t)args->scalarInput[1];
    copy = bb_copy_in(fTask, args->scalarInput[0], len);
  } else if (args->structureInputDescriptor) {
    IOMemoryDescriptor *memory = args->structureInputDescriptor;
    len = (uint32_t)memory->getLength();
    copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    bool ok = copy && memory->prepare() == kIOReturnSuccess;
    if (ok) {
      ok = memory->readBytes(0, copy, len) == len;
      memory->complete();
    }
    if (!ok && copy) {
      IOFreeData(copy, len);
      copy = nullptr;
    }
  } else if (args->structureInput && args->structureInputSize) {
    len = args->structureInputSize;
    copy = len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    if (copy) memcpy(copy, args->structureInput, len);
  }
  if (!copy) return kIOReturnBadArgument;
  IOLockLock(bb_lock);
  bb_host_write(fChannel, copy, len);
  IOLockUnlock(bb_lock);
  IOFreeData(copy, len);
  if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 1, len);
  return kIOReturnSuccess;
}

IOReturn AppleBasebandPCIUserClient::read(IOExternalMethodArguments *args)
{
  if (bb_async(args)) {
    if (args->scalarInputCount < 2 || !args->scalarInput[1]) return kIOReturnBadArgument;
    bb_read r;
    memset(&r, 0, sizeof r);
    memcpy(r.reference, args->asyncReference, sizeof(io_user_reference_t) *
           (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
    r.len = (uint32_t)args->scalarInput[1];
    r.owner = this;
    r.memory = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], r.len, kIODirectionIn, fTask);
    if (!r.memory || r.memory->prepare() != kIOReturnSuccess) {
      OSSafeReleaseNULL(r.memory);
      return kIOReturnVMError;
    }
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool queued = ch->reads_waiting < BB_READS;
    if (queued) ch->reads[ch->reads_waiting++] = r;
    if (queued && ch->count && bb_complete_call) thread_call_enter(bb_complete_call);
    IOLockUnlock(bb_lock);
    if (!queued) {
      r.memory->complete();
      r.memory->release();
      return kIOReturnNoResources;
    }
    return kIOReturnSuccess;
  }
  // synchronous: the next frame, waiting up to BB_SYNC_READ_SECONDS
  uint64_t deadline = 0;
  clock_interval_to_deadline(BB_SYNC_READ_SECONDS, kSecondScale, &deadline);
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[fChannel];
  int waited = THREAD_AWAKENED;
  while (!ch->count && ch->owner == this && waited == THREAD_AWAKENED)
    waited = IOLockSleepDeadline(bb_lock, ch, deadline, THREAD_INTERRUPTIBLE);
  bb_frame frame = bb_pop(fChannel);
  IOLockUnlock(bb_lock);
  if (!frame.data) return waited == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
  IOReturn result = kIOReturnSuccess;
  if (args->structureOutputDescriptor) {
    IOMemoryDescriptor *memory = args->structureOutputDescriptor;
    const uint32_t room = (uint32_t)memory->getLength(), n = frame.len < room ? frame.len : room;
    if (memory->prepare() == kIOReturnSuccess) {
      memory->writeBytes(0, frame.data, n);
      memory->complete();
      args->structureOutputDescriptorSize = n;
    } else {
      result = kIOReturnVMError;
    }
    if (frame.len > room) result = kIOReturnOverrun;
  } else if (args->structureOutput) {
    const uint32_t n = frame.len < args->structureOutputSize ? frame.len : args->structureOutputSize;
    memcpy(args->structureOutput, frame.data, n);
    if (frame.len > args->structureOutputSize) result = kIOReturnOverrun;
    args->structureOutputSize = n;
  } else {
    result = kIOReturnBadArgument;
  }
  IOFreeData(frame.data, frame.len);
  return result;
}

static void bb_read_register(uint32_t reg, uint8_t *out, uint32_t size)
{
  if (!bb_qmux.mav25) {
    cbs_read_register(reg, out, size);
    return;
  }
  bzero(out, size);
  if (reg == 0u && size >= 4u) cbd_wr32(out, CBM_SERIAL);
  if (reg == 3u && size >= 8u) cbd_wr32(out + 4, CBM_CHIP_ID);
}

// IOABPClass::readRegister: one scalar, the register, and a structure output of the size asked for.
IOReturn AppleBasebandPCIUserClient::readRegister(IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1) return kIOReturnBadArgument;
  const uint32_t reg = (uint32_t)args->scalarInput[0];   // pbl
  static uint32_t seen;
  if (reg < 32 && !(__atomic_fetch_or(&seen, 1u << reg, __ATOMIC_RELAXED) & (1u << reg)))
    printf("COACHZ baseband: %s register %u read, %u bytes\n", cbh_published[fChannel], reg,
           args->structureOutputDescriptor ? (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize);
  if (args->structureOutput && args->structureOutputSize) {
    bb_read_register(reg, static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
    return kIOReturnSuccess;
  }
  if (IOMemoryDescriptor *memory = args->structureOutputDescriptor) {
    const uint32_t size = (uint32_t)memory->getLength();
    if (!size || size > BB_FRAME_MAX) return kIOReturnBadArgument;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(size));
    if (!data) return kIOReturnNoMemory;
    bb_read_register(reg, data, size);
    IOReturn result = memory->prepare();
    if (result == kIOReturnSuccess) {
      memory->writeBytes(0, data, size);
      memory->complete();
      args->structureOutputDescriptorSize = size;
    }
    IOFreeData(data, size);
    return result;
  }
  return kIOReturnBadArgument;
}

// Selectors and shapes: coachz_bb_channels.h (libIOABP's IOConnectCall* sites).
IOReturn AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                                    OSObject *, void *)
{
  if (!args) return kIOReturnBadArgument;
  switch (selector) {
  case 0: {   // open
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool free_channel = !ch->owner || ch->owner == this;
    if (free_channel) {
      ch->owner = this;
      if (!ch->opens++) printf("COACHZ baseband: %s opened\n", cbh_published[fChannel]);
      if (fChannel == CBH_SAHARA && bb_boot_image_sent) {
        bb_boot_image_sent = false;
        bb_sahara_restart();
      }
    }
    IOLockUnlock(bb_lock);
    return free_channel ? kIOReturnSuccess : kIOReturnExclusiveAccess;
  }
  case 1:     // close
    closeChannel();
    return kIOReturnSuccess;
  case 2:
    return write(args);
  case 3:
    return read(args);
  case 4:     // sendImage (BHI): the modem is already running; the image is accepted and dropped
    printf("COACHZ baseband: %s sendImage %llu bytes dropped\n", cbh_published[fChannel], args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull);
    IOLockLock(bb_lock);
    if (fChannel == CBH_PBL) bb_boot_image_sent = true;
    IOLockUnlock(bb_lock);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 2, args->scalarInputCount > 1 ? args->scalarInput[1] : 0, 0);
    return kIOReturnSuccess;
  case 5:
    return readRegister(args);
  case 6:     // abort channel: pending reads end
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 7:     // startChannelAsync: libPCITransport waits for a zero-argument completion.
    if (bb_qmux.mav25 && args->scalarInputCount != 1) return kIOReturnBadArgument;
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 9:     // map shared memory: nothing here reads it
  case 10:    // unmap
  case 12:    // deregister time event
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 11:    // register time event: none is ever sent
    return kIOReturnSuccess;
  default:    // 8 time sync: no time base behind this channel
    printf("COACHZ baseband: channel %s selector %u unsupported\n", cbh_published[fChannel], selector);
    return kIOReturnUnsupported;
  }
}

class AppleBasebandPCIInterface : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIInterface)
  uint32_t fChannel;
public:
  bool setup(uint32_t channel)
  {
    fChannel = channel;
    return setProperty(CBH_PROTOCOL_KEY, cbh_published[channel]);
  }
  // IOABPClass::start_nl puts ABPInterfaceProtocol straight in the IOServiceMatching dictionary. IOKit does not compare a key it does not know: the
  // family's matchPropertyTable does, and without it every client gets whichever channel comes first.
  bool matchPropertyTable(OSDictionary *table, SInt32 *score) override
  {
    return IOService::matchPropertyTable(table, score) && matchProtocol(table);
  }
  bool matchPropertyTable(OSDictionary *table) override
  {
    return IOService::matchPropertyTable(table) && matchProtocol(table);
  }
  bool matchProtocol(OSDictionary *table) const
  {
    OSString *wanted = OSDynamicCast(OSString, table->getObject(CBH_PROTOCOL_KEY));
    return !wanted || wanted->isEqualTo(cbh_published[fChannel]);
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override
  {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    static uint32_t seen;
    if (!(__atomic_fetch_or(&seen, 1u << fChannel, __ATOMIC_RELAXED) & (1u << fChannel)))
      printf("COACHZ baseband: first user client on %s\n", cbh_published[fChannel]);
    AppleBasebandPCIUserClient *client = OSTypeAlloc(AppleBasebandPCIUserClient);
    if (!client) return kIOReturnNoMemory;
    client->setChannel(fChannel);
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
      client->release();
      return kIOReturnError;
    }
    if (!client->start(this)) {
      client->detach(this);
      client->release();
      return kIOReturnError;
    }
    *out = client;
    return kIOReturnSuccess;
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) override
  {
    return newUserClient(task, security, type, nullptr, out);
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, IOService)

// ------------------------------------------------------------------ AppleBasebandPCIControl
class AppleBasebandPCIControlUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIControlUserClient)
  OSAsyncReference64 fLogs;
  bool fLogsPending;
public:
  void endLogs()
  {
    if (!fLogsPending) return;
    fLogsPending = false;
    io_user_reference_t none[1] = { 0 };
    CoachzBasebandAsync::send(fLogs, kIOReturnAborted, none, 1);
  }
  IOReturn clientClose() override
  {
    endLogs();
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    switch (selector) {
    case 0:   // open
    case 3:   // logger tune
      return kIOReturnSuccess;
    case 1:   // close
      endLogs();
      return kIOReturnSuccess;
    case 2:   // read logs: there are none; the request waits until close
      if (!bb_async(args) || fLogsPending) return kIOReturnBadArgument;
      memset(fLogs, 0, sizeof fLogs);
      memcpy(fLogs, args->asyncReference, sizeof(io_user_reference_t) *
             (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
      fLogsPending = true;
      return kIOReturnSuccess;
    default:
      return kIOReturnUnsupported;
    }
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControlUserClient, IOUserClient)

template <class Client>
static IOReturn bb_open(IOService *service, task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
{
  if (!out) return kIOReturnBadArgument;
  *out = nullptr;
  Client *client = OSTypeAlloc(Client);
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(task, security, type, properties) || !client->attach(service)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(service)) {
    client->detach(service);
    client->release();
    return kIOReturnError;
  }
  *out = client;
  return kIOReturnSuccess;
}

class AppleBasebandPCI : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCI)
};
OSDefineMetaClassAndStructors(AppleBasebandPCI, IOService)

class AppleBasebandPCIControl : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIControl)
public:
  bool start(IOService *provider) override
  {
    if (!IOService::start(provider)) return false;
    if (bb_qmux.mav25) setBootstage(__atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE), false);
    return true;
  }
  void setBootstage(uint32_t stage, bool notify)
  {
    setProperty("bootstage", static_cast<unsigned long long>(stage), 32);
    if (notify) {
      struct { uint32_t error_type, pad; uint64_t arg1, arg2; } event = { 0, 0, stage, 0 };
      messageClients(0xe3ff8100u, &event, sizeof event);
    }
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    static uint32_t seen;
    if (!__atomic_exchange_n(&seen, 1, __ATOMIC_RELAXED)) printf("COACHZ baseband: first user client on AppleBasebandPCIControl\n");
    return bb_open<AppleBasebandPCIControlUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControl, IOService)

static AppleBasebandPCIControl *bb_pci_control;

extern "C" void coachz_baseband_set_bootstage(uint32_t stage)
{
  const uint32_t previous = __atomic_exchange_n(&bb_bootstage, stage, __ATOMIC_ACQ_REL);
  if (previous == stage || !__atomic_load_n(&bb_initialized, __ATOMIC_ACQUIRE)) return;
  IOLockLock(bb_lock);
  if (bb_control.mav25) {
    bb_control.in_reset = stage == 0;
    if (!stage) {
      bb_clear_sim_state();
      bzero(bb_profiles, sizeof bb_profiles);
    }
  }
  IOLockUnlock(bb_lock);
  if (bb_pci_control && bb_qmux.mav25) bb_pci_control->setBootstage(stage, true);
}

// ------------------------------------------------------------------ AppleBaseband
class AppleBasebandUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    uint64_t out[4] = { 0 };
    uint32_t nout = args->scalarOutputCount < 4 ? args->scalarOutputCount : 4;
    IOLockLock(bb_lock);
    const int result = cbc_call(&bb_control, selector, args->scalarInput, args->scalarInputCount, out, &nout);
    // A reset or power-on goes back to before SendImage and triggers soft NAS/data recovery.
    if (!result && (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE || (selector == CBC_POWER && args->scalarInputCount && args->scalarInput[0]))) {
      bb_boot_image_sent = false;
      bb_flush(CBH_SAHARA);
#if CBD_SM8750_DATA
      if (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE) {
        kprintf("XGPU XBB CTRL sel=%u resets=%u powered=%u bootstage=%u\n",
                selector, bb_control.resets, bb_control.powered,
                __atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE));
        bb_nas_reset();
        bb_data_reset();
      }
#endif
    }
    IOLockUnlock(bb_lock);
    if (result == CBC_UNSUPPORTED) printf("COACHZ baseband: AppleBaseband selector %u unsupported\n", selector);
    for (uint32_t i = 0; i < nout; i++) args->scalarOutput[i] = out[i];
    args->scalarOutputCount = nout;
    return result;
  }
};
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient)

class AppleBaseband : public IOService {
  OSDeclareDefaultStructors(AppleBaseband)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleBasebandUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBaseband, IOService)

#include "coachz_bb_pdp.cpp"

static IOReturn bb_appender_status(IOExternalMethodArguments *args, bool enabled)
{
  if (args->structureOutput && args->structureOutputSize) {
    bzero(args->structureOutput, args->structureOutputSize);
    static_cast<uint8_t *>(args->structureOutput)[0] = enabled;
  }
  IOMemoryDescriptor *memory = args->structureOutputDescriptor;
  if (!memory) return kIOReturnSuccess;
  const uint64_t size = memory->getLength();
  args->structureOutputDescriptorSize = 0;
  if (!size) return kIOReturnSuccess;
  if (size > BB_FRAME_MAX) return kIOReturnBadArgument;
  uint8_t *output = static_cast<uint8_t *>(IOMallocData(size));
  if (!output) return kIOReturnNoMemory;
  bzero(output, size);
  output[0] = enabled;
  IOReturn result = memory->prepare();
  if (result == kIOReturnSuccess) {
    const uint64_t written = memory->writeBytes(0, output, size);
    memory->complete();
    if (written == size) args->structureOutputDescriptorSize = static_cast<uint32_t>(size);
    else result = kIOReturnVMError;
  }
  IOFreeData(output, size);
  return result;
}

static IOReturn bb_mav25_appender(uint32_t selector, IOExternalMethodArguments *args)
{
  static uint32_t flows[16];
#if CBD_SM8750_DATA
  auto &enabled = bb_appender_en;
#else
  static bool enabled;
#endif
  const bool enable = selector == 3 && args->scalarInputCount && args->scalarInput[0];
  if (CBD_SM8750_DATA || selector == 3) {
    IOLockLock(bb_lock);
#if CBD_SM8750_DATA
    if (selector < 32u) bb_appender_sel_mask |= 1u << selector;
    ++bb_appender_calls;
#endif
    if (selector == 3) enabled = enable;
    IOLockUnlock(bb_lock);
  }
  switch (selector) {
  case 0: case 1: case 2: { // addFlow, removeFlow, getFlow
    uint64_t traffic_class = args->scalarInputCount ? args->scalarInput[0] : 0;
    uint32_t flow = args->scalarInputCount >= 2 ? static_cast<uint32_t>(args->scalarInput[1]) : 0;
    if (selector == 0 && args->structureInput && args->structureInputSize >= 8) {
      uint32_t pair[2];
      memcpy(pair, args->structureInput, sizeof pair);
      traffic_class = pair[0];
      flow = pair[1];
    }
    IOLockLock(bb_lock);
    if (traffic_class < sizeof flows / sizeof flows[0]) {
      if (selector == 0) flows[traffic_class] = flow;
      else if (selector == 1) flows[traffic_class] = 0;
      else flow = flows[traffic_class];
    } else {
      flow = 0;
    }
    IOLockUnlock(bb_lock);
    if (selector == 2 && args->scalarOutputCount) {
      args->scalarOutput[0] = flow;
      args->scalarOutputCount = 1;
    }
    return kIOReturnSuccess;
  }
  case 3: // enable
    if (args->scalarOutputCount) {
      args->scalarOutput[0] = enable;
      args->scalarOutputCount = 1;
    }
    return kIOReturnSuccess;
  case 5: case 17: // getDormancyTime, enableMetadataTrailer
    if (args->scalarOutputCount) {
      args->scalarOutput[0] = 0;
      args->scalarOutputCount = 1;
    }
    return kIOReturnSuccess;
  case 6: case 15: case 19: // time adjustment, throttle stats, dedicated bearer
    return bb_appender_status(args, false);
  case 7: { // getStatus
    IOLockLock(bb_lock);
    const bool value = enabled;
    IOLockUnlock(bb_lock);
    return bb_appender_status(args, value);
  }
  case 10: case 12: case 18: // empty wake buffers, open ports and keepalive frames
    for (uint32_t i = 0; i < args->scalarOutputCount; i++) args->scalarOutput[i] = 0;
    if (args->structureOutput && args->structureOutputSize) bzero(args->structureOutput, args->structureOutputSize);
    args->structureOutputSize = 0;
    args->structureOutputDescriptorSize = 0;
    return kIOReturnSuccess;
  case 16: // blockPDPTraffic
    if (args->scalarInputCount < 2 || args->scalarInput[0] >= CBP_INTERFACES) return kIOReturnBadArgument;
    return bb_pdp_block(static_cast<uint32_t>(args->scalarInput[0]), args->scalarInput[1] != 0);
  case 4: case 8: case 9: case 11: case 13: case 14: case 20:
    // The software path has no dormancy timer, offload throttle, or filter-rule events.
    return kIOReturnSuccess;
  default:
    return kIOReturnUnsupported;
  }
}

// ------------------------------------------------------------------ the data plane's kernel services
// ABM's data::TransportService calls ApplePDPHelperInterface::getInstance()->enableMetadataTrailer() without a null check, and getInstance
// is null without an AppleIPAppender service to open. ApplePDPHelper picks its variant by which PDP manager is registered; this is the Mav
// one. Nothing is behind them until pdp_ip exists: every AppleIPAppender method (0 addFlow ... 20 registerFilterRuleCallBack, libApplePDPHelper)
// succeeds with zeroed outputs, and the first use of each selector is logged.
class AppleIPAppenderUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleIPAppenderUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    if (bb_qmux.mav25) return bb_mav25_appender(selector, args);
    // Capture the first call shape for each helper operation, including the traffic gate.
    // Payloads can contain network identities. Record only sizes and counts.
    static uint32_t shapes_seen;
    if (selector < 32 && !(__atomic_fetch_or(&shapes_seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ pdp: appender selector %u scalar-in %u scalar-out %u struct-in %llu struct-out %llu descriptor-in %llu descriptor-out %llu\n",
        selector, args->scalarInputCount, args->scalarOutputCount,
        static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
        static_cast<unsigned long long>(args->structureInputDescriptor ? args->structureInputDescriptor->getLength() : 0),
        static_cast<unsigned long long>(args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : 0));
    if (selector == 16) {
      if (args->scalarInputCount != 2) return kIOReturnBadArgument;
      return bb_pdp_block(static_cast<uint32_t>(args->scalarInput[0]), static_cast<uint32_t>(args->scalarInput[1]));
    }
    static uint32_t seen;
    if (selector < 32 && !(__atomic_fetch_or(&seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ baseband: AppleIPAppender selector %u answered with zeros\n", selector);
    for (uint32_t i = 0; i < args->scalarOutputCount; i++) args->scalarOutput[i] = 0;
    if (args->structureOutput && args->structureOutputSize) bzero(args->structureOutput, args->structureOutputSize);
    if (args->structureOutputDescriptor) args->structureOutputDescriptorSize = 0;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient)

class AppleIPAppender : public IOService {
  OSDeclareDefaultStructors(AppleIPAppender)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleIPAppenderUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleIPAppender, IOService)

// libPCITransport's pci::event::PDPListener matches the base class, ApplePDPHelper the leaf and AppleBasebandPCIPDPManager.
class AppleBasebandPCIPDPManagerBase : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManagerBase)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManagerBase, IOService)

class AppleBasebandPCIPDPManager : public AppleBasebandPCIPDPManagerBase {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManager, AppleBasebandPCIPDPManagerBase)

class AppleBasebandPCIMAVPDPManager : public AppleBasebandPCIPDPManager {
  OSDeclareDefaultStructors(AppleBasebandPCIMAVPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIMAVPDPManager, AppleBasebandPCIPDPManager)

// ------------------------------------------------------------------ publication and the Wi-Fi thread's entry points
template <class Service>
static Service *bb_publish(IOService *provider, uint32_t channel = ~0u)
{
  Service *service = OSTypeAlloc(Service);
  bool ok = service && service->init();
  if (ok && channel != ~0u) {
    AppleBasebandPCIInterface *interface = OSDynamicCast(AppleBasebandPCIInterface, service);
    ok = interface && interface->setup(channel);
  }
  ok = ok && service->attach(provider);
  if (ok && !service->start(provider)) {
    service->detach(provider);
    ok = false;
  }
  if (!ok) {
    OSSafeReleaseNULL(service);
    return nullptr;
  }
  service->registerService();
  return service;
}

// The modem's QRTR is up (GLINK started): publish the services ABM looks for. `send` and `del_client` run on the Wi-Fi thread only.
extern "C" void coachz_baseband_configure(void (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t))
{
  if (!coachz_baseband_enabled() || bb_published) return;
  bb_init();
  if (!bb_lock) return;
  bb_pdp_init();
  bb_send = send;
  bb_del_client = del_client;
  IOService *provider = IOService::getResourceService();
  int made = 0;
  made += provider && bb_publish<AppleBaseband>(provider);
  AppleBasebandPCI *pci = provider && bb_qmux.mav25 ? bb_publish<AppleBasebandPCI>(provider) : nullptr;
  made += pci != nullptr;
  IOService *pci_provider = pci ? pci : provider;
  bb_pci_control = pci_provider ? bb_publish<AppleBasebandPCIControl>(pci_provider) : nullptr;
  made += bb_pci_control != nullptr;
  if (bb_qmux.mav25 && bb_pci_control) {
    const uint32_t stage = __atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE);
    if (stage) bb_pci_control->setBootstage(stage, true);
  }
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) made += pci_provider && bb_publish<AppleBasebandPCIInterface>(pci_provider, c);
  made += pci_provider && bb_publish<AppleBasebandPCIMAVPDPManager>(pci_provider);
  made += provider && bb_publish<AppleIPAppender>(provider);
  bb_published = 1;
  printf("COACHZ baseband: %d of %u services published (%u channels)\n", made, 4u + CBH_PUBLISHED + bb_qmux.mav25, CBH_PUBLISHED);
}

#if CBD_SM8750_DATA
// Discard queued data for the old NAS endpoint while preserving client bindings for auto-rebind.
static void bb_nas_reset()
{
  bb_nas_resets++;
  cbn_reset_preserve_clients(&bb_nas, &bb_qmux);
  kprintf("XGPU XBB NAS_RESET count=%u\n", bb_nas_resets);
  for (auto &sub : bb_radio.sub) sub = {};
  bb_radio.wds_a5_cnt = 0;
  bb_radio.wds_a5_tags[0] = '\0';
  uint32_t kept = 0;
  for (uint32_t i = 0; i < bb_tx_count; i++) {
    const auto &tx = bb_txq[(bb_tx_head + i) % BB_TX];
    if (cbn_port(tx.local_port)) {
      IOFreeData(tx.data, tx.len);
    } else {
      bb_txq[(bb_tx_head + kept++) % BB_TX] = tx;
    }
  }
  bb_tx_count = kept;
}
#endif

extern "C" void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port)
{
  if (!coachz_baseband_enabled()) return;
  bb_init();
  if (!bb_lock) return;
  IOLockLock(bb_lock);
#if CBD_SM8750_DATA
  const auto *nas = bb_qmux.mav25 && service == CBD_SVC_NAS ? cbq_server_find(&bb_qmux, service) : nullptr;
#endif
  [[maybe_unused]] const bool added = cbq_server_new(&bb_qmux, service, version_instance, node, port);
#if CBD_SM8750_DATA
  if (service == BB_SVC_DMS && added) {
    bb_modem_seen = true;
    bb_tail_frozen = false;
  }
  if (nas && nas != cbq_server_find(&bb_qmux, service)) bb_nas_reset();
#endif
  IOLockUnlock(bb_lock);
}

extern "C" void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port)
{
  if (!bb_lock) return;
  IOLockLock(bb_lock);
#if CBD_SM8750_DATA
  const auto *nas = bb_qmux.mav25 && service == CBD_SVC_NAS ? cbq_server_find(&bb_qmux, service) : nullptr;
#endif
  cbq_server_del(&bb_qmux, service, node, port);
#if CBD_SM8750_DATA
  if (service == BB_SVC_DMS && bb_modem_seen && !cbq_server_find(&bb_qmux, service)) {
    bb_modem_seen = false;
    if (bb_stats.tx > 0) bb_tail_frozen = true;
  }
  if (nas && nas != cbq_server_find(&bb_qmux, service)) bb_nas_reset();
#endif
  if (service == CBD_SVC_WDS && !cbq_server_find(&bb_qmux, service)) {
    bzero(bb_pdp_clients, sizeof bb_pdp_clients);
    bzero(bb_pdp_owners, sizeof bb_pdp_owners);
    bzero(bb_pdp_dad, sizeof bb_pdp_dad);
    bzero(bb_profiles, sizeof bb_profiles);
  }
#if CBD_SM8750_DATA
  if ((service == CBD_SVC_DPM || service == CBD_SVC_WDA) && !cbq_server_find(&bb_qmux, service))
    bb_data_reset();
#endif
  if (service == CBD_SVC_UIM && bb_qmux.mav25 && !cbq_server_find(&bb_qmux, service))
    bb_clear_sim_state();
  IOLockUnlock(bb_lock);
}

static void bb_note_qmi_rx([[maybe_unused]] uint8_t service, const uint8_t *sdu, [[maybe_unused]] uint32_t size)
{
  bb_stats.rx++;
  const uint32_t type = sdu[0];
  if (type == CBQ_QMI_INDICATION) bb_stats.indications++;
#if CBD_SM8750_DATA
  if (type == CBQ_QMI_RESPONSE || type == CBQ_QMI_INDICATION) {
    const unsigned msg = cbd_rd16(sdu + 3);
    const uint32_t error = type == CBQ_QMI_RESPONSE ? cbd_error(sdu, size) : 0;
    bb_qmi_log_append('M', service, msg, type, error);
    if (service == CBD_SVC_WDS && type == CBQ_QMI_INDICATION && msg == 0x00a5u) {
      bb_radio_count(bb_radio.wds_a5_cnt);
      bb_radio.wds_a5_tags[0] = '\0';
      if (cbd_sdu_ok(sdu, size))
        bb_fmt_tlv_tags(sdu, CBQ_SDU_HDR + cbd_rd16(sdu + 5), bb_radio.wds_a5_tags, sizeof bb_radio.wds_a5_tags);
    }
    if (bb_qmux.mav25 && service == CBM_SVC_VOICE) {
      if (type == CBQ_QMI_RESPONSE && msg == CBM_VOICE_DIAL_CALL) bb_radio.voice_error = error;
      if (type == CBQ_QMI_INDICATION && msg == CBM_VOICE_ALL_CALL_STATUS_IND) {
        bb_radio_count(bb_radio.voice_ind);
        bb_radio.voice_state = bb_radio.voice_type = -1;
        uint32_t len = 0;
        const uint8_t *info = cbd_find(sdu, size, 0x01u, &len);
        // Call Info has a count followed by seven enum/ID bytes per call.
        if (info && len >= 8u && info[0] && len == 1u + 7u * info[0]) {
          bb_radio.voice_state = info[2];
          bb_radio.voice_type = info[3];
        }
      }
    }
    if (bb_qmux.mav25 && service == CBM_SVC_WMS && type == CBQ_QMI_RESPONSE && msg == CBM_WMS_RAW_SEND) {
      bb_radio.wms_error = error;
      bb_radio.wms_message_id = -1;
      if (!error) {
        bb_radio_count(bb_radio.wms_ok);
        uint32_t len = 0;
        if (const auto *id = cbd_find(sdu, size, 0x01u, &len); id && len == 2u)
          bb_radio.wms_message_id = cbd_rd16(id);
      }
    }
    if (type == CBQ_QMI_RESPONSE) bb_log_control_response(service, msg, sdu, size, error);
  }
#endif
}

#if CBD_SM8750_DATA
static void bb_nas_rx(unsigned sub, uint32_t node, uint32_t port, const uint8_t *sdu, uint32_t size)
{
  if (!cbn_rx_ok(&bb_qmux, node, port, sdu, size, sizeof bb_out)) {
    bb_qmux.dropped++;
    return;
  }
  bb_note_qmi_rx(CBD_SVC_NAS, sdu, size);
  const unsigned msg = cbd_rd16(sdu + 3);
  const bool response = sdu[0] == CBQ_QMI_RESPONSE;
  uint32_t error = response ? cbd_error(sdu, size) : 0;
  auto &radio = bb_radio.sub[sub];
  if (!error && (response ? msg == 0x004du : msg == 0x004eu))
    bb_radio_sys_info(radio, sdu, size, response);
  if (response && msg == CBM_NAS_SET_SYS_SEL_PREF) {
    radio.n33_err = error;
    if ((error || radio.n33_apple_rat) && bb_diag_take(bb_nas_rat_replies, BB_NAS_RAT_DIAG_LIMIT))
      kprintf("XGPU XBB NAS33 r s=%u e=%x\n", sub, error);
  }
  if ((response || sdu[0] == CBQ_QMI_INDICATION) && !error && msg == CBM_NAS_GET_SYS_SEL_PREF) {
    uint32_t len = 0;
    if (const auto *v = cbd_find(sdu, size, CBM_NAS_TLV_MODE_PREF, &len); v && len == 2u) {
      radio.n34_mode = cbd_rd16(v);
      if (radio.n33_mode < 0) radio.n33_mode = radio.n34_mode;
    }
    if (const auto *v = cbd_find(sdu, size, CBM_NAS_TLV_NR_DISABLE_MODE, &len); v && len == 4u)
      radio.n34_nr_dis = static_cast<int32_t>(cbd_rd32(v));
  }
  if (response && msg == CBM_NAS_GET_IMS_PREF && error == 0x0003u) {
    const uint8_t sys_mode = radio.nr.srv == 2 ? CBM_NAS_SYS_MODE_NR5G : CBM_NAS_SYS_MODE_LTE;
    if (const auto synth = cbm_nas_synth_ims_pref(sdu, size, sys_mode, bb_filtered, sizeof bb_filtered)) {
      sdu = bb_filtered;
      size = synth;
      error = 0;
      bb_radio_count(radio.ims_fix);
    }
  } else if (response && (msg == 0x00e6u || msg == 0x00a1u) && error) {
    // cbn_rx_ok already validated the response header and TLV bounds.
    size = cbd_request(bb_filtered, cbd_rd16(sdu + 1u), msg, 7u);
    bb_filtered[0] = CBQ_QMI_RESPONSE;
    cbq_tlv_result(bb_filtered + CBQ_SDU_HDR, 0);
    sdu = bb_filtered;
    error = 0;
  } else if (!error && (response ? msg == CBM_NAS_GET_IMS_PREF : msg == CBM_NAS_IMS_PREF_IND)) {
    // cbn_rx_ok bounds size to the frame capacity. Both scratch buffers are protected by bb_lock.
    static_assert(sizeof bb_filtered >= sizeof bb_out);
    memcpy(bb_filtered, sdu, size);
    if (cbm_nas_patch_ims_pref(bb_filtered, size)) {
      bb_radio_count(radio.ims_fix);
      sdu = bb_filtered;
    }
  }
  if (msg == 0x0024u || (msg == 0x004du && response) || (msg == 0x004eu && !response)) {
    const unsigned status_kind = msg == 0x0024u ? !response : msg == 0x004du ? 2u : 3u;
    if (bb_diag_take(bb_nas_status_events[status_kind], 4u))
      bb_diag_log.append("NAS%x %s s=%u e=%x st=%d", msg, response ? "r" : "i",
                         sub, error, error ? -1 : bb_nas_status(msg, sdu, size));
  }
  if (msg == 0x0051u && !response && bb_diag_take(bb_nas_sig_events, 2u))
    bb_diag_log.append("NAS51 i s=%u", sub);
  if (response) {
    uint8_t channel;
    const uint32_t n = cbn_response(&bb_nas, &bb_qmux, sub, sdu, size, error, bb_out, &channel);
    if (msg == CBN_BIND_SUBSCRIPTION && bb_diag_take(bb_nas_bind_replies, 8u)) {
      bb_diag_log.append("NAS45 r s=%u e=%x bs=%u", sub, error, bb_nas.pool[sub].bound_state);
    } else if ((msg == CBN_IND_REGISTER || msg == CBM_NAS_SET_SYS_SEL_PREF) &&
               bb_diag_take(bb_nas_config_replies[msg == CBM_NAS_SET_SYS_SEL_PREF], 4u)) {
      bb_diag_log.append("NAS%x r s=%u e=%x", msg, sub, error);
    }
    if (n) bb_push(channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return;
  }
  for (unsigned slot = 0; slot < CBQ_MAX_CLIENTS; slot++) {
    const uint32_t n = cbn_indication(&bb_nas, &bb_qmux, sub, slot, sdu, size, bb_out);
    if (n) bb_push(bb_qmux.client[slot].channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
  }
}
#endif

// QRTR data for one of the bridge's client ports: 1 when the port is the bridge's.
extern "C" int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, [[maybe_unused]] uint32_t src_port,
    const void *body, uint32_t size)
{
#if CBD_SM8750_DATA
  const bool nas_port = cbn_port(dst_port);
#else
  constexpr bool nas_port = false;
#endif
  if ((dst_port < CBQ_PORT_BASE || dst_port >= CBQ_PORT_BASE + CBQ_MAX_CLIENTS) && !nas_port) return 0;
  if (!bb_lock || !body) return 1;
  IOLockLock(bb_lock);
  const uint8_t *sdu = static_cast<const uint8_t *>(body);
#if CBD_SM8750_DATA
  if (nas_port) {
    const bool mav25 = bb_qmux.mav25;
    if (mav25) bb_nas_rx(dst_port - CBQ_NAS_POOL_PORT(0), src_node, src_port, sdu, size);
    IOLockUnlock(bb_lock);
    return mav25;
  }
#endif
  const struct cbq_result r = cbq_from_modem(&bb_qmux, dst_port, src_node, sdu, size, bb_out, sizeof bb_out);
  if (r.kind == CBQ_TO_HOST) bb_note_qmi_rx(r.service, sdu, size);
  if (r.kind == CBQ_TO_HOST && r.channel == CBQ_INTERNAL) {
    bb_trace("int-rx", 0, r.service, r.cid, static_cast<const uint8_t *>(body), size);
#if CBD_SM8750_DATA
    if (bb_qmux.mav25 && r.service == CBD_SVC_UIM && sdu[0] == CBQ_QMI_RESPONSE &&
        cbd_rd16(sdu + 3) == CBM_UIM_PROVISION && bb_diag_take(bb_uim_prov_replies, 4u))
      bb_diag_log.append("UIM38 r e=%x", cbd_error(sdu, size));
#endif
    if (!bb_qmux.mav25 && bb_uim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_uim_slot) {
      cbe_answer(&bb_esim, sdu, size, bb_now_ms());
#if CBD_SM8750_DATA
    } else {
      const auto *server = cbq_server_find(&bb_qmux, r.service);
      if (server && server->port == src_port && cbd_answer(&bb_data, r.service, sdu, size)) {
        if (bb_data_diag_replies < 16u) {
          bb_data_diag_replies++;
          kprintf("XGPU XBB DATA svc=%u msg=0x%x err=0x%x\n", r.service,
                  static_cast<uint32_t>(cbd_rd16(sdu + 3)), cbd_error(sdu, size));
        }
        if (r.service == CBD_SVC_DPM && bb_data.dpm_error) {
          bb_data.step = CBD_DONE;
          printf("COACHZ baseband: data port: DPM open error 0x%x\n", bb_data.dpm_error);
        } else {
          if (r.service == CBD_SVC_WDA && cbd_wda_usable(&bb_data) && size <= sizeof bb_wda_reply) {
            bb_wda_reply_size = size;
            memcpy(bb_wda_reply, sdu, size);
          }
          bb_data_step();
        }
      }
#else
    } else if (!bb_qmux.mav25 && cbd_answer(&bb_data, r.service, sdu, size)) {
      bb_data_step();
#endif
    }
  } else if (r.kind == CBQ_TO_HOST) {
#if CBD_SM8750_DATA
    if (r.service == CBM_SVC_DSD) {
      const unsigned msg = cbd_rd16(sdu + 3);
      const bool response = sdu[0] == CBQ_QMI_RESPONSE;
      if (((response && (msg == 0x004fu || msg == 0x004eu)) ||
           (sdu[0] == CBQ_QMI_INDICATION && msg == 0x0050u)) &&
          bb_diag_take(bb_dsd_events, 4u)) {
        const unsigned error = response ? cbd_error(sdu, size) : 0;
        uint32_t dds = UINT32_MAX;
        if (!error) {
          uint32_t len = 0;
          const uint8_t *v = cbd_find(sdu, size, 0x10u, &len);
          if (!v && msg == 0x0050u) v = cbd_find(sdu, size, 0x01u, &len);
          if (v && len == 1u) dds = v[0];
          else if (v && len == 4u) dds = cbd_rd32(v);
        }
        bb_diag_log.append("DSD%x %s dds=%d e=%x", msg, response ? "r" : "i", dds <= 3u ? int(dds) : -1, error);
      }
    }
#endif
    if (r.service == CBD_SVC_WDS) bb_pdp_note(dst_port, r.cid, r.channel, static_cast<const uint8_t *>(body), size);
    // A temporary eUICC card-status indication is not the restored logical SIM.
    if (bb_esim.freeze && r.service == CBE_SVC_UIM && size >= 7 &&
        sdu[0] == CBQ_QMI_INDICATION && cbd_rd16(sdu + 3) == 0x32u) {
      IOLockUnlock(bb_lock);
      return 1;
    }
    if (bb_qmux.mav25 && r.service == CBD_SVC_WDS && sdu[0] == CBQ_QMI_RESPONSE &&
        cbd_rd16(sdu + 3) == CBM_WDS_MODIFY_PROFILE) {
      auto &pending = bb_profiles[dst_port - CBQ_PORT_BASE];
      if (pending.pending && r.cid == pending.cid && r.channel == pending.channel && cbd_rd16(sdu + 1) == pending.txn) {
        cbd_wr16(bb_out + CBQ_HDR + 3, CBM_WDS_RESET_MODIFY_PROFILE);
        pending.pending = 0;
      }
    }
    const uint32_t channel = r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2;
    const uint32_t fixed = bb_qmux.mav25 ? 0 : cbe_card_status_fix(&bb_esim, r.service, sdu, size, bb_fix, sizeof bb_fix);
    if (fixed) {
      cbq_frame_header(bb_out, fixed, r.service, r.cid);
      memcpy(bb_out + CBQ_HDR, bb_fix, fixed);
    }
    const bool queued = bb_push(channel, bb_out, fixed ? CBQ_HDR + fixed : r.len);
    if (queued && bb_qmux.mav25 && r.service == CBD_SVC_WDS && sdu[0] == CBQ_QMI_RESPONSE &&
        cbd_rd16(sdu + 3) == CBP_SETTINGS && !cbd_error(sdu, size)) {
      const uint32_t slot = dst_port - CBQ_PORT_BASE;
      const auto &pdp = bb_pdp_clients[slot];
      if (pdp.active && pdp.family == 6 && cbp_mux_ok(pdp.mux) &&
          bb_pdp_owners[slot] == (1u + r.cid + (uint32_t(r.channel) << 8))) {
        const auto &dad = bb_pdp_dad[pdp.mux - 1u];
        for (uint32_t i = 0; i < dad.count; i++)
          bb_pdp_push_dad(channel, r.cid, dad.addrs[i]);
      }
    }
    // The UIM status and identity observers may reuse the outbound buffer for a BSP indication.
    if (r.service == CBD_SVC_UIM) {
      struct cbm_uim_cards cards;
      if (cbm_uim_card_status(&cards, sdu, size)) {
        const uint8_t removed = bb_cards.present_mask & ~cards.present_mask;
        for (unsigned slot = 0; slot < CBM_SIM_SLOTS; slot++) {
          if (removed & (1u << slot)) bb_sim_identity[slot] = {};
        }
        const bool changed = cards.present_mask != bb_cards.present_mask || cards.ready_mask != bb_cards.ready_mask;
#if CBD_SM8750_DATA
        bool app_changed = false;
        for (unsigned slot = 0; slot < CBM_SIM_SLOTS; slot++) {
          const auto &app = cards.app[slot];
          const auto &old = bb_cards.app[slot];
          app_changed |= app.type != old.type || app.state != old.state || app.pin != old.pin ||
                         (app.aid_len != 0) != (old.aid_len != 0);
        }
        if ((!bb_uim_card_events || changed || app_changed || cards.primary != bb_cards.primary ||
             cards.secondary != bb_cards.secondary) && bb_diag_take(bb_uim_card_events, 6u)) {
          const auto &s1 = cards.app[0], &s2 = cards.app[1];
          bb_diag_log.append("UIM p=%x r=%x pri=%x sec=%x s1=%u/%u/%u/%u s2=%u/%u/%u/%u",
                             cards.present_mask, cards.ready_mask, cards.primary, cards.secondary,
                             s1.type, s1.state, s1.pin, s1.aid_len != 0,
                             s2.type, s2.state, s2.pin, s2.aid_len != 0);
        }
#endif
        bb_cards = cards;
        if (bb_qmux.mav25 && changed) bb_activation_indicate();
      }
      bb_sim_answer(r, sdu, size);
    }
  }
  IOLockUnlock(bb_lock);
  return 1;
}

// On the Wi-Fi thread: QMI requests for the modem, then DEL_CLIENT for released clients.
extern "C" void coachz_baseband_poll(void)
{
  if (!bb_lock || !bb_send) return;
  bb_tx batch[16];
  uint32_t n = 0, released[16], r = 0, port;
#if CBD_SM8750_DATA
  const bool link_ready = coachz_modem_ipa_link_ready();
#endif
  IOLockLock(bb_lock);
#if CBD_SM8750_DATA
  bb_data_poll(link_ready);
  if (bb_qmux.mav25) {
    const struct cbq_server *nas_srv = cbq_server_find(&bb_qmux, CBD_SVC_NAS);
    if (nas_srv) {
      for (unsigned sub = 0; sub < CBQ_NAS_POOL_SUBS; sub++) {
        if (bb_nas.pool[sub].rebind_pending) {
          uint8_t sdu[14];
          const uint32_t slen = cbn_build_rebind(&bb_nas, sub, sdu);
          if (slen && bb_queue_tx(CBQ_NAS_POOL_PORT(sub), nas_srv->node, nas_srv->port, sdu, slen)) {
            bb_nas_rebinds++;
            kprintf("XGPU XBB NAS_REBIND sub=%u count=%u\n", sub, bb_nas_rebinds);
          }
        }
      }
    }
  }
#endif
  if (bb_qmux.mav25) bb_provision_step();
  else bb_esim_step();
  while (bb_tx_count && n < 16) {
    batch[n++] = bb_txq[bb_tx_head];
    bb_tx_head = (bb_tx_head + 1) % BB_TX;
    bb_tx_count--;
  }
  while (r < 16 && (port = cbq_next_release(&bb_qmux))) released[r++] = port;
  bb_stats.tx += n;
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) {
    bb_send(batch[i].local_port, batch[i].node, batch[i].port, batch[i].data, batch[i].len);
    IOFreeData(batch[i].data, batch[i].len);
  }
  for (uint32_t i = 0; i < r; i++)
    if (bb_del_client) bb_del_client(released[i]);
  bb_pdp_poll();
}

extern "C" void coachz_baseband_get_control_stats(struct coachz_baseband_control_stats *out)
{
  if (!out) return;
  *out = {};
  out->bootstage = static_cast<uint8_t>(__atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE));
  if (!__atomic_load_n(&bb_initialized, __ATOMIC_ACQUIRE)) return;
  IOLockLock(bb_lock);
  out->calls = bb_control.calls;
  out->resets = bb_control.resets;
  out->unsupported = bb_control.unsupported;
  out->last_unsupported = bb_control.last_unsupported;
  out->powered = bb_control.powered;
  out->in_reset = bb_control.in_reset;
  out->nas_resets = bb_nas_resets;
  out->nas_rebinds = bb_nas_rebinds;
  out->data_resets = bb_data_resets_cnt;
  IOLockUnlock(bb_lock);
}

extern "C" void coachz_baseband_get_stats(struct coachz_baseband_stats *stats)
{
  if (!stats) return;
  *stats = {};
  stats->bootstage = __atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE);
  if (!__atomic_load_n(&bb_initialized, __ATOMIC_ACQUIRE)) return;

  IOLockLock(bb_lock);
  *stats = bb_stats;
  stats->bootstage = __atomic_load_n(&bb_bootstage, __ATOMIC_ACQUIRE);
  stats->pdp_ifaces = __atomic_load_n(&bb_pdp_count, __ATOMIC_ACQUIRE);
  stats->sim_present_mask = bb_cards.present_mask;
  stats->sim_ready_mask = bb_cards.ready_mask;
  stats->sim_primary = bb_cards.primary;
  stats->sim_secondary = bb_cards.secondary;
  stats->prov_slot0 = bb_provision_slot[0];
  stats->prov_slot1 = bb_provision_slot[1];
  stats->prov_sent_mask = bb_provision_sent;
  if (cbq_server_find(&bb_qmux, 0x02u)) stats->server_mask |= COACHZ_BB_SERVICE_DMS;
  if (cbq_server_find(&bb_qmux, CBD_SVC_NAS)) stats->server_mask |= COACHZ_BB_SERVICE_NAS;
  if (cbq_server_find(&bb_qmux, CBD_SVC_UIM)) stats->server_mask |= COACHZ_BB_SERVICE_UIM;
  if (cbq_server_find(&bb_qmux, CBD_SVC_WDS)) stats->server_mask |= COACHZ_BB_SERVICE_WDS;
  if (cbq_server_find(&bb_qmux, 0x05u)) stats->server_mask |= COACHZ_BB_SERVICE_WMS;
  IOLockUnlock(bb_lock);
}

extern "C" size_t coachz_baseband_get_qmi_log(char *out, size_t cap)
{
  if (!out || !cap) return 0;
  size_t len = 0;
#if CBD_SM8750_DATA
  if (__atomic_load_n(&bb_initialized, __ATOMIC_ACQUIRE)) {
    char ioctls[BB_PDP_IOCTL_LOG_CAPACITY];
    bb_fmt_pdp_ioctls(ioctls);
    IOLockLock(bb_lock);
    char top[BB_QMI_TOP_CAPACITY];
    bb_fmt_qmi_top(top, sizeof top);
    bb_fmt_qmi_tail();
    const char *diag_separator = bb_diag_log.used && bb_wds_call_log.used ? "; " : "";
    char radio[CBQ_NAS_POOL_SUBS][BB_RAD_SUB_CAPACITY];
    for (unsigned sub = 0; sub < CBQ_NAS_POOL_SUBS; ++sub) bb_fmt_radio_sub(sub, radio[sub]);
    char calls[BB_RAD_CALL_CAPACITY] = {};
    if (bb_qmux.mav25)
      snprintf(calls, sizeof calls, " vd=%u/%x ve=%u vi=%u/%d/%d wms=%u/%u/%u/%x/%lld",
               bb_radio.voice_dial, bb_radio.voice_error, bb_radio.voice_end, bb_radio.voice_ind,
               bb_radio.voice_state, bb_radio.voice_type, bb_radio.wms_tx, bb_radio.wms_injected,
               bb_radio.wms_ok, bb_radio.wms_error, static_cast<long long>(bb_radio.wms_message_id));
    const int n = snprintf(out, cap, "DIAG: %s%s%s%s\nAPP: mask=0x%x en=%u calls=%u%s\n"
                           "RAD: %s %s a5=%u[%s]%s dad=%u\n%s%s%sTAIL: %s\nQMI: %s",
                           bb_diag_text, diag_separator, bb_wds_call_text,
                           calls + (calls[0] && !bb_diag_log.used && !bb_wds_call_log.used),
                           bb_appender_sel_mask, static_cast<unsigned>(bb_appender_en), bb_appender_calls, ioctls,
                           radio[0], radio[1], bb_radio.wds_a5_cnt, bb_radio.wds_a5_tags, calls, bb_dad_5561_tx,
                           top[0] ? "TOP: " : "", top, top[0] ? "\n" : "", bb_qmi_tail_text, bb_qmi_log);
    if (n > 0) {
      const size_t total = static_cast<size_t>(n);
      len = total < cap ? total : cap - 1;
    }
    IOLockUnlock(bb_lock);
  }
#endif
  out[len] = '\0';
  return len;
}

extern "C" void coachz_baseband_get_data_state(struct coachz_baseband_data_state *state)
{
  if (!state) return;
  *state = {};
  if (!__atomic_load_n(&bb_initialized, __ATOMIC_ACQUIRE)) return;

  uint32_t active[CBP_INTERFACES] = {};
  IOLockLock(bb_lock);
  if (bb_data.step != CBD_IDLE) {
    state->dpm_done = bb_data.has_dpm && !bb_data.dpm_error;
    state->wda_done = bb_data.step == CBD_DONE && cbd_wda_usable(&bb_data);
    state->dl_dap = bb_data.dl_dap == 0xffffffffu ? 0 : bb_data.dl_dap;
    state->ul_dap = bb_data.ul_dap == 0xffffffffu ? 0 : bb_data.ul_dap;
    state->dpm_error = bb_data.dpm_error;
    state->wda_error = bb_data.wda_error;
  }
  bb_pdp_active(active);
  IOLockUnlock(bb_lock);

  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    if (active[i] & cbp_family_bit(4)) state->pdp_ipv4_mask |= 1u << i;
    if (active[i] & cbp_family_bit(6)) state->pdp_ipv6_mask |= 1u << i;
    if (__atomic_load_n(&bb_pdp_initialized, __ATOMIC_ACQUIRE) &&
        bb_pdp_ifaces[i].ifp && (ifnet_flags(bb_pdp_ifaces[i].ifp) & IFF_UP))
      state->pdp_up_mask |= 1u << i;
  }
  state->pdp_active_mask = state->pdp_ipv4_mask | state->pdp_ipv6_mask;
}

extern "C" void coachz_baseband_report(unsigned second)
{
  if (!bb_lock || !bb_published) return;
  bb_pdp_report(second);
  IOLockLock(bb_lock);
  uint32_t clients = 0, servers = 0;
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; i++) clients += bb_qmux.client[i].used;
  for (uint32_t i = 0; i < CBQ_MAX_SERVERS; i++) servers += bb_qmux.server[i].present;
  printf("COACHZ baseband: %u s: %u QMI services, %u clients, dropped %u/%u; sahara state %u, %u executes, %u requests; board calls %u (%u unsupported); data port step %u, %u endpoints named, %u activations\n",
         second, servers, clients, bb_qmux.dropped, bb_tx_dropped, bb_sahara.state, bb_sahara.executes, bb_sahara.requests, bb_control.calls, bb_control.unsupported,
         bb_data.step, bb_endpoint_fixes, bb_activations);
  printf("COACHZ qmi: %u s: %u trace lines, %u held back by the budget\n", second, bb_trace_lines, bb_trace_held);
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) {
    const bb_channel *ch = &bb_ch[c];
    if (ch->opens)
      printf("COACHZ baseband: %s: opens %u, in %u frames %u bytes, out %u frames %u bytes, dropped %u, queued %u, reads waiting %u\n",
             cbh_published[c], ch->opens, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->frames_dropped, ch->count,
             ch->reads_waiting);
  }
  IOLockUnlock(bb_lock);
}
