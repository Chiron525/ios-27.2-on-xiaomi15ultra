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
DEFAULT_WIFI_MAC = bytes.fromhex("020000000001")
WLAN_REQUIRED_STRINGS = {
    "device_type": b"wlan\0",
    "compatible": b"qcom,wcn7880\0",
    "status": b"okay\0",
}


def resolve_wifi_mac(chosen_props: dict, wlan_props: dict) -> bytes:
    env_mac = os.environ.get("WIFI_MAC_ADDR", "").strip()
    if env_mac:
        cleaned = env_mac.replace(":", "").replace("-", "")
        if len(cleaned) != 12:
            raise ValueError(f"WIFI_MAC_ADDR must be 6 hex bytes, got {env_mac!r}")
        return bytes.fromhex(cleaned)
    for cand in (wlan_props.get("local-mac-address"), chosen_props.get("mac-address-wifi0")):
        if cand and len(cand) == 6:
            return cand
    return DEFAULT_WIFI_MAC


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
    chosen_props = prop_dict(chosen)
    if "text-fixups" not in chosen_props and child_index(chosen, "text-fixups", required=False) is None:
        raise ValueError("Missing /chosen/text-fixups")
    product = root.children[child_index(root, "product")]
    child_index(product, "audio")
    arm_io = root.children[child_index(root, "arm-io")]
    wlan = arm_io.children[child_index(arm_io, "wlan")]
    wlan_props = prop_dict(wlan)
    wifi_mac = resolve_wifi_mac(chosen_props, wlan_props)

    def ensure_prop(node, key: str, value: bytes) -> None:
        raw_key = key.encode("ascii")
        prop = tools["make_prop"](key, value)
        for idx, existing in enumerate(node.props):
            if existing[0].split(b"\0", 1)[0] == raw_key:
                node.props[idx] = prop
                return
        node.props.append(prop)

    for k, v in WLAN_REQUIRED_STRINGS.items():
        if k not in wlan_props:
            ensure_prop(wlan, k, v)
    if "local-mac-address" not in wlan_props or os.environ.get("WIFI_MAC_ADDR"):
        ensure_prop(wlan, "local-mac-address", wifi_mac)
    if "mac-address-wifi0" not in chosen_props or os.environ.get("WIFI_MAC_ADDR"):
        ensure_prop(chosen, "mac-address-wifi0", wifi_mac)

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
