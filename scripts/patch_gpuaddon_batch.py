#!/usr/bin/env python3
"""Batch-append multiple entries into ::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon inside <run-dir>/esp.img (zlib level 9)."""
import argparse
import hashlib
import struct
import subprocess
import zlib
from pathlib import Path


def parse_ngpuadd2(blob: bytes):
    assert len(blob) >= 24, "gpuaddon too short"
    magic, count, zero, total = struct.unpack("<8sIIQ", blob[:24])
    assert magic == b"NGPUADD2", f"bad magic {magic!r}"
    assert zero == 0, f"bad reserved field {zero}"
    assert total == len(blob), f"total {total} != len {len(blob)}"
    off = 24
    entries = []
    for _ in range(count):
        plen, mode, size, csize = struct.unpack("<IIQQ", blob[off:off + 24])
        off += 24
        path = blob[off:off + plen].rstrip(b"\x00").decode("utf-8")
        off += (plen + 7) & ~7
        cdata = blob[off:off + csize]
        off += (csize + 7) & ~7
        entries.append((path, mode, size, cdata))
    assert off == len(blob), f"parse ended at {off} != {len(blob)}"
    return entries


def encode_record(path: str, mode: int, size: int, cdata: bytes) -> bytes:
    path_b = path.encode("utf-8") + b"\x00"
    assert len(path_b) <= 160
    return (
        struct.pack("<IIQQ", len(path_b), mode, size, len(cdata))
        + path_b + bytes((-len(path_b)) % 8)
        + cdata + bytes((-len(cdata)) % 8)
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--base-esp", default="")
    ap.add_argument("--drop", action="append", default=[])
    ap.add_argument("--mode", action="append", default=[], metavar="PATH=OCTAL")
    ap.add_argument("specs", nargs="+")
    args = ap.parse_args()

    run_dir = Path(args.run_dir)
    esp_img = run_dir / "esp.img"
    assert esp_img.is_file() and esp_img.stat().st_size == 134217728
    src_esp = Path(args.base_esp) if args.base_esp else esp_img
    assert src_esp.is_file()

    addon_fat_path = "::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"
    orig_blob = subprocess.check_output(["mtype", "-i", str(src_esp), addon_fat_path])
    entries = parse_ngpuadd2(orig_blob)
    original_modes = {p: mode for p, mode, _, _ in entries}
    explicit_modes = {}
    for spec in args.mode:
        path, mode = spec.split("=", 1)
        mode = int(mode, 8)
        assert 0 <= mode <= 0o777 and path not in explicit_modes
        explicit_modes[path] = mode
    drop_set = {d.lstrip("/") for d in args.drop}
    kept = [e for e in entries if e[0] not in drop_set]
    existing_paths = {e[0] for e in kept}

    records = [encode_record(p, m, sz, cd) for (p, m, sz, cd) in kept]
    expected_sha = {}
    for spec in args.specs:
        assert "=" in spec, f"Bad spec (expected rel=src): {spec}"
        rel_path, src_arg = spec.split("=", 1)
        rel_path = rel_path.lstrip("/")
        assert rel_path not in existing_paths, f"{rel_path} already exists in gpuaddon"
        existing_paths.add(rel_path)

        raw_bytes = b"" if src_arg == "@empty" else Path(src_arg).read_bytes()
        zdata = zlib.compress(raw_bytes, 9)
        mode = explicit_modes.pop(rel_path, original_modes.get(rel_path, 0o644))
        records.append(encode_record(rel_path, mode, len(raw_bytes), zdata))
        expected_sha[rel_path] = (len(raw_bytes), len(zdata), hashlib.sha256(raw_bytes).hexdigest())

    assert not explicit_modes, f"Modes specified for unstaged paths: {sorted(explicit_modes)}"
    new_count = len(records)
    body = b"".join(records)
    new_total = 24 + len(body)
    new_blob = b"NGPUADD2" + struct.pack("<IIQ", new_count, 0, new_total) + body

    new_entries = parse_ngpuadd2(new_blob)
    assert len(new_entries) == new_count
    by_path = {e[0]: e for e in new_entries}
    for rel_path, (raw_len, z_len, exp_sha) in expected_sha.items():
        assert rel_path in by_path
        _, _, size, cdata = by_path[rel_path]
        assert size == raw_len and len(cdata) == z_len
        decomp = zlib.decompress(cdata)
        assert hashlib.sha256(decomp).hexdigest() == exp_sha, f"SHA mismatch before copy for {rel_path}"

    patched_file = run_dir / "kernel.macho.gpuaddon.patched"
    patched_file.write_bytes(new_blob)
    subprocess.run(["mcopy", "-o", "-i", str(esp_img), str(patched_file), addon_fat_path], check=True)
    readback = subprocess.check_output(["mtype", "-i", str(esp_img), addon_fat_path])
    assert readback == new_blob, "mtype readback mismatch after mcopy"
    rb_entries = {e[0]: e for e in parse_ngpuadd2(readback)}
    for rel_path, (_, _, exp_sha) in expected_sha.items():
        decomp = zlib.decompress(rb_entries[rel_path][3])
        assert hashlib.sha256(decomp).hexdigest() == exp_sha, f"Readback SHA mismatch for {rel_path}"
    assert esp_img.stat().st_size == 134217728

    mdir_out = subprocess.check_output(["mdir", "-i", str(esp_img), "::/EFI/UniXNU/Payloads"], text=True)
    print(mdir_out.strip())

    lines = []
    for name in ("boot.img", "esp.img"):
        h = hashlib.sha256((run_dir / name).read_bytes()).hexdigest()
        lines.append(f"{h}  {name}\n")
    (run_dir / "sha256.txt").write_text("".join(lines), newline="\n")
    subprocess.run(["sha256sum", "-c", "sha256.txt"], cwd=str(run_dir), check=True)
    patched_file.unlink()
    for rel_path, (raw_len, z_len, exp_sha) in expected_sha.items():
        print(f"  +{rel_path:32s} raw={raw_len:8d} z9={z_len:8d} sha256={exp_sha[:16]}")
    print(
        f"GPUADDON BATCH Z9 OK: count={len(entries)}-{len(entries)-len(kept)}+{len(expected_sha)}->{new_count}, "
        f"total={len(orig_blob)}->{new_total}"
    )


if __name__ == "__main__":
    main()
