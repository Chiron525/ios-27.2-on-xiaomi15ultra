// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef XUANYUAN_MODEM_IPA_H
#define XUANYUAN_MODEM_IPA_H

#include <stdint.h>

constexpr uint32_t kXuanyuanIpaService = 49;
constexpr uint32_t kXuanyuanIpaInstance = 0x101;
constexpr uint32_t kXuanyuanIpaRemoteInstance = 0x201;
constexpr uint32_t kXuanyuanIpaPort = 0x4016;
constexpr uint16_t kXuanyuanIpaSmemItem = 497;
constexpr uint32_t kXuanyuanIpaSmemBytes = 0xd800;

struct XuanyuanIpaOps {
    void *context;
    int (*loadFirmware)(void *, bool &claimed);
    bool (*shutdownFirmware)(void *);
    bool (*sendQmi)(void *, uint32_t, uint32_t, const void *, unsigned);
};
using XuanyuanIpaReceive = void (*)(uint32_t mux, const uint8_t *, uint32_t, uint32_t ipVersion);

int xuanyuan_ipa_start(const XuanyuanIpaOps &, uint64_t statsPa, volatile uint8_t *stats);
void xuanyuan_ipa_register_sysctl();
void xuanyuan_ipa_log_summary();
void xuanyuan_ipa_quiesce();
void xuanyuan_ipa_stop();
bool xuanyuan_ipa_available();
bool xuanyuan_ipa_busy();
uint32_t xuanyuan_ipa_smp2p(uint32_t incoming, bool appeared);
void xuanyuan_ipa_server(uint32_t node, uint32_t port, bool online);
void xuanyuan_ipa_link_down();
void xuanyuan_ipa_qmi(uint32_t node, uint32_t port, const uint8_t *, unsigned);
bool xuanyuan_ipa_poll(XuanyuanIpaReceive);
int xuanyuan_ipa_send(uint32_t mux, const uint8_t *, uint32_t);

#endif
