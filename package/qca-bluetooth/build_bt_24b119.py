#!/usr/bin/env python3
"""Build the isolated Wave 61a Bluetooth archive and 24B119 runtime."""

import fcntl
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile


import os

REPO_ROOT = Path(__file__).resolve().parents[2]
UNIXNU_ROOT = Path(os.environ.get('UNIXNU_ROOT', '.')).resolve()
OUT = Path(os.environ.get('QBT_OUT', 'out-bt-24b119')).resolve()
ASSETS = Path(os.environ.get('QBT_ASSETS', 'bt-assets-24b119')).resolve()
COMPONENT = Path(os.environ.get('QBT_COMPONENT', str(UNIXNU_ROOT / 'drivers/QcaBluetooth'))).resolve()
COMPONENT_REVISION = 'a47409377c4f150fa8a92e5c6199a1c9bb376e2b'
LINUX = Path(os.environ.get('QBT_LINUX', str(COMPONENT / 'deps/linux'))).resolve()
TREE = Path(os.environ.get('UNIXNU_TREE', str(UNIXNU_ROOT / 'out/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree'))).resolve()
COMPILE_RECORD = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json'
RELOCATE = REPO_ROOT / 'scripts/relocate-data-to-klddata.py'
CLANG = Path(os.environ.get('UNIXNU_ARM64E_CLANG', os.environ.get('CROSS_CLANG', 'clang')))
LD64 = Path(os.environ.get('IOS_LD64', 'ld64'))
SDK = Path(os.environ.get('IOS_SDK', 'iPhoneOS.sdk'))
RCODESIGN = Path(os.environ.get('RCODESIGN', 'rcodesign'))
VERIFIER = REPO_ROOT / 'scripts/apply_phase2e.py'

STOCK_SHA256 = {
    'bluetoothd': '6b8088c550756fc6550fc575d377d88d2bc64a6f1fd6ed4c7ebf4bbd61d3ceea',
    'BlueTool': '53856a65b538424076fd27a6d1632513fe59fb02b937b3f5b542313fa2d756fa',
}
LINUX_SHA256 = {
    'btqca.c': '1c703048b005aa407e32bfecaedccf1c28f6a78e1e4a384d51215abfcdec6d16',
    'btqca.h': '075eeaf78e4a9288ae228c0f99edbd137fcbd87c2645872cf748a9a33752205e',
}
DIGEST_HEADER = struct.Struct('<8sIII32s32s')
PAGE_RECORD = struct.Struct('<II')
PAGE_BYTES = 4096
MAX_DELTA_BYTES = 512 * 1024
MAX_DAEMON_BYTES = 16 * 1024 * 1024
SYSCTLS = ('xuanyuan_bt_uart', 'qbt_power_on', 'qbt_boot', 'qbt_firmware')


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def file_info(path):
    return {'bytes': path.stat().st_size, 'sha256': sha256(path)}


def write_json(path, value):
    path.write_text(json.dumps(value, sort_keys=True, indent=2) + '\n', newline='\n')


def replace_once(path, source, anchor, replacement):
    matches = source.count(anchor)
    if matches != 1:
        raise ValueError(f'{path}: expected one match for {anchor!r}, found {matches}')
    return source.replace(anchor, replacement, 1)


def patch_transport(path):
    source = path.read_text()
    source = replace_once(path, source, '#include <sys/sysctl.h>',
                          '#include <sys/sysctl.h>\n#include <IOKit/IOBSD.h>')
    source = replace_once(path, source, '#define BT_SK_FIFO 8192u',
                          'extern void kprintf(const char *, ...) __printflike(1, 2);\n\n#define BT_SK_FIFO 8192u')
    connect = 'static errno_t bt_sk_connect(kern_ctl_ref ref __unused,struct sockaddr_ctl *sac,void **unitinfo)\n{\n'
    source = replace_once(path, source, connect, connect +
                          '    if (!IOCurrentTaskHasEntitlement("com.apple.bluetooth.iokit-user-access"))\n'
                          '        return EPERM;\n')
    registration = ('printf("[bluetooth sk] ctl_register com.apple.uart.sk.bluetooth '
                    'error=%d firmware=%s speed=%u\\n",error,firmware,speed);')
    source = replace_once(path, source, registration,
                          'kprintf("XGPU XBT UART_SK register=%d speed=%u\\n", error, speed);')
    # The upstream transport already supplies qbt_boot, qbt_power_on and qbt_firmware.
    for name in SYSCTLS[1:]:
        if len(re.findall(rf'^SYSCTL_\w+\(_kern,\s*OID_AUTO,\s*{name}\b', source, re.M)) != 1:
            raise ValueError(f'{path}: expected one declaration for kern.{name}')
    return source + '''

extern bool xuanyuan_bt_uart_present(void);

static int xuanyuan_bt_uart_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int present = xuanyuan_bt_uart_present();
    static unsigned seen;
    if (req->oldptr && __atomic_fetch_add(&seen, 1, __ATOMIC_RELAXED) < 4)
        kprintf("XGPU XBT NATIVE capability=%d pid=%d\\n", present, proc_pid(current_proc()));
    return SYSCTL_OUT(req, &present, sizeof(present));
}
SYSCTL_PROC(_kern, OID_AUTO, xuanyuan_bt_uart, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, xuanyuan_bt_uart_sysctl, "I", "Board physical Bluetooth UART");
'''


def macho_commands(data):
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


def verify_transport_relocation(original, check_dir):
    # Probe on a copy. Keep the archive input as the exact object emitted by clang.
    after_path = check_dir / original.name
    shutil.copyfile(original, after_path)
    subprocess.run([sys.executable, '-B', RELOCATE, after_path], check=True)
    before, after = original.read_bytes(), after_path.read_bytes()
    kind, _, commands = macho_commands(before)
    if kind != 1 or len(before) != len(after):
        raise ValueError('Unexpected qbt_transport.o relocation size or file type')

    permitted = bytearray(before)
    kept, moved = [], []
    for command, at, length in commands:
        if command != 0x19:
            continue
        for offset in range(at + 72, at + length, 80):
            sect, seg = [raw.rstrip(b'\0') for raw in struct.unpack_from('<16s16s', before, offset)]
            if seg == b'__DATA' and sect in (b'__data', b'__bss', b'__common', b'__const'):
                permitted[offset + 16:offset + 32] = b'__KLDDATA'.ljust(16, b'\0')
                moved.append(sect.decode())
            if (seg, sect) in ((b'__BOOTDATA', b'__init_entry_set'), (b'__DATA', b'__sysctl_set')):
                kept.append(f'{seg.decode()},{sect.decode()}')
    if after != permitted or not kept:
        raise ValueError('Relocation changed bytes beyond conventional __DATA section names or no sysctl section was found')

    nm = CLANG.with_name('llvm-nm')
    symbols_before = subprocess.check_output([nm, '-m', original], text=True)
    symbols_after = subprocess.check_output([nm, '-m', after_path], text=True)
    if not re.search(r'\b_IOCurrentTaskHasEntitlement$', symbols_before, re.M):
        raise ValueError('Transport object has no kernel entitlement check')
    if not re.search(r'\(undefined\).*\b_xuanyuan_bt_uart_present$', symbols_before, re.M):
        raise ValueError('Transport object did not retain the board capability reference')
    for name in SYSCTLS:
        startup = rf'\(__BOOTDATA,__init_entry_set\).*\b___startup_SYSCTL_entry_sysctl__kern__{name}$'
        oid = rf'\b_sysctl__kern_{name}$'
        if not (re.search(startup, symbols_before, re.M) and re.search(startup, symbols_after, re.M)
                and re.search(rf'\(__DATA,__const\).*{oid}', symbols_before, re.M)
                and re.search(rf'\(__KLDDATA,__const\).*{oid}', symbols_after, re.M)):
            raise ValueError(f'Unexpected startup record or OID layout for kern.{name}')
    return {'script': str(RELOCATE), 'archived_object_relocated': False,
            'probe_moved_to_klddata': moved, 'probe_preserved_sections': kept,
            'probe_preserved_sysctl_symbols': [f'kern.{name}' for name in SYSCTLS],
            'probe_sysctl_oid_before': '__DATA,__const', 'probe_sysctl_oid_after': '__KLDDATA,__const',
            'probe_preserved_all_other_bytes': True}


def build_kernel(work):
    locks = json.loads((COMPONENT / 'tools/source-lock.json').read_text())
    locked_sources = {Path(name).name: digest for name, digest in locks['files'].items()}
    if locked_sources != LINUX_SHA256:
        raise ValueError('QcaBluetooth Linux source lock differs from the Wave 61a inputs')
    for name, digest in LINUX_SHA256.items():
        if sha256(LINUX / name) != digest:
            raise ValueError(f'Locked Linux source mismatch: {name}')

    ganges_reference = BH547 / 'history/build-ganges-qbt.py'
    ganges = runpy.run_path(str(ganges_reference))
    src = COMPONENT / 'src'
    inputs = work / 'kernel-inputs'
    inputs.mkdir()
    source_texts = {
        'qbt_core.c': (src / 'qbt_core.c').read_text(),
        'qbt_linux.c': ganges['qbt_linux_source'](src / 'qbt_linux.c'),
        'btqca.c': ganges['btqca_source'](LINUX / 'btqca.c'),
        'qbt_transport.c': patch_transport(src / 'qbt_transport.c'),
    }
    shutil.copyfile(LINUX / 'btqca.h', inputs / 'btqca.h')
    for name, source in source_texts.items():
        (inputs / name).write_text(source, newline='\n')

    record = json.loads(COMPILE_RECORD.read_text().strip().rstrip(','))
    objects = []
    for name in source_texts:
        source = inputs / name
        obj = work / source.with_suffix('.o').name
        command = record['arguments'].copy()
        command[command.index('-xc') + 1] = str(source)
        command[command.index('-o') + 1] = str(obj)
        for option, suffix in (('-MF', '.d'), ('-MJ', '.json')):
            if option in command:
                command[command.index(option) + 1] = str(obj.with_suffix(suffix))
        command.extend(f'-I{path}' for path in (COMPONENT / 'include', src, COMPONENT / 'shim', inputs))
        command.extend(('-Wno-sign-compare', f'-ffile-prefix-map={work}={OUT}/build'))
        with obj.with_suffix('.log').open('w', encoding='utf-8', newline='\n') as log:
            subprocess.run(command, cwd=record['directory'], stdout=log, stderr=subprocess.STDOUT, check=True)
        objects.append(obj)

    probe = work / 'relocation-probe'
    probe.mkdir()
    relocation = verify_transport_relocation(work / 'qbt_transport.o', probe)
    archive = work / 'libQcaBluetooth.a'
    subprocess.run(['llvm-ar', 'rcsD', archive, *objects], check=True)
    members = subprocess.check_output(['llvm-ar', 't', archive], text=True).splitlines()
    if members != [obj.name for obj in objects]:
        raise ValueError(f'Archive member mismatch: {members}')
    warnings = {obj.name: len(re.findall(r'^.*warning:', obj.with_suffix('.log').read_text(), re.M))
                for obj in objects}
    report = {'compile_record': str(COMPILE_RECORD), 'compile_record_sha256': sha256(COMPILE_RECORD),
              'compiler_warnings': warnings,
              'linux_revision': locks['commit'], 'linux_source_sha256': LINUX_SHA256,
              'ganges_source_patch_reference': {'path': str(ganges_reference), 'sha256': sha256(ganges_reference)},
              'board_symbol_dependencies': {'xuanyuan_bt_uart_present': {
                  'reference': str(BH547 / 'bluetooth-uart.inc'), 'define': 'BH547_BT_RUNTIME'}},
              'complete_kernel_link_verified': False,
              'source_sha256': {name: sha256(inputs / name) for name in source_texts},
              'objects': {obj.name: file_info(obj) for obj in objects},
              'archive': file_info(archive), 'transport_relocation': relocation}
    print(f'Built {archive.name} ({archive.stat().st_size} bytes, {len(objects)} objects)', flush=True)
    return report


def verify_firmware():
    directory = ASSETS / 'firmware'
    manifest = directory / 'manifest.json'
    entries = json.loads(manifest.read_text())['files']
    files = {}
    for entry in entries:
        name = entry['name']
        if (name in files or not re.fullmatch(r'gngbtfw20\.mbn|gngbtnv20\.(bin|b[0-9a-f]{2})', name)):
            raise ValueError(f'Unexpected firmware manifest entry: {name}')
        actual = file_info(directory / name)
        if actual != {'bytes': entry['bytes'], 'sha256': entry['sha256']}:
            raise ValueError(f'Firmware asset mismatch: {name}')
        files[name] = actual
    if (len(files) != 27 or 'gngbtnv20.bin' not in files or 'gngbtfw20.mbn' not in files
            or not (directory / 'gngbtfw20.mbn').read_bytes().startswith(b'\x7fELF')):
        raise ValueError('Incomplete Ganges 2.0 NVM/ELF firmware set')
    return {'manifest': str(manifest), 'manifest_sha256': sha256(manifest), 'files': files}


def write_delta(path, stock, updated):
    basis = stock[:len(updated)].ljust(len(updated), b'\0')
    pages = []
    for offset in range(0, len(updated), PAGE_BYTES):
        page = updated[offset:offset + PAGE_BYTES]
        if page != basis[offset:offset + len(page)]:
            pages.append(PAGE_RECORD.pack(offset, len(page)) + page)
    header = DIGEST_HEADER.pack(b'XBTDEL01', len(stock), len(updated), len(pages),
                               hashlib.sha256(stock).digest(), hashlib.sha256(updated).digest())
    path.write_bytes(header + b''.join(pages))


def replay_delta(path, stock):
    delta = path.read_bytes()
    magic, stock_size, updated_size, pages, before, after = DIGEST_HEADER.unpack_from(delta)
    if (magic != b'XBTDEL01' or stock_size != len(stock) or len(delta) > MAX_DELTA_BYTES
            or not 0 < stock_size <= MAX_DAEMON_BYTES or not 0 < updated_size <= MAX_DAEMON_BYTES
            or not 0 < pages <= 256 or before != hashlib.sha256(stock).digest()):
        raise ValueError('XBTDEL01 header exceeds bluetooth-runtime.inc limits or stock digest differs')
    restored = bytearray(stock[:updated_size].ljust(updated_size, b'\0'))
    cursor, previous_end = DIGEST_HEADER.size, 0
    for _ in range(pages):
        if cursor + PAGE_RECORD.size > len(delta):
            raise ValueError('Truncated XBTDEL01 record')
        offset, size = PAGE_RECORD.unpack_from(delta, cursor)
        cursor += PAGE_RECORD.size
        if (offset % PAGE_BYTES or offset < previous_end or not 0 < size <= PAGE_BYTES
                or offset + size > updated_size or cursor + size > len(delta)):
            raise ValueError('Invalid XBTDEL01 page extent')
        restored[offset:offset + size] = delta[cursor:cursor + size]
        cursor += size
        previous_end = offset + size
    if cursor != len(delta) or hashlib.sha256(restored).digest() != after:
        raise ValueError('XBTDEL01 replay digest or size differs')
    return bytes(restored), pages


def verify_daemon_load_commands(stock, signed, library):
    original_data, data = stock.read_bytes(), signed.read_bytes()
    install_name = b'/usr/lib/QcaBTType0.dylib'
    old_kind, old_subtype, old_commands = macho_commands(original_data)
    kind, subtype, commands = macho_commands(data)
    if old_kind != 2 or kind != 2 or subtype != old_subtype:
        raise ValueError('Signed daemon Mach-O type or CPU subtype differs from stock')
    old_uuid = [original_data[at + 8:at + size] for cmd, at, size in old_commands if cmd == 0x1b]
    uuid = [data[at + 8:at + size] for cmd, at, size in commands if cmd == 0x1b]
    if len(uuid) != 1 or uuid != old_uuid:
        raise ValueError('Signed daemon UUID differs from stock')

    for binary, expected_kind, expected_command in ((data, 2, 0xc), (library.read_bytes(), 6, 0xd)):
        binary_kind, _, binary_commands = macho_commands(binary)
        paths = []
        for command, at, size in binary_commands:
            if command == expected_command:
                offset = struct.unpack_from('<I', binary, at + 8)[0]
                paths.append(binary[at + offset:at + size].split(b'\0', 1)[0])
        if binary_kind != expected_kind or paths.count(install_name) != 1:
            raise ValueError(f'Invalid QcaBTType0 Mach-O load/install command {expected_command:#x}')


def build_runtime(work):
    tools = COMPONENT / 'tools'
    sdk_args = ['--sdk', SDK, '--clang', CLANG, '--ld64', LD64, '--rcodesign', RCODESIGN]
    verifier = runpy.run_path(str(VERIFIER))
    parse_sig, verify_sig = verifier['parse_sig_24b119'], verifier['verify_sig_24b119']
    stock = ASSETS / 'stock'
    stock_sigs = {}
    for name, digest in STOCK_SHA256.items():
        path = stock / name
        if sha256(path) != digest:
            raise ValueError(f'24B119 stock digest differs: {path}')
        stock_sigs[name] = verify_sig(path, {})

    daemon_stock = stock / 'bluetoothd'
    original_daemon = parse_sig(daemon_stock)
    original_bluetool = parse_sig(stock / 'BlueTool')
    if original_bluetool[3][0] != 'com.apple.BlueTool':
        raise ValueError('Unexpected signing identifier for the original BlueTool')
    daemon_entitlements = work / 'bluetoothd.entitlements.plist'
    bluetool_entitlements = work / 'BlueTool.entitlements.plist'
    daemon_entitlements.write_bytes(original_daemon[2][5][8:])
    bluetool_entitlements.write_bytes(original_bluetool[2][5][8:])
    if not plistlib.loads(daemon_entitlements.read_bytes()).get('com.apple.bluetooth.iokit-user-access'):
        raise ValueError('Stock daemon cannot access QcaBluetooth UART.SK transport')

    subprocess.run([sys.executable, '-B', tools / 'build-type0.py', '--output', work,
                    '--bluetoothd', daemon_stock, *sdk_args], check=True)
    subprocess.run([sys.executable, '-B', tools / 'build-bluetool.py', '--output', work,
                    '--bluetoothd', daemon_stock, '--identifier', 'com.apple.BlueTool',
                    '--entitlements', bluetool_entitlements, *sdk_args], check=True)
    unsigned = work / 'bluetoothd.unsigned'
    subprocess.run([sys.executable, '-B', tools / 'patch-ios27.py', daemon_stock,
                    '--output', unsigned], check=True)
    daemon = work / 'bluetoothd'
    subprocess.run([RCODESIGN, '-C', '/dev/null', 'sign', '--digest', 'sha256',
                    '--binary-identifier', original_daemon[3][0], '--entitlements-xml-file', daemon_entitlements,
                    unsigned, daemon], check=True)
    daemon.chmod(0o755)

    signatures = {}
    for name in ('bluetoothd', 'BlueTool', 'QcaBTType0.dylib'):
        path = work / name
        signatures[name] = verify_sig(path, {}) | {'bytes': path.stat().st_size}
        if name in stock_sigs:
            original = original_daemon if name == 'bluetoothd' else original_bluetool
            signed = parse_sig(path)
            if signed[3][:3] != original[3][:3] or signed[2].get(7) != original[2].get(7):
                raise ValueError(f'Original identifier, signature flags or entitlements changed: {name}')
        print(f'{name}: {signatures[name]["bytes"]} bytes, CDHash {signatures[name]["cdhash"]}', flush=True)

    type0_report = json.loads((work / 'type0-report.json').read_text())
    bluetool_report = json.loads((work / 'report.json').read_text())
    for name, report in (('QcaBTType0.dylib', type0_report), ('BlueTool', bluetool_report)):
        if (report['profile'], report['native_input_sha256'], report['cdhash']) != (
                '24B119', STOCK_SHA256['bluetoothd'], signatures[name]['cdhash']):
            raise ValueError(f'Build tool profile or CDHash differs: {name}')
    verify_daemon_load_commands(daemon_stock, daemon, work / 'QcaBTType0.dylib')

    delta = work / 'bluetoothd.delta'
    stock_data, signed_data = daemon_stock.read_bytes(), daemon.read_bytes()
    write_delta(delta, stock_data, signed_data)
    replayed, pages = replay_delta(delta, stock_data)
    if replayed != signed_data:
        raise ValueError('XBTDEL01 replay is not identical to the signed daemon')
    marker = work / 'QcaBluetooth.runtime'
    write_json(marker, signatures)
    print(f'{delta.name}: {delta.stat().st_size} bytes, {pages} changed pages, exact round trip', flush=True)
    return {'stock_signatures': stock_sigs, 'signatures': signatures, 'marker': file_info(marker),
            'source_sha256': type0_report['inputs'] | bluetool_report['inputs'],
            'layout_header': file_info(work / 'qbt_ios27_layout.h'),
            'delta': file_info(delta) | {'pages': pages, 'replayed_identically': True,
                                        'page_limit': 256, 'runtime_byte_limit': MAX_DELTA_BYTES},
            'daemon_patch': json.loads(unsigned.with_suffix('.unsigned.json').read_text()),
            'entitlements_preserved': {'bluetoothd': True, 'BlueTool': True},
            'tools': {name: str(path) for name, path in (
                ('clang', CLANG), ('ld64', LD64), ('sdk', SDK), ('rcodesign', RCODESIGN), ('verifier', VERIFIER))}}


def main():
    OUT.mkdir(exist_ok=True)
    if OUT.resolve() != OUT:
        raise ValueError(f'Build output must use the isolated directory: {OUT}')
    with (OUT / '.build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        work = Path(tempfile.mkdtemp(prefix='.build-', dir=OUT))
        print(f'Building in {work}', flush=True)
        try:
            report = {'build': '24B119', 'device': {'board': 'xuanyuan', 'product': 'iPhone19,7', 'wave': '61a'},
                      'component_upstream_revision': COMPONENT_REVISION,
                      'hardware_verified': False, 'firmware': verify_firmware(),
                      'kernel': build_kernel(work), 'runtime': build_runtime(work)}
            write_json(work / 'bt-build-report.json', report)
            for name in ('libQcaBluetooth.a', 'qbt_ios27_layout.h', 'QcaBTType0.dylib', 'BlueTool',
                         'bluetoothd', 'bluetoothd.delta', 'QcaBluetooth.runtime', 'bt-build-report.json'):
                (work / name).replace(OUT / name)
        except BaseException:
            print(f'Build failed. Temporary inputs and logs remain in {work}', file=sys.stderr, flush=True)
            raise
        shutil.rmtree(work)
    print(f'Published verified 24B119 Bluetooth artifacts in {OUT}', flush=True)


if __name__ == '__main__':
    main()
