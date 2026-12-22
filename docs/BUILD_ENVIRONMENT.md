# 构建环境与工具链说明（Build Environment & Toolchain Guide）

本文档记录在 **Linux / WSL2（x86_64）** 宿主机上从零纯净构建 **小米 15 Ultra（`xuanyuan`）iOS 27.2 (`24B119`) Wave 80（12 GiB RAM）** 完整内核、驱动归档、ADT 与 `esp.img` 所实际验证通过的宿主机环境、编译器、链接器与辅助工具版本。

> 若在 **macOS（Apple Silicon / Intel）** 上构建，可直接使用 Xcode Command Line Tools + Homebrew LLVM/LLD + `mtools` + `dtc`；下文重点说明已在干净环境中实测跑通至 `esp.img` 的 Linux / WSL2 交叉构建配置。

---

## 1. 已验证的宿主机基础环境

| 项目 | 实测版本 / 建议配置 | 说明 |
| --- | --- | --- |
| 操作系统 | **Ubuntu 24.04.5 LTS** (`x86_64`) | 原生 Linux 或 Windows 11 **WSL2**（Linux 6.x 内核）均可 |
| 内存 | 建议 **≥ 16 GiB RAM**（推荐 32 GiB） | XNU 12377 + `RELEASE` `fileset-reference` 并行编译占用约 8–12 GiB |
| 磁盘 | **≥ 40 GiB** 可用空间（Linux 原生 `ext4` 分区） | 切勿将构建目录放在 `/mnt/c`（9P 性能极差）或易失的 `/tmp` tmpfs（WSL2 空闲重启会被清空） |
| 目标真机底层 | 小米 15 Ultra（`25019PNF3C`，16 GB RAM）+ HyperOS 3 / Android 16（`OS3.0.8.0.WOACNXM`） | 仅写入 `boot_b`（1-shot）与独立 128 MiB FAT32 UFS ESP 分区，不动 `boot_a` |

---

## 2. 必需的宿主机软件包（APT）

以下版本均在 Ubuntu 24.04.5 LTS 干净构建中实测通过：

| 工具 | 实测版本 | 用途 |
| --- | --- | --- |
| `python3` | **3.12.3** | UniXNU CLI、预链接（`XnuPrelink`）、适配层与各类构建/校验脚本 |
| `git` | **2.43.0** | 检出锁定版本 UniXNU（`8542980d`）与 20 个子模块、应用补丁 |
| `make` | **GNU Make 4.3** | XNU 12377 内核与 `fileset-reference` 构建 |
| `cmake` / `ninja` | **3.28.3** / **1.11.1** | 编译上游工具链依赖 |
| `patch` | **GNU patch 2.7.6** | 应用存储/基带/内核源码补丁 |
| `unifdef` | **2.12** | XNU `installhdrs` 头文件裁剪 |
| `device-tree-compiler` (`dtc`) | **1.7.0** | 编译 `dts/xuanyuan.dts` → `hardware.dtb` → ADT |
| `mtools` (`mformat`/`mmd`/`mcopy`/`mdir`) | **4.0.43** | 无 root / 无 loopback 挂载构建并检验 128 MiB FAT32 `esp.img` |
| 宿主 `clang` / `ld.lld` | **Ubuntu LLVM 18.1.3** | `DarwinBoot/Test/test-kernel-parser.py` 宿主解析库与 `mark.py` AArch64 cave 汇编 |
| **现代 `llvm-objcopy`（关键）** | **LLVM ≥ 21（实测 21.1.8）** | Mach-O `--globalize-symbol` 与 `--redefine-syms`（Ubuntu 24.04 默认 LLVM 18 的 `llvm-objcopy` 不支持 Mach-O `--globalize-symbol`） |

Ubuntu 24.04 安装基础依赖示例：

```bash
sudo apt-get update
sudo apt-get install -y \
    git python3 build-essential cmake ninja-build patch unifdef \
    device-tree-compiler mtools clang lld llvm \
    bison flex gawk m4 pkg-config libssl-dev uuid-dev libbsd-dev
```

---

## 3. 核心交叉编译工具链（`arm64e-apple-ios27.2`）

### 3.1 UniXNU Linux 基础工具链（`UNIXNU_TOOLCHAIN=/opt/unixnu-linux`）

先按上游 [UniXNU](https://github.com/UniXNU/UniXNU) 仓库中的脚本初始化 `/opt/unixnu-linux`：

```bash
git clone https://github.com/UniXNU/UniXNU
git -C UniXNU checkout 8542980d02b4d2cc5c32ee3542de1760b2562aac
sudo python3 UniXNU/scripts/linux/setup-toolchain.py /opt/unixnu-linux
```

该目录提供以下关键组件（实测版本）：
- `CommandLineTools/usr/bin/ld`：**`ld64-956.6`**（支持 `arm64e` Mach-O 静态内核链接）
- `CommandLineTools/usr/bin/{ar,as,nm,otool,ranlib,libtool,lipo,mig,xnu-host-cc}`
- `CommandLineTools/usr/libexec/migcom`
- `XcodeDefault.xctoolchain/usr/bin/iig`
- `bin/lzfse` 与 `/usr/bin/xcrun` 垫片

### 3.2 支持 arm64e 指针认证（PAC）的 Clang 24（`UNIXNU_ARM64E_CLANG`）

iOS 27.2 (`24B119`) 为原生 `arm64e` 目标，要求编译器完整支持 `--target=arm64e-apple-ios27.2` 与 `-fptrauth-function-pointer-type-discrimination`：

- **实测版本**：`clang version 24.0.0git`（上游 [`llvm/llvm-project`](https://github.com/llvm/llvm-project) 提交 `58c46bae21181fb4240cf964461bea738d96d50e`）
- **伴生 LLVM 工具**（放在 `UNIXNU_ARM64E_CLANG` 同级 `bin/` 目录或 `PATH` 中）：
  - `llvm-objcopy`（**必须 ≥ LLVM 21**，实测 `21.1.8`，用于 `build-storage-archive.py`、`build_baseband_wave77.py`、`build_ath12k_24B119.py` 的 Mach-O `--globalize-symbol` 与 `--redefine-syms`）
  - `llvm-ar`、`llvm-nm`、`llvm-objdump`（用于 `FP_ARITH=0` 反汇编静态门禁与符号审计）

> **关于 `fileset-reference` 与 `libLTO.so`（重要）**：
> - 默认构建脚本 [`scripts/build_from_scratch_wave80_12g.sh`](../scripts/build_from_scratch_wave80_12g.sh) 使用 **非 LTO `RELEASE` `fileset-reference`** + 纯开源 44 组件闭包符号表 [`scripts/data/fileset-24B119-closure-symbols.json`](../scripts/data/fileset-24B119-closure-symbols.json)（1,802 函数 + 201 数据），**不需要编译 LLVM 24 的 `libLTO.so`** 即可在 Linux 上稳定产出一键通过 `test-kernel-parser.py` 且与 Boot 394 对齐的 `kernel.macho` 和 `esp.img`。
> - 若需要启用完整 LTO 参考内核（`FILESET_REF_LTO=1`），需额外提供与 Clang 24 同版本编译的 `libLTO.so`（`XNU_REFERENCE_LIBLTO`）、启用 `--with-liblto` 的 `cctools` `ld`（`XNU_REFERENCE_LD`）以及配套 `llvm-nm`（`XNU_REFERENCE_NM`），否则系统 LLVM 18 的 `libLTO.so` 无法读取 Clang 24 bitcode（会报 `Unknown attribute kind`）。

---

## 4. 可选子系统构建工具链

仅在需要从源码额外重编以下可选模块时才需要准备：

| 可选模块 | 所需工具与实测版本 | 对应仓库脚本 / 目录 |
| --- | --- | --- |
| **用户态 iOS 守护进程与桥接库**（基带 `libXuanyuanBaseband.dylib` / `CommCenter`、`xuanyuan-gnssd`、`SensorsBridge`、`TorchBridge`、`XuanyuanAudio` HAL、`XuanyuanIrisVTPlugin`、`AppSync_24B119`） | `IOS_CLANG`（arm64e Clang）、`IOS_LD64`（`ld64-956.6` 含 **TAPI 1600.0.11**）、`IOS_SDK`（本地合法持有的 `iPhoneOS.sdk`）、`RCODESIGN`（`apple-codesign` **0.29.0**，用于 ad-hoc / 签名）、`apfs-fuse` 或 `ipsw`（从本地 IPSW 提取系统库） | `package/xuanyuan-baseband/build_baseband_wave77.py`、`userland/*` |
| **Wi-Fi (`Ath12kWifi`) 归档** | 与内核相同的 `UNIXNU_ARM64E_CLANG` + `llvm-objcopy >= 21` + `llvm-nm` + `llvm-ar` + 上游 `drivers/Ath12kWifi`（基线 `84e02e0`） | `package/ath12k-wifi/build_ath12k_24B119.py` |
| **蓝牙 (`QcaBluetooth`) 归档** | 同上 + 上游 `drivers/QcaBluetooth`（`a4740937`）+ 用户态工具链（如需重编 `bluetoothd`/`BlueTool` 补丁） | `package/qca-bluetooth/build_bt_24b119.py` |
| **UEFI 与 16 GiB `Drivers/DarwinBoot.efi`** | [`7Night-kqx/uefi-dada`](https://github.com/7Night-kqx/uefi-dada)（`d4381cc7`）+ `Mu_Basecore`（`62e591a800`）、`clang`、`lld-link`、`llvm-lib`、`nasm`、`iasl`（ACPICA **20230628**）、`GenFw` | `uefi/xuanyuanPkg/`、`patches/wave80-darwinboot/`、`scripts/build_darwinboot_wave80.py` |
| **真机刷写与调试** | Android `platform-tools`（`adb`、`fastboot`） | 仅刷写 `boot_b`（1-shot）与独立 UFS ESP 分区 |

---

## 5. 一键从零构建标准命令与环境变量

准备好本地提取的专有输入（见 [`proprietary-files.txt`](../proprietary-files.txt)）后，在 Linux / WSL2 的 `ext4` 工作目录中执行：

```bash
UNIXNU_ROOT="$HOME/work/UniXNU" \
BOARD_REPO="$HOME/work/ios-27.2-on-xiaomi15ultra" \
OUT_DIR="$HOME/work/out-wave80-12g" \
POLICY_DIR="$HOME/work/user-policies" \
OS_RAW_IMG="$HOME/work/ipsw/OS.raw" \
SYSTEMOS_RAW_IMG="$HOME/work/ipsw/SystemOS.raw" \
SCRATCH_DATA_IMG="$HOME/work/ipsw/scratch-data.img" \
KERNELCACHE_24B119="$HOME/work/ipsw/kernelcache.decompressed" \
GPU_FW_DIR="$HOME/work/vendor-fw/gpu-fw" \
UNIXNU_TOOLCHAIN="/opt/unixnu-linux" \
UNIXNU_ARM64E_CLANG="$HOME/work/llvm-ptrauth/bin/clang-24" \
bash "$HOME/work/ios-27.2-on-xiaomi15ultra/scripts/build_from_scratch_wave80_12g.sh"
```

常用可选环境变量：
- `DARWINBOOT_EFI=/path/to/DarwinBoot.efi` 或 `UEFI_DEVICE=/path/to/uefi-device`：打包 16 GiB `::/EFI/UniXNU/Drivers/DarwinBoot.efi`（解锁 >8 GiB 至 12 GiB RAM 必需）。
- `BOOTAA64_EFI=/path/to/BOOTAA64.EFI`、`TRUST_CACHE=/path/to/kernel.macho.trustcache`、`GPU_ADDON=/path/to/kernel.macho.gpuaddon`：并入 `esp.img`。
- `ATH12K_INCLUDE` + `ATH12K_ARCHIVE`（可选 `XY_ENABLE_AWDL=1`）与 `QBT_INCLUDE` + `QBT_ARCHIVE`：链接完整 Wi-Fi/AWDL 与蓝牙驱动（缺省时自动以弱桩编译纯 GPU/存储/基带/USB 内核）。
- `WDT_SECONDS=840`（默认 840 秒自动回归 Android；设为 `XY_PERMANENT=1` 关闭看门狗自动重启）。
- `WIFI_MAC_ADDR=020000000001`：自定义 `/chosen/mac-address-wifi0`（默认本地管理占位 MAC）。

---

## 6. 常见环境问题速查

1. **`llvm-objcopy: error: option is not supported for MachO`**
   - 原因：命中的是系统旧版 LLVM 18 的 `/usr/bin/llvm-objcopy`。
   - 解决：安装 LLVM 21+ 并将 `llvm-objcopy` 放在 `UNIXNU_ARM64E_CLANG` 同目录，或显式设置 `LLVM_OBJCOPY=/usr/bin/llvm-objcopy-21`。
2. **`error: unknown target triple 'unknown'`（在 `test-kernel-parser.py` 阶段）**
   - 原因：裸 `clang` 命中了仅支持 AArch64 的交叉 `clang-24`。
   - 解决：最新版 `scripts/prelink_wave80_24b119.py` 已在运行 `test-kernel-parser.py` 时自动将 `/usr/bin:/bin` 置于 `PATH` 前端，确保安装宿主 `clang`（如 Ubuntu `clang-18`）即可。
3. **WSL2 代理 / `prepare-xnu-source.py` 拉取 Apple 公开头文件超时**
   - 原因：WSL2 默认 NAT 模式下部分环境无法直连 `localhost` 代理。
   - 解决：启用 WSL2 `networkingMode=mirrored` 或在 WSL 中配置可连通外网的 `HTTP_PROXY`/`HTTPS_PROXY`，确保 `./unixnu fetch` 与 `prepare-xnu-source.py` 正常访问 GitHub 与 Apple 开源镜像。
4. **`Native code would collide with collection data`（全量链接 Wi-Fi + 蓝牙 + GPU 时）**
   - 原因：原生 `__TEXT_EXEC` 段超出集合保留区间。
   - 解决：使用 `package/ath12k-wifi/build_ath12k_24B119.py --opt -Oz` 缩减 `libAth12kWifi.a` 代码体积。
