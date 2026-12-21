#!/usr/bin/env python3
"""Clone native41-clean-data to D: and append IODeviceTree:/product/audio (acoustic-id=2028) to kernel.macho.adt."""

import argparse
import json
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tempfile

DEFAULT_SRC = Path('/mnt/d/unixnu/work-bh547/boot-full-image4-bh-547-ipad11-audio-native41-clean-data')
DEFAULT_DEST = Path('/mnt/d/unixnu/work-bh547/boot-full-image4-bh-547-ipad11-audio-native41-adt1-clean-data')


class AdtNode:
    def __init__(self, props, children):
        self.props = props  # list of (name_bytes_32, raw_len_u32, val_bytes)
        self.children = children


def parse_node(buf, off):
    nprops, nchildren = struct.unpack_from('<II', buf, off)
    off += 8
    props = []
    for _ in range(nprops):
        raw_name = buf[off:off + 32]
        raw_len, = struct.unpack_from('<I', buf, off + 32)
        plen = raw_len & 0x7fffffff
        off += 36
        pval = buf[off:off + plen]
        off = (off + plen + 3) & ~3
        props.append((raw_name, raw_len, pval))
    children = []
    for _ in range(nchildren):
        child, off = parse_node(buf, off)
        children.append(child)
    return AdtNode(props, children), off


def serialize_node(node, out):
    out.extend(struct.pack('<II', len(node.props), len(node.children)))
    for raw_name, raw_len, pval in node.props:
        assert len(raw_name) == 32
        assert (raw_len & 0x7fffffff) == len(pval)
        out.extend(raw_name)
        out.extend(struct.pack('<I', raw_len))
        out.extend(pval)
        pad = (-len(pval)) & 3
        if pad:
            out.extend(b'\x00' * pad)
    for c in node.children:
        serialize_node(c, out)


def prop_dict(node):
    return {rn.split(b'\x00', 1)[0].decode('latin1'): val for rn, _, val in node.props}


def make_prop(name, val):
    nb = name.encode('ascii')
    assert len(nb) < 32
    raw_name = nb + b'\x00' * (32 - len(nb))
    return (raw_name, len(val), val)


def find_product(node):
    pd = prop_dict(node)
    if pd.get('name') == b'product\x00':
        return node
    for c in node.children:
        found = find_product(c)
        if found is not None:
            return found
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('src', nargs='?', type=Path, default=DEFAULT_SRC)
    parser.add_argument('dest', nargs='?', type=Path, default=DEFAULT_DEST)
    args = parser.parse_args()
    SRC = args.src.resolve(strict=True)
    DEST = args.dest.resolve()
    if DEST.exists():
        shutil.rmtree(DEST)
    DEST.mkdir(parents=True)
    for name in ('esp.img', 'unixnu.toml', 'boot.img', 'storage-build.json'):
        shutil.copyfile(SRC / name, DEST / name)

    esp = DEST / 'esp.img'
    survey = runpy.run_path('/mnt/d/unixnu/.build/host-inputs/work-bh547/audio/build-survey.py')
    tester = runpy.run_path('/mnt/d/unixnu/.build/host-inputs/work-bh547/audio/test-temporary-audio.py')
    packing = tester['RUN']['packing']
    read_fat = tester['RUN']['read_fat']
    file_sha = tester['RUN']['file_sha']

    orig_adt = read_fat(esp, packing['PAYLOAD'] + 'kernel.macho.adt')
    root, end_off = parse_node(orig_adt, 0)
    assert end_off == len(orig_adt), f'Unexpected ADT end {end_off} != {len(orig_adt)}'

    # Verify round-trip before mutation
    rt = bytearray()
    serialize_node(root, rt)
    assert bytes(rt) == orig_adt, 'Round-trip ADT mismatch'

    product = find_product(root)
    assert product is not None, 'Missing /product node'
    assert all(prop_dict(c).get('name') != b'audio\x00' for c in product.children), '/product/audio already exists'

    audio_props = [
        make_prop('name', b'audio\x00'),
        make_prop('acoustic-id', struct.pack('<I', 2028)),
        make_prop('enabledChannels', struct.pack('<I', 15)),
        make_prop('historyChannels', struct.pack('<I', 15)),
        make_prop('mach-time-audio-alignment', struct.pack('<I', 0)),
        make_prop('mach-time-audio-max-drift', struct.pack('<I', 100)),
        make_prop('stereo-sound-recording', struct.pack('<I', 1)),
        make_prop('supportedChannels', struct.pack('<I', 15)),
        make_prop('supports-advanced-vp-chatflavor', struct.pack('<I', 1)),
        make_prop('supports-always-listening', struct.pack('<I', 1)),
        make_prop('supports-audio-mix', struct.pack('<I', 1)),
        make_prop('supports-auto-mic-mode', struct.pack('<I', 1)),
        make_prop('supports-barge-in', struct.pack('<I', 1)),
        make_prop('supports-concurrent-hp-lp-mics', struct.pack('<I', 1)),
        make_prop('supports-secure-microphone', struct.pack('<I', 1)),
        make_prop('supports-spatial-facetime', struct.pack('<I', 1)),
        make_prop('usb-uses-audio-clock', struct.pack('<I', 1)),
        make_prop('use-case-struct-version', struct.pack('<I', 1)),
        make_prop('voiceTriggerChannels', struct.pack('<I', 1)),
        make_prop('wireless-splitter', struct.pack('<I', 1)),
    ]
    product.children.append(AdtNode(audio_props, []))

    new_adt = bytearray()
    serialize_node(root, new_adt)
    new_adt_bytes = bytes(new_adt)

    # Re-parse and verify
    check_root, check_end = parse_node(new_adt_bytes, 0)
    assert check_end == len(new_adt_bytes), f'New ADT end {check_end} != {len(new_adt_bytes)}'
    check_prod = find_product(check_root)
    audio_nodes = [c for c in check_prod.children if prop_dict(c).get('name') == b'audio\x00']
    assert len(audio_nodes) == 1
    assert struct.unpack('<I', prop_dict(audio_nodes[0])['acoustic-id'])[0] == 2028

    with tempfile.NamedTemporaryFile(dir=DEST, delete=False) as tf:
        tf.write(new_adt_bytes)
        tmp_path = Path(tf.name)
    try:
        subprocess.run(['mcopy', '-o', '-i', str(esp), str(tmp_path), '::/EFI/UniXNU/Payloads/kernel.macho.adt'], check=True)
    finally:
        tmp_path.unlink(missing_ok=True)

    readback_adt = read_fat(esp, packing['PAYLOAD'] + 'kernel.macho.adt')
    assert readback_adt == new_adt_bytes, 'ADT readback mismatch'

    manifest = json.loads((DEST / 'storage-build.json').read_text())
    manifest['retained']['kernel.macho.adt'] = packing['sha'](new_adt_bytes)
    manifest['images']['esp.img'] = file_sha(esp)
    (DEST / 'storage-build.json').write_text(json.dumps(manifest, indent=2) + '\n')

    survey['pack_ram_boot'](DEST)
    tester['qualify'](DEST)
    print(f'PATCHED ADT OK: {len(orig_adt)} -> {len(new_adt_bytes)} bytes, dest={DEST}')


if __name__ == '__main__':
    main()
