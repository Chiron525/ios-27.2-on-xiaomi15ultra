#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and check the 24A446 GOP and physical-button native kernel archive."""

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

from legacy_display_header import write_legacy_header
from usb_abi_header import write_usb_header

PACKAGE = Path(__file__).resolve().parent
SLOTS_IO_SERVICE = 168
DISPLAY_OWNER = 'com.apple.iokit.IOMobileGraphicsFamily'
HID_OWNER = 'com.apple.iokit.IOHIDFamily'
XY_USB_DEVICE_ENABLED = os.environ.get("XY_USB_DEVICE_ENABLED", "1") == "1"
XY_USB_HOST_ENABLED = os.environ.get("XY_USB_HOST_ENABLED", "0") == "1"
USB_ABIS = ()
if XY_USB_DEVICE_ENABLED:
    USB_ABIS = (
        ('xdci', 'Xdci', 'com.apple.driver.AppleUSBXDCI', 'com.apple.iokit.IOUSBDeviceFamily'),
    )
    if XY_USB_HOST_ENABLED:
        USB_ABIS += (
            ('xhci', 'Xhci', 'com.apple.driver.usb.AppleUSBXHCI', 'com.apple.iokit.IOUSBHostFamily'),
        )
REQUIRED = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': DISPLAY_OWNER,
    '__ZN11IOHIDDevice10handleOpenEP9IOServicejPv': HID_OWNER,
}
FILES = ('NativeLegacyDisplay', 'NativeGOPPresenter', 'LegacyDisplayProbe',
         'LegacyDisplaySupport', 'XuanyuanButtonHid', 'XuanyuanPmicPon',
         'XuanyuanBacklight27', 'XuanyuanSmartBattery')
LATE_CLASSES = {'NativeLegacyDisplay', 'NativeGOPPresenter', 'XuanyuanButtonHid',
                'XuanyuanBacklight27', 'XuanyuanSmartBattery'}


def require(condition, description):
    if not condition:
        raise ValueError(description)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load(path):
    return json.loads(path.read_text())


class Relocatable:
    def __init__(self, path):
        self.data = path.read_bytes()
        magic, cpu, subtype, kind, count = struct.unpack_from('<5I', self.data)
        require((magic, cpu, subtype & 0xff, kind) == (0xfeedfacf, 0x100000c, 2, 1),
                f'{path.name} is not a relocatable arm64e object')
        at = 32
        self.sections = []
        for _ in range(count):
            command, size = struct.unpack_from('<II', self.data, at)
            if command == 0x19:
                n, = struct.unpack_from('<I', self.data, at+64)
                self.sections.extend(at+72+i*80 for i in range(n))
            elif command == 2:
                sym, length, strings, _ = struct.unpack_from('<4I', self.data, at+8)
            at += size
        self.symbols = []
        for i in range(length):
            index, type_bits, section, desc, value = struct.unpack_from('<IBBHQ', self.data, sym+16*i)
            label = self.data[strings+index:self.data.index(b'\0', strings+index)].decode()
            self.symbols.append((label, type_bits, section, desc, value))

    def vtable(self, classname, slots):
        name = f'__ZTV{len(classname)}{classname}'
        _, _, index, _, table = next(symbol for symbol in self.symbols if symbol[0] == name)
        section = self.sections[index-1]
        address, _, fileoff, _, reloff, count = struct.unpack_from('<QQ4I', self.data, section+32)
        relocations = {}
        for i in range(count):
            displacement, bits = struct.unpack_from('<2I', self.data, reloff+i*8)
            slot_offset = address + displacement - table - 16
            if not 0 <= slot_offset <= slots*8:
                continue
            require(slot_offset % 8 == 0 and slot_offset < slots*8, f'{name} slot bounds')
            require((bits >> 25) & 0x7f == 0x5f, f'{name} signed slot relocation')
            word, = struct.unpack_from('<Q', self.data, fileoff+displacement)
            require(word >> 63 == 1 and (word >> 48) & 7 == 1 and word & 0xffffffff == 0,
                    f'{name} vtable pointer schema')
            relocations[slot_offset//8] = self.symbols[bits & 0xffffff][0], (word>>32)&0xffff
        require(len(relocations) == slots, f'{name} vtable extent')
        return [relocations[i] for i in range(slots)]


def compile_object(source, output, recipe, includes, extra=()):
    command = []
    values = iter(recipe['arguments'])
    for arg in values:
        if arg == recipe['file']:
            command.append(str(source))
        elif arg in ('-o', '-MF', '-MT', '-MJ'):
            next(values)
            if arg == '-o':
                command.extend([arg, str(output)])
        elif arg == '-Xclang':
            value = next(values)
            if not value.startswith('-W'):
                command.extend([arg, value])
        elif not arg.startswith('-W'):
            command.append(arg)
    command += ['-Wall', '-Wextra', '-Wno-unused-parameter',
                '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator', '-Wno-missing-designated-field-initializers',
                '-Wno-deprecated-volatile', '-Wno-error']
    command += ['-DNATIVE_LEGACY_CPU_GOP=1', '-DNATIVE_GPU_TRACE_DISABLED=1']
    command.append('-Os')
    for directory in includes:
        command.extend(['-I', str(directory)])
    command += list(extra)
    subprocess.run(command, cwd=recipe['directory'], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', required=True, type=Path)
    parser.add_argument('--core', required=True, type=Path)
    parser.add_argument('--cache', required=True, type=Path)
    parser.add_argument('--native', required=True, type=Path)
    parser.add_argument('--qbt-include', type=Path)
    parser.add_argument('--qbb-include', type=Path)
    args = parser.parse_args()
    tree, core = args.tree.resolve(), args.core.resolve()
    a830_archive = os.environ.get('UNIXNU_A830_LATE_ARCHIVE')
    gpu_late = []
    if a830_archive:
        a830_archive = Path(a830_archive).resolve()
        require(a830_archive.is_file(), 'A830 late archive exists')
    sys.path.insert(0, str(core/'kits/XnuPrelink'))
    from kc_image import Image

    out = tree/'build/native-legacy-display'
    out.mkdir(parents=True, exist_ok=True)
    recipe = json.loads((tree/'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
                        .read_text().strip().rstrip(','))
    command_target = next(arg for arg in recipe['arguments'] if arg.startswith('--target='))
    require(command_target == '--target=arm64e-apple-ios27.2', 'arm64e iPadOS 27 compiler recipe')
    gop = core/'drivers/GopFramebuffer'
    display_path = PACKAGE/'legacy-display-24B119.json'
    hid_path = PACKAGE/'hid-device-24B119.json'
    display, hid = load(display_path), load(hid_path)
    raw = args.cache.read_bytes()
    cache_hash = hashlib.sha256(raw).hexdigest()
    require(cache_hash == display['kernelcache_sha256'] == hid['kernelcache_sha256'], '24B119 kernelcache identity')
    cache = Image(raw)
    original_fixups = cache.fixups()
    owners = {DISPLAY_OWNER, HID_OWNER, 'com.apple.iokit.IOSurface'}
    if a830_archive:
        owners.update(owner for _, _, controller, family in USB_ABIS for owner in (controller, family))
    entries = {name: Image(raw, address[1]) for name, address in cache.entries.items() if name in owners}
    native_raw = args.native.read_bytes()
    if struct.unpack_from('<I', native_raw, 12)[0] == 1:
        native_prefix = [div for _, div in Relocatable(args.native).vtable('IOService', SLOTS_IO_SERVICE)]
    else:
        native = Image(native_raw)
        service = next(at for at, names in native.symbols().items() if '__ZTV9IOService' in names)
        native_fixups = native.fixups()
        if service + 16 in native_fixups:
            native_prefix = [native_fixups[service+16+8*i][3] for i in range(SLOTS_IO_SERVICE)]
            require(service+16+8*SLOTS_IO_SERVICE not in native_fixups, 'native IOService vtable extent')
        else:
            iosvc = tree/'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOService.cpo'
            native_prefix = [div for _, div in Relocatable(iosvc).vtable('IOService', SLOTS_IO_SERVICE)]
    write_legacy_header(display, out/'OriginalLegacyFramebufferABI.h')
    relocate_helper = os.environ.get('UNIXNU_A830_RELOCATE_HELPER')
    gpu_defines = []
    gpu_includes = []
    if a830_archive:
        gpu_defines = ['-DXUANYUAN_A830_GPU=1']
        gpu_includes = []
        for i in range(int(os.environ.get('UNIXNU_A830_INCLUDE_COUNT', '0'))):
            gpu_includes += ['-I', str(Path(os.environ['UNIXNU_A830_INCLUDE_' + str(i)]).resolve())]
        gpu_data_objects = []
        has_ath12k_hdr = any((Path(gpu_includes[k]) / 'nw_control_endpoint.h').is_file()
                             for k in range(1, len(gpu_includes), 2))
        for name in ('A830Probe', 'A830ProbeStubs'):
            extra = gpu_defines + gpu_includes
            if name == 'A830ProbeStubs' and not has_ath12k_hdr:
                extra += ['-DXY_WIFI_STUBS=1']
            if name == 'A830Probe' and args.qbt_include:
                extra += ['-I', str(args.qbt_include.resolve()), '-DXY_ENABLE_BLUETOOTH=1',
                          '-DBH547_BT_STACK=1', '-DBH547_BT_NATIVE=1', '-DBH547_BT_RUNTIME=1']
            if name == 'A830Probe' and args.qbb_include:
                extra += ['-DXY_ENABLE_BASEBAND=1']
            compile_object(PACKAGE/(name+'.cpp'), out/(name+'.o'), recipe,
                           (out, PACKAGE, tree/'.cache/xnu-work/osfmk'), extra=extra)
            gpu_data_objects.append(out/(name+'.o'))
            gpu_late.append(out/(name+'.o'))
        usb_probe = out/'XuanyuanUsbProbe.o'
        compile_object(PACKAGE/'XuanyuanUsbProbe.cpp', usb_probe, recipe,
                       (out, PACKAGE, tree/'.cache/xnu-work/osfmk'),
                       extra=gpu_defines + gpu_includes +
                       [f'-DXY_USB_DEVICE_ENABLED={int(XY_USB_DEVICE_ENABLED)}', '-mgeneral-regs-only'])
        gpu_late.append(usb_probe)
        for name in ('XuanyuanTouchS3910', 'XuanyuanTouchDmaPrepare', 'XuanyuanTouchFaultIrq'):
            obj_path = out/(name+'.o')
            compile_object(PACKAGE/(name+'.cpp'), obj_path, recipe,
                           (out, PACKAGE, tree/'.cache/xnu-work/osfmk'), extra=gpu_defines + gpu_includes)
            if relocate_helper and Path(relocate_helper).is_file():
                subprocess.run([sys.executable, relocate_helper, str(obj_path)], check=True)
            gpu_late.append(obj_path)
        if args.qbb_include:
            require(relocate_helper and Path(relocate_helper).is_file(), 'modem relocation helper')
            modem_includes = (out, PACKAGE, args.qbb_include.resolve(), tree/'.cache/xnu-work/osfmk')
            for name in ('XuanyuanModem', 'XuanyuanModemIpa', 'XuanyuanGps'):
                obj_path = out/(name+'.o')
                modem_flags = ['-mgeneral-regs-only']
                if name == 'XuanyuanModem':
                    modem_flags.append('-Os')
                compile_object(PACKAGE/(name+'.cpp'), obj_path, recipe, modem_includes,
                               extra=gpu_defines + gpu_includes + modem_flags)
                subprocess.run([sys.executable, relocate_helper, str(obj_path)], check=True)
                gpu_late.append(obj_path)
        # NOTE (bh-285): the GPU adapter objects are deliberately NOT relocated to __KLDDATA.
        # Their data is first touched at the early display-probe time and __KLDDATA is not usable
        # that early; the driver archive objects keep the __KLDDATA relocation.

    objects = {}
    input_sources = [display_path, hid_path, PACKAGE/'OriginalHidDeviceABI.h',
                     Path(__file__), PACKAGE/'legacy_display_header.py']
    usb_groups = []
    if a830_archive is not None:
        input_sources.append(PACKAGE/'XuanyuanUsbProbe.cpp')
    if a830_archive is not None and XY_USB_DEVICE_ENABLED:
        input_sources.extend(PACKAGE/name for name in ('XuanyuanUsbDwc3.cpp', 'usb_abi_header.py'))
        for kind, suffix, owner, family in USB_ABIS:
            fixture = PACKAGE/f'usb-{kind}-24B119.json'
            abi = load(fixture)
            require(cache_hash == abi['kernelcache_sha256'], f'{kind} 24B119 kernelcache identity')
            require(abi['collection_slide'] == display['collection_slide'], f'{kind} collection slide')
            header = out/f'OriginalUsb{suffix}ABI.h'
            write_usb_header(abi, header)
            input_sources.extend((fixture, header))
            for structor, signature in (('ctor', 'C2EPK11OSMetaClass'), ('dtor', 'D2Ev')):
                symbol = f'__ZN12{abi["class"]}{signature}'
                site = int(abi['subclass_evidence'][f'{structor}_fixup'], 16)
                require(original_fixups[site][0] == int(abi['bindings'][symbol], 16), f'{symbol} subclass import')
            usb_groups.append((abi, f'QcomDwc3{suffix}', f'12{abi["class"]}', owner, family))
        filename = 'XuanyuanUsbDwc3.cpp'
        wrapper = out/filename
        wrapper.write_text(f'__asm__(".globl __GLOBAL__sub_I_{filename}");\n#include "{PACKAGE/filename}"\n')
        usb_object = out/'XuanyuanUsbDwc3.o'
        compile_object(wrapper, usb_object, recipe, (out, PACKAGE, tree/'.cache/xnu-work/osfmk'),
                       extra=gpu_includes +
                       [f'-DXY_USB_HOST_ENABLED={int(XY_USB_HOST_ENABLED)}', '-mgeneral-regs-only'])
        usb_late = out/'XuanyuanUsbDwc3.late.o'
        subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', usb_object, usb_late], check=True)
        require(b'__mod_init_func\0' not in usb_late.read_bytes()[:4096], 'USB late-only metaclass initialization')
        require(any(symbol == f'__GLOBAL__sub_I_{filename}' and kind & 1
                    for symbol, kind, _, _, _ in Relocatable(usb_late).symbols), 'exported USB late initializer')
        objects['QcomDwc3Xdci'] = usb_late
    if args.qbb_include:
        input_sources.extend(PACKAGE/name for name in (
            'XuanyuanBaseband.inc', 'XuanyuanModem.cpp', 'XuanyuanModemServices.inc',
            'XuanyuanModemQmi.inc', 'XuanyuanModemTftp.inc',
            'XuanyuanGps.cpp', 'XuanyuanGps.h',
            'XuanyuanModemIpa.cpp', 'XuanyuanModemIpa.h', 'XuanyuanModemIpaProtocol.h',
        ))
    for name in FILES:
        filename = name+'.cpp'
        source = (gop if name in ('NativeLegacyDisplay','NativeGOPPresenter') else PACKAGE)/filename
        input_sources.append(source)
        output = out/(name+'.o')
        if name in LATE_CLASSES:
            wrapper = out/filename
            wrapper.write_text(f'__asm__(".globl __GLOBAL__sub_I_{filename}");\n#include "{source}"\n')
            compile_object(wrapper, output, recipe, (out, PACKAGE, tree/'.cache/xnu-work/osfmk'),
                           extra=gpu_defines + gpu_includes)
            image = Relocatable(output)
            require(any(symbol == f'__GLOBAL__sub_I_{filename}' and kind & 1
                        for symbol, kind, _, _, _ in image.symbols), f'exported late initializer for {name}')
            late = out/(name+'.late.o')
            subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', output, late], check=True)
            require(b'__mod_init_func\0' not in late.read_bytes()[:4096], f'late-only initialization for {name}')
            if name in ('XuanyuanBacklight27', 'XuanyuanSmartBattery') and relocate_helper and Path(relocate_helper).is_file():
                subprocess.run([sys.executable, relocate_helper, str(late)], check=True)
            output = late
        else:
            compile_object(source, output, recipe, (out, PACKAGE, tree/'.cache/xnu-work/osfmk'),
                           extra=gpu_defines + gpu_includes)
        objects[name] = output

    groups = [
        (display, 'NativeLegacyDisplay', '25IOMobileFramebufferLegacy', DISPLAY_OWNER, None),
        (hid, 'XuanyuanButtonHid', '11IOHIDDevice', HID_OWNER, None),
        *usb_groups,
    ]
    targets = {}
    reports = {}
    for fixture, child, parent, owner, family in groups:
        compiled = Relocatable(objects['QcomDwc3Xdci' if family else child])
        slots = [(int(target, 16), int(div, 16)) for target, div in fixture['slots']]
        table = int(fixture['vtable'], 16)
        require(native_prefix == [div for _, div in slots[:SLOTS_IO_SERVICE]], f'{parent} IOService prefix')
        caller_diversity = fixture.get('caller_diversity', {})
        for i, (target, diversity) in enumerate(slots):
            actual = original_fixups[table+i*8]
            require(actual[:3] == (target, 1, 0) and actual[4] == 1, f'{parent} original slot {i}')
            if str(i) in caller_diversity:
                # A pure virtual stores __cxa_pure_virtual under its own
                # discriminator. The override uses the reviewed caller value.
                exception = caller_diversity[str(i)]
                require(target == slots[214][0] and diversity == int(exception['diversity'], 16)
                        and exception['evidence'], f'{parent} pure virtual caller for slot {i}')
            else:
                require(actual[3] == diversity, f'{parent} original authenticator for slot {i}')
        require(entries[owner].section(table) is not None, f'{parent} retained vtable')
        require(original_fixups.get(table+len(slots)*8) is None, f'{parent} original slot extent')
        for address, code in fixture.get('checks', []):
            require(cache.read(int(address, 16), len(code)//2).hex() == code, f'original instruction check {address}')
        pairs = {symbol: int(address, 16) for symbol, address in fixture['bindings'].items()}
        owned_slots = []
        for i, (symbol, diversity) in enumerate(compiled.vtable(child, len(slots))):
            target, expected = slots[i]
            require(diversity == expected, f'{child} slot {i} authentication discriminator')
            if symbol.startswith((f'__ZN{len(child)}{child}', f'__ZNK{len(child)}{child}')):
                owned_slots.append(i)
            elif parent in symbol:
                require(pairs.setdefault(symbol, target) == target, f'{parent} unique original target for {symbol}')
            else:
                original_family_slot = entries[owner].section(target) or (family and entries[family].section(target))
                require(i < SLOTS_IO_SERVICE and not original_family_slot,
                        f'{child} slot {i} must use the original family override')
        if family:
            require(set(fixture['pure_slots']) <= set(owned_slots), f'{child} owns every original abstract slot')
            actual_overrides = [i for i in owned_slots if i >= SLOTS_IO_SERVICE]
            require(actual_overrides == fixture['override_slots'], f'{child} verified controller overrides')
        require({int(i) for i in caller_diversity} <= set(owned_slots), f'{child} must own the pure slots')
        unresolved = {symbol for symbol, kind, _, _, _ in compiled.symbols if kind == 1 and parent in symbol}
        require(unresolved <= pairs.keys(), f'{child} unbound family imports {sorted(unresolved - pairs.keys())}')
        require(set(pairs).isdisjoint(targets), f'{child} duplicate binding names')
        targets.update(pairs)
        reports[child] = {'slots': len(slots), 'owned_slots': owned_slots}

    slide = int(display['collection_slide'], 16)
    require(slide == int(hid['collection_slide'], 16), 'collection slide')
    text, absolute = ['.text', '.p2align 2'], []
    report_bindings = {}
    for name, address in sorted(targets.items()):
        found = [(owner, image.section(address)) for owner, image in entries.items() if image.section(address)]
        require(len(found)==1, f'{name} is not uniquely owned by a retained component')
        owner, section = found[0]
        is_data = name.startswith('__ZTV') or name.endswith('10gMetaClassE')
        require((section['segment']=='__TEXT_EXEC') != is_data, f'{name} code or data role')
        if name in REQUIRED:
            require(owner==REQUIRED[name], f'{name} original component')
        if is_data:
            absolute.extend([f'.globl {name}', f'.set {name}, {address+slide:#x}'])
        else:
            absolute.extend([f'.globl {name}.original', f'.set {name}.original, {address+slide:#x}'])
            text.extend([f'.globl {name}', f'{name}:', ' bti c', f' b {name}.original'])
        report_bindings[name] = {'original': hex(address), 'target': hex(address+slide), 'owner': owner}
    require(REQUIRED.keys() <= targets.keys(), 'two required authenticated adapter bindings')
    for name in REQUIRED:
        require(any(symbol==name and kind==1 for child in ('NativeLegacyDisplay', 'XuanyuanButtonHid')
          for symbol,kind,_,_,_ in Relocatable(objects[child]).symbols), f'{name} native call or vtable import')
    bindings = []
    for stem, lines in [('original-bindings',text), ('original-addresses', absolute)]:
        asm, output = out/(stem+'.S'), out/(stem+'.o')
        asm.write_text('\n'.join(lines)+'\n')
        subprocess.run([recipe['arguments'][0], command_target, '-c', asm, '-o', output], check=True)
        Relocatable(output)
        bindings.append(output)
    archive = out/'libNativeLegacyDisplay.late.a'
    temporary = out/'libNativeLegacyDisplay.late.tmp.a'
    temporary.unlink(missing_ok=True)
    archive_members = list(objects.values()) + list(bindings) + gpu_late
    if a830_archive:
        gpu_extract = out/'a830-members'
        gpu_extract.mkdir(exist_ok=True)
        for member in subprocess.check_output(['llvm-ar','t',str(a830_archive)], text=True).split():
            subprocess.run(['llvm-ar','x',str(a830_archive),member], cwd=gpu_extract, check=True)
            archive_members.append(gpu_extract/member)
        # The kernel link places build/armcpu/libArmCpu.a before this archive; the A830 code
        # references armcpu_spi_* and a single-pass linker cannot pull members from that
        # earlier archive. Merge the ArmCpu objects here (first definition wins, the later
        # real archive members are then not pulled).
        armcpu = tree/'build/armcpu/libArmCpu.a'
        if os.environ.get('UNIXNU_A830_MERGE_ARMCPU') and armcpu.is_file():
            armcpu_extract = out/'a830-members'/'armcpu'
            armcpu_extract.mkdir(exist_ok=True)
            for member in subprocess.check_output(['llvm-ar','t',str(armcpu)], text=True).split():
                subprocess.run(['llvm-ar','x',str(armcpu),member], cwd=armcpu_extract, check=True)
                archive_members.append(armcpu_extract/member)
            print('A830: merged', len(list(armcpu_extract.iterdir())), 'ArmCpu objects into the late archive')
    subprocess.run(['llvm-ar','rcs',temporary,*archive_members],check=True)
    temporary.replace(archive)
    input_sources += [gop/name for name in ('NativeGOPWire.h','NativeLegacyRequest.h','NativeGpuTrace.h','NativeHalfCodes.h')]
    record = {'kernelcache_sha256': cache_hash, 'native_abi_sha256': digest(args.native),
              'archive_sha256': digest(archive),
              'a830_late_archive': str(a830_archive) if a830_archive else None,
              'source_sha256': {str(path.relative_to(tree) if path.is_relative_to(tree) else path): digest(path)
                                for path in input_sources},
              'vtables':reports, 'bindings': report_bindings}
    (out/'build-report.json').write_text(json.dumps(record, indent=2)+'\n')
    print(f'{archive}: {len(targets)} checked bindings, {sum(r["slots"] for r in reports.values())} checked vtable slots')


if __name__ == '__main__':
    main()
