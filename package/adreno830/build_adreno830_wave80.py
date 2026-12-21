#!/usr/bin/env python3
"""Clean-room, parameterized Wave 80 Adreno 830 kernel archive builder (libAdreno830.late.a).

Builds the complete SM8750 / Xiaomi 15 Ultra (xuanyuan, iOS 27.2 24B119) GPU initialization
archive directly from repository-local sources + user-extracted stock GPU firmware files
(gen80000_gmu.bin, gen80000_sqe.fw, gen80000_aqe.fw, gen80000_zap.mbn).

Zero runtime.dtb required (uses committed open-source xuanyuan-gpu-dt-metadata.json by default,
or parses a live runtime.dtb if present in --gpu-firmware-dir) and zero hardcoded /root/work paths.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
DEFAULT_SMMU = REPO_ROOT / "package/storage-ufs/smmu-4k"
DEFAULT_PM4 = REPO_ROOT / "kits/AdrenoPM4"
DEFAULT_SM8750_KIT = REPO_ROOT / "soc/sm8750/kits/Sm8750Platform"
DEFAULT_GPU_INPUTS = HERE / "gpu-inputs/prepare-xuanyuan-gpu-inputs.py"
DEFAULT_RELOC = REPO_ROOT / "scripts/relocate-data-to-klddata.py"
DEFAULT_IOACCEL_ABI = REPO_ROOT / "scripts/data/ioaccelerator-base-abi-24B119.json"
QBT_MEMBERS = ("qbt_core.o", "qbt_linux.o", "btqca.o", "qbt_transport.o")

C_SKIP = {
    "-std=gnu++2b", "-fno-rtti", "-fno-c++-static-destructors", "-fc++-static-destructors=none",
    "-fno-use-cxa-atexit", "-fencode-extended-block-signature", "-fblocks",
    "-fno-implicit-modules", "-fskip-odr-check-in-gmf", "-fsized-deallocation",
    "-fno-exceptions", "-fvisibility-inlines-hidden-static-local-var",
}


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd, **kw):
    return subprocess.run([str(x) for x in cmd], capture_output=True, text=True, **kw)


def late_treat(obj: Path, out: Path) -> list[str]:
    data = bytearray(obj.read_bytes())
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", data, 0)
    pos = 32
    renamed = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", data, pos + 64)[0]
            for k in range(nsects):
                so = pos + 72 + k * 80
                sect = data[so:so + 16].split(b"\x00", 1)[0]
                seg = data[so + 16:so + 32].split(b"\x00", 1)[0]
                if seg == b"__DATA" and sect == b"__mod_init_func":
                    data[so:so + 16] = b"__mod_init_funx" + b"\x00" * (16 - len(b"__mod_init_funx"))
                    renamed.append(sect.decode())
        elif cmd == 0x2:
            symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", data, pos + 8)
            for k in range(nsyms):
                no = symoff + k * 16
                strx, ntype, _, _, _ = struct.unpack_from("<IBBHQ", data, no)
                name = bytes(data[stroff + strx:data.index(b"\x00", stroff + strx)]).decode("latin1", "replace")
                if name.startswith("__GLOBAL__sub_I_") and not (ntype & 0x01):
                    data[no + 4] = ntype | 0x01
                    renamed.append(name)
        pos += cmdsize
    out.write_bytes(bytes(data))
    return renamed


def build_cxx(source: Path, output: Path, recipe: dict, includes: list[Path], awdl_enabled: bool):
    cmd = []
    it = iter(recipe["arguments"])
    for arg in it:
        if arg == recipe["file"]:
            cmd.append(str(source))
        elif arg in ("-o", "-MF", "-MT", "-MJ"):
            val = next(it)
            if arg == "-o":
                cmd.extend([arg, str(output)])
        elif arg == "-Xclang":
            val = next(it)
            if not val.startswith("-W"):
                cmd.extend([arg, val])
        elif not arg.startswith("-W"):
            cmd.append(arg)
    cmd += [
        "-Wno-unused-parameter", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-missing-designated-field-initializers",
        "-Wno-deprecated-volatile", "-Wno-error",
    ]
    for d in includes:
        cmd.extend(["-I", str(d)])
    cmd.append("-Os")
    if source.name == "XuanyuanSensors.cpp":
        cmd.append("-Oz")
    cmd.append("-mgeneral-regs-only")
    if awdl_enabled and source.name == "WifiNet.cpp":
        cmd.append("-DXY_AWDL_ENABLED=1")
    return run(cmd, cwd=recipe["directory"])


def build_c(source: Path, output: Path, recipe: dict, includes: list[Path]):
    cmd = []
    it = iter(recipe["arguments"])
    for arg in it:
        if arg == recipe["file"]:
            cmd.extend(["-x", "c", str(source)])
        elif arg in ("-o", "-MF", "-MT", "-MJ"):
            val = next(it)
            if arg == "-o":
                cmd.extend([arg, str(output)])
        elif arg == "-Xclang":
            val = next(it)
            if not val.startswith("-W"):
                cmd.extend([arg, val])
        elif arg in C_SKIP:
            continue
        elif not arg.startswith("-W"):
            cmd.append(arg)
    cmd += ["-Wno-unused-parameter", "-Wno-deprecated-enum-enum-conversion"]
    for d in includes:
        cmd.extend(["-I", str(d)])
    cmd.append("-Os")
    cmd.append("-mgeneral-regs-only")
    return run(cmd, cwd=recipe["directory"])


def parse_args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--tree", type=Path, required=True, help="UniXNU unified build tree (with build/xnu/ios-obj)")
    p.add_argument("--unixnu", type=Path, required=True, help="UniXNU checkout root (for drivers/AdrenoMetal)")
    p.add_argument("--gpu-firmware-dir", type=Path, required=True,
                   help="Directory with user-extracted gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn} (runtime.dtb optional)")
    p.add_argument("--out", type=Path, required=True, help="Output directory for libAdreno830.late.a")
    p.add_argument("--allow-unpinned-fw", action="store_true", help="Allow other HyperOS GPU firmware revisions")
    p.add_argument("--storage-archive", type=Path, default=None, help="Optional libXuanyuanStorage.a to deduplicate SMMU objects")
    p.add_argument("--ath12k-archive", type=Path, default=None, help="Optional libAth12kWifi.a to merge")
    p.add_argument("--ath12k-include", type=Path, default=None, help="Optional Ath12kWifi/include directory")
    p.add_argument("--enable-awdl", action="store_true", help="Compile WifiNet.cpp with -DXY_AWDL_ENABLED=1")
    p.add_argument("--qbt-archive", type=Path, default=None, help="Optional libQcaBluetooth.a to merge")
    p.add_argument("--qbb-archive", type=Path, default=None, help="Optional libQcomBaseband.a to merge")
    p.add_argument("--qbb-include", type=Path, default=REPO_ROOT / "package/qcom-baseband/baseband")
    return p.parse_args()


def main():
    args = parse_args()
    tree = args.tree.resolve()
    unixnu = args.unixnu.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    gen = out / "xuanyuan-gpu-inputs"
    gen.mkdir(parents=True, exist_ok=True)

    recipe_path = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    if not recipe_path.is_file():
        raise SystemExit(f"Missing XNU compile record: {recipe_path} (build XNU bootstrap/kernel first)")
    recipe = json.loads(recipe_path.read_text(encoding="utf-8").strip().rstrip(","))
    compiler = recipe["arguments"][0]
    target_arg = next(a for a in recipe["arguments"] if a.startswith("--target="))
    print(f"Compiler: {compiler} ({target_arg})", flush=True)

    # 1. Generate XuanyuanGpuInputs.h + XuanyuanGpuFirmware.S (from metadata + 4 stock GPU firmwares; no runtime.dtb needed)
    prep_cmd = [
        sys.executable, "-B", str(DEFAULT_GPU_INPUTS),
        "--inputs", str(args.gpu_firmware_dir.resolve()),
        "--out", str(gen),
    ]
    if args.allow_unpinned_fw:
        prep_cmd.append("--allow-unpinned-fw")
    r = run(prep_cmd)
    if r.returncode != 0:
        raise SystemExit("prepare-xuanyuan-gpu-inputs failed: " + (r.stdout + r.stderr)[-1500:])
    print(r.stdout.strip(), flush=True)

    # 2. Build include search list (all repo-local + UniXNU/drivers/AdrenoMetal)
    shim = out / "include-shim"
    adreno_metal_link = shim / "AdrenoMetal"
    shim.mkdir(parents=True, exist_ok=True)
    adreno_metal_src = unixnu / "drivers/AdrenoMetal"
    if not (adreno_metal_src / "OriginalAcceleratorABI.h").is_file():
        raise SystemExit(f"Missing {adreno_metal_src / 'OriginalAcceleratorABI.h'} in --unixnu")
    if adreno_metal_link.is_symlink() or adreno_metal_link.exists():
        adreno_metal_link.unlink()
    adreno_metal_link.symlink_to(adreno_metal_src)
    # NativeAdrenoAccelerator.cpp includes "../AdrenoMetal/OriginalAcceleratorABI.h",
    # so stage a thin shim directory where HERE's parent sees AdrenoMetal via -I shim/sub
    shim_sub = shim / "sub"
    shim_sub.mkdir(exist_ok=True)

    includes = [
        HERE,
        HERE / "platform/sm8750",
        DEFAULT_SMMU,
        DEFAULT_PM4,
        DEFAULT_SM8750_KIT,
        shim_sub,
        gen,
    ]
    if args.ath12k_include and args.ath12k_include.is_dir():
        includes.append(args.ath12k_include.resolve())

    # 3. Compile C++ driver units
    host_only = {"NativeAdrenoClient.cpp", "NativeAdrenoBoard.cpp"}
    has_wifi_headers = bool(args.ath12k_include and (args.ath12k_include / "nw_abi.h").is_file())
    has_wifi_archive = bool(args.ath12k_archive and args.ath12k_archive.is_file())
    wifi_ready = has_wifi_headers and has_wifi_archive
    if has_wifi_headers and not has_wifi_archive:
        print("  NOTE: --ath12k-include provided without --ath12k-archive; skipping WifiNet.cpp / XuanyuanWifiAwdl.cpp", flush=True)
    driver_objs, kit_objs, failures, late_objs = [], [], [], []
    for source in sorted(HERE.glob("*.cpp")):
        if source.name in host_only:
            continue
        if source.name == "WifiNet.cpp" and not wifi_ready:
            print("  skip WifiNet.cpp (requires paired --ath12k-include and --ath12k-archive)", flush=True)
            continue
        if source.name == "XuanyuanWifiAwdl.cpp" and not (wifi_ready and args.enable_awdl):
            print("  skip XuanyuanWifiAwdl.cpp (requires --ath12k-include + --ath12k-archive + --enable-awdl)", flush=True)
            continue
        obj = out / (source.stem + ".o")
        r = build_cxx(source, obj, recipe, includes, args.enable_awdl)
        if r.returncode != 0:
            failures.append((source.name, [l for l in (r.stdout + r.stderr).splitlines() if "error:" in l][:3]))
        else:
            driver_objs.append(obj)

    # 4. Compile C kit units (SMMU + AdrenoPM4 + platform/sm8750)
    storage_members = set()
    if args.storage_archive and args.storage_archive.is_file():
        storage_members.update(subprocess.check_output(["llvm-ar", "t", str(args.storage_archive)], text=True).splitlines())
    for src_dir in (DEFAULT_SMMU, DEFAULT_PM4, HERE / "platform/sm8750"):
        for source in sorted(src_dir.glob("*.c")):
            if source.stem.startswith("test_") or (source.stem + ".o") in storage_members:
                continue
            obj = out / (source.stem + ".kit.o")
            r = build_c(source, obj, recipe, includes)
            if r.returncode != 0:
                failures.append((source.name, [l for l in (r.stdout + r.stderr).splitlines() if "error:" in l][:3]))
            else:
                kit_objs.append(obj)

    # 5. Assemble XuanyuanGpuFirmware.o
    fw_obj = out / "XuanyuanGpuFirmware.o"
    r = run([compiler, "-c", target_arg, str(gen / "XuanyuanGpuFirmware.S"), "-o", str(fw_obj)])
    if r.returncode == 0:
        kit_objs.append(fw_obj)
    else:
        failures.append(("XuanyuanGpuFirmware.S", [r.stderr[-300:]]))

    print(f"Compiled objects: driver={len(driver_objs)} kit={len(kit_objs)} failures={len(failures)}", flush=True)
    for name, errs in failures:
        print("  FAIL", name, errs)
    if failures:
        raise SystemExit(1)

    # 6. Relocate __DATA -> __KLDDATA + late-treat __mod_init_func
    spec = importlib.util.spec_from_file_location("relocate_data", str(DEFAULT_RELOC))
    reloc = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reloc)
    moved = 0
    skip_reloc = {"Sm8750Rpmh", "Sm8750GpuPower"}
    for obj in driver_objs + kit_objs:
        if obj.stem.split(".")[0] in skip_reloc:
            continue
        moved += reloc.relocate(obj)
    print(f"Relocated __DATA -> __KLDDATA sections: {moved}", flush=True)

    for obj in driver_objs:
        awdl_glue = args.enable_awdl and obj.name == "XuanyuanWifiAwdl.o"
        if awdl_glue or b"__mod_init_func" in obj.read_bytes():
            late = out / (obj.stem + ".late.o")
            changed = late_treat(obj, late)
            if awdl_glue and changed:
                raise SystemExit(f"Unexpected static initializer in {obj}: {changed}")
            late_objs.append(late)
        else:
            late_objs.append(obj)

    # 7. Emit 24B119 IOAcceleratorES ABI bindings
    fixture = json.loads(DEFAULT_IOACCEL_ABI.read_text(encoding="utf-8"))
    slide = int(fixture["collection_slide"], 16)
    mangled = "__ZN15IOAcceleratorES"
    bindings = {
        f"{mangled}C2EPK11OSMetaClass": int(fixture["protected_compatible_constructor_aliases"][0], 16) + slide,
        f"{mangled}D2Ev": int(fixture["nondeleting_destructor"], 16) + slide,
        f"{mangled}10gMetaClassE": int(fixture["metaclass"], 16) + slide,
    }
    text, addresses = ".text\n.p2align 2\n", ""
    for name, addr in sorted(bindings.items()):
        if name.endswith("gMetaClassE"):
            addresses += f".globl {name}\n.set {name}, {addr:#x}\n"
        else:
            addresses += f".globl {name}.original\n.set {name}.original, {addr:#x}\n"
            text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    (out / "original-stubs.S").write_text(text, encoding="utf-8", newline="\n")
    (out / "original-addresses.S").write_text(addresses, encoding="utf-8", newline="\n")
    binding_objs = []
    for asm, obj in ((out / "original-stubs.S", out / "original-stubs.o"),
                     (out / "original-addresses.S", out / "original-addresses.o")):
        r = run([compiler, "-c", target_arg, str(asm), "-o", str(obj)])
        if r.returncode != 0:
            raise SystemExit("binding assembly failed: " + (r.stdout + r.stderr)[-800:])
        binding_objs.append(obj)

    # 8. Archive libAdreno830.late.a (+ optional relocated Wi-Fi / BT / Baseband archives)
    archive = out / "libAdreno830.late.a"
    if archive.exists():
        archive.unlink()
    members = late_objs + kit_objs + binding_objs
    subprocess.run(["llvm-ar", "rcsD", str(archive), *(str(m) for m in members)], check=True)

    def merge_archive(src_archive: Path, subdir: str, expected: tuple[str, ...] | None = None):
        work_dir = out / subdir
        if work_dir.exists():
            shutil.rmtree(work_dir)
        work_dir.mkdir()
        names = list(expected) if expected else subprocess.check_output(["llvm-ar", "t", str(src_archive)], text=True).splitlines()
        subprocess.run(["llvm-ar", "x", str(src_archive), *names], cwd=work_dir, check=True)
        objs = [work_dir / n for n in names]
        for o in objs:
            reloc.relocate(o)
        subprocess.run(["llvm-ar", "rcsD", str(archive), *(str(o) for o in objs)], check=True)
        print(f"Merged {len(objs)} relocated objects from {src_archive.name} into {archive.name}", flush=True)

    if args.ath12k_archive and args.ath12k_archive.is_file():
        merge_archive(args.ath12k_archive.resolve(), "ath12k-objs")
    if args.qbt_archive and args.qbt_archive.is_file():
        merge_archive(args.qbt_archive.resolve(), "qbt-objs", QBT_MEMBERS)
    if args.qbb_archive and args.qbb_archive.is_file():
        merge_archive(args.qbb_archive.resolve(), "qbb-objs")

    print(f"PASS Archive: {archive} ({archive.stat().st_size} bytes, sha256={sha256(archive)})", flush=True)


if __name__ == "__main__":
    main()
