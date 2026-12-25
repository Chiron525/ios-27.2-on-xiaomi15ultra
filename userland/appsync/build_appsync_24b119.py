#!/usr/bin/env python3
"""Clean-room builder for Boot 444 AppSync + SensorsBridge + TorchBridge & helper daemons.

Builds and ad-hoc signs (4 KiB pages, arm64e iOS 27.2 / 24B119):
  - appsync/lib/UniXNUAppSync.dylib        (AppSync_24B119.m + SensorsBridge_wave77.m +
                                            TorchBridge_wave73.m + UniXNU Signing.m + BacklightMode.m)
  - appsync/libexec/unixnu-appinst         (from unixnu_appinst.m)
  - appsync/libexec/unixnu-sb-ls-guard     (from sb_ls_guard_24B119.m)
  - appsync/libexec/unixnu-requested-apps  (from install_requested_apps_24B119.m)
  - appsync/helper/UniXNUAppSync.runtime   ("24B119")

Optionally (`--patch-stock <binary>`), injects `LC_LOAD_DYLIB /usr/lib/UniXNUAppSync.dylib`
into locally extracted stock 24B119 IPSW binaries (`installd`, `MobileInstallationHelperService`,
`SpringBoard`, `backboardd`, `cameracaptured`) and ad-hoc re-signs them preserving their
original Apple signing identifier and entitlements (zero Apple binaries committed to Git).

Usage:
  IOS_CLANG=/path/to/clang IOS_LD64=/path/to/ld64 IOS_SDK=/path/to/iPhoneOS.sdk \
  RCODESIGN=/path/to/rcodesign \
  python3 userland/appsync/build_appsync_24b119.py --unixnu /path/to/UniXNU --out out-appsync
"""
import argparse
import os
from pathlib import Path
import plistlib
import struct
import subprocess

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
SENSORS_DIR = REPO_ROOT / "userland/sensors-bridge"
TORCH_DIR = REPO_ROOT / "userland/torch-bridge"
KERNEL_HEADERS = REPO_ROOT / "package/adreno830"
APPSYNC_DYLIB_PATH = "/usr/lib/UniXNUAppSync.dylib"

MH_MAGIC_64 = 0xFEEDFACF
LC_LOAD_DYLIB = 0xC
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xFADE7171


def extract_stock_identity_and_entitlements(macho_path: Path) -> tuple[str, bytes | None]:
    data = macho_path.read_bytes()
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", data, 0)
    if magic != MH_MAGIC_64:
        raise ValueError(f"{macho_path}: not a 64-bit Mach-O")
    pos = 32
    sig_off = sig_size = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == LC_CODE_SIGNATURE:
            sig_off, sig_size = struct.unpack_from("<II", data, pos + 8)
            break
        pos += cmdsize
    if not sig_off:
        raise ValueError(f"{macho_path}: missing LC_CODE_SIGNATURE")
    sb = data[sig_off:sig_off + sig_size]
    sb_magic, _, count = struct.unpack_from(">III", sb, 0)
    if sb_magic != CSMAGIC_EMBEDDED_SIGNATURE:
        raise ValueError(f"{macho_path}: invalid SuperBlob magic")
    ident = None
    ent = None
    for i in range(count):
        _, boff = struct.unpack_from(">II", sb, 12 + i * 8)
        bmagic, blen = struct.unpack_from(">II", sb, boff)
        blob = sb[boff:boff + blen]
        if bmagic == CSMAGIC_CODEDIRECTORY and ident is None:
            ident_off = struct.unpack_from(">I", blob, 20)[0]
            end = blob.index(b"\0", ident_off)
            ident = blob[ident_off:end].decode("utf-8")
        elif bmagic == CSMAGIC_EMBEDDED_ENTITLEMENTS:
            ent = blob[8:]
    if not ident:
        raise ValueError(f"{macho_path}: could not extract signing identifier")
    return ident, ent


def inject_dylib_load_command(data: bytes, dylib_path: str) -> bytes:
    """Append LC_LOAD_DYLIB into Mach-O header padding (before first section)."""
    buf = bytearray(data)
    magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<8I", buf, 0)
    if magic != MH_MAGIC_64:
        raise ValueError("Not a 64-bit Mach-O")
    if dylib_path.encode("utf-8") in buf[32:32 + sizeofcmds]:
        return bytes(buf)
    name_bytes = dylib_path.encode("utf-8") + b"\0"
    cmdsize = (24 + len(name_bytes) + 7) & ~7
    insert_at = 32 + sizeofcmds
    if any(b != 0 for b in buf[insert_at:insert_at + cmdsize]):
        raise ValueError("Insufficient Mach-O header padding for LC_LOAD_DYLIB")
    cmd_blob = struct.pack("<IIIIII", LC_LOAD_DYLIB, cmdsize, 24, 0, 0x00010000, 0x00010000) + name_bytes
    cmd_blob += bytes(cmdsize - len(cmd_blob))
    buf[insert_at:insert_at + cmdsize] = cmd_blob
    struct.pack_into("<II", buf, 16, ncmds + 1, sizeofcmds + cmdsize)
    return bytes(buf)


def sign_with_rcodesign(rcodesign: str, unsigned: Path, signed: Path, identity: str, entitlements: dict | bytes | None) -> None:
    cmd = [rcodesign, "sign", "--digest", "sha256", "--binary-identifier", identity]
    ent_file = None
    if entitlements is not None:
        ent_file = unsigned.with_suffix(".entitlements.plist")
        ent_bytes = entitlements if isinstance(entitlements, bytes) else plistlib.dumps(entitlements)
        ent_file.write_bytes(ent_bytes)
        cmd.extend(["--entitlements-xml-file", str(ent_file)])
    cmd.extend([str(unsigned), str(signed)])
    try:
        subprocess.run(cmd, check=True)
    finally:
        if ent_file is not None:
            ent_file.unlink(missing_ok=True)
    signed.chmod(0o755)


def build_appsync_dylib(args, upstream_appsync: Path, out_root: Path) -> None:
    lib_dir = out_root / "appsync/lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    sources = [
        ("AppSync_24B119.m", HERE / "AppSync_24B119.m", False),
        ("SensorsBridge_wave77.m", SENSORS_DIR / "SensorsBridge_wave77.m", True),
        ("TorchBridge_wave73.m", TORCH_DIR / "TorchBridge_wave73.m", True),
        ("Signing.m", upstream_appsync / "Signing.m", False),
        ("BacklightMode.m", upstream_appsync / "BacklightMode.m", False),
    ]
    objs = []
    for name, src, werror in sources:
        if not src.is_file():
            raise SystemExit(f"ERROR: Missing source file: {src}")
        obj = lib_dir / f"{name}.o"
        cmd = [
            args.clang, "--target=arm64e-apple-ios17.0", "-isysroot", args.sdk,
            "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
            "-I", str(upstream_appsync), "-I", str(KERNEL_HEADERS),
            "-c", str(src), "-o", str(obj),
        ]
        if werror:
            cmd.append("-Werror")
        subprocess.run(cmd, check=True)
        objs.append(obj)

    unsigned = lib_dir / "UniXNUAppSync.dylib.unsigned"
    signed = lib_dir / "UniXNUAppSync.dylib"
    subprocess.run([
        args.ld64, "-dylib", "-arch", "arm64e", "-no_warn_inits",
        "-platform_version", "ios", "17.0", "17.5", "-syslibroot", args.sdk,
        "-install_name", APPSYNC_DYLIB_PATH,
        "-compatibility_version", "3000", "-current_version", "5027.0.69",
        "-reexport_framework", "Foundation", "-framework", "Foundation", "-framework", "CoreFoundation",
        "-lobjc", "-lSystem", *[str(o) for o in objs], "-o", str(unsigned),
    ], check=True)
    sign_with_rcodesign(args.rcodesign, unsigned, signed, "org.unixnu.appsync", None)
    for o in objs:
        o.unlink(missing_ok=True)
    unsigned.unlink(missing_ok=True)
    print(f"PASS: built {signed} ({signed.stat().st_size} B)")


def build_helper_exec(args, src: Path, out_path: Path, identity: str, entitlements: dict) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    obj = out_path.with_suffix(".o")
    unsigned = out_path.with_suffix(".unsigned")
    subprocess.run([
        args.clang, "--target=arm64e-apple-ios17.0", "-isysroot", args.sdk,
        "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
        "-c", str(src), "-o", str(obj),
    ], check=True)
    subprocess.run([
        args.ld64, "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", args.sdk, "-framework", "Foundation", "-framework", "CoreFoundation",
        "-lobjc", "-lSystem", str(obj), "-o", str(unsigned),
    ], check=True)
    sign_with_rcodesign(args.rcodesign, unsigned, out_path, identity, entitlements)
    obj.unlink(missing_ok=True)
    unsigned.unlink(missing_ok=True)
    print(f"PASS: built {out_path} ({out_path.stat().st_size} B)")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--unixnu", type=Path, help="Path to UniXNU checkout (for scripts/appsync/{Signing.m,BacklightMode.m})")
    p.add_argument("--clang", default=os.environ.get("IOS_CLANG", "clang"))
    p.add_argument("--ld64", default=os.environ.get("IOS_LD64", "ld64"))
    p.add_argument("--sdk", default=os.environ.get("IOS_SDK", ""))
    p.add_argument("--rcodesign", default=os.environ.get("RCODESIGN", "rcodesign"))
    p.add_argument("--out", type=Path, required=True)
    p.add_argument(
        "--patch-stock",
        type=Path,
        action="append",
        default=[],
        help="Optional: locally extracted 24B119 stock Mach-O (installd, backboardd, SpringBoard, cameracaptured, MobileInstallationHelperService) to inject UniXNUAppSync.dylib into",
    )
    args = p.parse_args()

    out_root = args.out.resolve()
    out_root.mkdir(parents=True, exist_ok=True)

    if args.unixnu:
        if not args.sdk:
            raise SystemExit("ERROR: Set --sdk or IOS_SDK to an iPhoneOS SDK path")
        upstream_appsync = args.unixnu.resolve() / "scripts/appsync"
        build_appsync_dylib(args, upstream_appsync, out_root)

        libexec = out_root / "appsync/libexec"
        build_helper_exec(
            args, HERE / "unixnu_appinst.m", libexec / "unixnu-appinst", "org.unixnu.appinst",
            {
                "application-identifier": "org.unixnu.appinst",
                "platform-application": True,
                "com.apple.private.security.no-sandbox": True,
                "com.apple.private.mobileinstall.allowedSPI": ["InstallForLaunchServices", "Lookup", "Uninstall"],
                "com.apple.security.exception.mach-lookup.global-name": ["com.apple.mobile.installd"],
            },
        )
        build_helper_exec(
            args, HERE / "sb_ls_guard_24B119.m", libexec / "unixnu-sb-ls-guard", "org.unixnu.sb-ls-guard",
            {
                "application-identifier": "org.unixnu.sb-ls-guard",
                "platform-application": True,
                "com.apple.private.security.no-sandbox": True,
            },
        )
        build_helper_exec(
            args, HERE / "install_requested_apps_24B119.m", libexec / "unixnu-requested-apps", "org.unixnu.requested-apps",
            {
                "application-identifier": "org.unixnu.requested-apps",
                "platform-application": True,
                "com.apple.private.security.no-sandbox": True,
                "com.apple.private.mobileinstall.allowedSPI": ["InstallForLaunchServices", "Lookup", "Uninstall"],
                "com.apple.security.exception.mach-lookup.global-name": ["com.apple.mobile.installd"],
                "com.apple.backboardd.launchapplications": True,
            },
        )
        helper_dir = out_root / "appsync/helper"
        helper_dir.mkdir(parents=True, exist_ok=True)
        (helper_dir / "UniXNUAppSync.runtime").write_text("24B119\n", encoding="ascii", newline="\n")

    if args.patch_stock:
        patched_dir = out_root / "patched-stock"
        patched_dir.mkdir(parents=True, exist_ok=True)
        for stock in args.patch_stock:
            ident, ent = extract_stock_identity_and_entitlements(stock)
            unsigned = patched_dir / f"{stock.name}.unsigned"
            signed = patched_dir / stock.name
            unsigned.write_bytes(inject_dylib_load_command(stock.read_bytes(), APPSYNC_DYLIB_PATH))
            sign_with_rcodesign(args.rcodesign, unsigned, signed, ident, ent)
            unsigned.unlink(missing_ok=True)
            print(f"PASS: injected {APPSYNC_DYLIB_PATH} into {stock.name} (id={ident})")


if __name__ == "__main__":
    main()
