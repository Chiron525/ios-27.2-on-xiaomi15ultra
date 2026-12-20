#!/usr/bin/env python3
"""Build the isolated Wave 80 storage archive with UFS Auto-Hibern8 diagnostics."""
import os
import shutil
import subprocess
import sys
from pathlib import Path
from textwrap import indent

BASE = Path("/root/work/xuanyuan-24B119")
BASELINE_SRC = BASE / "storage-24B119-unified-src"
SRC = BASE / "boot390-isolated/release/storage-src"
OUT = BASE / "boot390-isolated/release/storage-runtime"
TREE = BASE / "out-xuanyuan-unified/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree"
V38 = Path("/root/work/xuanyuan-v38-irq-v44")
LOCAL_STORAGE_INPUTS = Path("/mnt/d/unixnu/.build/host-inputs/xuanyuan/work/ipados-27.0.1-24A446/sm8750-boot/storage")
BH547 = Path("/mnt/d/unixnu/.build/host-inputs/work-bh547")


def replace_once(path: Path, source: str, anchor: str, replacement: str) -> str:
    count = source.count(anchor)
    if count != 1:
        raise ValueError(f"{path}: expected one match for {anchor.strip()!r}, found {count}")
    return source.replace(anchor, replacement, 1)


def patch_ufs_cache(path: Path) -> str:
    source = replace_once(
        path,
        path.read_text(),
        """\
    // Keep >= 1.5 GiB (393,216 * 4 KiB pages) free for iPadOS + xpool=1024 + userspace.
    if (vm_page_free_count < 393216u) {
""",
        """\
    // Keep >= 2.0 GiB (524,288 * 4 KiB pages) free for iOS 27.2 + xpool=2048 + userspace + PosterBoard.
    if (vm_page_free_count < 524288u) {
""",
    )
    source = replace_once(
        path,
        source,
        '  const unsigned maxForVolume = (strcmp (label, "SystemOS") == 0) ? 3584u : 1024u;\n',
        '  const unsigned maxForVolume = (strcmp (label, "SystemOS") == 0) ? 1536u : 384u;\n',
    )
    integrity_counter = "volatile uint32_t native_ufs_integrity_failures = 0;\n"
    source = replace_once(
        path,
        source,
        integrity_counter,
        integrity_counter + 'extern "C" volatile uint32_t xuanyuan_ufs_live_diag[4] = {0, 0, 0, 0};\n',
    )

    # The cache lock is held at all three publication sites.
    stores = """\
if (label[0] == 'S' && strcmp(label, "SystemOS") == 0) {
  __atomic_store_n(&xuanyuan_ufs_live_diag[0], compressedUsage->allocated_slots, __ATOMIC_RELAXED);
  __atomic_store_n(&xuanyuan_ufs_live_diag[1], static_cast<uint32_t>(compressedUsage->alloc_failures),
                   __ATOMIC_RELAXED);
  __atomic_store_n(&xuanyuan_ufs_live_diag[2], static_cast<uint32_t>(compressedUsage->misses),
                   __ATOMIC_RELAXED);
  __atomic_store_n(&xuanyuan_ufs_live_diag[3],
                   static_cast<uint32_t>(__atomic_load_n(&compressedUsage->inflate_ticks, __ATOMIC_RELAXED) / 19200ull),
                   __ATOMIC_RELAXED);
}
"""
    alloc_failure = "          ++compressedUsage->alloc_failures;\n"
    early_break = """\
          IOLockUnlock (windowLock);
          result = kIOReturnNoMemory;
          break;
"""
    source = replace_once(
        path,
        source,
        alloc_failure + early_break,
        alloc_failure + indent(stores, "          ") + early_break,
    )

    miss_placement_end = """\
            compressedUsage->chunk_to_slot[chunk] = static_cast<int16_t> (best);
          }
        }
"""
    source = replace_once(
        path,
        source,
        miss_placement_end,
        miss_placement_end + indent(stores, "        "),
    )

    stats_end = """\
    par = compressedUsage->max_parallel;
    wcnt = compressedUsage->inflight_waits;
"""
    return replace_once(path, source, stats_end, stats_end + indent(stores, "    "))


def patch_cpu_boost(path: Path) -> str:
    return replace_once(
        path,
        path.read_text(),
        "      const unsigned tgtIdx = (mode == 1u && count >= 3u) ? (count - 3u) : (count - 1u);\n",
        """\
      const uint32_t maxBootKhz = (d == 0u) ? 2400000u : 2649600u;
      unsigned tgtIdx = 0u;
      if (mode == 1u) {
        for (unsigned i = 0; i < count; ++i) {
          if (levels[i].perfVal <= maxBootKhz) {
            tgtIdx = i;
          }
        }
      } else {
        tgtIdx = count - 1u;
      }
""",
    )


def patch_ufs_ahit(path: Path, source: str) -> str:
    host_end = "0, nullptr, nullptr, 0, nullptr, false };\n"
    source = replace_once(path, source, host_end, host_end + """
constexpr uint32_t kAhitSupported = 1u << 23;
constexpr uint32_t kAhit50Ms = 0x00000c32u; // 50 ticks at the 1 ms scale.
static uint32_t gAhitCap, gAhitHwVer, gAhitCfg, gAhitBefore, gQuiesceCalls;
static uint32_t gUfsIoErrors;

static void countUfsIoError (IOReturn result)
{
  if (result == kIOReturnIOError || result == kIOReturnTimeout)
    __atomic_fetch_add (&gUfsIoErrors, 1u, __ATOMIC_RELAXED);
}
""")
    source = replace_once(
        path, source,
        "static IOReturn recordTransport (IOReturn result, uint32_t ocs)\n{\n",
        "static IOReturn recordTransport (IOReturn result, uint32_t ocs)\n{\n  countUfsIoError (result);\n",
    )
    ready = "      gHost.ready = true;\n"
    source = replace_once(path, source, ready, ready + r"""
      gAhitCap = read32 (gHost.hc, 0x00);
      gAhitHwVer = read32 (gHost.hc, 0x100);
      gAhitCfg = read32 (gHost.hc, 0xfc);
      gAhitBefore = read32 (gHost.hc, 0x18);
      uint32_t ahitAfter = gAhitBefore;
      if (gAhitCap & kAhitSupported) {
        hostWrite (0x18, kAhit50Ms);
        ahitAfter = read32 (gHost.hc, 0x18);
      }
      static bool loggedAhit;
      if (!loggedAhit) {
        loggedAhit = true;
        kprintf ("XGPU XUFS AHIT cap=0x%08x ver=0x%08x cfg=0x%08x ahit=0x%x->0x%x\n",
                 gAhitCap, gAhitHwVer, gAhitCfg, gAhitBefore, ahitAfter);
      }
""")
    # HCE is stopped during the existing warm-reset path. Restore AHIT once
    # the link and its original profile have passed the readback check.
    reset = "    const bool passed = changed && hostWarmResetProbe (&why, guardProbe, pad, savedPad, before);\n"
    source = replace_once(
        path, source, reset,
        "    if (changed && (gAhitCap & kAhitSupported)) hostWrite (0x18, 0u);\n"
        + reset
        + "    if (passed && (gAhitCap & kAhitSupported)) hostWrite (0x18, kAhit50Ms);\n",
    )
    anchor = 'namespace {\nstatic uint32_t be32w (const uint8_t *at)\n'
    return replace_once(path, source, anchor, """extern "C" void xuanyuan_ufs_quiesce (void)
{
  if (!gHost.lock) return;
  IOLockLock (gHost.lock);
  if (!gHost.hc || !gHost.ready) {
    IOLockUnlock (gHost.lock);
    return;
  }
  ++gQuiesceCalls;
#if defined(BH547_UFS_QUEUED_IO)
  // Exclude new reservations while existing reads retire and doorbells drain.
  __atomic_fetch_or (&gUfsReadState, kUfsReadGateClosed, __ATOMIC_ACQ_REL);
#endif
  hostWrite (0x18, 0u);
  uint64_t deadline;
  clock_interval_to_deadline (50, kMillisecondScale, &deadline);
  bool idle;
  do {
    idle = read32 (gHost.hc, 0x58) == 0 && read32 (gHost.hc, 0x78) == 0;
#if defined(BH547_UFS_QUEUED_IO)
    idle = idle && !(__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadMask);
#endif
    if (idle) break;
    IODelay (25);
  } while (mach_absolute_time () < deadline);

  constexpr uint32_t kUicComplete = 0x400u;
  const uint32_t hcs = read32 (gHost.hc, 0x30);
  if (idle && hcs != 0xffffffffu && (hcs & 0x8u)) {
    hostWrite (0x20, kUicComplete); // Clear a stale completion before submitting.
    hostWrite (0x90, 0x18u); // DME_HIBERNATE_EXIT
    clock_interval_to_deadline (50, kMillisecondScale, &deadline);
    do {
      const uint32_t status = read32 (gHost.hc, 0x20);
      if (status == 0xffffffffu) break;
      if (status & kUicComplete) {
        hostWrite (0x20, kUicComplete);
        break;
      }
      IODelay (25);
    } while (mach_absolute_time () < deadline);
  }
  hostUnlockExclusive ();
}

extern "C" void xuanyuan_ufs_get_ahit_diag (uint32_t out[8])
{
  if (!out) return;
  auto *lock = gHost.lock;
  if (lock) IOLockLock (lock);
  out[0] = gAhitCap;
  out[1] = gAhitHwVer;
  out[2] = gAhitCfg;
  out[3] = gAhitBefore;
  out[4] = gHost.hc && gHost.ready ? read32 (gHost.hc, 0x18) : 0;
  out[5] = __atomic_load_n (&gUfsIoErrors, __ATOMIC_RELAXED);
  out[6] = gQuiesceCalls;
  const uint64_t lun5Writes = xuanyuan_efs_lun5_write_count ();
  out[7] = lun5Writes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t> (lun5Writes);
  if (lock) IOLockUnlock (lock);
}

""" + anchor)


def main():
    for directory in (SRC, OUT):
        if directory.resolve() != directory:
            raise ValueError(f"Expected an isolated storage path: {directory}")
    if not SRC.exists():
        shutil.copytree(BASELINE_SRC, SRC, ignore=shutil.ignore_patterns("__pycache__"))

    du = SRC / "DadaUfs.cpp"
    du_bak = SRC / "DadaUfs.cpp.phase1.orig"
    if not du_bak.exists():
        shutil.copy2(du, du_bak)
        print(f"Backed up {du} -> {du_bak.name}")
    shutil.copy2(du_bak, du)

    cpu_boost = SRC / "Sm8750CpuBoost.h"
    cpu_boost_bak = SRC / "Sm8750CpuBoost.h.phase1.orig"
    if not cpu_boost_bak.exists():
        shutil.copy2(cpu_boost, cpu_boost_bak)
        print(f"Backed up {cpu_boost} -> {cpu_boost_bak.name}")
    shutil.copy2(cpu_boost_bak, cpu_boost)

    lib_orig = OUT / "libXuanyuanStorage.a"
    lib_bak = OUT / "libXuanyuanStorage.a.phase1.orig"
    if lib_orig.exists() and not lib_bak.exists():
        shutil.copy2(lib_orig, lib_bak)
        print(f"Backed up {lib_orig} -> {lib_bak.name}")

    # Extract exact DadaUfs.cpp Wi-Fi DMA + xuanyuan_wifi_vfs_read patch from 00-build-ufs-wifi.sh
    script_text = (BH547 / "00-build-ufs-wifi.sh").read_text()
    i0 = script_text.index("# 2. Patch isolated DadaUfs.cpp")
    i1 = script_text.index('du.write_text(du_text, newline="\\n")')
    py_snippet = script_text[i0:i1] + 'du.write_text(du_text, newline="\\n")\n'
    env_old = os.environ.get("BH547_TRANSLATED_DMA")
    os.environ["BH547_TRANSLATED_DMA"] = "1"
    try:
        ns = {"src": SRC, "os": os, "Path": Path}
        exec(compile(py_snippet, "00-build-ufs-wifi.sh#patch", "exec"), ns)
    finally:
        if env_old is None:
            os.environ.pop("BH547_TRANSLATED_DMA", None)
        else:
            os.environ["BH547_TRANSLATED_DMA"] = env_old

    # Also append XuanyuanAdspStorage.inc (Phase 2D ADSP firmware reader on UFS LUN 4 modem_a)
    adsp_inc = BH547 / "audio/XuanyuanAdspStorage.inc"
    if adsp_inc.is_file():
        du_cur = du.read_text()
        if "xuanyuan_adsp_firmware_open" not in du_cur:
            du.write_text(du_cur + "\n" + adsp_inc.read_text(), newline="\n")
            print(f"Appended {adsp_inc.name} to {du}")

    with du.open("a", encoding="utf-8", newline="\n") as stream:
        stream.write('\n#include "XuanyuanModemStorage.inc"\n')

    # Phase 2E: read-only offline IPA transfer window reader in unused 1.72 GiB linux gap
    # (abs_lba 123717627..123979770, safely between SHNGROOT end 123714554 and SHNGDATA start 124167034)
    du_cur = du.read_text()
    if "xuanyuan_ipa_window_read" not in du_cur:
        ipa_snippet = """
extern "C" int xuanyuan_ipa_window_read(uint64_t relative, uint32_t blocks, void *destination)
{
    constexpr uint64_t kIpaWindowFirst = 123717627ULL;
    constexpr uint64_t kIpaWindowBlocks = 262144ULL;
    if (!gHost.ready || !destination || !blocks || blocks > 64 ||
            relative >= kIpaWindowBlocks || blocks > kIpaWindowBlocks - relative)
        return 0;
    return hostRead4k(0, kIpaWindowFirst + relative, blocks, destination) == kIOReturnSuccess;
}
"""
        du.write_text(du_cur + ipa_snippet, newline="\n")
        print(f"Appended xuanyuan_ipa_window_read to {du}")

    queued = SRC / "UfsQueuedReads.h"
    queued_anchor = "  if (status == kIOReturnIOError || status == kIOReturnTimeout) {\n"
    queued_source = (BASELINE_SRC / queued.name).read_text()
    queued.write_text(replace_once(
        queued, queued_source, queued_anchor, "  countUfsIoError (status);\n" + queued_anchor,
    ), newline="\n")

    du_cur = patch_ufs_ahit(du, patch_ufs_cache(du))
    cpu_boost_cur = patch_cpu_boost(cpu_boost)
    du.write_text(du_cur, newline="\n")
    cpu_boost.write_text(cpu_boost_cur, newline="\n")

    # Wave 60d omits ShengUfs PR #12's macOS Disk Arbitration workaround. On iOS 27.2 24B119,
    # setting kIOPropertyProtocolCharacteristicsKey to Internal/Virtual delayed boot readiness
    # by 5-9 s, caused widget CPU spin, and prevented backboardd from loading its Metal library.

    # Match exact bh-547 rev 94 storage build flags (1 MiB large reads + 31-slot queued UFS + translated DMA!)
    # Fixes xuanyuan_adsp_firmware_read(64 blocks) which exceeded 60-block (240 KiB) non-large-IO limit!
    env = os.environ.copy()
    for flag in (
        "BH547_TRANSLATED_DMA",
        "BH547_UFS_LARGE_IO",
        "BH547_UFS_QUEUED_IO",
        "BH547_UFS_DIRECT_IO",
        "BH547_UFS_REINITIALIZE",
        "BH547_UFS_ROTATE_FRAGMENTS",
        "BH547_UFS_GROUP_FRAGMENTS",
    ):
        env[flag] = "1"
    env.pop("BH547_UFS_CLOCK_GATING", None)
    env["PATH"] = "/opt/unixnu-linux/bin:/opt/unixnu-linux/llvm/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
    env["TMPDIR"] = str(BASE / "tmp")
    cmd = [
        sys.executable,
        str(SRC / "build-storage-archive.py"),
        str(TREE),
        str(BASE),
        str(V38),
        str(LOCAL_STORAGE_INPUTS),
        str(OUT),
    ]
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, env=env, check=True)

    # Audit required Wi-Fi DMA + VFS symbols!
    nm_out = subprocess.check_output(["llvm-nm", "--defined-only", str(OUT / "libXuanyuanStorage.a")], env=env, text=True)
    exported = {line.split()[-1] for line in nm_out.splitlines() if len(line.split()) == 3}
    for sym in (
        "_xuanyuan_modem_firmware_open", "_xuanyuan_modem_firmware_read",
        "_xuanyuan_efs_open", "_xuanyuan_efs_read", "_xuanyuan_efs_lun5_write_count",
        "_xuanyuan_persist_open", "_xuanyuan_persist_read",
        "_native_ufs_wifi_dma_prepare",
        "_native_ufs_wifi_dma_observe",
        "_native_ufs_wifi_dma_failed",
        "_native_ufs_extra_va",
        "_native_ufs_extra_iova",
        "_native_ufs_extra_fault",
        "_xuanyuan_wifi_vfs_read",
        "_xuanyuan_adsp_firmware_open",
        "_xuanyuan_adsp_firmware_read",
        "_xuanyuan_ipa_window_read",
        "_xuanyuan_ufs_live_diag",
        "_xuanyuan_ufs_quiesce",
        "_xuanyuan_ufs_get_ahit_diag",
        "__Z23xuanyuan_apps_dma_start13AppsDmaDevicemyjP15AppsDmaEndpoint",
    ):
        assert sym in exported, f"Missing expected symbol in libXuanyuanStorage.a: {sym}"
    print("Verified Wave 80 libXuanyuanStorage.a with all required storage and Wi-Fi DMA symbols", flush=True)


if __name__ == "__main__":
    main()
