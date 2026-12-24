#!/usr/bin/env python3
"""Apply Xiaomi 15 Ultra 24B119 / Wave 88 (Boot 444) patches onto UniXNU/AdrenoMetal (@bfb49d4e).

Applying this overlay is REQUIRED for iOS 27.2 (24B119 / iPhone19,7) `NativeAdrenoMetal.bundle`:
  - Updates QuartzCore 24B119 offsets (`0x1ee1a6314` EDR headroom & `0x1842b1074` `b +0x4c -> BGRA`
    instead of 24A446 addresses / 10-bit `b3a8`), preventing `XGPU USERS ngp=0/0/1` + `gpu 0/0`
    white-Apple hangs.
  - Installs XR10 shaders (`NativeXr10Shaders.h`, `NativeXr10Alpha.h`), rotation shader bridge
    (`NativeMetalRotation.rs`), metal2vulkan Wave 71/WC fallback patches (`bridge/patches/`),
    Wave 79c iOS shared system shader cache (`SharedShaderCache.h`, `CacheExport.h`), and
    Wave 87/88 M36-4 GLIR OpenGL->Metal Clip-Z Normalization (`m36RewriteGlVertexClipZ`, `'GLV4'`)
    + M35-2 CVOpenGLESTextureCache NV12 bridge (fixing Bilibili app & OpenGL ES video black frames).
"""
import argparse
from pathlib import Path
import shutil
import subprocess

REPO_ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = REPO_ROOT / "patches/adreno-metal"


def apply_git_patch(repo: Path, patch_file: Path) -> None:
    chk = subprocess.run(["git", "-C", str(repo), "apply", "--check", str(patch_file)], capture_output=True, text=True)
    if chk.returncode == 0:
        subprocess.run(["git", "-C", str(repo), "apply", str(patch_file)], check=True)
        print(f"APPLIED {patch_file.name}", flush=True)
        return
    rev = subprocess.run(["git", "-C", str(repo), "apply", "--reverse", "--check", str(patch_file)], capture_output=True, text=True)
    if rev.returncode == 0:
        print(f"SKIP    {patch_file.name} (already applied)", flush=True)
        return
    raise SystemExit(f"Failed to apply {patch_file.name} against {repo}:\n{chk.stderr}")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--adreno-metal-dir",
        type=Path,
        required=True,
        help="Path to UniXNU/AdrenoMetal checkout (pinned commit bfb49d4e7230e03898a51dea0d51c2ba79e69645)",
    )
    args = p.parse_args()
    am = args.adreno_metal_dir.resolve()
    if not (am / "NativeAdrenoMetalPlugin.mm").is_file():
        raise SystemExit(f"{am} does not look like UniXNU/AdrenoMetal")

    # Copy companion headers, Rust rotation bridge, shaders, and metal2vulkan bridge/patches/*
    for fname in ("NativeXr10Shaders.h", "NativeXr10Alpha.h"):
        shutil.copyfile(PATCH_DIR / fname, am / fname)
    (am / "bridge/patches").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(PATCH_DIR / "NativeMetalRotation.rs", am / "bridge/NativeMetalRotation.rs")
    if (PATCH_DIR / "bridge-patches").is_dir():
        for pf in sorted((PATCH_DIR / "bridge-patches").glob("*.patch")):
            shutil.copyfile(pf, am / "bridge/patches" / pf.name)
    if (PATCH_DIR / "shaders").is_dir():
        dst_shaders = am / "shaders"
        dst_shaders.mkdir(exist_ok=True)
        for f in sorted((PATCH_DIR / "shaders").rglob("*")):
            if f.is_file():
                rel = f.relative_to(PATCH_DIR / "shaders")
                (dst_shaders / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(f, dst_shaders / rel)

    apply_git_patch(am, PATCH_DIR / "adreno-metal-24b119-overlay.patch")

    print("\nPASS: 24B119 Wave 88 (Boot 444) AdrenoMetal overlay applied cleanly against bfb49d4e.")
    print("Next steps (in UniXNU root with iOS 27 cross-toolchain / macOS Xcode):")
    print("  1. python3 scripts/build-adreno-metal-bridge.py --target ios27")
    print("  2. python3 scripts/build-turnip-darwin.py --target ios27")
    print("  3. python3 scripts/build-adreno-metal-plugin.py --target ios27 --no-replay --bundle-only")
    print("  4. Verify CSSC=0 on BOTH NativeAdrenoMetal and libvulkan_freedreno.dylib, then pack:")
    print("     python3 scripts/build_gpuaddon_24b119.py --adreno-bundle <NativeAdrenoMetal.bundle> --publish --out kernel.macho.gpuaddon")
    print("     python3 scripts/build_trustcache_24b119.py --ipsw-trust <ipsw-trustcaches> --gpu-addon kernel.macho.gpuaddon --out kernel.macho.trustcache")


if __name__ == "__main__":
    main()
