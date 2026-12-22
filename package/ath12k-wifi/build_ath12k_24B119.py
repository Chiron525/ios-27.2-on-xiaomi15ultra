#!/usr/bin/env python3
"""Clean-room, parameterized Qualcomm WCN7880 (Peach) ath12k 24B119 archive builder.

Takes an upstream UniXNU `drivers/Ath12kWifi` checkout, stages an isolated working copy,
applies the Xiaomi 15 Ultra Peach / iOS 27.2 (24B119) patches co-located in this directory,
compiles all objects for arm64e PAC (`-mgeneral-regs-only`), prefixes internal symbols with
`_nwk` while preserving the 37 exported `nw_*` ABI symbols, and writes `libAth12kWifi.a`.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

KEEP_EXPORTED_SYMBOLS = {
    "_nw_wifi_start",
    "_nw_wifi_step",
    "_nw_wifi_stop",
    "_nw_wifi_stats",
    "_nw_wifi_set_events",
    "_nw_wifi_scan",
    "_nw_wifi_scan_frequencies",
    "_nw_wifi_bss_count",
    "_nw_wifi_bss_get",
    "_nw_wifi_connect",
    "_nw_wifi_disconnect",
    "_nw_wifi_tx",
    "_nw_wifi_status_get",
    "_nw_wifi_where",
    "_nw_wifi_power",
    "_nw_wifi_tx_packet",
    "_nw_wifi_link_state",
    "_nw_wifi_tx_reasons",
    "_nw_wifi_buffer_stats_get",
    "_nw_wifi_buffer_pool_configure",
    "_nw_wifi_buffer_pool_trim",
    "_nw_wifi_irq_mode",
    "_nw_wifi_irq_pending",
    "_nw_wifi_wait_ms",
    "_nw_wifi_poll",
    "_nw_wifi_control_transport_set",
    "_nw_wifi_control_attach",
    "_nw_wifi_control_detach",
    "_nw_wifi_control_receive",
    "_nw_wifi_control_writable",
    "_nw_wifi_control_stats_get",
    "_nw_wifi_set_platform",
    "_nw_wifi_diag_read",
    "_nw_control_begin",
    "_nw_control_put_u32",
    "_nw_control_decode",
    "_nw_control_get",
}


def find_tool(explicit: str | None, sibling_dir: Path | None, candidates: list[str]) -> str:
    if explicit:
        return explicit
    if sibling_dir:
        for name in candidates:
            cand = sibling_dir / name
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand)
    for name in candidates:
        found = shutil.which(name)
        if found:
            return found
    raise SystemExit(f"Required LLVM tool not found: {candidates}")


def run(cmd: list[str], cwd: Path | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, check=True)


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--ath12k-dir",
        type=Path,
        required=True,
        help="Path to upstream UniXNU drivers/Ath12kWifi directory",
    )
    p.add_argument("--out", type=Path, required=True, help="Output directory for libAth12kWifi.a")
    p.add_argument("--clang", default=None, help="arm64e ptrauth-capable clang binary")
    p.add_argument("--llvm-nm", default=None, help="llvm-nm binary")
    p.add_argument("--llvm-objcopy", default=None, help="llvm-objcopy binary")
    p.add_argument("--llvm-ar", default=None, help="llvm-ar binary")
    p.add_argument(
        "--native",
        type=Path,
        default=None,
        help="Optional native XNU Mach-O to audit external undefined symbols against",
    )
    p.add_argument("--opt", default="-O2", choices=("-O2", "-Oz"), help="Optimization level")
    p.add_argument(
        "--warm-reset",
        action="store_true",
        help="Also apply stage-wifi-warm-reset.py MHI warm-reset patch",
    )
    p.add_argument("--jobs", type=int, default=8, help="Parallel compile workers")
    return p.parse_args()


def main() -> None:
    args = parse_args()
    here = Path(__file__).resolve().parent
    src_mod = args.ath12k_dir.resolve()
    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    clang = args.clang or os.environ.get("UNIXNU_ARM64E_CLANG") or os.environ.get("CROSS_CLANG")
    if not clang:
        clang = find_tool(None, None, ["clang-24", "clang"])
    clang_bin_dir = Path(clang).resolve().parent
    llvm_nm = find_tool(args.llvm_nm, clang_bin_dir, ["llvm-nm"])
    llvm_objcopy = find_tool(args.llvm_objcopy, clang_bin_dir, ["llvm-objcopy"])
    llvm_ar = find_tool(args.llvm_ar, clang_bin_dir, ["llvm-ar"])

    mod = out_dir / "Ath12kWifi-work"
    obj_raw = out_dir / "obj/raw"
    obj_pfx = out_dir / "obj/prefixed"
    archive_out = out_dir / "libAth12kWifi.a"

    if mod.exists():
        shutil.rmtree(mod)
    shutil.copytree(src_mod, mod, symlinks=True)
    for d in (mod / "out", obj_raw, obj_pfx):
        if d.exists():
            shutil.rmtree(d)
    archive_out.unlink(missing_ok=True)
    obj_raw.mkdir(parents=True, exist_ok=True)
    obj_pfx.mkdir(parents=True, exist_ok=True)

    run(["bash", "tools/fetch-sources.sh"], cwd=mod)
    run(["bash", "tools/prepare.sh"], cwd=mod)
    run([sys.executable, "-B", str(here / "patch_ath12k_peach.py"), str(mod)])
    run([sys.executable, "-B", str(here / "stage-peach-station-rx.py"), "source", str(mod / "out/ath12k-src")])
    if args.warm_reset or os.environ.get("BH547_DMA_WARM_RESET") == "1":
        run([sys.executable, "-B", str(here / "stage-wifi-warm-reset.py"), "mhi", str(mod)])
    run([sys.executable, "-B", str(here / "patch_ath12k_24B119.py"), str(mod)])

    res_inc = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip() + "/include"
    base_flags = [
        "--target=arm64e-apple-ios27.0",
        "-fptrauth-function-pointer-type-discrimination",
        "-mkernel",
        args.opt,
        "-g0",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-common",
        "-fno-strict-aliasing",
        "-fwrapv",
        "-fno-stack-protector",
        "-Wno-incompatible-pointer-types",
        "-Wno-error",
        "-fno-delete-null-pointer-checks",
        "-mgeneral-regs-only",
        "-momit-leaf-frame-pointer",
        "-std=gnu11",
        "-w",
        "-DCONFIG_ATH12K_DEBUG",
        "-DCONFIG_CFG80211=1",
        "-DCONFIG_MAC80211=1",
        "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0",
        '-DCONFIG_MAC80211_RC_DEFAULT=""',
        "-nostdinc",
        "-isystem", str(mod / "shim/libc"),
        "-isystem", res_inc,
        "-include", "lx_pci.h",
        "-I", str(mod / "shim/include"),
        "-I", str(mod / "include"),
        "-I", str(mod / "out/pinned"),
        "-I", str(mod / "src"),
        "-I", str(mod / "out"),
    ]

    trees = {
        "ath12k": ["-I", str(mod / "out/ath12k-src"), "-I", str(mod / "out/ath12k-src/wifi7")],
        "mhi": ["-I", str(mod / "out/mhi-src")],
        "qmi": ["-I", str(mod / "out/os-src")],
        "mac80211": ["-I", str(mod / "out/mac80211")],
        "cfg80211": ["-I", str(mod / "out/cfg80211")],
        "generated": ["-I", str(mod / "out/cfg80211")],
        "crypto": ["-I", str(mod / "shim/crypto"), "-I", str(mod / "out/crypto")],
    }

    jobs = []
    for raw_line in (mod / "tools/sources.txt").read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        tree, _, name = line.partition(":") if ":" in line else ("", "", line)
        if tree == "ath12k":
            src = mod / "out/ath12k-src" / name
        elif tree == "mhi":
            src = mod / "out/mhi-src" / name
        elif tree == "qmi":
            src = mod / "out/os-src" / name
        elif tree in ("mac80211", "cfg80211", "crypto"):
            src = mod / "out" / tree / name
        elif tree == "generated":
            src = mod / "out" / name
        else:
            src = mod / name

        stem = src.stem
        prefix = "w7_" if "/wifi7/" in str(src) else (tree + "_" if tree else "")
        obj_name = prefix + stem + ".o"
        extra = list(trees.get(tree, trees["ath12k"] if name.startswith("src/") else []))
        if name.startswith("src/nw_cfg80211_"):
            extra = list(trees["cfg80211"])
        if name == "src/nw_fils.c":
            extra = list(trees["mac80211"])
        if name == "src/nw_crypto_mac80211.c":
            extra = list(trees["crypto"]) + list(trees["mac80211"])
        if tree == "crypto" and name == "aes-siv.c":
            extra += ["-Daes_siv_encrypt=nw_aes_siv_encrypt", "-Daes_siv_decrypt=nw_aes_siv_decrypt"]
        jobs.append((src, obj_raw / obj_name, obj_pfx / obj_name, extra))

    def compile_one(job):
        src, raw_obj, _, extra = job
        cmd = [clang, "-c", *extra, *base_flags, str(src), "-o", str(raw_obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        return (src, "" if r.returncode == 0 else r.stderr)

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = list(pool.map(compile_one, jobs))

    errs = [(s, e) for s, e in results if e]
    if errs:
        for s, e in errs[:8]:
            sys.stderr.write(f"=== COMPILE ERROR: {s} ===\n{e}\n")
        raise SystemExit(f"{len(errs)} compile errors")
    print(f"Compiled {len(jobs)} Ath12kWifi objects with {Path(clang).name} ({args.opt})", flush=True)

    defined_syms = set()
    for _, raw_obj, _, _ in jobs:
        nm_out = subprocess.check_output([llvm_nm, "-g", "--defined-only", str(raw_obj)], text=True)
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] not in KEEP_EXPORTED_SYMBOLS:
                defined_syms.add(parts[2])

    rename_map = out_dir / "obj/rename.txt"
    rename_map.write_text("".join(f"{s} _nwk{s}\n" for s in sorted(defined_syms)), encoding="utf-8")

    pfx_objs = []
    for _, raw_obj, pfx_obj, _ in jobs:
        shutil.copyfile(raw_obj, pfx_obj)
        subprocess.run([llvm_objcopy, f"--redefine-syms={rename_map}", str(pfx_obj)], check=True)
        pfx_objs.append(pfx_obj)

    subprocess.run([llvm_ar, "rcs", str(archive_out), *[str(o) for o in pfx_objs]], check=True)
    digest = hashlib.sha256(archive_out.read_bytes()).hexdigest()
    print(f"Archived {len(pfx_objs)} prefixed objects -> {archive_out} ({archive_out.stat().st_size} B, sha256={digest})", flush=True)

    if args.native and args.native.is_file():
        arch_nm = subprocess.check_output([llvm_nm, str(archive_out)], text=True)
        a_def, a_undef = set(), set()
        for line in arch_nm.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "U":
                a_undef.add(parts[1])
            elif len(parts) == 3 and parts[1] != "U":
                a_def.add(parts[2])
        ext_undef = sorted(a_undef - a_def)
        kern_nm = subprocess.check_output([llvm_nm, str(args.native)], text=True)
        kern_def = {parts[2] for line in kern_nm.splitlines() if len(parts := line.split()) == 3 and parts[1] != "U"}
        missing = [s for s in ext_undef if s not in kern_def]
        print(f"Symbol audit: external_undef={len(ext_undef)}, resolved={len(ext_undef) - len(missing)}, missing={len(missing)}", flush=True)
        if missing:
            raise SystemExit(f"Missing symbols in native kernel: {missing}")


if __name__ == "__main__":
    main()
