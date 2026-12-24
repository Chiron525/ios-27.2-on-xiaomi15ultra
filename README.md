# ios-27.2-on-xiaomi15ultra

在 **Xiaomi 15 Ultra（代号 `xuanyuan`，Snapdragon 8 Elite / SM8750，Adreno 830）** 上基于 [UniXNU](https://github.com/UniXNU/UniXNU) 架构原生引导并运行 **arm64e iOS 27.2（`24B119` / `iPhone19,7`）** 的开源设备支持仓库。

> [English README](README_EN.md) · [构建环境与工具链说明](docs/BUILD_ENVIRONMENT.md) · [用户态 Addon 与 Clean-Install 指南](docs/BOOT394_USERLAND_ADDON_GUIDE.md) · [**最新金牌基线交接文档 (Boot 444 Wave 87+88b)**](docs/HANDOFF_BOOT444_BASELINE.md) · [前序基线 (Boot 394 Wave 80)](docs/HANDOFF_BOOT394_BASELINE.md) · [前序基线 (Boot 388 Wave 78+79c)](docs/HANDOFF_BOOT388_BASELINE.md) · [已知问题与路线图](docs/KNOWN_ISSUES_AND_ROADMAP.md)

---

## 版权与合规声明（遵循 UniXNU 开源规范）

本仓库严格遵循 [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) 与官方设备仓库规范：
- **不包含任何专有二进制文件**：不含 Apple IPSW、kernelcache、DMG、SystemOS、TrustCache、Data 种子镜像、ESP 镜像（`.img`），也不含任何高通 / 小米专有固件（`.mbn` / `.bin` / `.fw` / `.tlv`）；所有运行所需专有输入均在 [`proprietary-files.txt`](proprietary-files.txt) 中声明，由用户在本地自行提取并放置于被 `.gitignore` 忽略的 `.cache/firmware/` 目录中。
- **不包含任何个人隐私数据**：不含 IMEI、IMSI、ICCID、手机号、MAC 地址、Wi-Fi 密码、设备序列号、个人位置坐标或原始崩溃日志。
- 本仓库代码以 **MIT License** 开源（部分适配文件保留原始上游 SPDX 许可声明）。

---

## 硬件与子系统实测状态总览

以下状态均基于小米 15 Ultra 真机 **1-shot `boot_b` 清洁安装（`--wipe-data`）** 实测验证（最新金牌基线 **Boot 444 / Wave 87 + Wave 88b**：**56/56 全绿零回退**，包含 **Wave 87 Safari/B 站客户端 M36-4 GLIR Clip-Z 视频+音频全链路修复**、**Wave 88b Boot Turbo + UFS 原始 Deflate + 提前 52s 触摸初始化（清盘锁屏 `89.59s` / 热启 `74.47s`）**、**Wave 86/87 类 Android 调度器 `xuanyuan-schedd`**、**Wave 81 灵动岛/PiP ADT** 以及完整继承的 **Wave 80 12 GiB RAM / 2 GiB VRAM / 120Hz 打断动画**）：

| 子系统 | 硬件 / 协议 | 状态 | 实测关键指标与说明 |
| --- | --- | :---: | --- |
| **内核、内存与 ISA 兼容** | SM8750 Oryon + XNU 12377 (`24B119`) | ✅ 已打通 | 8 核 SMP、**12.000 GiB 物理内存**（16 GiB `DarwinBoot.efi` + 40 页引导页表 + 12 GiB KVA）；**Wave 82–86 补齐 19 项 XNU 补丁**（CSSC 零溢出/快速路径、commpage/SSBS/NECP/panic 防护、ktrace/TG 隔离、Android 调度兼容）；全量 `FP_ARITH=0`（370/370） |
| **存储（UFS + APFS）** | SM8750 UFS 4.0 + SMMU (`DadaUfs`) | ✅ 已打通 | 原生 UFS 只读系统卷 + Data 覆盖层、`lun5_phys_wr=0`、PR #403 Swap-in I/O 提权；**Wave 88b 切换原始 deflate（`inflateInit2(-15)` 跳过冗余 Adler-32）并将 OS 缓存扩至 `512 MiB`（+`1,536 MiB` SystemOS），开机解压耗时再降 `-33.0%`（`38.8s → 26.0s`）** |
| **GPU 与 Metal / GLES** | Adreno 830 (`Adreno830` + `AdrenoMetal` / Turnip) | ✅ 已打通 | 双 GPU 二进制 `CSSC=0 unk=0`、`2,048 MiB` 显存池 + 共享系统着色器缓存；**Wave 87 M36-4 GLIR OpenGL→Metal Clip-Z 归一化 + M35-2 CVGLES NV12 彻底修复 B 站客户端黑屏**（Safari B 站 `116.62 FPS` / 视频变动 `21.70%`；B 站客户端首启一次过 / 视频变动 `84.96%`；PvZ `83.76 FPS`） |
| **显示、灵动岛与 120Hz** | MIPI DSI LTPO + 背光 + DRR | ✅ 已打通 | 120Hz 异步单调保活 + **Wave 81 灵动岛/PiP ADT（`island-notch-location=144`, `ui-pip=1`）+ AutoRefresh 保护 + Wave 86 调度唤醒**；壁纸 `100.87 FPS`、冷启设置 `120.2 FPS`、快滑 `117.3–120.3 FPS`、息屏唤醒压测零失败 |
| **触摸与实体按键** | Synaptics S3910 SPI/GPI + PMIC PON | ✅ 已打通 | 多点触控、电源/音量键 HID 事件；**Wave 88b 将触摸/电池/背光初始化由 `t≈94s` 提前至 `t≈42s`（提前 52 秒）**，快速清盘开机后立即可一次上滑解锁 |
| **Wi-Fi 与 AWDL** | Qualcomm WCN7880 / Peach (`Ath12kWifi`) | ✅ 已打通 | 2.4G / 5GHz STA、Safari 联网、AWDL/隔空投送并发 21/21 快照稳定 |
| **蓝牙** | Qualcomm Ganges UART (`QcaBluetooth`) | ✅ 已打通 | 蓝牙固件加载、扫描与发现正常（与 AWDL 共存） |
| **蜂窝基带与双卡（DSDS）** | SM8750 MPSS + IPA (`QcomBaseband`) | ✅ 已打通 | 双实体 SIM 卡管理、4G/5G SA 数据通路、语音通话（`lun5_phys_wr=0`） |
| **双频 / 三频 GNSS 定位** | MPSS `QMI_LOC` (`0x00E0`/`0x00E7` + TLV `0x11`/`0x12`/`0x13`) + `xuanyuan-gnssd` | ✅ 已打通 | **真机激活 GPS L5 + 北斗 B2a + 伽利略 E5a + QZSS L5**（`sig_mask=0x926d9`，室内 **`sv_vis=74–80, sv_trk=52–56, sv_dual_freq=17–18`**）；`CoreLocation` 室内精度 `10.6–14.3m`，**Apple 地图实机蓝点渲染 + Safari `navigator.geolocation` 实时定位（`12.868m`，偏差 `21.37m`，零伪造坐标）**双重通过 |
| **音频、麦克风与振动** | ADSP AudioReach + TAS25xx 功放 + 线性马达 | ✅ 已打通 | 双扬声器外放、听筒、麦克风录音、Taptic Engine 触感反馈与安全看门狗 |
| **手电筒（Torch）** | SPMI PMIC Flash LED | ✅ 已打通 | 接入 iOS 27.2 控制中心 25/50/75/关四档亮度，带安全电流/温控/超时保护 |
| **传感器** | ADSP SSC + `SensorsBridge` | ✅ 基本打通 | 陀螺仪、加速度计、磁力计（指南针）、气压计、屏幕旋转；真实 ALS 自动亮度与贴耳熄屏持续优化中 |
| **原生 USB-C（Gen2）** | SM8750 DWC3 (`XuanyuanUsbDwc3`) | ✅ 已打通 | SuperSpeedPlus Gen2（`operatingSSPlus=1, speedEnum=2`）、Apple `usbmuxd`/`lockdownd` 原生识别与 `49/49` 数据校验 |
| **硬件视频解码** | SM8750 Iris VPU (`QcomIris`) | ✅ 已打通 | H.264/HEVC/P010、AVPlayer、CoreImage 与 B 站双端硬解（Safari `151` 帧 + App `319` 帧 + 实机扬声器音频）全绿 |
| **CPU 调频与动态调度** | Oryon SCMI (`XuanyuanCpuFreq`) + `xuanyuan-schedd` | ✅ 已打通 | **Wave 88b Boot Turbo（`d0 3532 MHz / d1 4320 MHz`，`<78°C` 保护，清盘锁屏 `89.59s` / 热启 `74.47s`）** + **Wave 86/87 类 Android 调度器 `xuanyuan-schedd`/`xy-schedctl`**（365 次动态提示命中） |
| **摄像头（CAMSS）** | Qualcomm Titan CAMSS | ⏳ 待适配 | 尚未接入（上游 `QcomCamera` 仅支持 SM8550） |

---

## 仓库目录结构（UniXNU 设备仓库布局）

```text
ios-27.2-on-xiaomi15ultra/
├── board.toml                       # UniXNU schema_version=2 板级配置 (xuanyuan / SM8750 / ios-27.2-24B119)
├── feeds.toml                       # 上游 UniXNU 与组件源定义
├── porting.toml                     # 官方格式硬件移植与验收记录
├── proprietary-files.txt            # 本地所需专有固件与 IPSW 清单（严禁入库）
├── local.toml.example               # 本机覆盖配置示例
├── configs/
│   ├── xuanyuan_ipados27_defconfig  # XNU 内核配置
│   └── unixnu.toml.example          # 启动参数模板（1022/1023 纯 ASCII，含 xpool=2048、xy-ufs-cache=1536、DarwinBoot.efi）
├── profiles/
│   └── os/ios-27.2-24B119/          # iOS 27.2 (24B119) 完整专用系统配置（profile.toml、ipados.config、original-classes.json、完整 62 项 XNU 补丁系列）
├── soc/
│   └── sm8750/                      # SM8750 通用 SoC 支持包（soc.toml、sm8750.config、sm8750.dtsi、Sm8750Platform、sm8750-smp.patch）
├── kits/
│   ├── AdrenoPM4/                   # Adreno PM4 开源命令流/着色器构造工具包
│   └── XnuPrelink/fixtures/         # 24B119 Fileset 符号映射元数据（fileset-24B119-symbols.json）
├── dts/
│   └── xuanyuan.dts                 # 小米 15 Ultra SM8750 设备树
├── package/                         # 自包含开源驱动源码包
│   ├── 24b119-adapters/             # 24B119 XNU 内核适配层（显示/背光/触控/按键/基带/存储/USB-C/GPU 探针）
│   ├── adreno830/                   # Adreno 830 GPU（2 GiB VRAM、A830Dcvs、XuanyuanCpuFreq、无 runtime.dtb 的 gpu-inputs、build_adreno830_wave80.py）
│   ├── ath12k-wifi/                 # WCN7880 Peach / 24B119 Wi-Fi 补丁与无硬编码构建脚本（build_ath12k_24B119.py）
│   ├── audio-adsp/                  # ADSP 音频、TAS25xx 功放、麦克风、马达、手电筒、SSC 传感器
│   ├── display/                     # Wave 80 120Hz 软件打断动画显示驱动（NativeLegacyDisplay.cpp + NativeGpuTrace.h）
│   ├── qca-bluetooth/               # QcaBluetooth 24B119 参数化构建脚本（build_bt_24b119.py）
│   ├── qcom-baseband/               # 开源 QcomBaseband 内核驱动与 IPA v5.5 桥接源码（BSD-2-Clause，上游 Trogdor-ipadOS）
│   ├── storage-ufs/                 # 自包含 Wave 80 UFS 存储归档源码（DadaUfs/XuanyuanStorageStart/smmu-4k）与 build-storage-archive.py
│   └── xuanyuan-baseband/           # 开源基带用户态桥接源码与无硬编码构建脚本（build_baseband_wave77.py）
├── uefi/                            # 纯文本 Mu/EDK2 xuanyuanPkg 板级配置与驱动源码（不含二进制 .aml/.dtb）
├── patches/
│   ├── unixnu-upstream/             # 基于 UniXNU 8542980d 的宿主机脚本与预链接叠加补丁（unixnu-24b119-host-overlay.patch）
│   ├── xnu-12377/                   # 设备级 XNU 补丁（series）
│   ├── os-ios-27.2-24B119/          # iOS 27.2 (24B119) 全量自包含 XNU 补丁集（32 个 xuanyuan/24B119 基础补丁 + Phase 2/3 + Wave 79 + Wave 80，无悬空依赖）
│   ├── wave79-xnu/                  # Wave 79 XNU 补丁（iOS 共享着色器缓存只读挂载 + 上游 PR #403 Swap-in I/O 提权）
│   ├── wave80-xnu/                  # Wave 80 XNU 补丁（40 页 4K 引导页表支持 16 GiB + 12 GiB KVA 预算重分配）
│   ├── wave80-darwinboot/           # Wave 80 ESP 驻留 16 GiB DarwinBoot.efi 源码（WindowSize.h + DarwinBoot.c）
│   └── adreno-metal/                # AdrenoMetal 24B119 叠加补丁（XR10/旋转着色器、WC 回退、Wave 79c iOS 共享系统着色器缓存）
├── userland/
│   ├── appsync/                     # AppSync_24B119.m（24B119 installd 签名绕过开源源码）
│   ├── gnssd/                       # xuanyuan-gnssd（Wave 78/79c/83b 双/三频 QMI_LOC -> CoreLocation 守护进程）
│   ├── schedd/                      # Wave 86/87 类 Android 调度守护进程（xuanyuan_schedd.m、xy_schedctl.m、策略 JSON 与构建脚本）
│   ├── sensors-bridge/              # SensorsBridge（ADSP SSC -> CoreMotion/指南针/气压计）
│   ├── torch-bridge/                # TorchBridge（控制中心手电筒桥接）
│   ├── iris-vt/                     # XuanyuanIrisVTPlugin（VideoToolbox 硬件解码插件）
│   └── audio-hal/                   # XuanyuanAudio CoreAudio HAL 源码
├── scripts/
│   ├── README.md                    # 从零构建脚本 vs 历史增量回归脚本区分指南
│   ├── build_from_scratch_wave80_12g.sh # 推荐：零历史 esp.img 依赖的 Wave 80 (12 GiB) 从零构建与 ESP 打包入口
│   ├── data/                        # 24B119 IOAccelerator ABI 描述（ioaccelerator-base-abi-24B119.json）与 44 组件闭包符号映射表（fileset-24B119-closure-symbols.json）
│   ├── policies/ios-27.2-24B119/    # 24B119 prelink 回归策略与 OS/SystemOS verification.json 元数据（不含私有 trusted-key.bin）
│   ├── relocate-*.py / patch_adt_*.py # Mach-O __KLDDATA 重定位工具与完整 24B119->Wave 80 ADT 补丁链
│   └── build_boot386..394*          # 归档的本地增量回归构建脚本（仅供审计参考）
└── docs/
    ├── BOOT394_USERLAND_ADDON_GUIDE.md # 24B119 NativeAdrenoMetal 白苹果排障、119 文件 Addon 清单与 --wipe-data 指南
    ├── BUILD_ENVIRONMENT.md         # 构建宿主机环境、交叉工具链版本、可选工具与常见问题说明
    ├── HANDOFF_BOOT444_BASELINE.md  # 最新：Boot 444 Wave 87+88b（双端 B 站影音根治 + 开机提速 + 56/56 全绿）金牌基线交接文档
    ├── HANDOFF_BOOT394_BASELINE.md  # 前序：Boot 394 Wave 80 金牌基线交接文档
    ├── HANDOFF_BOOT388_BASELINE.md  # Boot 388 Wave 78+79c 金牌基线交接文档
    ├── PROGRESS_BOOT386.md          # Boot 380 -> 385 -> 386 脱敏实测进度报告
    └── KNOWN_ISSUES_AND_ROADMAP.md  # 当前已知问题与路线图
```

---

## 构建环境、工具链与使用说明

> **完整环境与工具版本清单请参阅 [`docs/BUILD_ENVIRONMENT.md`](docs/BUILD_ENVIRONMENT.md)**。核心已验证环境摘要：
> - **宿主机**：Ubuntu 24.04.5 LTS（`x86_64`，原生 Linux 或 WSL2，建议 ≥ 16 GiB RAM 与 ≥ 40 GiB `ext4` 磁盘空间；macOS 亦可用 Xcode CLT + Homebrew LLVM/LLD）。
> - **基础工具**：Python `3.12+`、Git `2.43+`、GNU Make `4.3`、CMake `3.28+`、Ninja `1.11+`、`patch` `2.7.6`、`unifdef` `2.12`、`dtc` `1.7.0`、`mtools` `4.0.43`、宿主 `clang`/`ld.lld`（`18.1.3`）。
> - **核心交叉工具链**：直接使用上游 `scripts/linux/setup-toolchain.py` 安装的 `/opt/unixnu-linux`（含 `ld64-956.6` 与标准上游 **`clang-24`** `llvm-project@58c46bae2118`，借助 `patches/xnu-12377/native-ptrauth-null-portability.patch` 无需私有 `llvm-ptrauth` 分支；`verifiedroot-linux-overlay.patch` 自动修复 Linux 下 `make-root-policies.py`）+ **`llvm-objcopy >= 21`**（实测 `21.1.8`；默认非 LTO 流程无需 `libLTO.so`）。
> - **核心构建 vs 完整 Boot 394（12 GiB）ESP**：默认命令生成核心 5 件（`kernel.macho` + 12 GiB `kernel.macho.adt` + `scratch-data.img` + `unixnu.toml` + `checkpoint.txt`）；如需补齐完整 Boot 394 的其余 4 件与全外设，请使用仓库内置构建器：[`scripts/build_uefi_wave80.sh`](scripts/build_uefi_wave80.sh)（生成 `BOOTAA64.EFI` + 解锁 12 GiB 必需的 `Drivers/DarwinBoot.efi`）、[`scripts/build_gpuaddon_24b119.py`](scripts/build_gpuaddon_24b119.py)（打包 `kernel.macho.gpuaddon`）、[`scripts/build_trustcache_24b119.py`](scripts/build_trustcache_24b119.py)（由 IPSW TrustCache + addon CDHash 生成 `kernel.macho.trustcache`，与 `trusted-key.bin` 无关），以及 `ATH12K_SRC`/`QBT_ARCHIVE`。

1. **同步上游 UniXNU 与参考工具链**：
   - 上游主仓：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU)
   - 参考设备与组件：[UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)、[UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[UniXNU/Ath12kWifi](https://github.com/UniXNU/Ath12kWifi)、[UniXNU/QcaBluetooth](https://github.com/UniXNU/QcaBluetooth)、[UniXNU/QcomBaseband](https://github.com/UniXNU/QcomBaseband)、[UniXNU/QcomIris](https://github.com/UniXNU/QcomIris)
2. **准备本地专有文件**：按 [`proprietary-files.txt`](proprietary-files.txt) 从你合法持有的 iOS 27.2 (`24B119`) IPSW 与小米 15 Ultra 原厂固件中提取所需文件至本地缓存目录，并先备份原厂 `boot_a.img`。
3. **按 UniXNU 标准流程从零构建 Wave 80（12 GiB）镜像（零历史 `esp.img` 依赖）**：
   > **关于 `esp.img` 与 `trusted-key.bin` 的合规说明**：
   > - 根据上游 [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md)（`Private blobs` 条款），**严禁向 Git 仓库提交任何 `esp.img`**（内含 Apple 预链接 `kernelcache`、`StaticTrustCache` 与 `DeviceTree`）。
   > - 同样根据 UniXNU VerifiedRoot 规范，`trusted-key.bin`（395 字节 `VROOTKEY` 设备主锚点）和 `manifest.header.bin` 属于**设备私有签名锚点**，绝不入库；仓库仅保留公开的 `scripts/policies/ios-27.2-24B119/{OS,SystemOS}/verification.json` 元数据，每位构建者在本地通过上游 `scripts/make-root-policies.py` 对自己合法提取的 `OS`/`SystemOS` 镜像签发生成。
   > - 关于 **24B119 内核扩展预链接符号映射（`--fileset-reference`）、子模块叠加补丁与后处理收尾（关键）**：`patches/unixnu-upstream/` 已提供面向锁定子模块的 `xnuprelink-24b119-overlay.patch`（`kits/XnuPrelink` `440589b0`，含 T8160 ISA 重写、`returns_direct_address` 与 24B119 符号匹配）和 `armcpu-sm8750-overlay.patch`（`drivers/ArmCpu` `5f370269`，含全部 6 个 `armcpu_spi_*_owned` 接口）；`scripts/prelink_wave80_24b119.py` 完整执行两段式预链接（44 组件闭包、0 缺失、4 个 Image4 基线 stub）并**自动完成 Boot 394 必需的后处理步骤**：(1) 调用 `scripts/mark.py` 注入 `audit-image4-24B119.json` 陷阱、50ms UFS 唤醒稳定 cave 与 panic/WDT caves；(2) 同步 `com.apple.kernel` 的 `cpusubtype` 为 `0xc0000002` 以匹配集合根头；(3) 将 `__PRELINK_INFO` 中 `AppleARMCPU` 的 `IONameMatch` 从 `cpu` 修补为 `xpu`（否则苹果自带 `AppleARMCPU` 会抢占 `/cpus/cpu0` 导致绿条后卡死）；(4) 运行 `DarwinBoot/Test/test-kernel-parser.py` 校验最终 `kernel.macho`。**无需也不应上传 2.6 MB 的 `kernel-base.map.json` 构建产物**。
   > - 关于 **内核归档链接顺序（`libNativeLegacyDisplay.late.a` 统一打包架构）**：`scripts/build_from_scratch_wave80_12g.sh` 自动导出 `linux_env` / `version_env`，严格按 **bootstrap → `libXuanyuanStorage.a` + `libQcomBaseband.a` + `libAdreno830.late.a` → 非 LTO `RELEASE` `fileset-reference`（默认不依赖 `libLTO.so`，可设 `FILESET_REF_LTO=1` 启用 LTO）→ `package/24b119-adapters/build-adapters.py`（无 Wi-Fi 头文件时自动退回弱桩以支持纯 GPU 构建，合并 `libAdreno830.late.a` 输出 `libNativeLegacyDisplay.late.a`）→ XNU 正式链接 + 两段式预链接与后处理 → 12 GiB ADT + `checkpoint.txt` + 128 MiB `esp.img`** 执行。
   > - 关于 **外设组件匹配版本与符号规则**：
   >   - **蓝牙（`QcaBluetooth`）**：匹配上游提交 `a47409377c4f150fa8a92e5c6199a1c9bb376e2b`（包含 `include/qbt.h` 中的 `struct qbt_audio_stats` 与 `qbt_stats.audio`）。
   >   - **Wi-Fi（`Ath12kWifi`）**：头文件 `ATH12K_INCLUDE` 须与 `ATH12K_ARCHIVE` 成对提供（`XY_ENABLE_AWDL=1` 时一并启用 `XuanyuanWifiAwdl.cpp`）；基线提交为 `84e02e0`，链接归档经 `llvm-objcopy --redefine-syms` 将非白名单符号统一加 `_nwk` 前缀（保留 37 个 `_nw_*` / `_nw_control_*` 公开符号）。若全量链接触发 `Native code would collide with collection data`，请将 `libAth12kWifi.a` 编译优化改为 `-Oz` 以收紧原生 `__TEXT_EXEC` 体积。
   > - 关于 **真机 UEFI、Android 底层与 `boot_b` + ESP 启动方式（重要）**：
   >   - 作者全部 Boot 142–394 真机实测均基于 **小米 15 Ultra（`25019PNF3C`，16 GB RAM）+ HyperOS 3 / Android 16（`OS3.0.8.0.WOACNXM`）**；**尚未在 HyperOS 4（`OS4.0.5.0.XOACNXM`）上测试**。
   >   - 实测 UEFI 固件基于 [`7Night-kqx/uefi-dada`](https://github.com/7Night-kqx/uefi-dada)（提交 `d4381cc7`，`Mu_Basecore` `62e591a800` 含 SCM `ExitBootServices` 清理修复，`xuanyuanPkg`：`SOC_TYPE=0` SM8750-AB、`PcdSystemMemoryBase=0x80000000`、`uefi_fd base=0xA7100000 size=0x300000`、`boot_image header_version=4`、`append_dtb=true`）。
   >   - 实测采用 **持久化 `boot_b` 槽位（1-shot `tries=1`，不动 `boot_a`）+ UFS GPT 独立 128 MiB FAT32 ESP 分区**（直接将 `esp.img` 写入 UFS ESP 分区，由 ESP 内 `::/EFI/UniXNU/Drivers/DarwinBoot.efi` 热替换 `boot_b` 中的 8 GiB 加载器以解锁 12 GiB 内存）。**未采用** `fastboot boot` + boot v4 ramdisk 追加 `UNXNFAT1` 的临时引导方式。
   >   - **DarwinEnter 绿条排障与正常启动耗时**：正常情况下，离开绿条后 **1–3 秒** 内即由 XNU 接管帧缓冲输出早启日志/白苹果，清洁安装约 **100 秒**进入桌面。请务必沿用 [`configs/unixnu.toml.example`](configs/unixnu.toml.example) 中的 **`xds=2`**（不可用 `xds=1`）、**`dada-log=1`** 及 **`cs_integrity_skip=1`**（否则早启不会切出显示或在签名校验处停滞）。若需确认是否已进入 XNU 入口，可对 `kernel.macho` 临时执行上游 `scripts/patch-xnu-entry-probe.py --panic-screen`（Stage 1 蓝块 = 进入 `start`，Stage 2 品红块 = 开启 MMU 之后，并带屏幕 panic 输出）。
   > - 关于 **基带驱动扩展**：仓库已完整开源内核态 `package/qcom-baseband/`（BSD-2-Clause，保留 `LICENSE` 与 `UPSTREAM.json`）及用户态桥接源码 `package/xuanyuan-baseband/`（`xuanyuan_baseband_wave77.c`、`xuanyuan_baseband_24B119_cxx.cpp` 与参数化 `build_baseband_wave77.py`）；编译产物 `libQcomBaseband.a`、`libXuanyuanBaseband.dylib` 以及基于本地 IPSW 现场修补的 `CommCenter`/`abm-helper` 不入库，由构建者本地编译生成。
   > - 关于 **不依赖 `runtime.dtb` 的完整 GPU 初始化对象（`libAdreno830.late.a`）**：仓库已提交纯开源硬件描述元数据 `package/adreno830/gpu-inputs/xuanyuan-gpu-dt-metadata.json` 与 `XuanyuanGpuInputs.h`（仅含 SM8750/小米 15 Ultra MMIO 窗口、GIC 中断号、SMMU SID 与 6 档 GPU OPP 频点表，零专有二进制），并更新了 `prepare-xuanyuan-gpu-inputs.py`（自动降级 metadata 模式）与零硬编码构建脚本 `package/adreno830/build_adreno830_wave80.py`。构建者仅需传入从小米 15 Ultra 原厂固件提取的 4 个 GPU 固件（`gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`，通过 `GPU_FW_DIR=/path/to/gpu-fw`）即可从零编出完整 `libAdreno830.late.a`，无需再提供作者本机 Android `/sys/firmware/fdt` 抓包（`runtime.dtb`）。
   > - 关于 **ADT 完整配置（`/chosen/text-fixups`、音频参数、WLAN 参数与 8 GiB → 12 GiB 升级）**：`board.toml` 与 `dts/xuanyuan.dts` 已原生补齐 `[payload] text_fixups`（`dyld_shared_cache_arm64e_x1.38,23eb99c,68008052,28008052`）、`[adt.product.audio.u32]`（`acoustic-id=8028` 等全套 14 项 `24B119` 音频参数 + `builtin-mics=4`）以及 `UniXNU-xuanyuan` 规范的 `/arm-io/wlan`（`qcom,wcn7880`）与 `/chosen/mac-address-wifi0`（默认本地管理占位 MAC `02:00:00:00:00:01`，零真实设备 MAC PII，支持 `WIFI_MAC_ADDR` 覆盖）；初始 `[payload.adt] owned_memory_size` 遵循上游框架 8 GiB 上限（`0x200000000`），随后由 `scripts/patch_adt_wave80.py` 无缝升级为 Wave 80 12 GiB（`0x300000000`）。
   > - 仓库内 `scripts/build_boot388..394*` 为开发期本地增量对比回归脚本（会校验前序本地 `esp.img` 的 SHA-256）；**第三方从零复现请直接使用 `scripts/build_from_scratch_wave80_12g.sh`**（详情见 [`scripts/README.md`](scripts/README.md)）。

   ```bash
   # 1) 检出锁定版本的上游 UniXNU（见 feeds.toml）
   git clone https://github.com/UniXNU/UniXNU
   git -C UniXNU checkout 8542980d02b4d2cc5c32ee3542de1760b2562aac

   # 2) （首次构建）从自己合法提取的 24B119 OS / SystemOS 镜像本地生成设备私有 trusted-key.bin，
   #    并一键完成 24B119 叠加层合入、XNU 12377 编译、自包含 libXuanyuanStorage.a 编译、
   #    12 GiB ADT 补丁与全新 128 MiB FAT32 esp.img 打包（无需任何 Boot 389–393 esp.img）：
   UNIXNU_ROOT="$PWD/UniXNU" \
   BOARD_REPO="$PWD/ios-27.2-on-xiaomi15ultra" \
   OS_RAW_IMG=/path/to/OS.raw \
   SYSTEMOS_RAW_IMG=/path/to/SystemOS.raw \
   OUT_DIR="$PWD/out-xuanyuan-wave80-12g" \
   bash ios-27.2-on-xiaomi15ultra/scripts/build_from_scratch_wave80_12g.sh
   ```
   若需独立编译 Wave 80 存储归档 `libXuanyuanStorage.a`，可直接运行已完全自包含的：
   ```bash
   python3 ios-27.2-on-xiaomi15ultra/package/storage-ufs/build-storage-archive.py \
       --tree "$TREE" --core "$UNIXNU_ROOT" \
       --policy-dir "$POLICY_DIR" --out "$OUT_DIR/storage-runtime"
   ```

---

## 致谢

感谢以下开源项目与社区贡献者的先驱工作：
- [UniXNU](https://github.com/UniXNU/UniXNU) 及 [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)
- [GIT-LINCC/nx789j-hakios-ios26](https://github.com/GIT-LINCC/nx789j-hakios-ios26)
- [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale)
- Mesa / Freedreno Turnip、`metal2vulkan` 及开源社区所有开发者
