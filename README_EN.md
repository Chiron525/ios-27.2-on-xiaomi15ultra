# ios-27.2-on-xiaomi15ultra

Native arm64e **iOS 27.2 (`24B119`, `iPhone19,7`)** board support repository for the **Xiaomi 15 Ultra (`xuanyuan`, Snapdragon 8 Elite / SM8750, Adreno 830)**, structured according to the official [UniXNU](https://github.com/UniXNU/UniXNU) device-repository specification.

> [简体中文 README](README.md) · [Build Environment & Toolchain Guide](docs/BUILD_ENVIRONMENT.md) · [Boot 394 Userland Addon & Clean-Install Guide](docs/BOOT394_USERLAND_ADDON_GUIDE.md) · [Gold Baseline Handoff (Boot 394 Wave 80)](docs/HANDOFF_BOOT394_BASELINE.md) · [Previous Baseline (Boot 388 Wave 78+79c)](docs/HANDOFF_BOOT388_BASELINE.md) · [Progress (Boot 380–386)](docs/PROGRESS_BOOT386.md) · [Known Issues & Roadmap](docs/KNOWN_ISSUES_AND_ROADMAP.md)

## Compliance Notice

Following [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md):
- **Zero proprietary binaries**: No Apple IPSWs, kernelcaches, DMGs, trust caches, Data seeds, ESP `.img` files, or Qualcomm/Xiaomi vendor firmware blobs are committed. Required local inputs are documented in [`proprietary-files.txt`](proprietary-files.txt).
- **Zero PII**: No IMEI, IMSI, ICCID, phone numbers, MAC addresses, Wi-Fi credentials, serial numbers, or personal GPS coordinates are stored anywhere in this repository.

## Hardware Status Summary (Clean-Install Verified, Boot 394 Wave 80 Gold Baseline)

| Subsystem | Status | Notes |
| --- | :---: | --- |
| XNU 12377 (`24B119`) + 12 GiB RAM + 8-core Oryon SMP | ✅ Working | **Wave 80 unlocked `12.000 GiB` physical RAM** (ESP-resident 16 GiB `DarwinBoot.efi` + 40-page 4K bootstrap tables + 12 GiB `!ARM_LARGE_MEMORY` KVA budget; `1,011 MiB` multi-app free RAM = 13.8×, `100.6s` clean boot); T8160 PAUTH_LR + EL0 CSSC; `FP_ARITH=0` |
| UFS 4.0 Storage + APFS (`DadaUfs`) | ✅ Working | Native SMMU UFS read-only root + persistent Data overlay, `lun5_phys_wr=0`, PR #403 swap-in I/O boost; **Wave 80 UFS cache expanded to `1,536 MiB` SystemOS + `384 MiB` OS (`afail=0`), cutting decompression time `-43.6%` (`116.9s -> 65.9s`)** |
| Adreno 830 GPU + Metal (`AdrenoMetal`/Turnip) | ✅ Working | Dual GPU binaries `CSSC=0`; **Wave 80 GPU VRAM pool expanded to `2,048 MiB` (`2.0 GiB`) with `fell_back=0` and `1,671 MiB` real peak VRAM**; shared system shader cache (`1,317` files / `9.43 MB`); Poster admission cap (`MOUNT_FAIL=0, slot_ref=0, BO_FAIL=0`) |
| Display (120Hz LTPO + Interruptible Animations + DRR) | ✅ Working | Monotonic 120Hz keepalive (`xyExtendAnimUntil` + lock-free `native_legacy_drr_wake`); **29-phase `anim_bench` avg `108.64–108.77 FPS` (`27/29 >=95 FPS`, `multi_exit_photos 101.90 FPS`, `exit_1 108.25 FPS`, `warm_open_2 120.28 FPS`); 4-phase mid-flight `wave80_interrupt_bench` avg `102.95 FPS` (`7.89 ms` max fence)**, `drr_panel_fail=0` |
| Touch (Synaptics S3910) & Physical Buttons | ✅ Working | Multi-touch + PMIC PON power/volume HID |
| Wi-Fi (WCN7880 / Peach) + AWDL | ✅ Working | 2.4/5 GHz STA + concurrent AWDL (21/21 snapshots) |
| Bluetooth (Ganges UART) | ✅ Working | Firmware boot, scan/discovery, AWDL coexistence |
| Cellular Baseband & Dual-SIM (DSDS) | ✅ Working | Dual physical SIMs, 4G/5G SA data, voice call (`lun5_phys_wr=0`) |
| Dual/Tri-Band GNSS (`QMI_LOC 0x00E0/0x00E7`) | ✅ Working | Live GPS L5 + BDS B2a + GAL E5a + QZSS L5 (`sig_mask=0x926d9`, indoors `sv_vis=74–80, sv_trk=52–56, sv_dual_freq=17–18`); CoreLocation `10.6–14.3m`, **Apple Maps live blue dot + Safari `navigator.geolocation` `12.868m` (delta `21.37m`, zero fake coords)** |
| Audio (ADSP + TAS25xx), Mic & Haptics | ✅ Working | Stereo speaker, earpiece, mic capture, haptic feedback |
| PMIC Flash LED Torch | ✅ Working | Control Center 25/50/75/off with thermal/current/watchdog protection |
| ADSP SSC Sensors (`SensorsBridge`) | ✅ Mostly Working | Gyro, accel, magnetometer (Compass), barometer, rotation; real ALS/proximity tuning ongoing |
| Native USB-C Gen2 (`XuanyuanUsbDwc3`) | ✅ Working | SuperSpeedPlus Gen2 (`operatingSSPlus=1`), Apple `usbmuxd`/`lockdownd`, `49/49` verified transfers |
| Video Decode (`QcomIris`) | ✅ Working | Hardware decode pipeline wired |
| Camera (`CAMSS`) | ⏳ Planned | Not yet ported for SM8750 |

## Build Environment & Toolchain

See [`docs/BUILD_ENVIRONMENT.md`](docs/BUILD_ENVIRONMENT.md) for the complete verified environment, tool versions, optional userland/UEFI toolchains, and troubleshooting guide:
- **Verified Host**: Ubuntu 24.04.5 LTS (`x86_64`, native Linux or WSL2; >= 16 GiB RAM and >= 40 GiB native `ext4` disk recommended; macOS with Xcode CLT + Homebrew LLVM/LLD is also supported).
- **Host Packages**: Python `3.12+`, Git `2.43+`, GNU Make `4.3`, CMake `3.28+`, Ninja `1.11+`, GNU `patch` `2.7.6`, `unifdef` `2.12`, `dtc` `1.7.0`, `mtools` `4.0.43`, host `clang`/`ld.lld` (`18.1.3`).
- **arm64e Cross-Toolchain**: Standard UniXNU `/opt/unixnu-linux` installed via upstream `scripts/linux/setup-toolchain.py` (providing `ld64-956.6`, `mig`, `iig`, `lzfse`, `xcrun`, and upstream **`clang-24`** `58c46bae2118` — no custom `llvm-ptrauth` fork required thanks to `patches/xnu-12377/native-ptrauth-null-portability.patch`, and Linux `make-root-policies.py` is fixed natively by `patches/unixnu-upstream/verifiedroot-linux-overlay.patch`) + **`llvm-objcopy >= 21`** (verified `21.1.8`; default non-LTO flow needs no `libLTO.so`).
- **Core Clean-Room ESP vs Full Boot 394 (12 GiB) ESP**: The minimal command builds the core 5-file ESP (`kernel.macho`, 12 GiB `kernel.macho.adt`, `scratch-data.img`, `unixnu.toml`, `checkpoint.txt`). To generate all 4 additional Boot 394 payloads cleanly from source + local inputs, use `scripts/build_uefi_wave80.sh` (`BOOTAA64.EFI` + 16 GiB `Drivers/DarwinBoot.efi`, required for >8 GiB RAM), `scripts/build_gpuaddon_24b119.py` (`NGPUADD2` `kernel.macho.gpuaddon`), `scripts/build_trustcache_24b119.py` (`kernel.macho.trustcache` from IPSW TrustCaches + addon Mach-O CDHashes, independent of `trusted-key.bin`), and `ATH12K_SRC`/`QBT_ARCHIVE` for full Wi-Fi/AWDL/BT.

## Clean-Room Reproducible Build (Zero Prior `esp.img` Required)

> **Why NO `esp.img` or `trusted-key.bin` is committed**:
> - Under official [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) (`Private blobs`), committing any `esp.img` is **strictly prohibited** because it contains Apple's prelinked `kernelcache`, `StaticTrustCache`, and `DeviceTree`.
> - Likewise, `trusted-key.bin` (395-byte `VROOTKEY` owner anchor) and `manifest.header.bin` are **device-private owner anchors** generated locally by each builder via upstream `scripts/make-root-policies.py`. Only public `scripts/policies/ios-27.2-24B119/{OS,SystemOS}/verification.json` metadata is committed.
> - **24B119 KEXT Prelink, Post-Prelink Finalization, Submodule Overlays & Archive Link Order**: `patches/unixnu-upstream/` includes `xnuprelink-24b119-overlay.patch` (`kits/XnuPrelink` `440589b0`) and `armcpu-sm8750-overlay.patch` (`drivers/ArmCpu` `5f370269`, full 6 `armcpu_spi_*_owned` APIs). `scripts/build_from_scratch_wave80_12g.sh` automatically exports `linux_env`/`version_env` and executes in acyclic order: XNU bootstrap → `libXuanyuanStorage.a` + `libQcomBaseband.a` + `libAdreno830.late.a` → non-LTO RELEASE `fileset-reference` (opt-in `FILESET_REF_LTO=1`) → `package/24b119-adapters/build-adapters.py` (weak Wi-Fi stubs when `Ath12kWifi` is omitted; merges `libAdreno830.late.a` into `libNativeLegacyDisplay.late.a`) → native XNU link → `scripts/prelink_wave80_24b119.py` (44 components, 0 missing, 4 Image4 stubs, **plus automatic Boot 394 finalization**: `scripts/mark.py` + `wake-settle-50ms.S` + panic/WDT caves, `com.apple.kernel` `cpusubtype=0xc0000002` sync, `AppleARMCPU IONameMatch cpu->xpu` patch to prevent post-green-bar hangs, and `DarwinBoot/Test/test-kernel-parser.py`) → `payload.img` → 12 GiB ADT patch, `checkpoint.txt`, and 128 MiB `esp.img`. Also includes open-source `package/ath12k-wifi/`, `package/qca-bluetooth/`, `userland/appsync/`, and pure-text `uefi/xuanyuanPkg/`.
> - **Peripheral Component Pins & Linking Rules**:
>   - `QcaBluetooth`: pinned to upstream commit `a47409377c4f150fa8a92e5c6199a1c9bb376e2b` (defines `struct qbt_audio_stats` and `qbt_stats.audio` in `include/qbt.h`).
>   - `Ath12kWifi`: `ATH12K_INCLUDE` and `ATH12K_ARCHIVE` must be paired (and `XY_ENABLE_AWDL=1` enables `XuanyuanWifiAwdl.cpp`); base commit `84e02e0` with non-exported symbols prefixed `_nwk` via `llvm-objcopy --redefine-syms` (keeping the 37 `_nw_*`/`_nw_control_*` ABI exports). Build `libAth12kWifi.a` with `-Oz` if full kernel linking hits `Native code would collide with collection data`.
> - **Verified UEFI, Android Base Firmware, Boot Architecture & Green-Bar Diagnostics**:
>   - All hardware runs (Boot 142–394) were verified on **Xiaomi 15 Ultra (`25019PNF3C`, 16 GB RAM) running HyperOS 3 / Android 16 (`OS3.0.8.0.WOACNXM`)**; **HyperOS 4 (`OS4.0.5.0.XOACNXM`) has not been tested**.
>   - Verified UEFI firmware: [`7Night-kqx/uefi-dada`](https://github.com/7Night-kqx/uefi-dada) (`d4381cc7`, `Mu_Basecore` `62e591a800` with SCM `ExitBootServices` cleanup; `xuanyuanPkg`: `SOC_TYPE=0` SM8750-AB, `PcdSystemMemoryBase=0x80000000`, `uefi_fd base=0xA7100000 size=0x300000`, `boot_image header_version=4`, `append_dtb=true`).
>   - Verified boot method: **persistent `boot_b` slot (1-shot `tries=1`, Android `boot_a` untouched) + dedicated 128 MiB UFS GPT FAT32 ESP partition** (`esp.img` written to UFS ESP; `fastboot boot` with an appended `UNXNFAT1` boot v4 ramdisk was NOT used).
>   - **DarwinEnter green bar → next frame**: normally takes **1–3 s** from the green handoff bar to XNU early framebuffer output (~100 s clean boot to SpringBoard). Always keep **`xds=2`** (not `xds=1`), **`dada-log=1`**, and **`cs_integrity_skip=1`** from `configs/unixnu.toml.example`. To verify XNU entry before display init, temporarily apply `scripts/patch-xnu-entry-probe.py --panic-screen` to `kernel.macho` (Stage 1 blue bar = XNU `start`, Stage 2 magenta bar = post-MMU, plus on-screen panic output).
> - **Open-Source Baseband Driver Stack**: Both kernel-side `package/qcom-baseband/` (BSD-2-Clause, preserving upstream `LICENSE` and `UPSTREAM.json`) and userland interpose sources `package/xuanyuan-baseband/` (`xuanyuan_baseband_wave77.c`, `xuanyuan_baseband_24B119_cxx.cpp`, and parameterized `build_baseband_wave77.py`) are included. Compiled outputs (`libQcomBaseband.a`, `libXuanyuanBaseband.dylib`) and locally patched IPSW daemons (`CommCenter`, `abm-helper`) are never committed.
> - **Full Adreno 830 GPU Init Archive Without `runtime.dtb`**: Open-source SM8750/Xuanyuan hardware register/IRQ/OPP metadata (`package/adreno830/gpu-inputs/xuanyuan-gpu-dt-metadata.json` and `XuanyuanGpuInputs.h`, zero proprietary bytes) plus clean-room `package/adreno830/build_adreno830_wave80.py` are now committed. Passing `GPU_FW_DIR=/path/to/gpu-fw` (containing only the 4 stock firmware files `gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`) builds the complete `libAdreno830.late.a` with zero dependency on a live Android `/sys/firmware/fdt` (`runtime.dtb`) capture.
> - **Complete ADT Contract (`/chosen/text-fixups`, Audio, WLAN & 8 GiB → 12 GiB Upgrade)**: `board.toml` and `dts/xuanyuan.dts` now natively provide `[payload] text_fixups` (`dyld_shared_cache_arm64e_x1.38,23eb99c,68008052,28008052`), full `24B119` `/product/audio` (`acoustic-id=8028`, 14 capability properties + `builtin-mics=4`), and `/arm-io/wlan` (`qcom,wcn7880`) + `/chosen/mac-address-wifi0` (locally administered placeholder `02:00:00:00:00:01`, zero real MAC PII, overridable via `WIFI_MAC_ADDR`). Initial `[payload.adt] owned_memory_size` stays at upstream UniXNU's 8 GiB framework cap (`0x200000000`) and is upgraded to Wave 80 12 GiB (`0x300000000`) by `scripts/patch_adt_wave80.py`.
> - Archived `scripts/build_boot388..394*` scripts are historical local incremental regression scripts (which verified prior local Boot 389–393 `esp.img` SHA-256 baselines). **For clean-room third-party builds with zero prior `esp.img` dependency, use `scripts/build_from_scratch_wave80_12g.sh`** (see [`scripts/README.md`](scripts/README.md)).

All 62 XNU 12377 patches (4 upstream-tracked + 58 local patches), the complete `profiles/os/ios-27.2-24B119/` OS profile, `soc/sm8750/`, self-contained Wave 80 `package/storage-ufs/` (`XuanyuanStorageStart.cpp`, `SourceRootBinding.cpp`, `DadaUfs.cpp`, `smmu-4k/ArmSmmu4K*.c`, `build-storage-archive.py`), `kits/AdrenoPM4/`, `package/adreno830/gpu-inputs/`, `scripts/relocate-*.py`, and the complete 24B119 → Wave 80 ADT patch chain are included:

```bash
git clone https://github.com/UniXNU/UniXNU
git -C UniXNU checkout 8542980d02b4d2cc5c32ee3542de1760b2562aac

UNIXNU_ROOT="$PWD/UniXNU" \
BOARD_REPO="$PWD/ios-27.2-on-xiaomi15ultra" \
OS_RAW_IMG=/path/to/OS.raw \
SYSTEMOS_RAW_IMG=/path/to/SystemOS.raw \
OUT_DIR="$PWD/out-xuanyuan-wave80-12g" \
bash ios-27.2-on-xiaomi15ultra/scripts/build_from_scratch_wave80_12g.sh
```

## Credits

Built on [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) and inspired by [UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng), [GIT-LINCC/nx789j-hakios-ios26](https://github.com/GIT-LINCC/nx789j-hakios-ios26), and [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale).
