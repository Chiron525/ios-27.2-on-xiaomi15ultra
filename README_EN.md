# ios-27.2-on-xiaomi15ultra

Native arm64e **iOS 27.2 (`24B119`, `iPhone19,7`)** board support repository for the **Xiaomi 15 Ultra (`xuanyuan`, Snapdragon 8 Elite / SM8750, Adreno 830)**, structured according to the official [UniXNU](https://github.com/UniXNU/UniXNU) device-repository specification.

> [简体中文 README](README.md) · [Gold Baseline Handoff (Boot 388 Wave 78+79c)](docs/HANDOFF_BOOT388_BASELINE.md) · [Progress (Boot 380–386)](docs/PROGRESS_BOOT386.md) · [Known Issues & Roadmap](docs/KNOWN_ISSUES_AND_ROADMAP.md)

## Compliance Notice

Following [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md):
- **Zero proprietary binaries**: No Apple IPSWs, kernelcaches, DMGs, trust caches, Data seeds, ESP `.img` files, or Qualcomm/Xiaomi vendor firmware blobs are committed. Required local inputs are documented in [`proprietary-files.txt`](proprietary-files.txt).
- **Zero PII**: No IMEI, IMSI, ICCID, phone numbers, MAC addresses, Wi-Fi credentials, serial numbers, or personal GPS coordinates are stored anywhere in this repository.

## Hardware Status Summary (Clean-Install Verified, Boot 380–389 Gold Baseline)

| Subsystem | Status | Notes |
| --- | :---: | --- |
| XNU 12377 (`24B119`) + 8-core Oryon SMP | ✅ Working | T8160 PAUTH_LR page rewrite + fast EL0 CSSC handler; `42/42` kernel `FP_ARITH=0` |
| UFS 4.0 Storage + APFS (`DadaUfs`) | ✅ Working | Native SMMU UFS read-only root + persistent Data overlay, `lun5_phys_wr=0`, upstream PR #403 swap-in I/O tier boost |
| Adreno 830 GPU + Metal (`AdrenoMetal`/Turnip) | ✅ Working | Dual GPU binaries `CSSC=0`; **Wave 79c iOS shared system shader cache live (`1,288` files / `9.07 MB` via read-only bindfs)**; Poster admission cap (`MOUNT_FAIL=0, slot_ref=0, BO_FAIL=0`); **100.40 FPS PvZ** |
| Display (120Hz LTPO + Backlight + DRR) | ✅ Working | 120Hz async scanout (**`108.42 / 116.15 / 110.84 FPS`** animation suite, cold App Library swipe `120.26 FPS` 0 hitches), hardware backlight, `drr_panel_fail=0` |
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

## Credits

Built on [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) and inspired by [UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng), [GIT-LINCC/nx789j-hakios-ios26](https://github.com/GIT-LINCC/nx789j-hakios-ios26), and [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale).
