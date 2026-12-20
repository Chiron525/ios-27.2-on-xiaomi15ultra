# Xiaomi 15 Ultra (`xuanyuan`) iOS 27.2 (`24B119`) 真机实测进度报告（Boot 380 → Boot 386）

> 所有结果均基于 **1-shot `boot_b` 清洁安装（`--wipe-data`）** 真机运行日志与实拍截图核验；个人位置经纬度、设备序列号及网络凭据已严格脱敏。

## 1. 稳定金牌基线与里程碑演进

| 轮次 | 重点内容 | 关键真机实测结果 | 状态 |
| --- | --- | --- | :---: |
| **Boot 380** | Wave 77 全量回归基线 | 全量子系统零回退：Wi-Fi/AWDL/BT、DSDS 4G/5G/通话、音频/马达、手电筒、指南针/气压计、USB-C Gen2 `49/49`、PvZ 流畅、`slot_ref=0`、`lun5_phys_wr=0` | ✅ 金牌基线 |
| **Boot 383** | Wave 78 GPS CoreLocation + Safari 首次打通 | 逆向本机 `libloc_api_v02.so` 修复 SM8750 29 字节扩展 SV TLV `0x11`；`CoreLocation` 实测有效定位，Safari `navigator.geolocation` 首次返回真实坐标（与 `CLLocationManager` 偏差 `3.60m`）；`sv_vis=49, sv_trk=47`；PvZ `90.16 FPS` | ✅ 里程碑 |
| **Boot 384** | Wave 78 QMI_LOC 频段遥测 | 解码 TLV `0x12` (`gnssSignalType`) 与 TLV `0x13` (`basebandCNoDbHz`)，实证初始 `sig_mask=0x2251`、`sv_dual_freq=0`（尚未开启 L5/E5a/B2a）；PvZ `110.43 FPS` | ✅ 诊断确认 |
| **Boot 385** | Wave 78 **SM8750 双频/三频硬件 GNSS 激活** + 5ms 弹窗消除 | 逆向 `libloc_api_v02.so` 实现 `QMI_LOC 0x00E0`（Multiband）与 `0x00E7`（Triband）；Modem 返回 `mb_rc=0, mb_ind=0, tb_rc=0, tb_ind=0`，`sig_mask` 升至 `0x12259`（GPS L5 + BDS B2a），室内捕获 `sv_dual_freq=3, sv_vis=54`；5ms 像素检测消除位置弹窗，控制中心与手电筒 100% 恢复；PvZ `102.63 FPS`、USB-C Gen2 `49/49`、`slot_ref=0`、`lun5_phys_wr=0` | ✅ 双频 GNSS 里程碑 |
| **Boot 386** | Wave 79 冷操作卡顿修复（第一轮）+ Wave 78 Safari 实拍 | **GNSS 精度再破纪录**：`sig_mask=0x926d9`（GPS L5 + GAL E5a + BDS B1C/B2a + QZSS L5），室内 **`sv_vis=80, sv_trk=56, sv_dual_freq=18`**，`CoreLocation` 室内精度 **`10.60m`**，**Safari 实时定位成功截图无遮挡（`12.165m`）**；冷启动早期 UFS 解压耗时从 `45.6s` 降至 `39.1s`，解锁/桌面动画帧率提升至 `[102.88, 112.32, 114.28]`；同时检出 `/private/var/tmp/NativeAdrenoMetal.cache` 被 iOS `dirs_cleaner` 清理导致共享缓存未生效及 `AegirPoster` 槽位回收异常，需在 Boot 387 修复 | 🟡 阶段验证（下一轮 Boot 387 修复缓存目录） |

## 2. Wave 78 双频 / 三频 GNSS 技术要点

- **逆向确认 SM8750 Modem QMI_LOC 契约**（`package/24b119-adapters/XuanyuanGps.cpp`）：
  - `QMI_LOC_SET_MULTIBAND_CONFIG_REQ_V02` (`0x00E0`)：TLV `0x10` = `uint64(0)`（清空副频黑名单，启用全部 L5 / E5a / E5b / B2a / B2b / G2）；
  - `QMI_LOC_SET_TRIBAND_STATE_REQ_V02` (`0x00E7`)：TLV `0x10` = `uint8(1)`（开启三频 GNSS 状态机）；
  - `QMI_LOC_EVENT_GNSS_SV_INFO_IND_V02` (`0x0025`)：解析 29 字节扩展 SV（TLV `0x11`）、信号频段掩码（TLV `0x12`）与基带载噪比（TLV `0x13`），全程纯整数实现（`FP_ARITH=0`）。
- **CoreLocation 桥接**（`userland/gnssd/xuanyuan_gnssd.m`）：
  - 严格零伪造坐标（`fake_coords_injected=false`），通过已注册有效 Bundle 与 `CLSimulationManager` / 需求监听把真实硬件与网络粗定位协同接入 `locationd`，同时向 MPSS 注入实时粗位置加速冷搜星；
  - 全程保持 `lun5_phys_wr=0`。

## 3. Wave 79「冷操作卡顿、进入后流畅」根因分析与已实施改动

对照最新上游 `UniXNU`（截至 `2026-12-20`）与 Boot 384/385 真机遥测，定位出 4 项根因：
1. **iOS 未启用共享系统着色器缓存**：`AdrenoMetal` 的 `systemcache` 与上游 `gpucache-system-shader-cache-view.patch` 此前仅针对 macOS（`TARGET_OS_OSX`）启用，导致 iOS 上除 `backboardd` 外所有沙盒 App 冷启动时缓存为空，逐帧同步现场编译 AIR → SPIR-V → Turnip IR3；
2. **`XuanyuanCpuFreq.cpp` 冷启动窗口锁低频**：旧版 `touchBoostUntil=100ms` 且 `!interactive` 分支将 2 颗超大核 `d1` 一刀切压至 `1017.6 MHz`、6 颗大核 `d0` 压至 `556–1152 MHz`；Wave 79 已放宽至 `touchBoostUntil=750ms`、78°C 门限内扩展 turbo credit，并放开非交互高负载按需升频（`d1 <= 3.51 GHz`、`d0 <= 2.53 GHz`，空闲仍瞬间回落 `384/1017 MHz`，82–101°C 温控台阶原样保留）；
3. **`A830Dcvs.h` GPU 冷唤醒过短**：旧版 `wake/touch/idle = 24/180/32 ms` 已调优至 `150/650/120 ms`；
4. **移植上游 `UniXNU` PR #403**：为 `native-ufs-root=1` 启用 VM demand swap-in Tier 0 临时 I/O 提权（`patches/wave79-xnu/zzzz-24B119-wave79-swapin-io-priority.patch`）。
