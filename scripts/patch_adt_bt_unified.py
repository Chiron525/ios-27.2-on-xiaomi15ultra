#!/usr/bin/env python3
"""Add the xuanyuan Bluetooth node to the 24B119 ADT using its Boot 146 backup."""

import argparse
import os
from pathlib import Path
import runpy
import stat
import struct
import tempfile


DEFAULT_ADT = Path("/root/work/xuanyuan-24B119/stage-24B119-unified/kernel.macho.adt")
ADT_TOOLS = Path(__file__).resolve().parent / "patch-adt-audio.py"
BT_PROPERTIES = {
    "name": b"bluetooth\0",
    "device_type": b"bluetooth\0",
    "compatible": b"xiaomi,xuanyuan-bluetooth\0",
    "status": b"okay\0",
    "transport-encoding": struct.pack("<I", 1),
    "transport-speed": struct.pack("<I", 3200000),
}


def write_adt(path: Path, data: bytes, mode: int, *, backup: bool = False) -> None:
    with tempfile.NamedTemporaryFile(prefix=f".{path.name}.", dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            os.fchmod(stream.fileno(), mode)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
            if backup:
                try:
                    os.link(temporary, path)
                except FileExistsError:
                    pass
            else:
                os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)


def patch_adt(data: bytes) -> bytes:
    tools = runpy.run_path(str(ADT_TOOLS))
    parse_node = tools["parse_node"]
    serialize_node = tools["serialize_node"]
    prop_dict = tools["prop_dict"]

    def child_index(parent, name: str, *, required: bool = True) -> int | None:
        encoded = name.encode("ascii") + b"\0"
        matches = [index for index, child in enumerate(parent.children) if prop_dict(child).get("name") == encoded]
        if len(matches) > 1 or (required and not matches):
            raise ValueError(f"Expected one ADT child named {name}, found {len(matches)}")
        return matches[0] if matches else None

    def encode(node) -> bytes:
        output = bytearray()
        serialize_node(node, output)
        return bytes(output)

    def decode(buf: bytes):
        node, end = parse_node(buf, 0)
        if end != len(buf) or encode(node) != buf:
            raise ValueError(f"ADT round trip failed at {end} of {len(buf)} bytes")
        return node

    root = decode(data)
    chosen = root.children[child_index(root, "chosen")]
    if "text-fixups" not in prop_dict(chosen) and child_index(chosen, "text-fixups", required=False) is None:
        raise ValueError("Missing /chosen/text-fixups")
    product = root.children[child_index(root, "product")]
    child_index(product, "audio")
    arm_io = root.children[child_index(root, "arm-io")]
    child_index(arm_io, "wlan")

    index = child_index(arm_io, "bluetooth", required=False)
    bluetooth = tools["AdtNode"]([], []) if index is None else arm_io.children.pop(index)
    preserved = encode(root)
    bluetooth.props = [tools["make_prop"](name, value) for name, value in BT_PROPERTIES.items()]
    arm_io.children.insert(len(arm_io.children) if index is None else index, bluetooth)
    patched = encode(root)

    checked = decode(patched)
    checked_arm_io = checked.children[child_index(checked, "arm-io")]
    checked_bt = checked_arm_io.children.pop(child_index(checked_arm_io, "bluetooth"))
    if len(checked_bt.props) != len(BT_PROPERTIES) or prop_dict(checked_bt) != BT_PROPERTIES:
        raise ValueError("/arm-io/bluetooth properties differ from the expected values")
    if encode(checked) != preserved:
        raise ValueError("ADT changed outside /arm-io/bluetooth")
    return patched


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("adt", nargs="?", type=Path, default=DEFAULT_ADT)
    target = parser.parse_args().adt.resolve(strict=True)
    backup = target.with_name(target.name + ".boot146.orig")
    if not backup.exists():
        original = target.read_bytes()
        write_adt(backup, original, stat.S_IMODE(target.stat().st_mode), backup=True)
    original = backup.read_bytes()
    patched = patch_adt(original)
    if target.read_bytes() != patched:
        write_adt(target, patched, stat.S_IMODE(backup.stat().st_mode))
    if target.read_bytes() != patched:
        raise ValueError(f"ADT readback differs: {target}")
    print(f"Verified /arm-io/bluetooth in {target} ({len(original)} -> {len(patched)} bytes, baseline {backup})")


if __name__ == "__main__":
    main()
