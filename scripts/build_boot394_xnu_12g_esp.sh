#!/usr/bin/env bash
set -euo pipefail

BASE=/root/work/xuanyuan-24B119
WINDOWS_WORK=/mnt/d/unixnu/work-24B119
ISOLATED="$BASE/boot394-isolated"
OUT="$WINDOWS_WORK/work-boot394/release/phase3-anim-boot394"
BOOT390_UPPER="$BASE/boot390-isolated/upper"
TREE="$BASE/out-xuanyuan-unified/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree"
XNU_WORK="$TREE/.cache/xnu-work"
XNU_OBJ="$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
XNU_NATIVE_KERNEL="$XNU_OBJ/mach.development.bcm2837.unstripped.noctf"
BOOTSTRAP_OBJ="$XNU_OBJ/osfmk/DEVELOPMENT"
PATCH_DIR="$WINDOWS_WORK/wave80-boot393-src"
patches=(
    "$PATCH_DIR/zzzz-24B119-wave80-4k-bootstrap-16g.patch"
    "$PATCH_DIR/zzzz-24B119-wave80-12g-kva-budget.patch"
)

BOOT389_ESP="$WINDOWS_WORK/phase3-anim-boot389/esp.img"
BOOT390_ESP="$WINDOWS_WORK/work-boot390/release/phase3-anim-boot390/esp.img"
BOOT391_ESP="$WINDOWS_WORK/work-boot391/release/phase3-anim-boot391/esp.img"
BOOT392_ESP="$WINDOWS_WORK/work-boot392/release/phase3-anim-boot392/esp.img"
BOOT393_ESP="$WINDOWS_WORK/work-boot393/release/phase3-anim-boot393/esp.img"
BOOT389_SHA256=f0c708f4c2c99c5bf78c521f95b8aca4d5ca50a0bf06519ec0032184a969251c
BOOT390_SHA256=b89aba30077c8c6ef2a10bdfcdb25eae764c0dc8e8b9a4f2a124a5bd407194df
BOOT391_SHA256=661b1e6871bdf0c8f081950d0d5140a329cc598acccdfd0c848b10920f240250
BOOT392_SHA256=db451ee76af1c63a8d571a29c1fa587b675129de43bde52741adb1b40057ad19
BOOT393_SHA256=fdefb1fd0fed9fcd79c67cbaa0c1e88d30ab6303ddd578d1a4e738ab8d55a0aa
DARWINBOOT_SHA256=e09223c2bafccb28fce89688f4d9164a611aff15c307f731114dd51aeeb994c5

trees=(UniXNU-upstream UniXNU out-xuanyuan-unified)

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

isolated_views_match() {
    [[ "$BASE/UniXNU-upstream" -ef "$ISOLATED/UniXNU-upstream" &&
       "$BASE/UniXNU" -ef "$ISOLATED/UniXNU" &&
       "$BASE/out-xuanyuan-unified" -ef "$ISOLATED/out-xuanyuan-unified" ]]
}

cleanup_overlay() {
    local i
    for ((i = ${#mounts[@]} - 1; i >= 0; i--)); do
        umount -- "${mounts[i]}" || return 1
    done
    rm -rf -- "$overlay_scratch"
}

mount_boot390_views() {
    mkdir -p -- "$ISOLATED"
    exec {overlay_lock}<"$ISOLATED"
    flock -n "$overlay_lock" || die "Boot 394 overlay setup is already in use"
    overlay_scratch="$(mktemp -d "$ISOLATED/.overlay.XXXXXX")"
    mounts=()
    trap cleanup_overlay EXIT

    local name host merged warm upper work
    for name in "${trees[@]}"; do
        host="$BASE/$name"
        merged="$ISOLATED/$name"
        warm="$BOOT390_UPPER/$name"
        [[ -d "$host" && "$(realpath -e -- "$host")" == "$host" &&
           -d "$warm" && "$(realpath -e -- "$warm")" == "$warm" &&
           "$(realpath -m -- "$merged")" == "$merged" ]] ||
            die "Unexpected source or overlay path for $name"
        if mountpoint -q -- "$host" || mountpoint -q -- "$merged"; then
            die "Existing mount at $host or $merged"
        fi
        mkdir -p -- "$merged"
        upper="$overlay_scratch/upper/$name"
        work="$overlay_scratch/work/$name"
        mkdir -p -- "$upper" "$work"

        # Keep Boot 390's changes ahead of the original tree. Overlayfs writes to the Boot 394 upperdir.
        mount -t overlay overlay -o "lowerdir=$warm:$host,upperdir=$upper,workdir=$work" "$merged"
        mounts+=("$merged")
        mount --bind "$merged" "$host"
        mounts+=("$host")
    done
}

[[ "${XY_BOOT394_ISOLATED:-}" == 1 ]] || die "XY_BOOT394_ISOLATED=1 is required"
[[ "$(realpath -m -- "$ISOLATED")" == "$ISOLATED" ]] || die "Expected a direct Boot 394 isolation path"
[[ "$(realpath -m -- "$OUT")" == "$OUT" ]] || die "Expected a direct output path at $OUT"
[[ ! -e "$OUT" && ! -L "$OUT" ]] || die "Refusing to reuse existing OUT: $OUT"

if [[ $# == 1 && $1 == --mount-boot390 ]]; then
    [[ ! /proc/self/ns/mnt -ef /proc/1/ns/mnt ]] || die "A private mount namespace is required"
    mount_boot390_views
    bash "$0"
    exit
fi
[[ $# == 0 ]] || die "Usage: XY_BOOT394_ISOLATED=1 bash $0"
if ! isolated_views_match; then
    exec unshare --mount --propagation private -- bash "$0" --mount-boot390
fi

for name in "${trees[@]}"; do
    [[ "$(findmnt -n -M "$BASE/$name" -o FSTYPE)" == overlay ]] ||
        die "Missing overlay mount for $name"
    options="$(findmnt -n -M "$BASE/$name" -o FS-OPTIONS)"
    [[ ",$options," == *",lowerdir=$BOOT390_UPPER/$name:$BASE/$name,"* &&
       ",$options," == *",upperdir=$ISOLATED/"* ]] ||
        die "Expected Boot 390 lowerdirs and a Boot 394 upperdir for $name"
done
for path in "$XNU_WORK/osfmk/arm/pmap/pmap.h" "$BOOTSTRAP_OBJ"; do
    [[ "$(realpath -e -- "$path")" == "$path" &&
       "$(findmnt -n -T "$path" -o TARGET)" == "$BASE/out-xuanyuan-unified" ]] ||
        die "Expected $path inside the Boot 394 build overlay"
done

mkdir -p -- "${OUT%/*}"
mkdir -- "$OUT"
# The materialized display source is recorded in provenance, which forbids .build. paths.
BUILD_OUT="$(mktemp -d "$OUT/.boot394.XXXXXX")"
trap 'rm -rf -- "$BUILD_OUT"' EXIT
cd -- "$BUILD_OUT"
export PYTHONDONTWRITEBYTECODE=1
export XY_USB_DEVICE_ENABLED=1

verify_references() {
    printf '%s  %s\n' "$BOOT389_SHA256" "$BOOT389_ESP" \
        "$BOOT390_SHA256" "$BOOT390_ESP" "$BOOT391_SHA256" "$BOOT391_ESP" \
        "$BOOT392_SHA256" "$BOOT392_ESP" "$BOOT393_SHA256" "$BOOT393_ESP" |
        sha256sum --check --strict
}
verify_references

STAGE="$BUILD_OUT/stage"
mkdir -- "$STAGE"
cp -a --reflink=auto -- "$BASE/stage-24B119-unified/." "$STAGE/"

UNIXNU=::/EFI/UniXNU
stage_payload() {
    mtype -i "$BOOT393_ESP" "$UNIXNU/$1" > "$BUILD_OUT/esp-payload"
    mv -fT -- "$BUILD_OUT/esp-payload" "$STAGE/$2"
}
cp -- "$WINDOWS_WORK/wave80-boot394-src/unixnu.toml" "$BUILD_OUT/esp-payload"
mv -fT -- "$BUILD_OUT/esp-payload" "$STAGE/unixnu.toml"
for name in kernel.macho.adt kernel.macho.trustcache kernel.macho.gpuaddon; do
    stage_payload "Payloads/$name" "$name"
done
[[ ! -L "$STAGE/Drivers" ]] || die "Expected a direct staging directory for Drivers"
mkdir -p -- "$STAGE/Drivers"
stage_payload Drivers/DarwinBoot.efi Drivers/DarwinBoot.efi
mtype -i "$BOOT391_ESP" "$UNIXNU/Drivers/DarwinBoot.efi" > "$BUILD_OUT/DarwinBoot.efi"
printf '%s  %s\n' "$DARWINBOOT_SHA256" "$BUILD_OUT/DarwinBoot.efi" | sha256sum --check --strict
cmp -s -- "$BUILD_OUT/DarwinBoot.efi" "$STAGE/Drivers/DarwinBoot.efi" ||
    die "Boot 393 DarwinBoot.efi differs from the verified Boot 391 driver"

python3 -B - "$WINDOWS_WORK" "$STAGE" <<'PY_AUTOTEST'
from pathlib import Path
import sys

workspace, stage = sys.argv[1:]
sys.path.insert(0, workspace)
from pack_boot394_wdt840_esp import rebuild_autotest

rebuild_autotest(Path(stage))
PY_AUTOTEST

export XY_STORAGE_ARCHIVE="$BUILD_OUT/storage-runtime/libXuanyuanStorage.a"
python3 -B - "$WINDOWS_WORK/build_storage_wave80.py" "$BUILD_OUT" <<'PY_STORAGE'
from pathlib import Path
import runpy
import sys

script, work = sys.argv[1:]
scratch = Path(work).resolve()
main = runpy.run_path(script)["main"]
main.__globals__.update(SRC=scratch / "storage-src", OUT=scratch / "storage-runtime")
main()
PY_STORAGE
[[ -s "$XY_STORAGE_ARCHIVE" ]] || die "Missing Wave 80 storage archive"

for xnu_patch in "${patches[@]}"; do
    patch --dry-run --force --fuzz=0 -p1 -d "$XNU_WORK" < "$xnu_patch"
done
for xnu_patch in "${patches[@]}"; do
    patch --force --fuzz=0 --no-backup-if-mismatch -p1 -d "$XNU_WORK" < "$xnu_patch"
done
rm -f -- "$BOOTSTRAP_OBJ/"{assym.s,genassym.o,start.o,arm_vm_init.o,pmap.o,zalloc.o,vm_kern.o,vm_compressor.o}

# Recreate the Wave 80 display source for the archive provenance check in the Boot 394 overlay.
DISPLAY_REPORT="$TREE/build/native-legacy-display/build-report.json"
[[ "$(realpath -e -- "$DISPLAY_REPORT")" == "$DISPLAY_REPORT" &&
   "$(findmnt -n -T "$DISPLAY_REPORT" -o TARGET)" == "$BASE/out-xuanyuan-unified" ]] ||
    die "Expected $DISPLAY_REPORT inside the Boot 394 build overlay"
python3 -B - "$BASE/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp" \
    "$BUILD_OUT/NativeLegacyDisplay.cpp" "$DISPLAY_REPORT" "$TREE" \
    "$BASE/UniXNU-upstream/drivers/GopFramebuffer" <<'PY_DISPLAY'
from pathlib import Path
import hashlib
import json
import sys

display, target, report, tree, upstream = map(Path, sys.argv[1:])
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
report_bytes = report.read_bytes()
source_sha256 = json.loads(report_bytes)["source_sha256"]
driver_segment = "/core/drivers/GopFramebuffer/"
driver_keys = [key for key in source_sha256 if driver_segment in key]
matches = [key for key in driver_keys if Path(key).name == target.name]
if len(matches) != 1:
    raise SystemExit(f"ERROR: expected one NativeLegacyDisplay.cpp source key in {report}, found {len(matches)}")

sibling_names = {
    "NativeGOPPresenter.cpp",
    "NativeGOPWire.h",
    "NativeLegacyRequest.h",
    "NativeGpuTrace.h",
    "NativeHalfCodes.h",
}
remaps = {matches[0]: target}
for key in driver_keys:
    name = Path(key).name
    if name in sibling_names:
        remaps[key] = upstream / name

# Preserve the report byte for byte outside the remapped keys.
used_paths = set(source_sha256)
for old_path, new_path in remaps.items():
    new_path = str(new_path)
    old_key = json.dumps(old_path).encode("ascii")
    new_key = json.dumps(new_path).encode("ascii")
    if report_bytes.count(old_key) != 1 or new_path in used_paths:
        raise SystemExit(f"ERROR: cannot replace source key {old_path} with {new_path} in {report}")
    report_bytes = report_bytes.replace(old_key, new_key, 1)
    used_paths.add(new_path)

with target.open("xb") as materialized:
    materialized.write(text.encode("utf-8"))

for key, expected_digest in json.loads(report_bytes)["source_sha256"].items():
    if ".build." in key:
        raise SystemExit(f"ERROR: temporary source key in {report}: {key}")
    path = tree / key
    if not path.is_file():
        raise SystemExit(f"ERROR: source file missing: {path}")
    actual_digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if actual_digest != expected_digest:
        raise SystemExit(f"ERROR: {path} SHA-256 {actual_digest} != {expected_digest}")

report.write_bytes(report_bytes)
PY_DISPLAY

# osfmk/conf/Makefile.arm64 applies -mgeneral-regs-only to the five rebuilt C targets
# via *_CWARNFLAGS_ADD += -mgeneral-regs-only.
python3 -B "$WINDOWS_WORK/build_boot_wave74.py" --stage "$STAGE" --out-dir "$BUILD_OUT" --wdt-seconds 840

grep -Fxq '#define BOOTSTRAP_TABLE_BYTES 163840' "$BOOTSTRAP_OBJ/assym.s" ||
    die "Generated assym.s does not reserve 163840 bootstrap table bytes"
grep -aFq 'XGPU SHADERCACHE' "$XNU_NATIVE_KERNEL" || die "Missing XGPU SHADERCACHE marker"
grep -aFq 'xuanyuan_kpi_ld_conn' "$XNU_NATIVE_KERNEL" || die "Missing xuanyuan_kpi_ld_conn marker"
llvm-nm --defined-only "$XNU_NATIVE_KERNEL" > "$BUILD_OUT/kernel-symbols.txt"
for name in _sysctl__vm_swapin_iotier_boost _sysctl__vm_swapin_iotier_grants; do
    grep -Eq "[[:space:]]$name$" "$BUILD_OUT/kernel-symbols.txt" || die "Missing kernel symbol $name"
done

python3 -B - "$BOOTSTRAP_OBJ/"{start.o,arm_vm_init.o,pmap.o,zalloc.o,vm_kern.o,vm_compressor.o} "$XY_STORAGE_ARCHIVE" \
    "$TREE/build/native-legacy-display/"{NativeLegacyDisplay.o,A830Probe.o} <<'PY_FP'
from pathlib import Path
import re
import subprocess
import sys

instruction = re.compile(r"^[ \t]*[0-9a-fA-F]+:[ \t]+(\S+)([^\n]*)", re.MULTILINE)
fp_register = re.compile(r"\b(?:[bhsdqvz](?:[0-9]|[12][0-9]|3[01])|p(?:[0-9]|1[0-5]))\b")
undecoded = {"<unknown>", ".word", ".inst", ".long"}

for path in map(Path, sys.argv[1:]):
    assembly = subprocess.check_output(
        ["llvm-objdump", "--disassemble", "--no-show-raw-insn", path], text=True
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

ESP="$BUILD_OUT/esp.img"
mmd -i "$ESP" "$UNIXNU/Drivers"
mcopy -i "$ESP" "$BUILD_OUT/DarwinBoot.efi" "$UNIXNU/Drivers/DarwinBoot.efi"
esp_digest="$(sha256sum -- "$ESP")"
esp_digest="${esp_digest%% *}"
verdict="$(python3 -B "$WINDOWS_WORK/work-boot394/verify_wave80_boot394.py" "$ESP")"
printf '%s\n' "$verdict"
grep -Fxq 'ESP_ASCII_ARGS 1022' <<< "$verdict" || die "Missing boot argument verdict"
grep -Fxq "PASS ESP $esp_digest" <<< "$verdict" || die "Missing ESP digest verdict"
verify_references

mv -nT -- "$ESP" "$OUT/esp.img"
[[ ! -e "$ESP" && -f "$OUT/esp.img" ]] || die "Could not publish $OUT/esp.img"
size="$(stat -c '%s' -- "$OUT/esp.img")"
[[ "$size" == 134217728 ]] || die "Expected a 134217728-byte ESP, got $size bytes"
printf '%s  %s\n' "$esp_digest" "$OUT/esp.img" | sha256sum --check --strict
printf '%s bytes\nSHA-256 %s\nBUILD_OK_boot394\n' "$size" "$esp_digest"
