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
#   SCRATCH_DATA_IMG=<path>  Required packed 24B119 Data seed for CONFIG_XNU_OWNER_DATA_MOUNT
#                            (passed as --data-ramdisk to unixnu build kernel & payload)
#   KERNELCACHE_24B119=<path> Decompressed 24B119 Apple kernelcache (for build-adapters.py & prelink;
#                             auto-detected from $UNIXNU_ROOT/.cache/ipsw if omitted)
#   TRUST_CACHE=<path>        Optional static trust cache (--trust-cache)
#   OWNER_TRUST_CACHE=<path>  Optional owner trust cache bundle (--owner-trust-cache)
#   GPU_ADDON=<path>          Optional NGPUADD2 GPU addon (--gpu-addon)
#   BOOTAA64_EFI=<path>       Optional standalone EFI/BOOT/BOOTAA64.EFI fallback loader
#   PREBUILT_KERNEL=<path>    Optional prelinked kernel.macho to skip kernel compilation and
#                             only run payload + 12 GiB ADT patch + esp.img packing
#   ATH12K_INCLUDE=<dir>      Optional Ath12kWifi include dir (containing nw_abi.h) so
#                             build_adreno830_wave80.py also compiles WifiNet/XuanyuanWifiAwdl
#   ATH12K_ARCHIVE=<path>     Optional libAth12kWifi.a to merge into libAdreno830.late.a
#   QBT_ARCHIVE=<path>        Optional libQcaBluetooth.a to merge into libAdreno830.late.a
#   QBT_INCLUDE=<dir>         Optional QcaBluetooth include dir for A830Probe BT hooks
#   WDT_SECONDS=840           Watchdog return timer in seconds (default 840)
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
KERNELCACHE_24B119="${KERNELCACHE_24B119:-}"
TRUST_CACHE="${TRUST_CACHE:-}"
OWNER_TRUST_CACHE="${OWNER_TRUST_CACHE:-}"
GPU_ADDON="${GPU_ADDON:-}"
BOOTAA64_EFI="${BOOTAA64_EFI:-}"
PREBUILT_KERNEL="${PREBUILT_KERNEL:-}"
ATH12K_INCLUDE="${ATH12K_INCLUDE:-}"
ATH12K_ARCHIVE="${ATH12K_ARCHIVE:-}"
QBT_ARCHIVE="${QBT_ARCHIVE:-}"
QBT_INCLUDE="${QBT_INCLUDE:-}"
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

# Prefer modern LLVM tools alongside UNIXNU_ARM64E_CLANG / UNIXNU_TOOLCHAIN (for Mach-O llvm-objcopy & objdump).
if [[ -n "${UNIXNU_TOOLCHAIN:-}" && -d "${UNIXNU_TOOLCHAIN}/llvm/bin" ]]; then
    export PATH="${UNIXNU_TOOLCHAIN}/llvm/bin:$PATH"
fi
if [[ -n "${UNIXNU_ARM64E_CLANG:-}" && -x "${UNIXNU_ARM64E_CLANG}" ]]; then
    export PATH="$(dirname -- "$(readlink -f -- "$UNIXNU_ARM64E_CLANG")"):$PATH"
fi

need_cmd git
need_cmd python3
need_cmd patch
need_cmd llvm-objdump
need_cmd mformat
need_cmd mmd
need_cmd mcopy
need_cmd mdir

mkdir -p -- "$OUT_DIR"

echo "=== [1/8] Apply 24B119 host & submodule overlays, OS profile, policies & Wave 80 display onto UniXNU ==="
apply_git_overlay() {
    local repo="$1" patch_file="$2" label="$3"
    if git -C "$repo" apply --check "$patch_file" 2>/dev/null; then
        git -C "$repo" apply "$patch_file"
    elif git -C "$repo" apply --reverse --check "$patch_file" 2>/dev/null; then
        echo "  ($label already applied)"
    else
        die "$label failed cleanly against $repo"
    fi
}
if [[ "$SKIP_OVERLAY" != "1" ]]; then
    apply_git_overlay "$UNIXNU_ROOT" \
        "$BOARD_REPO/patches/unixnu-upstream/unixnu-24b119-host-overlay.patch" \
        "unixnu-24b119-host-overlay.patch (expected UniXNU 8542980d)"
    [[ -d "$UNIXNU_ROOT/kits/XnuPrelink/.git" || -f "$UNIXNU_ROOT/kits/XnuPrelink/.git" ]] && \
        apply_git_overlay "$UNIXNU_ROOT/kits/XnuPrelink" \
            "$BOARD_REPO/patches/unixnu-upstream/xnuprelink-24b119-overlay.patch" \
            "xnuprelink-24b119-overlay.patch (expected XnuPrelink 440589b0)"
    [[ -d "$UNIXNU_ROOT/drivers/ArmCpu/.git" || -f "$UNIXNU_ROOT/drivers/ArmCpu/.git" ]] && \
        apply_git_overlay "$UNIXNU_ROOT/drivers/ArmCpu" \
            "$BOARD_REPO/patches/unixnu-upstream/armcpu-sm8750-overlay.patch" \
            "armcpu-sm8750-overlay.patch (expected ArmCpu 5f370269)"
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
cp -f "$BOARD_REPO/package/display/NativeGpuTrace.h" "$UNIXNU_ROOT/drivers/GopFramebuffer/NativeGpuTrace.h"

echo "=== [2/8] Configure, fetch & materialize UniXNU unified tree using repo-local soc/sm8750 ==="
UNIXNU_COMMON_ARGS=(
    -D "$BOARD_REPO"
    --local-module "sm8750=$BOARD_REPO/soc/sm8750"
    --local-module "kit:XnuPrelink=$UNIXNU_ROOT/kits/XnuPrelink"
)
(
    cd "$UNIXNU_ROOT"
    ./unixnu defconfig xuanyuan_ipados27_defconfig "${UNIXNU_COMMON_ARGS[@]}"
    ./unixnu fetch "${UNIXNU_COMMON_ARGS[@]}"
    ./unixnu tree "${UNIXNU_COMMON_ARGS[@]}"
)

WORK_DIR="${UNIXNU_WORK:-$UNIXNU_ROOT/out/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27}"
TREE="${UNIXNU_TREE:-$WORK_DIR/tree}"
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

if [[ -z "$SCRATCH_DATA_IMG" || ! -f "$SCRATCH_DATA_IMG" ]]; then
    die "CONFIG_XNU_OWNER_DATA_MOUNT=y requires SCRATCH_DATA_IMG=/path/to/scratch-data.img (packed 24B119 APFS Data seed)"
fi

PAYLOAD_ARGS=(
    --unique-chip-id "$UNIQUE_CHIP_ID"
    --data-ramdisk "$SCRATCH_DATA_IMG"
)
[[ -n "$TRUST_CACHE" ]] && PAYLOAD_ARGS+=(--trust-cache "$TRUST_CACHE")
[[ -n "$OWNER_TRUST_CACHE" ]] && PAYLOAD_ARGS+=(--owner-trust-cache "$OWNER_TRUST_CACHE")
[[ -n "$GPU_ADDON" ]] && PAYLOAD_ARGS+=(--gpu-addon "$GPU_ADDON")

STORAGE_OUT="$OUT_DIR/storage-runtime"
BB_OUT="$OUT_DIR/baseband-runtime"

if [[ -n "$PREBUILT_KERNEL" ]]; then
    [[ -f "$PREBUILT_KERNEL" ]] || die "PREBUILT_KERNEL not found: $PREBUILT_KERNEL"
    echo "=== [4/8] Skipping XNU bootstrap (using PREBUILT_KERNEL=$PREBUILT_KERNEL) ==="
    echo "=== [5/8] Skipping storage/baseband/GPU archive build (using PREBUILT_KERNEL) ==="
    echo "=== [6/8] Build UniXNU payload volume using PREBUILT_KERNEL ==="
    (
        cd "$UNIXNU_ROOT"
        ./unixnu build payload \
            "${UNIXNU_COMMON_ARGS[@]}" \
            --kernel "$PREBUILT_KERNEL" \
            "${PAYLOAD_ARGS[@]}"
    )
else
    echo "=== [4/8] Run XNU bootstrap pass (compile records & Kernel.framework headers) ==="
    (
        cd "$UNIXNU_ROOT"
        UNIXNU_BOOTSTRAP_ONLY=1 \
        ./unixnu build kernel "${UNIXNU_COMMON_ARGS[@]}"
    )
    if [[ "$(uname -s)" == Linux && -f "$TREE/scripts/linux/prepare-xnu.py" ]]; then
        (cd "$TREE" && UNIXNU_XNU_ARCH=arm64e python3 -B scripts/linux/prepare-xnu.py source)
    fi

    echo "=== [5/8] Build Wave 80 libXuanyuanStorage.a, libQcomBaseband.a & optional libAdreno830.late.a ==="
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

    GPU_OUT=""
    if [[ -n "$GPU_FW_DIR" && -d "$GPU_FW_DIR" ]]; then
        echo "=== [5b/8] Build full Adreno 830 GPU init archive (libAdreno830.late.a, zero runtime.dtb required) ==="
        GPU_OUT="$OUT_DIR/adreno830-runtime"
        GPU_EXTRA_ARGS=()
        if [[ -z "$ATH12K_INCLUDE" && -n "$ATH12K_ARCHIVE" && -f "$ATH12K_ARCHIVE" ]]; then
            for cand in "$UNIXNU_ROOT/drivers/Ath12kWifi/include" "$TREE/drivers/Ath12kWifi/include"; do
                if [[ -f "$cand/nw_abi.h" ]]; then
                    ATH12K_INCLUDE="$cand"
                    break
                fi
            done
        fi
        if [[ -n "$ATH12K_INCLUDE" && -d "$ATH12K_INCLUDE" && -n "$ATH12K_ARCHIVE" && -f "$ATH12K_ARCHIVE" ]]; then
            GPU_EXTRA_ARGS+=(--ath12k-include "$ATH12K_INCLUDE" --ath12k-archive "$ATH12K_ARCHIVE")
            [[ "${XY_ENABLE_AWDL:-0}" == "1" ]] && GPU_EXTRA_ARGS+=(--enable-awdl)
        elif [[ -n "$ATH12K_INCLUDE" && -z "$ATH12K_ARCHIVE" ]]; then
            echo "  NOTE: ATH12K_INCLUDE set without ATH12K_ARCHIVE; skipping Wi-Fi/AWDL objects (headers & archive must be paired)"
        fi
        [[ -n "$QBT_ARCHIVE" && -f "$QBT_ARCHIVE" ]] && GPU_EXTRA_ARGS+=(--qbt-archive "$QBT_ARCHIVE")
        python3 -B "$BOARD_REPO/package/adreno830/build_adreno830_wave80.py" \
            --tree "$TREE" \
            --unixnu "$UNIXNU_ROOT" \
            --gpu-firmware-dir "$GPU_FW_DIR" \
            --storage-archive "$STORAGE_OUT/libXuanyuanStorage.a" \
            --qbb-archive "$BB_OUT/libQcomBaseband.a" \
            "${GPU_EXTRA_ARGS[@]}" \
            --out "$GPU_OUT"
        [[ -s "$GPU_OUT/libAdreno830.late.a" ]] || die "Failed to build $GPU_OUT/libAdreno830.late.a"
    fi

    echo "=== [5c/8] Build prerequisite kernel archives (corecrypto, ArmDTPlatform, ArmCpu, libpthread) & RELEASE fileset-reference ==="
    (
        cd "$TREE"
        UNIXNU_TC="${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}"
        CLT="$UNIXNU_TC/CommandLineTools/usr"
        XCT="$UNIXNU_TC/XcodeDefault.xctoolchain/usr"
        FAKEROOT="$TREE/.cache/fakeroot"
        export PATH="$CLT/bin:$UNIXNU_TC/bin:$PATH"
        export LC_ALL="C"
        export CLT_PREFIX="$CLT"
        export XCTOOLCHAIN_PREFIX="$XCT"
        export XNU_TOOLCHAIN_BIN="$CLT/bin $XCT/bin"
        export UNIXNU_SDKROOT="$FAKEROOT"
        export UNIXNU_SDK_VERSION="27.2"
        export UNIXNU_PLATFORM_PATH="$FAKEROOT/Platforms/iPhoneOS.platform"
        export CROSS_CLANG="${UNIXNU_ARM64E_CLANG:-$UNIXNU_TC/llvm/bin/clang}"
        export DARWIN_TRIPLE="arm64e-apple-ios27.2"
        export CROSS_EXTRA_FLAGS="-mllvm -disable-atexit-based-global-dtor-lowering -fptrauth-function-pointer-type-discrimination -D__ARM_ARCH_8_2__=1 -D__ARM_ARCH_8_3__=1 -D__ARM_ARCH_8_4__=1 -D__ARM_ARCH_8_5__=1"
        export CCC_OVERRIDE_OPTIONS="# +-Wno-missing-designated-field-initializers +-Wno-unused-but-set-global"
        export UNIXNU_XNU_ARCH="arm64e"
        export UNIXNU_IOS_VERSION="27.2"
        export UNIXNU_XNU_DARWIN="25.5.0"
        export UNIXNU_XNU_VERSION="12377.121.6"
        export UNIXNU_LIBPTHREAD_COMMIT="1f4f5265b319111142f1bf3a27d4484ef5a98314"

        [[ -s "$TREE/build/corecrypto-2023/libcorecrypto_kernel_noasm.a" ]] || \
            python3 -B "$TREE/scripts/build-corecrypto-14.py"
        [[ -s "$TREE/build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a" ]] || \
            python3 -B "$TREE/scripts/build-corecrypto-14.py" --namespace
        [[ -s "$TREE/build/arm-dt-platform/libArmDTPlatform.a" ]] || \
            python3 -B "$TREE/scripts/build-arm-driver.py" ArmDTPlatform
        [[ -s "$TREE/build/armcpu/libArmCpu.a" ]] || \
            python3 -B "$TREE/scripts/build-arm-driver.py" ArmCpu
        [[ -s "$TREE/build/libpthread-kernel/libpthread_kernel.a" ]] || \
            python3 -B "$TREE/scripts/build-libpthread-kernel.py"
        FILESET_REF="$TREE/build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf"
        if [[ ! -f "$FILESET_REF" ]]; then
            FILESET_REF_ARGS=(--tree "$TREE")
            [[ "${FILESET_REF_LTO:-0}" == "1" ]] && FILESET_REF_ARGS+=(--lto)
            python3 -B "$UNIXNU_ROOT/scripts/build-fileset-release-reference.py" "${FILESET_REF_ARGS[@]}"
        fi
    )
    FILESET_REF="$TREE/build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf"
    [[ -f "$FILESET_REF" ]] || die "Missing fileset-reference kernel: $FILESET_REF"

    echo "=== [5d/8] Build libNativeLegacyDisplay.late.a (display/HID/USB/modem + merged libAdreno830.late.a) ==="
    if [[ -z "$KERNELCACHE_24B119" ]]; then
        for cand in \
            "$UNIXNU_ROOT/.cache/ipsw"/*/kernelcache*.decompressed \
            "$UNIXNU_ROOT/.cache/ipsw"/*/kernelcache* \
            "$TREE/.cache/ipsw"/*/kernelcache*; do
            if [[ -f "$cand" ]]; then
                KERNELCACHE_24B119="$cand"
                break
            fi
        done
    fi
    [[ -n "$KERNELCACHE_24B119" && -f "$KERNELCACHE_24B119" ]] || \
        die "Set KERNELCACHE_24B119=/path/to/24B119/kernelcache.decompressed (required by build-adapters.py and prelink)"

    ADAPTER_ENV=(
        "CCC_OVERRIDE_OPTIONS=# +-mgeneral-regs-only"
    )
    ADAPTER_ARGS=(
        --tree "$TREE"
        --core "$UNIXNU_ROOT"
        --cache "$KERNELCACHE_24B119"
        --native "$FILESET_REF"
    )
    if [[ -n "$GPU_OUT" && -s "$GPU_OUT/libAdreno830.late.a" ]]; then
        # Provide <ArmSmmu4K/ArmSmmu4K.h> via include-shim/ArmSmmu4K -> package/storage-ufs/smmu-4k
        ln -sfn "$BOARD_REPO/package/storage-ufs/smmu-4k" "$GPU_OUT/include-shim/ArmSmmu4K"
        ADAPTER_INCLUDES=(
            "$BOARD_REPO/package/adreno830"
            "$BOARD_REPO/package/adreno830/platform/sm8750"
            "$BOARD_REPO/package/audio-adsp"
            "$BOARD_REPO/package/storage-ufs/smmu-4k"
            "$GPU_OUT/include-shim"
            "$BOARD_REPO/kits/AdrenoPM4"
            "$BOARD_REPO/soc/sm8750/kits"
            "$BOARD_REPO/soc/sm8750/kits/Sm8750Platform"
            "$GPU_OUT/include-shim/sub"
            "$GPU_OUT/xuanyuan-gpu-inputs"
            "$BOARD_REPO/package/24b119-adapters"
            "$BOARD_REPO/kits"
        )
        [[ -n "$ATH12K_INCLUDE" && -d "$ATH12K_INCLUDE" && -n "$ATH12K_ARCHIVE" && -f "$ATH12K_ARCHIVE" ]] && \
            ADAPTER_INCLUDES+=("$ATH12K_INCLUDE")
        ADAPTER_ENV+=(
            "XY_USB_DEVICE_ENABLED=${XY_USB_DEVICE_ENABLED:-1}"
            "UNIXNU_A830_LATE_ARCHIVE=$GPU_OUT/libAdreno830.late.a"
            "UNIXNU_A830_RELOCATE_HELPER=$BOARD_REPO/scripts/relocate-data-to-klddata.py"
            "UNIXNU_A830_INCLUDE_COUNT=${#ADAPTER_INCLUDES[@]}"
        )
        for idx in "${!ADAPTER_INCLUDES[@]}"; do
            ADAPTER_ENV+=("UNIXNU_A830_INCLUDE_${idx}=${ADAPTER_INCLUDES[$idx]}")
        done
        ADAPTER_ARGS+=(--qbb-include "$BOARD_REPO/package/qcom-baseband/baseband")
        [[ -n "$QBT_INCLUDE" && -d "$QBT_INCLUDE" ]] && ADAPTER_ARGS+=(--qbt-include "$QBT_INCLUDE")
    else
        ADAPTER_ENV+=("XY_USB_DEVICE_ENABLED=0")
    fi
    env "${ADAPTER_ENV[@]}" python3 -B "$BOARD_REPO/package/24b119-adapters/build-adapters.py" "${ADAPTER_ARGS[@]}"
    [[ -s "$TREE/build/native-legacy-display/libNativeLegacyDisplay.late.a" ]] || \
        die "Failed to build $TREE/build/native-legacy-display/libNativeLegacyDisplay.late.a"

    echo "=== [6/8] Link XNU 12377 kernel, run two-pass 24B119 prelink (44 components) & build payload ==="
    (
        cd "$UNIXNU_ROOT"
        # Pass --data-ramdisk to `build kernel` first so runtime.bind_seed() binds
        # CONFIG_XNU_OWNER_DATA_VOLUME_UUID to SCRATCH_DATA_IMG, and XY_STORAGE_ARCHIVE
        # replaces the defconfig placeholder path with the freshly built libXuanyuanStorage.a.
        # --skip-prelink lets scripts/prelink_wave80_24b119.py perform the verified 2-pass
        # IONetworkingFamily + USB Device prelink cleanly against the patched XnuPrelink kit.
        XY_STORAGE_ARCHIVE="$STORAGE_OUT/libXuanyuanStorage.a" \
        ./unixnu build kernel \
            --skip-prelink \
            "${UNIXNU_COMMON_ARGS[@]}" \
            --data-ramdisk "$SCRATCH_DATA_IMG"
    )
    PRELINK_EXTRA=(--wdt-seconds "$WDT_SECONDS")
    [[ -z "$GPU_OUT" ]] && PRELINK_EXTRA+=(--no-usb-device)
    [[ "${XY_PERMANENT:-0}" == "1" ]] && PRELINK_EXTRA+=(--permanent)
    python3 -B "$BOARD_REPO/scripts/prelink_wave80_24b119.py" \
        --core "$UNIXNU_ROOT" \
        --cache "$KERNELCACHE_24B119" \
        --kernel "$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf" \
        --fileset-reference "$FILESET_REF" \
        --output "$WORK_DIR/kernel/kernel.macho" \
        "${PRELINK_EXTRA[@]}"
    (
        cd "$UNIXNU_ROOT"
        ./unixnu build payload \
            "${UNIXNU_COMMON_ARGS[@]}" \
            "${PAYLOAD_ARGS[@]}"
    )
fi

echo "=== [7/8] Verify FP_ARITH=0 on Wave 80 kernel/storage/baseband objects & patch ADT to 12 GiB ==="
if [[ -z "$PREBUILT_KERNEL" ]]; then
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
fi

STAGE_DIR="$OUT_DIR/stage"
rm -rf -- "$STAGE_DIR"
mkdir -p -- "$STAGE_DIR/Drivers"

PAYLOAD_IMG="${PAYLOAD_IMG:-$WORK_DIR/payload/payload.img}"
if [[ -n "${PAYLOAD_SRC:-}" && -d "${PAYLOAD_SRC:-}" ]]; then
    for artifact in kernel.macho kernel.macho.adt; do
        [[ -f "$PAYLOAD_SRC/$artifact" ]] || die "Missing payload artifact $PAYLOAD_SRC/$artifact"
        cp -f "$PAYLOAD_SRC/$artifact" "$STAGE_DIR/$artifact"
    done
    for opt in kernel.macho.trustcache kernel.macho.gpuaddon kernel.macho.vroot BOOTAA64.EFI scratch-data.img; do
        [[ -f "$PAYLOAD_SRC/$opt" ]] && cp -f "$PAYLOAD_SRC/$opt" "$STAGE_DIR/$opt"
    done
elif [[ -f "$PAYLOAD_IMG" ]]; then
    # unixnu build payload writes a reproducible FAT volume at $WORK_DIR/payload/payload.img
    # and removes its temporary stage directory; extract built payloads cleanly via mtools.
    for artifact in kernel.macho kernel.macho.adt; do
        mcopy -n -i "$PAYLOAD_IMG" "::/EFI/UniXNU/Payloads/$artifact" "$STAGE_DIR/$artifact" || \
            die "Missing $artifact inside $PAYLOAD_IMG"
    done
    for opt in kernel.macho.trustcache kernel.macho.gpuaddon kernel.macho.vroot scratch-data.img; do
        if mdir -b -i "$PAYLOAD_IMG" "::/EFI/UniXNU/Payloads/$opt" >/dev/null 2>&1; then
            mcopy -n -i "$PAYLOAD_IMG" "::/EFI/UniXNU/Payloads/$opt" "$STAGE_DIR/$opt"
        fi
    done
else
    die "Missing built payload image $PAYLOAD_IMG (or set PAYLOAD_SRC=/path/to/payload-dir)"
fi
[[ ! -f "$STAGE_DIR/scratch-data.img" && -f "$SCRATCH_DATA_IMG" ]] && cp -f "$SCRATCH_DATA_IMG" "$STAGE_DIR/scratch-data.img"

# Optional standalone UEFI fallback loader from a local build.
if [[ -n "$BOOTAA64_EFI" ]]; then
    [[ -s "$BOOTAA64_EFI" ]] || die "BOOTAA64_EFI does not exist or is empty: $BOOTAA64_EFI"
    cp -f "$BOOTAA64_EFI" "$STAGE_DIR/BOOTAA64.EFI"
elif [[ ! -s "$STAGE_DIR/BOOTAA64.EFI" ]]; then
    echo "NOTE: standalone EFI/BOOT/BOOTAA64.EFI absent; firmware must supply UniXNU."
fi

# Patch ADT cleanly from the newly built payload ADT (zero dependency on prior ESPs)
cp -f "$STAGE_DIR/kernel.macho.adt" "$STAGE_DIR/kernel.macho.adt.boot146.orig"
WIFI_MAC_ADDR="$WIFI_MAC_ADDR" PYTHONPATH="$BOARD_REPO/scripts" python3 -B "$BOARD_REPO/scripts/patch_adt_wave80.py" "$STAGE_DIR/kernel.macho.adt"
rm -f "$STAGE_DIR/kernel.macho.adt.boot146.orig"

# Build or import 16 GiB Drivers/DarwinBoot.efi
if [[ -n "$DARWINBOOT_EFI" && -f "$DARWINBOOT_EFI" ]]; then
    cp -f "$DARWINBOOT_EFI" "$STAGE_DIR/Drivers/DarwinBoot.efi"
elif [[ -n "$UEFI_DEVICE" && -d "$UEFI_DEVICE" ]]; then
    python3 -B "$BOARD_REPO/scripts/build_darwinboot_wave80.py" \
        --uefi-dir "$UEFI_DEVICE" \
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

printf '24B119 DarwinBoot loaded the tested iPhone19,7 kernel and ADT\n' > "$STAGE_DIR/checkpoint.txt"
[[ -f "$STAGE_DIR/BOOTAA64.EFI" ]] && mcopy -i "$ESP" "$STAGE_DIR/BOOTAA64.EFI" ::/EFI/BOOT/BOOTAA64.EFI
mcopy -i "$ESP" "$STAGE_DIR/unixnu.toml" ::/EFI/UniXNU/unixnu.toml
mcopy -i "$ESP" "$STAGE_DIR/checkpoint.txt" ::/EFI/UniXNU/checkpoint.txt
for f in kernel.macho kernel.macho.adt kernel.macho.trustcache kernel.macho.gpuaddon kernel.macho.vroot scratch-data.img; do
    if [[ -f "$STAGE_DIR/$f" ]]; then
        mcopy -i "$ESP" "$STAGE_DIR/$f" "::/EFI/UniXNU/Payloads/$f"
    fi
done
if [[ -f "$STAGE_DIR/Drivers/DarwinBoot.efi" ]]; then
    mcopy -i "$ESP" "$STAGE_DIR/Drivers/DarwinBoot.efi" ::/EFI/UniXNU/Drivers/DarwinBoot.efi
fi

sha256sum "$ESP"
echo "CLEAN_ROOM_WAVE80_12G_BUILD_COMPLETE -> $ESP"
