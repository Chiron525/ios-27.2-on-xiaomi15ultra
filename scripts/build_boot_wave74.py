#!/usr/bin/env python3
"""Incremental rebuild + prelink + mark + AppleARMCPU patch + ESP pack for 24B119 Phase 1."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

BASE = Path("/root/work/xuanyuan-24B119")
UNIXNU_CORE = BASE / "UniXNU-upstream"
BOARD_DIR = BASE / "UniXNU-xuanyuan-unified"
KERNEL_OUT = BASE / "out-xuanyuan-unified"
TREE = KERNEL_OUT / "xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree"
XNU_OBJ = TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
KERNEL_FRAMEWORK = TREE / ".cache/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A"
BOARD_CONFIG = TREE.parent / ".config"
STAGE_BASELINE = BASE / "stage-24B119-unified"
BOOTAA64_SHA256 = "aa4fcc05cef07761f3864f9c4f0e4ef5de8d6cb3428f4d0c405dc71b2bae34ce"
NM = BASE / "clang-ptrauth/build/bin/llvm-nm"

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

USB_PRELINK_ROOTS = [
    "com.apple.iokit.IOUSBDeviceFamily",
    "com.apple.driver.AppleUSBXDCI",
    "com.apple.driver.AppleUSBDeviceMux",
    "!com.apple.driver.AppleOnboardSerial",
    "!com.apple.driver.AppleSMC",
]

NETWORK_FAMILY = "com.apple.iokit.IONetworkingFamily"
XY_USB_DEVICE_ENABLED = os.environ.get("XY_USB_DEVICE_ENABLED", "1") == "1"
PRELINK_ROOTS = [*BASE_PRELINK_ROOTS, NETWORK_FAMILY]
if XY_USB_DEVICE_ENABLED:
    PRELINK_ROOTS.extend(USB_PRELINK_ROOTS)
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
# Override auto-mapped OSMetaClassBase::~OSMetaClassBase() (4-instr vtable poison) so all 441 IONetworkingFamily imports match bh-547 100%.
NETWORK_OVERRIDES_24B119 = {
    0xFFFFFE000B3C87A8: "__ZN15OSMetaClassBaseD2Ev",
}


def run(cmd, env=None, cwd=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], env=env, cwd=cwd, check=True)


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_bootstrap():
    records = (
        XNU_OBJ / "osfmk/DEVELOPMENT/startup.o.json",
        XNU_OBJ / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
    )
    required = (*records, XNU_OBJ / "link.filelist")
    missing = [str(path) for path in required if not path.is_file() or not path.stat().st_size]
    headers = [KERNEL_FRAMEWORK / folder / "kern/clock.h" for folder in ("Headers", "PrivateHeaders")]
    if not any(path.is_file() and path.stat().st_size for path in headers):
        missing.append(f"{KERNEL_FRAMEWORK}/{{Headers,PrivateHeaders}}/kern/clock.h")
    if missing:
        raise SystemExit("Missing bootstrap artifacts:\n  " + "\n  ".join(missing))
    for path in records:
        record = json.loads(path.read_text().strip().rstrip(","))
        if (Path(record["directory"]).resolve() != path.parent.resolve()
                or not Path(record["file"]).resolve().is_relative_to(TREE.resolve())
                or "--target=arm64e-apple-ios27.2" not in record["arguments"]):
            raise SystemExit(f"Invalid 24B119 compile record: {path}")
    print(f"Verified 24B119 kernel bootstrap artifacts under {TREE}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", type=Path, required=True)
    kernel_mode = ap.add_mutually_exclusive_group()
    kernel_mode.add_argument("--skip-kernel", action="store_true")
    kernel_mode.add_argument("--bootstrap-only", action="store_true",
                             help="Generate XNU compile records and headers for the board archives")
    ap.add_argument("--stage", type=Path, required=True)
    ap.add_argument("--skip-prelink", action="store_true")
    ap.add_argument("--wdt-seconds", type=int, default=360)
    ap.add_argument("--permanent", action="store_true")
    args = ap.parse_args()

    STAGE = args.stage.resolve()
    if STAGE == STAGE_BASELINE.resolve() or STAGE.is_relative_to(STAGE_BASELINE.resolve()):
        ap.error("--stage must be a separate Wave 74 scratch directory")
    out_dir = args.out_dir
    env = os.environ.copy()
    env.pop("UNIXNU_BOOTSTRAP_ONLY", None)
    if "XY_STORAGE_ARCHIVE" in env:
        env["XY_STORAGE_ARCHIVE"] = str(Path(env["XY_STORAGE_ARCHIVE"]).resolve())
    env["UNIXNU_TOOLCHAIN"] = str(BASE / "tmp/toolchain-iig-fixed")
    env["UNIXNU_ARM64E_CLANG"] = str(BASE / "clang-ptrauth/build/bin/clang")
    env["XNU_KERNEL_LINKER"] = str(BASE / "qualified-kernel-linker/ld")
    env["UNIXNU_ARM64E_KERNEL_LINKER"] = env["XNU_KERNEL_LINKER"]
    env["CLT_PREFIX"] = "/opt/unixnu-linux/CommandLineTools/usr"

    if not args.skip_kernel and not BOARD_CONFIG.is_file():
        run([
            UNIXNU_CORE / "unixnu", "defconfig", "xuanyuan_ipados27_defconfig",
            "--device", BOARD_DIR, "--out", KERNEL_OUT,
        ], env=env)

    kernel_command = [
        UNIXNU_CORE / "unixnu",
        "kernel",
        "--device", BOARD_DIR,
        "--out", KERNEL_OUT,
        "--skip-prelink",
    ]
    if args.bootstrap_only:
        print("=== Bootstrap 24B119 XNU compile inputs ===", flush=True)
        run(kernel_command, env=dict(env, UNIXNU_BOOTSTRAP_ONLY="1"))
        verify_bootstrap()
        return

    boot_efi = STAGE / "BOOTAA64.EFI"
    if sha256(boot_efi) != BOOTAA64_SHA256:
        raise SystemExit(f"Verified 24B119 bootloader SHA-256 mismatch: {boot_efi}")

    native_out = XNU_OBJ / "mach.development.bcm2837.unstripped.noctf"
    native_stage = STAGE / "kernel.storage-runtime-adapters-native.macho"

    if not args.skip_kernel:
        print("=== [1/6] Incremental XNU kernel build ===", flush=True)
        run(kernel_command, env=env)

    shutil.copy2(native_out, native_stage)
    print(f"Native kernel: {native_stage.stat().st_size} bytes sha256={sha256(native_stage)}", flush=True)

    if not args.skip_prelink:
        usb_label = " + USB Device" if XY_USB_DEVICE_ENABLED else ""
        print(f"=== [2/6] Prelink 24B119 kernelcache + native XNU (+ IONetworkingFamily{usb_label}) ===", flush=True)
        for stale in ("kernel.macho", "kernel.json", "kernel.map.json", "kernel-base.macho", "kernel-base.json", "kernel-base.map.json", "kernel-marked.macho", "kernel-marked.json"):
            p = STAGE / stale
            if p.exists():
                p.unlink()
        donor_kc = BASE / "ipsw-24B119/kernelcache.decompressed"
        base_out = STAGE / "kernel-base.macho"
        prelink_base_cmd = [
            "python3", UNIXNU_CORE / "kits/XnuPrelink/emit_prelink.py",
            "--prelinked", donor_kc,
            "--kernel", native_stage,
            "--fileset-reference", TREE / "build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf",
            "--slide=-0x1000000",
            "--allow-missing",
            "--early-security-init", "com.apple.driver.AppleMobileFileIntegrity=0xfffffe00092a7ec8",
            "--output", base_out,
        ]
        pass1_roots = PRELINK_ROOTS if XY_USB_DEVICE_ENABLED else BASE_PRELINK_ROOTS
        for r in pass1_roots:
            prelink_base_cmd += ["--root", r]
        run(prelink_base_cmd, env=env)

        # Bind the verified 24B119 networking and USB Device imports.
        sys.path.insert(0, str(UNIXNU_CORE / "kits/XnuPrelink"))
        from collections import Counter
        from kc_image import Image as KcImage

        donor_bytes = donor_kc.read_bytes()
        native_bytes = native_stage.read_bytes()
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
        assert Counter(p[0] for p in net_imports.values()) == Counter(targets) and targets <= orig_starts, \
            "24B119 IONetworkingFamily fixups mismatch"

        usb_imports = {}
        if XY_USB_DEVICE_ENABLED:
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
                assert usb_imports[owner], f"No 24B119 USB Device fixups in {owner}"
            usb_targets = {ptr[0] for fixups in usb_imports.values() for ptr in fixups.values()}
            assert usb_targets == USB_DEVICE_IMPORTS_24B119.keys() and usb_targets <= orig_starts, \
                "24B119 USB Device fixups mismatch"

        pairing = json.loads((STAGE / "kernel-base.map.json").read_text())
        k_syms = {name: va for va, names in kernel_img.symbols().items() for name in names}
        for orig_addr, sym_name in NETWORK_IMPORTS_24B119.items():
            key = hex(orig_addr)
            nat_addr = k_syms[sym_name]
            assert key not in pairing["functions"] and key not in pairing["data"], f"Duplicate key {key} ({sym_name})"
            assert kernel_img.section(nat_addr)["segment"] == "__TEXT_EXEC", f"Non-text target {sym_name}"
            pairing["functions"][key] = {
                "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-settings-network",
            }
        for orig_addr, sym_name in NETWORK_OVERRIDES_24B119.items():
            key = hex(orig_addr)
            nat_addr = k_syms[sym_name]
            assert kernel_img.section(nat_addr)["segment"] == "__TEXT_EXEC", f"Non-text override {sym_name}"
            pairing["functions"][key] = {
                "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-settings-network-override",
            }
        if XY_USB_DEVICE_ENABLED:
            for orig_addr, sym_name in USB_DEVICE_IMPORTS_24B119.items():
                key = hex(orig_addr)
                nat_addr = k_syms[sym_name]
                assert key not in pairing["functions"] and key not in pairing["data"], f"Duplicate key {key} ({sym_name})"
                section = kernel_img.section(nat_addr)
                assert section and section["segment"] == "__TEXT_EXEC", f"Non-text target {sym_name}"
                pairing["functions"][key] = {
                    "native": hex(nat_addr), "name": sym_name, "addend": 0, "how": "24b119-usb-device",
                }
        fileset_map = STAGE / "kernel.map.json"
        fileset_map.write_text(json.dumps(pairing, indent=2) + "\n")

        prelink_cmd = [
            "python3", UNIXNU_CORE / "kits/XnuPrelink/emit_prelink.py",
            "--prelinked", donor_kc,
            "--kernel", native_stage,
            "--fileset-map", fileset_map,
            "--slide=-0x1000000",
            "--allow-missing",
            "--early-security-init", "com.apple.driver.AppleMobileFileIntegrity=0xfffffe00092a7ec8",
            "--output", STAGE / "kernel.macho",
        ]
        for r in PRELINK_ROOTS:
            prelink_cmd += ["--root", r]
        run(prelink_cmd, env=env)

        # Verify the bound targets and pointer metadata in the emitted kernel.macho.
        prelink_report = json.loads((STAGE / "kernel.json").read_text())
        text_layout = prelink_report["statistics"]["segment_layout"]["__TEXT_EXEC"]
        text_shift = int(text_layout["new"], 16) - int(text_layout["old"], 16)
        collection_slide = int(prelink_report["collection_slide"], 16)
        emitted_fixups = KcImage((STAGE / "kernel.macho").read_bytes()).fixups()
        for owner, fixups in {NETWORK_FAMILY: net_imports, **usb_imports}.items():
            for site, orig_ptr in fixups.items():
                want = int(pairing["functions"][hex(orig_ptr[0])]["native"], 16) + text_shift
                got = emitted_fixups.get(site + collection_slide)
                assert got and got[0] == want and got[1:5] == orig_ptr[1:5], f"{owner} fixup mismatch at {site:#x}"
            print(f"Verified all {len(fixups)} {owner} pointer fixups", flush=True)

    report = json.loads((STAGE / "kernel.json").read_text())
    closure = set(report["closure"])
    required = {root for root in PRELINK_ROOTS if not root.startswith("!")}
    excluded = {root[1:] for root in USB_PRELINK_ROOTS if root.startswith("!")}
    excluded.update({"com.apple.iokit.IOPCIFamily", "com.apple.iokit.IOSerialFamily", "com.apple.iokit.IOAccessoryManager"})
    if not XY_USB_DEVICE_ENABLED:
        excluded.update(root for root in USB_PRELINK_ROOTS if not root.startswith("!"))
        excluded.add("com.apple.driver.usb.AppleUSBCommon")
    if required - closure or closure & excluded:
        raise SystemExit(f"Wrong prelink closure: absent={sorted(required - closure)}, excluded={sorted(closure & excluded)}")
    if not XY_USB_DEVICE_ENABLED and len(closure) != 40:
        raise SystemExit(f"Wrong prelink closure: expected 40 components, got {len(closure)}")

    # The baseline carries four reviewed Image4 panic stubs. Compare in the
    # donor address space so a collection slide cannot mask a changed target.
    delta = int(report["collection_slide"], 16)
    baseline_stubs = {0xfffffe000b1baee8, 0xfffffe000b1baf60, 0xfffffe000b1bafcc, 0xfffffe000b1bafec}
    unexpected_stubs = {
        owner: {target: count for target, count in sites.items()
                if owner != "com.apple.security.Image4" or int(target, 16) - delta not in baseline_stubs}
        for owner, sites in report["stubbed"].items()
    }
    unexpected_stubs = {owner: sites for owner, sites in unexpected_stubs.items() if sites}
    image4_stubs = {int(target, 16) - delta for target in report["stubbed"].get("com.apple.security.Image4", {})}
    absent_stubs = baseline_stubs - image4_stubs
    if report["missing"] != {} or report["mapping_complete"] is not True or unexpected_stubs or absent_stubs:
        raise SystemExit(
            f"Wave 74 prelink incomplete: mapping_complete={report['mapping_complete']} missing={report['missing']} "
            f"unexpected_stubs={unexpected_stubs} absent_baseline_stubs={[hex(target) for target in sorted(absent_stubs)]}"
        )
    usb_label = "USB and " if XY_USB_DEVICE_ENABLED else ""
    print(f"Prelink verified: {len(closure)} components, including {usb_label}IONetworkingFamily", flush=True)

    print("=== [3/6] Generate fresh caves + mark.py + AppleARMCPU patch ===", flush=True)
    import struct
    sys.path.insert(0, str(UNIXNU_CORE / "kits/XnuPrelink"))
    from kc_image import Image

    native_img = Image(native_stage.read_bytes())
    syms = {name: va for va, names in native_img.symbols().items() for name in names}

    seg_layout = report["statistics"]["segment_layout"]
    text_delta = int(seg_layout["__TEXT_EXEC"]["new"], 16) - int(seg_layout["__TEXT_EXEC"]["old"], 16)
    data_delta = int(seg_layout["__DATA"]["new"], 16) - int(seg_layout["__DATA"]["old"], 16)
    print(f"segment deltas: __TEXT_EXEC={text_delta:#x} __DATA={data_delta:#x}", flush=True)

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
    assert len(ufs_sites) == 1, f"ufs_sites={[hex(x) for x in ufs_sites]}"
    ufs_sym = ufs_sites[0]

    print(f"  runtime: panic_prepare={panic_prepare:#x} panic_delay={panic_delay:#x} wdt_state={wdt_state:#x}", flush=True)
    print(f"  unslid:  ufs50ms={ufs_sym:#x} panic={panic_sym:#x} trap={trap_sym:#x} rtclock={rtclock_sym:#x}", flush=True)

    caves = STAGE / "caves"
    caves.mkdir(parents=True, exist_ok=True)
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
""")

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
""")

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
""")

    mark_env = env.copy()
    mark_env["PYTHONPATH"] = f"{UNIXNU_CORE / 'kits/XnuPrelink'}:{UNIXNU_CORE / 'scripts'}"
    run([
        "python3", "/root/work/xuanyuan-24A446/tmp/image4-device-full/mark.py",
        STAGE / "kernel.macho",
        native_stage,
        STAGE / "audit-image4-24B119.json",
        UNIXNU_CORE / "scripts/patch-xnu-entry-probe.py",
        STAGE / "kernel-marked.macho",
        "--trap-only",
        "--cave-asm", "/mnt/d/unixnu/.build/host-inputs/bh227/wake-settle-50ms.S",
        "--cave-at", f"{ufs_sym:#x}",
        "--cave-asm", caves / "panic-timing.S",
        "--cave-at", f"{panic_sym:#x}",
        "--cave-asm", caves / "trap-timing.S",
        "--cave-at", f"{trap_sym:#x}",
        "--cave-asm", caves / "rtclock-wdt-v4.S",
        "--cave-at", f"{rtclock_sym:#x}",
    ], env=mark_env)

    # Match com.apple.kernel cpusubtype to collection root (0xc0000002) for DarwinBoot ParseKernel
    km_path = STAGE / "kernel-marked.macho"
    data = bytearray(km_path.read_bytes())
    km_img = Image(bytes(data))
    root_sub = struct.unpack_from("<I", data, 8)[0]
    _, k_foff = km_img.entries["com.apple.kernel"]
    k_sub = struct.unpack_from("<I", data, k_foff + 8)[0]
    if k_sub != root_sub:
        struct.pack_into("<I", data, k_foff + 8, root_sub)
        print(f"Synced com.apple.kernel cpusubtype {k_sub:#x} -> {root_sub:#x} @ {k_foff + 8:#x}", flush=True)

    # Patch AppleARMCPU IONameMatch cpu -> xpu
    pos = data.find(b"<key>IOClass</key><string>AppleARMCPU</string>")
    if pos == -1:
        pos = data.find(b"<string>AppleARMCPU</string>")
    assert pos != -1, "AppleARMCPU not found in __PRELINK_INFO"
    window = data[pos:pos + 4096]
    sub = b"<key>IONameMatch</key><string>cpu</string>"
    rel = window.find(sub)
    if rel == -1:
        sub = b"<string>cpu</string>"
        rel = window.find(sub)
    assert rel != -1, "AppleARMCPU IONameMatch cpu not found"
    patch_off = pos + rel + sub.find(b"cpu")
    assert data[patch_off:patch_off + 3] == b"cpu"
    data[patch_off:patch_off + 3] = b"xpu"
    km_path.write_bytes(data)
    print(f"Patched AppleARMCPU IONameMatch cpu->xpu @ {patch_off:#x}", flush=True)

    mj = json.loads((STAGE / "kernel-marked.json").read_text())
    mj.setdefault("diagnostic_probe", {})["applearmcpu_ionamematch_patched"] = f"cpu->xpu @ {patch_off:#x}"
    (STAGE / "kernel-marked.json").write_text(json.dumps(mj, indent=2))

    print("=== [4/6] DarwinBoot parser test ===", flush=True)
    run(["python3", UNIXNU_CORE / "drivers/DarwinBoot/Test/test-kernel-parser.py", km_path], env=env)

    print(f"=== [5/6] Pack {out_dir / 'esp.img'} ===", flush=True)
    import tomllib
    toml_doc = tomllib.loads((STAGE / "unixnu.toml").read_text())
    boot_args = toml_doc["entry"][0]["args"]
    boot_args_bytes = boot_args.encode("ascii")
    assert len(boot_args_bytes) <= 1023, f"unixnu.toml args too long: {len(boot_args_bytes)} > 1023"
    assert "xds=2" in boot_args and "xict=1" not in boot_args, "safety gate: require xds=2 and forbid xict=1"
    print(f"Static gate PASS: unixnu.toml args={len(boot_args_bytes)}/1023 bytes (ASCII)", flush=True)
    out_dir.mkdir(parents=True, exist_ok=True)
    esp = out_dir / "esp.img"
    if esp.exists():
        esp.unlink()
    with esp.open("wb") as f:
        f.truncate(128 * 1024 * 1024)
    run(["mkfs.fat", "-F", "32", "-n", "XNU24B119", esp])
    run(["mmd", "-i", esp, "::/EFI", "::/EFI/Boot", "::/EFI/UniXNU", "::/EFI/UniXNU/Payloads"])
    run(["mcopy", "-i", esp, boot_efi, "::/EFI/Boot/BOOTAA64.EFI"])
    run(["mcopy", "-i", esp, STAGE / "unixnu.toml", "::/EFI/UniXNU/unixnu.toml"])
    run(["mcopy", "-i", esp, STAGE / "checkpoint.txt", "::/EFI/UniXNU/checkpoint.txt"])
    run(["mcopy", "-i", esp, km_path, "::/EFI/UniXNU/Payloads/kernel.macho"])
    run(["mcopy", "-i", esp, STAGE / "kernel.macho.adt", "::/EFI/UniXNU/Payloads/kernel.macho.adt"])
    run(["mcopy", "-i", esp, STAGE / "kernel.macho.trustcache", "::/EFI/UniXNU/Payloads/kernel.macho.trustcache"])
    gpuaddon = STAGE / "kernel.macho.gpuaddon"
    if gpuaddon.is_file():
        run(["mcopy", "-i", esp, gpuaddon, "::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"])
    run(["mcopy", "-i", esp, BASE / "compressed-24B119/Data.dbr", "::/EFI/UniXNU/Payloads/scratch-data.img"])
    assert esp.stat().st_size == 128 * 1024 * 1024, f"esp size mismatch: {esp.stat().st_size}"

    print("=== [6/6] Verify Boot ESP ===", flush=True)
    run(["mdir", "-i", esp, "-/", "::"])
    print(f"kernel-marked.macho sha256={sha256(km_path)}", flush=True)
    print(f"esp.img             sha256={sha256(esp)}", flush=True)
    print("ALL DONE!", flush=True)


if __name__ == "__main__":
    main()
