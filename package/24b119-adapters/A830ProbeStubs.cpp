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
