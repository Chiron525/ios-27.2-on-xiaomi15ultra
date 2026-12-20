// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

using XuanyuanGpsTxFn = bool (*)(void *ctx, uint32_t node, uint32_t port,
                                const uint8_t *data, uint32_t length);

void xuanyuan_gps_register_sysctl();

// Transport callbacks run only on the modem worker.
void xuanyuan_gps_bind(XuanyuanGpsTxFn tx, void *ctx);
void xuanyuan_gps_server(uint32_t node, uint32_t port, uint32_t instance, bool added);
void xuanyuan_gps_receive(uint32_t srcPort, const uint8_t *data, uint32_t length);
void xuanyuan_gps_poll(uint32_t bootstage);
bool xuanyuan_gps_quiesce();
