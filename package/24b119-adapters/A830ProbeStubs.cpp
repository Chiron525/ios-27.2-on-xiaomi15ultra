// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stubs for the v38 boot-probe symbols the A830 board glue optionally calls. The 24A446
// adapter package does not ship those probes, so the observations are simply absent.
#include <stdint.h>
#include <IOKit/IOLib.h>

extern "C" bool xuanyuan_gop_handoff_observing(void) { return false; }
extern "C" bool xuanyuan_icon_timing_active(void) { return false; }
extern "C" bool xuanyuan_replay_fences_active(void) { return false; }
extern "C" void xuanyuan_a830_fence_outcomes(uint64_t *) {}

// The 24A446 ArmCpu driver exports only armcpu_spi_attach/count. The GPU driver's
// enable/disable hooks of the wired GIC lines have no other definition; a strong
// "unsupported" answer keeps the static link complete and is honest for the early stages.
extern "C" IOReturn armcpu_spi_disable(uint32_t) { return kIOReturnUnsupported; }
extern "C" IOReturn armcpu_spi_enable(uint32_t) { return kIOReturnUnsupported; }

// The publish shell calls this when the task that used the GOP hand-off went away; the
// 24A446 GOP presenter does not track hand-off connections yet, so a no-op is correct.
extern "C" void native_gop_handoff_closed(task_t) {}

// Weak fallback for AWDL/BT coexistence when QcaBluetooth is not linked into the kernel.
// Overridden automatically by XuanyuanBluetooth.inc when Bluetooth is enabled.
extern "C" __attribute__((weak)) void xuanyuan_bt_set_awdl_coex(int) {}

#if defined(XY_WIFI_STUBS)
// Weak no-op stubs used ONLY when building without Ath12kWifi (libAth12kWifi.a).
// Real Ath12kWifi builds do not define XY_WIFI_STUBS and link the real driver.
#include <stddef.h>
struct nw_lx_platform;
struct nw_board;
struct nw_bss_info;
struct nw_control_builder;
struct nw_control_view;
struct nw_control_transport;
struct nw_control_stats;
struct nw_wifi_stats { uint32_t stage, scans, frames, beacons, bss_seen; int last_err; };
extern "C" {
__attribute__((weak)) struct nw_wifi_stats nw_wifi_stats = {};
__attribute__((weak)) volatile uint64_t nw_wifi_where[4] = {};
__attribute__((weak)) void nw_wifi_set_platform(const struct nw_lx_platform *) {}
__attribute__((weak)) int nw_wifi_control_transport_set(const struct nw_control_transport *) { return -1; }
__attribute__((weak)) int nw_wifi_control_attach(uint64_t *) { return -1; }
__attribute__((weak)) void nw_wifi_control_detach(uint64_t) {}
__attribute__((weak)) int nw_wifi_control_receive(uint64_t, size_t, int (*)(void *, void *, size_t), void *) { return -1; }
__attribute__((weak)) void nw_wifi_control_writable(uint64_t) {}
__attribute__((weak)) void nw_wifi_control_stats_get(struct nw_control_stats *) {}
__attribute__((weak)) int nw_control_begin(struct nw_control_builder *, void *, size_t, unsigned, unsigned, uint32_t, uint64_t, uint64_t, int) { return -1; }
__attribute__((weak)) int nw_control_put_u32(struct nw_control_builder *, unsigned, uint32_t) { return -1; }
__attribute__((weak)) int nw_control_decode(const void *, size_t, struct nw_control_view *) { return -1; }
__attribute__((weak)) const void *nw_control_get(const struct nw_control_view *, unsigned, size_t *) { return nullptr; }
__attribute__((weak)) int nwk_nw_control_put(struct nw_control_builder *, unsigned, const void *, size_t) { return -1; }
__attribute__((weak)) int nw_wifi_start(const struct nw_lx_platform *, const struct nw_board *) { return -1; }
__attribute__((weak)) void nw_wifi_stop(void) {}
__attribute__((weak)) int nw_wifi_step(void) { return 0; }
__attribute__((weak)) int nwk_nw_wifi_control_pending(void) { return 0; }
__attribute__((weak)) size_t nw_wifi_diag_read(unsigned, size_t, uint8_t *, size_t) { return 0; }
__attribute__((weak)) void nw_wifi_irq_mode(int) {}
__attribute__((weak)) int nw_wifi_scan(const uint8_t *, size_t) { return -1; }
__attribute__((weak)) int nw_wifi_bss_count(void) { return 0; }
__attribute__((weak)) int nw_wifi_bss_get(int, struct nw_bss_info *) { return -1; }
__attribute__((weak)) int xuanyuan_wifi_publish_net(void) { return -1; }
}
#endif
