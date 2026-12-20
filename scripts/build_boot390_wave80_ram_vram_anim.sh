#!/usr/bin/env bash
set -euo pipefail

BOOT_TAG="boot390"
echo "Boot 390 Wave 80 RAM, VRAM and animation tuning"

BASE=/root/work/xuanyuan-24B119
export XY_USB_DEVICE_ENABLED=1
ROOT="$BASE/UniXNU-upstream"
METAL_HOST=/root/work/xuanyuan-v38-irq-v44/metal-userspace
WINDOWS_WORK=/mnt/d/unixnu/work-24B119
export XY_ADAPTERS_DIR="$WINDOWS_WORK/adapters-24B119-wave79c"
WAVE80_SRC="$WINDOWS_WORK/wave80-boot390-src"
ISOLATED="$BASE/boot390-isolated"
OUT="$WINDOWS_WORK/work-boot390/release/phase3-anim-boot390"
TREE="$BASE/out-xuanyuan-unified/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree"
XNU_OBJ="$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
KERNEL_FRAMEWORK="$TREE/.cache/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A"
BUNDLE="$BASE/gpu-24B119-wave79c/NativeAdrenoMetal.bundle"
CACHE="$BASE/shader-cache-wave71-clean"
WAVE71_XNU_LOCD_PATCH="$BASE/wave71-xnu-patches/wave71-xnu-locationd-state-deadlock.patch"
WAVE75_XNU_LAUNCHD_PATCH="/root/work/xuanyuan-24B119/wave75-xnu-patches/wave75-xnu-launchd-fairplay-disable.patch"
WAVE74_XNU_DYLD_PAGER_PATCH="$BASE/wave74-xnu-patches/wave74-xnu-dyld-pager-src-release.patch"
STAGE_BASELINE="$BASE/stage-24B119-unified"
WDT_SECONDS=780
XNU_WORK="$TREE/.cache/xnu-work"
XNU_SOURCE="$XNU_WORK/bsd/kern/kern_exec.c"
XNU_EXEC_OBJ="$XNU_OBJ/bsd/DEVELOPMENT/kern_exec.o"
XNU_DYLD_PAGER_SOURCE="$XNU_WORK/osfmk/vm/vm_dyld_pager.c"
XNU_DYLD_PAGER_OBJ="$XNU_OBJ/osfmk/DEVELOPMENT/vm_dyld_pager.o"
XNU_PATCH_LIST="$TREE/../xnu-patches.list"
XNU_SERIES="$ROOT/profiles/os/ios-27.2-24B119/patches/xnu/series"
XNU_WAVE79_PATCHES=(
    zzzz-24B119-wave79-system-shader-cache.patch
    zzzz-24B119-wave79-swapin-io-priority.patch
)
XNU_BT_PATCH_NAME=zzzz-24B119-phase3-bluetooth-runtime.patch
XNU_BT_PATCH="${XNU_SERIES%/*}/$XNU_BT_PATCH_NAME"
XNU_BB_PATCH_NAME=zzzz-24B119-phase3-baseband-runtime.patch
XNU_BB_PATCH="${XNU_SERIES%/*}/$XNU_BB_PATCH_NAME"
XNU_ZONE_VA_PATCH_NAME=zzzz-24B119-phase3-4k-zone-va-budget.patch
XNU_ZONE_VA_PATCH="${XNU_SERIES%/*}/$XNU_ZONE_VA_PATCH_NAME"
XNU_ZONE_VA_SOURCE="$XNU_WORK/osfmk/kern/zalloc.c"
XNU_ZONE_VA_OBJ="$XNU_OBJ/osfmk/DEVELOPMENT/zalloc.o"
XNU_INTMASK_PATCH_NAME=zzzz-24B119-phase3-interrupt-masked-timeout.patch
XNU_INTMASK_PATCH="${XNU_SERIES%/*}/$XNU_INTMASK_PATCH_NAME"
XNU_INTMASK_SOURCE="$XNU_WORK/osfmk/arm/arm_init.c"
XNU_COLDBOOT_TIMEOUT_PATCH_NAME=zzzz-24B119-phase3-coldboot-lock-timeouts.patch
XNU_COLDBOOT_TIMEOUT_PATCH="${XNU_SERIES%/*}/$XNU_COLDBOOT_TIMEOUT_PATCH_NAME"
XNU_INTMASK_TRACE_PATCH_NAME=zzzz-24B119-phase3-interrupt-masked-trace-mode.patch
XNU_INTMASK_TRACE_PATCH="${XNU_SERIES%/*}/$XNU_INTMASK_TRACE_PATCH_NAME"
XNU_IRIS_PATCH_NAME=zzzz-24B119-phase3-iris-videodecoder.patch
XNU_IRIS_PATCH="${XNU_SERIES%/*}/$XNU_IRIS_PATCH_NAME"
XNU_MACHINE_ROUTINES_SOURCE="$XNU_WORK/osfmk/arm64/machine_routines.c"
XNU_SKYWALK_PATCH_NAME=zzzz-24B119-phase3-skywalk-traffic-rule-null-guard.patch
XNU_SKYWALK_PATCH="${XNU_SERIES%/*}/$XNU_SKYWALK_PATCH_NAME"
XNU_SKYWALK_SOURCE_DIR="$XNU_WORK/bsd/skywalk/nexus"
XNU_SKYWALK_OBJ_DIR="$XNU_OBJ/bsd/DEVELOPMENT"
XNU_NATIVE_KERNEL="$XNU_OBJ/mach.development.bcm2837.unstripped.noctf"

compile_autotest() {
    local sdk="$METAL_HOST/sdk-source/iPhoneOS17.5.sdk"
    local clang="$BASE/clang-ptrauth/build/bin/clang"
    "$clang" --target=arm64e-apple-ios17.0 -isysroot "$sdk" \
        -fobjc-arc -O2 -Wall -Wextra -Wno-unused-function -Werror \
        -DXY_AWDL_ENABLED=1 -DXY_GAME_BENCH_ENABLED=1 -DXY_SETTINGS_SWITCHES_TEST=1 -DBOOT_WDT_SECONDS="$WDT_SECONDS" -I "$BASE/iris-assets-24B119" \
        -DXY_WAVE73B_TESTS=1 -DXY_WAVE74A_TESTS=1 -DXY_WAVE74B_TESTS=1 -DXY_WAVE74C_TESTS=1 -DBOOT_ENABLE_LIVE_SMS_SEND=0 -I "$BASE/audio-24B119-wave73-src" \
        -c "$WINDOWS_WORK/autotest_boot390.m" -o "$1"
}

# Compile the autotest, AppSync bridges and GNSS daemon in a scratch directory.
preflight_autotest() (
    local sdk="$METAL_HOST/sdk-source/iPhoneOS17.5.sdk"
    local clang="$BASE/clang-ptrauth/build/bin/clang"
    local ld64=/root/work/xuanyuan-24A446/tmp/cctools-tapi-work/ld64/src/ld/ld
    local scratch
    scratch="$(mktemp -d "${BUILD_OUT:-${TMPDIR:-/tmp}}/.${BOOT_TAG}-autotest.XXXXXX")"
    trap 'rm -r -- "$scratch"' EXIT
    compile_autotest "$scratch/unixnu-autotest.o"
    "$clang" --target=arm64e-apple-ios17.0 -isysroot "$sdk" \
        -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter -Werror \
        -I "$BASE/audio-24B119-wave73-src" \
        -c "$WINDOWS_WORK/SensorsBridge_wave77.m" -o "$scratch/SensorsBridge_wave73.o"
    "$clang" --target=arm64e-apple-ios17.0 -isysroot "$sdk" \
        -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter -Werror \
        -I "$BASE/audio-24B119-wave73-src" \
        -c "$WINDOWS_WORK/TorchBridge_wave73.m" -o "$scratch/TorchBridge_wave73.o"
    "$ld64" -arch arm64e -platform_version ios 17.0 17.5 -fatal_warnings \
        -syslibroot "$sdk" -framework Foundation -framework CoreFoundation \
        -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOKit -framework CoreLocation -framework CoreGraphics \
        -lobjc -lSystem "$scratch/unixnu-autotest.o" -o "$scratch/unixnu-autotest.unsigned"
    "$clang" --target=arm64e-apple-ios17.0 -isysroot "$sdk" \
        -O2 -fvisibility=hidden -Wall -Wextra -Werror -I "$BASE/iris-24B119-src" \
        -c "$WINDOWS_WORK/XuanyuanIrisVTPlugin.c" -o "$scratch/XuanyuanIrisVTPlugin.o"
    "$ld64" -dylib -arch arm64e -platform_version ios 17.0 17.5 -fatal_warnings \
        -syslibroot "$sdk" -install_name /System/Library/VideoDecoders/H8.videodecoder \
        -exported_symbol _H8Register -framework CoreFoundation -framework CoreMedia \
        -framework CoreVideo -framework VideoToolbox -framework IOKit -lSystem \
        "$scratch/XuanyuanIrisVTPlugin.o" -o "$scratch/H8.videodecoder"
    "$clang" --target=arm64e-apple-ios17.0 -isysroot "$sdk" \
        -fobjc-arc -O2 -Wall -Wextra -Werror \
        -c "$WAVE80_SRC/xuanyuan_gnssd_wave79.m" -o "$scratch/xuanyuan-gnssd.o"
    "$ld64" -arch arm64e -platform_version ios 17.0 17.5 -fatal_warnings \
        -syslibroot "$sdk" -framework Foundation -framework CoreFoundation \
        -framework CoreLocation -lobjc -lSystem "$scratch/xuanyuan-gnssd.o" -o "$scratch/xuanyuan-gnssd.unsigned"
    file "$scratch/unixnu-autotest.unsigned" "$scratch/H8.videodecoder" "$scratch/xuanyuan-gnssd.unsigned"
    echo "AUTOTEST_PREFLIGHT_OK_$BOOT_TAG"
)

if [[ ! -s "$WAVE75_XNU_LAUNCHD_PATCH" ]]; then
    echo "ERROR: missing Wave 75 XNU patch $WAVE75_XNU_LAUNCHD_PATCH" >&2
    exit 1
fi

if [[ "$#" == 1 && "$1" == --preflight-only ]]; then
    scratch="$(mktemp -d -t "${BOOT_TAG}-autotest.XXXXXX")"
    trap 'rm -r -- "$scratch"' EXIT
    compile_autotest "$scratch/unixnu-autotest.o"
    echo "AUTOTEST_PREFLIGHT_OK_$BOOT_TAG"
    exit 0
fi

if [[ "$#" == 1 && "$1" == --autotest-preflight ]]; then
    preflight_autotest
    exit 0
fi

if [[ "$#" != 0 ]]; then
    echo "Usage: $0 [--preflight-only | --autotest-preflight]" >&2
    exit 2
fi

if [[ "$(realpath -m -- "$OUT")" != "$OUT" ]]; then
    echo "ERROR: expected a direct output path at $OUT" >&2
    exit 1
fi
if [[ "${XY_BOOT390_ISOLATED:-}" != 1 ]]; then
    printf 'XY_BOOT390_ISOLATED=1 is required\n' >&2
    exit 1
fi
if [[ ! "$ROOT" -ef "$ISOLATED/UniXNU-upstream" ||
      ! "$BASE/UniXNU" -ef "$ISOLATED/UniXNU" ||
      ! "$BASE/out-xuanyuan-unified" -ef "$ISOLATED/out-xuanyuan-unified" ]]; then
    printf 'Boot 390 isolated source and build mounts are required\n' >&2
    exit 1
fi
if [[ -e "$OUT" || -L "$OUT" ]]; then
    printf 'refusing to reuse existing OUT: %s\n' "$OUT" >&2
    exit 1
fi
mkdir -p -- "${OUT%/*}"
mkdir -- "$OUT"
BUILD_OUT="$(mktemp -d "$OUT/.build.XXXXXX")"
trap 'rm -rf -- "$BUILD_OUT"' EXIT
export PYTHONPYCACHEPREFIX="$BUILD_OUT/pycache"

sha256sum -- "$WINDOWS_WORK/phase3-anim-boot263/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot268/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot284/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot292/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot293/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot294/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot295/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot296/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot297/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot298/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot299/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot300/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot301/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot302/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot303/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot304/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot305/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot306/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot307/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot308/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot309/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot310/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot311/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot312/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot313/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot314/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot315/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot316/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot317/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot318/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot319/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot320/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot321/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot322/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot323/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot324/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot325/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot326/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot327/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot329/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot330/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot331/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot332/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot333/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot334/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot335/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot336/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot337/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot338/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot339/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot340/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot341/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot342/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot343/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot344/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot345/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot346/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot347/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot348/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot349/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot351/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot352/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot353/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot354/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot355/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot356/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot357/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot358/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot359/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot360/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot361/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot362/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot363/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot364/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot365/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot366/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot367/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot368/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot369/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot370/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot371/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot372/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot373/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot374/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot375/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot376/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot377/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot378/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot379/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot380/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot381/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot382/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot383/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot384/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot385/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot386/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot387/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot388/esp.img" \
    "$WINDOWS_WORK/phase3-anim-boot389/esp.img" > "$BUILD_OUT/baseline-esp.sha256"
preflight_autotest

# Keep payload and ADT writes in the Boot 390 scratch stage.
STAGE="$BUILD_OUT/stage"
mkdir -- "$STAGE"
cp -a --reflink=auto -- "$STAGE_BASELINE/." "$STAGE/"
export XY_WAVE74_STAGE="$STAGE"
export XY_WAVE74_A830_OUT="$BASE/boot390-isolated/release/a830-24B119-$BOOT_TAG-out"
export XY_WAVE74_APPSYNC_STAGE="$BASE/boot390-isolated/release/appsync-24B119-$BOOT_TAG"
if [[ -e "$XY_WAVE74_A830_OUT" || -L "$XY_WAVE74_A830_OUT" ]]; then
    printf 'refusing to reuse existing A830 output: %s\n' "$XY_WAVE74_A830_OUT" >&2
    exit 1
fi
if [[ -e "$XY_WAVE74_APPSYNC_STAGE" || -L "$XY_WAVE74_APPSYNC_STAGE" ]]; then
    printf 'refusing to reuse existing AppSync output: %s\n' "$XY_WAVE74_APPSYNC_STAGE" >&2
    exit 1
fi
export XY_WAVE74B_TESTS=1

build_boot_from_stage() {
    python3 "$WINDOWS_WORK/build_boot_wave74.py" --stage "$STAGE" "$@"
}


for cache_dir in "$CACHE/ir3" "$CACHE/runtime-96a6143a781529e5b7ee6b7050b99d16"; do
    if [[ ! -d "$cache_dir" || -z "$(find "$cache_dir" -type f -size +0c -print -quit)" ]]; then
        echo "ERROR: missing or empty Wave 71 shader cache directory $cache_dir" >&2
        exit 1
    fi
done

for runtime_patch in "$XNU_BT_PATCH" "$XNU_BB_PATCH"; do
    patch_name="${runtime_patch##*/}"
    if [[ ! -s "$runtime_patch" || "$(grep -Fxc -- "$patch_name" "$XNU_SERIES" || true)" != 1 ]]; then
        echo "ERROR: expected one $patch_name entry in $XNU_SERIES" >&2
        exit 1
    fi
done
if ! awk -v bt="$XNU_BT_PATCH_NAME" -v bb="$XNU_BB_PATCH_NAME" '
    previous == bt && $0 == bb { found = 1 }
    { previous = $0 }
    END { exit !found }
' "$XNU_SERIES"; then
    echo "ERROR: expected $XNU_BB_PATCH_NAME immediately after $XNU_BT_PATCH_NAME" >&2
    exit 1
fi
if [[ ! -s "$XNU_ZONE_VA_PATCH" ]] || ! awk -v bb="$XNU_BB_PATCH_NAME" -v zone="$XNU_ZONE_VA_PATCH_NAME" '
    { entry = $0; gsub(/^[[:space:]]+|[[:space:]]+$/, "", entry) }
    entry == zone { count++; follows_baseband = (previous == bb) }
    { previous = entry }
    END { exit !(count == 1 && follows_baseband) }
' "$XNU_SERIES"; then
    echo "ERROR: expected one $XNU_ZONE_VA_PATCH_NAME entry immediately after $XNU_BB_PATCH_NAME in $XNU_SERIES" >&2
    exit 1
fi
if [[ ! -s "$XNU_INTMASK_PATCH" ]] || ! awk -v zone="$XNU_ZONE_VA_PATCH_NAME" -v intmask="$XNU_INTMASK_PATCH_NAME" '
    { entry = $0; gsub(/^[[:space:]]+|[[:space:]]+$/, "", entry) }
    entry == intmask { count++; follows_zone = (previous == zone) }
    { previous = entry }
    END { exit !(count == 1 && follows_zone) }
' "$XNU_SERIES"; then
    echo "ERROR: expected one $XNU_INTMASK_PATCH_NAME entry immediately after $XNU_ZONE_VA_PATCH_NAME in $XNU_SERIES" >&2
    exit 1
fi

if [[ ! -s "$XNU_SKYWALK_PATCH" ]] || ! awk -v skywalk="$XNU_SKYWALK_PATCH_NAME" '
    { entry = $0; gsub(/^[[:space:]]+|[[:space:]]+$/, "", entry) }
    !entry || entry ~ /^#/ { next }
    entry == skywalk { count++ }
    END { exit !(count == 1) }
' "$XNU_SERIES"; then
    echo "ERROR: expected one $XNU_SKYWALK_PATCH_NAME entry in $XNU_SERIES" >&2
    exit 1
fi
if [[ ! -s "$XNU_COLDBOOT_TIMEOUT_PATCH" ]] || ! awk -v coldboot="$XNU_COLDBOOT_TIMEOUT_PATCH_NAME" '
    { entry = $0; gsub(/^[[:space:]]+|[[:space:]]+$/, "", entry) }
    !entry || entry ~ /^#/ { next }
    entry == coldboot { count++ }
    END { exit !(count == 1) }
' "$XNU_SERIES"; then
    echo "ERROR: expected one $XNU_COLDBOOT_TIMEOUT_PATCH_NAME entry in $XNU_SERIES" >&2
    exit 1
fi
if [[ ! -s "$XNU_INTMASK_TRACE_PATCH" || ! -s "$XNU_IRIS_PATCH" ]] ||
    ! awk -v trace="$XNU_INTMASK_TRACE_PATCH_NAME" -v iris="$XNU_IRIS_PATCH_NAME" '
        { entry = $0; gsub(/^[[:space:]]+|[[:space:]]+$/, "", entry) }
        !entry || entry ~ /^#/ { next }
        entry == trace { traces++ }
        entry == iris { irises++ }
        { previous = last; last = entry }
        END { exit !(traces == 1 && irises == 1 && previous == trace && last == iris) }
    ' "$XNU_SERIES"; then
    echo "ERROR: expected $XNU_INTMASK_TRACE_PATCH_NAME and $XNU_IRIS_PATCH_NAME at the end of $XNU_SERIES" >&2
    exit 1
fi

if [[ ! -s "$WAVE71_XNU_LOCD_PATCH" ]]; then
    echo "ERROR: missing Wave 71 XNU patch $WAVE71_XNU_LOCD_PATCH" >&2
    exit 1
fi
if [[ ! -s "$WAVE74_XNU_DYLD_PAGER_PATCH" ]]; then
    echo "ERROR: missing Wave 74 XNU patch $WAVE74_XNU_DYLD_PAGER_PATCH" >&2
    exit 1
fi

# Refresh the configured XNU patch series before applying the local patches.
# A later input refresh can recreate xnu-work using only the configured series.
python3 -m py_compile "$WINDOWS_WORK/build_boot_wave74.py"
build_boot_from_stage --out-dir "$BUILD_OUT" --bootstrap-only

if [[ ! -f "$TREE/../.config" || ! -s "$XNU_SOURCE" || ! -s "$XNU_PATCH_LIST" ||
      ! -s "$XNU_ZONE_VA_SOURCE" || ! -s "$XNU_INTMASK_SOURCE" || ! -s "$XNU_MACHINE_ROUTINES_SOURCE" ||
      ! -s "$XNU_SKYWALK_SOURCE_DIR/nexus_traffic_rule_inet.c" ||
      ! -s "$XNU_SKYWALK_SOURCE_DIR/nexus_traffic_rule_eth.c" ||
      ! -s "$XNU_OBJ/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json" ||
      ! -s "$XNU_OBJ/osfmk/DEVELOPMENT/startup.o.json" ||
      ! -s "$XNU_OBJ/link.filelist" ||
      ( ! -s "$KERNEL_FRAMEWORK/Headers/kern/clock.h" &&
        ! -s "$KERNEL_FRAMEWORK/PrivateHeaders/kern/clock.h" ) ]]; then
    echo "ERROR: incomplete XNU source or build inputs after bootstrap under $TREE" >&2
    exit 1
fi

# Replay the earlier patches on just kern_exec.c for preflight. The warm XNU
# cache may still hold Boot 149's baseband patch until the build refreshes it.
verify_runtime_patches() (
    local require_applied="$1" scratch runtime_patch
    local shader_cache_patch="$WAVE80_SRC/xnu-patches/zzzz-24B119-wave79-system-shader-cache.patch"
    scratch="$(mktemp -d)"
    trap 'rm -r -- "$scratch"' EXIT

    if [[ "$require_applied" == 1 ]]; then
        install -D -- "$XNU_SOURCE" "$scratch/bsd/kern/kern_exec.c"
        if patch --dry-run --force --fuzz=0 -R -p1 -d "$scratch" < "$shader_cache_patch" >/dev/null; then
            patch --force --fuzz=0 -R -p1 -d "$scratch" < "$shader_cache_patch"
        fi
        if patch --dry-run --force --fuzz=0 -R -p1 -d "$scratch" < "$WAVE75_XNU_LAUNCHD_PATCH" >/dev/null; then
            patch --force --fuzz=0 -R -p1 -d "$scratch" < "$WAVE75_XNU_LAUNCHD_PATCH"
        fi
        patch --force --fuzz=0 -R -p1 -d "$scratch" < "$WAVE71_XNU_LOCD_PATCH"
        patch --force --fuzz=0 -R -p1 -d "$scratch" < "$XNU_IRIS_PATCH"
        patch --force --fuzz=0 -R -p1 -d "$scratch" < "$XNU_BB_PATCH"
    else
        mkdir -p "$scratch/bsd/kern"
        git -C "$XNU_WORK" show HEAD:bsd/kern/kern_exec.c > "$scratch/bsd/kern/kern_exec.c"
        while IFS= read -r runtime_patch; do
            git -C "$scratch" apply --include=bsd/kern/kern_exec.c "$runtime_patch"
            if [[ "$runtime_patch" == "$XNU_BT_PATCH" ]]; then
                break
            fi
        done < "$XNU_PATCH_LIST"
    fi
    patch --dry-run --force --fuzz=0 -R -p1 -d "$scratch" < "$XNU_BT_PATCH"
    patch --dry-run --force --fuzz=0 -p1 -d "$scratch" < "$XNU_BB_PATCH"
)
verify_runtime_patches 0
if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_IRIS_PATCH" >/dev/null; then
    echo "Verified $XNU_IRIS_PATCH_NAME is already applied to $XNU_SOURCE"
else
    patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_IRIS_PATCH"
fi

if patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_ZONE_VA_PATCH" >/dev/null; then
    echo "Verified $XNU_ZONE_VA_PATCH_NAME applies to $XNU_ZONE_VA_SOURCE"
elif patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_ZONE_VA_PATCH"; then
    echo "Verified $XNU_ZONE_VA_PATCH_NAME is already applied to $XNU_ZONE_VA_SOURCE"
else
    echo "ERROR: $XNU_ZONE_VA_PATCH_NAME neither applies to nor reverses on $XNU_ZONE_VA_SOURCE" >&2
    exit 1
fi

apply_interrupt_masked_timeout() {
    local legacy_define legacy_patch
    if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_INTMASK_PATCH" >/dev/null; then
        echo "Verified $XNU_INTMASK_PATCH_NAME is already applied to $XNU_INTMASK_SOURCE"
        return
    fi
    if patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_INTMASK_PATCH" >/dev/null; then
        patch --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_INTMASK_PATCH"
        return
    fi

    # Migrate the iPhoneOS definition in a warm tree using the current patch context.
    legacy_define="$(awk '
        /^#if XNU_PLATFORM_iPhoneOS$/ && getline > 0 &&
            /^#define DEFAULT_INTERRUPT_MASKED_TIMEOUT[[:blank:]]+0x(927c00|d0000)([[:blank:]]|$)/ { print }
    ' "$XNU_INTMASK_SOURCE")"
    if [[ -z "$legacy_define" || "$legacy_define" == *$'\n'* ]]; then
        echo "ERROR: unexpected iPhoneOS timeout in $XNU_INTMASK_SOURCE" >&2
        return 1
    fi
    legacy_patch="$(awk -v define="$legacy_define" '
        /^-#define DEFAULT_INTERRUPT_MASKED_TIMEOUT / { $0 = "-" define }
        { print }
    ' "$XNU_INTMASK_PATCH")"
    patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" <<< "$legacy_patch"
    patch --force --fuzz=0 -p1 -d "$XNU_WORK" <<< "$legacy_patch"
}
if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_SKYWALK_PATCH" >/dev/null; then
    echo "Verified $XNU_SKYWALK_PATCH_NAME is already applied to $XNU_WORK"
elif patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_SKYWALK_PATCH"; then
    patch --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_SKYWALK_PATCH"
else
    echo "ERROR: $XNU_SKYWALK_PATCH_NAME neither applies to nor reverses on $XNU_WORK" >&2
    exit 1
fi
patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_SKYWALK_PATCH"

if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_COLDBOOT_TIMEOUT_PATCH" >/dev/null; then
    echo "Verified $XNU_COLDBOOT_TIMEOUT_PATCH_NAME is already applied to $XNU_WORK"
else
    apply_interrupt_masked_timeout
    patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_INTMASK_PATCH"
    patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_COLDBOOT_TIMEOUT_PATCH"
    patch --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_COLDBOOT_TIMEOUT_PATCH"
fi

if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_INTMASK_TRACE_PATCH" >/dev/null; then
    echo "Verified $XNU_INTMASK_TRACE_PATCH_NAME is already applied to $XNU_INTMASK_SOURCE"
else
    patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_INTMASK_TRACE_PATCH"
    patch --force --fuzz=0 -p1 -d "$XNU_WORK" < "$XNU_INTMASK_TRACE_PATCH"
fi

# Verify the exact TOML delta from the Boot 389 ESP before staging it.
python3 - "$WAVE80_SRC/unixnu.toml" "$WINDOWS_WORK/phase3-anim-boot389/esp.img" <<'PY_TOML'
from pathlib import Path
import subprocess
import sys
import tomllib

source, baseline = sys.argv[1:]
expected = subprocess.check_output(["mtype", "-i", baseline, "::/EFI/UniXNU/unixnu.toml"])
for old, new in ((b"xy-ufs-cache=1024", b"xy-ufs-cache=1536"), (b"xpool=768", b"xpool=2048")):
    if expected.count(old) != 1:
        raise SystemExit(f"ERROR: expected exactly one {old!r} in Boot 389 unixnu.toml")
    expected = expected.replace(old, new, 1)
actual = Path(source).read_bytes()
if actual != expected:
    raise SystemExit("ERROR: Wave 80 unixnu.toml has unexpected changes from Boot 389")
cfg = tomllib.loads(actual.decode("utf-8"))
args, = (entry["args"] for entry in cfg["entry"] if entry["id"] == cfg["boot"]["default"])
args_bytes = args.encode("ascii")
if len(args_bytes) != 1022:
    raise SystemExit("ERROR: expected 1022 ASCII boot argument bytes")
print(f"Verified Wave 80 unixnu.toml against Boot 389 ({len(args_bytes)} ASCII argument bytes)")
PY_TOML
cp -- "$WAVE80_SRC/unixnu.toml" "$STAGE/unixnu.toml"

# Build Wave 80 storage and reuse the verified Wi-Fi, Bluetooth and baseband inputs.
export XY_STORAGE_ARCHIVE="$BUILD_OUT/storage-runtime/libXuanyuanStorage.a"
python3 - "$WINDOWS_WORK/build_storage_wave80.py" "$BUILD_OUT" <<'PY_STORAGE'
from pathlib import Path
import runpy
import sys

script, work = sys.argv[1:]
scratch = Path(work).resolve()
main = runpy.run_path(script)["main"]
main.__globals__.update(SRC=scratch / "storage-src", OUT=scratch / "storage-runtime")
main()
PY_STORAGE
export XY_ATH12K_ARCHIVE="$BASE/ath12k-24B119-wave70/libAth12kWifi.a"
export XY_ATH12K_INCLUDE="$BASE/ath12k-24B119-wave69/Ath12kWifi/include"
export XY_QBT_ARCHIVE="$BASE/bt-24B119-wave69/libQcaBluetooth.a"
export XY_QBT_INCLUDE="$BASE/qbt-24B119-wave69/include"
export XY_BT_OUT="$BASE/bt-24B119-wave69"
export XY_ENABLE_AWDL=1
export XY_QBB_ARCHIVE="$BASE/bb-24B119-wave77/libQcomBaseband.a"
export XY_QBB_INCLUDE="$BASE/bb-src-wave77/QcomBaseband/baseband"

for archive in "$XY_STORAGE_ARCHIVE" "$XY_ATH12K_ARCHIVE" "$XY_QBT_ARCHIVE" "$XY_QBB_ARCHIVE"; do
    [[ -s "$archive" ]] || { echo "ERROR: missing prepared archive $archive" >&2; exit 1; }
done

python3 -m py_compile "$WINDOWS_WORK/build_a830_wave80_boot390.py"
# Supply the edited display translation unit through the Boot 390 scratch overlay.
python3 - "$WINDOWS_WORK/build_a830_wave80_boot390.py" "$ROOT" "$BUILD_OUT/core" \
    "$BASE/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp" <<'PY_A830'
from pathlib import Path
import runpy
import sys

builder, upstream, core, display = map(Path, sys.argv[1:])
gop = core / "drivers/GopFramebuffer"
gop.mkdir(parents=True)
for entry in upstream.iterdir():
    if entry.name not in {"drivers", ".git"}:
        (core / entry.name).symlink_to(entry)
for entry in (upstream / "drivers").iterdir():
    if entry.name != "GopFramebuffer":
        (core / "drivers" / entry.name).symlink_to(entry)
for entry in (upstream / "drivers/GopFramebuffer").iterdir():
    if entry.name != display.name:
        (gop / entry.name).symlink_to(entry)
text = display.read_text(encoding="utf-8")

def replace_once(label, old, new):
    global text
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"ERROR: {label} matched {count} times in {display}")
    text = text.replace(old, new, 1)

replace_once("animation deadline helper", """    }
}

struct XyAnimFrame {
""", """    }
}

static inline void xyExtendAnimUntil(uint64_t untilMs)
{
    uint64_t current = __atomic_load_n(&xyAnimActiveUntilMs, __ATOMIC_RELAXED);
    while (current < untilMs &&
           !__atomic_compare_exchange_n(&xyAnimActiveUntilMs, &current, untilMs,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

struct XyAnimFrame {
""")
replace_once("touch activity", """            __atomic_store_n(&xyAnimActiveUntilMs, nowMs + 320ull, __ATOMIC_RELAXED);
            xyInhibitPsciRetention(960000ULL); // 50 ms at 19.2 MHz
""", """            xyExtendAnimUntil(nowMs + 500ull);
            xyInhibitPsciRetention(1920000ULL); // 100 ms at 19.2 MHz
""")
replace_once("swap activity", """                if (xyAnimStreak >= 2u) {
                    __atomic_store_n(&xyAnimActiveUntilMs, nowMs + 160ull, __ATOMIC_RELAXED);
                    xyInhibitPsciRetention(480000ULL); // 25 ms at 19.2 MHz
                }
""", """                if (xyAnimStreak >= 1u) {
                    xyExtendAnimUntil(nowMs + 220ull);
                    xyInhibitPsciRetention(640000ULL); // 33 ms at 19.2 MHz
                }
""")
replace_once("120 Hz touch wake", """extern "C" void native_legacy_drr_wake(void)
{
    if (__atomic_load_n(&xyDrrCurrentHz, __ATOMIC_ACQUIRE) >= 120u || !xyDisplayObject)
        return;
""", """extern "C" void native_legacy_drr_wake(void)
{
    if (!xyDisplayObject)
        return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    xyExtendAnimUntil(ns / 1000000ull + 500ull);
    xyInhibitPsciRetention(1920000ULL);
    if (__atomic_load_n(&xyDrrCurrentHz, __ATOMIC_ACQUIRE) >= 120u)
        return;
""")
with (gop / display.name).open("x", encoding="utf-8", newline="\n") as output:
    output.write(text)

main = runpy.run_path(str(builder))["main"]
main.__globals__["UNIXNU_CORE"] = core
main()
PY_A830

# Reuse the verified Metal bundle as a read-only input.
for required in NativeAdrenoMetal libvulkan_freedreno.dylib Info.plist gpu-build.json; do
    if [[ ! -s "$BUNDLE/$required" ]]; then
        echo "ERROR: missing Metal bundle artifact $BUNDLE/$required" >&2
        exit 1
    fi
done
ROTATE_SURFACE_AIR="$BASE/gpu-24B119-wave79c/UniXNU/build/adreno-metal-bridge/rotate_surface.air"
python3 - "$BUNDLE/NativeAdrenoMetal" "$ROTATE_SURFACE_AIR" <<'PY_AIR'
from pathlib import Path
import re
import struct
import subprocess
import sys

binary_path, air_path = map(Path, sys.argv[1:])
magic = b"\xde\xc0\x17\x0b"
air = air_path.read_bytes()
binary = binary_path.read_bytes()
if not air.startswith(magic) or b"rotate_surface" not in air:
    raise SystemExit(f"ERROR: invalid rotate_surface AIR at {air_path}")

def shader_ir(blob):
    ir = subprocess.check_output(["llvm-dis", "-o", "-", "-"], input=blob).decode()
    if not re.search(r"(?m)^define .* @rotate_surface\(", ir):
        raise SystemExit("ERROR: rotate_surface definition missing from AIR")
    return "\n".join(line for line in ir.splitlines()
                     if not line.startswith(("; ModuleID", "source_filename =")))

if air not in binary:
    # LLVM records the checkout path in the wrapper's bitcode. Compare decoded IR.
    reference_ir = shader_ir(air)
    for match in re.finditer(re.escape(magic), binary):
        start = match.start()
        if start + 20 > len(binary):
            continue
        _, version, offset, size, _ = struct.unpack_from("<5I", binary, start)
        end = start + offset + size
        if version != 0 or offset < 20 or size < 4 or end > len(binary):
            continue
        if binary[start + offset:start + offset + 4] != b"BC\xc0\xde":
            continue
        embedded = binary[start:end]
        if b"rotate_surface" in embedded and shader_ir(embedded) == reference_ir:
            break
    else:
        raise SystemExit(f"ERROR: {binary_path} has no equivalent rotate_surface AIR")
print(f"Verified rotate_surface AIR in {binary_path.name}")
PY_AIR
for binary in NativeAdrenoMetal libvulkan_freedreno.dylib; do
    cssc_count="$(
        llvm-objdump --disassemble --no-show-raw-insn --mattr=+cssc "$BUNDLE/$binary" |
            awk '
                /^[[:space:]]*[[:xdigit:]]+:[[:space:]]+[^[:space:]]/ { instructions++ }
                $1 ~ /^[[:xdigit:]]+:$/ &&
                $2 ~ /^(abs|cnt|ctz|smax|smin|umax|umin)$/ &&
                $3 ~ /^[wx][[:alnum:]]*,$/ { count++ }
                END {
                    if (!instructions) exit 1
                    print count + 0
                }
            '
    )"
    printf '%s CSSC=%s\n' "$binary" "$cssc_count"
    [[ "$cssc_count" == 0 ]]
done

python3 -m py_compile "$WINDOWS_WORK/patch_adt_wave80.py"
python3 "$WINDOWS_WORK/patch_adt_wave80.py" "$STAGE/kernel.macho.adt"

python3 -m py_compile "$WINDOWS_WORK/pack_autotest_boot390.py"
CCC_OVERRIDE_OPTIONS="${CCC_OVERRIDE_OPTIONS:-#} +-DXY_WAVE74C_TESTS=1" \
    XY_ENABLE_BLUETOOTH=1 XY_ENABLE_BASEBAND=1 XY_USE_UPSTREAM_METAL=1 XY_REBUILD_AUDIO_HAL=1 \
    XY_ENABLE_IRIS=1 XY_ENABLE_SENSOR_BRIDGE=1 XY_AUTOTEST_WDT_SECONDS="$WDT_SECONDS" \
    XY_ENABLE_STALL_DIAG_READ_PORT=1 XY_ENABLE_GAME_BENCH=1 XY_METAL_BUNDLE_DIR="$BUNDLE" XY_SHADER_CACHE_DIR="$CACHE" \
    XY_AUDIO_HAL_SRC="$BASE/audio-24B119-hal/src-wave71/XuanyuanAudioPlugIn.c" \
    XY_BB_BUILD_DIR="$BASE/bb-24B119-wave77" XY_ENABLE_SETTINGS_SWITCHES_TEST=1 \
    python3 "$WINDOWS_WORK/pack_autotest_boot390.py" | tee "$BUILD_OUT/pack_autotest.log"
if ! grep -Fq 'Staged addons/NativeAdrenoMetal.m2vpack: 1138 shader files,' "$BUILD_OUT/pack_autotest.log"; then
    echo "ERROR: expected a Wave 71 m2vpack with 1138 shader files" >&2
    exit 1
fi
apply_wave71_locationd_patch() {
    if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$WAVE71_XNU_LOCD_PATCH" >/dev/null; then
        echo "Verified Wave 71 locationd patch is already applied to $XNU_SOURCE"
    else
        patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$WAVE71_XNU_LOCD_PATCH"
        patch --force --fuzz=0 --no-backup-if-mismatch -p1 -d "$XNU_WORK" < "$WAVE71_XNU_LOCD_PATCH"
    fi
}
apply_wave75_launchd_patch() {
    if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$WAVE75_XNU_LAUNCHD_PATCH" >/dev/null; then
        echo "Verified Wave 75 launchd patch is already applied to $XNU_SOURCE"
    else
        patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$WAVE75_XNU_LAUNCHD_PATCH"
        patch --force --fuzz=0 --no-backup-if-mismatch -p1 -d "$XNU_WORK" < "$WAVE75_XNU_LAUNCHD_PATCH"
    fi
    rm -f -- "$XNU_EXEC_OBJ"
}
apply_wave74_dyld_pager_patch() {
    if patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$WAVE74_XNU_DYLD_PAGER_PATCH" >/dev/null; then
        echo "Verified Wave 74 dyld pager patch is already applied to $XNU_DYLD_PAGER_SOURCE"
    else
        patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$WAVE74_XNU_DYLD_PAGER_PATCH"
        patch --force --fuzz=0 --no-backup-if-mismatch -p1 -d "$XNU_WORK" < "$WAVE74_XNU_DYLD_PAGER_PATCH"
    fi
    rm -f -- "$XNU_DYLD_PAGER_OBJ"
}
apply_wave71_locationd_patch
apply_wave75_launchd_patch
apply_wave74_dyld_pager_patch
for name in "${XNU_WAVE79_PATCHES[@]}"; do
    xnu_patch="$WAVE80_SRC/xnu-patches/$name"
    if ! patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$xnu_patch" >/dev/null; then
        patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$xnu_patch"
        patch --force --fuzz=0 --no-backup-if-mismatch -p1 -d "$XNU_WORK" < "$xnu_patch"
    fi
done
patch --force --fuzz=0 --no-backup-if-mismatch -p1 -d "$XNU_WORK" < "$WINDOWS_WORK/work-boot388/kpi388.patch"
touch "$XNU_WORK/bsd/kern/kpi_socket.c" "$XNU_WORK/bsd/kern/uipc_socket2.c" "$XNU_WORK/iokit/Kernel/IOWorkLoop.cpp"
touch "$XNU_SOURCE" "$XNU_WORK/osfmk/vm/vm_compressor.c" "$XNU_WORK/bsd/vm/vm_unix.c"
python3 - "$XNU_OBJ/bsd/DEVELOPMENT/kpi_socket.o.json" \
    "$XNU_OBJ/bsd/DEVELOPMENT/uipc_socket2.o.json" \
    "$XNU_OBJ/iokit/DEVELOPMENT/IOWorkLoop.cpo.json" \
    "$XNU_EXEC_OBJ.json" \
    "$XNU_OBJ/osfmk/DEVELOPMENT/vm_compressor.o.json" \
    "$XNU_OBJ/bsd/DEVELOPMENT/vm_unix.o.json" <<'PY_XNU_INTEGER_OBJECTS'
from pathlib import Path
import json
import subprocess
import sys

for raw_path in sys.argv[1:]:
    path = Path(raw_path)
    record = json.loads(path.read_text().strip().rstrip(","))
    directory = Path(record["directory"])
    arguments = record["arguments"]
    if directory != path.parent:
        raise SystemExit(f"{path}: directory {directory} does not match {path.parent}")
    outputs = [arguments[i + 1] for i, arg in enumerate(arguments[:-1]) if arg == "-o"]
    if outputs != [path.stem]:
        raise SystemExit(f"{path}: expected output -o {path.stem}")
    subprocess.run([*arguments, "-mgeneral-regs-only"], cwd=directory, check=True)
PY_XNU_INTEGER_OBJECTS
build_boot_from_stage --out-dir "$BUILD_OUT" --wdt-seconds "$WDT_SECONDS"
grep -aFq xuanyuan_kpi_ld_conn "$XNU_OBJ/bsd/DEVELOPMENT/kpi_socket.o"
grep -aFq xuanyuan_kpi_ld_conn "$XNU_NATIVE_KERNEL"
grep -aFq xuanyuan_kpi_estab "$XNU_OBJ/bsd/DEVELOPMENT/uipc_socket2.o"
grep -aFq xuanyuan_kpi_estab "$XNU_NATIVE_KERNEL"
grep -aFq IOSocketEventSource "$XNU_OBJ/iokit/DEVELOPMENT/IOWorkLoop.cpo"
grep -aFq IOSocketEventSource "$XNU_NATIVE_KERNEL"
for name in "${XNU_WAVE79_PATCHES[@]}"; do
    patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$WAVE80_SRC/xnu-patches/$name"
done
for artifact in "$XNU_EXEC_OBJ" "$XNU_NATIVE_KERNEL"; do
    if ! LC_ALL=C grep -aFq 'XGPU SHADERCACHE' "$artifact"; then
        echo "ERROR: missing XGPU SHADERCACHE in $artifact" >&2
        exit 1
    fi
done
for artifact in "$XNU_OBJ/bsd/DEVELOPMENT/vm_unix.o" "$XNU_NATIVE_KERNEL"; do
    registrations="$(llvm-nm --defined-only "$artifact")"
    names="$(strings "$artifact")"
    for oid in swapin_iotier_boost swapin_iotier_grants; do
        if ! grep -Eq "[[:space:]]_?sysctl__vm_$oid$" <<< "$registrations" ||
           ! grep -Fxq -- "$oid" <<< "$names"; then
            echo "ERROR: missing vm.$oid registration in $artifact" >&2
            exit 1
        fi
    done
done

patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$WAVE74_XNU_DYLD_PAGER_PATCH" >/dev/null
if ! [[ -s "$XNU_DYLD_PAGER_OBJ" && ! "$XNU_DYLD_PAGER_SOURCE" -nt "$XNU_DYLD_PAGER_OBJ" ]]; then
    echo "ERROR: missing or stale $XNU_DYLD_PAGER_OBJ for $XNU_DYLD_PAGER_SOURCE" >&2
    exit 1
fi
if ! grep -Fxq -- "$XNU_DYLD_PAGER_OBJ" "$XNU_OBJ/link.filelist"; then
    echo "ERROR: missing $XNU_DYLD_PAGER_OBJ in $XNU_OBJ/link.filelist" >&2
    exit 1
fi
if ! [[ -s "$XNU_NATIVE_KERNEL" && ! "$XNU_DYLD_PAGER_OBJ" -nt "$XNU_NATIVE_KERNEL" ]]; then
    echo "ERROR: missing or stale $XNU_NATIVE_KERNEL for $XNU_DYLD_PAGER_OBJ" >&2
    exit 1
fi

grep -Fxq -- "$XNU_BT_PATCH" "$XNU_PATCH_LIST"
grep -Fxq -- "$XNU_BB_PATCH" "$XNU_PATCH_LIST"
patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$WAVE75_XNU_LAUNCHD_PATCH" >/dev/null
verify_runtime_patches 1
grep -Fxq -- "$XNU_IRIS_PATCH" "$XNU_PATCH_LIST"
if [[ ! -s "$XNU_EXEC_OBJ" || "$XNU_SOURCE" -nt "$XNU_EXEC_OBJ" ]]; then
    echo "ERROR: missing or stale $XNU_EXEC_OBJ for $XNU_SOURCE" >&2
    exit 1
fi
if ! grep -Fxq -- "$XNU_EXEC_OBJ" "$XNU_OBJ/link.filelist"; then
    echo "ERROR: missing $XNU_EXEC_OBJ in $XNU_OBJ/link.filelist" >&2
    exit 1
fi
if [[ ! -s "$XNU_NATIVE_KERNEL" || "$XNU_EXEC_OBJ" -nt "$XNU_NATIVE_KERNEL" ]]; then
    echo "ERROR: missing or stale $XNU_NATIVE_KERNEL for $XNU_EXEC_OBJ" >&2
    exit 1
fi
for artifact in "$XNU_EXEC_OBJ" "$XNU_NATIVE_KERNEL"; do
    if ! llvm-nm --defined-only "$artifact" | awk '$NF == "_exec_extract_strings" { found = 1 } END { exit !found }'; then
        echo "ERROR: missing _exec_extract_strings in $artifact" >&2
        exit 1
    fi
    for marker in locationd-state-fix OS_ACTIVITY_MODE=off; do
        if ! LC_ALL=C grep -aFq -- "$marker" "$artifact"; then
            echo "ERROR: missing $marker in $artifact" >&2
            exit 1
        fi
    done
done

if ! grep -Fxq -- "$XNU_ZONE_VA_PATCH" "$XNU_PATCH_LIST"; then
    echo "ERROR: missing $XNU_ZONE_VA_PATCH in $XNU_PATCH_LIST" >&2
    exit 1
fi
patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_ZONE_VA_PATCH"
if [[ ! -s "$XNU_ZONE_VA_OBJ" || "$XNU_ZONE_VA_SOURCE" -nt "$XNU_ZONE_VA_OBJ" ]]; then
    echo "ERROR: missing or stale $XNU_ZONE_VA_OBJ for $XNU_ZONE_VA_SOURCE" >&2
    exit 1
fi
if ! grep -Fxq -- "$XNU_ZONE_VA_OBJ" "$XNU_OBJ/link.filelist"; then
    echo "ERROR: missing $XNU_ZONE_VA_OBJ in $XNU_OBJ/link.filelist" >&2
    exit 1
fi
if [[ ! -s "$XNU_NATIVE_KERNEL" || "$XNU_ZONE_VA_OBJ" -nt "$XNU_NATIVE_KERNEL" ]]; then
    echo "ERROR: missing or stale $XNU_NATIVE_KERNEL for $XNU_ZONE_VA_OBJ" >&2
    exit 1
fi

for xnu_patch in "$XNU_INTMASK_PATCH" "$XNU_COLDBOOT_TIMEOUT_PATCH" "$XNU_INTMASK_TRACE_PATCH"; do
    if ! grep -Fxq -- "$xnu_patch" "$XNU_PATCH_LIST"; then
        echo "ERROR: missing $xnu_patch in $XNU_PATCH_LIST" >&2
        exit 1
    fi
done
patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_COLDBOOT_TIMEOUT_PATCH"
patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_INTMASK_TRACE_PATCH"
for source in "$XNU_INTMASK_SOURCE" "$XNU_MACHINE_ROUTINES_SOURCE"; do
    unit="${source##*/}"
    object="$XNU_OBJ/osfmk/DEVELOPMENT/${unit%.c}.o"
    if [[ ! -s "$object" || "$source" -nt "$object" ]]; then
        echo "ERROR: missing or stale $object for $source" >&2
        exit 1
    fi
    if ! grep -Fxq -- "$object" "$XNU_OBJ/link.filelist"; then
        echo "ERROR: missing $object in $XNU_OBJ/link.filelist" >&2
        exit 1
    fi
    if [[ ! -s "$XNU_NATIVE_KERNEL" || "$object" -nt "$XNU_NATIVE_KERNEL" ]]; then
        echo "ERROR: missing or stale $XNU_NATIVE_KERNEL for $object" >&2
        exit 1
    fi
done
if ! llvm-nm --defined-only "$XNU_NATIVE_KERNEL" | awk '
    $NF == "_interrupt_masked_timeout" || $NF == "_LockTimeOut" || $NF == "_TLockTimeOut" { found[$NF] = 1 }
    END { exit !(length(found) == 3) }
'; then
    echo "ERROR: missing cold-boot timeout symbols in $XNU_NATIVE_KERNEL" >&2
    exit 1
fi

if ! grep -Fxq -- "$XNU_SKYWALK_PATCH" "$XNU_PATCH_LIST"; then
    echo "ERROR: missing $XNU_SKYWALK_PATCH in $XNU_PATCH_LIST" >&2
    exit 1
fi
patch --dry-run --force --fuzz=0 -R -p1 -d "$XNU_WORK" < "$XNU_SKYWALK_PATCH"
for protocol in inet eth; do
    source="$XNU_SKYWALK_SOURCE_DIR/nexus_traffic_rule_$protocol.c"
    object="$XNU_SKYWALK_OBJ_DIR/nexus_traffic_rule_$protocol.o"
    if [[ ! -s "$object" || "$source" -nt "$object" ]]; then
        echo "ERROR: missing or stale $object for $source" >&2
        exit 1
    fi
    if ! grep -Fxq -- "$object" "$XNU_OBJ/link.filelist"; then
        echo "ERROR: missing $object in $XNU_OBJ/link.filelist" >&2
        exit 1
    fi
    if [[ ! -s "$XNU_NATIVE_KERNEL" || "$object" -nt "$XNU_NATIVE_KERNEL" ]]; then
        echo "ERROR: missing or stale $XNU_NATIVE_KERNEL for $object" >&2
        exit 1
    fi
done

# Audit the kernel artifacts selected for this boot before publishing the ESP.
OBJDUMP="$(command -v llvm-objdump)"
AUDIO_OBJECTS="$XY_WAVE74_A830_OUT"
python3 - "$OBJDUMP" "$XY_QBB_ARCHIVE" "$XY_QBT_ARCHIVE" \
    "$XY_ATH12K_ARCHIVE" \
    "$AUDIO_OBJECTS/libAdreno830.late.a" \
    "$XNU_EXEC_OBJ" \
    "$XNU_OBJ/osfmk/DEVELOPMENT/vm_compressor.o" \
    "$XNU_OBJ/bsd/DEVELOPMENT/vm_unix.o" \
    "$AUDIO_OBJECTS/WifiNet.o" \
    "$AUDIO_OBJECTS/XuanyuanWifiAwdl.o" \
    "$AUDIO_OBJECTS/XuanyuanMic.o" \
    "$AUDIO_OBJECTS/XuanyuanAdsp.o" \
    "$AUDIO_OBJECTS/XuanyuanAudioOutput.o" \
    "$AUDIO_OBJECTS/XuanyuanAudioDma.o" \
    "$AUDIO_OBJECTS/XuanyuanSpeakerAmp.o" \
    "$AUDIO_OBJECTS/XuanyuanTas25xxTuning.kit.o" \
    "$AUDIO_OBJECTS/XuanyuanAudioService.o" \
    "$AUDIO_OBJECTS/XuanyuanHaptic.o" \
    "$AUDIO_OBJECTS/XuanyuanTorch.o" \
    "$AUDIO_OBJECTS/XuanyuanSensors.o" \
    "$AUDIO_OBJECTS/XuanyuanIrisHw.o" \
    "$AUDIO_OBJECTS/XuanyuanIrisHfi.o" \
    "$AUDIO_OBJECTS/XuanyuanIrisService.o" \
    "$AUDIO_OBJECTS/QcomGlink.kit.o" \
    "$XY_STORAGE_ARCHIVE" \
    "$TREE/build/native-legacy-display/A830Probe.o" \
    "$AUDIO_OBJECTS/PianoAudioReach.kit.o" \
    "$TREE/build/native-legacy-display/XuanyuanModem.o" \
    "$TREE/build/native-legacy-display/XuanyuanModemIpa.o" \
    "$TREE/build/native-legacy-display/XuanyuanGps.o" \
    "$AUDIO_OBJECTS/PianoMca.kit.o" \
    "$TREE/build/native-legacy-display/NativeLegacyDisplay.o" \
    "$TREE/build/native-legacy-display/XuanyuanBacklight27.o" \
    "$TREE/build/native-legacy-display/XuanyuanUsbProbe.o" \
    "$TREE/build/native-legacy-display/XuanyuanUsbDwc3.o" \
    "$XNU_OBJ/bsd/DEVELOPMENT/kpi_socket.o" \
    "$XNU_OBJ/bsd/DEVELOPMENT/uipc_socket2.o" \
    "$XNU_OBJ/iokit/DEVELOPMENT/IOWorkLoop.cpo" \
    "$TREE/build/native-legacy-display/XuanyuanSmartBattery.o" \
    "$XNU_SKYWALK_OBJ_DIR" "$XNU_NATIVE_KERNEL" <<'PY'
from pathlib import Path
import re
import subprocess
import sys

objdump, *artifacts, skywalk_obj_dir, native_kernel = sys.argv[1:]
targets = [(path, None) for path in artifacts]
for protocol in ("inet", "eth"):
    symbol = f"_{protocol}_traffic_rule_notify"
    targets.append((str(Path(skywalk_obj_dir) / f"nexus_traffic_rule_{protocol}.o"), symbol))
    targets.append((native_kernel, symbol))
if len(targets) != 42:
    raise SystemExit(f"ERROR: expected 42 FP_ARITH targets, got {len(targets)}")
instruction = re.compile(r"^\s*[0-9a-fA-F]+:[ \t]+(\S+)([^\n]*)", re.MULTILINE)
fp_register = re.compile(r"\b(?:[bhsdqvz](?:[0-9]|[12][0-9]|3[01])|p(?:[0-9]|1[0-5]))\b")

for path, symbol in targets:
    command = [objdump, "--disassemble", "--no-show-raw-insn"]
    if symbol:
        command.append(f"--disassemble-symbols={symbol}")
    assembly = subprocess.check_output([*command, path], text=True)
    if symbol and f"<{symbol}>:" not in assembly:
        raise SystemExit(f"ERROR: {symbol} missing from {path}")
    instructions = instruction.findall(assembly)
    if not instructions or any(op in {"<unknown>", ".word", ".inst", ".long"} for op, _ in instructions):
        raise SystemExit(f"ERROR: missing or undecoded instructions in {path}")
    fp = []
    for op, args in instructions:
        operands = re.sub(r"<[^>]*>", "", args.split("//", 1)[0].split(";", 1)[0])
        if op.startswith("f") or fp_register.search(operands):
            fp.append(f"{op}{args}")
    if fp:
        raise SystemExit(f"ERROR: {path} FP_ARITH={len(fp)}: {', '.join(fp[:8])}")
    target = f"{Path(path).name} {symbol}" if symbol else Path(path).name
    print(f"PASS {target}: FP_ARITH=0")
print(f"PASS {len(targets)}/42 kernel targets: FP_ARITH=0")
PY

verify_esp_size() {
    local size
    size="$(stat -c '%s' -- "$1")"
    if [[ "$size" != 134217728 ]]; then
        printf 'ERROR: expected a 134217728-byte ESP, got %s bytes at %s\n' "$size" "$1" >&2
        return 1
    fi
}

verify_esp_size "$BUILD_OUT/esp.img"
sha256sum --check "$BUILD_OUT/baseline-esp.sha256"
esp_sha256="$(sha256sum -- "$BUILD_OUT/esp.img")"
esp_verdict="$(python3 -B "$WINDOWS_WORK/work-boot390/verify_wave80.py" "$BUILD_OUT/esp.img")"
printf '%s\n' "$esp_verdict"
grep -Fxq -- 'ESP_ASCII_ARGS 1022' <<< "$esp_verdict"
if [[ -e "$OUT/esp.img" || -L "$OUT/esp.img" ]]; then
    printf 'refusing to overwrite: %s\n' "$OUT/esp.img" >&2
    exit 1
fi
mv -nT -- "$BUILD_OUT/esp.img" "$OUT/esp.img"
if [[ ! -f "$OUT/esp.img" || -e "$BUILD_OUT/esp.img" ]]; then
    printf 'publish failed: %s\n' "$OUT/esp.img" >&2
    exit 1
fi
verify_esp_size "$OUT/esp.img"
printf '%s  %s\n' "${esp_sha256%% *}" "$OUT/esp.img" | sha256sum --check
stat -c '%s bytes %n' -- "$OUT/esp.img"
echo "BUILD_OK_$BOOT_TAG"
