#!/usr/bin/env python3
"""Clean-room builder for Boot 444 dual/tri-band GNSS daemon (`appsync/libexec/xuanyuan-gnssd`).

Usage:
  IOS_CLANG=/path/to/clang IOS_LD64=/path/to/ld64 IOS_SDK=/path/to/iPhoneOS.sdk \
  RCODESIGN=/path/to/rcodesign \
  python3 userland/gnssd/build_gnssd_24b119.py --out out-gnssd
"""
import argparse
import os
from pathlib import Path
import plistlib
import subprocess

HERE = Path(__file__).resolve().parent
GNSSD_ID = "org.unixnu.xuanyuan-gnssd"


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--clang", default=os.environ.get("IOS_CLANG", "clang"))
    p.add_argument("--ld64", default=os.environ.get("IOS_LD64", "ld64"))
    p.add_argument("--sdk", default=os.environ.get("IOS_SDK", ""))
    p.add_argument("--rcodesign", default=os.environ.get("RCODESIGN", "rcodesign"))
    p.add_argument("--src", type=Path, default=HERE / "xuanyuan_gnssd_wave83b.m")
    p.add_argument("--out", type=Path, required=True)
    args = p.parse_args()
    if not args.sdk:
        raise SystemExit("ERROR: Set --sdk or IOS_SDK to an iPhoneOS SDK path")

    out_dir = args.out.resolve() / "appsync/libexec"
    out_dir.mkdir(parents=True, exist_ok=True)
    obj = out_dir / "xuanyuan-gnssd.o"
    unsigned = out_dir / "xuanyuan-gnssd.unsigned"
    signed = out_dir / "xuanyuan-gnssd"
    ent_path = out_dir / "xuanyuan-gnssd.entitlements.plist"

    subprocess.run([
        args.clang, "--target=arm64e-apple-ios17.0", "-isysroot", args.sdk,
        "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
        "-c", str(args.src), "-o", str(obj),
    ], check=True)
    subprocess.run([
        args.ld64, "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5", "-fatal_warnings",
        "-syslibroot", args.sdk, "-framework", "Foundation", "-framework", "CoreFoundation",
        "-lobjc", "-lSystem", str(obj), "-o", str(unsigned),
    ], check=True)

    entitlements = {
        "application-identifier": GNSSD_ID,
        "com.apple.locationd.simulation": True,
        "com.apple.locationd.preauthorized": True,
        "com.apple.private.security.no-sandbox": True,
        "platform-application": True,
    }
    ent_path.write_bytes(plistlib.dumps(entitlements))
    subprocess.run([
        args.rcodesign, "sign", "--digest", "sha256", "--binary-identifier", GNSSD_ID,
        "--entitlements-xml-file", str(ent_path), str(unsigned), str(signed),
    ], check=True)
    signed.chmod(0o755)
    for tmp in (obj, unsigned, ent_path):
        tmp.unlink(missing_ok=True)
    print(f"PASS: built {signed} ({signed.stat().st_size} B)")


if __name__ == "__main__":
    main()
