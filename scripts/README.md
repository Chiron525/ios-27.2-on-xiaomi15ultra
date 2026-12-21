# Build Scripts Guide (`scripts/`)

本目录同时包含**从零干净构建（Clean-Room）**入口脚本与**历史本地增量回归**归档脚本，二者用途明确区分：

## 1. 第三方复现推荐入口（从零构建，零 `esp.img` 依赖）

- **`scripts/build_from_scratch_wave80_12g.sh`**：标准 UniXNU 从零构建脚本（Wave 80 / 12 GiB RAM / 2 GiB GPU VRAM / 1.5 GiB UFS 缓存 / 120Hz 软件打断动画）：
  - **零历史 `esp.img` 依赖**，不引用任何 Boot 389–393 镜像或作者本地 `/root/work` / `/mnt/d` 路径；
  - 自动合入 `patches/unixnu-upstream/unixnu-24b119-host-overlay.patch`、`profiles/os/ios-27.2-24B119/`、`soc/sm8750/`、`package/display/NativeLegacyDisplay.cpp`；
  - 自动校验或调用上游 `scripts/make-root-policies.py` 从用户本地提取的 `OS` / `SystemOS` 镜像生成设备私有 `trusted-key.bin` + `manifest.header.bin`；
  - 调用已自包含的 `package/storage-ufs/build-storage-archive.py` 编译 Wave 80 `libXuanyuanStorage.a`（所有源码如 `XuanyuanStorageStart.cpp`、`SourceRootBinding.cpp`、`DadaUfs.cpp`、`smmu-4k/ArmSmmu4K*.c`、`soc/sm8750/kits/Sm8750Platform/SmmuLease.c` 均在仓库内）；
  - 通过完整 ADT 补丁链（`patch_adt_wave80.py` → `patch_adt_wave73.py` → `patch_adt_wave72.py` → `patch_adt_bt_bb_unified.py` → `patch_adt_bt_unified.py` → `patch-adt-audio.py`）生成 12 GiB 设备树并直接用 `mformat`/`mcopy` 打包全新 128 MiB `esp.img`。

## 2. 辅助编译与校验工具（可独立调用）

- `package/storage-ufs/build-storage-archive.py`：完全自包含的 UFS 存储归档编译器（支持 `--tree` / `--core` / `--policy-dir` / `--out`）
- `package/adreno830/gpu-inputs/prepare-xuanyuan-gpu-inputs.py`（配合 `prepare-pagani-gpu-inputs-25b11097.py` 与 `android-inputs.json`）：从用户本地提取的小米 15 Ultra `runtime.dtb` 与 4 份高通 GPU 固件生成 `XuanyuanGpuInputs.h` 和 `XuanyuanGpuFirmware.S`
- `scripts/relocate-data-to-klddata.py` & `scripts/relocate-ath12k-data.py`：Mach-O `__DATA` → `__KLDDATA` 段重定位工具
- `scripts/patch_adt_wave80.py`（及依赖的 `patch_adt_wave73.py`、`patch_adt_wave72.py`、`patch_adt_bt_bb_unified.py`、`patch_adt_bt_unified.py`、`patch-adt-audio.py`）：完整 24B119 ADT 补丁链
- `scripts/build_darwinboot_wave80.py`：基于 `patches/wave80-darwinboot/` 编译 16 GiB `Drivers/DarwinBoot.efi`
- `scripts/verify_esp.py` & `scripts/verify_wave80_boot394.py`：ESP 静态完整性与启动参数校验器

## 3. 历史本地增量回归脚本（仅供审计参考）

- `build_boot386_wave79_coldperf.sh`、`build_boot388_wave79c_coldperf.sh`、`build_boot389_wave79c_gold.sh`、`build_boot390_wave80_ram_vram_anim.sh`、`build_boot392_xnu_12g_esp.sh`、`build_boot393_xnu_12g_esp.sh`、`build_boot394_xnu_12g_esp.sh`、`pack_boot391_darwinboot_esp.py`、`pack_boot394_wdt840_esp.py`、`pack_autotest_boot386..390.py`

> **说明**：上述 `build_boot388..394*` 是作者开发过程中用于“零回退增量对比”的本地回归脚本——它们会校验前序本地 `esp.img` 的 SHA-256 并从上一轮 ESP 中复用未变动的 payload 以加速单次编译。根据 UniXNU 官方 `CONTRIBUTING.md`（`Private blobs` 条款），**严禁向 Git 仓库提交任何 `esp.img` 或 `trusted-key.bin`**；第三方开发者复现时请使用 **`scripts/build_from_scratch_wave80_12g.sh`** 从零构建。
