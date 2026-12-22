# Boot 394 用户态 Addon (`NGPUADD2`)、白苹果排障与 Clean-Install (`--wipe-data`) 完整指南

本文档面向第三方从零复现者，完整回答以下核心问题：
1. **为什么使用旧版 6 文件最小 `NativeAdrenoMetal.bundle` 会卡在白苹果（`ngp=0/0/1`, `gpu 0/0`）？**
2. **仅补齐 24B119 补丁版 `NativeAdrenoMetal.bundle`（6 文件）是否就能越过白苹果进入桌面？是否必须先清 Data？**
3. **如何严格遵守 [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md)（零 Apple 衍生二进制 / 零专有固件入库），用开源源码 + 自有合法 24B119 IPSW + 原厂固件构建完整 Boot 394 的 `kernel.macho.gpuaddon` 与 `kernel.macho.trustcache`？**
4. **`--wipe-data` / clean-install 的精确原理、安全范围与执行命令。**

---

## 1. 白苹果根因诊断：`ngp=0/0/1` + `gpu 0/0 cpu 16420/0`

当 `dada-log=1` 出现以下典型日志（`launchd` / `SpringBoard` / `backboardd` / `installd` 均存活、无 panic、显示 `1440x3200` 正常，但屏幕长停白苹果）时：

```text
XGPU USERS t=435 opened=4 closed=3 ngp=0/0/1 fb=da2bc67 1440x3200 18432000
XGPU PREP ... refresh=1 gpu 0/0 cpu 16420/0
```

查看 [`package/adreno830/NativeAdrenoPublish.cpp`](../package/adreno830/NativeAdrenoPublish.cpp) 可见：
- `ngp[0]` = `HandoffWaitSwap` 成功次数（`0`）
- `ngp[1]` = `HandoffCompleteSwap` 成功次数（`0`）
- `ngp[2]` = **Handoff 失败次数（`1`）**
- `gpu 0/0` = **0 帧 GPU 提交**，`cpu 16420/0` = 仅 CPU 帧缓冲在持续扫描静态白苹果画面。

**根因**：所使用的 6 文件 `NativeAdrenoMetal.bundle` 未合入本仓库 [`patches/adreno-metal/`](../patches/adreno-metal/) 中的 **24B119 (`iPhone19,7`) 叠加补丁**（例如使用了为 `24A446` / iPadOS 27.0.1 或未打补丁的上游 `AdrenoMetal` 构建的 9 MB 旧插件）：
- [`patches/adreno-metal/adreno-metal-24b119-overlay.patch`](../patches/adreno-metal/adreno-metal-24b119-overlay.patch) 修正了 iOS 27.2 (`24B119`) 的 QuartzCore 关键偏移：`0x1ee1a6314`（`CA_ALLOW_EDR_MIRRORING`）与 `0x1842b1074`（`patchFramebufferBranch` 写入 `0x14000013` = `b +0x4c -> mov w21, #'BGRA'`，避免 `iPhone19,7` 落入 10-bit `'b3a8'` 帧缓冲格式），同时补全 XR10 着色器与 Wave 79c 共享着色器缓存。
- 若使用旧版/未打 24B119 补丁的 `NativeAdrenoMetal`，`backboardd` 打开 `AGXAccelerator` 后无法完成 24B119 BGRA handoff（`ngp=0/0/1`），导致 `gpu 0/0` 永远停留在白苹果。

### 关键结论：能否仅用 6 文件 24B119 `NativeAdrenoMetal.bundle` 进入桌面？
- **可以！** 只要 `NativeAdrenoMetal.bundle` 是基于 `UniXNU/AdrenoMetal@bfb49d4e7230e03898a51dea0d51c2ba79e69645` + 本仓库 [`patches/adreno-metal/`](../patches/adreno-metal/) 为 **`--target ios27`**（24B119）编译（且 `NativeAdrenoMetal` 与 `libvulkan_freedreno.dylib` 均满足 **`CSSC=0`**、4 KiB 页 ad-hoc 签名），再配合 [`scripts/build_trustcache_24b119.py`](../scripts/build_trustcache_24b119.py) 将其 CDHash 与 24B119 IPSW TrustCache 合并，**仅这 6 个文件即足以让 `gpu > 0`、越过白苹果并进入 iOS 27.2 锁屏与桌面**。
- 保留现有的 **24B119** Data 分区时，**补齐 24B119 补丁版 `NativeAdrenoMetal.bundle` 后即可直接测试进入桌面，无需强制先清 Data**；仅当原有 Data 来自不同 iOS 版本（如 24A446）、已损坏，或做标准化“清洁安装”基线验收时，才必须执行 `--wipe-data`。

---

## 2. 第一步：从源码构建 24B119 `NativeAdrenoMetal.bundle`（立即解决白苹果）

> 严格遵循 [UniXNU CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md)，本仓库不分发预编译的 `esp.img`、Apple 衍生二进制（`SpringBoard`/`backboardd`/`installd`/`launchd.plist`）或高通/小米专有固件。以下给出 100% 开源复现命令。

```bash
# 1) 检出锁定的上游 UniXNU/AdrenoMetal @ bfb49d4e 并应用 24B119 / Wave 79c GPU 补丁
git -C "$UNIXNU_ROOT/drivers/AdrenoMetal" fetch origin bfb49d4e7230e03898a51dea0d51c2ba79e69645
git -C "$UNIXNU_ROOT/drivers/AdrenoMetal" checkout bfb49d4e7230e03898a51dea0d51c2ba79e69645
python3 ios-27.2-on-xiaomi15ultra/scripts/apply_adreno_metal_24b119.py \
    --adreno-metal-dir "$UNIXNU_ROOT/drivers/AdrenoMetal"

# 2) 在 UniXNU 根目录编译 Rust Bridge、Turnip (libvulkan_freedreno.dylib) 与 NativeAdrenoMetal.bundle
#    （需 iOS 27 SDK、Rust arm64e-apple-ios 工具链、Mesa/Turnip 依赖与 4 KiB 页 codesign/rcodesign）
cd "$UNIXNU_ROOT"
python3 scripts/build-adreno-metal-bridge.py --target ios27
python3 scripts/build-turnip-darwin.py --target ios27
python3 scripts/build-adreno-metal-plugin.py --target ios27 --no-replay --bundle-only

# 3) 校验双 GPU 二进制 CSSC=0（绝不能含 ARMv8.9 CSSC 指令）
llvm-objdump --disassemble --no-show-raw-insn --mattr=+cssc \
    build/adreno-metal-plugin27/NativeAdrenoMetal.bundle/NativeAdrenoMetal \
    | grep -E '\b(abs|cnt|ctz|smax|smin|umax|umin)\s+[wx]' && exit 1 || echo "PASS CSSC=0"
llvm-objdump --disassemble --no-show-raw-insn --mattr=+cssc \
    build/adreno-metal-plugin27/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib \
    | grep -E '\b(abs|cnt|ctz|smax|smin|umax|umin)\s+[wx]' && exit 1 || echo "PASS CSSC=0"

# 4) 打包最小可进桌面的 6 文件 24B119 kernel.macho.gpuaddon + 配套 kernel.macho.trustcache
python3 ios-27.2-on-xiaomi15ultra/scripts/build_gpuaddon_24b119.py \
    --adreno-bundle "$UNIXNU_ROOT/build/adreno-metal-plugin27/NativeAdrenoMetal.bundle" \
    --publish \
    --out "$OUT_DIR/kernel.macho.gpuaddon"

python3 ios-27.2-on-xiaomi15ultra/scripts/build_trustcache_24b119.py \
    --ipsw-trust "$IPSW_TRUSTCACHES_DIR" \
    --gpu-addon "$OUT_DIR/kernel.macho.gpuaddon" \
    --out "$OUT_DIR/kernel.macho.trustcache"
```

---

## 3. 第二步：完整 Boot 394（119 文件）用户态 Addon 分层清单与来源

如需在进桌面基础上启用完整 Boot 394 全部外设（Wi-Fi、音频、基带、蓝牙、GNSS、硬件视频解码、AppSync），可按需将下列模块放入 `--stage-dir` 后用 [`scripts/build_gpuaddon_24b119.py`](../scripts/build_gpuaddon_24b119.py) + [`scripts/build_trustcache_24b119.py`](../scripts/build_trustcache_24b119.py) 一次性打包（后者自动提取全部签名 Mach-O 的 20 字节 CDHash 并追加为 owner trust module，与 `trusted-key.bin` 无关）：

| `NGPUADD2` 路径前缀 | Boot 394 文件数 | 作用 | 开源源码 / 本地输入来源 |
| --- | :---: | --- | --- |
| `addons/NativeAdrenoMetal.bundle/` + `.publish` | 6 | **必需**：24B119 Metal/Turnip GPU 驱动（越过白苹果） | `UniXNU/AdrenoMetal@bfb49d4e` + `patches/adreno-metal/` + `scripts/apply_adreno_metal_24b119.py` |
| `addons/NativeAdrenoMetal.{m2vpack,primelist}` | 2 | 可选：冷启动管线预编译包 | 首次开机或 `make-gpu-addon.py --pipeline-pack` 导出 |
| `firmware/peach/` | 7 | Wi-Fi WCN7880 固件（`amss20.bin` 等） | 本机小米 15 Ultra 原厂固件（见 [`proprietary-files.txt`](../proprietary-files.txt)） |
| `wifi-bin/unixnu-wpa_supplicant` + `etc/wifi/` | 2 | Wi-Fi STA/AWDL 用户态 | 上游 `UniXNU/Ath12kWifi`（基线 `84e02e0`） |
| `audio/XuanyuanAudio.driver/` + `BasebandVoice.driver/` | 3 | CoreAudio 扬声器/听筒/麦克风/通话音频 | 本仓库 [`userland/audio-hal/`](../userland/audio-hal/) |
| `baseband-{abm,bin,lib,runtime}/` | 4 | 蜂窝基带与双实体卡 DSDS | 本仓库 [`package/xuanyuan-baseband/build_baseband_wave77.py`](../package/xuanyuan-baseband/build_baseband_wave77.py) + 自有 24B119 IPSW |
| `firmware/bluetooth/` + `bluetooth-{bin,lib,runtime}/` + `daemons/com.apple.BlueTool.plist` | 32 | Ganges 蓝牙固件与 `bluetoothd`/`BlueTool` 桥接 | 本机原厂固件 + [`package/qca-bluetooth/build_bt_24b119.py`](../package/qca-bluetooth/build_bt_24b119.py) + 自有 IPSW |
| `firmware/iris/vpu35_4v.mbn` + `video-decoders/H8.videodecoder` | 2 | QcomIris 硬件视频解码 | 本机原厂固件 + 本仓库 [`userland/iris-vt/`](../userland/iris-vt/) |
| `appsync/libexec/xuanyuan-gnssd` | 1 | 双/三频 GNSS 定位服务 | 本仓库 [`userland/gnssd/`](../userland/gnssd/) |
| `appsync/{coreservices,helper,lib,libexec}/` + `xpc/launchd.plist{,.sig}` | 59 | AppSync、离线装包、定制 `launchd.plist`（禁崩溃 `cameracaptured` 等） | 本仓库 [`userland/appsync/AppSync_24B119.m`](../userland/appsync/AppSync_24B119.m) + [`scripts/apply_phase2e.py`](../scripts/apply_phase2e.py) + 自有 24B119 IPSW |

> **配套兼容性说明**：以上用户态 addon 与当前 `a3ff503+` 的 `kernel.macho`、12 GiB `kernel.macho.adt`（`scripts/patch_adt_wave80.py`）完全配套；与设备私有 `VerifiedRoot` owner policy（`trusted-key.bin`）**无绑定关系**，无需替换既有 OS/SystemOS 根卷或重新签发 owner policy。

---

## 4. `--wipe-data`（Clean-Install）原理、影响范围与操作方法

### 4.1 清除范围与安全性（绝不破坏既有 Root / Android）
小米 15 Ultra 的持久化 APFS Data 存储在 UFS `linux` 分区的 `data_store_first_lba` 偏移处，头部为 **`SHNGDATA`**（1 个 4 KiB 魔数/CRC32 头块 + 128 个 4 KiB 分配位图块 = **共 129 块 / `528,384` 字节**，映射 16 GiB Data 空间）。

执行 `--wipe-data` **仅覆写这 129 块 `SHNGDATA` 元数据并清零位图**：
- **不会修改** `SHNGROOT`（`OS` / `SystemOS` 压缩根卷）；
- **不会修改** `VerifiedRoot` owner policy（`trusted-key.bin` / `manifest.header.bin`）；
- **不会修改** `boot_a`（Android）、`boot_b`（UEFI）或 ESP 分区；
- 下次启动 iOS 时，XNU 读取空位图并自动把 ESP 内的 `scratch-data.img` 全新展开至 16 GiB Data 空间。

### 4.2 执行命令（[`scripts/wipe_data_overlay_24b119.py`](../scripts/wipe_data_overlay_24b119.py)）

1. **仅离线生成干净的 `data-overlay-metadata.bin`**（校验并复用原 `SHNGDATA` 的 `seed_sha256` 与 `data_blocks`）：
   ```bash
   python3 ios-27.2-on-xiaomi15ultra/scripts/wipe_data_overlay_24b119.py \
       --seed-sha256 48bd23bd8471deb92768b84745968ca4c485ff57b07514436caa493e737845a6 \
       --out data-overlay-metadata.bin
   ```
2. **在 Android A（已 root `adb`）下安全执行真机 `--wipe-data`**（自动先校验 `linux` 分区块 0 为 `SHNGROOT` 且目标偏移为合法 `SHNGDATA` 头，写入后回读校验 SHA-256）：
   ```bash
   # --data-rel-lba = data_store_first_lba - linux_start_lba（例如本机 24B119 布局为 3407743）
   python3 ios-27.2-on-xiaomi15ultra/scripts/wipe_data_overlay_24b119.py \
       --adb-wipe \
       --linux-part /dev/block/by-name/linux \
       --data-rel-lba <YOUR_DATA_REL_LBA>
   ```
