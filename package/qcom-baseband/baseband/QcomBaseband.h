/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef QCOM_BASEBAND_H
#define QCOM_BASEBAND_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int coachz_baseband_enabled(void);
void coachz_baseband_configure(void (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t));
void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port);
void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port);
int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t src_port, const void *body, uint32_t size);
void coachz_baseband_poll(void);
void coachz_baseband_report(unsigned second);
/* Owner-thread readiness update. A pre-configuration update becomes the initial property. */
void coachz_baseband_set_bootstage(uint32_t stage);

#define COACHZ_BB_SERVICE_DMS (1u << 0)
#define COACHZ_BB_SERVICE_NAS (1u << 1)
#define COACHZ_BB_SERVICE_UIM (1u << 2)
#define COACHZ_BB_SERVICE_WDS (1u << 3)
#define COACHZ_BB_SERVICE_WMS (1u << 4)

struct coachz_baseband_stats {
    uint32_t bootstage, server_mask;
    uint32_t sim_present_mask, sim_ready_mask; /* logical slots 1 and 2 */
    uint32_t tx, rx, indications, private_requests;
    uint32_t pdp_ifaces;
    uint32_t sim_primary, sim_secondary; /* GW provisioning session mappings */
    uint32_t prov_slot0, prov_slot1, prov_sent_mask;
};
struct coachz_baseband_control_stats {
    uint32_t calls;
    uint32_t resets;
    uint32_t unsupported;
    uint32_t last_unsupported;
    uint8_t powered;
    uint8_t in_reset;
    uint8_t bootstage;
    uint8_t pad0;
    uint32_t nas_resets;
    uint32_t nas_rebinds;
    uint32_t data_resets;
};

void coachz_baseband_get_stats(struct coachz_baseband_stats *stats);
void coachz_baseband_get_control_stats(struct coachz_baseband_control_stats *stats);

#define COACHZ_BB_QMI_LOG_CAPACITY 4608u
/* Copies at most cap - 1 bytes plus NUL, returning bytes copied without the NUL. */
size_t coachz_baseband_get_qmi_log(char *out, size_t cap);

/* Data path status. Each PDP mask uses bit n for pdp_ip<n>. */
struct coachz_baseband_data_state {
    uint32_t dpm_done, wda_done, dl_dap, ul_dap;
    uint32_t pdp_active_mask, pdp_ipv4_mask, pdp_ipv6_mask;
    uint32_t pdp_up_mask, dpm_error, wda_error;
};
void coachz_baseband_get_data_state(struct coachz_baseband_data_state *state);

/* Implemented by the board data adapter; called on the QRTR/IPA owner thread. */
int coachz_modem_data_send(uint32_t mux, const uint8_t *ip, uint32_t length);
void coachz_modem_data_receiver(void (*receiver)(uint32_t mux, const uint8_t *ip, uint32_t length, uint32_t ip_version));
#ifdef __cplusplus
}
#endif
#endif
