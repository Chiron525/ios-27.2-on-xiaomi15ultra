"""Build late-bound UFS classes using the supplied unified XNU compile records."""
import importlib.util
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tomllib

def ensure_storage_headers(tree: Path, core: Path) -> Path:
    # The kernel bootstrap returns before preparing public IOStorageFamily headers.
    output = tree / 'build/storage-abi'
    include = output / 'include'
    required = (
        include / 'TargetConditionals.h',
        include / 'IOKit/storage/IOBlockStorageDevice.h',
        include / 'IOKit/storage/IOStorageControllerCharacteristics.h',
        include / 'IOKit/storage/IOStorageDeviceCharacteristics.h',
        include / 'IOKit/storage/IOStorageProtocolCharacteristics.h',
    )
    if not all(header.is_file() and header.stat().st_size for header in required):
        profile = core / 'profiles/os/ios-27.2-24B119/profile.toml'
        pins = tomllib.loads(profile.read_text())['source']
        revision = next(pin['commit'] for pin in pins if pin['name'] == 'IOStorageFamily')
        subprocess.run(
            [sys.executable, tree / 'scripts/prepare-storage-headers.py',
             '--source', tree / 'refer/IOStorageFamily', '--revision', revision,
             '--output', output],
            cwd=tree, env=dict(os.environ, UNIXNU_SDKROOT=str(tree / '.cache/fakeroot')), check=True,
        )
    return include


tree, repo, v38, local, out = map(Path, sys.argv[1:])
core = repo / 'UniXNU-upstream'
source_dir = Path(__file__).resolve().parent
storage_include = ensure_storage_headers(tree, core)
out.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(tree / 'scripts'))
spec = importlib.util.spec_from_file_location('compile', tree / 'scripts/build-sheng-source-drivers.py')
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)
verified = core / 'kits/VerifiedRoot'
source = (tree / 'refer/IOStorageFamily/IOBlockStorageDevice.cpp').read_text()
old_macro = 'OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)'
assert source.count(old_macro) == 1
base = out / 'IOBlockStorageDevice.cpp'
base.write_text(source.replace(old_macro, '''
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
'''), newline='\n')
key = (Path('/root/work/xuanyuan-24B119/policies/ios-27.2-24B119/OS/trusted-key.bin')).read_bytes()
assert len(key) == 395
assert key == (Path('/root/work/xuanyuan-24B119/policies/ios-27.2-24B119/SystemOS/trusted-key.bin')).read_bytes()
anchor = out / 'RootAnchor.c'
anchor.write_text('const unsigned char verified_root_key[395] = {' + ','.join(map(str, key)) + '};\n', newline='\n')
obj = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
cpp = json.JSONDecoder().raw_decode((obj / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text())[0]
c = json.JSONDecoder().raw_decode((obj / 'osfmk/DEVELOPMENT/startup.o.json').read_text())[0]
incs = []
for p in (tree / '.cache/xnu-work/osfmk', storage_include, verified / 'include',
          source_dir, local, tree / '.cache/fakeroot/usr/local/include/corecrypto'):
    incs += ['-I', str(p)]
transport = source_dir / 'DadaUfs.cpp'
incs += ['-I', str(repo / 'board-drivers/DadaUfs27')]
translated_dma = os.environ.get('BH547_TRANSLATED_DMA') == '1'
large_ufs_io = os.environ.get('BH547_UFS_LARGE_IO') == '1'
queued_ufs_io = os.environ.get('BH547_UFS_QUEUED_IO') == '1'
direct_ufs_io = os.environ.get('BH547_UFS_DIRECT_IO') == '1'
ufs_block_mappings = os.environ.get('BH547_UFS_BLOCK_MAPPINGS') == '1'
ufs_clock_gating = os.environ.get('BH547_UFS_CLOCK_GATING') == '1'
ufs_aligned_buffers = os.environ.get('BH547_UFS_ALIGNED_BUFFERS') == '1'
ufs_interconnect = os.environ.get('BH547_UFS_INTERCONNECT') == '1'
ufs_interconnect_ddr = os.environ.get('BH547_UFS_INTERCONNECT_DDR') == '1'
ufs_interrupt_wide = os.environ.get('BH547_UFS_INTERRUPT_WIDE') == '1'
ufs_reinitialize = os.environ.get('BH547_UFS_REINITIALIZE') == '1'
ufs_rotate_fragments = os.environ.get('BH547_UFS_ROTATE_FRAGMENTS') == '1'
ufs_group_fragments = os.environ.get('BH547_UFS_GROUP_FRAGMENTS') == '1'
if large_ufs_io and not translated_dma:
    raise RuntimeError('Large UFS reads require the translated UFS DMA window')
if queued_ufs_io and not large_ufs_io:
    raise RuntimeError('Queued UFS reads require the large UFS DMA window')
if direct_ufs_io and not queued_ufs_io:
    raise RuntimeError('Direct UFS reads require the queued transport')
if ufs_block_mappings and not queued_ufs_io:
    raise RuntimeError('UFS 2 MiB mappings require the queued DMA window')
if ufs_clock_gating and not translated_dma:
    raise RuntimeError('Qualcomm UFS clock gating requires the translated transport')
if ufs_aligned_buffers and not queued_ufs_io:
    raise RuntimeError('Aligned UFS buffers require the queued transport')
if ufs_interconnect:
    if not queued_ufs_io:
        raise RuntimeError('The UFS interconnect vote requires the queued transport')
    incs += ['-I', str(repo / 'tmp/a830-src24-persist/platform/sm8750')]
if ufs_interconnect_ddr and not ufs_interconnect:
    raise RuntimeError('The UFS DDR vote requires the shared interconnect transport')
if ufs_interrupt_wide and not queued_ufs_io:
    raise RuntimeError('Interrupt-driven large reads require the queued transport')
if ufs_reinitialize and not translated_dma:
    raise RuntimeError('UFS link reinitialization requires the translated transport')
if ufs_rotate_fragments and not queued_ufs_io:
    raise RuntimeError('Rotating UFS read fragments requires the queued transport')
if ufs_group_fragments and not queued_ufs_io:
    raise RuntimeError('Grouping UFS read fragments requires the queued transport')
if translated_dma:
    smmu = v38 / 'adreno-host-deps/smmu-legacy-src'
    incs += ['-I', str(smmu)]
ram_sources = core / 'drivers/RamBlock'
ram = out / 'NativeRamBlock.cpp'
shutil.copyfile(ram_sources / ram.name, ram)
subprocess.run(['patch', '--batch', '-p1', '-i', local / 'ramblock-xuanyuan-optional-hooks.patch'],
               cwd=out, check=True)
incs += ['-I', str(ram_sources)]
paths = [base, transport, ram, local / 'XuanyuanStorageStart.cpp', Path('/root/work/xuanyuan-24A446/UniXNU-sheng/package/SourceRootBinding.cpp'),
         source_dir / 'CompressedRoot.c', anchor, verified / 'src/verified_root.c', verified / 'adapters/xnu_crypto.c',
         source_dir / 'QcomUfsDma.c',
         v38 / 'UniXNU-sm8750-common/kits/Sm8750Platform/SmmuLease.c']
if ufs_interconnect:
    paths.append(transport.with_name('UfsInterconnectFallback.c'))
if translated_dma:
    paths.append(transport.with_name('AppsSmmuDmaPort.cpp'))
    # Runtime links storage before the late board adapters. Use the same
    # ArmSmmu4K snapshot as those adapters and link it at the earlier stage.
    smmu_sources = sorted(smmu.glob('ArmSmmu4K*.c'))
    if len(smmu_sources) != 8:
        raise RuntimeError('The selected ArmSmmu4K snapshot is incomplete')
    if ufs_block_mappings:
        audit_source = out / 'ArmSmmu4KAudit.c'
        shutil.copyfile(smmu / audit_source.name, audit_source)
        subprocess.run(['patch', '--batch', '-p1', '-i', transport.with_name('arm-smmu-2m-audit.patch')],
                       cwd=out, check=True)
        smmu_sources = [audit_source if path.name == audit_source.name else path for path in smmu_sources]
    paths.extend(smmu_sources)
objects = []
prefix_map = os.environ.get('BH547_STORAGE_PREFIX_MAP')
for path in paths:
    dst = out / (path.stem + '.o')
    flags = ['-Wno-missing-designated-field-initializers', '-Wno-unknown-attributes']
    if prefix_map:
        flags.append(f'-ffile-prefix-map={prefix_map}')
    if large_ufs_io and path.name in ('DadaUfs.cpp', 'AppsSmmuDmaPort.cpp'):
        flags.append('-DBH547_UFS_LARGE_IO=1')
        if queued_ufs_io:
            flags.append('-DBH547_UFS_QUEUED_IO=1')
        if direct_ufs_io:
            flags.append('-DBH547_UFS_DIRECT_IO=1')
        if ufs_block_mappings:
            flags.append('-DBH547_UFS_BLOCK_MAPPINGS=1')
        if ufs_aligned_buffers:
            flags.append('-DBH547_UFS_ALIGNED_BUFFERS=1')
    if path == transport:
        flags.append("-mgeneral-regs-only")
        flags += ['-DNATIVE_VERIFIED_BLOCK=1', '-DXNU_KERNEL_PRIVATE=1']
        if ufs_clock_gating:
            flags.append('-DBH547_UFS_CLOCK_GATING=1')
        if ufs_interconnect:
            flags.append('-DBH547_UFS_INTERCONNECT=1')
        if ufs_interconnect_ddr:
            flags.append('-DBH547_UFS_INTERCONNECT_DDR=1')
        if ufs_interrupt_wide:
            flags.append('-DBH547_UFS_INTERRUPT_WIDE=1')
        if ufs_reinitialize:
            flags.append('-DBH547_UFS_REINITIALIZE=1')
        if ufs_rotate_fragments:
            flags.append('-DBH547_UFS_ROTATE_FRAGMENTS=1')
        if ufs_group_fragments:
            flags.append('-DBH547_UFS_GROUP_FRAGMENTS=1')
        if translated_dma:
            flags += ['-DBH547_TRANSLATED_DMA=1']
        if os.environ.get('BH547_UFS_BENCHMARK') == '1':
            flags += ['-DBH547_UFS_BENCHMARK=1']
    if path.name == "QcomUfsDma.c":
        flags += ["-Wno-unused-variable", "-Wno-unused-but-set-variable"]
    if path == base:
        flags += ['-Wno-error']
    record = c if path.suffix == '.c' else cpp
    args = build.compile_command(record, path, dst, incs, flags)
    run = subprocess.run(args, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (out / (path.stem + '.log')).write_text(run.stdout)
    if run.returncode:
        print(run.stdout, file=sys.stderr)
        raise SystemExit(run.returncode)
    if path in (base, transport, ram):
        late = dst.with_suffix('.late.o')
        subprocess.run([repo / 'clang-ptrauth/build/bin/llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                        '--globalize-symbol=__GLOBAL__sub_I_' + path.name, dst, late], check=True)
        dst = late
    objects.append(dst)
subprocess.run(['/opt/unixnu-linux/CommandLineTools/usr/bin/ar', 'rcs', out / 'libXuanyuanStorage.a', *objects], check=True)
