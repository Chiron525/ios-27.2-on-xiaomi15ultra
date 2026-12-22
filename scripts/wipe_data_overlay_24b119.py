#!/usr/bin/env python3
"""Clean-room SHNGDATA Data-overlay wipe generator & safe adb cleaner for Xiaomi 15 Ultra (24B119).

What `--wipe-data` / clean-install does on Xiaomi 15 Ultra:
  - Resets ONLY the 129-block (528,384-byte) `SHNGDATA` overlay header + allocation bitmap
    at `data_store_first_lba` inside the `linux` UFS partition (1 header block + 128 zeroed
    4 KiB bitmap blocks covering 4,194,304 * 4 KiB = 16 GiB).
  - Does NOT modify `SHNGROOT` (OS / SystemOS compressed root images),
  - Does NOT modify VerifiedRoot owner policy (`trusted-key.bin` / `manifest.header.bin`),
  - Does NOT modify `boot_a` (Android), `boot_b` (UEFI), or the ESP partition.

On the next iOS boot, XNU mounts the clean overlay and replays `scratch-data.img` fresh.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

HEADER_FMT = "<8sIIQ32sII"
MAGIC = b"SHNGDATA"


def build_clean_overlay(
    seed_sha256: bytes,
    version: int = 1,
    header_blocks: int = 64,
    data_blocks: int = 4194304,
    generation: int = 1,
) -> bytes:
    if len(seed_sha256) != 32:
        raise ValueError(f"seed_sha256 must be 32 bytes, got {len(seed_sha256)}")
    if data_blocks % (4096 * 8) != 0:
        raise ValueError(f"data_blocks ({data_blocks}) must be a multiple of 32768")

    prefix = struct.pack("<8sIIQ32sI", MAGIC, version, header_blocks, data_blocks, seed_sha256, generation)
    crc = zlib.crc32(prefix) & 0xFFFFFFFF
    hdr = prefix + struct.pack("<I", crc)
    hdr_block = hdr + bytes(4096 - len(hdr))
    bitmap_blocks = data_blocks // (4096 * 8)
    return hdr_block + bytes(bitmap_blocks * 4096)


def parse_shngdata_header(block: bytes) -> dict:
    if len(block) < 64 or block[:8] != MAGIC:
        raise ValueError(f"Not a valid SHNGDATA block (magic={block[:8]!r})")
    magic, ver, hdr_blks, data_blks, seed_sha, gen, crc = struct.unpack_from(HEADER_FMT, block, 0)
    calc_crc = zlib.crc32(block[:60]) & 0xFFFFFFFF
    return {
        "magic": magic.decode("ascii"),
        "version": ver,
        "header_blocks": hdr_blks,
        "data_blocks": data_blks,
        "seed_sha256": seed_sha.hex(),
        "generation": gen,
        "crc": hex(crc),
        "crc_valid": crc == calc_crc,
    }


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out", type=Path, default=None, help="Write clean data-overlay-metadata.bin to this path")
    p.add_argument(
        "--from-existing",
        type=Path,
        default=None,
        help="Read existing 4 KiB SHNGDATA header block to preserve exact seed_sha256/data_blocks",
    )
    p.add_argument(
        "--seed-sha256",
        default=None,
        help="64-hex SHA-256 of the raw uncompressed APFS Data seed (e.g. 48bd23bd... for 24B119)",
    )
    p.add_argument("--data-blocks", type=int, default=4194304, help="Overlay capacity in 4 KiB blocks (default 4194304 = 16 GiB)")
    p.add_argument("--header-blocks", type=int, default=64, help="Header block count field (default 64)")
    p.add_argument("--generation", type=int, default=1, help="Overlay generation counter (default 1)")
    p.add_argument("--adb-wipe", action="store_true", help="Safely wipe the SHNGDATA overlay on an Android-booted device over adb")
    p.add_argument("--adb", default="adb", help="Path to adb binary (default: adb)")
    p.add_argument("--serial", default=None, help="Optional adb device serial (-s)")
    p.add_argument("--linux-part", default="/dev/block/by-name/linux", help="Target UFS partition path on device")
    p.add_argument("--data-rel-lba", type=int, default=None, help="4 KiB LBA offset of SHNGDATA relative to start of linux partition")
    return p.parse_args()


def adb_cmd(args: argparse.Namespace, *rest: str) -> list[str]:
    cmd = [args.adb]
    if args.serial:
        cmd += ["-s", args.serial]
    cmd.extend(rest)
    return cmd


def main() -> None:
    args = parse_args()

    if args.from_existing:
        info = parse_shngdata_header(args.from_existing.read_bytes())
        if not info["crc_valid"]:
            raise SystemExit(f"Existing SHNGDATA header CRC mismatch: {info}")
        seed_sha = bytes.fromhex(info["seed_sha256"])
        ver, hdr_blks, data_blks = info["version"], info["header_blocks"], info["data_blocks"]
    elif args.seed_sha256:
        seed_sha = bytes.fromhex(args.seed_sha256.strip())
        ver, hdr_blks, data_blks = 1, args.header_blocks, args.data_blocks
    elif args.adb_wipe:
        if args.data_rel_lba is None:
            raise SystemExit("--adb-wipe requires --data-rel-lba <4k-lba-offset-within-linux-partition>")
        # Read live SHNGROOT (block 0) and live SHNGDATA (data_rel_lba) first via su
        blk0 = subprocess.check_output(
            adb_cmd(args, "shell", f"su -c 'dd if={args.linux_part} bs=4096 count=1 2>/dev/null'")
        )
        if blk0[:8] != b"SHNGROOT":
            raise SystemExit(f"Refusing wipe: block 0 of {args.linux_part} is not SHNGROOT ({blk0[:8]!r})")
        live_hdr = subprocess.check_output(
            adb_cmd(args, "shell", f"su -c 'dd if={args.linux_part} bs=4096 skip={args.data_rel_lba} count=1 2>/dev/null'")
        )
        info = parse_shngdata_header(live_hdr)
        if not info["crc_valid"]:
            raise SystemExit(f"Refusing wipe: live SHNGDATA header at rel_lba={args.data_rel_lba} has invalid CRC: {info}")
        print(f"Verified live SHNGROOT + SHNGDATA at rel_lba={args.data_rel_lba}: {info}", flush=True)
        seed_sha = bytes.fromhex(info["seed_sha256"])
        ver, hdr_blks, data_blks = info["version"], info["header_blocks"], info["data_blocks"]
    else:
        raise SystemExit("Provide --seed-sha256 <64hex>, --from-existing <hdr.bin>, or --adb-wipe --data-rel-lba <lba>")

    overlay = build_clean_overlay(
        seed_sha256=seed_sha,
        version=ver,
        header_blocks=hdr_blks,
        data_blocks=data_blks,
        generation=args.generation,
    )
    ov_sha = hashlib.sha256(overlay).hexdigest()
    ov_blocks = len(overlay) // 4096

    if args.out:
        out = args.out.resolve()
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(overlay)
        print(f"WROTE clean SHNGDATA overlay: {out} ({len(overlay)} B / {ov_blocks} blocks, sha256={ov_sha})", flush=True)

    if args.adb_wipe:
        if args.data_rel_lba is None:
            raise SystemExit("--adb-wipe requires --data-rel-lba")
        with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as tf:
            tmp_path = Path(tf.name)
            tf.write(overlay)
        try:
            subprocess.run(adb_cmd(args, "push", str(tmp_path), "/data/local/tmp/unixnu-clean-ov.bin"), check=True)
            subprocess.run(
                adb_cmd(
                    args, "shell",
                    f"su -c 'dd if=/data/local/tmp/unixnu-clean-ov.bin of={args.linux_part} "
                    f"bs=4096 seek={args.data_rel_lba} count={ov_blocks} conv=notrunc,fsync && "
                    f"rm -f /data/local/tmp/unixnu-clean-ov.bin'",
                ),
                check=True,
            )
            readback = subprocess.check_output(
                adb_cmd(args, "shell", f"su -c 'dd if={args.linux_part} bs=4096 skip={args.data_rel_lba} count={ov_blocks} 2>/dev/null'")
            )
            rb_sha = hashlib.sha256(readback).hexdigest()
            if rb_sha != ov_sha:
                raise SystemExit(f"Readback SHA-256 mismatch after wipe: {rb_sha} != {ov_sha}")
            print(f"PASS --wipe-data verified on device at rel_lba={args.data_rel_lba} ({ov_blocks} blocks, sha256={ov_sha})", flush=True)
        finally:
            tmp_path.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
