#!/usr/bin/env python3
"""Phase 2E: Port AppSync runtime + stock system app union view + 4-IPA offline installer cleanly to iOS 27.2 (24B119 / iPhone19,7)."""
import hashlib
import importlib.util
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
import zlib

BASE = Path("/root/work/xuanyuan-24B119")
STAGE = BASE / "stage-24B119"
TREE = BASE / "out-xuanyuan/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree"
XNU_WORK = TREE / ".cache/xnu-work"
XNU_PATCH_DIR = BASE / "UniXNU/profiles/os/ios-27.2-24B119/patches/xnu"
APPSYNC_STAGE = BASE / "appsync-24B119"
OS_DMG = BASE / "ipsw-24B119/dmg/141-68953-104.dmg"

REF_24A446 = Path("/root/work/xuanyuan-24A446")
UPSTREAM_APPSYNC = REF_24A446 / "UniXNU/scripts/appsync"
SHENG_PATCHES = REF_24A446 / "UniXNU-sheng/patches/xnu-12377"
BH547 = Path("/mnt/d/unixnu/.build/host-inputs/work-bh547")
WORK_24B119 = Path("/mnt/d/unixnu/work-24B119")

APFS_FUSE = REF_24A446 / "tmp/settings-apfs-fuse/build/apfs-fuse"
TOOLS = Path("/root/work/xuanyuan-v38-irq-v44/metal-userspace")
SDK = TOOLS / "sdk-source/iPhoneOS17.5.sdk"
RCODESIGN = TOOLS / "rcodesign-0.29.0/rcodesign"
CLANG = REF_24A446 / "clang-ptrauth/build/bin/clang"
LD64 = REF_24A446 / "tmp/cctools-tapi-work/ld64/src/ld/ld"
PREBUILT_LDID = REF_24A446 / "tmp/owner-appsync-mi24-traverse.k2jwKSMw/runtime/lib/libunixnu-ldid.dylib"

HELPER_REL = (
    "System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/"
    "com.apple.MobileInstallationHelperService.xpc"
)
SPRINGBOARD_REL = "System/Library/CoreServices/SpringBoard.app"
JOB_LABEL = "org.unixnu.requested-apps"


def replace_once(text: str, old: str, new: str, label: str) -> str:
    n = text.count(old)
    assert n == 1, f"{label}: expected 1 match, got {n}"
    return text.replace(old, new, 1)


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def patch_xnu_phase2e():
    """Generate clean minimal Phase 2E XNU patches in XNU_PATCH_DIR + series so `unixnu kernel` applies them cleanly:
    1. zzzz-24B119-phase2e-appsync-trust.patch (exact copy of sheng-appsync-user-trust.patch)
    2. zzzz-24B119-phase2e-appsync-xnu.patch (clean 3-hunk diff for bsd/kern/kern_exec.c:
       appsync=1 mounts, owner-staged-apps=1 union view, kern.unixnu_ipa_read sysctl)
    """
    import difflib

    # 1. Clean copy of sheng-appsync-user-trust.patch
    trust_patch_name = "zzzz-24B119-phase2e-appsync-trust.patch"
    shutil.copy2(SHENG_PATCHES / "sheng-appsync-user-trust.patch", XNU_PATCH_DIR / trust_patch_name)

    # 2. Compute clean diff on bsd/kern/kern_exec.c relative to phase2d state (xnu-work is right at phase2d!)
    # Remove any leftover untracked files from earlier manual patch attempt
    for stale in (XNU_WORK / "bsd/kern/appsync_trust.inc", XNU_WORK / "bsd/kern/kern_exec.c.orig"):
        if stale.exists():
            stale.unlink()

    ke = XNU_WORK / "bsd/kern/kern_exec.c"
    raw_ke = ke.read_text()

    # Hunk 1: AppSync runtime union mounts in native_gpu_addon_prepare()
    anchor = '\tprintf("XGPU AUDIO HAL mount stage=%d status=%d\\n", audio_stage, audio_status);\n'
    appsync_mounts = (
        '\t/* Phase 2E: AppSync owner-signed copies at original service paths (appsync=1). */\n'
        '\tuint32_t appsync_enabled = 0;\n'
        '\tPE_parse_boot_argn("appsync", &appsync_enabled, sizeof(appsync_enabled));\n'
        '\tif (appsync_enabled == 1) {\n'
        '\t\tstatic const char as_lib_source[] = "/private/var/ngpu/appsync/lib", as_lib_point[] = "/usr/lib";\n'
        '\t\tstatic volatile int as_lib_stage, as_lib_status;\n'
        '\t\tnative_gpu_addon_mount(p, scratch, 0x600, as_lib_source, sizeof(as_lib_source),\n'
        '\t\t    as_lib_point, sizeof(as_lib_point), "/usr/lib/dyld", "/usr/lib/UniXNUAppSync.dylib",\n'
        '\t\t    &as_lib_stage, &as_lib_status);\n'
        '\t\tif (as_lib_stage == 5 && !as_lib_status) {\n'
        '\t\t\tstatic const char as_exec_source[] = "/private/var/ngpu/appsync/libexec", as_exec_point[] = "/usr/libexec";\n'
        '\t\t\tstatic const char as_helper_source[] = "/private/var/ngpu/appsync/helper";\n'
        '\t\t\tstatic const char as_helper_point[] = "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/"\n'
        '\t\t\t    "com.apple.MobileInstallationHelperService.xpc";\n'
        '\t\t\tstatic const char as_sb_source[] = "/private/var/ngpu/appsync/coreservices";\n'
        '\t\t\tstatic const char as_sb_point[] = "/System/Library/CoreServices";\n'
        '\t\t\tstatic volatile int as_exec_stage, as_exec_status, as_helper_stage, as_helper_status, as_sb_stage, as_sb_status;\n'
        '\t\t\tnative_gpu_addon_mount(p, scratch, 0x600, as_exec_source, sizeof(as_exec_source),\n'
        '\t\t\t    as_exec_point, sizeof(as_exec_point), "/usr/libexec/launchd_cache_loader", "/usr/libexec/unixnu-appinst",\n'
        '\t\t\t    &as_exec_stage, &as_exec_status);\n'
        '\t\t\tnative_gpu_addon_mount(p, scratch, 0x600, as_helper_source, sizeof(as_helper_source),\n'
        '\t\t\t    as_helper_point, sizeof(as_helper_point),\n'
        '\t\t\t    "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/"\n'
        '\t\t\t    "com.apple.MobileInstallationHelperService.xpc/Info.plist",\n'
        '\t\t\t    "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/"\n'
        '\t\t\t    "com.apple.MobileInstallationHelperService.xpc/UniXNUAppSync.runtime", &as_helper_stage, &as_helper_status);\n'
        '\t\t\tnative_gpu_addon_mount(p, scratch, 0x600, as_sb_source, sizeof(as_sb_source),\n'
        '\t\t\t    as_sb_point, sizeof(as_sb_point), "/System/Library/CoreServices/SystemVersion.plist",\n'
        '\t\t\t    "/System/Library/CoreServices/SpringBoard.app/UniXNUAppSync.runtime", &as_sb_stage, &as_sb_status);\n'
        '\t\t\tprintf("[appsync-runtime] installd=%d/%d helper=%d/%d SpringBoard=%d/%d\\n",\n'
        '\t\t\t    as_exec_stage, as_exec_status, as_helper_stage, as_helper_status, as_sb_stage, as_sb_status);\n'
        '\t\t}\n'
        '\t\tprintf("[appsync-runtime] library=%d/%d\\n", as_lib_stage, as_lib_status);\n'
        '\t}\n'
    )

    # Hunk 2: owner-staged-apps=1 stock system app union view over /Applications
    owner_anchor = "static int\nnative_owner_data_prepare(proc_t p, user_addr_t scratch)\n"
    union_fn = (
        "volatile int native_staged_union_stage = 0;\n"
        "volatile int native_staged_union_status = -1;\n"
        "static void\n"
        "native_staged_apps_union(proc_t p, user_addr_t scratch)\n"
        "{\n"
        "\tuint32_t enabled = 0;\n"
        "\tif (!PE_parse_boot_argn(\"owner-staged-apps\", &enabled, sizeof(enabled)) || enabled != 1) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tstatic const char source[] = \"/private/var/staged_system_apps\", point[] = \"/Applications\";\n"
        "\tnative_gpu_addon_mount(p, scratch, 0x800, source, sizeof(source), point, sizeof(point),\n"
        "\t    \"/Applications/Preferences.app/Info.plist\", \"/Applications/Weather.app/Info.plist\",\n"
        "\t    &native_staged_union_stage, &native_staged_union_status);\n"
        "\tprintf(\"XGPU STOCKAPPS view=%d/%d\\n\", native_staged_union_stage, native_staged_union_status);\n"
        "}\n\n"
    )
    mount_anchor = "\tnative_owner_data_stage = 2;\n"
    mount_call = (
        "\t/* Still the OS volume's /private/var before Data mounts over it */\n"
        "\tnative_staged_apps_union(p, scratch);\n"
    )

    # Hunk 3: kern.unixnu_ipa_read root-only read-only offline IPA transfer window sysctl
    sysctl_snippet = (
        "\nextern int xuanyuan_ipa_window_read(uint64_t relative, uint32_t blocks, void *destination);\n"
        "static int\n"
        "sysctl_unixnu_ipa_read SYSCTL_HANDLER_ARGS\n"
        "{\n"
        "\t#pragma unused(oidp, arg1, arg2)\n"
        "\tif (kauth_cred_getuid(kauth_cred_get()) != 0) {\n"
        "\t\treturn EPERM;\n"
        "\t}\n"
        "\tstruct { uint32_t block_off; uint32_t block_cnt; } in_req;\n"
        "\tif (!req->newptr || req->newlen != sizeof(in_req)) {\n"
        "\t\treturn EINVAL;\n"
        "\t}\n"
        "\tint err = SYSCTL_IN(req, &in_req, sizeof(in_req));\n"
        "\tif (err) {\n"
        "\t\treturn err;\n"
        "\t}\n"
        "\tif (in_req.block_cnt == 0 || in_req.block_cnt > 64) {\n"
        "\t\treturn EINVAL;\n"
        "\t}\n"
        "\tsize_t bytes = (size_t)in_req.block_cnt * 4096U;\n"
        "\tvoid *kbuf = kalloc_data(bytes, Z_WAITOK);\n"
        "\tif (!kbuf) {\n"
        "\t\treturn ENOMEM;\n"
        "\t}\n"
        "\tint ok = xuanyuan_ipa_window_read((uint64_t)in_req.block_off, in_req.block_cnt, kbuf);\n"
        "\tif (!ok) {\n"
        "\t\tkfree_data(kbuf, bytes);\n"
        "\t\treturn EIO;\n"
        "\t}\n"
        "\terr = SYSCTL_OUT(req, kbuf, bytes);\n"
        "\tkfree_data(kbuf, bytes);\n"
        "\treturn err;\n"
        "}\n"
        "SYSCTL_PROC(_kern, OID_AUTO, unixnu_ipa_read, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,\n"
        "    0, 0, sysctl_unixnu_ipa_read, \"-\", \"Read-only offline IPA staging window\");\n"
    )

    # Strip any existing copies so `before` is exact phase2d + appsync-trust baseline
    before = raw_ke.replace(appsync_mounts, "").replace(union_fn, "").replace(mount_call, "").replace(sysctl_snippet, "")
    assert "[appsync-runtime]" not in before and "sysctl_unixnu_ipa_read" not in before
    kt = replace_once(before, anchor, anchor + appsync_mounts, "kern_exec:appsync_mounts")
    kt = replace_once(kt, owner_anchor, union_fn + owner_anchor, "kern_exec:staged_union_fn")
    kt = replace_once(kt, mount_anchor, mount_call + mount_anchor, "kern_exec:staged_union_call")
    kt = kt + sysctl_snippet

    udiff = "".join(difflib.unified_diff(
        before.splitlines(keepends=True),
        kt.splitlines(keepends=True),
        fromfile="a/bsd/kern/kern_exec.c",
        tofile="b/bsd/kern/kern_exec.c",
    ))
    xnu_patch_name = "zzzz-24B119-phase2e-appsync-xnu.patch"
    (XNU_PATCH_DIR / xnu_patch_name).write_text("diff --git a/bsd/kern/kern_exec.c b/bsd/kern/kern_exec.c\n" + udiff, newline="\n")

    series = XNU_PATCH_DIR / "series"
    lines = [l for l in series.read_text().splitlines() if l.strip() not in (trust_patch_name, xnu_patch_name)]
    lines.extend([trust_patch_name, xnu_patch_name])
    series.write_text("\n".join(lines) + "\n", newline="\n")
    print(f"Wrote clean Phase 2E patches: {trust_patch_name} + {xnu_patch_name} in {series}")


def sign_macho(unsigned: Path, signed: Path, identity: str, flags: int = 0,
               entitlements: dict | None = None, info_plist: Path | None = None,
               code_resources: Path | None = None, scratch: Path = APPSYNC_STAGE):
    cmd = [str(RCODESIGN), "sign", "--digest", "sha256", "--binary-identifier", identity]
    for bit, name in ((0x1, "host"), (0x100, "hard"), (0x200, "kill"), (0x400, "expires"),
                      (0x2000, "library"), (0x10000, "runtime")):
        if flags & bit:
            cmd += ["--code-signature-flags", name]
    if entitlements:
        ep = scratch / f"{signed.name}.entitlements.plist"
        ep.write_bytes(plistlib.dumps(entitlements))
        cmd += ["--entitlements-xml-file", str(ep)]
    if info_plist:
        cmd += ["--info-plist-file", str(info_plist)]
    if code_resources:
        cmd += ["--code-resources-file", str(code_resources)]
    subprocess.run([*cmd, str(unsigned), str(signed)], check=True)
    signed.chmod(0o755)


def parse_sig_24b119(path: Path):
    data = path.read_bytes()
    magic, cpu, subtype, _, commands, size = struct.unpack_from("<6I", data)
    if (magic, cpu) != (0xfeedfacf, 0x100000c) or (subtype & 0xffffff) not in (2, 0xc):
        raise ValueError(f"Expected arm64e (subtype 2 or 0xc): {path} got {subtype:#x}")
    at = 32
    ranges = []
    info = None
    for _ in range(commands):
        command, length = struct.unpack_from("<2I", data, at)
        if not 8 <= length <= 32 + size - at:
            raise ValueError(f"Invalid load command: {path}")
        if command == 0x1d and length == 16:
            ranges.append(struct.unpack_from("<2I", data, at + 8))
        if command == 0x19:
            count = struct.unpack_from("<I", data, at + 64)[0]
            if length != 72 + 80 * count:
                raise ValueError(f"Invalid segment command: {path}")
            for offset in range(at + 72, at + length, 80):
                if data[offset:offset + 16].rstrip(b"\0") == b"__info_plist":
                    width, location = struct.unpack_from("<QI", data, offset + 40)
                    if info is not None or location + width > len(data):
                        raise ValueError(f"Invalid embedded Info.plist: {path}")
                    info = data[location:location + width]
        at += length
    if len(ranges) != 1 or at != 32 + size:
        raise ValueError(f"Invalid signature command: {path}")
    start, sig_size = ranges[0]
    blob = data[start:start + sig_size]
    magic, bsize, count = struct.unpack_from(">3I", blob)
    if magic != 0xfade0cc0 or not 12 + count * 8 <= bsize <= len(blob):
        raise ValueError(f"Invalid signature superblob: {path}")
    slots = {}
    for slot, offset in struct.iter_unpack(">2I", blob[12:12 + 8 * count]):
        _, length = struct.unpack_from(">2I", blob, offset)
        if slot in slots or not 12 + 8 * count <= offset <= bsize - length or length < 8:
            raise ValueError(f"Invalid signature slot: {path}")
        slots[slot] = blob[offset:offset + length]
    cd = slots[0]
    magic, _, _, flags, hashes, identifier, special, pages, limit = struct.unpack_from(">9I", cd)
    hash_size, hash_kind, _, page_shift = struct.unpack_from(">4B", cd, 36)
    if magic != 0xfade0c02 or not 44 <= identifier < hashes:
        raise ValueError(f"Invalid CodeDirectory: {path}")
    identity = cd[identifier:hashes].split(b"\0", 1)[0].decode()
    entitlement = plistlib.loads(slots[5][8:]) if 5 in slots else {}
    if info is not None:
        slots[1] = info
    return data, start, slots, (identity, entitlement, flags, hashes, special, pages, limit, hash_size, hash_kind, page_shift)


def verify_sig_24b119(path: Path, extra: dict):
    data, start, slots, props = parse_sig_24b119(path)
    identity, entitlement, flags, hashes, special, pages, limit, hash_size, hash_kind, page_shift = props
    cd = slots[0]
    page = 1 << page_shift
    if (not (flags & 2) or (hash_size, hash_kind, page) != (32, 2, 4096) or
            limit != start or (start + page - 1) // page != pages or hashes + pages * 32 > len(cd)):
        raise ValueError(f"Invalid owner signature layout: {path}")
    for index in range(pages):
        digest = hashlib.sha256(data[index * page:min(start, (index + 1) * page)]).digest()
        if digest != cd[hashes + index * 32:hashes + (index + 1) * 32]:
            raise ValueError(f"Signature page {index} differs: {path}")
    for slot in range(1, special + 1):
        value = extra.get(slot, slots.get(slot))
        digest = hashlib.sha256(value).digest() if value is not None else bytes(32)
        if digest != cd[hashes - slot * 32:hashes - (slot - 1) * 32]:
            raise ValueError(f"Signature special slot {slot} differs: {path}")
    if any(slot > special for slot in extra):
        raise ValueError(f"Bundle metadata is not sealed: {path}")
    return {"identifier": identity, "entitlement_keys": sorted(entitlement), "flags": hex(flags),
            "sha256": hashlib.sha256(data).hexdigest(), "cdhash": hashlib.sha256(cd).hexdigest()[:40],
            "signed_pages": pages}


def add_dylib_24b119(data: bytes, name: str, expected_sha256: str) -> bytes:
    if hashlib.sha256(data).hexdigest() != expected_sha256:
        raise ValueError("OS executable SHA-256 mismatch")
    magic, cpu, subtype, kind, count, size = struct.unpack_from("<6I", data)
    if (magic, cpu, kind) != (0xfeedfacf, 0x100000c, 2) or (subtype & 0xffffff) not in (2, 0xc):
        raise ValueError(f"Expected arm64e MH_EXECUTE, got subtype={subtype:#x}")
    end = 32 + size
    at, replacements = 32, []
    foundation = b"/System/Library/Frameworks/Foundation.framework/Foundation"
    for _ in range(count):
        command, length = struct.unpack_from("<II", data, at)
        if command in (0xc, 0x80000018, 0x8000001f, 0x80000023):
            offset = struct.unpack_from("<I", data, at + 8)[0]
            dep = data[at + offset:at + length].split(b"\0", 1)[0]
            if dep == name.encode():
                raise ValueError("dependency already present")
            if dep == foundation:
                if command != 0xc:
                    raise ValueError("Foundation is not a required dependency")
                replacements.append((at + offset, length - offset))
        at += length
    assert at == end and len(replacements) == 1, f"replacements={len(replacements)}"
    raw = name.encode() + b"\0"
    start, length = replacements[0]
    assert len(raw) <= length, "adapter path too long"
    result = bytearray(data)
    result[start:start + length] = raw.ljust(length, b"\0")
    return bytes(result)


def build_appsync_runtime_24B119():
    """Compile & sign all 24B119 AppSync runtime binaries using 24B119's OWN OS binaries from 141-68953-104.dmg!"""
    APPSYNC_STAGE.mkdir(parents=True, exist_ok=True)
    runtime = APPSYNC_STAGE / "runtime"
    if runtime.exists():
        shutil.rmtree(runtime)
    for sub in ("lib", "libexec", "helper", "coreservices/SpringBoard.app"):
        (runtime / sub).mkdir(parents=True, exist_ok=True)

    parse_sig = parse_sig_24b119
    verify_sig = verify_sig_24b119

    # 1. Compile & sign UniXNUAppSync.dylib (clean pure ObjC runtime swizzling)
    objs = []
    for src_name in ("AppSync.m", "Signing.m", "BacklightMode.m"):
        obj = APPSYNC_STAGE / (src_name + ".o")
        subprocess.run([
            str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
            "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
            "-I", str(UPSTREAM_APPSYNC), "-c", str(UPSTREAM_APPSYNC / src_name), "-o", str(obj),
        ], check=True)
        objs.append(str(obj))
    dylib_unsigned = APPSYNC_STAGE / "UniXNUAppSync.dylib.unsigned"
    subprocess.run([
        str(LD64), "-dylib", "-arch", "arm64e",
        "-platform_version", "ios", "17.0", "17.5", "-syslibroot", str(SDK),
        "-install_name", "/usr/lib/UniXNUAppSync.dylib",
        "-compatibility_version", "3000", "-current_version", "5027.0.69",
        "-reexport_framework", "Foundation", "-framework", "Foundation",
        "-lobjc", "-lSystem", *objs, "-o", str(dylib_unsigned),
    ], check=True)
    dylib_out = runtime / "lib/UniXNUAppSync.dylib"
    sign_macho(dylib_unsigned, dylib_out, "org.unixnu.appsync")

    # 2. Copy & verify libunixnu-ldid.dylib (pure Mach-O ad-hoc signer)
    ldid_out = runtime / "lib/libunixnu-ldid.dylib"
    shutil.copy2(PREBUILT_LDID, ldid_out)
    ldid_out.chmod(0o755)

    # 3. Compile & sign unixnu-appinst (uses dynamic MIInstallerClient ABI verification!)
    appinst_obj = APPSYNC_STAGE / "unixnu-appinst.o"
    appinst_unsigned = APPSYNC_STAGE / "unixnu-appinst.unsigned"
    subprocess.run([
        str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
        "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-c",
        str(BH547 / "unixnu-appinst-24A446.m"), "-o", str(appinst_obj),
    ], check=True)
    subprocess.run([
        str(LD64), "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", str(SDK), "-framework", "Foundation", "-lobjc", "-lSystem",
        str(appinst_obj), "-o", str(appinst_unsigned),
    ], check=True)
    appinst_ent = {
        "application-identifier": "org.unixnu.appinst",
        "platform-application": True,
        "com.apple.private.mobileinstall.allowedSPI": [
            "Install",
            "InstallForLaunchServices",
            "InstallForInstallCoordination",
        ],
        "com.apple.security.exception.mach-lookup.global-name": [
            "com.apple.mobile.installd",
        ],
    }
    appinst_out = runtime / "libexec/unixnu-appinst"
    sign_macho(appinst_unsigned, appinst_out, "org.unixnu.appinst", entitlements=appinst_ent)

    # 4. Compile & sign 24B119 unixnu-requested-apps (offline UXIPAB01 installer + stock refresh + landscape launch!)
    req_obj = APPSYNC_STAGE / "unixnu-requested-apps.o"
    req_unsigned = APPSYNC_STAGE / "unixnu-requested-apps.unsigned"
    subprocess.run([
        str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
        "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-c",
        str(WORK_24B119 / "install_requested_apps_24B119.m"), "-o", str(req_obj),
    ], check=True)
    subprocess.run([
        str(LD64), "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", str(SDK), "-framework", "Foundation", "-lobjc", "-lSystem",
        str(req_obj), "-o", str(req_unsigned),
    ], check=True)
    req_ent = {
        "application-identifier": "org.unixnu.requested-apps",
        "platform-application": True,
        "com.apple.lsapplicationworkspace.rebuildappdatabases": True,
        "com.apple.private.InstallCoordination.allowed": True,
        "com.apple.private.coreservices.can-perform-rebuild-registration": True,
        "com.apple.private.coreservices.can-register-install-results": True,
        "com.apple.private.coreservices.canmaplsdatabase": True,
        "com.apple.private.mobileinstall.allowedSPI": [
            "InstallForLaunchServices",
            "InstallForDataMigrator",
        ],
        "com.apple.private.security.container-required": False,
        "com.apple.security.exception.mach-lookup.global-name": [
            "com.apple.mobile.installd",
            "com.apple.installcoordinationd",
        ],
        "com.apple.springboard.launchapplications": True,
        "com.apple.frontboard.launchapplications": True,
        "com.apple.backboardd.launchapplications": True,
    }
    req_out = runtime / "libexec/unixnu-requested-apps"
    sign_macho(req_unsigned, req_out, "org.unixnu.requested-apps", entitlements=req_ent)

    # 4b. Compile & sign 1-shot root SpringBoard LS guard (unixnu-sb-ls-guard)
    guard_obj = APPSYNC_STAGE / "unixnu-sb-ls-guard.o"
    guard_unsigned = APPSYNC_STAGE / "unixnu-sb-ls-guard.unsigned"
    subprocess.run([
        str(CLANG), "--target=arm64e-apple-ios17.0", "-isysroot", str(SDK),
        "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-c",
        str(WORK_24B119 / "sb_ls_guard_24B119.m"), "-o", str(guard_obj),
    ], check=True)
    subprocess.run([
        str(LD64), "-arch", "arm64e", "-platform_version", "ios", "17.0", "17.5",
        "-syslibroot", str(SDK), "-framework", "Foundation", "-lobjc", "-lSystem",
        str(guard_obj), "-o", str(guard_unsigned),
    ], check=True)
    guard_ent = {
        "application-identifier": "org.unixnu.sb-ls-guard",
        "platform-application": True,
        "com.apple.lsapplicationworkspace.rebuildappdatabases": True,
        "com.apple.private.coreservices.can-perform-rebuild-registration": True,
        "com.apple.private.coreservices.can-register-install-results": True,
        "com.apple.private.coreservices.canmaplsdatabase": True,
        "com.apple.private.security.container-required": False,
    }
    guard_out = runtime / "libexec/unixnu-sb-ls-guard"
    sign_macho(guard_unsigned, guard_out, "org.unixnu.sb-ls-guard", entitlements=guard_ent)

    # 5. Mount 24B119 OS DMG via apfs-fuse, extract 24B119's OWN installd / Helper / SpringBoard.app & stock app inventory!
    mnt = Path("/tmp/mnt-24B119-os-phase2e")
    mnt.mkdir(parents=True, exist_ok=True)
    subprocess.run([str(APFS_FUSE), "-o", "ro", str(OS_DMG), str(mnt)], check=True)
    signed_report = {}
    stock_files = {}
    try:
        os_root = mnt / "root"

        # Inventory all 24B119 staged_system_apps
        staged_dir = os_root / "private/var/staged_system_apps"
        for app_dir in sorted(staged_dir.glob("*.app")):
            info_p = app_dir / "Info.plist"
            if not info_p.is_file():
                continue
            info = plistlib.loads(info_p.read_bytes())
            bid = info.get("CFBundleIdentifier")
            exe_name = info.get("CFBundleExecutable")
            if not bid or not exe_name:
                continue
            exe_p = app_dir / exe_name
            if not exe_p.is_file():
                continue
            stock_files[bid] = {
                "path": "/Applications/" + app_dir.name,
                "staged": "/private/var/staged_system_apps/" + app_dir.name,
                "bytes": exe_p.stat().st_size,
            }
        print(f"Inventoried {len(stock_files)} native 24B119 stock system apps from 141-68953-104.dmg")

        # Copy 24B119 Helper & SpringBoard.app bundles (no symlinks inside addon!)
        bundles = {
            HELPER_REL: "helper",
            SPRINGBOARD_REL: "coreservices/SpringBoard.app",
        }
        for src_rel, dst_rel in bundles.items():
            dst = runtime / dst_rel
            shutil.copytree(os_root / src_rel, dst, dirs_exist_ok=True, symlinks=False)
            (dst / "UniXNUAppSync.runtime").write_text("24B119\n", encoding="ascii")

        # Inject /usr/lib/UniXNUAppSync.dylib into 24B119's OWN installd, Helper, and SpringBoard!
        targets = [
            ("usr/libexec/installd", "libexec/installd", False),
            (HELPER_REL + "/com.apple.MobileInstallationHelperService",
             "helper/com.apple.MobileInstallationHelperService", True),
            (SPRINGBOARD_REL + "/SpringBoard",
             "coreservices/SpringBoard.app/SpringBoard", True),
        ]
        for src_rel, dst_rel, is_bundle in targets:
            orig_path = os_root / src_rel
            orig_bytes = orig_path.read_bytes()
            orig_sha = sha256_bytes(orig_bytes)
            _, _, _, (identity, entitlement, flags, *_) = parse_sig(orig_path)
            patched_bytes = add_dylib_24b119(orig_bytes, "/usr/lib/UniXNUAppSync.dylib", orig_sha)
            unsigned_path = APPSYNC_STAGE / (Path(dst_rel).name + ".unsigned")
            unsigned_path.write_bytes(patched_bytes)
            target_path = runtime / dst_rel
            seals = {}
            info_p = None
            res_p = None
            if is_bundle:
                info_p = target_path.parent / "Info.plist"
                res_p = target_path.parent / "_CodeSignature/CodeResources"
                seals = {1: info_p.read_bytes(), 3: res_p.read_bytes()}
            sign_macho(unsigned_path, target_path, identity, flags=flags, entitlements=entitlement,
                       info_plist=info_p, code_resources=res_p)
            res = verify_sig(target_path, seals)
            assert res["identifier"] == identity, f"Identity mismatch for {dst_rel}"
            assert parse_sig(target_path)[3][1] == entitlement, f"Entitlements changed for {dst_rel}"
            signed_report[dst_rel] = {**res, "source_sha256": orig_sha, "source_flags": hex(flags)}
            print(f"  Patched & verified 24B119 {dst_rel}: id={identity} pages={res['signed_pages']} cdhash={res['cdhash']}")
    finally:
        subprocess.run(["umount", str(mnt)], check=False)

    for rel in ("lib/UniXNUAppSync.dylib", "lib/libunixnu-ldid.dylib",
                "libexec/unixnu-appinst", "libexec/unixnu-requested-apps",
                "libexec/unixnu-sb-ls-guard"):
        res = verify_sig(runtime / rel, {})
        signed_report[rel] = res
        print(f"  Verified {rel}: id={res['identifier']} pages={res['signed_pages']} cdhash={res['cdhash']}")

    (APPSYNC_STAGE / "runtime-signatures-24B119.json").write_text(json.dumps(signed_report, indent=2) + "\n")
    (APPSYNC_STAGE / "stock-apps-24B119.json").write_text(json.dumps(stock_files, indent=2) + "\n")
    return signed_report, stock_files


def pack_gpuaddon_trustcache_and_toml(signed_report: dict, stock_files: dict):
    """Update 24B119 launchd.plist + gpuaddon + trustcache + unixnu.toml cleanly."""
    ipa_manifest = json.loads((APPSYNC_STAGE / "ipa-manifest-24B119.json").read_text())
    runtime = APPSYNC_STAGE / "runtime"

    # Build unixnu-requested-apps.plist manifest
    intake_plist = {
        "apps": [
            {
                "bundle": a["bundle"],
                "version": a["version"],
                "bundle_version": a["bundle_version"],
                "bytes": a["bytes"],
                "sha256": a["sha256"],
            }
            for a in ipa_manifest["apps"]
        ],
        "system": sorted(stock_files.keys()),
        "stock_files": stock_files,
        # Launch PvZ Ultimate (LandscapeLeft/Right!) once all 4 IPAs install!
        "launch_test_bundle": "com.ultimate.pvz",
    }
    manifest_path = runtime / "libexec/unixnu-requested-apps.plist"
    manifest_path.write_bytes(plistlib.dumps(intake_plist))

    # Update 24B119 xpc/launchd.plist from existing gpuaddon to add org.unixnu.requested-apps
    batch_mod = runpy.run_path(str(BH547 / "patch_gpuaddon_batch.py"))
    parse_ngpu = batch_mod["parse_ngpuadd2"]
    encode_rec = batch_mod["encode_record"]
    cache_tool = runpy.run_path(str(BH547 / "history/pack-wifi-association.py"))

    addon_path = STAGE / "kernel.macho.gpuaddon"
    orig_rows = {row[0]: row[1:] for row in parse_ngpu(addon_path.read_bytes())}
    assert "xpc/launchd.plist" in orig_rows, "Missing 24B119 xpc/launchd.plist in gpuaddon"

    cache_obj = plistlib.loads(zlib.decompress(orig_rows["xpc/launchd.plist"][2]))
    job_key = f"/System/Library/LaunchDaemons/{JOB_LABEL}.plist"
    job = {
        "Label": JOB_LABEL,
        "ProgramArguments": ["/usr/libexec/unixnu-requested-apps"],
        "StartInterval": 45,
        "UserName": "root",
        "Umask": 0o77,
        "ProcessType": "Background",
    }
    cache_obj["LaunchDaemons"][job_key] = job
    cache_bytes = plistlib.dumps(cache_obj, fmt=plistlib.FMT_BINARY, sort_keys=False)
    cache_sig, cache_cdhash = cache_tool["detached_signature"](cache_bytes)
    print(f"Updated 24B119 xpc/launchd.plist (+{JOB_LABEL}, StartInterval=45s), cdhash={cache_cdhash}")

    # Rebuild NGPUADD2 cleanly (preserving all Phase 2A/2C/2D entries, replacing launchd.plist & appsync/*)
    new_rows = {
        k: v for k, v in orig_rows.items()
        if not k.startswith("appsync/") and k not in ("xpc/launchd.plist", "xpc/launchd.plist.sig", f"daemons/{JOB_LABEL}.plist")
    }
    new_rows["xpc/launchd.plist"] = (orig_rows["xpc/launchd.plist"][0], len(cache_bytes), zlib.compress(cache_bytes, 6))
    new_rows["xpc/launchd.plist.sig"] = (orig_rows["xpc/launchd.plist.sig"][0], len(cache_sig), zlib.compress(cache_sig, 6))
    job_bytes = plistlib.dumps(job)
    new_rows[f"daemons/{JOB_LABEL}.plist"] = (0o644, len(job_bytes), zlib.compress(job_bytes, 6))

    added_count = 0
    for f in sorted(runtime.rglob("*")):
        assert not f.is_symlink(), f"Symlink not allowed in NGPUADD2: {f}"
        if not f.is_file():
            continue
        rel = f.relative_to(runtime).as_posix()
        mode = 0o755 if rel in signed_report else (0o600 if rel.endswith("unixnu-requested-apps.plist") else (f.stat().st_mode & 0o777))
        raw = f.read_bytes()
        new_rows["appsync/" + rel] = (mode, len(raw), zlib.compress(raw, 6))
        added_count += 1

    body = b"".join(encode_rec(name, mode, raw_sz, comp) for name, (mode, raw_sz, comp) in new_rows.items())
    new_addon = struct.pack("<8sIIQ", b"NGPUADD2", len(new_rows), 0, 24 + len(body)) + body
    assert len(parse_ngpu(new_addon)) == len(new_rows)
    addon_path.write_bytes(new_addon)
    print(f"Updated {addon_path}: +{added_count} appsync files -> {len(new_rows)} entries, {len(new_addon)} B ({len(new_addon)/(1<<20):.2f} MiB)")

    # Update trustcache from Phase 2D snapshot (idempotent!)
    tc_path = STAGE / "kernel.macho.trustcache"
    tc_bak = STAGE / "kernel.macho.trustcache.phase2d.orig"
    if not tc_bak.exists():
        shutil.copy2(tc_path, tc_bak)
    cdhashes = [cache_cdhash] + [rec["cdhash"] for rec in signed_report.values()]
    tc_out = APPSYNC_STAGE / "trustcache.phase2e"
    subprocess.run([
        sys.executable, "-B", str(REF_24A446 / "UniXNU/scripts/trust-append-module.py"),
        str(tc_bak), str(tc_out), *cdhashes,
    ], check=True)
    shutil.copy2(tc_out, tc_path)
    print(f"Updated {tc_path}: appended {len(cdhashes)} Phase 2E CDHashes cleanly")

    # Update unixnu.toml: add owner-staged-apps=1 appsync=1 and adjust xy-shot/xy-shot2 for Boot 24 landscape capture!
    toml_path = STAGE / "unixnu.toml"
    txt = toml_path.read_text()
    m = re.search(r'^args = "([^"]+)"$', txt, re.M)
    assert m, "args line not found"
    args_str = m.group(1)
    for tok in ("owner-staged-apps=1", "appsync=1"):
        if tok not in args_str.split():
            args_str = args_str + " " + tok
    # Set xy-shot=15 (~30s Home/Lock) and xy-shot2=150 (~300s after 4 IPAs install & PvZ Ultimate landscape launch!)
    args_str = re.sub(r"\bxy-shot=\d+\b", "xy-shot=15", args_str)
    args_str = re.sub(r"\bxy-shot2=\d+\b", "xy-shot2=150", args_str)
    args_bytes = args_str.encode("ascii")
    assert len(args_bytes) <= 1023, f"args too long: {len(args_bytes)} > 1023!"
    txt = txt[:m.start(1)] + args_str + txt[m.end(1):]
    txt = re.sub(r'^title = ".*"$', 'title = "xuanyuan 24B119 iOS 27.2 iPhone19,7 Phase2E (AppSync + 52 Stock Apps + 4 IPAs + Landscape)"', txt, count=1, flags=re.M)
    toml_path.write_text(txt, newline="\n")
    print(f"Updated {toml_path}: owner-staged-apps=1 appsync=1 enabled, args={len(args_bytes)}/1023 bytes")


def main():
    patch_xnu_phase2e()
    signed_report, stock_files = build_appsync_runtime_24B119()
    pack_gpuaddon_trustcache_and_toml(signed_report, stock_files)
    print("PHASE 2E APPSYNC + STOCK APPS + 4-IPA OFFLINE INSTALLER APPLIED CLEANLY!")


if __name__ == "__main__":
    main()
