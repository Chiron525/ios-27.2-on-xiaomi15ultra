#!/usr/bin/env python3
"""Clean-room builder for Boot 444 Wave 86/87 userland scheduler daemon & control CLI.

Compiles and ad-hoc signs (4 KiB pages, platform entitlements) for arm64e iOS 27.2 (24B119):
  - appsync/libexec/xuanyuan-schedd
  - appsync/libexec/xy-schedctl
and copies `xuanyuan-android-sched-policy.json` into the output directory.

Usage:
  IOS_CLANG=/path/to/clang IOS_LD64=/path/to/ld64 IOS_SDK=/path/to/iPhoneOS.sdk \
  RCODESIGN=/path/to/rcodesign \
  python3 userland/schedd/build_schedd_24b119.py --out out-schedd
"""
import argparse
import os
from pathlib import Path
import plistlib
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
SCHEDD_IDENTITY = "org.unixnu.xuanyuan-schedd"
SCHEDCTL_IDENTITY = "org.unixnu.xy-schedctl"


def build_and_sign(
    clang: str,
    ld64: str,
    sdk: str,
    rcodesign: str,
    source: Path,
    out_dir: Path,
    bin_name: str,
    identity: str,
    extra_entitlements: dict,
) -> Path:
    obj = out_dir / f"{bin_name}.o"
    unsigned = out_dir / f"{bin_name}.unsigned"
    signed = out_dir / bin_name
    ent_path = out_dir / f"{bin_name}.entitlements.plist"

    subprocess.run([
        clang, "--target=arm64e-apple-ios17.0", "-isysroot", sdk,
        "-I", str(HERE), "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
        "-c", str(source), "-o", str(obj),
    ], check=True)
    subprocess.run([
        ld64, "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", sdk, "-framework", "Foundation", "-framework", "CoreFoundation",
        "-lobjc", "-lSystem", str(obj), "-o", str(unsigned),
    ], check=True)

    entitlements = {
        "application-identifier": identity,
        "platform-application": True,
        "com.apple.private.security.no-sandbox": True,
        "com.apple.private.security.container-required": False,
        **extra_entitlements,
    }
    ent_path.write_bytes(plistlib.dumps(entitlements))
    subprocess.run([
        rcodesign, "sign", "--digest", "sha256", "--binary-identifier", identity,
        "--entitlements-xml-file", str(ent_path), str(unsigned), str(signed),
    ], check=True)
    obj.unlink(missing_ok=True)
    unsigned.unlink(missing_ok=True)
    ent_path.unlink(missing_ok=True)
    print(f"BUILT {signed} ({signed.stat().st_size} B)")
    return signed


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--clang", default=os.environ.get("IOS_CLANG", "clang"))
    p.add_argument("--ld64", default=os.environ.get("IOS_LD64", "ld64"))
    p.add_argument("--sdk", default=os.environ.get("IOS_SDK", ""))
    p.add_argument("--rcodesign", default=os.environ.get("RCODESIGN", "rcodesign"))
    p.add_argument("--out", type=Path, required=True)
    args = p.parse_args()
    if not args.sdk:
        raise SystemExit("ERROR: Set --sdk or IOS_SDK to an iPhoneOS SDK path")

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    build_and_sign(
        args.clang, args.ld64, args.sdk, args.rcodesign,
        HERE / "xuanyuan_schedd.m", out_dir, "xuanyuan-schedd", SCHEDD_IDENTITY,
        {"com.apple.private.memorystatus": True},
    )
    build_and_sign(
        args.clang, args.ld64, args.sdk, args.rcodesign,
        HERE / "xy_schedctl.m", out_dir, "xy-schedctl", SCHEDCTL_IDENTITY,
        {},
    )
    shutil.copyfile(HERE / "xuanyuan-android-sched-policy.json", out_dir / "xuanyuan-android-sched-policy.json")
    print("PASS: staged xuanyuan-schedd, xy-schedctl, and xuanyuan-android-sched-policy.json")


if __name__ == "__main__":
    main()
