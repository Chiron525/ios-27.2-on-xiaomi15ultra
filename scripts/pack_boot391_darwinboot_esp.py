#!/usr/bin/env python3
"""Package the Boot 391 DarwinBoot driver into a copy of the Boot 390 ESP in WSL."""

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


WORKSPACE = Path(__file__).resolve().parent
BOOT389 = WORKSPACE / "phase3-anim-boot389/esp.img"
BOOT390 = WORKSPACE / "work-boot390/release/phase3-anim-boot390/esp.img"
BOOT391 = WORKSPACE / "work-boot391/release/phase3-anim-boot391/esp.img"
ESP_SIZE = 134217728
BOOT389_SHA256 = "f0c708f4c2c99c5bf78c521f95b8aca4d5ca50a0bf06519ec0032184a969251c"
BOOT390_SHA256 = "b89aba30077c8c6ef2a10bdfcdb25eae764c0dc8e8b9a4f2a124a5bd407194df"


def sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verify_esp_reference(path: Path, expected_sha256: str) -> None:
    if path.stat().st_size != ESP_SIZE:
        raise ValueError(f"Expected a {ESP_SIZE}-byte ESP at {path}")
    digest = sha256(path)
    if digest != expected_sha256:
        raise ValueError(f"Unexpected ESP SHA-256 at {path}: {digest}")


def main() -> None:
    if BOOT391.exists() or BOOT391.is_symlink():
        raise FileExistsError(f"Boot 391 ESP already exists: {BOOT391}")
    if BOOT391.parent.resolve() != BOOT391.parent:
        raise ValueError(f"Expected a Boot 391 output directory inside the workspace: {BOOT391.parent}")
    verify_esp_reference(BOOT390, BOOT390_SHA256)
    BOOT391.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix=".pack-", dir=BOOT391.parent) as tmp:
        scratch = Path(tmp)
        subprocess.run(
            [sys.executable, "-B", WORKSPACE / "build_darwinboot_wave80.py", "--out-dir", scratch],
            check=True,
        )

        image = scratch / "esp.img"
        shutil.copyfile(BOOT390, image)
        verify_esp_reference(image, BOOT390_SHA256)
        driver_dir = "::/EFI/UniXNU/Drivers"
        subprocess.run(["mmd", "-i", image, driver_dir], check=True)
        subprocess.run(
            ["mcopy", "-i", image, scratch / "DarwinBoot.efi", f"{driver_dir}/DarwinBoot.efi"],
            check=True,
        )
        subprocess.run(
            ["mcopy", "-o", "-i", image, WORKSPACE / "wave80-boot391-src/unixnu.toml", "::/EFI/UniXNU/unixnu.toml"],
            check=True,
        )

        result = subprocess.run(
            [sys.executable, "-B", WORKSPACE / "work-boot391/verify_wave80_boot391.py", image],
            check=True,
            stdout=subprocess.PIPE,
            text=True,
        )
        digest = sha256(image)
        lines = result.stdout.splitlines()
        if "ESP_ASCII_ARGS 1022" not in lines or f"PASS ESP {digest}" not in lines:
            raise ValueError(f"Unexpected Boot 391 verifier output:\n{result.stdout}")
        print(result.stdout, end="")

        verify_esp_reference(BOOT389, BOOT389_SHA256)
        verify_esp_reference(BOOT390, BOOT390_SHA256)

        # Publish atomically without replacing a target created by another run.
        os.link(image, BOOT391)
        image.unlink()

    print(f"{ESP_SIZE} bytes")
    print(f"SHA-256 {digest}")
    print("BUILD_OK_boot391")


if __name__ == "__main__":
    main()
