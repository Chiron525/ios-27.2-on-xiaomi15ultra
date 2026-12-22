#!/usr/bin/env python3
"""Clean-room, pure-Python NGPUADD2 (`kernel.macho.gpuaddon`) packer & inspector for Xiaomi 15 Ultra.

Implements the exact UniXNU NGPUADD2 container format parsed by XNU (`kern_exec.c`) and
`UniXNU/scripts/{make-gpu-addon.py,addon-add-dir.py}`:
  Header (24 B): b"NGPUADD2", u32 count, u32 0, u64 total_bytes
  Per file:      u32 path_len (incl NUL, <= 160), u32 mode (0755/0644/0600),
                 u64 uncompressed_size, u64 compressed_size,
                 pad8(path + NUL), pad8(zlib.compress(body, 9))

Boot 394 full peripheral layout under `/private/var/ngpu/` (119 files total):
  - addons/NativeAdrenoMetal.bundle/  (AdrenoMetal + libvulkan_freedreno.dylib, built from UniXNU/AdrenoMetal)
  - addons/NativeAdrenoMetal.{publish,primelist,m2vpack}
  - firmware/peach/                   (user-extracted WCN7880 Wi-Fi firmware, proprietary-files.txt)
  - firmware/bluetooth/               (user-extracted Ganges BT firmware, proprietary-files.txt)
  - firmware/iris/vpu35_4v.mbn        (user-extracted SM8750 Iris video firmware, proprietary-files.txt)
  - audio/XuanyuanAudio.driver/ & BasebandVoice.driver/ (built from userland/audio-hal/)
  - wifi-bin/unixnu-wpa_supplicant & etc/wifi/wpa_supplicant.conf
  - baseband-{abm,bin,lib,runtime}/   (built from package/xuanyuan-baseband/build_baseband_wave77.py)
  - bluetooth-{bin,lib,runtime}/      (built from package/qca-bluetooth/build_bt_24b119.py)
  - video-decoders/H8.videodecoder    (built from userland/iris-vt/)
  - appsync/{coreservices,helper,lib,libexec}/ (AppSync_24B119, xuanyuan-gnssd, patched IPSW daemons)
  - daemons/ & xpc/launchd.plist{,.sig}
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import zlib

from build_trustcache_24b119 import extract_macho_cdhashes


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def read_ngpuadd2(path: Path) -> list[tuple[str, int, bytes]]:
    data = path.read_bytes()
    if data[:8] != b"NGPUADD2":
        raise ValueError(f"{path}: invalid magic {data[:8]!r} (expected b'NGPUADD2')")
    count, _pad, total = struct.unpack_from("<IIQ", data, 8)
    if total != len(data):
        raise ValueError(f"{path}: header total {total} != actual size {len(data)}")
    at = 24
    files: list[tuple[str, int, bytes]] = []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        name = data[at:at + plen - 1].decode("utf-8")
        at += (plen + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        if len(body) != size:
            raise ValueError(f"{path}: uncompressed size mismatch for {name} ({len(body)} != {size})")
        at += (packed + 7) & ~7
        files.append((name, mode, body))
    return files


def write_ngpuadd2(path: Path, files: list[tuple[str, int, bytes]]) -> bytes:
    chunks: list[bytes] = []
    for name, mode, body in files:
        norm = name.lstrip("/")
        raw = norm.encode("utf-8") + b"\0"
        if len(raw) > 160:
            raise ValueError(f"NGPUADD2 path exceeds 160 bytes: {norm}")
        packed = zlib.compress(body, 9)
        chunks.append(struct.pack("<IIQQ", len(raw), mode, len(body), len(packed)) + pad8(raw) + pad8(packed))
    payload = b"".join(chunks)
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(payload)) + payload
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(blob)
    return blob


def detect_mode(src: Path, body: bytes) -> int:
    if body[:4] in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
        return 0o755
    if src.stat().st_mode & 0o111:
        return 0o755
    return 0o644


def add_tree(table: dict[str, tuple[int, bytes]], prefix: str, directory: Path) -> int:
    added = 0
    base = directory.resolve()
    pref = prefix.strip("/")
    for f in sorted(base.rglob("*")):
        if not f.is_file():
            continue
        rel = f.relative_to(base).as_posix()
        key = f"{pref}/{rel}" if pref else rel
        body = f.read_bytes()
        table[key] = (detect_mode(f, body), body)
        added += 1
    return added


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--list", type=Path, default=None, help="Inspect an existing NGPUADD2 file and exit")
    p.add_argument("--out", type=Path, default=None, help="Output kernel.macho.gpuaddon path")
    p.add_argument("--base-addon", type=Path, default=None, help="Optional existing NGPUADD2 archive to merge on top of")
    p.add_argument(
        "--stage-dir",
        type=Path,
        default=None,
        help="Root staging directory whose relative paths map directly to NGPUADD2 paths (e.g. addons/..., firmware/...)",
    )
    p.add_argument(
        "--adreno-bundle",
        type=Path,
        default=None,
        help="Path to NativeAdrenoMetal.bundle directory -> addons/NativeAdrenoMetal.bundle/",
    )
    p.add_argument("--publish", action="store_true", help="Include addons/NativeAdrenoMetal.publish marker ('1\\n')")
    p.add_argument("--peach-fw-dir", type=Path, default=None, help="User-extracted WCN7880 Wi-Fi firmware -> firmware/peach/")
    p.add_argument("--bt-fw-dir", type=Path, default=None, help="User-extracted Ganges BT firmware -> firmware/bluetooth/")
    p.add_argument("--iris-fw", type=Path, default=None, help="User-extracted vpu35_4v.mbn -> firmware/iris/vpu35_4v.mbn")
    p.add_argument("--audio-dir", type=Path, default=None, help="Directory containing XuanyuanAudio.driver -> audio/")
    p.add_argument("--extra", action="append", default=[], metavar="PREFIX=PATH", help="Add directory or file under PREFIX")
    p.add_argument("--cdhash-json", type=Path, default=None, help="Optional JSON output listing embedded Mach-O CDHashes")
    return p.parse_args()


def main() -> None:
    args = parse_args()
    if args.list:
        files = read_ngpuadd2(args.list.resolve())
        print(f"NGPUADD2 {args.list}: {len(files)} files")
        for name, mode, body in files:
            hs = extract_macho_cdhashes(body)
            tag = f"MachO cdhash={hs[0].hex()}" if hs else "data"
            print(f"  {len(body):9d} {oct(mode):>6s} {name}  ({tag})")
        return

    if not args.out:
        raise SystemExit("Provide --out <kernel.macho.gpuaddon> (or --list <file>)")

    table: dict[str, tuple[int, bytes]] = {}
    if args.base_addon and args.base_addon.is_file():
        for name, mode, body in read_ngpuadd2(args.base_addon.resolve()):
            table[name] = (mode, body)

    if args.stage_dir:
        add_tree(table, "", args.stage_dir)
    if args.adreno_bundle:
        add_tree(table, "addons/NativeAdrenoMetal.bundle", args.adreno_bundle)
    if args.publish:
        table["addons/NativeAdrenoMetal.publish"] = (0o644, b"1\n")
    if args.peach_fw_dir:
        add_tree(table, "firmware/peach", args.peach_fw_dir)
    if args.bt_fw_dir:
        add_tree(table, "firmware/bluetooth", args.bt_fw_dir)
    if args.iris_fw:
        body = args.iris_fw.resolve().read_bytes()
        table["firmware/iris/vpu35_4v.mbn"] = (0o644, body)
    if args.audio_dir:
        add_tree(table, "audio", args.audio_dir)

    for spec in args.extra:
        if "=" not in spec:
            raise SystemExit(f"Invalid --extra {spec!r}; expected PREFIX=PATH")
        pref, raw_path = spec.split("=", 1)
        p = Path(raw_path).resolve()
        if p.is_dir():
            add_tree(table, pref, p)
        elif p.is_file():
            body = p.read_bytes()
            table[pref.strip("/")] = (detect_mode(p, body), body)
        else:
            raise SystemExit(f"Missing --extra input: {p}")

    if not table:
        raise SystemExit("No files staged for NGPUADD2 archive")

    ordered = [(name, mode, body) for name, (mode, body) in sorted(table.items())]
    out = args.out.resolve()
    blob = write_ngpuadd2(out, ordered)

    machos: dict[str, list[str]] = {}
    for name, _mode, body in ordered:
        hs = extract_macho_cdhashes(body)
        if hs:
            machos[name] = [h.hex() for h in hs]

    if args.cdhash_json:
        args.cdhash_json.resolve().write_text(
            json.dumps({"addon_sha256": hashlib.sha256(blob).hexdigest(), "machos": machos}, indent=2) + "\n",
            encoding="utf-8",
        )

    print(
        f"PASS NGPUADD2: {out} ({len(blob)} B, {len(ordered)} files, {len(machos)} signed Mach-Os, "
        f"sha256={hashlib.sha256(blob).hexdigest()})",
        flush=True,
    )


if __name__ == "__main__":
    main()
