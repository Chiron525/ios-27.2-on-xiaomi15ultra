#!/usr/bin/env python3
"""Clean-room, parameterized Wave 77 baseband builder for Xiaomi 15 Ultra (xuanyuan, iOS 27.2 24B119).

Builds:
  1. Kernel archive: libQcomBaseband.a from repo-local package/qcom-baseband/ (BSD-2-Clause).
  2. Optional userland runtime (--dmgs ...): libXuanyuanBaseband.dylib + locally patched/re-signed
     CommCenter & abm-helper derived exclusively from the builder's own legally extracted 24B119 IPSW.

Zero hardcoded /root/work paths and zero proprietary blobs in repository.
"""

import argparse
from contextlib import contextmanager
import ctypes
import fcntl
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
DEFAULT_COMPONENT = REPO_ROOT / 'package/qcom-baseband'
DEFAULT_VERIFIER = REPO_ROOT / 'scripts/apply_phase2e.py'
USERLAND = HERE / 'xuanyuan_baseband_wave77.c'
USERLAND_CXX = HERE / 'xuanyuan_baseband_24B119_cxx.cpp'
HOST_TEST_CXX = HERE / 'xuanyuan_baseband_wave74_host_test.cpp'
BRIDGE_REVISION = 'dd0199cf3300764ed52b23f4a47761f91fab21a2'

SUPPORT = Path('System/Library/Frameworks/CoreTelephony.framework/Support')
ABM_SUPPORT = Path('System/Library/PrivateFrameworks/ABMHelper.framework/Support')
SHARED_CACHE = Path('System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e_x1')

CARRIER_UTILITIES = b'/usr/lib/CarrierBundleUtilities.dylib'
COMM_CENTER_BASE = b'/System/Library/Frameworks/CoreTelephony.framework/Support/libCommCenterBase.dylib'
TELEPHONY_CAPABILITIES = b'/usr/lib/libTelephonyCapabilities.dylib'
APPLE_BASEBAND_MANAGER = b'/System/Library/PrivateFrameworks/AppleBasebandManager.framework/AppleBasebandManager'
CORE_FOUNDATION = b'/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation'
LIBSYSTEM = b'/usr/lib/libSystem.B.dylib'
LIBRARY = 'libXuanyuanBaseband.dylib'
INSTALL_NAME = f'/usr/lib/{LIBRARY}'

DIGEST_HEADER = struct.Struct('<8sIII32s32s')
PAGE_RECORD = struct.Struct('<II')
PAGE_BYTES = 4096
MAX_DELTA_BYTES = 512 * 1024
MAX_DAEMON_BYTES = 64 * 1024 * 1024

SHOULD_IGNORE_RESETS_SYMBOL = '__ZN12capabilities3abs18shouldIgnoreResetsEv'
ABM_PERFORM_COMMAND_SYMBOLS = (
    '__ZN3abm6client14PerformCommandENSt3__110shared_ptrINS0_7ManagerEEERKNS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEPvPSD_',
    '__ZN3abm6client14PerformCommandENSt3__110shared_ptrINS0_7ManagerEEERKNS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEU13block_pointerFvN12TelephonyXPC6ResultEPvESF_',
)
STOCK_SHA256 = '0a8eead80d5678c496c83cf987b913eacea856070f55ad7fdb69339e982d6c65'
ABM_STOCK_SHA256 = '8aab4517b334d18a2595d1e21739b5c5ae5be2cf3139f2f89c7adead0ce9b619'
ABM_STOCK_SIZE = 82512
ABM_SUPPORT_SIBLINGS = ()
STOCK_DYLIB_SHA256 = {
    'libTelephonyCapabilities.dylib': 'f5d0d7caab0ea6671f67b6b587366d81962ce8abedcbe61e06a9562f7936d5d5',
    'libTelephonyUtilDynamic.dylib': '9d93dce1720732fd6107b4e782da5be3e23297dff9dec7f5749509517adbee56',
}
PATCH_SIG = bytes.fromhex('10093fd78000003428008012680200b920008052')
PATCH_SITES = (0x91ca4, 0x94b08)
PATCH_WORD = bytes.fromhex('f4ffff17')
PATCH_BRANCH_TARGET = bytes.fromhex('000080520f000014')

CAPABILITIES = (
    ('_ZN12capabilities3abs10shouldBootEv', False, 1, 0x1ee41f898, 0x1ee41f7e2),
    ('_ZN12capabilities3abs26shouldPanicOnBasebandResetEv', False, 1, 0x1ee41f8c8, 0x1ee41f7e6),
    ('_ZN12capabilities5radio25getPacketFilteringVersionEv', True, 4, 0x1ee420db0, 0x1ee420d44),
    ('_ZN12capabilities2ct24supportedPDPContextCountEv', True, 8, 0x1ee420638, 0x1ee420630),
    ('_ZN12capabilities2ct45supportsSimultaneousNRStandaloneInDualSIMModeEv', True, 1, 0x1ee420918, 0x1ee4202db),
    ('_ZN12capabilities2ct30supportsEmergencyQMIExtensionsEv', True, 1, 0x1ee420878, 0x1ee4202c8),
    ('_ZN12capabilities2ct29getProvisioningProfileSupportEv', True, 4, 0x1ee420730, 0x1ee42034c),
    ('_ZN12capabilities2ct23supportedVinylSlotCountEv', True, 8, 0x1ee420530, 0x1ee420528),
)
SUPPORT_SIBLINGS = (
    'CTParser.framework',
    'CommCenterMobileHelper', 'CommCenterRootHelper',
    'CompressionConfig.plist', 'SE13Overrides.plist', 'TextToBinaryMap.plist',
    'default_factors_800.pb', 'default_factors_801.pb', 'default_factors_802.pb',
    'default_factors_803.pb', 'default_factors_861.pb', 'default_tech.plist',
    'lasdcdma.db', 'lasdgsm.db', 'lasdlte.db', 'lasdnr.db', 'lasdscdma.db',
    'lasdumts.db', 'tech_config.plist',
)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def file_info(path: Path) -> dict:
    return {'bytes': path.stat().st_size, 'sha256': sha256(path)}


def write_json(path: Path, value: object) -> None:
    path.write_text(json.dumps(value, sort_keys=True, indent=2) + '\n', newline='\n')


def macho_commands(data: bytes):
    magic, cpu, subtype, kind, count, size = struct.unpack_from('<6I', data)
    if (magic, cpu) != (0xfeedfacf, 0x100000c) or (subtype & 0xffffff) not in (2, 0xc):
        raise ValueError(f'Expected a thin arm64e Mach-O, got {magic:#x}/{cpu:#x}/{subtype:#x}')
    end, at = 32 + size, 32
    commands = []
    for _ in range(count):
        command, length = struct.unpack_from('<II', data, at)
        if not 8 <= length <= end - at:
            raise ValueError('Invalid Mach-O load command')
        commands.append((command, at, length))
        at += length
    if at != end:
        raise ValueError('Invalid Mach-O load command table')
    return kind, subtype, commands


def write_delta(path: Path, stock: bytes, updated: bytes) -> None:
    basis = stock[:len(updated)].ljust(len(updated), b'\0')
    pages = []
    for offset in range(0, len(updated), PAGE_BYTES):
        page = updated[offset:offset + PAGE_BYTES]
        if page != basis[offset:offset + len(page)]:
            pages.append(PAGE_RECORD.pack(offset, len(page)) + page)
    header = DIGEST_HEADER.pack(
        b'XBTDEL01', len(stock), len(updated), len(pages),
        hashlib.sha256(stock).digest(), hashlib.sha256(updated).digest(),
    )
    path.write_bytes(header + b''.join(pages))


@contextmanager
def mount_dmg(apfs_fuse: Path, dmgs: Path, work: Path, name: str):
    mount = work / name
    mount.mkdir()
    try:
        subprocess.run([str(apfs_fuse), '-o', 'ro', str(dmgs / name), str(mount)], check=True, timeout=60)
        if not mount.is_mount():
            raise ValueError(f'APFS mount did not become available: {name}')
        yield mount / 'root'
    finally:
        if mount.is_mount():
            subprocess.run(['fusermount', '-u', str(mount)], check=True, timeout=30)
        mount.rmdir()


def build_kernel(work: Path, component: Path, compile_record: Path) -> dict:
    if not (component / 'baseband/coachz_baseband.cpp').is_file():
        raise ValueError(f'Missing QcomBaseband source at {component}')
    if not compile_record.is_file():
        raise ValueError(f'Missing XNU IOPlatformExpert compile record at {compile_record}')
    record = json.loads(compile_record.read_text().strip().rstrip(','))
    source = component / 'baseband/coachz_baseband.cpp'
    obj = work / 'coachz_baseband.o'
    command = record['arguments'].copy()
    if command.count(record['file']) != 1 or command[command.index('-xc++') + 1] != record['file']:
        raise ValueError('IOPlatformExpert compile record does not name one C++ source')
    command[command.index(record['file'])] = str(source)
    command[command.index('-o') + 1] = str(obj)
    for flag in ('-MF', '-MT', '-MJ'):
        if flag in command:
            index = command.index(flag)
            del command[index:index + 2]
    command.extend([
        '-I', str(component / 'baseband'), '-I', str(component / 'ipa'), '-mgeneral-regs-only',
        # Xuanyuan IPA v5.5 endpoints. DPM encodes AP TX as modem RX and AP RX as modem TX.
        '-DCBD_SM8750_DATA=1', '-DCBD_IPA_AP_MODEM_TX=2u', '-DCBD_IPA_AP_MODEM_RX=24u',
        '-DCBD_DL_MAX_SIZE=8192u',
        '-Os', '-Wno-error',
    ])
    with (work / 'coachz_baseband.log').open('w', newline='\n') as log:
        result = subprocess.run(command, cwd=record['directory'], stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError((work / 'coachz_baseband.log').read_text()[-9000:])
    kind, _, _ = macho_commands(obj.read_bytes())
    if kind != 1:
        raise ValueError('Kernel bridge has unexpected Mach-O file type')
    # Export __GLOBAL__sub_I_coachz_baseband.cpp as a global symbol and rename
    # __DATA,__mod_init_func -> __mod_init_funx so XuanyuanModem.cpp invokes it
    # exactly once after the prelinked kext metaclasses are ready.
    obj_data = bytearray(obj.read_bytes())
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from('<8I', obj_data, 0)
    pos = 32
    exported_init = False
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', obj_data, pos)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', obj_data, pos + 64)[0]
            for k in range(nsects):
                so = pos + 72 + k * 80
                sect = obj_data[so:so + 16].split(b'\x00', 1)[0]
                seg = obj_data[so + 16:so + 32].split(b'\x00', 1)[0]
                if seg == b'__DATA' and sect == b'__mod_init_func':
                    obj_data[so:so + 16] = b'__mod_init_funx'.ljust(16, b'\x00')
        elif cmd == 0x2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', obj_data, pos + 8)
            for k in range(nsyms):
                no = symoff + k * 16
                strx, ntype, _, _, _ = struct.unpack_from('<IBBHQ', obj_data, no)
                end_str = obj_data.index(b'\x00', stroff + strx)
                name = bytes(obj_data[stroff + strx:end_str]).decode('latin1', 'replace')
                if name.startswith('__GLOBAL__sub_I_'):
                    obj_data[no + 4] = ntype | 0x01
                    exported_init = True
        pos += cmdsize
    obj.write_bytes(bytes(obj_data))
    if not exported_init:
        raise ValueError('Kernel bridge is missing __GLOBAL__sub_I_coachz_baseband.cpp')
    archive = work / 'libQcomBaseband.a'
    subprocess.run(['llvm-ar', 'rcsD', str(archive), str(obj)], check=True)
    if subprocess.check_output(['llvm-ar', 't', str(archive)], text=True).splitlines() != [obj.name]:
        raise ValueError('Unexpected QcomBaseband archive members')
    symbols = subprocess.check_output(['llvm-nm', '-g', '--defined-only', str(obj)], text=True)
    for symbol in (
        '_coachz_baseband_enabled', '_coachz_baseband_configure',
        '_coachz_baseband_poll', '_coachz_baseband_qrtr',
        '_coachz_baseband_get_data_state',
    ):
        if not re.search(rf'\b{symbol}$', symbols, re.M):
            raise ValueError(f'Kernel bridge is missing {symbol}')
    print(f'Built {archive.name} ({archive.stat().st_size} bytes)', flush=True)
    return {
        'compile_record': str(compile_record),
        'compile_record_sha256': sha256(compile_record),
        'source_sha256': sha256(source),
        'object': file_info(obj),
        'archive': file_info(archive),
        'warnings': (work / 'coachz_baseband.log').read_text().count('warning:'),
    }


def macho_segments(data: bytes):
    _, _, commands = macho_commands(data)
    for command, at, length in commands:
        if command == 0x19:
            if length < 72:
                raise ValueError('Truncated LC_SEGMENT_64')
            values = struct.unpack_from('<16s4Q4I', data, at + 8)
            if length != 72 + values[7] * 80:
                raise ValueError('Unexpected LC_SEGMENT_64 section count')
            yield values[0].rstrip(b'\0'), *values[1:7], at, length


def dependent_paths(data: bytes, command_type: int) -> list:
    _, _, commands = macho_commands(data)
    result = []
    for cmd, at, length in commands:
        if cmd == command_type:
            if length < 24:
                raise ValueError('Truncated LC_LOAD_DYLIB/LC_ID_DYLIB')
            offset, = struct.unpack_from('<I', data, at + 8)
            if not 24 <= offset < length:
                raise ValueError('Invalid dylib string offset')
            name, terminator, _ = data[at + offset:at + length].partition(b'\0')
            if not name or not terminator:
                raise ValueError('Invalid dylib path')
            result.append(name)
    return result


def inject_baseband_dylib(updated: bytearray, name: str) -> dict:
    kind, _, commands = macho_commands(updated)
    path = INSTALL_NAME.encode()
    dependency_commands = (0xc, 0x20, 0x80000018, 0x8000001f, 0x80000023)
    if kind != 2 or any(path in dependent_paths(updated, cmd) for cmd in dependency_commands):
        raise ValueError(f'Expected an executable without the baseband dependency: {name}')
    count, size = struct.unpack_from('<II', updated, 16)
    end = 32 + size
    text, = (segment for segment in macho_segments(updated) if segment[0] == b'__TEXT')
    _, _, _, file_offset, file_size, _, init_protection, at, length = text
    text_offset, = (
        struct.unpack_from('<I', updated, section + 48)[0]
        for section in range(at + 72, at + length, 80)
        if updated[section:section + 32] == b'__text'.ljust(16, b'\0') + b'__TEXT'.ljust(16, b'\0')
    )
    command_size = (24 + len(path) + 1 + 7) & ~7
    if (file_offset or init_protection != 5 or count != len(commands) or end % 8
            or not end + command_size <= text_offset < file_size
            or any(updated[end:end + command_size])):
        raise ValueError(f'Insufficient zero-filled load command headroom before __TEXT,__text in {name}')
    command = struct.pack('<6I', 0xc, command_size, 24, 0, 0, 0) + path + b'\0'
    updated[end:end + command_size] = command.ljust(command_size, b'\0')
    struct.pack_into('<II', updated, 16, count + 1, size + command_size)
    return {'offset': end, 'bytes': command_size, 'text_offset': text_offset}


def patch_commcenter(path: Path):
    stock = path.read_bytes()
    if hashlib.sha256(stock).hexdigest() != STOCK_SHA256:
        raise ValueError('Stock CommCenter SHA-256 mismatch')
    sites = tuple(match.start() for match in re.finditer(re.escape(PATCH_SIG), stock))
    if sites != PATCH_SITES:
        raise ValueError(f'Unexpected CommCenter signature locations: {sites!r}')
    updated = bytearray(stock)
    for site in sites:
        at = site + 4
        if stock[at - 0x30:at - 0x28] != PATCH_BRANCH_TARGET:
            raise ValueError(f'Unexpected CommCenter branch destination at {at - 0x30:#x}')
        updated[at:at + 4] = PATCH_WORD
    return stock, updated


def resign_executable(updated: bytearray, original, identifier: str, name: str) -> list:
    stock, signature, slots, properties = original
    identity, _, flags, hash_offset, _, page_count, code_limit, hash_size, hash_kind, page_shift = properties
    if (identity, flags, code_limit, hash_size, hash_kind, page_shift) != (
            identifier, 2, signature, 32, 2, 12) or not {5, 7} <= slots.keys():
        raise ValueError(f'Unexpected ad hoc signature or entitlement layout in {name}')
    if (len(updated) != len(stock) or updated[signature:] != stock[signature:]
            or slots.get(0x10000) != bytes.fromhex('fade0b0100000008')):
        raise ValueError(f'Signature bytes changed before re-signing {name}')
    _, superblob_size, entries = struct.unpack_from('>III', stock, signature)
    if superblob_size > len(stock) - signature:
        raise ValueError(f'Invalid signature superblob length in {name}')
    offsets = [offset for slot, offset in struct.iter_unpack(
        '>II', stock[signature + 12:signature + 12 + entries * 8]) if slot == 0]
    offset, = offsets
    directory = signature + offset
    if stock[directory:directory + len(slots[0])] != slots[0]:
        raise ValueError(f'CodeDirectory location does not match verifier for {name}')
    changed_pages = []
    for page in range(page_count):
        start = page * PAGE_BYTES
        end = min(start + PAGE_BYTES, code_limit)
        if updated[start:end] != stock[start:end]:
            digest_at = directory + hash_offset + page * hash_size
            updated[digest_at:digest_at + hash_size] = hashlib.sha256(updated[start:end]).digest()
            changed_pages.append(page)
    return changed_pages


def sign_patched_executable(path: Path, updated: bytearray, original, identifier: str, parse_sig):
    load = inject_baseband_dylib(updated, path.name)
    pages = resign_executable(updated, original, identifier, path.name)
    path.write_bytes(updated)
    path.chmod(0o755)
    signed = parse_sig(path)
    stock_kind, stock_subtype, stock_commands = macho_commands(original[0])
    kind, subtype, commands = macho_commands(signed[0])
    if ((kind, subtype) != (stock_kind, stock_subtype)
            or commands != stock_commands + [(0xc, load['offset'], load['bytes'])]
            or signed[0][32:load['offset']] != original[0][32:load['offset']]
            or dependent_paths(signed[0], 0xc).count(INSTALL_NAME.encode()) != 1):
        raise ValueError(f'Unexpected post-signing load commands in {path.name}')
    if signed[3][:3] != original[3][:3] or any(signed[2].get(slot) != original[2][slot] for slot in (5, 7)):
        raise ValueError(f'Re-signing changed identifier, flags or entitlement bytes in {path.name}')
    return signed[0], load | {'changed_signed_pages': pages}


def replay_delta(path: Path, stock: bytes):
    delta = path.read_bytes()
    if len(delta) < DIGEST_HEADER.size:
        raise ValueError('Truncated CommCenter XBTDEL01 header')
    magic, before_size, after_size, pages, before, after = DIGEST_HEADER.unpack_from(delta)
    if (magic != b'XBTDEL01' or not 0 < len(delta) <= MAX_DELTA_BYTES
            or not 0 < before_size <= MAX_DAEMON_BYTES or not 0 < after_size <= MAX_DAEMON_BYTES
            or not 0 < pages <= 256 or before_size != len(stock) or before != hashlib.sha256(stock).digest()):
        raise ValueError('Invalid CommCenter XBTDEL01 header')
    updated = bytearray(stock[:after_size].ljust(after_size, b'\0'))
    cursor, previous_end = DIGEST_HEADER.size, 0
    for _ in range(pages):
        if len(delta) - cursor < PAGE_RECORD.size:
            raise ValueError('Truncated CommCenter page record')
        offset, length = PAGE_RECORD.unpack_from(delta, cursor)
        cursor += PAGE_RECORD.size
        if (offset % PAGE_BYTES or offset < previous_end or not 0 < length <= PAGE_BYTES
                or offset + length > after_size or cursor + length > len(delta)):
            raise ValueError('Invalid CommCenter delta page extent')
        updated[offset:offset + length] = delta[cursor:cursor + length]
        cursor += length
        previous_end = offset + length
    if cursor != len(delta) or hashlib.sha256(updated).digest() != after:
        raise ValueError('CommCenter delta replay does not seal the result')
    return bytes(updated), pages


def text_symbols(path: Path) -> dict:
    symbols = {}
    for line in subprocess.check_output(['llvm-nm', '-n', str(path)], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[1] in ('T', 't', 's'):
            symbols[fields[2]] = int(fields[0], 16)
    return symbols


def code_words(data: bytes, address: int, count: int):
    text, = (segment for segment in macho_segments(data) if segment[0] == b'__TEXT')
    _, start, _, file_offset, file_size, _, init_protection, _, _ = text
    offset = address - start
    if init_protection != 5 or not 0 <= offset <= file_size - count * 4:
        raise ValueError(f'Code address outside executable __TEXT: {address:#x}')
    return struct.unpack_from(f'<{count}I', data, file_offset + offset)


def extract_baseband_images(work: Path, apfs_fuse: Path, dmgs: Path, ipsw: Path) -> Path:
    extracted = work / 'extracted'
    extracted.mkdir()
    with mount_dmg(apfs_fuse, dmgs, work, '141-68931-108.dmg') as root:
        for name in (*STOCK_DYLIB_SHA256, Path(APPLE_BASEBAND_MANAGER.decode()).name):
            subprocess.run(
                [str(ipsw), 'dyld', 'macho', str(root / SHARED_CACHE), name, '--extract', '--output', str(extracted)],
                check=True, timeout=90,
            )
    return extracted


def verify_abm_perform_commands(extracted: Path, commcenter_path: Path, commcenter_data: bytes) -> dict:
    install_name = APPLE_BASEBAND_MANAGER.decode()
    abm_path = extracted / Path(install_name).name
    if dependent_paths(abm_path.read_bytes(), 0x0d) != [APPLE_BASEBAND_MANAGER]:
        raise ValueError('Unexpected install name for extracted 24B119 AppleBasebandManager')
    exports = subprocess.check_output(['llvm-objdump', '--macho', '--exports-trie', str(abm_path)], text=True)
    exported = set(re.findall(r'^0x[0-9a-fA-F]+\s+(\S+)', exports, re.MULTILINE))
    missing = set(ABM_PERFORM_COMMAND_SYMBOLS) - exported
    if missing:
        raise ValueError(f'Missing 24B119 AppleBasebandManager exports: {sorted(missing)}')
    if APPLE_BASEBAND_MANAGER not in dependent_paths(commcenter_data, 0x0c):
        raise ValueError('24B119 CommCenter does not load AppleBasebandManager')
    imports = subprocess.check_output(['llvm-nm', '-m', '--undefined-only', str(commcenter_path)], text=True)
    imported = set(re.findall(r'\(undefined\) +external +(\S+) \(from AppleBasebandManager\)$',
                              imports, re.MULTILINE))
    missing = set(ABM_PERFORM_COMMAND_SYMBOLS) - imported
    if missing:
        raise ValueError(f'Missing 24B119 CommCenter imports from AppleBasebandManager: {sorted(missing)}')
    return {'install_name': install_name, 'dsc_exports': ABM_PERFORM_COMMAND_SYMBOLS,
            'commcenter_imports': ABM_PERFORM_COMMAND_SYMBOLS}


def test_capabilities(work: Path, extracted: Path, macho_include: Path) -> dict:
    for name, digest in STOCK_DYLIB_SHA256.items():
        if sha256(extracted / name) != digest:
            raise ValueError(f'Unexpected 24B119 extraction digest for {name}')
    decoder = work / 'bb-host-validator.so'
    subprocess.run(
        ['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fPIC', '-shared', '-DBB_HOST_TEST',
         '-D__LITTLE_ENDIAN__=1', '-isystem', str(macho_include / 'foreign'), '-isystem', str(macho_include),
         str(USERLAND), '-o', str(decoder)],
        check=True,
    )

    class Cache(ctypes.Structure):
        _fields_ = [('guard', ctypes.c_uint64), ('value', ctypes.c_uint64)]

    validator = ctypes.CDLL(str(decoder))
    decode = validator.bb_decode_cache
    decode.argtypes = [ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint32), ctypes.c_size_t,
                       ctypes.c_bool, ctypes.c_uint, ctypes.POINTER(Cache)]
    decode.restype = ctypes.c_bool
    locate = validator.bb_locate_cache
    locate.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_bool, ctypes.c_uint, ctypes.POINTER(Cache)]
    locate.restype = ctypes.c_bool

    cap_path = extracted / 'libTelephonyCapabilities.dylib'
    cap_data = cap_path.read_bytes()
    symbols = text_symbols(cap_path)
    ignore_resets_address = 0x1ccd314c0
    if symbols.get(SHOULD_IGNORE_RESETS_SYMBOL) != ignore_resets_address:
        raise ValueError(f'Expected 24B119 {SHOULD_IGNORE_RESETS_SYMBOL} at {ignore_resets_address:#x}')
    if code_words(cap_data, ignore_resets_address, 2) != (0x52800000, 0xd65f03c0):
        raise ValueError(f'Unexpected 24B119 instructions for {SHOULD_IGNORE_RESETS_SYMBOL}')
    segments = tuple(macho_segments(cap_data))
    dirty, = (segment for segment in segments if segment[0] == b'__DATA_DIRTY')
    text, = (segment for segment in segments if segment[0] == b'__TEXT')
    _, text_address, _, text_file_offset, text_file_size, _, _, text_command, _ = text
    results = {}
    with cap_path.open('rb') as cap_file, mmap.mmap(
        cap_file.fileno(), text_file_size, access=mmap.ACCESS_COPY, offset=text_file_offset,
    ) as image:
        struct.pack_into('<Q', image, text_command + 40, 0x4000)
        mapped_header = ctypes.addressof(ctypes.c_char.from_buffer(image))
        image_slide = mapped_header - text_address
        for symbol, framed, width, guard, value in CAPABILITIES:
            address = symbols['_' + symbol]
            count = 13 if framed else 7
            words = code_words(cap_data, address, count)
            instructions = (ctypes.c_uint32 * count)(*words)
            mapped_cache = Cache()
            if not locate(mapped_header, address + image_slide, framed, width, ctypes.byref(mapped_cache)):
                raise ValueError(f'Host locator rejected shared-cache layout for {symbol}')
            if (mapped_cache.guard, mapped_cache.value) != (guard + image_slide, value + image_slide):
                raise ValueError(f'Host locator returned wrong shared-cache addresses for {symbol}')
            for slide in (0, 0x24000000):
                output = Cache()
                if not decode(address + slide, instructions, count, framed, width, ctypes.byref(output)):
                    raise ValueError(f'Host prologue decoder rejected real 24B119 symbol {symbol}')
                if (output.guard, output.value) != (guard + slide, value + slide):
                    raise ValueError(f'Host decoder returned wrong addresses for {symbol}')
            if dirty[6] != 3 or not (dirty[1] <= guard < dirty[1] + dirty[2]
                                     and dirty[1] <= value <= dirty[1] + dirty[2] - width):
                raise ValueError(f'Cache for {symbol} is outside writable __DATA_DIRTY')
            results[symbol] = {'instruction_count': count, 'width': width}

    util_path = extracted / 'libTelephonyUtilDynamic.dylib'
    util_data = util_path.read_bytes()
    util_symbols = text_symbols(util_path)
    get_pc = util_symbols['_TelephonyCapabilitiesGetHardwareModel']
    set_pc = util_symbols['_TelephonyCapabilitiesSetHardwareModelFromString']
    parse_pc = util_symbols['_TelephonyUtilParseHardwareModel']
    once_pc = util_symbols['_TelephonyCapabilitiesGetHardwareModel.sOnce']
    getter = code_words(util_data, get_pc, 7)
    setter = code_words(util_data, set_pc, 22)
    if (getter[1:4] != (0xf9444d08, 0xb100051f, 0x54000081) or once_pc != 0x1ebf6a898
            or getter[5:] != (0x91220000, 0xd65f03c0)
            or setter[7:9] != (0x910003e1, 0x97ff84ab)
            or set_pc + 8 * 4 + (0x3ff84ab - 0x4000000) * 4 != parse_pc
            or setter[11] != 0x340000c0 or setter[-1] != 0x552002bf):
        raise ValueError('24B119 telephony hardware-model getter/setter ABI mismatch')
    return {'dylib_sha256': STOCK_DYLIB_SHA256, 'getters': results, 'hardware_model_abi_verified': True,
            'shared_cache_nonzero_text_fileoff_verified': True, 'should_ignore_resets_verified': True}


def test_ims_userland(work: Path, macho_include: Path) -> str:
    obj = work / 'bb-ims-host.o'
    binary = work / 'bb-ims-host'
    common = ['-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
              '-fno-sanitize-recover=all', '-fno-omit-frame-pointer', '-DBB_IMS_HOST_TEST']
    subprocess.run(
        ['clang', '-std=c11', *common, '-DBB_HOST_TEST', '-D__LITTLE_ENDIAN__=1',
         '-isystem', str(macho_include / 'foreign'), '-isystem', str(macho_include),
         '-c', str(USERLAND), '-o', str(obj)],
        check=True,
    )
    subprocess.run(
        ['clang++', '-std=c++17', *common, '-fno-exceptions', '-fno-rtti', '-pthread',
         str(USERLAND_CXX), str(HOST_TEST_CXX), str(obj), '-o', str(binary)],
        check=True,
    )
    output = subprocess.check_output([str(binary)], text=True, timeout=30).strip()
    print(output, flush=True)
    return output


def link_userland(work: Path, clang: Path, ld64: Path, sdk: Path) -> Path:
    obj = work / 'xuanyuan_baseband.o'
    obj_cxx = work / 'xuanyuan_baseband_cxx.o'
    dylib = work / f'{LIBRARY}.unsigned'
    media_stub = work / 'libCommCenterBase-24B119.tbd'
    media_stub.write_text(
        "--- !tapi-tbd-v3\narchs: [ arm64e ]\nplatform: ios\n"
        f"install-name: '{COMM_CENTER_BASE.decode()}'\n"
        "current-version: 1.0\ncompatibility-version: 1.0\n"
        "exports:\n  - archs: [ arm64e ]\n"
        "    symbols: [ __ZN2sd28IMSSubscriberConfigInterface21shouldUseAPMediaStackEbbb ]\n"
        "...\n",
        newline='\n',
    )
    caps_stub = work / 'libTelephonyCapabilities-24B119.tbd'
    caps_stub.write_text(
        "--- !tapi-tbd-v3\narchs: [ arm64e ]\nplatform: ios\n"
        f"install-name: '{TELEPHONY_CAPABILITIES.decode()}'\n"
        "current-version: 1.0\ncompatibility-version: 1.0\n"
        "exports:\n  - archs: [ arm64e ]\n"
        f"    symbols: [ {SHOULD_IGNORE_RESETS_SYMBOL} ]\n"
        "...\n",
        newline='\n',
    )
    abm_stub = work / 'AppleBasebandManager-24B119.tbd'
    abm_stub.write_text(
        "--- !tapi-tbd-v3\narchs: [ arm64e ]\nplatform: ios\n"
        f"install-name: '{APPLE_BASEBAND_MANAGER.decode()}'\n"
        "current-version: 1.0\ncompatibility-version: 1.0\n"
        "exports:\n  - archs: [ arm64e ]\n"
        f"    symbols: [ {', '.join(ABM_PERFORM_COMMAND_SYMBOLS)} ]\n"
        "...\n",
        newline='\n',
    )
    common = [str(clang), '-target', 'arm64e-apple-ios17.0', '-isysroot', str(sdk),
              '-O2', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror']
    subprocess.run([*common, '-std=c11', '-fblocks', '-c', str(USERLAND), '-o', str(obj)], check=True)
    subprocess.run([*common, '-std=c++17', '-fno-exceptions', '-fno-rtti',
                    '-c', str(USERLAND_CXX), '-o', str(obj_cxx)], check=True)
    subprocess.run(
        [str(ld64), '-arch', 'arm64e', '-platform_version', 'ios', '17.0', '17.5', '-syslibroot', str(sdk),
         '-dylib', '-install_name', INSTALL_NAME, '-lSystem', '-framework', 'CoreFoundation',
         '-weak_library', str(sdk / 'usr/lib/CarrierBundleUtilities.tbd'), '-weak_library', str(media_stub),
         '-weak_library', str(caps_stub), '-weak_library', str(abm_stub), str(obj), str(obj_cxx), '-o', str(dylib)],
        check=True,
    )
    return dylib


def verify_userland_dependencies(dylib: bytes, abm_stock: bytes) -> None:
    required = set(dependent_paths(dylib, 0x0c))
    weak = set(dependent_paths(dylib, 0x80000018))
    stock_required = set(dependent_paths(abm_stock, 0x0c))
    if required != {LIBSYSTEM, CORE_FOUNDATION} or not required <= stock_required:
        raise ValueError(f'Unexpected mandatory abm-helper dependencies: {required}')
    if weak != {CARRIER_UTILITIES, COMM_CENTER_BASE, TELEPHONY_CAPABILITIES, APPLE_BASEBAND_MANAGER}:
        raise ValueError(f'Unexpected weak baseband interpose dependencies: {weak}')


def build_runtime(work: Path, args) -> dict:
    verifier = runpy.run_path(str(args.verifier))
    parse_sig, verify_sig = verifier['parse_sig_24b119'], verifier['verify_sig_24b119']
    stock_path = work / 'CommCenter.stock'
    abm_stock_path = work / 'abm-helper.stock'
    with mount_dmg(args.apfs_fuse, args.dmgs, work, '141-68953-104.dmg') as root:
        support = root / SUPPORT
        shutil.copyfile(support / 'CommCenter', stock_path)
        siblings = tuple(sorted(entry.name for entry in support.iterdir() if entry.name != 'CommCenter'))
        if siblings != tuple(sorted(SUPPORT_SIBLINGS)):
            raise ValueError(f'Unexpected stock CoreTelephony Support siblings: {siblings}')
        inventory = sorted(str(entry.relative_to(support)) for entry in support.rglob('*')
                           if entry.name != 'CommCenter')
        abm_support = root / ABM_SUPPORT
        abm_siblings = tuple(sorted(entry.name for entry in abm_support.iterdir() if entry.name != 'abm-helper'))
        if abm_siblings != ABM_SUPPORT_SIBLINGS:
            raise ValueError(f'Unexpected stock ABMHelper Support siblings: {abm_siblings}')
        shutil.copyfile(abm_support / 'abm-helper', abm_stock_path)

    stock, updated = patch_commcenter(stock_path)
    verify_sig(stock_path, {})
    original = parse_sig(stock_path)
    daemon = work / 'CommCenter'
    signed_daemon, daemon_load = sign_patched_executable(daemon, updated, original, 'com.apple.coretelephony', parse_sig)
    for site in PATCH_SITES:
        if signed_daemon[site + 4:site + 8] != PATCH_WORD:
            raise ValueError(f'CommCenter re-signing changed branch at {site + 4:#x}')

    if abm_stock_path.stat().st_size != ABM_STOCK_SIZE or sha256(abm_stock_path) != ABM_STOCK_SHA256:
        raise ValueError('Stock abm-helper does not match 24B119')
    verify_sig(abm_stock_path, {})
    abm_original = parse_sig(abm_stock_path)
    abm = work / 'abm-helper'
    _, abm_load = sign_patched_executable(
        abm, bytearray(abm_original[0]), abm_original, 'com.apple.abm-helper', parse_sig,
    )

    extracted = extract_baseband_images(work, args.apfs_fuse, args.dmgs, args.ipsw)
    abm_perform_commands = verify_abm_perform_commands(extracted, stock_path, stock)
    dylib_unsigned = link_userland(work, args.clang, args.ld64, args.sdk)
    dylib = work / LIBRARY
    verify_userland_dependencies(dylib_unsigned.read_bytes(), abm_stock_path.read_bytes())
    subprocess.run(
        [str(args.rcodesign), '-C', '/dev/null', 'sign', '--digest', 'sha256',
         '--binary-identifier', 'org.unixnu.xuanyuan.baseband', str(dylib_unsigned), str(dylib)],
        check=True,
    )
    dylib.chmod(0o755)
    dylib_data = dylib.read_bytes()
    if macho_commands(dylib_data)[0] != 6 or dependent_paths(dylib_data, 0x0d) != [INSTALL_NAME.encode()]:
        raise ValueError('Unexpected baseband adaptation Mach-O file type or install name')
    signatures = {path.name: verify_sig(path, {}) | {'bytes': path.stat().st_size} for path in (daemon, abm, dylib)}
    delta = work / 'CommCenter.delta'
    write_delta(delta, stock, signed_daemon)
    replayed, pages = replay_delta(delta, stock)
    first_offset, first_size = PAGE_RECORD.unpack_from(delta.read_bytes(), DIGEST_HEADER.size)
    if (replayed != signed_daemon or first_offset != 0 or first_size != PAGE_BYTES
            or replayed[daemon_load['offset']:daemon_load['offset'] + daemon_load['bytes']]
            == stock[daemon_load['offset']:daemon_load['offset'] + daemon_load['bytes']]):
        raise ValueError('CommCenter XBTDEL01 delta does not reproduce the loaded executable')
    marker = work / 'QcomBaseband.runtime'
    write_json(marker, signatures)
    report = {
        'signatures': signatures, 'delta': file_info(delta), 'delta_records': pages,
        'marker': file_info(marker), 'stock_sha256': STOCK_SHA256, 'entitlements_preserved': True,
        'commcenter_patch_offsets': [hex(site + 4) for site in PATCH_SITES],
        'load_commands': {'CommCenter': daemon_load, 'abm-helper': abm_load},
        'support_siblings': inventory, 'abm_support_siblings': abm_siblings,
        'abm_stock_sha256': ABM_STOCK_SHA256, 'apple_baseband_manager': abm_perform_commands,
    }
    if args.macho_include and args.macho_include.is_dir():
        report['capability_host_test'] = test_capabilities(work, extracted, args.macho_include)
        report['ims_host_test'] = test_ims_userland(work, args.macho_include)
    for name, signature in signatures.items():
        print(f'{name}: {signature["bytes"]} bytes, CDHash {signature["cdhash"]}', flush=True)
    return report


def parse_args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--tree', type=Path, required=True, help='UniXNU unified build tree containing build/xnu/ios-obj')
    p.add_argument('--out', type=Path, required=True, help='Output directory for built baseband artifacts')
    p.add_argument('--qcom-baseband', type=Path, default=DEFAULT_COMPONENT, help='Path to package/qcom-baseband')
    p.add_argument('--kernel-only', action='store_true', help='Build only kernel archive libQcomBaseband.a')
    p.add_argument('--dmgs', type=Path, default=None, help='Directory with extracted 24B119 IPSW DMGs')
    p.add_argument('--apfs-fuse', type=Path, default=Path(os.environ.get('APFS_FUSE', 'apfs-fuse')))
    p.add_argument('--ipsw', type=Path, default=Path(os.environ.get('IPSW_TOOL', 'ipsw')))
    p.add_argument('--clang', type=Path, default=Path(os.environ.get('IOS_CLANG', 'clang')))
    p.add_argument('--ld64', type=Path, default=Path(os.environ.get('IOS_LD64', 'ld64')))
    p.add_argument('--sdk', type=Path, default=Path(os.environ.get('IOS_SDK', '')))
    p.add_argument('--rcodesign', type=Path, default=Path(os.environ.get('RCODESIGN', 'rcodesign')))
    p.add_argument('--macho-include', type=Path, default=None, help='Optional cctools include dir for host tests')
    p.add_argument('--verifier', type=Path, default=DEFAULT_VERIFIER)
    return p.parse_args()


def main():
    args = parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    compile_record = (
        args.tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    )
    with (out / '.build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        work = Path(tempfile.mkdtemp(prefix='.build-', dir=out))
        try:
            report = {
                'build': '24B119',
                'device': {'board': 'xuanyuan', 'product': 'iPhone19,7', 'wave': '77'},
                'component_upstream_revision': BRIDGE_REVISION,
                'kernel': build_kernel(work, args.qcom_baseband.resolve(), compile_record),
            }
            outputs = ['libQcomBaseband.a', 'bb-build-report.json']
            if not args.kernel_only:
                if not args.dmgs or not args.dmgs.is_dir():
                    raise ValueError('Pass --dmgs <dir> for full userland baseband runtime build, or --kernel-only')
                if not args.sdk or not args.sdk.is_dir():
                    raise ValueError('Pass --sdk <iPhoneOS.sdk> (or IOS_SDK) for userland dylib build')
                report['runtime'] = build_runtime(work, args)
                outputs.extend(['CommCenter', 'CommCenter.delta', 'QcomBaseband.runtime', 'abm-helper', LIBRARY])
            write_json(work / 'bb-build-report.json', report)
            for name in outputs:
                (work / name).replace(out / name)
        except BaseException:
            print(f'Baseband build failed. Temporary inputs and logs remain in {work}', file=sys.stderr, flush=True)
            raise
        shutil.rmtree(work)
    print(f'Published verified 24B119 baseband artifacts in {out}', flush=True)


if __name__ == '__main__':
    main()
