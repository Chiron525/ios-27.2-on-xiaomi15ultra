# AGENTS.md — Xiaomi 15 Ultra (`xuanyuan`, SM8750) UniXNU Device Repository

This repository follows the official [UniXNU](https://github.com/UniXNU/UniXNU) device-repository specification for bringing up native arm64e **iOS 27.2 (`24B119`, `iPhone19,7`)** on the **Xiaomi 15 Ultra (`xuanyuan`, Snapdragon 8 Elite / SM8750, Adreno 830)**.

## Non-Negotiable Rules

1. **Zero Proprietary Blobs**: Never commit Apple IPSWs, kernelcaches, DMGs, trust caches, Data seeds, ESP images (`.img`), compiled objects (`.o`/`.a`/`.dylib`/`.macho`), or Qualcomm/Xiaomi vendor firmware binaries (`.mbn`/`.bin`/`.fw`/`.tlv`). Declare required inputs in `proprietary-files.txt` only.
2. **Zero PII & Zero Fake Telemetry**: Never commit IMEI, IMSI, ICCID, phone numbers, MAC addresses, Wi-Fi SSIDs/passwords, device serial numbers, Apple IDs, crash dumps, or exact personal GPS coordinates. Never forge or hardcode GNSS coordinates.
3. **Kernel & GPU Static Gates**:
   - All kernel/driver objects must maintain `FP_ARITH=0` (pure integer math; `-mgeneral-regs-only`).
   - Userspace GPU binaries (`NativeAdrenoMetal`, `libvulkan_freedreno.dylib`) must maintain `CSSC=0` (SM8750 Oryon has no FEAT_CSSC).
   - `unixnu.toml` kernel `args` must stay `<= 1023` pure ASCII bytes.
   - Never inject `/arm-io/disp0 supports-apt=1`.
   - Maintain `lun5_phys_wr=0` (zero unintended physical writes to modem/EFS LUN5).
4. **Safe Dual-Boot Discipline**:
   - Always test via 1-shot `boot_b` trial with automatic return to Android `boot_a` (`active=True, successful=True, tries=7`).
   - Always test with clean data (`--wipe-data`) for baseline acceptance.
   - Keep default audio muted and live SMS sending disabled in automated harnesses (`BOOT_ENABLE_LIVE_SMS_SEND=0`).

## Repository Layout

- `board.toml`, `feeds.toml`, `porting.toml`, `proprietary-files.txt` — UniXNU device-repository manifests.
- `configs/` — XNU kernel defconfig and `unixnu.toml.example`.
- `dts/` — Board device tree (`xuanyuan.dts`).
- `package/24b119-adapters/` — Board adapters (Modem/IPA/DSDS, Dual/Tri-Band GNSS QMI_LOC, USB-C DWC3 Gen2, Synaptics S3910 touch, Backlight/DRR, SmartBattery, PMIC PON, Button HID, A830 probe, BT/Wi-Fi bridges).
- `package/audio-adsp/` — ADSP AudioReach, TAS25xx speaker amps, microphone, haptics, PMIC Flash LED torch, ADSP SSC sensors.
- `package/adreno830/` — Adreno 830 GMU/HFI/SMMU/DCVS kernel driver & SM8750 Oryon CPUFreq governor.
- `package/storage-ufs/` — SM8750 UFS SMMU block storage (`DadaUfs`).
- `patches/` — Device XNU patches, iOS 27.2 (`24B119`) XNU patches, Wave 79 XNU patches, and Wave 79 `AdrenoMetal` shared shader cache patch.
- `userland/` — Open-source Objective-C bridges (`xuanyuan_gnssd`, `SensorsBridge`, `XuanyuanAudio` HAL).
- `scripts/` — Reproducible build and ESP verification scripts.
- `docs/` — Sanitized progress logs and known-issues roadmap.
