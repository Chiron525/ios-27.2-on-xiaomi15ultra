/* Minimal clean-room ABI header used only when building A830Probe without Ath12kWifi. */
#ifndef NW_CONTROL_ENDPOINT_STUB_H
#define NW_CONTROL_ENDPOINT_STUB_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define NW_CONTROL_NAME "org.unixnu.wifi.control"
#define NW_CONTROL_MAGIC 0x3143574eu
#define NW_CONTROL_VERSION 1
#define NW_CONTROL_MAX_MESSAGE 65536u
#define NW_CONTROL_HEADER_SIZE 40u
#define NW_CONTROL_GET_SESSION 1
enum nw_control_kind { NW_CONTROL_REQUEST = 1, NW_CONTROL_REPLY, NW_CONTROL_EVENT };
enum nw_control_status {
  NW_CONTROL_OK, NW_CONTROL_INVALID, NW_CONTROL_BUSY, NW_CONTROL_NOT_READY,
  NW_CONTROL_AUTH_FAILED, NW_CONTROL_TIMED_OUT, NW_CONTROL_UNSUPPORTED,
  NW_CONTROL_NO_MEMORY, NW_CONTROL_NOT_FOUND, NW_CONTROL_DRIVER_FAILED,
  NW_CONTROL_STALE, NW_CONTROL_STATUS_MAX
};
enum nw_control_operation {
  NW_CONTROL_INFO = 1, NW_CONTROL_SCAN, NW_CONTROL_GET_BSS,
  NW_CONTROL_AUTHENTICATE, NW_CONTROL_ASSOCIATE, NW_CONTROL_DEAUTHENTICATE,
  NW_CONTROL_SET_KEY, NW_CONTROL_SET_PORT, NW_CONTROL_TX_EAPOL,
  NW_CONTROL_SET_OPERSTATE, NW_CONTROL_GET_CHANNELS, NW_CONTROL_REPORT_RESULT,
  NW_CONTROL_SEND_MGMT, NW_CONTROL_COMMAND_MAX,
  NW_CONTROL_READY = 0x100, NW_CONTROL_SCAN_STARTED, NW_CONTROL_SCAN_DONE,
  NW_CONTROL_AUTH_FRAME, NW_CONTROL_ASSOC_RESULT, NW_CONTROL_DISCONNECTED,
  NW_CONTROL_RX_EAPOL, NW_CONTROL_EAPOL_STATUS, NW_CONTROL_JOIN_REQUEST,
  NW_CONTROL_DISCONNECT_REQUEST, NW_CONTROL_POWER_REQUEST, NW_CONTROL_SCAN_REQUEST,
  NW_CONTROL_AUTH_TIMEOUT, NW_CONTROL_ASSOC_TIMEOUT, NW_CONTROL_WIRELESS_EVENT,
  NW_CONTROL_EVENT_MAX
};
enum nw_control_attribute {
  NW_CONTROL_ATTR_IFNAME = 1, NW_CONTROL_ATTR_MAC, NW_CONTROL_ATTR_BSSID,
  NW_CONTROL_ATTR_SSID, NW_CONTROL_ATTR_FREQUENCY, NW_CONTROL_ATTR_IE,
  NW_CONTROL_ATTR_AUTH_TYPE, NW_CONTROL_ATTR_REASON, NW_CONTROL_ATTR_CIPHER,
  NW_CONTROL_ATTR_KEY_INDEX, NW_CONTROL_ATTR_KEY_FLAGS, NW_CONTROL_ATTR_KEY,
  NW_CONTROL_ATTR_KEY_SEQUENCE, NW_CONTROL_ATTR_AUTHORIZED, NW_CONTROL_ATTR_EAPOL,
  NW_CONTROL_ATTR_NO_ENCRYPT, NW_CONTROL_ATTR_COOKIE, NW_CONTROL_ATTR_STATUS_CODE,
  NW_CONTROL_ATTR_SCAN_SSIDS, NW_CONTROL_ATTR_SCAN_FREQUENCIES,
  NW_CONTROL_ATTR_BSS_INDEX, NW_CONTROL_ATTR_SIGNAL, NW_CONTROL_ATTR_CAPABILITY,
  NW_CONTROL_ATTR_BEACON_INTERVAL, NW_CONTROL_ATTR_AGE, NW_CONTROL_ATTR_FRAME,
  NW_CONTROL_ATTR_CIPHERS, NW_CONTROL_ATTR_FEATURES, NW_CONTROL_ATTR_MAX_SCAN_SSIDS,
  NW_CONTROL_ATTR_MAX_SCAN_IE, NW_CONTROL_ATTR_CHANNELS, NW_CONTROL_ATTR_OPERSTATE,
  NW_CONTROL_ATTR_PASSWORD, NW_CONTROL_ATTR_PAIRWISE_CIPHER,
  NW_CONTROL_ATTR_GROUP_CIPHER, NW_CONTROL_ATTR_AKM, NW_CONTROL_ATTR_MFP,
  NW_CONTROL_ATTR_PREVIOUS_BSSID, NW_CONTROL_ATTR_LOCAL_ONLY,
  NW_CONTROL_ATTR_ETHERTYPE, NW_CONTROL_ATTR_ACKED, NW_CONTROL_ATTR_REQUEST_IE,
  NW_CONTROL_ATTR_NO_ACK, NW_CONTROL_ATTR_WAIT, NW_CONTROL_ATTR_NO_CCK,
  NW_CONTROL_ATTR_COUNT
};
struct nw_control_header {
  uint32_t magic; uint16_t version, kind, operation, reserved;
  uint32_t sequence, length; int32_t status; uint64_t session, generation;
};
struct nw_control_builder { uint8_t *bytes; size_t length, capacity; uint64_t attributes; };
struct nw_control_view { struct nw_control_header header; const uint8_t *bytes; uint64_t attributes; };
enum nw_control_send_result { NW_CONTROL_SEND_OK, NW_CONTROL_SEND_AGAIN, NW_CONTROL_SEND_CLOSED };
struct nw_control_transport {
  void *context;
  int (*send)(void *context, uint64_t session, const void *bytes, size_t length);
  void (*wake)(void *context);
};
struct nw_control_stats {
  uint64_t accepted, dispatched, replies, events, malformed, stale_sessions, rx_full, tx_full, send_retries;
  size_t rx_bytes, tx_bytes; unsigned rx_items, tx_items;
  uint64_t connections, disconnections, active_session;
  unsigned last_operation, last_status;
};
int nw_control_begin(struct nw_control_builder *builder, void *buffer, size_t capacity,
                     unsigned kind, unsigned operation, uint32_t sequence, uint64_t session, uint64_t generation, int status);
int nw_control_put_u32(struct nw_control_builder *builder, unsigned attribute, uint32_t value);
int nw_control_decode(const void *bytes, size_t length, struct nw_control_view *view);
const void *nw_control_get(const struct nw_control_view *view, unsigned attribute, size_t *length);
int nw_wifi_control_transport_set(const struct nw_control_transport *transport);
int nw_wifi_control_attach(uint64_t *session);
void nw_wifi_control_detach(uint64_t session);
int nw_wifi_control_receive(uint64_t session, size_t length, int (*reader)(void *, void *, size_t), void *context);
void nw_wifi_control_writable(uint64_t session);
void nw_wifi_control_stats_get(struct nw_control_stats *stats);
#ifdef __cplusplus
}
#endif
#endif
