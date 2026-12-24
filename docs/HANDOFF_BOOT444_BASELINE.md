# Xiaomi 15 Ultra (`xuanyuan`, SM8750) iOS 27.2 (`24B119`) 金牌基线交接文档 — Boot 444（Wave 87 + Wave 88b）

> **状态**：最新金牌基线（清洁安装 `--wipe-data` **56/56 全绿，`NON-OK = []`**；双端 B 站高清动态视频与音频真机视觉复核通过；冷/热开机显著提速；Wave 81–88b 全部软硬件与 Boot 394 历史能力 100% 零回退）。  
> **安全与合规红线**：`FP_ARITH=0`（370/370）、双 GPU 镜像 `CSSC=0 unk=0`、零临时 GPU 调试标记、`lun5_phys_wr=0`、纯 ASCII `unixnu.toml = 1022 <= 1023`、`zh-Hans-CN`、默认静音恢复（`media_volume=0`）、`BOOT_ENABLE_LIVE_SMS_SEND=0`、无任何个人隐私信息（PII）或专有二进制入库。

---

## 1. 基线关键构建指标与校验摘要

| 组件 | 说明 | 校验指标 | 状态 |
| --- | --- | --- | :---: |
| **XNU 12377 内核（Wave 88b）** | 含 Wave 71/74/79c/80/82–86 全量补丁 + 12 GiB RAM + 早期触摸/背光/电池初始化 | `FP_ARITH=0`（370/370 目标文件） | PASS |
| **存储运行库（Wave 88b `libXuanyuanStorage.a`）** | `CompressedRoot.c` 原始 deflate（跳过冗余 Adler-32）+ `DadaUfs.cpp` OS 缓存扩至 `512` 槽 | `FP_ARITH=0`、`lun5_phys_wr=0` | PASS |
| **生产 GPU 插件（Wave 88 `NativeAdrenoMetal`）** | 基于 `AdrenoMetal@bfb49d4e` + Wave 87 M36-4 GLIR Clip-Z + M35-2 CVGLES NV12，零临时调试标记 | `CSSC=0 unk=0`（2,575,725 insns） | PASS |
| **生产 Turnip Vulkan 驱动（`libvulkan_freedreno.dylib`）** | 配套 2 GiB VRAM 显存池 + 共享系统着色器缓存 | `CSSC=0 unk=0`（1,188,973 insns） | PASS |
| **用户态调度守护进程（Wave 86/87）** | `userland/schedd/`（`xuanyuan-schedd`、`xy-schedctl`、`xuanyuan-android-sched-policy.json`） | `hints_ok=True, profile_ok=True`（365 次动态提示命中） | PASS |
| **ADT 补丁链（Wave 80 + Wave 81）** | `12 GiB` 内存 + `island-notch-location=144` + `ui-pip=1` | 无 `supports-apt`、无 `/arm-io/disp0` | PASS |

---

## 2. Wave 81–86 累积演进摘要（Boot 395–416）

- **Wave 81（灵动岛与画中画能力 + 息屏唤醒加固）**：`scripts/patch_adt_wave81.py` 注入 `island-notch-location=144` 与 `ui-pip=1`；`NativeLegacyDisplay.cpp` 补齐 `FlipAutoRefreshEnable` 单次触发保护、面板锁竞争重排与 `colorRemapMode=0`。
- **Wave 82–83（CSSC 零溢出与早退路径 + GNSS 加速）**：`zzzz-24B119-wave82-cssc-zero-spill.patch`、`zzzz-24B119-wave83-early-return.patch`、`XuanyuanGps.cpp` 缩短辅助数据节拍至 `300 ms` 并强化 UTC 追踪，`userland/gnssd/xuanyuan_gnssd_wave83b.m` 同步增强。
- **Wave 84（8 项内核可靠性与安全修复）**：`arm64-commpage-crypto-from-isar0`、`arm64-user-ssbs-default`、`necp-signing-id-without-appid`、`iokit-platform-serial-string`、`arm-save-panic-info-null-guard`、`pe-nested-panic-null-info`、`shutdown-initproc-fault-and-proc-rele-guard`、`zzzz-24B119-wave84-no-fp-flags`。
- **Wave 85（5 项 ktrace / 连接线程组隔离 / CSSC 快速路径）**：`native-ktrace-bg-policy`、`zzzz-24B119-wave85-ktrace-direct-config`、`arm64-connectivity-tg-isolation`、`zzzz-24B119-wave85-cssc-fastpath`、`zzzz-24B119-wave85-no-fp-flags`；GPU 提交/DCVS/Wi-Fi/Torch 协同升级。
- **Wave 86（类 Android 动态调度器 `xuanyuan-schedd`）**：`zzzz-24B119-wave86-android-sched-compat.patch` + `A830Dcvs` / `NativeLegacyDisplay` 调度唤醒钩子 + `userland/schedd/`（`xuanyuan-schedd` / `xy-schedctl` / `xuanyuan-android-sched-policy.json`）。

---

## 3. Wave 87：Safari 与 B 站客户端视频/音频全链路根治（M36-4）

### 3.1 B 站客户端黑屏有进度无画面的根因与架构修复
- **根因实证（Boot 436 动态 GLIR Command Buffer 抓包）**：
  - `com.bilibili.inter` 通过 OpenGL ES（`libGLVMPlugin` → `com.apple.metal.gl`）绘制 YUV 视频四边形，其 `glOrtho(..., 0, 1)` 顶点矩阵将 `z=0` 变换为 OpenGL 裁剪空间 `gl_Position = (±1.0, ±1.0, -1.0, 1.0)`（即 `z = -w`）。
  - Vulkan / Metal 裁剪空间要求 `z ∈ [0, +w]`，因此 `z = -1.0 < 0` 的全部视频像素被近裁剪面 100% 剔除（`0` 片元、纯黑帧）。
- **通用架构修复（零硬编码、零临时调试代码）**：
  - 在 `NativeAdrenoMetal` 的 `m36NormalizeGlvmModule` 中新增 **M36-4 GLIR OpenGL → Metal Clip-Z Normalization**（`m36RewriteGlVertexClipZ`），借助系统 `/usr/lib/libLLVM.dylib` C-API 仅对 `!air.vertex` GLIR 顶点着色器自动重写 `air.position.z = 0.5 * (z + w)`，并以 `'GLV4'` 独立缓存键避免旧缓存污染；对原生 Metal 应用零影响。
  - 保留 **M35-2**（OpenGL ES `CVOpenGLESTextureCache` NV12 平面映射与 Metal 桥接）。
- **真机验收结果（Boot 444 清洁安装，严格运动门禁 `changedPct >= 0.5 && irisDecDelta >= 15`）**：
  - **Safari B 站（`https://m.bilibili.com`）**：120Hz 快速滑动 **`116.62 FPS`**（`dt_p50 = 8.324ms`、`dt_p95 = 8.445ms`、`>50ms = 0`）；首次命中播放通过，**`video_changed_pct = 21.70%`**、`iris_dec_h264_delta = 151`、`audio_out_frames = 190,560`、`mix_peak = 6,386`。
  - **B 站客户端（`com.bilibili.inter` v6.5.0 清洁安装）**：首启一次通过，**`video_changed_pct = 84.96%`**、Iris VPU 硬解 **`iris_dec_delta = 319`**、扬声器输出 **`audio_out_frames = 521,520`**、`mix_peak = 12,061`、`drr = 60Hz`。

---

## 4. Wave 88 / 88b：开机速度系统性优化

1. **`XuanyuanCpuFreq.cpp` 开机加速（Boot Turbo）**：
   - 修复开机阶段 `d0` 限频 `2035–2227 MHz`、`d1` 掉频 `1017 MHz` 及 `schedd` 过早下发 `LOW_POWER_IDLE` 的问题；将 `if (bootActive)` 置于最高优先级，允许开机期 `d0` 最高 `3532 MHz`、`d1` 最高 `4320 MHz`，并在首次触摸或 `75 s` 自动退出，保留 `< 78°C` 温控兜底（`FP_ARITH=0`）。
2. **`CompressedRoot.c` + `DadaUfs.cpp` UFS 压缩根解压加速**：
   - 每个 4 KiB 块已通过强 SHA-256 `vr_verify_block` 校验，因此将标准 zlib 块切换为原始 deflate（`inflateInit2(-15)`），跳过 7.45 GiB 冗余标量 `adler32()`；
   - 将 `OS` 缓存槽由 `384 → 512`（`+128 MiB`，保持 `SystemOS = 1536` 且维持 `>= 2.0 GiB` 空闲内存保护，`FP_ARITH=0`）。
3. **`A830Probe.cpp` 触摸/电池/背光提前初始化**：
   - 将 `xuanyuan_touch_s3910_start()` / `xuanyuan_battery_start()` / `xuanyuan_backlight27_start()` 由滞后的 `usersTick == 2`（`t ≈ 93.9s`）提前至 `usersTick` 循环前（`t ≈ 42s`，提前 **52 秒**），快速开机到锁屏后立即可一次上滑解锁。

### 开机速度跨版本实测对比

| 指标 | Boot 416（Wave 86 基线，清盘） | Boot 439（Tier 1 热启） | **Boot 444（Wave 88b 金牌，清盘）** | 变化（vs Boot 416 清盘） |
| --- | ---: | ---: | ---: | ---: |
| `start_uptime`（用户态入口） | `31.79s` | `28.51s` | **`28.39s`** | **`-3.40s`（-10.7%）** |
| `wait_probe.uptime`（锁屏画面就绪） | `113.98s` | `74.47s` | **`89.59s`** | **`-24.39s`（-21.4%）** |
| 开机阶段 UFS `ufs_inf_ms` | `38,843 ms` | `22,600 ms` | **`26,038 ms`** | **`-12,805 ms`（-33.0%）** |
| 结束阶段累计 UFS `ufs_inf_ms` | `73,708 ms` | — | **`54,308 ms`** | **`-19,400 ms`（-26.3%）** |
| 一次上滑解锁 `unlock1_ok` | `True` | `True` | **`True`** | 零退化 |

---

## 5. 全量软硬件零回退验收清单（Boot 444 清洁安装，56/56 `NON-OK = []`）

| 类别 | 验收项 | Boot 444 实测结果 | 状态 |
| --- | --- | --- | :---: |
| 内核稳定性 | `panics / traps / unexpected_pauth_lr / panic_block_changed` | `0 / 0 / 0 / False` | PASS |
| 存储安全 | `lun5_phys_wr` / UFS AHIT (`wave74c_ufs_ahit_test`) | `lun5_phys_wr = 0`, `ahit = 3122`, `io_errors = 0` | PASS |
| 显示与息屏 | `wave74b_display_blank_test` / `wave81_blank_stress` | `ok = 1`, `ok = True`, `drr/bl fail = 0` | PASS |
| 桌面与壁纸流畅度 | `wave83_human_wallpaper_bench` / `anim_bench` | 壁纸 `100.87 FPS`（`p50=8.35ms, >50ms=0`）；冷启设置 `120.2 FPS`；快滑 `117.3–120.3 FPS`；LTPO 唤醒 `118.9 FPS` | PASS |
| 调度与内核安全核验 | `wave84_verify` / `wave85_verify` / `wave86_android_sched_verify` | 全部 `ok = 1`（`hints_ok = True, profile_ok = True`, 365 次动态提示命中） | PASS |
| Wi-Fi 与浏览器 | `wifi_test`（5G/2.4G 双频 + 开关 + IPv4/HTTPS） | 全部通过 | PASS |
| 5G 蜂窝与语音 | `cellular_test`（5G/NR、PDP 双向、VoLTE 通话 `6.92s`、SMS 就绪） | `cellular_data_verified = True`, `voice_call.ok = 1`, `sms_test.ok = True` (`BOOT_ENABLE_LIVE_SMS_SEND=0`) | PASS |
| 蓝牙与 AWDL | `bluetooth` / `awdl_airdrop_test` | 正常开关扫描、`awdl_airdrop_test.ok = 1` | PASS |
| 双频 GPS 与地图 | `wave78_gps_dual_test`（零伪造坐标） | `ok = 1`, `dist_m = 10.72m`, `maps_ok = 1`, `safari_ok = 1`, 零 Maps 崩溃 | PASS |
| 音频/麦克风/录音 | `audio_route_vpio_test` / `mic_test` / 语音备忘录录音 | `vpio ok = 1`, `mic ok = 1`（`120,960` 帧）, `voicememos.recording_verified = True` | PASS |
| 视频编解码与图形 | `video_decode_test` / `wave77_avplayer` / `wave77_coreimage` / `wave87_gles_smoke_test` | 全部 `ok = 1`（Iris H.264/HEVC/P010、CoreImage、GLES YUV + CVGLES NV12 全绿） | PASS |
| 浏览器 B 站 | `wave87_safari_bilibili_test` | `ok = 1`, 滑动 `116.62 FPS`, 视频变动 `21.70%`, 硬解 `151` 帧, 音频 `190,560` 帧, 恢复静音 | PASS |
| B 站客户端 | `wave87_bilibili_app_test`（清洁安装） | `ok = 1`, 首启一次过, 视频变动 `84.96%`, 硬解 `319` 帧, 音频 `521,520` 帧, 恢复静音 | PASS |
| 游戏压测 | `game_bench_test`（PvZ 清洁安装） | `ok = 1`, `avg_fps = 83.76`, `1% low = 28.54 FPS` | PASS |
| 传感器/触感/手电/充电/USB | 传感器/旋转/自动亮度/马达/手电/充电/USB DWC3 | 全部 PASS（`ibatt=-998mA, vbus=4778mV`, `usb_dwc3 ok=1`, `haptic peak=22937`） | PASS |
