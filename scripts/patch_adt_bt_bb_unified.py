#!/usr/bin/env python3
"""Add Bluetooth, Mav25, haptics, proximity, UDID version 2, and ALS to the 24B119 ADT."""

import argparse
from pathlib import Path
import runpy
import stat
import struct

from patch_adt_bt_unified import (
    ADT_TOOLS, BT_PROPERTIES, DEFAULT_ADT, patch_adt as patch_bluetooth, write_adt,
)


BASEBAND_PROPERTIES = {
    "name": b"baseband\0",
    "device_type": b"baseband\0",
    "compatible": b"baseband,mav25\0",
    "baseband-chipset": b"Mav25\0",
    "model": b"Mav25\0",
    "transport-type": b"pcie\0",
    "chip-id": struct.pack("<I", 0x5575),
    "chip-rev": struct.pack("<I", 0),
    "class": struct.pack("<I", 3),
    "imeisv": struct.pack("<I", 10),
}
HAPTICS_PROPERTIES = {
    "name": b"haptics\0",
    "closed-loop": struct.pack("<I", 1),
    "power-control-features": struct.pack("<I", 2),
    "supports-3rd-party-haptics": struct.pack("<I", 1),
}
PRODUCT_PROPERTIES = {
    "has-prox": struct.pack("<I", 1),
    "udid-version": struct.pack("<I", 2),
}

AOP_PROPERTIES = (
    ("/arm-io/aop", {"name": b"aop\0"}),
    ("/arm-io/aop/iop-aop-nub", {"name": b"iop-aop-nub\0"}),
    ("/arm-io/aop/iop-aop-nub/als", {"name": b"als\0", "supports-float-lux": struct.pack("<I", 1)}),
)
DRIVER_MATCH_PROPERTIES = ("compatible", "device_type")


def patch_adt(original: bytes) -> bytes:
    tools = runpy.run_path(str(ADT_TOOLS))
    parse = tools["parse_node"]
    props = tools["prop_dict"]
    make_prop = tools["make_prop"]

    def encode(node) -> bytes:
        output = bytearray()
        tools["serialize_node"](node, output)
        return bytes(output)

    def decode(data: bytes):
        node, end = parse(data, 0)
        if end != len(data) or encode(node) != data:
            raise ValueError(f"ADT round trip failed at {end} of {len(data)} bytes")
        return node

    def child_at(parent, path: str, *, required=True):
        name = path.rsplit("/", 1)[-1].encode("ascii") + b"\0"
        matches = [child for child in parent.children if props(child).get("name") == name]
        if len(matches) > 1 or (required and not matches):
            raise ValueError(f"Expected exactly one {path} node")
        return matches[0] if matches else None

    def property_name(prop):
        return prop[0].split(b"\0", 1)[0].decode("latin1")

    def ensure_properties(node, path, expected):
        for name, value in expected.items():
            indices = [i for i, prop in enumerate(node.props) if property_name(prop) == name]
            if len(indices) > 1:
                raise ValueError(f"Duplicate ADT property {path}/{name}")
            prop = make_prop(name, value)
            if indices:
                node.props[indices[0]] = prop
            else:
                node.props.append(prop)

    def ensure_child(parent, path, expected):
        node = child_at(parent, path, required=False)
        if node is None:
            node = tools["AdtNode"]([], [])
            parent.children.append(node)
        ensure_properties(node, path, expected)
        return node

    def verify_properties(node, path, expected):
        for name, value in expected.items():
            matching = [prop for prop in node.props if property_name(prop) == name]
            if matching != [make_prop(name, value)]:
                raise ValueError(f"ADT verification failed for {path}/{name}")

    root = decode(patch_bluetooth(original))
    chosen = props(child_at(root, "/chosen"))
    if len(chosen.get("unique-chip-id", b"")) != 8 or len(chosen.get("chip-id", b"")) != 4:
        raise ValueError("Expected /chosen with an 8-byte unique-chip-id and a 4-byte chip-id")
    product = child_at(root, "/product")
    ensure_child(product, "/product/haptics", HAPTICS_PROPERTIES)
    ensure_properties(product, "/product", PRODUCT_PROPERTIES)
    ensure_child(root, "/baseband", BASEBAND_PROPERTIES)

    node = child_at(root, "/arm-io")
    for path, expected in AOP_PROPERTIES:
        node = ensure_child(node, path, expected)
        # Keep these discovery nodes out of Apple AOP driver matching.
        node.props = [prop for prop in node.props if property_name(prop) not in DRIVER_MATCH_PROPERTIES]
    patched = encode(root)

    verified = decode(patched)
    arm_io = child_at(verified, "/arm-io")
    verify_properties(child_at(arm_io, "/arm-io/bluetooth"), "/arm-io/bluetooth", BT_PROPERTIES)
    verify_properties(child_at(verified, "/baseband"), "/baseband", BASEBAND_PROPERTIES)
    product = child_at(verified, "/product")
    verify_properties(child_at(product, "/product/haptics"), "/product/haptics", HAPTICS_PROPERTIES)
    verify_properties(product, "/product", PRODUCT_PROPERTIES)

    node = arm_io
    for path, expected in AOP_PROPERTIES:
        node = child_at(node, path)
        verify_properties(node, path, expected)
        if any(name in props(node) for name in DRIVER_MATCH_PROPERTIES):
            raise ValueError(f"Unexpected driver match properties on {path}")
    return patched


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("adt", nargs="?", type=Path, default=DEFAULT_ADT)
    target = parser.parse_args().adt
    # Resolve the directory only so atomic replacement cannot follow a symlink
    # from the staging filename to the golden baseline.
    target = target.parent.resolve(strict=True) / target.name
    backup = target.with_name(target.name + ".boot146.orig")
    original = backup.read_bytes()
    if target.is_symlink():
        raise ValueError(f"ADT staging target is a symlink: {target}")
    patched = patch_adt(original)
    if not target.exists() or target.read_bytes() != patched:
        write_adt(target, patched, stat.S_IMODE(backup.stat().st_mode))
    if target.read_bytes() != patched:
        raise ValueError(f"ADT readback differs: {target}")
    print(
        "Verified /arm-io/bluetooth, /baseband, /product/haptics, /product/has-prox=1, /product/udid-version=2, "
        f"and /arm-io/aop/iop-aop-nub/als (supports-float-lux=1) in {target} "
        f"({len(original)} -> {len(patched)} bytes)"
    )


if __name__ == "__main__":
    main()
