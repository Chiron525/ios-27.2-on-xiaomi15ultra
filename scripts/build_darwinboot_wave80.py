#!/usr/bin/env python3
"""Clean-room, parameterized Wave 80 DarwinBoot UEFI driver builder (16 GiB RAM window)."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SOURCE = REPO_ROOT / "patches/wave80-darwinboot"
UPGRADE_MARKER = "DARWINBOOT: loader v2 upgraded (16GiB window)".encode("utf-16le")


def verify_driver(data: bytes) -> None:
    if not data.startswith(b"MZ") or b"PE\x00\x00" not in data:
        raise ValueError("DarwinBoot.efi is missing the MZ or PE signature")
    if UPGRADE_MARKER not in data:
        raise ValueError("DarwinBoot.efi is missing the Wave 80 16 GiB upgrade marker")


def read_build_settings(recorded_build: Path) -> dict[str, str]:
    makefile = (recorded_build / "GNUmakefile").read_text(encoding="utf-8")
    # The last assignment wins, as in the generated makefile.
    return dict(re.findall(r"^([A-Z][A-Z0-9_]*)[ \t]*=[ \t]*(.*)$", makefile, re.MULTILINE))


def clang_command(
    src_dir: Path,
    recorded_output: Path,
    settings: dict[str, str],
    clang_bin: str,
    old_driver: Path | None,
) -> list[str]:
    includes = shlex.split((recorded_output / "inc.lst").read_text(encoding="utf-8"))
    # Keep DarwinBootPkg/Driver in inc.lst AFTER `-I <src_dir>` so companion headers
    # (BootArgs.h, BootVideo.h, etc.) resolve while patches/wave80-darwinboot/WindowSize.h
    # takes precedence. Only strip an explicit --old-driver path if requested.
    if old_driver is not None:
        old_flag = f"-I{old_driver}"
        includes = [inc for inc in includes if inc != old_flag]
    flags = shlex.split(settings["CC_FLAGS"].replace("$(BASE_NAME)", settings["BASE_NAME"]))
    return [clang_bin, "-I", str(src_dir), *flags, *includes]


def build(
    src_dir: Path,
    out_dir: Path,
    uefi_dir: Path,
    recorded_build: Path | None = None,
    genfw: Path | None = None,
    old_driver: Path | None = None,
    clang_bin: str | None = None,
    llvm_lib_bin: str | None = None,
    lld_link_bin: str | None = None,
) -> None:
    src_dir = src_dir.resolve(strict=True)
    out_dir = out_dir.resolve()
    uefi_dir = uefi_dir.resolve(strict=True)

    if out_dir.is_relative_to(uefi_dir):
        raise ValueError(f"Choose an output directory outside the UEFI tree: {out_dir}")

    recorded_build = (
        recorded_build.resolve(strict=True)
        if recorded_build
        else (uefi_dir / "Build/xuanyuanPkg/DEBUG_CLANGPDB/AARCH64/DarwinBootPkg/Driver/DarwinBoot").resolve(strict=True)
    )
    recorded_output = recorded_build / "OUTPUT"
    genfw = (
        genfw.resolve(strict=True)
        if genfw
        else (uefi_dir / "Mu_Basecore/BaseTools/Source/C/bin/GenFw").resolve(strict=True)
    )

    clang_bin = clang_bin or shutil.which("clang") or "/usr/bin/clang"
    llvm_lib_bin = llvm_lib_bin or shutil.which("llvm-lib") or "/usr/bin/llvm-lib"
    lld_link_bin = lld_link_bin or shutil.which("lld-link") or "/usr/bin/lld-link"

    settings = read_build_settings(recorded_build)
    compile_cmd = clang_command(src_dir, recorded_output, settings, clang_bin, old_driver)
    link_flags = shlex.split(settings["DLINK_FLAGS"].replace("$(IMAGE_ENTRY_POINT)", "_ModuleEntryPoint"))

    obj = out_dir / "DarwinBoot.obj"
    archive = out_dir / "DarwinBoot.lib"
    dll = out_dir / "DarwinBoot.dll"
    efi = out_dir / "DarwinBoot.efi"
    lib_list = out_dir / "static_libs.lst"
    import_lib = out_dir / "DarwinBoot.import.lib"

    out_dir.mkdir(parents=True, exist_ok=True)
    for path in (obj, archive, dll, efi, lib_list, import_lib, out_dir / "DarwinBoot.pdb", out_dir / "DarwinBoot.map"):
        path.unlink(missing_ok=True)

    libraries = (recorded_output / "static_library_files.lst").read_text(encoding="utf-8").splitlines()
    original_archive = str(recorded_output / "DarwinBoot.lib")
    if libraries.count(original_archive) != 1:
        raise ValueError(f"Expected exactly one {original_archive} in the recorded linker inputs")
    libraries[libraries.index(original_archive)] = str(archive)

    subprocess.run(
        [*compile_cmd, "-c", "-o", str(obj), str(src_dir / "DarwinBoot.c")],
        cwd=out_dir,
        check=True,
    )
    subprocess.run(
        [
            llvm_lib_bin,
            f"/OUT:{archive}",
            str(obj),
            str(recorded_output / "AutoGen.obj"),
            str(recorded_output / "Entry.obj"),
        ],
        cwd=out_dir,
        check=True,
    )
    lib_list.write_text("".join(f'"{library}"\n' for library in libraries), encoding="utf-8")
    subprocess.run(
        [lld_link_bin, f"/OUT:{dll}", *link_flags, f"/IMPLIB:{import_lib}", f"@{lib_list}"],
        cwd=out_dir,
        check=True,
    )
    subprocess.run(
        [str(genfw), "-e", "UEFI_DRIVER", "-o", str(efi), str(dll), "--keepexceptiontable"],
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
    parser.add_argument(
        "--uefi-dir",
        type=Path,
        default=Path(os.environ["UEFI_DEVICE"]) if os.environ.get("UEFI_DEVICE") else None,
        help="Path to the Mu/EDK2 xuanyuan UEFI build tree (or set UEFI_DEVICE)",
    )
    parser.add_argument("--recorded-build", type=Path, default=None)
    parser.add_argument("--genfw", type=Path, default=None)
    parser.add_argument("--old-driver", type=Path, default=None)
    parser.add_argument("--clang", default=None)
    parser.add_argument("--llvm-lib", default=None)
    parser.add_argument("--lld-link", default=None)
    args = parser.parse_args()
    if args.uefi_dir is None:
        parser.error("Provide --uefi-dir /path/to/uefi-device or set UEFI_DEVICE")
    build(
        args.src_dir,
        args.out_dir,
        args.uefi_dir,
        recorded_build=args.recorded_build,
        genfw=args.genfw,
        old_driver=args.old_driver,
        clang_bin=args.clang,
        llvm_lib_bin=args.llvm_lib,
        lld_link_bin=args.lld_link,
    )


if __name__ == "__main__":
    main()
