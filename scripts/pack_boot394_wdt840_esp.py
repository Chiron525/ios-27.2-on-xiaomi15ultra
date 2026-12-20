#!/usr/bin/env python3
"""Create the Boot 394 ESP from Boot 393 in WSL UniXNU-D."""

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


WORKSPACE = Path(__file__).resolve().parent
BOOT393 = WORKSPACE / "work-boot393/release/phase3-anim-boot393/esp.img"
BOOT393_SHA256 = "fdefb1fd0fed9fcd79c67cbaa0c1e88d30ab6303ddd578d1a4e738ab8d55a0aa"
OUT = WORKSPACE / "work-boot394/release/phase3-anim-boot394/esp.img"
TOML_SOURCE = WORKSPACE / "wave80-boot394-src/unixnu.toml"
ESP_SIZE = 134217728
UNIXNU = "::/EFI/UniXNU"
KERNEL_PATH = f"{UNIXNU}/Payloads/kernel.macho"
UPDATED_PAYLOADS = (f"{KERNEL_PATH}.gpuaddon", f"{KERNEL_PATH}.trustcache")


def sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verify_esp_digest(path: Path, expected: str) -> None:
    if path.stat().st_size != ESP_SIZE:
        raise ValueError(f"Expected a {ESP_SIZE}-byte ESP at {path}")
    digest = sha256(path)
    if digest != expected:
        raise ValueError(f"Unexpected ESP SHA-256 at {path}: {digest}")


def rebuild_autotest(payloads: Path) -> None:
    env = os.environ.copy()
    env.update(
        PYTHONDONTWRITEBYTECODE="1",
        XY_GAME_BENCH_PAYLOAD_DIR=str(payloads),
        XY_AUTOTEST_WDT_SECONDS="840",
        XY_ENABLE_BLUETOOTH="1",
        XY_ENABLE_BASEBAND="1",
        XY_ENABLE_AWDL="1",
        XY_ENABLE_IRIS="1",
        XY_ENABLE_GAME_BENCH="1",
        XY_ENABLE_SETTINGS_SWITCHES_TEST="1",
        XY_WAVE74B_TESTS="1",
        XY_ENABLE_SENSOR_BRIDGE="1",
        # Preserve the flags used to build the inherited Boot 390 autotest.
        CCC_OVERRIDE_OPTIONS="# +-DXY_WAVE74C_TESTS=1",
        XY_ENABLE_STALL_DIAG_READ_PORT="1",
    )
    subprocess.run(["python3", "-B", WORKSPACE / "pack_autotest_boot390.py"], env=env, check=True)


def main() -> None:
    if OUT.exists() or OUT.is_symlink():
        raise FileExistsError(f"Boot 394 ESP already exists: {OUT}")
    if OUT.parent.resolve() != OUT.parent:
        raise ValueError(f"Expected an isolated Boot 394 output directory at {OUT.parent}")
    verify_esp_digest(BOOT393, BOOT393_SHA256)
    OUT.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix=".pack-", dir=OUT.parent) as tmp:
        scratch = Path(tmp)
        payloads = scratch / "payloads"
        payloads.mkdir()
        replacements = [(TOML_SOURCE, f"{UNIXNU}/unixnu.toml")]
        for esp_path in UPDATED_PAYLOADS:
            local_path = payloads / esp_path.rsplit("/", 1)[1]
            with local_path.open("wb") as stream:
                subprocess.run(["mtype", "-i", BOOT393, esp_path], stdout=stream, check=True)
            replacements.append((local_path, esp_path))

        rebuild_autotest(payloads)
        image = scratch / "esp.img"
        shutil.copyfile(BOOT393, image)
        for local_path, esp_path in replacements:
            subprocess.run(["mcopy", "-o", "-i", image, local_path, esp_path], check=True)

        result = subprocess.run(
            ["python3", "-B", WORKSPACE / "work-boot394/verify_wave80_boot394.py", image],
            check=True,
            stdout=subprocess.PIPE,
            text=True,
        )
        digest = sha256(image)
        if not {"ESP_ASCII_ARGS 1022", f"PASS ESP {digest}"}.issubset(result.stdout.splitlines()):
            raise ValueError(f"Unexpected Boot 394 verifier output:\n{result.stdout}")
        print(result.stdout, end="")

        # A hard link publishes the verified image atomically and refuses an existing target.
        os.link(image, OUT)
        verify_esp_digest(OUT, digest)
        verify_esp_digest(BOOT393, BOOT393_SHA256)

    print(f"{ESP_SIZE} bytes")
    print(f"SHA-256 {digest}")
    print("BUILD_OK_boot394")


if __name__ == "__main__":
    main()
