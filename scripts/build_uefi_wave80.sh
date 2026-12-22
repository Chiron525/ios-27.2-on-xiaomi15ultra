#!/usr/bin/env bash
# Clean-room UEFI builder for Xiaomi 15 Ultra (xuanyuan) Wave 80 (12 GiB RAM).
#
# Builds BOTH:
#   1) BOOTAA64.EFI         (UniXNU.efi from 7Night-kqx/uefi-dada@d4381cc7 + uefi/xuanyuanPkg)
#   2) Drivers/DarwinBoot.efi (16 GiB RAM window driver from patches/wave80-darwinboot)
#
# Required inputs:
#   XUANYUAN_DTB=/path/to/sm8750-xiaomi-xuanyuan.dtb   (user-extracted Xiaomi 15 Ultra stock DTB)
#   UNIXNU_ROOT=/path/to/UniXNU                        (provides package/UniXNUPkg & drivers/DarwinBoot/DarwinBootPkg)
#
# Optional overrides:
#   UEFI_DIR=$PWD/uefi-dada-xuanyuan   (target checkout/build directory for 7Night-kqx/uefi-dada)
#   OUT_DIR=$PWD/out-uefi-wave80       (output directory for BOOTAA64.EFI and DarwinBoot.efi)
#   BUILD_MODE=DEBUG                   (DEBUG or RELEASE; Boot 394 used DEBUG)
#   SKIP_CLONE=0                       (set to 1 if UEFI_DIR is already cloned & initialized)
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BOARD_REPO="${BOARD_REPO:-$(cd -- "$SCRIPT_DIR/.." && pwd)}"
UNIXNU_ROOT="${UNIXNU_ROOT:-}"
UEFI_DIR="${UEFI_DIR:-$PWD/uefi-dada-xuanyuan}"
OUT_DIR="${OUT_DIR:-$PWD/out-uefi-wave80}"
BUILD_MODE="${BUILD_MODE:-DEBUG}"
XUANYUAN_DTB="${XUANYUAN_DTB:-}"
SKIP_CLONE="${SKIP_CLONE:-0}"
UEFI_REPO_URL="${UEFI_REPO_URL:-https://github.com/7Night-kqx/uefi-dada.git}"
UEFI_COMMIT="${UEFI_COMMIT:-d4381cc7}"

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "Required command not found in PATH: $1"
}

[[ -f "$BOARD_REPO/uefi/xuanyuanPkg/xuanyuan.dsc" ]] || die "Missing $BOARD_REPO/uefi/xuanyuanPkg/xuanyuan.dsc"
[[ -n "$XUANYUAN_DTB" && -f "$XUANYUAN_DTB" ]] || \
    die "Set XUANYUAN_DTB=/path/to/sm8750-xiaomi-xuanyuan.dtb (extracted from your Xiaomi 15 Ultra boot/dtbo image)"
[[ -n "$UNIXNU_ROOT" && -d "$UNIXNU_ROOT/package/UniXNUPkg" && -d "$UNIXNU_ROOT/drivers/DarwinBoot/DarwinBootPkg" ]] || \
    die "Set UNIXNU_ROOT=/path/to/UniXNU (must contain package/UniXNUPkg and drivers/DarwinBoot/DarwinBootPkg)"

need_cmd git
need_cmd make
need_cmd python3
need_cmd clang
need_cmd lld-link
need_cmd llvm-lib
need_cmd nasm
need_cmd iasl

mkdir -p -- "$OUT_DIR"

echo "=== [1/4] Prepare 7Night-kqx/uefi-dada @ $UEFI_COMMIT ==="
if [[ "$SKIP_CLONE" != "1" && ! -d "$UEFI_DIR/.git" ]]; then
    git clone "$UEFI_REPO_URL" "$UEFI_DIR"
    git -C "$UEFI_DIR" checkout "$UEFI_COMMIT"
    git -C "$UEFI_DIR" submodule update --init --recursive
fi
[[ -f "$UEFI_DIR/build_uefi.py" ]] || die "UEFI_DIR does not look like 7Night-kqx/uefi-dada: $UEFI_DIR"

echo "=== [2/4] Overlay uefi/xuanyuanPkg, link UniXNUPkg/DarwinBootPkg, build BaseTools, generate ACPI & install DTB ==="
mkdir -p -- \
    "$UEFI_DIR/Platforms/Xiaomi/xuanyuanPkg/FdtBlob" \
    "$UEFI_DIR/Resources/Configs"
cp -a "$BOARD_REPO/uefi/xuanyuanPkg/." "$UEFI_DIR/Platforms/Xiaomi/xuanyuanPkg/"
cp -f "$BOARD_REPO/uefi/Resources/Configs/xuanyuan.toml" "$UEFI_DIR/Resources/Configs/xuanyuan.toml"
cp -f "$XUANYUAN_DTB" "$UEFI_DIR/Platforms/Xiaomi/xuanyuanPkg/FdtBlob/sm8750-xiaomi-xuanyuan.dtb"

# Expose UniXNUPkg & DarwinBootPkg on Platforms/Xiaomi (already in DeviceBuild.py PACKAGES_PATH).
ln -sfn "$(readlink -f -- "$UNIXNU_ROOT/package/UniXNUPkg")" "$UEFI_DIR/Platforms/Xiaomi/UniXNUPkg"
ln -sfn "$(readlink -f -- "$UNIXNU_ROOT/drivers/DarwinBoot/DarwinBootPkg")" "$UEFI_DIR/Platforms/Xiaomi/DarwinBootPkg"

# Build Mu_Basecore BaseTools (including GenFw) on a fresh clone.
if [[ ! -x "$UEFI_DIR/Mu_Basecore/BaseTools/Source/C/bin/GenFw" ]]; then
    make -C "$UEFI_DIR/Mu_Basecore/BaseTools/Source/C" -j"$(nproc)"
fi

(
    cd "$UEFI_DIR/Platforms/Xiaomi/xuanyuanPkg/AcpiTables"
    python3 -B gen_acpi.py
    iasl -p DSDT DSDT.asl
)

echo "=== [3/4] Build xuanyuanPkg UEFI firmware & BOOTAA64.EFI (UniXNU.efi) ==="
(
    cd "$UEFI_DIR"
    python3 ./build_uefi.py -d xuanyuan -r "$BUILD_MODE"
)

UNIXNU_EFI="$UEFI_DIR/Build/xuanyuanPkg/${BUILD_MODE}_CLANGPDB/AARCH64/UniXNU.efi"
[[ -s "$UNIXNU_EFI" ]] || die "Expected built UniXNU.efi not found at $UNIXNU_EFI"
cp -f "$UNIXNU_EFI" "$OUT_DIR/BOOTAA64.EFI"

echo "=== [4/4] Build Wave 80 16 GiB Drivers/DarwinBoot.efi ==="
RECORDED_BUILD="$UEFI_DIR/Build/xuanyuanPkg/${BUILD_MODE}_CLANGPDB/AARCH64/DarwinBootPkg/Driver/DarwinBoot"
python3 -B "$BOARD_REPO/scripts/build_darwinboot_wave80.py" \
    --uefi-dir "$UEFI_DIR" \
    --recorded-build "$RECORDED_BUILD" \
    --src-dir "$BOARD_REPO/patches/wave80-darwinboot" \
    --out-dir "$OUT_DIR/darwinboot-build"
cp -f "$OUT_DIR/darwinboot-build/DarwinBoot.efi" "$OUT_DIR/DarwinBoot.efi"

sha256sum "$OUT_DIR/BOOTAA64.EFI" "$OUT_DIR/DarwinBoot.efi"
echo "PASS UEFI_WAVE80 -> $OUT_DIR/BOOTAA64.EFI & $OUT_DIR/DarwinBoot.efi"
echo "Pass to build_from_scratch_wave80_12g.sh as:"
echo "  BOOTAA64_EFI=$OUT_DIR/BOOTAA64.EFI DARWINBOOT_EFI=$OUT_DIR/DarwinBoot.efi"
