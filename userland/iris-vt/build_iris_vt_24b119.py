#!/usr/bin/env python3
"""Clean-room builder for Boot 444 Iris VideoToolbox plugin (`video-decoders/H8.videodecoder`).

Pair with user-extracted stock SM8750 Iris firmware `firmware/iris/vpu35_4v.mbn`
(see `proprietary-files.txt`).

Usage:
  IOS_CLANG=/path/to/clang IOS_LD64=/path/to/ld64 IOS_SDK=/path/to/iPhoneOS.sdk \
  RCODESIGN=/path/to/rcodesign \
  python3 userland/iris-vt/build_iris_vt_24b119.py --out out-iris-vt
"""
import argparse
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
IRIS_HEADERS = REPO_ROOT / "package/adreno830"
IRIS_PLUGIN_ID = "org.unixnu.xuanyuan.iris.h8"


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

    out_dir = args.out.resolve() / "video-decoders"
    out_dir.mkdir(parents=True, exist_ok=True)
    obj = out_dir / "XuanyuanIrisVTPlugin.o"
    unsigned = out_dir / "H8.unsigned"
    signed = out_dir / "H8.videodecoder"

    subprocess.run([
        args.clang, "--target=arm64e-apple-ios17.0", "-isysroot", args.sdk,
        "-O2", "-fvisibility=hidden", "-Wall", "-Wextra", "-Werror",
        "-I", str(IRIS_HEADERS), "-c", str(HERE / "XuanyuanIrisVTPlugin.c"), "-o", str(obj),
    ], check=True)
    subprocess.run([
        args.ld64, "-dylib", "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-fatal_warnings", "-syslibroot", args.sdk,
        "-install_name", "/System/Library/VideoDecoders/H8.videodecoder",
        "-exported_symbol", "_H8Register",
        "-framework", "CoreFoundation", "-framework", "CoreMedia", "-framework", "CoreVideo",
        "-framework", "VideoToolbox", "-framework", "IOKit", "-lSystem",
        str(obj), "-o", str(unsigned),
    ], check=True)
    subprocess.run([
        args.rcodesign, "sign", "--digest", "sha256", "--binary-identifier", IRIS_PLUGIN_ID,
        str(unsigned), str(signed),
    ], check=True)
    signed.chmod(0o755)
    obj.unlink(missing_ok=True)
    unsigned.unlink(missing_ok=True)
    print(f"PASS: built {signed} ({signed.stat().st_size} B)")


if __name__ == "__main__":
    main()
