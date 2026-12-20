#!/usr/bin/env python3
"""Add Wave 73 GPS, hotspot and camera flash capabilities to the 24B119 ADT."""

import argparse
import os
from pathlib import Path
import runpy
import stat
import struct

import patch_adt_wave72 as wave72

unified = wave72.unified


ONE = struct.pack("<I", 1)
PRODUCT_PROPERTIES = {"personal-hotspot": ONE, "gps-capable": ONE}
CAMERA_PROPERTIES = {"name": b"camera\0", "flash": ONE}


def patch_adt(original: bytes) -> bytes:
    baseline = wave72.patch_adt(original)
    tools = runpy.run_path(str(unified.ADT_TOOLS))
    props = tools["prop_dict"]
    make_prop = tools["make_prop"]

    def encode(node) -> bytes:
        output = bytearray()
        tools["serialize_node"](node, output)
        return bytes(output)

    def decode(data: bytes):
        node, end = tools["parse_node"](data, 0)
        if end != len(data) or encode(node) != data:
            raise ValueError(f"ADT round trip failed at {end} of {len(data)} bytes")
        return node

    def child_at(parent, path: str, *, required: bool = True):
        name = path.rsplit("/", 1)[-1].encode("ascii") + b"\0"
        matches = [child for child in parent.children if props(child).get("name") == name]
        if len(matches) > 1 or (required and not matches):
            raise ValueError(f"Expected exactly one {path} node")
        return matches[0] if matches else None

    def property_name(prop):
        return prop[0].split(b"\0", 1)[0].decode("latin1")

    def ensure_properties(node, path: str, expected):
        for name, value in expected.items():
            indices = [i for i, prop in enumerate(node.props) if property_name(prop) == name]
            if len(indices) > 1:
                raise ValueError(f"Duplicate ADT property {path}/{name}")
            prop = make_prop(name, value)
            if indices:
                node.props[indices[0]] = prop
            else:
                node.props.append(prop)

    def verify_properties(node, path: str, expected):
        for name, value in expected.items():
            matching = [prop for prop in node.props if property_name(prop) == name]
            if matching != [make_prop(name, value)]:
                raise ValueError(f"ADT verification failed for {path}/{name}")

    root = decode(baseline)
    product = child_at(root, "/product")
    ensure_properties(product, "/product", PRODUCT_PROPERTIES)
    camera = child_at(product, "/product/camera", required=False)
    if camera is None:
        camera = tools["AdtNode"]([], [])
        product.children.append(camera)
    ensure_properties(camera, "/product/camera", CAMERA_PROPERTIES)
    patched = encode(root)

    verified = decode(patched)
    product = child_at(verified, "/product")
    verify_properties(product, "/product", {"supports-lotx": ONE, **PRODUCT_PROPERTIES})
    verify_properties(child_at(product, "/product/camera"), "/product/camera", CAMERA_PROPERTIES)
    if child_at(child_at(verified, "/arm-io"), "/arm-io/disp0", required=False) is not None:
        raise ValueError("Unexpected ADT node /arm-io/disp0")
    return patched


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    stage = Path(os.environ.get("XY_WAVE73_STAGE", "/root/work/xuanyuan-24B119/stage-24B119-wave73"))
    parser.add_argument("adt", nargs="?", type=Path, default=stage / "kernel.macho.adt")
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
        unified.write_adt(target, patched, stat.S_IMODE(backup.stat().st_mode))
    if target.read_bytes() != patched:
        raise ValueError(f"ADT readback differs: {target}")
    print(
        "Verified /product/supports-lotx=1, /product/personal-hotspot=1, /product/gps-capable=1, "
        f"/product/camera/flash=1 and absence of /arm-io/disp0 in {target} "
        f"({len(original)} -> {len(patched)} bytes)"
    )


if __name__ == "__main__":
    main()
