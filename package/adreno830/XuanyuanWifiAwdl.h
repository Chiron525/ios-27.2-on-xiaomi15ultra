// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef XUANYUAN_WIFI_AWDL_H
#define XUANYUAN_WIFI_AWDL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <net/kpi_interface.h>
#include <sys/kpi_mbuf.h>

#ifdef __cplusplus
extern "C" {
#endif

void xuanyuan_wifi_awdl_start(const uint8_t primary_mac[6]);
void xuanyuan_wifi_awdl_sleep_quiesce(void);
void xuanyuan_wifi_awdl_radio_power(int on);

bool xuanyuan_awdl_if_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                            int (*kernelRequest)(unsigned long, void *, void *, uint32_t));
void xuanyuan_awdl_if_link(bool up);
ifnet_t xuanyuan_awdl_ifnet(void);
bool xuanyuan_awdl_if_mac(uint8_t out[6]);
void xuanyuan_awdl_if_post_event(uint32_t code, const void *payload, size_t length);
void xuanyuan_awdl_if_iouc_stats(uint32_t *clients_out, uint32_t *events_out,
                                 uint32_t *if_up_out, uint32_t *link_out);

#ifdef __cplusplus
}
#endif

#endif
