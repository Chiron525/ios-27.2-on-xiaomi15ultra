#!/usr/bin/env python3
"""Rebuild UniXNUAppSync.dylib (from AppSync_24B119.m) + unixnu-autotest (from autotest_boot389.m),
sign both, and pack cleanly into 24B119 gpuaddon, launchd.plist, and trustcache."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

BASE = Path("/root/work/xuanyuan-24B119")
UNIXNU_CORE = BASE / "UniXNU-upstream"
SHADER_CACHE_DIR = BASE / "shader-cache-boot124"
BOOT_RELEASE = BASE / "boot389-isolated/release"
STAGE = Path(os.environ.get("XY_WAVE74_STAGE", BOOT_RELEASE / "stage-24B119-boot389"))
APPSYNC_STAGE = Path(os.environ.get("XY_WAVE74_APPSYNC_STAGE", BOOT_RELEASE / "appsync-24B119-boot389"))
SIGNATURE_SEED = BASE / "appsync-24B119-unified/runtime-signatures-24B119.json"
SENSOR_HEADERS = BASE / "audio-24B119-wave73-src"
IRIS_HEADERS = BASE / "iris-24B119-src"
IRIS_ASSETS = BASE / "iris-assets-24B119"
IRIS_PLUGIN_ROW = "video-decoders/H8.videodecoder"
IRIS_FIRMWARE_ROW = "firmware/iris/vpu35_4v.mbn"
IRIS_PLUGIN_ID = "org.unixnu.xuanyuan.iris.h8"
BACKBOARDD_REL = "libexec/backboardd"
CAMERACAPTURED_REL = "libexec/cameracaptured"
GNSSD_REL = "libexec/xuanyuan-gnssd"
GNSSD_ID = "org.unixnu.xuanyuan-gnssd"
APPSYNC_DYLIB = "/usr/lib/UniXNUAppSync.dylib"
METAL_BUNDLE_SRC = BASE / "adreno-metal-24B119/addons/NativeAdrenoMetal.bundle"
METAL_BUNDLE_UPSTREAM = UNIXNU_CORE / "build/NativeAdrenoMetal.bundle"
METAL_BUNDLE_FILES = ("NativeAdrenoMetal", "libvulkan_freedreno.dylib", "Info.plist", "gpu-build.json")
UPSTREAM_APPSYNC = UNIXNU_CORE / "scripts/appsync"
TOOLS = Path("/root/work/xuanyuan-v38-irq-v44/metal-userspace")
SDK = TOOLS / "sdk-source/iPhoneOS17.5.sdk"
RCODESIGN = TOOLS / "rcodesign-0.29.0/rcodesign"
CLANG = BASE / "clang-ptrauth/build/bin/clang"
LD64 = Path("/root/work/xuanyuan-24A446/tmp/cctools-tapi-work/ld64/src/ld/ld")
BH547 = Path("/mnt/d/unixnu/.build/host-inputs/work-bh547")
WORK_24B119 = Path("/mnt/d/unixnu/work-24B119")

JOB_LABEL = "org.unixnu.autotest"
IDENTITY = "org.unixnu.autotest"
PRIME_LIST_PATHS = ["/System/Library/Frameworks/QuartzCore.framework/default.metallib"]
BT_BUILD = Path(os.environ.get("XY_BT_OUT", BASE / "bt-24B119-unified"))
BT_FIRMWARE = BASE / "bt-assets-24B119/firmware"
BT_SIGNED_FILES = ("bluetoothd", "BlueTool", "QcaBTType0.dylib")
BT_ADDON_PREFIXES = ("firmware/bluetooth/", "bluetooth-runtime/", "bluetooth-bin/", "bluetooth-lib/")
BLUE_TOOL_PLIST = "com.apple.BlueTool.plist"
BLUE_TOOL_JOB = f"/System/Library/LaunchDaemons/{BLUE_TOOL_PLIST}"
BLUE_TOOL_ROW = f"daemons/{BLUE_TOOL_PLIST}"
BLUE_TOOL_OVERRIDES = {"UserName": "root", "EnableTransactions": True, "EnablePressuredExit": False}
BB_BUILD = Path(os.environ.get("XY_BB_BUILD_DIR", str(BASE / "bb-24B119-unified")))
BB_SIGNED_FILES = ("CommCenter", "abm-helper", "libXuanyuanBaseband.dylib")
AUDIO_HAL_ROOT = BASE / "audio-24B119-hal"
AUDIO_HAL_ROW = "audio/XuanyuanAudio.driver/XuanyuanAudio"
AUDIO_HAL_IDENTIFIER = "org.unixnu.xuanyuan.audio"
BB_ADDON_PREFIXES = ("baseband-runtime/", "baseband-bin/", "baseband-lib/", "baseband-abm/", "baseband-xpc/")


def verified_asset(path: Path, expected: dict) -> bytes:
    data = path.read_bytes()
    if not data or len(data) != expected["bytes"] or hashlib.sha256(data).hexdigest() != expected["sha256"]:
        raise ValueError(f"Asset does not match its manifest: {path}")
    return data


def load_bluetooth_assets(verify_signature) -> tuple[dict, dict]:
    report = json.loads((BT_BUILD / "bt-build-report.json").read_bytes())
    waves = ("61a", "69") if "XY_BT_OUT" in os.environ else ("61a",)
    devices = [{"board": "xuanyuan", "product": "iPhone19,7", "wave": wave} for wave in waves]
    if report["build"] != "24B119" or report["device"] not in devices:
        raise ValueError("Bluetooth build report is for the wrong target")

    manifest_path = BT_FIRMWARE / "manifest.json"
    manifest = manifest_path.read_bytes()
    if hashlib.sha256(manifest).hexdigest() != report["firmware"]["manifest_sha256"]:
        raise ValueError(f"Bluetooth firmware manifest does not match the build report: {manifest_path}")
    firmware = {}
    for entry in json.loads(manifest)["files"]:
        name = entry["name"]
        if name in firmware or not re.fullmatch(r"gngbtfw20\.mbn|gngbtnv20\.(bin|b[0-9a-f]{2})", name):
            raise ValueError(f"Unexpected Bluetooth firmware entry: {name}")
        firmware[name] = {"bytes": entry["bytes"], "sha256": entry["sha256"]}
    if (len(firmware) != 27 or not {"gngbtfw20.mbn", "gngbtnv20.bin"} <= firmware.keys()
            or firmware != report["firmware"]["files"]):
        raise ValueError("Expected the 27 Ganges 2.0 firmware files listed in the build report")

    rows = {}
    for name, entry in firmware.items():
        data = verified_asset(BT_FIRMWARE / name, entry)
        rows[f"firmware/bluetooth/{name}"] = (0o644, len(data), zlib.compress(data, 6))

    runtime = report["runtime"]
    signatures = {}
    for name in BT_SIGNED_FILES:
        path = BT_BUILD / name
        signature = verify_signature(path, {}) | {"bytes": path.stat().st_size}
        if signature != runtime["signatures"][name]:
            raise ValueError(f"Bluetooth signature does not match the build report: {path}")
        signatures[f"bluetooth/{name}"] = signature

    for name, destination, mode, expected in (
        ("bluetoothd.delta", "bluetooth-runtime/bluetoothd.delta", 0o644, runtime["delta"]),
        ("BlueTool", "bluetooth-bin/BlueTool", 0o755, signatures["bluetooth/BlueTool"]),
        ("QcaBluetooth.runtime", "bluetooth-bin/QcaBluetooth.runtime", 0o644, runtime["marker"]),
        ("QcaBTType0.dylib", "bluetooth-lib/QcaBTType0.dylib", 0o755, signatures["bluetooth/QcaBTType0.dylib"]),
    ):
        data = verified_asset(BT_BUILD / name, expected)
        if name == "QcaBluetooth.runtime" and json.loads(data) != runtime["signatures"]:
            raise ValueError("Bluetooth runtime marker does not match the verified signatures")
        rows[destination] = (mode, len(data), zlib.compress(data, 6))
    return rows, signatures


def stage_bluetooth(rows: dict, launch_daemons: dict, bluetooth_rows: dict | None) -> None:
    previous_rows = [name for name in rows if name.startswith(BT_ADDON_PREFIXES)]
    for name in previous_rows:
        del rows[name]
    if bluetooth_rows is None:
        if previous_rows:
            stock_cache = plistlib.loads((STAGE / "launchd.24B119.stock.plist").read_bytes())
            stock_job = stock_cache["LaunchDaemons"][BLUE_TOOL_JOB]
            job = launch_daemons[BLUE_TOOL_JOB]
            for key in BLUE_TOOL_OVERRIDES:
                if key in stock_job:
                    job[key] = stock_job[key]
                else:
                    job.pop(key, None)
            rows.pop(BLUE_TOOL_ROW, None)
        return

    job = launch_daemons[BLUE_TOOL_JOB]
    if (job.get("Label"), job.get("ProgramArguments"), job.get("MachServices")) != (
        "com.apple.BlueTool", ["/usr/sbin/BlueTool", "-R"], {"com.apple.BlueTool": True},
    ):
        raise ValueError("Unexpected 24B119 BlueTool launchd job")
    job.update(BLUE_TOOL_OVERRIDES)
    job_data = plistlib.dumps(job)
    rows.update(bluetooth_rows)
    rows[BLUE_TOOL_ROW] = (0o644, len(job_data), zlib.compress(job_data, 6))
    print("Staged 27 Ganges 2.0 firmware files, Bluetooth runtime and BlueTool launchd job")


def load_baseband_assets(verify_signature) -> tuple[dict, dict]:
    report = json.loads((BB_BUILD / "bb-build-report.json").read_bytes())
    device = report.get("device", {})
    wave = str(device.get("wave", ""))
    wave_override = wave in {"72", "74"} and bool(os.environ.get("XY_BB_BUILD_DIR"))
    if (report.get("build") != "24B119"
            or device.get("board") != "xuanyuan"
            or device.get("product") != "iPhone19,7"
            or not (wave_override or re.fullmatch(r"6[23][ab](?:\.\d+)?", wave))):
        raise ValueError("Baseband build report is for the wrong target")
    runtime = report["runtime"]
    signatures = {}
    for name in BB_SIGNED_FILES:
        path = BB_BUILD / name
        signature = verify_signature(path, {}) | {"bytes": path.stat().st_size}
        if signature != runtime["signatures"][name]:
            raise ValueError(f"Baseband signature does not match the build report: {path}")
        signatures[f"baseband/{name}"] = signature

    rows = {}
    for name, destination, mode, expected in (
        ("CommCenter.delta", "baseband-runtime/CommCenter.delta", 0o644, runtime["delta"]),
        ("QcomBaseband.runtime", "baseband-bin/QcomBaseband.runtime", 0o644, runtime["marker"]),
        ("abm-helper", "baseband-abm/abm-helper", 0o755, signatures["baseband/abm-helper"]),
        ("libXuanyuanBaseband.dylib", "baseband-lib/libXuanyuanBaseband.dylib", 0o755,
         signatures["baseband/libXuanyuanBaseband.dylib"]),
    ):
        data = verified_asset(BB_BUILD / name, expected)
        if name == "QcomBaseband.runtime" and json.loads(data) != runtime["signatures"]:
            raise ValueError("Baseband runtime marker does not match the verified signatures")
        rows[destination] = (mode, len(data), zlib.compress(data, 6))
    return rows, signatures


def configure_baseband_voice_environment(launch_daemons: dict) -> None:
    for label in ("com.apple.CommCenter", "com.apple.avconferenced"):
        job = launch_daemons[f"/System/Library/LaunchDaemons/{label}.plist"]
        env = job.setdefault("EnvironmentVariables", {})
        flags = env.get("FEATUREFLAGS_DISABLED", "").split(":")
        flags.append("ipTelephony/PSVoiceOnApUseSkywalk")
        env["FEATUREFLAGS_DISABLED"] = ":".join(dict.fromkeys(filter(None, flags)))
        print(f"Updated {label} EnvironmentVariables: {env}")


def stage_baseband(rows: dict, baseband_rows: dict | None) -> None:
    for name in [name for name in rows if name.startswith(BB_ADDON_PREFIXES)]:
        del rows[name]

    voice_plist_row = "audio/BasebandVoice.driver/Info.plist"
    if baseband_rows is not None:
        rows.update(baseband_rows)
        voice_plist = plistlib.dumps({
            "CFBundleIdentifier": "org.unixnu.disabled.BasebandVoice",
            "CFBundlePackageType": "BNDL",
        }, fmt=plistlib.FMT_XML)
        rows[voice_plist_row] = (0o644, len(voice_plist), zlib.compress(voice_plist, 6))
        print("Staged CommCenter delta, signed abm-helper, baseband runtime, and BasebandVoice HAL overlay")
    else:
        rows.pop(voice_plist_row, None)


def build_m2vpack(cache_dir: Path) -> tuple[bytes, int, int]:
    prime_status_files = {
        "prime.log", "prime-current", "prime-fn2", "prime-refused2",
        "prime-done", "prime-bad", "prime-resume",
    }
    entries = []
    for path in sorted(cache_dir.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(cache_dir).as_posix()
        if rel.startswith(".") or ".import." in rel or rel.endswith(".tmp") or rel in prime_status_files:
            continue

        rel_bytes = rel.encode("utf-8")
        if not rel_bytes or len(rel_bytes) > 1024 or rel.startswith("/") or ".." in rel or "\0" in rel:
            raise ValueError(f"Invalid shader cache path: {rel!r}")
        mode = (path.stat().st_mode & 0o777) or 0o600
        entries.append((rel_bytes, mode, path.read_bytes()))

    root_bytes = b"/var/mobile/Library/Caches/com.apple.backboardd/m2v"
    raw_parts = [b"M2VCACH1", struct.pack("<I", len(root_bytes)), root_bytes, struct.pack("<I", len(entries))]
    for rel_bytes, mode, data in entries:
        raw_parts.extend((struct.pack("<IIIIQ", len(rel_bytes), mode, 501, 501, len(data)), rel_bytes, data))
    raw_stream = b"".join(raw_parts)

    comp = zlib.compress(raw_stream, 9)
    pack = b"SHEXP001" + struct.pack("<II", len(raw_stream), len(comp)) + comp
    assert pack[:8] == b"SHEXP001"
    rlen, zlen = struct.unpack("<II", pack[8:16])
    assert zlen == len(pack) - 16
    assert len(zlib.decompress(pack[16:])) == rlen
    return pack, len(entries), len(raw_stream)


def restore_supplicant_defaults(job):
    default_args = {"-d": "-q", "-t": "-s"}
    job["ProgramArguments"] = [default_args.get(arg, arg) for arg in job["ProgramArguments"]]
    job.pop("StandardOutPath", None)
    job.pop("StandardErrorPath", None)


def use_upstream_metal_bundle() -> bool:
    return os.environ.get("XY_USE_UPSTREAM_METAL", "1") != "0" and all(
        (METAL_BUNDLE_UPSTREAM / name).is_file()
        for name in METAL_BUNDLE_FILES
    )


def patch_legacy_metal_binaries(metal_executable: Path, turnip: Path) -> None:
    metal_data = metal_executable.read_bytes()
    expected_words = {
        0x8118: 0x5294C097,
        0x811C: 0x72AD38F7,
        0x81AC: 0x9107DD01,
        0x81F8: 0xD149EAC8,
        0x81FC: 0xD1327100,
        0x8210: 0x14000017,
        0x9DEC: 0x52800269,
        0x9DF0: 0x72A28009,
        0x9E4C: 0x52800268,
        0x9E50: 0x72A28008,
    }
    for offset, word in expected_words.items():
        expected_bytes = word.to_bytes(4, "little")
        actual_bytes = metal_data[offset:offset + 4]
        if actual_bytes != expected_bytes:
            raise RuntimeError(
                f"Unexpected bytes in {metal_executable} at {offset:#x}: "
                f"expected {expected_bytes.hex()}, found {actual_bytes.hex() or '<EOF>'}"
            )

    metal_data = bytearray(metal_data)
    metal_patches = (
        # Return 16 at the original entry and clamp the original result at the second entry.
        (
            0x60158,
            struct.pack(
                "<18I",
                0xD503237F, 0xA9BE4FF4, 0xA9017BFD, 0x910043FD, 0xAA0003F3, 0xF000A9E0,
                0x91290800, 0x944F3A8D, 0xAA0003E1, 0xAA1303E0, 0x52800E62, 0xA9417BFD,
                0xA8C24FF4, 0xD50323FF, 0xCA1E07D0, 0xB6F00050, 0xD4388E20, 0x144F3973,
            ),
            struct.pack(
                "<18I",
                0x52800200, 0xD65F03C0, 0xA9BF7BFD, 0x944A99B5, 0xF101001F, 0x52800808,
                0x9A889000, 0xF100401F, 0x52800208, 0x9A882000, 0xA8C17BFD, 0xD65F03C0,
                0xD503201F, 0xD503201F, 0xD503201F, 0xD503201F, 0xD503201F, 0xD503201F,
            ),
        ),
        # Redirect both callers to the clamp at 0x60160.
        (0x13067B8, struct.pack("<I", 0x94000020), struct.pack("<I", 0x97B5666A)),
        (0x1318020, struct.pack("<I", 0x97FFBA06), struct.pack("<I", 0x97B52050)),
        # Route indices 4 (iosurfaceTextureAlignmentBytes) and 5
        # (iosurfaceReadOnlyTextureAlignmentBytes) from max linear alignment
        # at 0x13182DC to storing their existing value 16 at 0x13180C0.
        (0x14F0B16, bytes.fromhex("87008700"), bytes(4)),
    )
    for offset, expected, replacement in metal_patches:
        actual = metal_data[offset:offset + len(expected)]
        if actual != expected:
            raise RuntimeError(
                f"Unexpected bytes in {metal_executable} at {offset:#x}: "
                f"expected {expected.hex()}, found {actual.hex() or '<EOF>'}"
            )
        metal_data[offset:offset + len(expected)] = replacement

    data = bytearray(turnip.read_bytes())
    offset = 0x9EFB0
    expected = bytes.fromhex("080080d2693e4ef91f0109eb0a31899a3f0100f100018a9a")
    original = data[offset:offset + len(expected)]
    if original != expected:
        raise RuntimeError(
            f"Unexpected bytes in {turnip} at {offset:#x}: "
            f"expected {expected.hex()}, found {original.hex()}"
        )
    # Use a 1 GiB fallback before the existing device VA clamp.
    data[offset:offset + 4] = bytes.fromhex("0800a852")
    metal_executable.write_bytes(metal_data)
    metal_executable.chmod(0o755)
    print("Patched NativeAdrenoMetal with PR #74 e0d8c3c and PR #77 35f60e8")
    turnip.write_bytes(data)
    turnip.chmod(0o755)


def build_patched_metal_bundle(stage_dir: Path, p2e: dict) -> tuple[Path, dict, dict]:
    override = os.environ.get("XY_METAL_BUNDLE_DIR")
    if override:
        source = Path(override)
        missing = [name for name in METAL_BUNDLE_FILES if not (source / name).is_file()]
        if missing:
            raise SystemExit(f"XY_METAL_BUNDLE_DIR={source}: missing files {', '.join(missing)}")
        use_upstream = True
    else:
        use_upstream = use_upstream_metal_bundle()
        source = METAL_BUNDLE_UPSTREAM if use_upstream else METAL_BUNDLE_SRC

    bundle = stage_dir / "NativeAdrenoMetal.bundle"
    if bundle.exists():
        shutil.rmtree(bundle)
    shutil.copytree(source, bundle)

    metal_executable = bundle / "NativeAdrenoMetal"
    turnip = bundle / "libvulkan_freedreno.dylib"
    if use_upstream:
        metal_executable.chmod(0o755)
        turnip.chmod(0o755)
        print(f"Using {'override' if override else 'upstream'} Metal bundle from {source}")
        try:
            build_info = json.loads((bundle / "gpu-build.json").read_bytes())
            if not isinstance(build_info, dict):
                raise ValueError("expected a JSON object")
        except (OSError, ValueError) as exc:
            print(f"Warning: could not read upstream gpu-build.json: {exc}")
        else:
            print(
                f"Upstream Metal build component={build_info.get('component', '<missing>')}, "
                f"cache_build={build_info.get('cache_build', '<missing>')}"
            )
    else:
        patch_legacy_metal_binaries(metal_executable, turnip)

    shutil.rmtree(bundle / "_CodeSignature", ignore_errors=True)
    subprocess.run([
        str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", "libvulkan_freedreno",
        str(turnip),
    ], check=True)
    subprocess.run([str(RCODESIGN), "sign", "--digest", "sha256", str(bundle)], check=True)

    turnip_sig = p2e["verify_sig_24b119"](turnip, {})
    seals = {
        1: (bundle / "Info.plist").read_bytes(),
        3: (bundle / "_CodeSignature/CodeResources").read_bytes(),
    }
    metal_sig = p2e["verify_sig_24b119"](metal_executable, seals)
    turnip_action = "Signed" if use_upstream else "Patched & signed"
    print(f"{turnip_action} libvulkan_freedreno.dylib: cdhash={turnip_sig['cdhash']}")
    print(f"Signed NativeAdrenoMetal: cdhash={metal_sig['cdhash']}")
    return bundle, turnip_sig, metal_sig


def build_audio_hal() -> tuple[bytes, dict]:
    src_override = os.environ.get("XY_AUDIO_HAL_SRC")
    if src_override is None:
        src = AUDIO_HAL_ROOT / "src-v64s/XuanyuanAudioPlugIn.c"
        destination = AUDIO_HAL_ROOT / "wave65"
    else:
        src = Path(src_override)
        if src.suffix != ".c" or not src.is_file():
            raise ValueError(f"XY_AUDIO_HAL_SRC: expected a C source file, got {src_override!r}")
        destination = AUDIO_HAL_ROOT / "wave71"
    destination.mkdir(parents=True, exist_ok=True)
    obj = destination / "XuanyuanAudio.o"
    unsigned = destination / "XuanyuanAudio.unsigned"
    signed = destination / "XuanyuanAudio"
    subprocess.run([
        str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
        "-O2", "-Wall", "-Wextra", "-Werror", "-fvisibility=hidden",
        "-c", str(src), "-o", str(obj),
    ], check=True)
    subprocess.run([
        str(LD64), "-bundle", "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", str(SDK), "-framework", "CoreFoundation", "-framework", "IOKit", "-lSystem",
        "-exported_symbol", "_XuanyuanAudio_Create", str(obj), "-o", str(unsigned),
    ], check=True)
    subprocess.run([
        str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", AUDIO_HAL_IDENTIFIER,
        str(unsigned), str(signed),
    ], check=True)
    signed.chmod(0o755)
    verify = runpy.run_path(str(BH547 / "build-permanent-appsync.py"))["verify"]
    signature = verify(signed, {})
    if signature["identifier"] != AUDIO_HAL_IDENTIFIER:
        raise ValueError(f"Unexpected audio HAL signature identifier: {signature['identifier']}")
    print(f"Built & signed audio HAL: {signed.stat().st_size} B, cdhash={signature['cdhash']}")
    return signed.read_bytes(), signature


def build_gnssd(phase2e) -> tuple[bytes, dict]:
    with tempfile.TemporaryDirectory(prefix="wave78-gnssd-") as directory:
        scratch = Path(directory)
        obj = scratch / "xuanyuan-gnssd.o"
        unsigned = scratch / "xuanyuan-gnssd.unsigned"
        signed = scratch / "xuanyuan-gnssd"
        subprocess.run([
            str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
            "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
            "-c", str(WORK_24B119 / "wave79c-boot388-src/xuanyuan_gnssd_wave79.m"), "-o", str(obj),
        ], check=True)
        subprocess.run([
            str(LD64), "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5", "-fatal_warnings",
            "-syslibroot", str(SDK), "-framework", "Foundation", "-framework", "CoreFoundation",
            "-framework", "CoreLocation", "-lobjc", "-lSystem", str(obj), "-o", str(unsigned),
        ], check=True)
        entitlements = {
            "application-identifier": GNSSD_ID,
            "com.apple.locationd.status": True,
            "com.apple.locationd.effective_bundle": True,
            "com.apple.locationd.prompt_behavior": True,
            "com.apple.locationd.activity": True,
            "com.apple.locationd.authorizeapplications": True,
            "com.apple.locationd.defaults_access": True,
            "com.apple.locationd.preauthorized": True,
            "com.apple.locationd.simulation": True,
            "com.apple.private.security.no-sandbox": True,
            "platform-application": True,
        }
        entitlements_path = scratch / "entitlements.plist"
        entitlements_path.write_bytes(plistlib.dumps(entitlements))
        subprocess.run([
            str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", GNSSD_ID,
            "--entitlements-xml-file", str(entitlements_path), str(unsigned), str(signed),
        ], check=True)
        signature = phase2e["verify_sig_24b119"](signed, {})
        if signature["identifier"] != GNSSD_ID:
            raise ValueError(f"Unexpected GNSS daemon signature identifier: {signature['identifier']}")
        print(f"Built & signed xuanyuan-gnssd: {signed.stat().st_size} B, cdhash={signature['cdhash']}")
        return signed.read_bytes(), signature


def build_stock_appsync_executable(phase2e, relative_path):
    """Inject AppSync into a stock executable and preserve its Apple identity."""
    name = Path(relative_path).name
    with tempfile.TemporaryDirectory(prefix=f"boot264-{name}-") as directory:
        scratch = Path(directory)
        mount = scratch / "os"
        mount.mkdir()
        subprocess.run([str(phase2e["APFS_FUSE"]), "-o", "ro", str(phase2e["OS_DMG"]), str(mount)], check=True)
        stock = scratch / f"{name}.stock"
        try:
            shutil.copyfile(mount / "root/usr" / relative_path, stock)
        finally:
            subprocess.run(["umount", str(mount)], check=True)

        original = stock.read_bytes()
        source_hash = hashlib.sha256(original).hexdigest()
        identity, entitlements, flags, *_ = phase2e["parse_sig_24b119"](stock)[3]
        unsigned = scratch / f"{name}.unsigned"
        unsigned.write_bytes(phase2e["add_dylib_24b119"](original, APPSYNC_DYLIB, source_hash))
        signed = scratch / name
        phase2e["sign_macho"](unsigned, signed, identity, flags=flags, entitlements=entitlements, scratch=scratch)
        signature = phase2e["verify_sig_24b119"](signed, {})
        if signature["identifier"] != identity or phase2e["parse_sig_24b119"](signed)[3][1] != entitlements:
            raise ValueError(f"{name} identity or entitlements changed during signing")
        print(f"Built & signed {name}: id={identity}, cdhash={signature['cdhash']}")
        return signed.read_bytes(), {**signature, "source_sha256": source_hash, "source_flags": hex(flags)}


def stage_cameracaptured_job(launch_daemons: dict) -> None:
    key = "/System/Library/LaunchDaemons/com.apple.cameracaptured.plist"
    service = "com.apple.coremedia.flashlight"
    job = launch_daemons[key]
    services = job["MachServices"]
    if "#IfFeatureFlagEnabled" in services:
        # The stock condition gates the entire dictionary. Enable only the
        # flashlight endpoint for the PMIC-only camera service.
        services = services["#Then"]
        if not services.get(service):
            raise ValueError("Missing stock cameracaptured flashlight Mach service")
        job["MachServices"] = {service: services[service]}
    elif not services.get(service):
        raise ValueError("Missing cameracaptured flashlight Mach service")
    job.pop("Disabled", None)
    job.pop("KeepAlive", None)
    job["RunAtLoad"] = False


def build_iris_assets(verify_signature) -> tuple[dict, dict]:
    firmware = verified_asset(IRIS_ASSETS / "vpu35_4v.mbn", {
        "bytes": 2409160,
        "sha256": "007e5ede597a7eaf6da99bb7c8f0e0250a63815b4e89fb9066558362dae942ac",
    })
    with tempfile.TemporaryDirectory(prefix="iris-h8-") as dirname:
        scratch = Path(dirname)
        obj = scratch / "XuanyuanIrisVTPlugin.o"
        unsigned = scratch / "H8.unsigned"
        signed = scratch / "H8.videodecoder"
        subprocess.run([
            str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
            "-O2", "-fvisibility=hidden", "-Wall", "-Wextra", "-Werror",
            "-I", str(IRIS_HEADERS), "-c", str(WORK_24B119 / "XuanyuanIrisVTPlugin.c"), "-o", str(obj),
        ], check=True)
        subprocess.run([
            str(LD64), "-dylib", "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
            "-fatal_warnings", "-syslibroot", str(SDK),
            "-install_name", "/System/Library/VideoDecoders/H8.videodecoder",
            "-exported_symbol", "_H8Register",
            "-framework", "CoreFoundation", "-framework", "CoreMedia", "-framework", "CoreVideo",
            "-framework", "VideoToolbox", "-framework", "IOKit", "-lSystem",
            str(obj), "-o", str(unsigned),
        ], check=True)
        subprocess.run([
            str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", IRIS_PLUGIN_ID,
            str(unsigned), str(signed),
        ], check=True)
        signature = verify_signature(signed, {})
        if signature["identifier"] != IRIS_PLUGIN_ID:
            raise ValueError("Unexpected Iris plugin signature identity")
        plugin = signed.read_bytes()
    print(f"Built & signed H8.videodecoder: {len(plugin)} B, cdhash={signature['cdhash']}")
    return {
        IRIS_PLUGIN_ROW: (0o755, len(plugin), zlib.compress(plugin, 6)),
        IRIS_FIRMWARE_ROW: (0o644, len(firmware), zlib.compress(firmware, 6)),
    }, signature


def build_appsync(p2e):
    APPSYNC_STAGE.mkdir(parents=True, exist_ok=True)

    # Rebuild & sign UniXNUAppSync.dylib with the sensor bridge.
    objs = []
    sources = [
        ("AppSync_24B119.m", WORK_24B119 / "AppSync_24B119.m"),
        ("SensorsBridge_wave77.m", WORK_24B119 / "SensorsBridge_wave77.m"),
        ("TorchBridge_wave73.m", WORK_24B119 / "TorchBridge_wave73.m"),
        ("Signing.m", UPSTREAM_APPSYNC / "Signing.m"),
        ("BacklightMode.m", UPSTREAM_APPSYNC / "BacklightMode.m"),
    ]
    for name, src_path in sources:
        obj = APPSYNC_STAGE / (name + ".o")
        subprocess.run([
            str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
            "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
            *(["-Werror"] if name in {"SensorsBridge_wave77.m", "TorchBridge_wave73.m"} else []),
            "-I", str(UPSTREAM_APPSYNC), "-I", str(SENSOR_HEADERS), "-c", str(src_path), "-o", str(obj),
        ], check=True)
        objs.append(str(obj))
    dylib_unsigned = APPSYNC_STAGE / "UniXNUAppSync.dylib.unsigned"
    subprocess.run([
        str(LD64), "-dylib", "-arch", "arm64e", "-no_warn_inits",
        "-platform_version", "ios", "17.0", "17.5", "-syslibroot", str(SDK),
        "-install_name", APPSYNC_DYLIB,
        "-compatibility_version", "3000", "-current_version", "5027.0.69",
        "-reexport_framework", "Foundation", "-framework", "Foundation", "-framework", "CoreFoundation",
        "-lobjc", "-lSystem", *objs, "-o", str(dylib_unsigned),
    ], check=True)
    dylib_signed = APPSYNC_STAGE / "runtime/lib/UniXNUAppSync.dylib"
    dylib_signed.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([
        str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", "org.unixnu.appsync",
        str(dylib_unsigned), str(dylib_signed),
    ], check=True)
    dylib_signed.chmod(0o755)
    dylib_sig = p2e["verify_sig_24b119"](dylib_signed, {})
    print(f"Built & signed UniXNUAppSync.dylib: {dylib_signed.stat().st_size} B, cdhash={dylib_sig['cdhash']}")
    return dylib_signed, dylib_sig


def build_autotest(p2e, output_dir, watchdog_seconds, *, enable_bluetooth, enable_baseband,
                   enable_awdl, enable_iris, enable_game_bench):
    enable_settings_switches = os.environ.get("XY_ENABLE_SETTINGS_SWITCHES_TEST", "0") == "1"
    obj = output_dir / "unixnu-autotest.o"
    unsigned = output_dir / "unixnu-autotest.unsigned"
    signed = output_dir / "unixnu-autotest"

    subprocess.run([
        str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
        "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Wno-unused-function",
        *(["-DXY_AWDL_ENABLED=1"] if enable_awdl else []),
        *(["-DXY_GAME_BENCH_ENABLED=1"] if enable_game_bench else []),
        *(["-DXY_SETTINGS_SWITCHES_TEST=1"] if enable_settings_switches else []),
        "-Werror",
        "-DXY_WAVE73B_TESTS=1", "-DXY_WAVE74A_TESTS=1",
        *(["-DXY_WAVE74B_TESTS=1"] if os.environ.get("XY_WAVE74B_TESTS") == "1" else []),
        "-DBOOT_ENABLE_LIVE_SMS_SEND=0", "-I", str(SENSOR_HEADERS),
        f"-DBOOT_WDT_SECONDS={watchdog_seconds}", "-I", str(IRIS_ASSETS), "-c", str(WORK_24B119 / "autotest_boot389.m"), "-o", str(obj),
    ], check=True)
    subprocess.run([
        str(LD64), "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", str(SDK), "-framework", "Foundation", "-framework", "CoreFoundation",
        "-framework", "VideoToolbox", "-framework", "CoreMedia", "-framework", "CoreVideo",
        "-framework", "IOKit", "-framework", "CoreLocation", "-framework", "CoreGraphics", "-lobjc", "-lSystem", str(obj), "-o", str(unsigned),
    ], check=True)

    ent = {
        "application-identifier": IDENTITY,
        "com.apple.locationd.status": True,
        "com.apple.locationd.effective_bundle": True,
        "com.apple.locationd.prompt_behavior": True,
        "com.apple.locationd.activity": True,
        "com.apple.locationd.authorizeapplications": True,
        "com.apple.locationd.defaults_access": True,
        "com.apple.locationd.preauthorized": True,
        "com.apple.locationd.simulation": True,
        "com.apple.security.network.server": True,
        "platform-application": True,
        "com.apple.private.security.container-required": False,
        "com.apple.springboard.launchapplications": True,
        "com.apple.frontboard.launchapplications": True,
        "com.apple.backboardd.launchapplications": True,
        "com.apple.backboardd.displaybrightness": True,
        "com.apple.backboard.displaybrightness": True,
        "com.apple.CoreBrightness.Client": True,
        "com.apple.private.audio.system-volume": True,
        "com.apple.private.mediaexperience.allow-volume-changes": True,
        "com.apple.private.avfoundation.allow-background-audio": True,
        "com.apple.avfaudio.allow-background-playback": True,
        "com.apple.private.audio.play-and-record": True,
        "com.apple.wifi.manager-access": True,
        "com.apple.private.corewifi": True,
        "com.apple.corewifi.internal": True,
        "com.apple.private.apple80211.allow-set": True,
        "com.apple.private.memorystatus": True,
        "com.apple.private.security.no-sandbox": True,
        "com.apple.security.network.client": True,
        "com.apple.security.exception.mach-lookup.global-name": [
            "com.apple.springboard.services",
            "com.apple.backboard.displaybrightness",
            "com.apple.CoreBrightness.Service",
            "com.apple.audio.AudioSession",
            "com.apple.audio.audiomxd",
            "com.apple.audio.AudioComponentRegistrar",
            "com.apple.celestial.avsystemcontroller",
            "com.apple.wifi.manager",
            "com.apple.corewifi-xpc",
            "com.apple.SystemConfiguration.configd",
            "com.apple.SystemConfiguration.DNSConfiguration",
            "com.apple.lsd.open",
            "com.apple.lsd.openurl",
            "com.apple.locationd.registration",
            "com.apple.locationd.synchronous",
            "com.apple.locationd.spi",
            "com.apple.locationd.simulation",
        ],
    }
    if enable_bluetooth:
        ent.update({
            "com.apple.bluetooth.system": True,
            "com.apple.private.bluetooth": True,
            "com.apple.BluetoothServices": True,
            "com.apple.BTServer.le": True,
        })
        ent["com.apple.security.exception.mach-lookup.global-name"].extend([
            "com.apple.server.bluetooth",
            "com.apple.server.bluetooth.le.att.xpc",
            "com.apple.server.bluetooth.classic.xpc",
            "com.apple.server.bluetooth.general.xpc",
            "com.apple.bluetooth.xpc",
            "com.apple.BTServer.le",
            "com.apple.BlueTool",
        ])
    if enable_baseband:
        ent.update({
            "com.apple.CommCenter.fine-grained": [
                "spi", "data-allowed", "data-allowed-write", "data-usage", "identity",
                "carrier-settings", "phone", "sms", "cellular-plan", "preferences-write",
                "preferences-reset", "dm", "internal", "developer-settings", "notify-all",
            ],
            "com.apple.CommCenter.Messages-send": True,
            "com.apple.CommCenter.Preferences-write-access": True,
            "com.apple.CommCenter.DeviceManagement-access": True,
            "com.apple.telephony.cupolicy-rw-access": True,
            "com.apple.telephony.cupolicy-monitor-access": True,
            "com.apple.coretelephony.Calls.allow": True,
            "com.apple.coretelephony.CTCarrierSettings.allow": True,
            "com.apple.coretelephony.SubscriberInfo.allow": True,
            "com.apple.coretelephony.Identity.get": True,
            "com.apple.telephonyutilities.callservicesd": [
                "access-calls", "modify-calls", "access-call-providers",
                "access-call-capabilities", "modify-call-capabilities",
                "modify-call-providers", "access-ui-data-source",
            ],
            "com.apple.callkit": ["private-controller-api"],
            "com.apple.private.tcc.allow": ["kTCCServiceMicrophone"],
            "com.apple.private.logging.diagnostic": True,
        })
        ent["com.apple.security.exception.mach-lookup.global-name"].extend([
            "com.apple.commcenter.coretelephony.xpc",
            "com.apple.commcenter.xpc",
            "com.apple.diagnosticd",
            "com.apple.telephonyutilities.callservicesdaemon.callstatecontroller",
            "com.apple.telephonyutilities.callservicesdaemon.callcapabilities",
            "com.apple.telephonyutilities.callservicesdaemon.callprovidermanager",
            "com.apple.telephonyutilities.callservicesdaemon.audiodevicecontroller",
            "com.apple.telephonyutilities.callservicesdaemon.conversationmanager",
            "com.apple.telephonyutilities.callservicesdaemon.callhistorycontroller",
            "com.apple.telephonyutilities.callservicesdaemon.callhistorymanager",
            "com.apple.imagent.desktop.auth",
            "com.apple.imagent.bag",
            "com.apple.commcenter.mobile-helper-xpc",
        ])
    if os.environ.get("XY_ENABLE_STALL_DIAG_READ_PORT", "0") == "1":
        ent["com.apple.system-task-ports.read"] = True
    if enable_awdl or enable_iris:
        classes = list(ent.get("com.apple.security.iokit-user-client-class", []))
        for enabled, name in ((enable_awdl, "XuanyuanAwdlUserClient"), (enable_iris, "IOSurfaceRootUserClient")):
            if enabled and name not in classes:
                classes.append(name)
        ent["com.apple.security.iokit-user-client-class"] = classes
    if enable_iris:
        ent["com.apple.private.security.no-container"] = True
    if enable_game_bench:
        ent["com.apple.private.coreservices.canmaplsdatabase"] = True
    ep = output_dir / "unixnu-autotest.entitlements.plist"
    ep.write_bytes(plistlib.dumps(ent))
    subprocess.run([
        str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", IDENTITY,
        "--entitlements-xml-file", str(ep), str(unsigned), str(signed),
    ], check=True)
    signed.chmod(0o755)
    sig = p2e["verify_sig_24b119"](signed, {})
    print(f"Built & signed unixnu-autotest: {signed.stat().st_size} B, cdhash={sig['cdhash']}")
    return signed, sig


def pack_game_bench(payload_dir: Path, signed: Path, cdhash: str):
    batch = runpy.run_path(str(BH547 / "patch_gpuaddon_batch.py"))
    parse_ngpu, encode_rec = batch["parse_ngpuadd2"], batch["encode_record"]
    addon_path = payload_dir / "kernel.macho.gpuaddon"
    original = parse_ngpu(addon_path.read_bytes())
    autotest_row = "appsync/libexec/unixnu-autotest"
    installer_row = "appsync/libexec/unixnu-appinst"
    if sum(row[0] == autotest_row for row in original) != 1 or not any(
        row[0] == installer_row and row[1] & 0o111 for row in original
    ):
        raise ValueError("Expected the Boot 245 autotest and installer in gpuaddon")

    executable = signed.read_bytes()
    compressed = zlib.compress(executable, 6)
    updated = list(original)
    index = next(i for i, row in enumerate(original) if row[0] == autotest_row)
    updated[index] = (autotest_row, original[index][1], len(executable), compressed)
    body = b"".join(encode_rec(*row) for row in updated)
    new_addon = struct.pack("<8sIIQ", b"NGPUADD2", len(updated), 0, 24 + len(body)) + body
    if parse_ngpu(new_addon) != updated:
        raise ValueError("Isolated gpuaddon update did not round-trip")

    trustcache = payload_dir / "kernel.macho.trustcache"
    next_trustcache = trustcache.with_suffix(".trustcache.new")
    subprocess.run([
        sys.executable, "-B", str(UNIXNU_CORE / "scripts/trust-append-module.py"),
        str(trustcache), str(next_trustcache), cdhash,
    ], check=True)
    addon_path.write_bytes(new_addon)
    next_trustcache.replace(trustcache)
    print(f"Updated {autotest_row} in {addon_path} and appended its CDHash")


def main():
    print(f"boot389 pack_autotest stage={STAGE} output={APPSYNC_STAGE}")
    p2e = runpy.run_path(str(WORK_24B119 / "apply_phase2e.py"))
    enable_sensor_bridge = os.environ.get("XY_ENABLE_SENSOR_BRIDGE", "0") == "1"
    watchdog_seconds = int(os.environ.get("XY_AUTOTEST_WDT_SECONDS", "530"))
    rebuild_audio_hal = os.environ.get("XY_REBUILD_AUDIO_HAL", "0") == "1"
    enable_bluetooth = os.environ.get("XY_ENABLE_BLUETOOTH", "0") == "1"
    enable_baseband = os.environ.get("XY_ENABLE_BASEBAND", "0") == "1"
    enable_awdl = os.environ.get("XY_ENABLE_AWDL", "0") == "1"
    enable_iris = os.environ.get("XY_ENABLE_IRIS", "0") == "1"
    enable_game_bench = os.environ.get("XY_ENABLE_GAME_BENCH", "0") == "1"
    compile_options = dict(enable_bluetooth=enable_bluetooth, enable_baseband=enable_baseband,
                           enable_awdl=enable_awdl, enable_iris=enable_iris, enable_game_bench=enable_game_bench)
    payload_dir = os.environ.get("XY_GAME_BENCH_PAYLOAD_DIR")
    if enable_game_bench and payload_dir:
        payloads = Path(payload_dir)
        with tempfile.TemporaryDirectory(prefix="autotest-", dir=payloads.parent) as scratch:
            signed, sig = build_autotest(p2e, Path(scratch), watchdog_seconds, **compile_options)
            pack_game_bench(payloads, signed, sig["cdhash"])
        return

    bluetooth_rows, bluetooth_signatures = None, {}
    if enable_bluetooth:
        bluetooth_rows, bluetooth_signatures = load_bluetooth_assets(p2e["verify_sig_24b119"])
    baseband_rows, baseband_signatures = None, {}
    if enable_baseband:
        baseband_rows, baseband_signatures = load_baseband_assets(p2e["verify_sig_24b119"])
    iris_rows, iris_sig = build_iris_assets(p2e["verify_sig_24b119"]) if enable_iris else ({}, None)
    dylib_signed, dylib_sig = build_appsync(p2e)
    signed, sig = build_autotest(p2e, APPSYNC_STAGE, watchdog_seconds, **compile_options)

    metal_bundle, turnip_sig, metal_sig = build_patched_metal_bundle(APPSYNC_STAGE, p2e)
    metal_bundle_rel = f"addons/{metal_bundle.name}"

    # 3. Update runtime-signatures-24B119.json with the updated CDHashes
    sig_json = APPSYNC_STAGE / "runtime-signatures-24B119.json"
    signed_report = json.loads(SIGNATURE_SEED.read_bytes())
    signed_report["lib/UniXNUAppSync.dylib"] = dylib_sig
    signed_report["libexec/unixnu-autotest"] = sig
    signed_report[f"{metal_bundle_rel}/libvulkan_freedreno.dylib"] = turnip_sig
    signed_report[f"{metal_bundle_rel}/NativeAdrenoMetal"] = metal_sig
    if enable_bluetooth:
        signed_report.update(bluetooth_signatures)
    else:
        for name in BT_SIGNED_FILES:
            signed_report.pop(f"bluetooth/{name}", None)
    for name in BB_SIGNED_FILES:
        signed_report.pop(f"baseband/{name}", None)
    signed_report.update(baseband_signatures)

    # 4. Update gpuaddon with AppSync, autotest, the Metal bundle, and LaunchDaemon changes
    batch_mod = runpy.run_path(str(BH547 / "patch_gpuaddon_batch.py"))
    parse_ngpu = batch_mod["parse_ngpuadd2"]
    encode_rec = batch_mod["encode_record"]
    cache_tool = runpy.run_path(str(BH547 / "history/pack-wifi-association.py"))

    addon_path = STAGE / "kernel.macho.gpuaddon"
    rows = {row[0]: row[1:] for row in parse_ngpu(addon_path.read_bytes())}
    if enable_iris:
        rows.update(iris_rows)
        signed_report[IRIS_PLUGIN_ROW] = iris_sig
    else:
        rows.pop(IRIS_PLUGIN_ROW, None)
        rows.pop(IRIS_FIRMWARE_ROW, None)
        signed_report.pop(IRIS_PLUGIN_ROW, None)
    backboardd_row = f"appsync/{BACKBOARDD_REL}"
    if enable_sensor_bridge:
        raw_backboardd, signed_report[BACKBOARDD_REL] = build_stock_appsync_executable(p2e, BACKBOARDD_REL)
        rows[backboardd_row] = (0o755, len(raw_backboardd), zlib.compress(raw_backboardd, 6))
    else:
        rows.pop(backboardd_row, None)
        signed_report.pop(BACKBOARDD_REL, None)
    raw_camera, signed_report[CAMERACAPTURED_REL] = build_stock_appsync_executable(p2e, CAMERACAPTURED_REL)
    rows[f"appsync/{CAMERACAPTURED_REL}"] = (0o755, len(raw_camera), zlib.compress(raw_camera, 6))
    raw_gnssd, signed_report[GNSSD_REL] = build_gnssd(p2e)
    rows[f"appsync/{GNSSD_REL}"] = (0o755, len(raw_gnssd), zlib.compress(raw_gnssd, 6))
    if rebuild_audio_hal:
        mode, _, _ = rows[AUDIO_HAL_ROW]
        raw_hal, signed_report[AUDIO_HAL_ROW] = build_audio_hal()
        rows[AUDIO_HAL_ROW] = (mode, len(raw_hal), zlib.compress(raw_hal, 6))
    elif AUDIO_HAL_ROW in signed_report:
        # A prior Wave 65 pack can leave a report entry while a legacy build restores the old addon.
        row = rows.get(AUDIO_HAL_ROW)
        if row is None or hashlib.sha256(zlib.decompress(row[2])).hexdigest() != signed_report[AUDIO_HAL_ROW].get("sha256"):
            signed_report.pop(AUDIO_HAL_ROW, None)
    sig_json.write_text(json.dumps(signed_report, indent=2) + "\n", newline="\n")
    cache_obj = plistlib.loads(zlib.decompress(rows["xpc/launchd.plist"][2]))

    job_key = f"/System/Library/LaunchDaemons/{JOB_LABEL}.plist"
    job = {
        "Label": JOB_LABEL,
        "ProgramArguments": ["/usr/libexec/unixnu-autotest"],
        "RunAtLoad": True,
        "UserName": "root",
        "Umask": 0o22,
        "ProcessType": "Interactive",
        "EnableTransactions": False,
        "JetsamProperties": {
            "JetsamPriority": 190,
            "JetsamMemoryLimit": 512,
        },
    }
    launch_daemons = cache_obj["LaunchDaemons"]
    launch_daemons[job_key] = job
    stage_cameracaptured_job(launch_daemons)
    launch_daemons[f"/System/Library/LaunchDaemons/{GNSSD_ID}.plist"] = {
        "Label": GNSSD_ID,
        "ProgramArguments": [f"/usr/{GNSSD_REL}"],
        "RunAtLoad": True,
        "KeepAlive": {"SuccessfulExit": False},
        "EnablePressuredExit": False,
        "ExitTimeOut": 3,
        "ThrottleInterval": 5,
        "JetsamProperties": {"JetsamPriority": 120, "JetsamMemoryLimit": 64},
    }
    supplicant_plist = "org.unixnu.wifi.supplicant.plist"
    supplicant_key = f"/System/Library/LaunchDaemons/{supplicant_plist}"
    if supplicant_key in launch_daemons:
        restore_supplicant_defaults(launch_daemons[supplicant_key])
    supplicant_row = f"daemons/{supplicant_plist}"
    if supplicant_row in rows:
        mode, _, compressed = rows[supplicant_row]
        original = zlib.decompress(compressed)
        supplicant_job = plistlib.loads(original)
        restore_supplicant_defaults(supplicant_job)
        fmt = plistlib.FMT_BINARY if original.startswith(b"bplist00") else plistlib.FMT_XML
        supplicant_bytes = plistlib.dumps(supplicant_job, fmt=fmt, sort_keys=False)
        rows[supplicant_row] = (mode, len(supplicant_bytes), zlib.compress(supplicant_bytes, 6))
    stage_bluetooth(rows, launch_daemons, bluetooth_rows)
    stage_baseband(rows, baseband_rows)
    if enable_baseband:
        configure_baseband_voice_environment(launch_daemons)
    cache_bytes = plistlib.dumps(cache_obj, fmt=plistlib.FMT_BINARY, sort_keys=False)
    cache_sig, cache_cdhash = cache_tool["detached_signature"](cache_bytes)

    raw_dylib = dylib_signed.read_bytes()
    rows["appsync/lib/UniXNUAppSync.dylib"] = (0o755, len(raw_dylib), zlib.compress(raw_dylib, 6))
    raw_exe = signed.read_bytes()
    rows["appsync/libexec/unixnu-autotest"] = (0o755, len(raw_exe), zlib.compress(raw_exe, 6))
    for name, mode in (
        ("libvulkan_freedreno.dylib", 0o755),
        ("NativeAdrenoMetal", 0o755),
        ("Info.plist", 0o644),
        ("gpu-build.json", 0o644),
        ("_CodeSignature/CodeResources", 0o644),
    ):
        path = metal_bundle / name
        row = f"{metal_bundle_rel}/{name}"
        if name == "gpu-build.json" and not path.is_file():
            rows.pop(row, None)
            continue
        raw = path.read_bytes()
        rows[row] = (mode, len(raw), zlib.compress(raw, 6))
    rows["xpc/launchd.plist"] = (rows["xpc/launchd.plist"][0], len(cache_bytes), zlib.compress(cache_bytes, 6))
    rows["xpc/launchd.plist.sig"] = (rows["xpc/launchd.plist.sig"][0], len(cache_sig), zlib.compress(cache_sig, 6))
    job_bytes = plistlib.dumps(job)
    rows[f"daemons/{JOB_LABEL}.plist"] = (0o644, len(job_bytes), zlib.compress(job_bytes, 6))
    primelist_bytes = ("\n".join(PRIME_LIST_PATHS) + "\n").encode("utf-8")
    rows["addons/NativeAdrenoMetal.primelist"] = (0o644, len(primelist_bytes), zlib.compress(primelist_bytes, 6))
    wpa_conf_bytes = b"ap_scan=1\n"
    rows["etc/wifi/wpa_supplicant.conf"] = (0o644, len(wpa_conf_bytes), zlib.compress(wpa_conf_bytes, 6))

    shader_cache_override = os.environ.get("XY_SHADER_CACHE_DIR")
    shader_cache_dir = Path(shader_cache_override) if shader_cache_override else SHADER_CACHE_DIR
    if shader_cache_override == "":
        rows.pop("addons/NativeAdrenoMetal.m2vpack", None)
        print("Omitted addons/NativeAdrenoMetal.m2vpack (XY_SHADER_CACHE_DIR is empty)")
    elif shader_cache_override is None and (os.environ.get("XY_METAL_BUNDLE_DIR") or use_upstream_metal_bundle()):
        rows.pop("addons/NativeAdrenoMetal.m2vpack", None)
        print(
            "Omitted stale legacy addons/NativeAdrenoMetal.m2vpack so metal_prime "
            "can create a fresh UUID-matched cache"
        )
    elif shader_cache_dir.is_dir():
        pack_bytes, pack_files, pack_raw = build_m2vpack(shader_cache_dir)
        rows["addons/NativeAdrenoMetal.m2vpack"] = (0o644, len(pack_bytes), zlib.compress(pack_bytes, 6))
        print(
            f"Staged addons/NativeAdrenoMetal.m2vpack: {pack_files} shader files, "
            f"raw={pack_raw} B, pack={len(pack_bytes)} B"
        )
    else:
        rows.pop("addons/NativeAdrenoMetal.m2vpack", None)
        print(f"Warning: shader cache directory not found: {shader_cache_dir}")

    body = b"".join(encode_rec(name, mode, raw_sz, comp) for name, (mode, raw_sz, comp) in rows.items())
    new_addon = struct.pack("<8sIIQ", b"NGPUADD2", len(rows), 0, 24 + len(body)) + body
    assert len(parse_ngpu(new_addon)) == len(rows)
    addon_path.write_bytes(new_addon)
    print(f"Staged addons/NativeAdrenoMetal.primelist: {len(PRIME_LIST_PATHS)} entries, {len(primelist_bytes)} B")
    print(f"Staged etc/wifi/wpa_supplicant.conf: {wpa_conf_bytes!r}")
    print(f"Updated {addon_path}: {len(rows)} entries, {len(new_addon)} B")

    # 5. Rebuild final trustcache from phase2d.orig + all signed_report entries + launchd.plist cdhash
    tc_2d = STAGE / "kernel.macho.trustcache.phase2d.orig"
    tc_out = APPSYNC_STAGE / "trustcache.phase3"
    tc_final = STAGE / "kernel.macho.trustcache"
    cdhashes = [cache_cdhash] + [rec["cdhash"] for rec in signed_report.values()]
    subprocess.run([
        sys.executable, "-B", str(UNIXNU_CORE / "scripts/trust-append-module.py"),
        str(tc_2d), str(tc_out), *cdhashes,
    ], check=True)
    shutil.copy2(tc_out, tc_final)
    print(f"Updated {tc_final.name} (+{len(cdhashes)} CDHashes including UniXNUAppSync.dylib & unixnu-autotest)")


if __name__ == "__main__":
    main()
