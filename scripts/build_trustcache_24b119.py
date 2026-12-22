#!/usr/bin/env python3
"""Clean-room, pure-Python 24B119 TrustCache bundle builder for Xiaomi 15 Ultra (xuanyuan).

Builds `kernel.macho.trustcache` (DarwinBoot multi-module version-2 trust bundle) from:
  1. One or more unchanged Apple 24B119 IPSW TrustCache IM4P or raw version-2 modules
     (e.g., StaticTrustCache + Cryptex OS/App trust caches from the builder's own IPSW),
  2. Optional locally built/patched Mach-O userland binaries inside an `NGPUADD2` addon
     (`--gpu-addon`) and/or a directory (`--macho-dir`) and/or explicit 40-hex CDHashes (`--cdhash`).

IMPORTANT: `kernel.macho.trustcache` is a DarwinBoot / XNU AMFI CDHash table and has ZERO
cryptographic dependency on VerifiedRoot's device-private `trusted-key.bin` owner anchor.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import uuid
import zlib


def parse_der(data: bytes, at: int) -> tuple[int, bytes, int]:
    tag, size = data[at], data[at + 1]
    at += 2
    if size & 0x80:
        n = size & 0x7F
        size = int.from_bytes(data[at:at + n], "big")
        at += n
    if at + size > len(data):
        raise ValueError("DER element exceeds input length")
    return tag, data[at:at + size], at + size


def load_trust_modules(path: Path) -> list[bytes]:
    """Load either an IM4P-wrapped v2 module, a raw v2 module, or an existing multi-module bundle."""
    data = path.read_bytes()
    if data[:1] == b"\x30":
        _, seq, _ = parse_der(data, 0)
        fields, at = [], 0
        while at < len(seq):
            kind, value, at = parse_der(seq, at)
            fields.append((kind, value))
        if len(fields) < 4 or fields[0][1] != b"IM4P" or fields[3][0] != 4:
            raise ValueError(f"{path}: not a valid IM4P trust cache")
        data = fields[3][1]

    # Raw version-2 trust cache module?
    if len(data) >= 24:
        ver = struct.unpack_from("<I", data, 0)[0]
        if ver == 2:
            cnt = struct.unpack_from("<I", data, 20)[0]
            if len(data) == 24 + cnt * 24:
                return [data]

    # Existing DarwinBoot multi-module bundle?
    if len(data) >= 8:
        count = struct.unpack_from("<I", data, 0)[0]
        if 0 < count <= 128 and len(data) >= 4 + 4 * count:
            starts = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
            if all(starts[i] < starts[i + 1] for i in range(count)):
                mods = [data[starts[i]:starts[i + 1]] for i in range(count)]
                if all(len(m) >= 24 and struct.unpack_from("<I", m, 0)[0] == 2 for m in mods):
                    return mods

    raise ValueError(f"{path}: unrecognized trust cache format ({len(data)} bytes)")


def extract_macho_cdhashes(buf: bytes) -> list[bytes]:
    """Extract 20-byte XNU AMFI CDHashes from a 64-bit or fat Mach-O's LC_CODE_SIGNATURE."""
    if len(buf) < 32:
        return []
    slices: list[bytes] = []
    magic = struct.unpack_from("<I", buf, 0)[0]
    if magic in (0xBEBAFECA, 0xCAFEBABE):
        nfat = struct.unpack_from(">I", buf, 4)[0]
        for i in range(nfat):
            _, _, foff, fsz, _ = struct.unpack_from(">IIIII", buf, 8 + i * 20)
            slices.append(buf[foff:foff + fsz])
    elif magic == 0xFEEDFACF:
        slices.append(buf)
    else:
        return []

    cdhashes: list[bytes] = []
    for sl in slices:
        if len(sl) < 32:
            continue
        ncmds = struct.unpack_from("<I", sl, 16)[0]
        off = 32
        for _ in range(ncmds):
            if off + 8 > len(sl):
                break
            cmd, cmdsize = struct.unpack_from("<II", sl, off)
            if cmdsize < 8:
                break
            if cmd == 0x1D:  # LC_CODE_SIGNATURE
                doff, dsz = struct.unpack_from("<II", sl, off + 8)
                sb = sl[doff:doff + dsz]
                if len(sb) >= 12 and struct.unpack_from(">I", sb, 0)[0] == 0xFADE0CC0:
                    bcnt = struct.unpack_from(">I", sb, 8)[0]
                    best = None
                    for bi in range(bcnt):
                        _, boff = struct.unpack_from(">II", sb, 12 + bi * 8)
                        if boff + 40 > len(sb):
                            continue
                        cmagic, clen = struct.unpack_from(">II", sb, boff)
                        if cmagic == 0xFADE0C02:  # CodeDirectory
                            htype = sb[boff + 37]
                            cd = sb[boff:boff + clen]
                            digest = hashlib.sha256(cd).digest()[:20] if htype == 2 else hashlib.sha1(cd).digest()
                            # Prefer SHA-256 CodeDirectory when both SHA-1 and SHA-256 slots exist
                            if best is None or htype == 2:
                                best = digest
                    if best is not None:
                        cdhashes.append(best)
            off += cmdsize
    return cdhashes


def cdhashes_from_ngpuadd2(addon_path: Path) -> list[tuple[str, bytes]]:
    data = addon_path.read_bytes()
    if data[:8] != b"NGPUADD2":
        raise ValueError(f"{addon_path}: not an NGPUADD2 archive")
    count = struct.unpack_from("<I", data, 8)[0]
    at = 24
    found: list[tuple[str, bytes]] = []
    for _ in range(count):
        plen, _mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        name = data[at:at + plen - 1].decode("utf-8", "replace")
        at += (plen + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        if len(body) != size:
            raise ValueError(f"{addon_path}: size mismatch for {name}")
        at += (packed + 7) & ~7
        for h in extract_macho_cdhashes(body):
            found.append((name, h))
    return found


def valid_like_darwinboot(data: bytes) -> bool:
    """Exact structural checks from DarwinBoot.c ValidTrustCaches()."""
    if len(data) < 8:
        return False
    count = struct.unpack_from("<I", data, 0)[0]
    if not 0 < count <= 128 or len(data) < 4 + 4 * count:
        return False
    for index in range(count):
        start = struct.unpack_from("<I", data, 4 + 4 * index)[0]
        end = struct.unpack_from("<I", data, 8 + 4 * index)[0] if index + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) or end > len(data) or end - start < 24:
            return False
        if struct.unpack_from("<I", data, start)[0] != 2:
            return False
        entries = struct.unpack_from("<I", data, start + 20)[0]
        if end - start != 24 + entries * 24:
            return False
        for entry in range(entries):
            at = start + 24 + entry * 24
            if not 1 <= data[at + 20] <= 4:
                return False
            if entry and data[at - 24:at - 4] >= data[at:at + 20]:
                return False
    return True


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out", type=Path, required=True, help="Output kernel.macho.trustcache path")
    p.add_argument(
        "--ipsw-trust",
        type=Path,
        action="append",
        default=[],
        help="Apple IPSW TrustCache IM4P, raw v2 module, or directory of .trustcache files (repeatable)",
    )
    p.add_argument(
        "--gpu-addon",
        type=Path,
        default=None,
        help="Optional NGPUADD2 archive; automatically extracts CDHashes from all embedded signed Mach-Os",
    )
    p.add_argument(
        "--macho-dir",
        type=Path,
        action="append",
        default=[],
        help="Optional directory to scan recursively for signed Mach-O binaries (repeatable)",
    )
    p.add_argument(
        "--cdhash",
        action="append",
        default=[],
        help="Explicit 40-hex-character (20-byte) CDHash to include in the owner trust module (repeatable)",
    )
    p.add_argument(
        "--hash-type",
        type=int,
        default=2,
        choices=(1, 2, 3, 4),
        help="TrustCache entry hash_type (default 2 = SHA-256 truncated to 20 bytes)",
    )
    return p.parse_args()


def main() -> None:
    args = parse_args()
    modules: list[bytes] = []
    input_sources: list[str] = []

    for item in args.ipsw_trust:
        p = item.resolve()
        paths = sorted(c for c in p.rglob("*") if c.is_file()) if p.is_dir() else [p]
        for cand in paths:
            try:
                loaded = load_trust_modules(cand)
            except ValueError:
                if p.is_dir():
                    continue
                raise
            modules.extend(loaded)
            input_sources.append(str(cand))

    if not modules:
        raise SystemExit("At least one --ipsw-trust module (StaticTrustCache IM4P or raw v2 module) is required")

    # Collect existing hashes so we don't duplicate IPSW hashes in the owner module
    existing_hashes: set[bytes] = set()
    for mod in modules:
        cnt = struct.unpack_from("<I", mod, 20)[0]
        for i in range(cnt):
            existing_hashes.add(mod[24 + i * 24:24 + i * 24 + 20])

    owner_map: dict[bytes, list[str]] = {}
    if args.gpu_addon and args.gpu_addon.is_file():
        for name, h in cdhashes_from_ngpuadd2(args.gpu_addon.resolve()):
            if h not in existing_hashes:
                owner_map.setdefault(h, []).append(f"ngpuadd2:{name}")

    for mdir in args.macho_dir:
        base = mdir.resolve()
        for f in sorted(base.rglob("*")):
            if not f.is_file():
                continue
            buf = f.read_bytes()
            if buf[:4] in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
                for h in extract_macho_cdhashes(buf):
                    if h not in existing_hashes:
                        owner_map.setdefault(h, []).append(str(f.relative_to(base)))

    for hex_h in args.cdhash:
        raw_h = bytes.fromhex(hex_h.strip())
        if len(raw_h) != 20:
            raise SystemExit(f"Invalid CDHash length ({len(raw_h)} B != 20 B): {hex_h}")
        if raw_h not in existing_hashes:
            owner_map.setdefault(raw_h, []).append("cli:--cdhash")

    if owner_map:
        sorted_hashes = sorted(owner_map)
        ident = uuid.uuid5(
            uuid.NAMESPACE_URL,
            "org.unixnu.xuanyuan.owner:" + "".join(h.hex() for h in sorted_hashes),
        ).bytes
        owner_mod = struct.pack("<I16sI", 2, ident, len(sorted_hashes)) + b"".join(
            h + bytes([args.hash_type, 0, 0, 0]) for h in sorted_hashes
        )
        modules.append(owner_mod)

    cursor = 4 + 4 * len(modules)
    offsets: list[int] = []
    for mod in modules:
        offsets.append(cursor)
        cursor += len(mod)
    bundle = struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules)

    if not valid_like_darwinboot(bundle):
        raise SystemExit("Generated trust cache bundle failed DarwinBoot ValidTrustCaches() check")

    out = args.out.resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(bundle)

    report = {
        "bundle_sha256": hashlib.sha256(bundle).hexdigest(),
        "bundle_bytes": len(bundle),
        "module_count": len(modules),
        "module_entries": [struct.unpack_from("<I", m, 20)[0] for m in modules],
        "ipsw_inputs": input_sources,
        "owner_cdhash_count": len(owner_map),
        "owner_cdhashes": {h.hex(): srcs for h, srcs in sorted(owner_map.items())},
    }
    out.with_suffix(out.suffix + ".json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(
        f"PASS trustcache: {out} ({len(bundle)} B, {len(modules)} modules, "
        f"entries={report['module_entries']}, owner_added={len(owner_map)})",
        flush=True,
    )


if __name__ == "__main__":
    main()
