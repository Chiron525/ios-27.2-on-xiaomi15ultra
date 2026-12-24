#!/usr/bin/env python3
"""Enable the stock Dynamic Island and PiP capabilities on the Boot 394 ADT."""

import argparse
from pathlib import Path
import struct

import patch_adt_wave80 as wave80


WAVE81_PROPERTIES = {
    "island-notch-location": struct.pack("<I", 144),
    "ui-pip": struct.pack("<I", 1),
}
INHERITED_PRODUCT_PROPERTIES = {
    **wave80.wave73.wave72.PRODUCT_PROPERTIES,
    **wave80.wave73.PRODUCT_PROPERTIES,
}


def property_indices(node, name: str) -> list[int]:
    key = name.encode("ascii")
    return [i for i, (raw_name, _, _) in enumerate(node.props) if raw_name.split(b"\0", 1)[0] == key]


def verify_properties(node, path: str, expected, tools) -> None:
    for name, value in expected.items():
        indices = property_indices(node, name)
        if len(indices) != 1 or node.props[indices[0]] != tools["make_prop"](name, value):
            raise ValueError(f"ADT verification failed for {path}/{name}")


def verify_adt(data: bytes, tools, *, patched: bool):
    root = wave80.decode_adt(data, tools)
    chosen = wave80.child_at(root, "/chosen", tools)
    memory = property_indices(chosen, wave80.MEMORY_PROPERTY)
    if len(memory) != 1 or chosen.props[memory[0]][2] != wave80.MEMORY_VALUE:
        raise ValueError("Expected /chosen/darwinboot-memory-size=0x300000000")
    dram = tools["prop_dict"](chosen).get("dram-size", b"")
    if len(dram) != 8 or struct.unpack("<Q", dram)[0] < wave80.MEMORY_SIZE:
        raise ValueError("Expected /chosen/dram-size to describe at least 12 GiB")

    product = wave80.child_at(root, "/product", tools)
    if property_indices(product, "product-id"):
        raise ValueError("Unexpected ADT property /product/product-id")
    arm_io = wave80.child_at(root, "/arm-io", tools)
    if wave80.child_at(arm_io, "/arm-io/disp0", tools, required=False) is not None:
        raise ValueError("Unexpected ADT node /arm-io/disp0")
    if b"supports-apt\0" in data:
        raise ValueError("Unexpected ADT property supports-apt")

    verify_properties(product, "/product", INHERITED_PRODUCT_PROPERTIES, tools)
    camera = wave80.child_at(product, "/product/camera", tools)
    verify_properties(camera, "/product/camera", wave80.wave73.CAMERA_PROPERTIES, tools)
    if patched:
        verify_properties(product, "/product", WAVE81_PROPERTIES, tools)
    return root, product


def patch_adt_bytes(boot394_adt: bytes) -> bytes:
    tools = wave80.load_tools()
    root, product = verify_adt(boot394_adt, tools, patched=False)
    for name, value in WAVE81_PROPERTIES.items():
        indices = property_indices(product, name)
        if len(indices) > 1:
            raise ValueError(f"Duplicate ADT property /product/{name}")
        prop = tools["make_prop"](name, value)
        if indices:
            product.props[indices[0]] = prop
        else:
            product.props.append(prop)

    patched = wave80.encode_adt(root, tools)
    verify_adt(patched, tools, patched=True)
    return patched


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--in", dest="input", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    patched = patch_adt_bytes(args.input.read_bytes())
    with args.out.open("xb") as stream:
        stream.write(patched)


if __name__ == "__main__":
    main()
