# ios-27.2-on-xiaomi15ultra

Native arm64e **iOS 27.2 (`24B119`, `iPhone19,7`)** board support repository for the **Xiaomi 15 Ultra (`xuanyuan`, Snapdragon 8 Elite / SM8750, Adreno 830)**, structured according to the official [UniXNU](https://github.com/UniXNU/UniXNU) device-repository specification.

> [简体中文 README](README.md) · [Gold Baseline Handoff (Boot 394 Wave 80)](docs/HANDOFF_BOOT394_BASELINE.md) · [Previous Baseline (Boot 388 Wave 78+79c)](docs/HANDOFF_BOOT388_BASELINE.md) · [Progress (Boot 380–386)](docs/PROGRESS_BOOT386.md) · [Known Issues & Roadmap](docs/KNOWN_ISSUES_AND_ROADMAP.md)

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

## Reproducible UniXNU Overlay & Build Setup

All 62 XNU 12377 patches (4 upstream-tracked + 58 local patches covering SMP, 8/16 GiB 4K bootstrap tables, 12 GiB KVA budget, T8160 PAUTH/CSSC/ISA compat, Phase 2/3 drivers, Wave 79 shared shader cache, and Wave 80), the complete `profiles/os/ios-27.2-24B119/` OS profile, `soc/sm8750/` SoC support package, `patches/unixnu-upstream/unixnu-24b119-host-overlay.patch`, and the full Boot 388/389/390–394 build scripts (`scripts/build_boot_wave74.py`, `scripts/build_boot388_wave79c_coldperf.sh`, `scripts/build_boot389_wave79c_gold.sh`, `scripts/build_boot394_xnu_12g_esp.sh`) are included in this repository:

```bash
git clone https://github.com/UniXNU/UniXNU
cd UniXNU
git checkout 8542980d02b4d2cc5c32ee3542de1760b2562aac
git apply ../ios-27.2-on-xiaomi15ultra/patches/unixnu-upstream/unixnu-24b119-host-overlay.patch
cp -r ../ios-27.2-on-xiaomi15ultra/profiles/os/ios-27.2-24B119 profiles/os/
cp -r ../ios-27.2-on-xiaomi15ultra/scripts/policies/ios-27.2-24B119 scripts/policies/
cp ../ios-27.2-on-xiaomi15ultra/scripts/data/ioaccelerator-base-abi-24B119.json scripts/data/
mkdir -p kits/XnuPrelink/fixtures
cp ../ios-27.2-on-xiaomi15ultra/kits/XnuPrelink/fixtures/fileset-24B119-symbols.json kits/XnuPrelink/fixtures/
./unixnu defconfig xuanyuan_ipados27_defconfig -D ../ios-27.2-on-xiaomi15ultra --local-module sm8750=../ios-27.2-on-xiaomi15ultra/soc/sm8750
./unixnu status --json -D ../ios-27.2-on-xiaomi15ultra --local-module sm8750=../ios-27.2-on-xiaomi15ultra/soc/sm8750
```

## Credits

Built on [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) and inspired by [UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng), [GIT-LINCC/nx789j-hakios-ios26](https://github.com/GIT-LINCC/nx789j-hakios-ios26), and [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale).
