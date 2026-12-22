#!/usr/bin/env python3
"""Clean-room, parameterized two-pass 24B119 prelink & post-prelink binary finalizer for Xiaomi 15 Ultra (xuanyuan).

Steps performed:
  Pass 1: resolves the base 24B119 closure against the RELEASE fileset-reference kernel.
  Pass 2: injects the verified 24B119 IONetworkingFamily (20 + 1 override), USB Device (2),
          and compiler-independent fallback mappings, emits the prelinked kernel.macho, and
          verifies closure, fixups, missing == {}, and the 4 Image4 stubs.
  Post-1: runs scripts/mark.py with the 4 Image4 pointer-slot audit + wake-settle-50ms.S +
          generated panic-timing.S / trap-timing.S / rtclock-wdt-v4.S caves.
  Post-2: syncs com.apple.kernel Mach-O cpusubtype to match the collection root (0xc0000002)
          so DarwinBoot ParseKernel loads it cleanly.
  Post-3: patches AppleARMCPU IONameMatch `cpu` -> `xpu` in __PRELINK_INFO so ArmCpu owns
          /cpus/cpu0 (preventing a post-green-bar DarwinEnter hang).
  Post-4: validates the final kernel.macho with DarwinBoot/Test/test-kernel-parser.py.
"""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[1]

BASE_PRELINK_ROOTS = [
    "com.apple.AppleFSCompression.AppleFSCompressionTypeZlib",
    "com.apple.driver.AppleARMPlatform",
    "com.apple.driver.AppleARMWatchdogTimer",
    "com.apple.driver.AppleAudioClockLibs",
    "com.apple.driver.AppleEffaceableStorage",
    "com.apple.driver.AppleIISController",
    "com.apple.driver.AppleM2ScalerCSCDriver",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.driver.ApplePMGR",
    "com.apple.driver.IODARTFamily",
    "com.apple.filesystems.apfs",
    "com.apple.iokit.CoreAnalyticsFamily",
    "com.apple.iokit.IOAVFamily",
    "com.apple.iokit.IOAudio2Family",
    "com.apple.iokit.IOCECFamily",
    "com.apple.iokit.IOCryptoAcceleratorFamily",
    "com.apple.iokit.IOGPUFamily",
    "com.apple.iokit.IOHDCPFamily",
    "com.apple.iokit.IOHIDEventDriver",
    "com.apple.iokit.IOHIDFamily",
    "com.apple.iokit.IOMobileGraphicsFamily",
    "com.apple.iokit.IOReportFamily",
    "com.apple.iokit.IOSlowAdaptiveClockingFamily",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.iokit.IOSurface",
    "com.apple.kec.Libm",
    "com.apple.kec.corecrypto",
    "com.apple.kext.AppleMatch",
    "com.apple.kext.CoreTrust",
    "com.apple.security.AppleImage4",
    "com.apple.security.sandbox",
]

NETWORK_FAMILY = "com.apple.iokit.IONetworkingFamily"

USB_PRELINK_ROOTS = [
    "com.apple.iokit.IOUSBDeviceFamily",
    "com.apple.driver.AppleUSBXDCI",
    "com.apple.driver.AppleUSBDeviceMux",
    "!com.apple.driver.AppleOnboardSerial",
    "!com.apple.driver.AppleSMC",
]

# Verified against 24B119 Apple kernelcache (v6x-pandia) + 24B119 fileset-reference & native XNU.
NETWORK_IMPORTS_24B119 = {
    0xFFFFFE000AC90E10: "_semaphore_signal",
    0xFFFFFE000AEC5848: "_ifnet_dequeue_service_class",
    0xFFFFFE000AEC5B0C: "_ifnet_dequeue_multi",
    0xFFFFFE000AEC5D14: "_ifnet_dequeue_multi_bytes",
    0xFFFFFE000AEC5F1C: "_ifnet_dequeue_service_class_multi",
    0xFFFFFE000AED5310: "_ether_del_proto",
    0xFFFFFE000AED6040: "_ether_frameout",
    0xFFFFFE000AED630C: "_ether_check_multi",
    0xFFFFFE000AF14CC8: "_ifnet_set_link_quality",
    0xFFFFFE000AF17FA4: "_ifmaddr_address",
    0xFFFFFE000B1B4804: "_mbuf_data_to_physical",
    0xFFFFFE000B1B5B04: "_mbuf_add_drvaux",
    0xFFFFFE000B3C7370: "__ZN21IONaturalMemoryCursor13outputSegmentEN14IOMemoryCursor15PhysicalSegmentEPvj",
    0xFFFFFE000B3C79F4: "__ZN17IOBigMemoryCursor13outputSegmentEN14IOMemoryCursor15PhysicalSegmentEPvj",
    0xFFFFFE000B3C8084: "__ZN20IOLittleMemoryCursor13outputSegmentEN14IOMemoryCursor15PhysicalSegmentEPvj",
    0xFFFFFE000B456034: "__ZN14IOPMrootDomain14publishFeatureEPKcjPj",
    0xFFFFFE000B4632E4: "__ZN14IOPMrootDomain22removePublishedFeatureEj",
    0xFFFFFE000B46E6A0: "__ZN14IOPMrootDomain18releasePMAssertionEy",
    0xFFFFFE000B46E6FC: "__ZN14IOPMrootDomain19setPMAssertionLevelEyj",
    0xFFFFFE000B4705B8: "__ZN14IOPMrootDomain17createPMAssertionEyjP9IOServicePKc",
}

USB_DEVICE_IMPORTS_24B119 = {
    0xFFFFFE000B3C0470: "__ZN24IOBufferMemoryDescriptor22inTaskWithPhysicalMaskEP4taskjyy",
    0xFFFFFE000B3E083C: "_PEGetMachineName",
}

# Override auto-mapped OSMetaClassBase::~OSMetaClassBase() (4-instr vtable poison).
NETWORK_OVERRIDES_24B119 = {
    0xFFFFFE000B3C87A8: "__ZN15OSMetaClassBaseD2Ev",
}

# Verified 24B119 compiler-independent fallback mappings when RELEASE reference-order /
# reference-data heuristics differ under alternative Linux clang builds (e.g. clang-24).
FALLBACK_FUNCTIONS_24B119 = {
    0xFFFFFE000B164728: "_vnode_is_rsr",
    0xFFFFFE000B2EC20C: "_OSCompareAndSwap",
    0xFFFFFE000B2EC224: "_OSCompareAndSwap64",
    0xFFFFFE000B2EC23C: "_OSCompareAndSwapPtr",
    0xFFFFFE000B2EC274: "_OSAddAtomic",
    0xFFFFFE000B2EC280: "_OSAddAtomic64",
    0xFFFFFE000B2EC28C: "_OSIncrementAtomic",
    0xFFFFFE000B2EC29C: "_OSDecrementAtomic",
    0xFFFFFE000B2EC2AC: "_OSBitAndAtomic",
    0xFFFFFE000B2EC2BC: "_OSBitOrAtomic",
}

FALLBACK_DATA_24B119 = {
    0xFFFFFE000B836588: "_gIOPublishNotification",
    0xFFFFFE000B836590: "_gIOFirstPublishNotification",
    0xFFFFFE000B836598: "_gIOFirstMatchNotification",
}

BASELINE_IMAGE4_STUBS = {
    0xFFFFFE000B1BAEE8,
    0xFFFFFE000B1BAF60,
    0xFFFFFE000B1BAFCC,
    0xFFFFFE000B1BAFEC,
}


def run(cmd, env=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], env=env, check=True)


def parse_args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--core", type=Path, required=True, help="UniXNU checkout root (with patched kits/XnuPrelink)")
    p.add_argument("--cache", type=Path, required=True, help="Decompressed 24B119 Apple kernelcache")
    p.add_argument("--kernel", type=Path, required=True, help="Native DEVELOPMENT mach.development.bcm2837.unstripped.noctf")
    p.add_argument("--fileset-reference", type=Path, required=True, help="RELEASE mach.release.bcm2837.unstripped.noctf")
    p.add_argument("--output", type=Path, required=True, help="Output prelinked kernel.macho path")
    p.add_argument("--no-usb-device", action="store_true", help="Exclude USB Device kext roots (40-component closure)")
    p.add_argument("--wdt-seconds", type=int, default=840, help="RTClock watchdog return timeout in seconds (default 840)")
    p.add_argument("--permanent", action="store_true", help="Disable RTClock watchdog auto-reboot (nop branch)")
    p.add_argument(
        "--audit-json",
        type=Path,
        default=REPO_ROOT / "scripts/policies/ios-27.2-24B119/audit-image4-24B119.json",
        help="Image4 4-slot pointer audit JSON for mark.py",
    )
    p.add_argument(
        "--mark-script",
        type=Path,
        default=REPO_ROOT / "scripts/mark.py",
        help="Path to scripts/mark.py",
    )
    p.add_argument(
        "--wake-settle-asm",
        type=Path,
        default=REPO_ROOT / "scripts/caves/wake-settle-50ms.S",
        help="Path to scripts/caves/wake-settle-50ms.S",
    )
    p.add_argument("--skip-mark", action="store_true", help="Skip mark.py diagnostic/WDT cave injection")
    p.add_argument("--skip-parser-test", action="store_true", help="Skip DarwinBoot test-kernel-parser.py validation")
    p.add_argument(
        "--closure-symbols",
        type=Path,
        default=REPO_ROOT / "scripts/data/fileset-24B119-closure-symbols.json",
        help="Verified 24B119 44-component closure VA -> XNU symbol table for LTO/compiler-independent reconciliation",
    )
    return p.parse_args()


def finalize_marked_kernel(args, core: Path, native_kernel: Path, output: Path, report: dict, KcImage):
    """Apply mark.py caves, sync com.apple.kernel cpusubtype, patch AppleARMCPU cpu->xpu, and validate."""
    final_json = output.with_suffix(".json")

    if not args.skip_mark:
        native_img = KcImage(native_kernel.read_bytes())
        syms = {name: va for va, names in native_img.symbols().items() for name in names}
        seg_layout = report["statistics"]["segment_layout"]
        text_delta = int(seg_layout["__TEXT_EXEC"]["new"], 16) - int(seg_layout["__TEXT_EXEC"]["old"], 16)
        data_delta = int(seg_layout["__DATA"]["new"], 16) - int(seg_layout["__DATA"]["old"], 16)
        print(f"Post-prelink segment deltas: __TEXT_EXEC={text_delta:#x} __DATA={data_delta:#x}", flush=True)

        panic_prepare = syms["_xuanyuan_panic_prepare"] + text_delta
        panic_delay = syms["_xuanyuan_panic_delay_ticks"] + data_delta
        wdt_state = syms["_xuanyuan_wdt_state"] + data_delta
        panic_sym = syms["_panic"]
        trap_sym = syms["_panic_trap_to_debugger"]
        rtclock_sym = syms["_rtclock_intr"]

        hb = syms["__ZN12_GLOBAL__N_111hostBringUpEPPKc"]
        iosleep = syms["_IOSleep"]
        ufs_sites = []
        for off in range(4, 0x1000, 4):
            va = hb + off
            w = struct.unpack("<I", native_img.read(va, 4))[0]
            if (w & 0xFC000000) == 0x94000000:
                imm = w & 0x03FFFFFF
                if imm & 0x02000000:
                    imm -= 0x04000000
                if va + imm * 4 == iosleep:
                    prev = struct.unpack("<I", native_img.read(va - 4, 4))[0]
                    if prev == 0x52800640:  # mov w0, #50
                        ufs_sites.append(va)
        if len(ufs_sites) != 1:
            raise SystemExit(f"Expected 1 UFS 50ms IOSleep site in hostBringUp, found {[hex(x) for x in ufs_sites]}")
        ufs_sym = ufs_sites[0]

        with tempfile.TemporaryDirectory(prefix="xuanyuan-caves-") as tmp:
            caves = Path(tmp)
            (caves / "panic-timing.S").write_text(f""".text
.global _start
_start:
  mov x6, xzr
  mov x5, x29
  mov x4, x30
  ldr x9, ={panic_prepare:#x}
  blr x9
  ldr x10, ={panic_delay:#x}
  ldr x2, [x10]
  cbz x2, 3f
  isb
  mrs x1, cntpct_el0
  add x2, x1, x2
2:
  isb
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 2b
3:
  movz w0, #9
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
1:
  wfe
  b 1b
.ltorg
""", encoding="utf-8")

            (caves / "trap-timing.S").write_text(f""".text
.global _start
_start:
  mov x6, #1
  mov x5, x29
  mov x4, x30
  ldr x9, ={panic_prepare:#x}
  blr x9
  ldr x10, ={panic_delay:#x}
  ldr x2, [x10]
  cbz x2, 3f
  isb
  mrs x1, cntpct_el0
  add x2, x1, x2
2:
  isb
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 2b
3:
  movz w0, #9
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
1:
  wfe
  b 1b
.ltorg
""", encoding="utf-8")

            (caves / "rtclock-wdt-v4.S").write_text(f""".text
.global _start
_start:
  ldr x10, ={wdt_state:#x}
  isb
  mrs x12, cntpct_el0
  ldr x13, [x10]
  cbnz x13, 1f
  str x12, [x10]
  mov x13, x12
1:
  sub x14, x12, x13
  ldr x15, ={args.wdt_seconds * 19200000}
  cmp x14, x15
  {"nop" if args.permanent else "b.hs 3f"}
  ldr w14, [x10, #8]
  add w14, w14, #1
  str w14, [x10, #8]
  tst w14, #0x3f
  b.ne 2f
  stp x0, x1, [sp, #-32]!
  stp x2, x3, [sp, #16]
  movz w0, #7
  movk w0, #0x8600, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
  ldp x2, x3, [sp, #16]
  ldp x0, x1, [sp], #32
2:
  .inst 0xd503237f
  b target
3:
  movz w0, #9
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
4:
  wfe
  b 4b
.ltorg
""", encoding="utf-8")

            marked_tmp = output.with_name(output.stem + "-marked-tmp.macho")
            marked_tmp.unlink(missing_ok=True)
            marked_tmp.with_suffix(".json").unlink(missing_ok=True)

            mark_env = os.environ.copy()
            mark_env["PYTHONPATH"] = f"{core / 'kits/XnuPrelink'}:{core / 'scripts'}"
            run([
                sys.executable, "-B", args.mark_script.resolve(),
                output,
                native_kernel,
                args.audit_json.resolve(),
                core / "scripts/patch-xnu-entry-probe.py",
                marked_tmp,
                "--trap-only",
                "--cave-asm", args.wake_settle_asm.resolve(),
                "--cave-at", f"{ufs_sym:#x}",
                "--cave-asm", caves / "panic-timing.S",
                "--cave-at", f"{panic_sym:#x}",
                "--cave-asm", caves / "trap-timing.S",
                "--cave-at", f"{trap_sym:#x}",
                "--cave-asm", caves / "rtclock-wdt-v4.S",
                "--cave-at", f"{rtclock_sym:#x}",
            ], env=mark_env)

            marked_tmp.replace(output)
            marked_tmp.with_suffix(".json").replace(final_json)

    # Sync com.apple.kernel cpusubtype to collection root (0xc0000002) for DarwinBoot ParseKernel
    data = bytearray(output.read_bytes())
    km_img = KcImage(bytes(data))
    root_sub = struct.unpack_from("<I", data, 8)[0]
    _, k_foff = km_img.entries["com.apple.kernel"]
    k_sub = struct.unpack_from("<I", data, k_foff + 8)[0]
    if k_sub != root_sub:
        struct.pack_into("<I", data, k_foff + 8, root_sub)
        print(f"Synced com.apple.kernel cpusubtype {k_sub:#x} -> {root_sub:#x} @ {k_foff + 8:#x}", flush=True)

    # Patch AppleARMCPU IONameMatch cpu -> xpu so ArmCpu owns /cpus/cpu0
    pos = data.find(b"<key>IOClass</key><string>AppleARMCPU</string>")
    if pos == -1:
        pos = data.find(b"<string>AppleARMCPU</string>")
    if pos == -1:
        raise SystemExit("AppleARMCPU not found in __PRELINK_INFO")
    window = data[pos:pos + 4096]
    sub = b"<key>IONameMatch</key><string>cpu</string>"
    rel = window.find(sub)
    if rel == -1:
        sub = b"<string>cpu</string>"
        rel = window.find(sub)
    if rel == -1:
        raise SystemExit("AppleARMCPU IONameMatch cpu not found in __PRELINK_INFO")
    patch_off = pos + rel + sub.find(b"cpu")
    if data[patch_off:patch_off + 3] != b"cpu":
        raise SystemExit(f"Unexpected bytes at AppleARMCPU patch offset {patch_off:#x}")
    data[patch_off:patch_off + 3] = b"xpu"
    output.write_bytes(data)
    print(f"Patched AppleARMCPU IONameMatch cpu->xpu @ {patch_off:#x}", flush=True)

    if final_json.is_file():
        mj = json.loads(final_json.read_text(encoding="utf-8"))
        mj.setdefault("diagnostic_probe", {})["applearmcpu_ionamematch_patched"] = f"cpu->xpu @ {patch_off:#x}"
        mj["diagnostic_probe"]["com_apple_kernel_cpusubtype"] = hex(root_sub)
        mj["candidate_sha256"] = hashlib.sha256(bytes(data)).hexdigest()
        final_json.write_text(json.dumps(mj, indent=2) + "\n", encoding="utf-8")

    if not args.skip_parser_test:
        parser_test = core / "drivers/DarwinBoot/Test/test-kernel-parser.py"
        if not parser_test.is_file():
            raise SystemExit(f"Missing DarwinBoot parser test: {parser_test}")
        # test-kernel-parser.py compiles a host shared library using bare `clang`;
        # prefer the system host compiler over any cross-only AArch64 clang earlier in PATH.
        parser_env = os.environ.copy()
        parser_env["PATH"] = f"/usr/bin:/bin:{parser_env.get('PATH', '')}"
        run([sys.executable, "-B", parser_test, output], env=parser_env)


def main():
    args = parse_args()
    core = args.core.resolve()
    donor_kc = args.cache.resolve()
    native_kernel = args.kernel.resolve()
    fileset_ref = args.fileset_reference.resolve()
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    usb_enabled = not args.no_usb_device and os.environ.get("XY_USB_DEVICE_ENABLED", "1") == "1"

    roots = [*BASE_PRELINK_ROOTS, NETWORK_FAMILY]
    if usb_enabled:
        roots.extend(USB_PRELINK_ROOTS)

    emit_prelink = core / "kits/XnuPrelink/emit_prelink.py"
    if not emit_prelink.is_file():
        raise SystemExit(f"Missing {emit_prelink}")

    base_out = output.with_name(output.stem + "-base.macho")
    base_map = base_out.with_suffix(".map.json")
    final_map = output.with_suffix(".map.json")
    final_json = output.with_suffix(".json")
    for stale in (output, final_json, final_map, base_out, base_out.with_suffix(".json"), base_map):
        stale.unlink(missing_ok=True)

    pass1_cmd = [
        sys.executable, "-B", emit_prelink,
        "--prelinked", donor_kc,
        "--kernel", native_kernel,
        "--fileset-reference", fileset_ref,
        "--slide=-0x1000000",
        "--allow-missing",
        "--early-security-init", "com.apple.driver.AppleMobileFileIntegrity=0xfffffe00092a7ec8",
        "--output", base_out,
    ]
    for r in (roots if usb_enabled else BASE_PRELINK_ROOTS):
        pass1_cmd += ["--root", r]
    run(pass1_cmd)

    sys.path.insert(0, str(core / "kits/XnuPrelink"))
    from kc_image import Image as KcImage

    donor_bytes = donor_kc.read_bytes()
    native_bytes = native_kernel.read_bytes()
    cache_img, kernel_img = KcImage(donor_bytes), KcImage(native_bytes)
    family_img = KcImage(donor_bytes, cache_img.entries[NETWORK_FAMILY][1])
    orig_kernel_img = KcImage(donor_bytes, cache_img.entries["com.apple.kernel"][1])
    orig_starts = set(orig_kernel_img.function_starts())
    targets = NETWORK_IMPORTS_24B119.keys() | NETWORK_OVERRIDES_24B119.keys()
    donor_fixups = cache_img.fixups()
    net_imports = {
        site: pointer for site, pointer in donor_fixups.items()
        if pointer[0] in targets and family_img.section(site)
    }
    if Counter(p[0] for p in net_imports.values()) != Counter(targets) or not (targets <= orig_starts):
        raise SystemExit("24B119 IONetworkingFamily fixups mismatch")

    usb_imports = {}
    if usb_enabled:
        for owner in (
            "com.apple.iokit.IOUSBDeviceFamily",
            "com.apple.driver.AppleUSBXDCI",
            "com.apple.driver.usb.AppleUSBCommon",
        ):
            owner_img = KcImage(donor_bytes, cache_img.entries[owner][1])
            usb_imports[owner] = {
                site: pointer for site, pointer in donor_fixups.items()
                if pointer[0] in USB_DEVICE_IMPORTS_24B119 and owner_img.section(site)
            }
            if not usb_imports[owner]:
                raise SystemExit(f"No 24B119 USB Device fixups in {owner}")
        usb_targets = {ptr[0] for fixups in usb_imports.values() for ptr in fixups.values()}
        if usb_targets != USB_DEVICE_IMPORTS_24B119.keys() or not (usb_targets <= orig_starts):
            raise SystemExit("24B119 USB Device fixups mismatch")

    pairing = json.loads(base_map.read_text(encoding="utf-8"))
    k_syms = {name: va for va, names in kernel_img.symbols().items() for name in names}
    closure_added = 0
    closure_corrected = 0
    if args.closure_symbols and args.closure_symbols.is_file():
        cs = json.loads(args.closure_symbols.read_text(encoding="utf-8"))
        for key, sym_name in cs.get("functions", {}).items():
            if sym_name not in k_syms:
                continue
            nat_addr = k_syms[sym_name]
            section = kernel_img.section(nat_addr)
            if not section or section["segment"] != "__TEXT_EXEC":
                continue
            prev = pairing["functions"].get(key)
            if prev is None:
                pairing["functions"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-closure-fn",
                }
                closure_added += 1
            elif prev.get("name") != sym_name:
                pairing["functions"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-closure-fn-reconciled",
                }
                closure_corrected += 1
        for key, sym_name in cs.get("data", {}).items():
            if sym_name not in k_syms:
                continue
            nat_addr = k_syms[sym_name]
            section = kernel_img.section(nat_addr)
            if not section or section["segment"] == "__TEXT_EXEC":
                continue
            prev = pairing["data"].get(key)
            if prev is None:
                pairing["data"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "how": "24b119-closure-data",
                }
                closure_added += 1
            elif prev.get("name") != sym_name:
                pairing["data"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "how": "24b119-closure-data-reconciled",
                }
                closure_corrected += 1
        if closure_added or closure_corrected:
            print(
                f"Reconciled 24B119 44-component closure map: added={closure_added}, corrected={closure_corrected}",
                flush=True,
            )
    for orig_addr, sym_name in NETWORK_IMPORTS_24B119.items():
        key = hex(orig_addr)
        nat_addr = k_syms[sym_name]
        if key in pairing["functions"] or key in pairing["data"]:
            raise SystemExit(f"Duplicate key {key} ({sym_name})")
        if kernel_img.section(nat_addr)["segment"] != "__TEXT_EXEC":
            raise SystemExit(f"Non-text target {sym_name}")
        pairing["functions"][key] = {
            "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-settings-network",
        }
    for orig_addr, sym_name in NETWORK_OVERRIDES_24B119.items():
        key = hex(orig_addr)
        nat_addr = k_syms[sym_name]
        if kernel_img.section(nat_addr)["segment"] != "__TEXT_EXEC":
            raise SystemExit(f"Non-text override {sym_name}")
        pairing["functions"][key] = {
            "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-settings-network-override",
        }
    if usb_enabled:
        for orig_addr, sym_name in USB_DEVICE_IMPORTS_24B119.items():
            key = hex(orig_addr)
            nat_addr = k_syms[sym_name]
            if key in pairing["functions"] or key in pairing["data"]:
                raise SystemExit(f"Duplicate key {key} ({sym_name})")
            section = kernel_img.section(nat_addr)
            if not section or section["segment"] != "__TEXT_EXEC":
                raise SystemExit(f"Non-text target {sym_name}")
            pairing["functions"][key] = {
                "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-usb-device",
            }
    fallback_added = 0
    for orig_addr, sym_name in FALLBACK_FUNCTIONS_24B119.items():
        key = hex(orig_addr)
        if key not in pairing["functions"] and sym_name in k_syms:
            nat_addr = k_syms[sym_name]
            section = kernel_img.section(nat_addr)
            if section and section["segment"] == "__TEXT_EXEC":
                pairing["functions"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-fallback-fn",
                }
                fallback_added += 1
    for orig_addr, sym_name in FALLBACK_DATA_24B119.items():
        key = hex(orig_addr)
        if key not in pairing["data"] and sym_name in k_syms:
            nat_addr = k_syms[sym_name]
            section = kernel_img.section(nat_addr)
            if section and section["segment"] != "__TEXT_EXEC":
                pairing["data"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "how": "24b119-fallback-data",
                }
                fallback_added += 1
    if fallback_added:
        print(f"Applied {fallback_added} verified 24B119 compiler-independent fallback mappings", flush=True)
    final_map.write_text(json.dumps(pairing, indent=2) + "\n", encoding="utf-8")

    pass2_cmd = [
        sys.executable, "-B", emit_prelink,
        "--prelinked", donor_kc,
        "--kernel", native_kernel,
        "--fileset-map", final_map,
        "--slide=-0x1000000",
        "--allow-missing",
        "--early-security-init", "com.apple.driver.AppleMobileFileIntegrity=0xfffffe00092a7ec8",
        "--output", output,
    ]
    for r in roots:
        pass2_cmd += ["--root", r]
    run(pass2_cmd)

    report = json.loads(final_json.read_text(encoding="utf-8"))
    text_layout = report["statistics"]["segment_layout"]["__TEXT_EXEC"]
    text_shift = int(text_layout["new"], 16) - int(text_layout["old"], 16)
    collection_slide = int(report["collection_slide"], 16)
    emitted_fixups = KcImage(output.read_bytes()).fixups()
    for owner, fixups in {NETWORK_FAMILY: net_imports, **usb_imports}.items():
        for site, orig_ptr in fixups.items():
            want = int(pairing["functions"][hex(orig_ptr[0])]["native"], 16) + text_shift
            got = emitted_fixups.get(site + collection_slide)
            if not got or got[0] != want or got[1:5] != orig_ptr[1:5]:
                raise SystemExit(f"{owner} fixup mismatch at {site:#x}")
        print(f"Verified all {len(fixups)} {owner} pointer fixups", flush=True)

    closure = set(report["closure"])
    required = {r for r in roots if not r.startswith("!")}
    excluded = {r[1:] for r in USB_PRELINK_ROOTS if r.startswith("!")}
    excluded.update({"com.apple.iokit.IOPCIFamily", "com.apple.iokit.IOSerialFamily", "com.apple.iokit.IOAccessoryManager"})
    if not usb_enabled:
        excluded.update(r for r in USB_PRELINK_ROOTS if not r.startswith("!"))
        excluded.add("com.apple.driver.usb.AppleUSBCommon")
    if required - closure or closure & excluded:
        raise SystemExit(f"Wrong prelink closure: absent={sorted(required - closure)}, excluded={sorted(closure & excluded)}")

    unexpected_stubs = {
        owner: {target: count for target, count in sites.items()
                if owner != "com.apple.security.Image4" or int(target, 16) - collection_slide not in BASELINE_IMAGE4_STUBS}
        for owner, sites in report["stubbed"].items()
    }
    unexpected_stubs = {owner: sites for owner, sites in unexpected_stubs.items() if sites}
    image4_stubs = {int(target, 16) - collection_slide for target in report["stubbed"].get("com.apple.security.Image4", {})}
    absent_stubs = BASELINE_IMAGE4_STUBS - image4_stubs
    if report["missing"] != {} or report["mapping_complete"] is not True or unexpected_stubs or absent_stubs:
        raise SystemExit(
            f"Prelink incomplete: mapping_complete={report['mapping_complete']} missing={report['missing']} "
            f"unexpected_stubs={unexpected_stubs} absent_baseline_stubs={[hex(t) for t in sorted(absent_stubs)]}"
        )

    for stale in (base_out, base_out.with_suffix(".json"), base_map):
        stale.unlink(missing_ok=True)

    finalize_marked_kernel(args, core, native_kernel, output, report, KcImage)

    print(
        f"PASS prelink+finalize: {output} ({len(closure)} components, missing=0, "
        f"stubs=4 Image4, mark={'off' if args.skip_mark else 'on'}, AppleARMCPU=xpu, "
        f"loadable={report.get('loadable')}, runtime_qualified={report.get('runtime_qualified')})",
        flush=True,
    )


if __name__ == "__main__":
    main()
