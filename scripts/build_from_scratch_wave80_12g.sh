#!/usr/bin/env bash
# Clean-room, from-scratch UniXNU Wave 80 (12 GiB RAM / 2 GiB GPU VRAM / 1.5 GiB UFS Cache /
# 120Hz Interruptible Animations) build and ESP packing script for Xiaomi 15 Ultra (xuanyuan).
#
# ZERO dependency on prior local Boot 389-393 esp.img files and ZERO hardcoded /root/work paths.
# Strictly adheres to UniXNU CONTRIBUTING.md: users supply their own legally extracted Apple
# iOS 27.2 (24B119) IPSW, Qualcomm/Xiaomi vendor firmware blobs (listed in proprietary-files.txt),
# and generate their own device-private VROOTKEY anchor (`trusted-key.bin`) locally.
#
# Usage:
#   UNIXNU_ROOT=/path/to/UniXNU \
#   BOARD_REPO=/path/to/ios-27.2-on-xiaomi15ultra \
#   POLICY_DIR=/path/to/policies/ios-27.2-24B119 \
#   OUT_DIR=/path/to/out-wave80-12g \
#   bash scripts/build_from_scratch_wave80_12g.sh
#
# Optional environment overrides:
#   OS_RAW_IMG=<path>        Raw APFS OS window image (used if trusted-key.bin is not yet generated)
#   SYSTEMOS_RAW_IMG=<path>  Raw APFS SystemOS window image (used if trusted-key.bin is not yet generated)
#   UEFI_DEVICE=<path>       Optional EDK2/Mu xuanyuan UEFI tree to rebuild 16 GiB Drivers/DarwinBoot.efi
#   DARWINBOOT_EFI=<path>    Optional prebuilt local 16 GiB Drivers/DarwinBoot.efi
#   SCRATCH_DATA_IMG=<path>  Optional local scratch-data.img (24B119 volatile APFS seed)
#   WDT_SECONDS=840          Watchdog return timer in seconds (default 840)
#   SKIP_OVERLAY=0           Set to 1 if UniXNU_ROOT already has the 24B119 overlay applied
#   UNIQUE_CHIP_ID=<hex64>   Optional 64-bit hex unique-chip-id for ADT /chosen (default: random local seed)
#   WIFI_MAC_ADDR=<hex12>    Optional 6-byte locally administered Wi-Fi MAC (default: 02:00:00:00:00:01)
#   GPU_FW_DIR=<dir>         Optional dir with user-extracted gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}
#                            to also build full libAdreno830.late.a (zero runtime.dtb required!)
#   IPSW_DMGS=<dir>          Optional 24B119 IPSW DMG dir to also build userland baseband runtime
#                            (requires IOS_CLANG / IOS_LD64 / IOS_SDK / RCODESIGN / APFS_FUSE / IPSW_TOOL)
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BOARD_REPO="${BOARD_REPO:-$(cd -- "$SCRIPT_DIR/.." && pwd)}"
UNIXNU_ROOT="${UNIXNU_ROOT:-}"
OUT_DIR="${OUT_DIR:-$PWD/out-xuanyuan-wave80-12g}"
POLICY_DIR="${POLICY_DIR:-$OUT_DIR/policies/ios-27.2-24B119}"
UEFI_DEVICE="${UEFI_DEVICE:-}"
DARWINBOOT_EFI="${DARWINBOOT_EFI:-}"
SCRATCH_DATA_IMG="${SCRATCH_DATA_IMG:-}"
WDT_SECONDS="${WDT_SECONDS:-840}"
SKIP_OVERLAY="${SKIP_OVERLAY:-0}"
UNIQUE_CHIP_ID="${UNIQUE_CHIP_ID:-}"
WIFI_MAC_ADDR="${WIFI_MAC_ADDR:-}"
GPU_FW_DIR="${GPU_FW_DIR:-}"
IPSW_DMGS="${IPSW_DMGS:-}"

if [[ -z "$UNIQUE_CHIP_ID" ]]; then
    # Generate a local non-zero 64-bit platform seed if the builder did not pass one.
    UNIQUE_CHIP_ID="$(python3 -c 'import secrets; print(f"{secrets.randbits(64) or 1:016x}")')"
fi

OS_UUID="0A1F8F3F-D848-49EA-9F0B-FA37655CF95E"
SYSTEMOS_UUID="2355BF5E-12D4-4AAF-8324-F90F97E0E1D4"

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "Required command not found in PATH: $1"
}

[[ -n "$UNIXNU_ROOT" && -d "$UNIXNU_ROOT" ]] || \
    die "Set UNIXNU_ROOT to a checkout of https://github.com/UniXNU/UniXNU (pinned commit 8542980d02b4d2cc5c32ee3542de1760b2562aac)"
[[ -f "$BOARD_REPO/board.toml" ]] || die "BOARD_REPO does not look like ios-27.2-on-xiaomi15ultra: $BOARD_REPO"

need_cmd git
need_cmd python3
need_cmd patch
need_cmd llvm-objdump
need_cmd mformat
need_cmd mmd
need_cmd mcopy

mkdir -p -- "$OUT_DIR"

echo "=== [1/8] Apply 24B119 host overlay, OS profile, policies & Wave 80 display onto UniXNU ==="
if [[ "$SKIP_OVERLAY" != "1" ]]; then
    if git -C "$UNIXNU_ROOT" apply --check "$BOARD_REPO/patches/unixnu-upstream/unixnu-24b119-host-overlay.patch" 2>/dev/null; then
        git -C "$UNIXNU_ROOT" apply "$BOARD_REPO/patches/unixnu-upstream/unixnu-24b119-host-overlay.patch"
    elif git -C "$UNIXNU_ROOT" apply --reverse --check "$BOARD_REPO/patches/unixnu-upstream/unixnu-24b119-host-overlay.patch" 2>/dev/null; then
        echo "  (unixnu-24b119-host-overlay.patch already applied)"
    else
        die "unixnu-24b119-host-overlay.patch failed cleanly against $UNIXNU_ROOT (expected commit 8542980d02b4d2cc5c32ee3542de1760b2562aac)"
    fi
fi

mkdir -p -- \
    "$UNIXNU_ROOT/profiles/os" \
    "$UNIXNU_ROOT/scripts/policies/ios-27.2-24B119" \
    "$UNIXNU_ROOT/scripts/data" \
    "$UNIXNU_ROOT/kits/XnuPrelink/fixtures"

cp -a "$BOARD_REPO/profiles/os/ios-27.2-24B119" "$UNIXNU_ROOT/profiles/os/"
cp -a "$BOARD_REPO/scripts/policies/ios-27.2-24B119/." "$UNIXNU_ROOT/scripts/policies/ios-27.2-24B119/"
cp -f "$BOARD_REPO/scripts/data/ioaccelerator-base-abi-24B119.json" "$UNIXNU_ROOT/scripts/data/"
cp -f "$BOARD_REPO/kits/XnuPrelink/fixtures/fileset-24B119-symbols.json" "$UNIXNU_ROOT/kits/XnuPrelink/fixtures/"
cp -f "$BOARD_REPO/package/display/NativeLegacyDisplay.cpp" "$UNIXNU_ROOT/drivers/GopFramebuffer/NativeLegacyDisplay.cpp"

echo "=== [2/8] Configure & fetch UniXNU unified tree using repo-local soc/sm8750 ==="
(
    cd "$UNIXNU_ROOT"
    ./unixnu defconfig xuanyuan_ipados27_defconfig \
        -D "$BOARD_REPO" \
        --local-module "sm8750=$BOARD_REPO/soc/sm8750"
    ./unixnu fetch \
        -D "$BOARD_REPO" \
        --local-module "sm8750=$BOARD_REPO/soc/sm8750"
)

TREE="${UNIXNU_TREE:-$UNIXNU_ROOT/out/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree}"
[[ -d "$TREE" ]] || die "Unified UniXNU build tree not found at $TREE (override with UNIXNU_TREE=...)"

echo "=== [3/8] Verify or generate device-private VROOTKEY anchor (trusted-key.bin) ==="
if [[ ! -f "$POLICY_DIR/OS/trusted-key.bin" || ! -f "$POLICY_DIR/SystemOS/trusted-key.bin" ]]; then
    if [[ -n "${OS_RAW_IMG:-}" && -n "${SYSTEMOS_RAW_IMG:-}" ]]; then
        mkdir -p -- "$POLICY_DIR"
        python3 "$UNIXNU_ROOT/scripts/make-root-policies.py" \
            --tree "$TREE" \
            --output "$POLICY_DIR" \
            --window "OS=$OS_RAW_IMG:$OS_UUID" \
            --window "SystemOS=$SYSTEMOS_RAW_IMG:$SYSTEMOS_UUID"
    else
        cat >&2 <<EOF
ERROR: Missing locally generated VROOTKEY anchor:
  $POLICY_DIR/OS/trusted-key.bin
  $POLICY_DIR/SystemOS/trusted-key.bin

Per official UniXNU policy, trusted-key.bin and manifest.header.bin are device-private
owner anchors and are NEVER committed to Git. Generate them from your own legally
extracted iOS 27.2 (24B119) OS and SystemOS images, either by passing:
  OS_RAW_IMG=/path/to/OS.raw SYSTEMOS_RAW_IMG=/path/to/SystemOS.raw
or by running:
  python3 "$UNIXNU_ROOT/scripts/make-root-policies.py" \\
      --tree "$TREE" \\
      --output "$POLICY_DIR" \\
      --window "OS=<OS_RAW_IMG>:$OS_UUID" \\
      --window "SystemOS=<SYSTEMOS_RAW_IMG>:$SYSTEMOS_UUID"
EOF
        exit 1
    fi
fi

echo "=== [4/8] Build XNU 12377 + fileset-reference (resolves 70 prelink targets + 4 Image4 stubs) & payload ==="
(
    cd "$UNIXNU_ROOT"
    # Ensure the RELEASE symbol-bearing comparison kernel exists for two-pass MH_FILESET prelink
    # (board.toml also registers build-fileset-release-reference.py in [kernel] archives).
    ./unixnu build payload \
        -D "$BOARD_REPO" \
        --local-module "sm8750=$BOARD_REPO/soc/sm8750" \
        --unique-chip-id "$UNIQUE_CHIP_ID"
)
FILESET_REF="$TREE/build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf"
if [[ ! -f "$FILESET_REF" && -f "$UNIXNU_ROOT/scripts/build-fileset-release-reference.py" ]]; then
    python3 "$UNIXNU_ROOT/scripts/build-fileset-release-reference.py" --tree "$TREE" --lto
fi
[[ -f "$FILESET_REF" ]] || die "Missing fileset-reference kernel: $FILESET_REF"

echo "=== [5/8] Build self-contained Wave 80 libXuanyuanStorage.a (1536 SystemOS / 384 OS cache) ==="
STORAGE_OUT="$OUT_DIR/storage-runtime"
BH547_TRANSLATED_DMA=1 \
BH547_UFS_LARGE_IO=1 \
BH547_UFS_QUEUED_IO=1 \
BH547_UFS_DIRECT_IO=1 \
BH547_UFS_REINITIALIZE=1 \
BH547_UFS_ROTATE_FRAGMENTS=1 \
BH547_UFS_GROUP_FRAGMENTS=1 \
XY_POLICY_DIR="$POLICY_DIR" \
python3 -B "$BOARD_REPO/package/storage-ufs/build-storage-archive.py" \
    --tree "$TREE" \
    --core "$UNIXNU_ROOT" \
    --policy-dir "$POLICY_DIR" \
    --out "$STORAGE_OUT"

[[ -s "$STORAGE_OUT/libXuanyuanStorage.a" ]] || die "Failed to build $STORAGE_OUT/libXuanyuanStorage.a"

echo "=== [6/8] Build open-source QcomBaseband archive (libQcomBaseband.a) from package/qcom-baseband ==="
BB_OUT="$OUT_DIR/baseband-runtime"
if [[ -n "$IPSW_DMGS" && -d "$IPSW_DMGS" && -n "${IOS_SDK:-}" ]]; then
    python3 -B "$BOARD_REPO/package/xuanyuan-baseband/build_baseband_wave77.py" \
        --tree "$TREE" \
        --qcom-baseband "$BOARD_REPO/package/qcom-baseband" \
        --dmgs "$IPSW_DMGS" \
        --out "$BB_OUT"
else
    python3 -B "$BOARD_REPO/package/xuanyuan-baseband/build_baseband_wave77.py" \
        --tree "$TREE" \
        --qcom-baseband "$BOARD_REPO/package/qcom-baseband" \
        --kernel-only \
        --out "$BB_OUT"
fi
[[ -s "$BB_OUT/libQcomBaseband.a" ]] || die "Failed to build $BB_OUT/libQcomBaseband.a"

if [[ -n "$GPU_FW_DIR" && -d "$GPU_FW_DIR" ]]; then
    echo "=== [6b/8] Build full Adreno 830 GPU init archive (libAdreno830.late.a, zero runtime.dtb required) ==="
    GPU_OUT="$OUT_DIR/adreno830-runtime"
    python3 -B "$BOARD_REPO/package/adreno830/build_adreno830_wave80.py" \
        --tree "$TREE" \
        --unixnu "$UNIXNU_ROOT" \
        --gpu-firmware-dir "$GPU_FW_DIR" \
        --storage-archive "$STORAGE_OUT/libXuanyuanStorage.a" \
        --qbb-archive "$BB_OUT/libQcomBaseband.a" \
        --out "$GPU_OUT"
    [[ -s "$GPU_OUT/libAdreno830.late.a" ]] || die "Failed to build $GPU_OUT/libAdreno830.late.a"
fi

echo "=== [7/8] Verify FP_ARITH=0 on Wave 80 kernel/storage/baseband objects & patch ADT to 12 GiB ==="
XNU_OBJ="$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
BOOTSTRAP_OBJ="$XNU_OBJ/osfmk/DEVELOPMENT"
grep -Fxq '#define BOOTSTRAP_TABLE_BYTES 163840' "$BOOTSTRAP_OBJ/assym.s" || \
    die "Generated assym.s does not reserve 163840 bootstrap table bytes (check Wave 80 XNU patches)"

python3 -B - \
    "$BOOTSTRAP_OBJ/"{start.o,arm_vm_init.o,pmap.o,zalloc.o,vm_kern.o,vm_compressor.o} \
    "$STORAGE_OUT/libXuanyuanStorage.a" \
    "$BB_OUT/libQcomBaseband.a" <<'PY_FP'
from pathlib import Path
import re
import subprocess
import sys

instruction = re.compile(r"^[ \t]*[0-9a-fA-F]+:[ \t]+(\S+)([^\n]*)", re.MULTILINE)
fp_register = re.compile(r"\b(?:[bhsdqvz](?:[0-9]|[12][0-9]|3[01])|p(?:[0-9]|1[0-5]))\b")
undecoded = {"<unknown>", ".word", ".inst", ".long"}

for path in map(Path, sys.argv[1:]):
    assembly = subprocess.check_output(
        ["llvm-objdump", "--disassemble", "--no-show-raw-insn", str(path)], text=True
    )
    instructions = instruction.findall(assembly)
    if not instructions or any(op in undecoded for op, _ in instructions):
        raise SystemExit(f"ERROR: missing or undecoded instructions in {path}")
    fp = []
    for op, args in instructions:
        operands = re.sub(r"<[^>]*>", "", re.split(r"//|;", args, maxsplit=1)[0])
        if op.startswith("f") or fp_register.search(operands):
            fp.append(f"{op}{args}")
    if fp:
        raise SystemExit(f"ERROR: {path} FP_ARITH={len(fp)}: {', '.join(fp[:8])}")
    print(f"PASS {path.name}: FP_ARITH=0")
PY_FP

STAGE_DIR="$OUT_DIR/stage"
mkdir -p -- "$STAGE_DIR/Drivers"

PAYLOAD_SRC="${PAYLOAD_SRC:-$TREE/build/payload}"
for artifact in kernel.macho kernel.macho.adt kernel.macho.trustcache; do
    [[ -f "$PAYLOAD_SRC/$artifact" ]] || \
        die "Missing built payload artifact $PAYLOAD_SRC/$artifact (override PAYLOAD_SRC if UniXNU wrote payloads elsewhere)"
    cp -f "$PAYLOAD_SRC/$artifact" "$STAGE_DIR/$artifact"
done
[[ -f "$PAYLOAD_SRC/kernel.macho.gpuaddon" ]] && cp -f "$PAYLOAD_SRC/kernel.macho.gpuaddon" "$STAGE_DIR/kernel.macho.gpuaddon"
[[ -f "$PAYLOAD_SRC/BOOTAA64.EFI" ]] && cp -f "$PAYLOAD_SRC/BOOTAA64.EFI" "$STAGE_DIR/BOOTAA64.EFI"
[[ -n "$SCRATCH_DATA_IMG" && -f "$SCRATCH_DATA_IMG" ]] && cp -f "$SCRATCH_DATA_IMG" "$STAGE_DIR/scratch-data.img"

# Patch ADT cleanly from the newly built payload ADT (zero dependency on prior ESPs)
cp -f "$STAGE_DIR/kernel.macho.adt" "$STAGE_DIR/kernel.macho.adt.boot146.orig"
WIFI_MAC_ADDR="$WIFI_MAC_ADDR" PYTHONPATH="$BOARD_REPO/scripts" python3 -B "$BOARD_REPO/scripts/patch_adt_wave80.py" "$STAGE_DIR/kernel.macho.adt"
rm -f "$STAGE_DIR/kernel.macho.adt.boot146.orig"

# Build or import 16 GiB Drivers/DarwinBoot.efi
if [[ -n "$DARWINBOOT_EFI" && -f "$DARWINBOOT_EFI" ]]; then
    cp -f "$DARWINBOOT_EFI" "$STAGE_DIR/Drivers/DarwinBoot.efi"
elif [[ -n "$UEFI_DEVICE" && -d "$UEFI_DEVICE" ]]; then
    python3 -B "$BOARD_REPO/scripts/build_darwinboot_wave80.py" \
        --src-dir "$BOARD_REPO/patches/wave80-darwinboot" \
        --out-dir "$OUT_DIR/darwinboot-build"
    cp -f "$OUT_DIR/darwinboot-build/DarwinBoot.efi" "$STAGE_DIR/Drivers/DarwinBoot.efi"
else
    echo "NOTE: Neither DARWINBOOT_EFI nor UEFI_DEVICE was provided."
    echo "      Build Drivers/DarwinBoot.efi from patches/wave80-darwinboot/{WindowSize.h,DarwinBoot.c}"
    echo "      with EDK2/Mu and pass DARWINBOOT_EFI=/path/to/DarwinBoot.efi to unlock >8 GiB RAM."
fi

# Render unixnu.toml from template (strictly <= 1023 pure ASCII bytes)
python3 -B - "$BOARD_REPO/configs/unixnu.toml.example" "$STAGE_DIR/unixnu.toml" "$WDT_SECONDS" <<'PY_TOML'
from pathlib import Path
import re
import sys

src, dst, wdt = Path(sys.argv[1]), Path(sys.argv[2]), int(sys.argv[3])
text = src.read_text(encoding="ascii")
text = re.sub(r"xy-return-sec=\d+", f"xy-return-sec={wdt}", text)
match = re.search(r'args = "([^"]+)"', text)
assert match, "Missing args line in unixnu.toml.example"
args_str = match.group(1)
assert args_str.isascii() and len(args_str) <= 1023, f"Invalid args length {len(args_str)}"
dst.write_text(text, encoding="ascii", newline="\n")
print(f"PASS unixnu.toml args length = {len(args_str)}/1023 ASCII")
PY_TOML

echo "=== [8/8] Pack fresh 128 MiB FAT32 esp.img (zero prior esp.img required) ==="
ESP="$OUT_DIR/esp.img"
rm -f "$ESP"
truncate -s 134217728 "$ESP"
mformat -i "$ESP" -F -v UNIXNU ::
mmd -i "$ESP" ::/EFI ::/EFI/BOOT ::/EFI/UniXNU ::/EFI/UniXNU/Payloads ::/EFI/UniXNU/Drivers

[[ -f "$STAGE_DIR/BOOTAA64.EFI" ]] && mcopy -i "$ESP" "$STAGE_DIR/BOOTAA64.EFI" ::/EFI/BOOT/BOOTAA64.EFI
mcopy -i "$ESP" "$STAGE_DIR/unixnu.toml" ::/EFI/UniXNU/unixnu.toml
for f in kernel.macho kernel.macho.adt kernel.macho.trustcache kernel.macho.gpuaddon scratch-data.img; do
    if [[ -f "$STAGE_DIR/$f" ]]; then
        mcopy -i "$ESP" "$STAGE_DIR/$f" "::/EFI/UniXNU/Payloads/$f"
    fi
done
if [[ -f "$STAGE_DIR/Drivers/DarwinBoot.efi" ]]; then
    mcopy -i "$ESP" "$STAGE_DIR/Drivers/DarwinBoot.efi" ::/EFI/UniXNU/Drivers/DarwinBoot.efi
fi

sha256sum "$ESP"
echo "CLEAN_ROOM_WAVE80_12G_BUILD_COMPLETE -> $ESP"
