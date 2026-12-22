"""Build late-bound UFS classes using the supplied unified XNU compile records.

Supports both the clean-room UniXNU invocation:
    python3 package/storage-ufs/build-storage-archive.py \\
        --tree <UNIXNU_BUILD_TREE> \\
        --core <UNIXNU_ROOT> \\
        --out <OUT_DIR> \\
        [--policy-dir <POLICIES_IOS_27_2_24B119_DIR>]

and the legacy 5-positional-argument invocation used by archived Wave 74/80 scripts:
    python3 build-storage-archive.py <TREE> <REPO> <V38> <LOCAL_STORAGE_INPUTS> <OUT_DIR>

Per official UniXNU policy, `trusted-key.bin` (395-byte VROOTKEY owner anchor) is NEVER
committed to Git. Generate it locally from your own legally extracted OS/SystemOS images via:
    python3 scripts/make-root-policies.py --tree <TREE> \\
        --output <POLICY_DIR> \\
        --window OS=<OS_RAW_IMG>:0A1F8F3F-D848-49EA-9F0B-FA37655CF95E \\
        --window SystemOS=<SYSTEMOS_RAW_IMG>:2355BF5E-12D4-4AAF-8324-F90F97E0E1D4
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib


def ensure_storage_headers(tree: Path, core: Path, board_repo: Path) -> Path:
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
        if not profile.is_file():
            profile = board_repo / 'profiles/os/ios-27.2-24B119/profile.toml'
        pins = tomllib.loads(profile.read_text())['source']
        revision = next(pin['commit'] for pin in pins if pin['name'] == 'IOStorageFamily')
        subprocess.run(
            [sys.executable, tree / 'scripts/prepare-storage-headers.py',
             '--source', tree / 'refer/IOStorageFamily', '--revision', revision,
             '--output', output],
            cwd=tree, env=dict(os.environ, UNIXNU_SDKROOT=str(tree / '.cache/fakeroot')), check=True,
        )
    return include


def resolve_first(candidates: list[Path], label: str) -> Path:
    for path in candidates:
        if path and path.exists():
            return path
    tried = ', '.join(str(p) for p in candidates if p)
    raise SystemExit(f'Missing {label}. Tried: {tried}')


def resolve_tool(env_var: str, explicit: str | None, fallbacks: list[str | Path], label: str) -> str:
    if explicit:
        return explicit
    from_env = os.environ.get(env_var)
    if from_env:
        return from_env
    for candidate in fallbacks:
        text = str(candidate)
        if '/' in text or '\\' in text:
            if Path(text).is_file():
                return text
        else:
            found = shutil.which(text)
            if found:
                return found
    raise SystemExit(f'Required tool {label} not found; set {env_var} or install it on PATH')


def load_trusted_key(policy_dir: Path | None, core: Path, board_repo: Path) -> bytes:
    candidates = []
    if policy_dir is not None:
        candidates.append(policy_dir)
    env_policy = os.environ.get('XY_POLICY_DIR')
    if env_policy:
        candidates.append(Path(env_policy))
    candidates.extend([
        core / 'scripts/policies/ios-27.2-24B119',
        board_repo / 'scripts/policies/ios-27.2-24B119',
    ])
    for base in candidates:
        os_key = base / 'OS/trusted-key.bin'
        sys_key = base / 'SystemOS/trusted-key.bin'
        if os_key.is_file() and sys_key.is_file():
            key = os_key.read_bytes()
            if len(key) != 395:
                raise SystemExit(f'{os_key} must be 395 bytes (VROOTKEY anchor), got {len(key)}')
            if key != sys_key.read_bytes():
                raise SystemExit(f'OS and SystemOS trusted-key.bin differ under {base}')
            return key
    searched = '\n  - '.join(str(p) for p in candidates)
    raise SystemExit(
        'Missing locally generated VROOTKEY anchor (OS/trusted-key.bin & SystemOS/trusted-key.bin).\n'
        'Per official UniXNU policy, trusted-key.bin is a device-private owner key and is NEVER committed to Git.\n'
        f'Searched:\n  - {searched}\n'
        'Generate it locally from your own extracted iOS 27.2 (24B119) OS/SystemOS images:\n'
        '  python3 <UNIXNU_ROOT>/scripts/make-root-policies.py \\\n'
        '      --tree <TREE> --output <POLICY_DIR> \\\n'
        '      --window OS=<OS_RAW_IMG>:0A1F8F3F-D848-49EA-9F0B-FA37655CF95E \\\n'
        '      --window SystemOS=<SYSTEMOS_RAW_IMG>:2355BF5E-12D4-4AAF-8324-F90F97E0E1D4\n'
        'Then pass --policy-dir <POLICY_DIR> or set XY_POLICY_DIR=<POLICY_DIR>.'
    )


def parse_args(argv: list[str]):
    if len(argv) == 5 and not any(a.startswith('-') for a in argv):
        # Legacy 5-positional invocation: tree repo v38 local out
        tree, repo, v38, local, out = map(Path, argv)
        core = Path(os.environ['XY_UNIXNU_CORE']) if os.environ.get('XY_UNIXNU_CORE') else (repo / 'UniXNU-upstream')
        return argparse.Namespace(
            tree=tree, core=core, out=out, policy_dir=None,
            repo=repo, v38=v38, local=local, llvm_objcopy=None, ar=None,
        )
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=Path, required=True, help='Unified UniXNU build tree')
    parser.add_argument('--core', type=Path, required=True, help='UniXNU core repository root')
    parser.add_argument('--out', type=Path, required=True, help='Output directory for libXuanyuanStorage.a')
    parser.add_argument('--policy-dir', type=Path, default=None,
                        help='Directory containing locally generated OS/trusted-key.bin and SystemOS/trusted-key.bin')
    parser.add_argument('--llvm-objcopy', default=None, help='Path to llvm-objcopy')
    parser.add_argument('--ar', default=None, help='Path to ar / llvm-ar')
    ns = parser.parse_args(argv)
    ns.repo = None
    ns.v38 = None
    ns.local = None
    return ns


def main(argv: list[str] | None = None) -> None:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    source_dir = Path(__file__).resolve().parent
    board_repo = source_dir.parents[1]
    tree = args.tree.resolve()
    core = args.core.resolve()
    out = args.out.resolve()
    local = args.local.resolve() if args.local else source_dir

    storage_include = ensure_storage_headers(tree, core, board_repo)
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

    key = load_trusted_key(args.policy_dir, core, board_repo)
    anchor = out / 'RootAnchor.c'
    anchor.write_text('const unsigned char verified_root_key[395] = {' + ','.join(map(str, key)) + '};\n', newline='\n')

    obj = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    cpp = json.JSONDecoder().raw_decode((obj / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text())[0]
    c = json.JSONDecoder().raw_decode((obj / 'osfmk/DEVELOPMENT/startup.o.json').read_text())[0]

    incs = []
    for p in (tree / '.cache/xnu-work/osfmk', storage_include, verified / 'include',
              source_dir, local, tree / '.cache/fakeroot/usr/local/include/corecrypto'):
        if p.is_dir():
            incs += ['-I', str(p)]
    transport = source_dir / 'DadaUfs.cpp'
    if args.repo and (args.repo / 'board-drivers/DadaUfs27').is_dir():
        incs += ['-I', str(args.repo / 'board-drivers/DadaUfs27')]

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
        interconnect_inc = resolve_first(
            [board_repo / 'package/adreno830/platform/sm8750',
             *( [args.repo / 'tmp/a830-src24-persist/platform/sm8750'] if args.repo else [] )],
            'SM8750 interconnect headers',
        )
        incs += ['-I', str(interconnect_inc)]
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

    smmu = None
    if translated_dma:
        smmu = resolve_first(
            [source_dir / 'smmu-4k',
             *( [args.v38 / 'adreno-host-deps/smmu-legacy-src'] if args.v38 else [] )],
            'ArmSmmu4K sources',
        )
        incs += ['-I', str(smmu)]

    ram_sources = core / 'drivers/RamBlock'
    ram = out / 'NativeRamBlock.cpp'
    shutil.copyfile(ram_sources / ram.name, ram)
    ramblock_patch = resolve_first(
        [source_dir / 'ramblock-xuanyuan-optional-hooks.patch',
         local / 'ramblock-xuanyuan-optional-hooks.patch'],
        'ramblock-xuanyuan-optional-hooks.patch',
    )
    subprocess.run(['patch', '--batch', '-p1', '-i', str(ramblock_patch)], cwd=out, check=True)
    incs += ['-I', str(ram_sources)]

    storage_start = resolve_first(
        [source_dir / 'XuanyuanStorageStart.cpp', local / 'XuanyuanStorageStart.cpp'],
        'XuanyuanStorageStart.cpp',
    )
    source_root_binding = resolve_first(
        [source_dir / 'SourceRootBinding.cpp'],
        'SourceRootBinding.cpp',
    )
    smmu_lease = resolve_first(
        [board_repo / 'soc/sm8750/kits/Sm8750Platform/SmmuLease.c',
         *( [args.v38 / 'UniXNU-sm8750-common/kits/Sm8750Platform/SmmuLease.c'] if args.v38 else [] )],
        'Sm8750Platform/SmmuLease.c',
    )

    paths = [
        base, transport, ram, storage_start, source_root_binding,
        source_dir / 'CompressedRoot.c', anchor,
        verified / 'src/verified_root.c', verified / 'adapters/xnu_crypto.c',
        source_dir / 'QcomUfsDma.c', smmu_lease,
    ]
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
            subprocess.run(['patch', '--batch', '-p1', '-i', str(transport.with_name('arm-smmu-2m-audit.patch'))],
                           cwd=out, check=True)
            smmu_sources = [audit_source if path.name == audit_source.name else path for path in smmu_sources]
        paths.extend(smmu_sources)

    clang_bin_dir = (
        Path(os.environ['UNIXNU_ARM64E_CLANG']).resolve().parent
        if os.environ.get('UNIXNU_ARM64E_CLANG') else None
    )
    tc_llvm_bin = Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/unixnu-linux')) / 'llvm/bin'
    llvm_objcopy = resolve_tool(
        'LLVM_OBJCOPY', args.llvm_objcopy,
        [*( [clang_bin_dir / 'llvm-objcopy'] if clang_bin_dir else [] ),
         *( [args.repo / 'clang-ptrauth/build/bin/llvm-objcopy'] if args.repo else [] ),
         tc_llvm_bin / 'llvm-objcopy',
         '/opt/unixnu-linux/llvm/bin/llvm-objcopy',
         'llvm-objcopy'],
        'llvm-objcopy',
    )
    ar_tool = resolve_tool(
        'AR', args.ar,
        [*( [clang_bin_dir / 'llvm-ar'] if clang_bin_dir else [] ),
         tc_llvm_bin / 'llvm-ar',
         '/opt/unixnu-linux/CommandLineTools/usr/bin/ar',
         '/opt/unixnu-linux/llvm/bin/llvm-ar',
         'llvm-ar', 'ar'],
        'ar / llvm-ar',
    )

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
            flags.append('-mgeneral-regs-only')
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
        if path.name == 'QcomUfsDma.c':
            flags += ['-Wno-unused-variable', '-Wno-unused-but-set-variable']
        if path == base:
            flags += ['-Wno-error']
        record = c if path.suffix == '.c' else cpp
        compile_args = build.compile_command(record, path, dst, incs, flags)
        run = subprocess.run(compile_args, cwd=record['directory'],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        (out / (path.stem + '.log')).write_text(run.stdout)
        if run.returncode:
            print(run.stdout, file=sys.stderr)
            raise SystemExit(run.returncode)
        if path in (base, transport, ram):
            late = dst.with_suffix('.late.o')
            subprocess.run([llvm_objcopy, '--remove-section=__DATA,__mod_init_func',
                            '--globalize-symbol=__GLOBAL__sub_I_' + path.name, str(dst), str(late)], check=True)
            dst = late
        objects.append(dst)
    subprocess.run([ar_tool, 'rcs', str(out / 'libXuanyuanStorage.a'), *(str(o) for o in objects)], check=True)


if __name__ == '__main__':
    main()
