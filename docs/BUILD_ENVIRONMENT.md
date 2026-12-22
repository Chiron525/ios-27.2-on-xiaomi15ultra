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

### 3.2 支持 arm64e 指针认证（PAC）的 Clang 24（无需私有分支）

iOS 27.2 (`24B119`) 为原生 `arm64e` 目标，要求编译器支持 `--target=arm64e-apple-ios27.2` 与 `-fptrauth-function-pointer-type-discrimination`：

- **标准上游 Clang 24 开箱即用**：直接使用 `scripts/linux/setup-toolchain.py` 安装的 **`/opt/unixnu-linux/llvm/bin/clang`**（上游 [`llvm/llvm-project`](https://github.com/llvm/llvm-project) 提交 `58c46bae21181fb4240cf964461bea738d96d50e`，`clang version 24.0.0git`）即可，**无需单独构建私有 `llvm-ptrauth` 分支**。
- **关于 XNU 12377 的 4 参数 `__ptrauth(..., "authenticates-null-values")`**：本仓库已在 [`patches/xnu-12377/native-ptrauth-null-portability.patch`](../patches/xnu-12377/native-ptrauth-null-portability.patch)（并写入 `patches/xnu-12377/series`）中为非 Apple Clang 自动降级第 4 个 `"authenticates-null-values"` 修饰串、完整保留 `ptrauth_key_process_independent_data` 密钥、地址与字符串多样性（经反汇编验证，与作者本地 `clang-24` 生成的 `cbz + autda` 语义完全一致）。
- **伴生 LLVM 工具**（放在 `UNIXNU_ARM64E_CLANG` 或 `/opt/unixnu-linux/llvm/bin` 同级目录或 `PATH` 中）：
  - `llvm-objcopy`（**必须 ≥ LLVM 21**，实测 `21.1.8`，用于 `build-storage-archive.py`、`build_baseband_wave77.py`、`build_ath12k_24B119.py` 的 Mach-O `--globalize-symbol` 与 `--redefine-syms`）
  - `llvm-ar`、`llvm-nm`、`llvm-objdump`（用于 `FP_ARITH=0` 反汇编静态门禁与符号审计）

> **关于步骤 `[3/8]` `make-root-policies.py` 在 Linux 上的运行**：
> 本仓库已在 [`patches/unixnu-upstream/verifiedroot-linux-overlay.patch`](../patches/unixnu-upstream/verifiedroot-linux-overlay.patch) 中修复上游 `kits/VerifiedRoot/tests/check.py`（Linux 下使用 `cc -shared -fPIC` 而非 macOS 专用 `xcrun clang -dynamiclib`），`scripts/build_from_scratch_wave80_12g.sh` 会在步骤 `[1/8]` 自动应用并通过 `--local-module kit:VerifiedRoot=...` 注入，无需手动 `empty-sdk` 绕过。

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

## 5. 核心从零构建 vs 完整 Boot 394（12 GiB）ESP 全量构建

请明确区分以下两档目标：
- **核心从零构建（Core Clean-Room Build）**：仅传 IPSW 提取物 + `scratch-data.img` + 4 个 GPU 固件，产出完整 `kernel.macho`（44 组件预链接 + `mark.py` + `AppleARMCPU cpu->xpu`）、12 GiB `kernel.macho.adt`、`unixnu.toml`、`checkpoint.txt`、`scratch-data.img`；不传 `ATH12K_SRC`/`QBT_ARCHIVE` 时 Wi-Fi/蓝牙使用弱桩。
- **完整 Boot 394（12 GiB + 全外设）ESP**：在上述核心 5 文件之外，还需补齐以下 4 个文件（均可由仓库脚本从开源源码与用户合法本地材料生成，零预编译依赖）：

### 5.1 生成 `BOOTAA64.EFI` 与 16 GiB `Drivers/DarwinBoot.efi`（解锁 12 GiB RAM 必需）

`BOOTAA64.EFI` 即 `7Night-kqx/uefi-dada` 编译产出的 `UniXNU.efi`，`Drivers/DarwinBoot.efi` 为基于同树与 `patches/wave80-darwinboot/` 编译的 16 GiB 窗口驱动。使用一键脚本：

```bash
UNIXNU_ROOT="$HOME/work/UniXNU" \
XUANYUAN_DTB="$HOME/work/vendor-fw/sm8750-xiaomi-xuanyuan.dtb" \
UEFI_DIR="$HOME/work/uefi-dada-xuanyuan" \
OUT_DIR="$HOME/work/out-uefi-wave80" \
bash "$HOME/work/ios-27.2-on-xiaomi15ultra/scripts/build_uefi_wave80.sh"
```

产物位于 `$HOME/work/out-uefi-wave80/{BOOTAA64.EFI,DarwinBoot.efi}`（直接通过 `BOOTAA64_EFI=... DARWINBOOT_EFI=...` 或 `UEFI_DEVICE=$HOME/work/uefi-dada-xuanyuan` 传入主构建脚本）。

### 5.2 生成 `kernel.macho.gpuaddon`（`NGPUADD2`）与 `kernel.macho.trustcache`

1. **打包 `kernel.macho.gpuaddon`（`NGPUADD2`）**：
   将用户态开源组件（`UniXNU/AdrenoMetal` + `libvulkan_freedreno.dylib`、`userland/{audio-hal,gnssd,sensors-bridge,torch-bridge,iris-vt,appsync}`、`package/xuanyuan-baseband`、`package/qca-bluetooth`、`unixnu-wpa_supplicant`）与合法提取的本机固件（Peach Wi-Fi、Ganges BT、`vpu35_4v.mbn`）及本地修补的 IPSW 守护进程按 `/private/var/ngpu/` 目录布局放入 staging 目录后执行：
   ```bash
   python3 "$HOME/work/ios-27.2-on-xiaomi15ultra/scripts/build_gpuaddon_24b119.py" \
       --stage-dir "$HOME/work/addon-stage" \
       --out "$HOME/work/out-wave80-12g/kernel.macho.gpuaddon"
   ```
   （也可在主脚本中直接设置 `GPU_ADDON_STAGE_DIR=$HOME/work/addon-stage` 自动打包；用 `--list <file>` 可查看任意 `NGPUADD2` 的全部文件与 Mach-O CDHash。）

2. **生成 `kernel.macho.trustcache`（与 `trusted-key.bin` 完全无关）**：
   `kernel.macho.trustcache` 为 DarwinBoot / AMFI 多模块 v2 CDHash 信任表，**与 `VerifiedRoot` 的设备私有 `trusted-key.bin` 没有任何密码学绑定关系**。将用户合法提取的 24B119 IPSW TrustCache IM4P（StaticTrustCache / Cryptex trustcache）与上述 `kernel.macho.gpuaddon` 传入纯 Python 构建器即可自动提取全部签名 Mach-O 的 20 字节 CDHash 并通过 `ValidTrustCaches()` 结构校验：
   ```bash
   python3 "$HOME/work/ios-27.2-on-xiaomi15ultra/scripts/build_trustcache_24b119.py" \
       --ipsw-trust "$HOME/work/ipsw/trustcaches/" \
       --gpu-addon "$HOME/work/out-wave80-12g/kernel.macho.gpuaddon" \
       --out "$HOME/work/out-wave80-12g/kernel.macho.trustcache"
   ```
   （也可在主脚本中直接设置 `IPSW_TRUSTCACHES="$HOME/work/ipsw/trustcaches"` 自动生成。）

### 5.3 一键从零构建标准命令与环境变量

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
UNIXNU_ARM64E_CLANG="/opt/unixnu-linux/llvm/bin/clang" \
bash "$HOME/work/ios-27.2-on-xiaomi15ultra/scripts/build_from_scratch_wave80_12g.sh"
```

补齐完整 Boot 394 / 12 GiB + 全外设 ESP 的可选环境变量：
- `BOOTAA64_EFI` + `DARWINBOOT_EFI`（或 `UEFI_DEVICE`）：打包 `BOOTAA64.EFI` 与 16 GiB `Drivers/DarwinBoot.efi`（解锁 >8 GiB 至 12 GiB RAM 必需）。
- `GPU_ADDON`（或 `GPU_ADDON_STAGE_DIR`）：打包 `kernel.macho.gpuaddon`。
- `TRUST_CACHE`（或 `IPSW_TRUSTCACHES`）：生成并打包 `kernel.macho.trustcache`。
- `ATH12K_SRC=/path/to/UniXNU/drivers/Ath12kWifi`（基线提交 `84e02e0`，默认 `ATH12K_OPT=-Oz`、可选 `XY_ENABLE_AWDL=1`）自动编译并链接 `libAth12kWifi.a`；或传入 `ATH12K_INCLUDE` + `ATH12K_ARCHIVE` 与 `QBT_INCLUDE` + `QBT_ARCHIVE`（`QcaBluetooth` `a4740937`）。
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
5. **早启 `IOService::_Dispatch` PAC failure**
   - 原因：宿主 `/opt/unixnu-linux/XcodeDefault.xctoolchain/usr/bin/iig` 未包含 `scripts/linux/iig-port-darwin-target.patch`（`iig-port@ea6d147`）。
   - 解决：`scripts/build_from_scratch_wave80_12g.sh` 现已在步骤 `[4/8]` 后自动检查 `IOService.iig.cpp` 是否含 `Let the compiler authenticate`，发现旧版 `iig` 立即报错拦截。
6. **进入用户态后停在白苹果且日志出现 `XGPU USERS ... ngp=0/0/1` + `gpu 0/0`**
   - 原因：使用了未合入 `patches/adreno-metal/` 的 24B119 补丁的旧 `NativeAdrenoMetal.bundle`。
   - 解决：按 [`docs/BOOT394_USERLAND_ADDON_GUIDE.md`](BOOT394_USERLAND_ADDON_GUIDE.md) 运行 `scripts/apply_adreno_metal_24b119.py` 编译 24B119 `NativeAdrenoMetal.bundle`（双二进制 `CSSC=0`）并重新生成 `kernel.macho.gpuaddon` + `kernel.macho.trustcache`。
