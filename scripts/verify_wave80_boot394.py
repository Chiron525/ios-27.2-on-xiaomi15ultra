#!/usr/bin/env python3
"""Verify the Boot 394 ESP against the Boot 393 ESP and Boot 292 ADT."""

import argparse
import hashlib
from pathlib import Path
import subprocess
import sys
import tomllib


WORKSPACE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(WORKSPACE))
sys.dont_write_bytecode = True

from build_darwinboot_wave80 import verify_driver
from pack_boot394_wdt840_esp import (
    BOOT393,
    BOOT393_SHA256,
    ESP_SIZE,
    KERNEL_PATH,
    TOML_SOURCE,
    UNIXNU,
    UPDATED_PAYLOADS,
    sha256,
    verify_esp_digest,
)
import patch_adt_wave80 as adt


DARWINBOOT_SHA256 = "e09223c2bafccb28fce89688f4d9164a611aff15c307f731114dd51aeeb994c5"
DRIVER_PATH = f"{UNIXNU}/Drivers/DarwinBoot.efi"
ADT_PATH = f"{KERNEL_PATH}.adt"
WATCHDOG_TICKS = 840 * 19_200_000
PRESERVED_FILES = (
    ADT_PATH,
    DRIVER_PATH,
    f"{UNIXNU}/Payloads/scratch-data.img",
    "::/EFI/Boot/BOOTAA64.EFI",
)


def esp_file(image: Path, path: str) -> bytes:
    return subprocess.check_output(["mtype", "-i", image, path])


def verify_adt(data: bytes) -> None:
    tools = adt.load_tools()
    baseline = esp_file(WORKSPACE / "phase3-anim-boot292/esp.img", ADT_PATH)
    if data != adt.set_darwinboot_memory_size(baseline, tools):
        raise ValueError("ESP ADT differs from Boot 292 beyond /chosen/darwinboot-memory-size")

    root = adt.decode_adt(data, tools)
    props = tools["prop_dict"]
    if props(adt.child_at(root, "/chosen", tools)).get(adt.MEMORY_PROPERTY) != adt.MEMORY_VALUE:
        raise ValueError("Expected /chosen/darwinboot-memory-size=0x300000000")
    if "product-id" in props(adt.child_at(root, "/product", tools)):
        raise ValueError("Unexpected ADT property /product/product-id")
    arm_io = adt.child_at(root, "/arm-io", tools)
    if adt.child_at(arm_io, "/arm-io/disp0", tools, required=False) is not None:
        raise ValueError("Unexpected ADT node /arm-io/disp0")
    if b"supports-apt\0" in data:
        raise ValueError("Unexpected ADT property supports-apt")


def verify(image: Path) -> None:
    if image.stat().st_size != ESP_SIZE:
        raise ValueError(f"Expected a {ESP_SIZE}-byte ESP")
    verify_esp_digest(BOOT393, BOOT393_SHA256)

    toml = esp_file(image, f"{UNIXNU}/unixnu.toml")
    if toml != TOML_SOURCE.read_bytes():
        raise ValueError("ESP unixnu.toml differs from the Boot 394 source")
    cfg = tomllib.loads(toml.decode("utf-8"))
    if cfg.get("driver") != [{"path": "Drivers/DarwinBoot.efi"}]:
        raise ValueError("Expected exactly one driver entry for Drivers/DarwinBoot.efi")
    args, = (entry["args"] for entry in cfg["entry"] if entry["id"] == cfg["boot"]["default"])
    args_bytes = args.encode("ascii")
    required = {"xpool=2048", "xy-ufs-cache=1536", "xy-return-sec=840"}
    if len(args_bytes) != 1022 or not required.issubset(args.split()):
        raise ValueError("Expected 1022 ASCII boot argument bytes with the Wave 80 settings and 840s watchdog")

    driver = esp_file(image, DRIVER_PATH)
    if hashlib.sha256(driver).hexdigest() != DARWINBOOT_SHA256:
        raise ValueError("DarwinBoot.efi differs from the verified driver")
    verify_driver(driver)
    verify_adt(esp_file(image, ADT_PATH))

    for path in PRESERVED_FILES:
        if esp_file(image, path) != esp_file(BOOT393, path):
            raise ValueError(f"ESP file differs from Boot 393: {path}")

    kernel = esp_file(image, KERNEL_PATH)
    if kernel == esp_file(BOOT393, KERNEL_PATH):
        raise ValueError("ESP kernel.macho is identical to Boot 393")
    if WATCHDOG_TICKS.to_bytes(8, "little") not in kernel:
        raise ValueError(f"ESP kernel.macho lacks the 840s watchdog constant ({WATCHDOG_TICKS} ticks)")

    for path in UPDATED_PAYLOADS:
        if esp_file(image, path) == esp_file(BOOT393, path):
            raise ValueError(f"Expected a rebuilt Boot 394 payload at {path}")

    print("ESP_ASCII_ARGS", len(args_bytes))
    print("PASS ESP", sha256(image))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("esp", type=Path)
    verify(parser.parse_args().esp)


if __name__ == "__main__":
    main()
