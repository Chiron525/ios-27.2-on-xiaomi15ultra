#!/usr/bin/env python3
"""Build, verify, and publish the isolated Wave 79 iOS 27 GPU bundle in UniXNU-D."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile


WAVE = Path('/root/work/xuanyuan-24B119/gpu-24B119-wave79')
ROOT = WAVE / 'UniXNU'
BUILD = ROOT / 'build'
WRAPPERS = Path('/root/work/xuanyuan-24B119/gpu-24B119-wave79/darwin-tools-ios27')
RUST_BIN = Path('/root/work/xuanyuan-v38-irq-v44/metal-userspace/rust-1.98.0/bin')
TURNIP_NAME = 'libvulkan_freedreno.dylib'
PLUGIN_NAME = 'NativeAdrenoMetal'
BUNDLE_NAME = PLUGIN_NAME + '.bundle'
BRIDGE = BUILD / 'adreno-metal-bridge/ios27/libadreno_metal_bridge.a'
TURNIP = BUILD / 'mesa-tu-ios27/src/freedreno/vulkan' / TURNIP_NAME
PLUGIN_BUNDLE = BUILD / 'adreno-metal-plugin27' / BUNDLE_NAME
INSTRUCTION = re.compile(r'^\s*[0-9a-f]+:\s+([a-z][a-z0-9.]*)\s*(.*)$', re.IGNORECASE)
CSSC_MNEMONICS = {'abs', 'cnt', 'ctz', 'smax', 'smin', 'umax', 'umin'}
GENERAL_REGISTER = re.compile(r'[wx](?:[0-9]+|zr|sp)\b', re.IGNORECASE)


def run(command, env, **kwargs):
    return subprocess.run(command, cwd=ROOT, env=env, check=True, text=True, **kwargs)


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256')


def check_cssc(binary, env):
    command = ['llvm-objdump', '--disassemble', '--no-show-raw-insn', '--mattr=+cssc', binary]
    count = 0
    with subprocess.Popen(command, cwd=ROOT, env=env, text=True, stdout=subprocess.PIPE) as process:
        for line in process.stdout:
            instruction = INSTRUCTION.match(line)
            if instruction is None:
                continue
            count += 1
            mnemonic, operands = instruction.groups()
            # Several mnemonics also name SIMD instructions. CSSC uses GP destinations.
            if mnemonic.lower() in CSSC_MNEMONICS and GENERAL_REGISTER.match(operands):
                process.terminate()
                raise SystemExit(f'CSSC > 0 in {binary.name}: {line.strip()}')
        if process.wait():
            raise SystemExit(f'llvm-objdump failed for {binary.name} (exit {process.returncode})')
    if count == 0:
        raise SystemExit(f'llvm-objdump produced no instructions for {binary.name}')
    print(f'{binary.name} CSSC=0 ({count} instructions)', flush=True)


def verify_bundle(bundle, env):
    binary = bundle / PLUGIN_NAME
    dylib = bundle / TURNIP_NAME
    manifest_path = bundle / 'gpu-build.json'
    for candidate in (binary, dylib, manifest_path, bundle / 'Info.plist'):
        if candidate.is_symlink() or not candidate.is_file():
            raise SystemExit(f'Missing or invalid bundle member {candidate}')
    check_cssc(binary, env)
    check_cssc(dylib, env)
    # The WSL signing shim verifies the page hashes and special slots in display mode.
    for signed in (bundle, dylib):
        detail = run(['codesign', '--display', '--verbose=4', signed], env, capture_output=True).stderr
        if not re.search(r'^CDHash=[a-f0-9]{40}\nPage size=4096$', detail, re.MULTILINE):
            raise SystemExit(f'Could not verify 4 KiB signing for {signed.name}')
    with (bundle / '_CodeSignature/CodeResources').open('rb') as stream:
        seals = plistlib.load(stream)['files2']
    for member in (manifest_path, dylib):
        if seals.get(member.name, {}).get('hash2') != sha256(member).digest():
            raise SystemExit(f'Bundle resource seal differs for {member.name}')
    manifest = json.loads(manifest_path.read_text())
    uuid_output = run(['xcrun', 'dwarfdump', '--uuid', dylib], env, capture_output=True).stdout
    uuid = re.search(r'UUID:\s+([0-9a-fA-F-]{36})', uuid_output)
    if (manifest.get('target') != 'ios27' or not uuid
            or manifest.get('turnip_uuid') != uuid[1].replace('-', '').lower()
            or not re.fullmatch(r'[0-9a-f]{32}', manifest.get('runtime', ''))
            or manifest.get('cache_build') != f"{manifest['runtime']}-{manifest['turnip_uuid']}"):
        raise SystemExit('gpu-build.json has an invalid target or cache_build identity')
    return manifest


def publish_bundle(env):
    destination = WAVE / BUNDLE_NAME
    with tempfile.TemporaryDirectory(prefix='wave79-bundle-', dir=BUILD) as directory:
        staging = Path(directory)
        bundle = Path(shutil.copytree(PLUGIN_BUNDLE, staging / BUNDLE_NAME))
        manifest = verify_bundle(bundle, env)
        previous = staging / 'previous.bundle'
        if destination.exists():
            if destination.is_symlink() or not destination.is_dir():
                raise SystemExit(f'Unexpected bundle destination {destination}')
            destination.rename(previous)
        try:
            bundle.rename(destination)
        except BaseException:
            if previous.exists():
                previous.rename(destination)
            raise

    files = [TURNIP, BRIDGE, *(p for p in sorted(destination.rglob('*')) if p.is_file())]
    result = {
        'files': {str(path.relative_to(WAVE)): {
            'bytes': path.stat().st_size,
            'sha256': sha256(path).hexdigest(),
        } for path in files},
        'gpu-build.json': manifest,
    }
    print(json.dumps(result, indent=2))
    print('WAVE79_GPU_BUNDLE_OK')


def main():
    argparse.ArgumentParser(description=__doc__).parse_args()
    if (ROOT.resolve() != ROOT or not (ROOT / 'scripts/build-turnip-darwin.py').is_file()
            or BUILD.resolve() != BUILD or (WAVE / 'tools').is_symlink()):
        raise SystemExit('Run inside UniXNU-D with the staged, isolated Wave 79 workspace')
    BUILD.mkdir(exist_ok=True)
    temporary = BUILD / 'tmp'
    temporary.mkdir(exist_ok=True)
    cargo_home = ROOT / '.cache/wave71-cargo-home'
    if cargo_home.resolve() != cargo_home or not (cargo_home / 'registry').is_dir():
        raise SystemExit(f'Missing isolated Cargo registry at {cargo_home}')
    env = dict(os.environ, PATH=os.pathsep.join(map(str, [WRAPPERS, WAVE / 'tools', RUST_BIN, '/usr/bin', '/bin'])),
               CARGO_HOME=str(cargo_home), CARGO_NET_OFFLINE='true', PYTHONDONTWRITEBYTECODE='1',
               TMPDIR=str(temporary))
    for name in ('NMB_PREBUILT_BRIDGE', 'RUSTFLAGS', 'RUSTC', 'RUSTC_WRAPPER', 'RUSTC_WORKSPACE_WRAPPER',
                 'CARGO_ENCODED_RUSTFLAGS'):
        env.pop(name, None)
    for tool in ('xcrun', 'clang', 'clang++', 'cargo', 'rustc', 'llvm-as', 'llvm-objdump', 'ninja',
                 'codesign', 'glslangValidator', 'glslc', 'spirv-val'):
        if not shutil.which(tool, path=env['PATH']):
            raise SystemExit(f'Missing required tool {tool}')

    def build(name, build_env, *options):
        run([sys.executable, ROOT / 'scripts' / name, '--target', 'ios27', *options], build_env)

    with (BUILD / '.wave79.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not TURNIP.is_file():
            raise SystemExit(f'Missing prebuilt Turnip at {TURNIP}')
        skip_bridge = os.environ.get('WAVE79_SKIP_BRIDGE', '1') != '0'
        if not skip_bridge:
            build('build-adreno-metal-bridge.py', env)
        if not BRIDGE.is_file() or not BRIDGE.with_suffix('.a.json').is_file():
            raise SystemExit(f'Missing prebuilt Rust bridge or metadata at {BRIDGE}')
        plugin_env = dict(env, NMB_PREBUILT_BRIDGE=str(BRIDGE.with_suffix('.a.json')))
        build('build-adreno-metal-plugin.py', plugin_env, '--no-replay', '--bundle-only')
        publish_bundle(env)


if __name__ == '__main__':
    main()
