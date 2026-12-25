#!/usr/bin/env python3
"""Clean-room builder for Boot 444 XuanyuanAudio.driver (CoreAudio HAL) & BasebandVoice disable stub.

Outputs under `--out`:
  - audio/XuanyuanAudio.driver/XuanyuanAudio  (arm64e Mach-O bundle, ad-hoc signed)
  - audio/XuanyuanAudio.driver/Info.plist
  - audio/BasebandVoice.driver/Info.plist     (org.unixnu.disabled.BasebandVoice stub)

Usage:
  IOS_CLANG=/path/to/clang IOS_LD64=/path/to/ld64 IOS_SDK=/path/to/iPhoneOS.sdk \
  RCODESIGN=/path/to/rcodesign \
  python3 userland/audio-hal/build_audio_hal_24b119.py --out out-audio-hal
"""
import argparse
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
AUDIO_HAL_ID = "org.unixnu.xuanyuan.audio"

XUANYUAN_AUDIO_INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleDevelopmentRegion</key>
\t<string>en</string>
\t<key>CFBundleExecutable</key>
\t<string>XuanyuanAudio</string>
\t<key>CFBundleIdentifier</key>
\t<string>org.unixnu.xuanyuan.audio</string>
\t<key>CFBundleInfoDictionaryVersion</key>
\t<string>6.0</string>
\t<key>CFBundleName</key>
\t<string>XuanyuanAudio</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
\t<key>CFBundleShortVersionString</key>
\t<string>1.0</string>
\t<key>CFBundleSupportedPlatforms</key>
\t<array>
\t\t<string>iPhoneOS</string>
\t</array>
\t<key>CFBundleVersion</key>
\t<string>1</string>
\t<key>CFPlugInFactories</key>
\t<dict>
\t\t<key>7A1C8B2E-5D4F-4E3A-9B6C-0F2D8E4A1B37</key>
\t\t<string>XuanyuanAudio_Create</string>
\t</dict>
\t<key>CFPlugInTypes</key>
\t<dict>
\t\t<key>443ABAB8-E7B3-491A-B985-BEB9187030DB</key>
\t\t<array>
\t\t\t<string>7A1C8B2E-5D4F-4E3A-9B6C-0F2D8E4A1B37</string>
\t\t</array>
\t</dict>
\t<key>MinimumOSVersion</key>
\t<string>17.0</string>
</dict>
</plist>
"""

BASEBAND_VOICE_DISABLE_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleIdentifier</key>
\t<string>org.unixnu.disabled.BasebandVoice</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
</dict>
</plist>
"""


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

    out = args.out.resolve()
    drv = out / "audio/XuanyuanAudio.driver"
    bbv = out / "audio/BasebandVoice.driver"
    drv.mkdir(parents=True, exist_ok=True)
    bbv.mkdir(parents=True, exist_ok=True)

    obj = drv / "XuanyuanAudio.o"
    unsigned = drv / "XuanyuanAudio.unsigned"
    signed = drv / "XuanyuanAudio"

    subprocess.run([
        args.clang, "--target=arm64e-apple-ios17.0", "-isysroot", args.sdk,
        "-I", str(HERE), "-O2", "-Wall", "-Wextra", "-Werror", "-fvisibility=hidden",
        "-c", str(HERE / "XuanyuanAudioPlugIn.c"), "-o", str(obj),
    ], check=True)
    subprocess.run([
        args.ld64, "-bundle", "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", args.sdk, "-framework", "CoreFoundation", "-framework", "IOKit", "-lSystem",
        "-exported_symbol", "_XuanyuanAudio_Create", str(obj), "-o", str(unsigned),
    ], check=True)
    subprocess.run([
        args.rcodesign, "sign", "--digest", "sha256", "--binary-identifier", AUDIO_HAL_ID,
        str(unsigned), str(signed),
    ], check=True)
    signed.chmod(0o755)
    obj.unlink(missing_ok=True)
    unsigned.unlink(missing_ok=True)

    (drv / "Info.plist").write_text(XUANYUAN_AUDIO_INFO_PLIST, encoding="utf-8", newline="\n")
    (bbv / "Info.plist").write_text(BASEBAND_VOICE_DISABLE_PLIST, encoding="utf-8", newline="\n")
    print(f"PASS: built {signed} ({signed.stat().st_size} B) + Info.plist + BasebandVoice disable stub")


if __name__ == "__main__":
    main()
