#!/usr/bin/env python3
"""Build the Wave 80 DarwinBoot UEFI driver in a WSL scratch directory."""

import argparse
import hashlib
from pathlib import Path
import re
import shlex
import subprocess


WORKSPACE = Path(__file__).resolve().parent
UEFI = Path("/root/work/uefi-device")
FIRMWARE = Path("/root/work/xuanyuan-24A446")
OLD_DRIVER = (
    FIRMWARE / "out-firmware/xuanyuan/ipados-27.0.1-24A446/xuanyuan_ipados27"
    / "tree/drivers/DarwinBoot/DarwinBootPkg/Driver"
)
RECORDED_BUILD = UEFI / "Build/xuanyuanPkg/DEBUG_CLANGPDB/AARCH64/DarwinBootPkg/Driver/DarwinBoot"
RECORDED_OUTPUT = RECORDED_BUILD / "OUTPUT"
GENFW = UEFI / "Mu_Basecore/BaseTools/Source/C/bin/GenFw"
DEFAULT_SOURCE = WORKSPACE / "wave80-boot391-src/darwinboot"
UPGRADE_MARKER = "DARWINBOOT: loader v2 upgraded (16GiB window)".encode("utf-16le")


def verify_driver(data: bytes) -> None:
    if not data.startswith(b"MZ") or b"PE\x00\x00" not in data:
        raise ValueError("DarwinBoot.efi is missing the MZ or PE signature")
    if UPGRADE_MARKER not in data:
        raise ValueError("DarwinBoot.efi is missing the Boot 391 upgrade marker")


def read_build_settings() -> dict[str, str]:
    makefile = (RECORDED_BUILD / "GNUmakefile").read_text()
    # The last assignment wins, as in the generated makefile.
    return dict(re.findall(r"^([A-Z][A-Z0-9_]*)[ \t]*=[ \t]*(.*)$", makefile, re.MULTILINE))


def clang_command(src_dir: Path, settings: dict[str, str]) -> list[str]:
    includes = shlex.split((RECORDED_OUTPUT / "inc.lst").read_text())
    includes.remove(f"-I{OLD_DRIVER}")
    flags = shlex.split(settings["CC_FLAGS"].replace("$(BASE_NAME)", settings["BASE_NAME"]))
    return ["/usr/bin/clang", "-I", str(src_dir), *flags, *includes]


def build(src_dir: Path, out_dir: Path) -> None:
    src_dir = src_dir.resolve(strict=True)
    out_dir = out_dir.resolve()
    if any(out_dir.is_relative_to(path.resolve()) for path in (UEFI, FIRMWARE)):
        raise ValueError(f"Choose a scratch directory outside the reference trees: {out_dir}")

    settings = read_build_settings()
    compile_cmd = clang_command(src_dir, settings)
    link_flags = shlex.split(settings["DLINK_FLAGS"].replace("$(IMAGE_ENTRY_POINT)", "_ModuleEntryPoint"))

    obj = out_dir / "DarwinBoot.obj"
    archive = out_dir / "DarwinBoot.lib"
    dll = out_dir / "DarwinBoot.dll"
    efi = out_dir / "DarwinBoot.efi"
    lib_list = out_dir / "static_libs.lst"
    import_lib = out_dir / "DarwinBoot.import.lib"
    outputs = (obj, archive, dll, efi, lib_list, import_lib, out_dir / "DarwinBoot.pdb", out_dir / "DarwinBoot.map")
    for path in outputs:
        if path.exists() or path.is_symlink():
            raise FileExistsError(f"Build output already exists: {path}")

    libraries = (RECORDED_OUTPUT / "static_library_files.lst").read_text().splitlines()
    original_archive = str(RECORDED_OUTPUT / "DarwinBoot.lib")
    if libraries.count(original_archive) != 1:
        raise ValueError(f"Expected exactly one {original_archive} in the recorded linker inputs")
    libraries[libraries.index(original_archive)] = str(archive)

    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [*compile_cmd, "-c", "-o", obj, src_dir / "DarwinBoot.c"], cwd=out_dir, check=True
    )
    subprocess.run(
        [
            "/usr/bin/llvm-lib", f"/OUT:{archive}", obj,
            RECORDED_OUTPUT / "AutoGen.obj", RECORDED_OUTPUT / "Entry.obj",
        ],
        cwd=out_dir,
        check=True,
    )
    lib_list.write_text("".join(f'"{library}"\n' for library in libraries), encoding="utf-8")
    # Keep the linker's import library separate from its input archive.
    subprocess.run(
        ["/usr/bin/lld-link", f"/OUT:{dll}", *link_flags, f"/IMPLIB:{import_lib}", f"@{lib_list}"],
        cwd=out_dir,
        check=True,
    )
    subprocess.run(
        [GENFW, "-e", "UEFI_DRIVER", "-o", efi, dll, "--keepexceptiontable"],
        cwd=out_dir,
        check=True,
    )

    data = efi.read_bytes()
    verify_driver(data)
    print(f"{efi}: {len(data)} bytes")
    print(f"SHA-256 {hashlib.sha256(data).hexdigest()}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--src-dir", type=Path, default=DEFAULT_SOURCE)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    build(args.src_dir, args.out_dir)


if __name__ == "__main__":
    main()
