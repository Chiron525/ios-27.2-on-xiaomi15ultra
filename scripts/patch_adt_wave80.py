#!/usr/bin/env python3
"""Give Boot 390 a 12 GiB Darwin boot memory allocation."""

import argparse
import os
from pathlib import Path
import runpy
import stat
import struct

import patch_adt_wave73 as wave73


MEMORY_SIZE = 0x300000000
MEMORY_PROPERTY = "darwinboot-memory-size"
MEMORY_VALUE = struct.pack("<Q", MEMORY_SIZE)
ONE = struct.pack("<I", 1)
MACHINE_TIMEOUTS = (
    ("name", b"machine-timeouts\0"),
    ("interrupt-masked", struct.pack("<Q", 0xEE6B2800)),
    ("interrupt-masked-b", struct.pack("<Q", 0xEE6B2800)),
    ("sched-preemption", struct.pack("<Q", 0x37E11D600)),
    ("sched-preemption-b", struct.pack("<Q", 0x37E11D600)),
)


def load_tools():
    return runpy.run_path(str(wave73.unified.ADT_TOOLS))


def encode_adt(root, tools) -> bytes:
    result = bytearray()
    tools["serialize_node"](root, result)
    return bytes(result)


def decode_adt(data: bytes, tools):
    root, end = tools["parse_node"](data, 0)
    if end != len(data) or encode_adt(root, tools) != data:
        raise ValueError(f"ADT round trip failed at {end} of {len(data)} bytes")
    return root


def child_at(parent, path: str, tools, *, required: bool = True):
    name = path.rsplit("/", 1)[-1].encode("ascii") + b"\0"
    matches = [child for child in parent.children if tools["prop_dict"](child).get("name") == name]
    if len(matches) > 1 or (required and not matches):
        raise ValueError(f"Expected exactly one {path} node")
    return matches[0] if matches else None


def set_darwinboot_memory_size(data: bytes, tools) -> bytes:
    root = decode_adt(data, tools)
    chosen = child_at(root, "/chosen", tools)
    prop_name = MEMORY_PROPERTY.encode("ascii")
    offsets = [i for i, (name, _, _) in enumerate(chosen.props) if name.split(b"\0", 1)[0] == prop_name]
    if len(offsets) != 1:
        raise ValueError(f"Expected exactly one /chosen/{MEMORY_PROPERTY} property")
    index = offsets[0]
    name, raw_length, previous = chosen.props[index]
    if len(previous) != len(MEMORY_VALUE):
        raise ValueError(f"Expected an eight-byte /chosen/{MEMORY_PROPERTY} property")
    chosen.props[index] = (name, raw_length, MEMORY_VALUE)
    if child_at(root, "/machine-timeouts", tools, required=False) is None:
        mt_props = [tools["make_prop"](k, v) for k, v in MACHINE_TIMEOUTS]
        root.children.append(tools["AdtNode"](mt_props, []))
    return encode_adt(root, tools)


def patch_adt(original: bytes) -> bytes:
    baseline = wave73.patch_adt(original)
    tools = load_tools()
    patched = set_darwinboot_memory_size(baseline, tools)
    root = decode_adt(patched, tools)
    props = tools["prop_dict"]
    chosen = props(child_at(root, "/chosen", tools))
    dram = chosen.get("dram-size", b"")
    if len(dram) != 8 or struct.unpack("<Q", dram)[0] < MEMORY_SIZE:
        raise ValueError("Expected /chosen/dram-size to describe at least 12 GiB")
    if chosen.get(MEMORY_PROPERTY) != MEMORY_VALUE:
        raise ValueError(f"ADT verification failed for /chosen/{MEMORY_PROPERTY}")

    product = child_at(root, "/product", tools)
    product_props = props(product)
    if "product-id" in product_props:
        raise ValueError("Unexpected ADT property /product/product-id")
    for key in ("supports-lotx", "personal-hotspot", "gps-capable"):
        if product_props.get(key) != ONE:
            raise ValueError(f"ADT verification failed for /product/{key}")
    if props(child_at(product, "/product/camera", tools)).get("flash") != ONE:
        raise ValueError("ADT verification failed for /product/camera/flash")
    arm_io = child_at(root, "/arm-io", tools)
    if child_at(arm_io, "/arm-io/disp0", tools, required=False) is not None:
        raise ValueError("Unexpected ADT node /arm-io/disp0")
    return patched


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    stage = Path(os.environ.get("XY_WAVE80_STAGE", "/root/work/xuanyuan-24B119/stage-24B119-wave80"))
    parser.add_argument("adt", nargs="?", type=Path, default=stage / "kernel.macho.adt")
    target = parser.parse_args().adt
    target = target.parent.resolve(strict=True) / target.name
    if target.is_symlink():
        raise ValueError(f"ADT staging target is a symlink: {target}")

    backup = target.with_name(target.name + ".boot146.orig")
    original = backup.read_bytes()
    patched = patch_adt(original)
    if not target.exists() or target.read_bytes() != patched:
        wave73.unified.write_adt(target, patched, stat.S_IMODE(backup.stat().st_mode))
    if target.read_bytes() != patched:
        raise ValueError(f"ADT readback differs: {target}")
    print(
        "Verified /chosen/darwinboot-memory-size=0x300000000, /chosen/dram-size >= 12 GiB, "
        "/product/supports-lotx=1, /product/personal-hotspot=1, /product/gps-capable=1, "
        f"/product/camera/flash=1 and absence of /product/product-id and /arm-io/disp0 in {target} "
        f"({len(original)} -> {len(patched)} bytes)"
    )


if __name__ == "__main__":
    main()
