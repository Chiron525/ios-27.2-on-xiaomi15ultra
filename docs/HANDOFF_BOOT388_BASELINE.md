# 小米 15 Ultra（`xuanyuan` / SM8750）iOS 27.2 (`24B119`) 金牌基线交接文档 — Boot 388（Wave 78 + Wave 79c）

- **生成时间**：2026-12-21
- **不可破坏最新金牌基线镜像**：`D:\unixnu\work-24B119\phase3-anim-boot388\esp.img`（`134,217,728` 字节，SHA-256：`35e35045d0f5179654ef7aab7fcd1e3ed97c3979d641bc655b33f1be59cc3659`）
- **配套全量复验镜像（同款 Wave 79c 内核与 GPU 插件 + 竖屏防干扰自测）**：`D:\unixnu\work-24B119\phase3-anim-boot389\esp.img`（`134,217,728` 字节，SHA-256：`f0c708f4c2c99c5bf78c521f95b8aca4d5ca50a0bf06519ec0032184a969251c`）
- **配套 Wave 79c Metal 插件（隔离目录）**：`/root/work/xuanyuan-24B119/gpu-24B119-wave79c/NativeAdrenoMetal.bundle`
  - `NativeAdrenoMetal` SHA-256：`8dea7cee17a90f8d498cc846fd2a72ed652bf85020c53e1cef4026d771ca4fc4`（`CSSC=0`）
  - `libvulkan_freedreno.dylib` `CSSC=0`，`runtime=96a6143a781529e5b7ee6b7050b99d16`，`turnip_uuid=59a05b82255c3f5e99c101281ba2c516`（与 1,138 个预编译着色器包 100% 兼容）
- **历史基线保护**：Boot 142–389 全部已发布 `esp.img`、诊断归档、以及 `UniXNU-upstream` / `ref-*` 均严格只读、零修改（`98/98` SHA-256 校验全绿）。
- **开源仓库同步**：`https://github.com/Chiron525/ios-27.2-on-xiaomi15ultra`（`main` 分支，SHA-256 对象格式，纯源码与补丁、零专有固件、零个人敏感信息）。

---

## 1. 本轮核心交付总览（Wave 78 + Wave 79c）

### 1.1 Wave 78 — 真机双/三频 GNSS 定位 + CoreLocation 系统级桥接 + 双应用实机验收
- **SM8750 双/三频硬件开启**：在 `QcomBaseband` / `xuanyuan_gnssd_wave79.m` 中打通 `QMI_LOC_SET_MULTI_BAND_CONFIG_REQ (0x00E0)`（`mb_rc=0, mb_ind=0`）与 `QMI_LOC_SET_TRI_BAND_CONFIG_REQ (0x00E7)`（`tb_rc=0, tb_ind=0`），解析多频星历 TLV（`0x11`/`0x12`/`0x13`）。
- **多星座多频硬件锁定**（Boot 387 室内清洁安装实测）：
  - 信号掩码由单频 `0x2251` 升级为 **`0x926d9`**（开启 GPS L5 + Galileo E5a + BeiDou B1C/B2a + QZSS L5）。
  - 室内实测可见星 **`sv_vis=74`**、跟踪星 **`sv_trk=52`**、双频星 **`sv_dual_freq=17`**，最大载噪比 **`29.4 dB-Hz`**（`max_snr_mdb=29399`），硬件水平精度 **`11.98 m`**（`hacc_mm=11981`）。
  - 严格红线：`fake_coords_injected=false`（严禁伪造坐标）、`lun5_phys_wr=0`（只读零写 LUN5）。
- **系统级 CoreLocation 与双应用实机核验**：
  - **CoreLocation**（`CLLocationManager`）：`ok=true`，室内水平精度 **`14.27 m`**（Boot 387）。
  - **Apple 地图（`com.apple.Maps`）**：Boot 387 与 Boot 389 均在清洁安装后真彩竖屏截图中完整渲染矢量地图、道路、绿地、水系与实时蓝色定位点，无弹窗遮挡（`maps.ok=1`, `full_color=1`）。
  - **Safari 实时定位（`com.apple.mobilesafari` `navigator.geolocation.getCurrentPosition`）**：Boot 387 真彩截图实测通过，精度 **`12.868 m`**（`alt=82.893 m`、`modal_clear=true`），与 CoreLocation 实测偏差仅 **`21.37 m`**（`< 1000 m` 门限）。

### 1.2 Wave 79c — 冷操作严重卡顿彻底根治 + iOS 共享系统着色器缓存实机激活 + GPU 零回退
针对“冷操作严重卡顿、进入后流畅”的问题，结合最新 `UniXNU` 上游源码定位并修复四大根因：

1. **打通 iOS 共享系统着色器缓存（`NativeAdrenoMetal.cache`）**：
   - 根因：上游仅在 `#if TARGET_OS_OSX` 启用共享着色器缓存，且早期尝试路径位于 `backboardd` 沙盒之外（导致目录为空 `file_count=0`），使 iOS 上除 `backboardd` 之外的每个沙盒应用冷启动都需现场同步编译 AIR -> SPIR-V -> Turnip IR3。
   - 修复：
     - 内核补丁 `zzzz-24B119-wave79-system-shader-cache.patch` 在 `backboardd` 自身可写沙盒路径创建 `/private/var/mobile/Library/Caches/com.apple.backboardd/NativeAdrenoMetal.cache`（`uid=501, gid=0, mode=0755`），并在挂载 `/System/Library/Extensions` 之后以 `MNT_RDONLY` `bindfs` 只读绑定到 `/System/Library/Extensions/NativeAdrenoMetal.cache`（`BINDM_FORCE_ROOT` 呈现为 `uid=0, mode=0755`）。
     - 插件 `SharedShaderCache.h` / `NativeAdrenoMetalPlugin.mm` / `CacheExport.h` 将 iOS `kWriterPath` 指向上述可写目录、`kReaderPath` 指向 `/System/Library/Extensions/NativeAdrenoMetal.cache`、`kOwners={0, 88, 501}`，启动即自动以 `0755`/`0644` 解包 1,138 个预编译着色器，并将 `backboardd` 新编译的着色器即时共享给所有应用。
   - 实机验证（连续两轮清洁安装 100% 复现）：
     - **Boot 388**：写入端与只读挂载端均存在 **`1,288` 个着色器文件（`9,066,317` 字节）**，`readable=true`。
     - **Boot 389**：写入端与只读挂载端均存在 **`1,279` 个着色器文件（`8,965,715` 字节）**，`readable=true`。
2. **移植上游 PR #403 内存换入 I/O 提权（`zzzz-24B119-wave79-swapin-io-priority.patch`）**：
   - 将 `vm.swapin_iotier_boost` 与 `vm.swapin_iotier_grants` sysctl 移至无条件编译区并启用，对 `native-ufs-root=1` 换入路径提权；实机确认 `vm.swapin_iotier_boost=1`，UFS 解压耗时 `ufs_inf_ms_end` 由 Boot 387 的 `113,593 ms` 降至 Boot 389 的 **`98,540 ms`**。
3. **优化冷启动 CPUFreq 与 Adreno 830 DCVS 响应（`XuanyuanCpuFreq.cpp` + `A830Dcvs.h`）**：
   - 将触摸提频窗口延长至 `750 ms`，解除冷启动非交互瞬间将 Prime 大核锁死在 `1017.6 MHz` / `d0` 锁死在低频的限制（在温控预算内 `d0` 保持 `2227.2 / 1785.6 MHz`、`d1` 保持 `3513.6 / 2649.6 MHz`）；`A830Dcvs.h` 调整为 `wake=150 ms / touch=650 ms / idle=120 ms`，消除 GPU 32 ms 空闲即跌至 `160 MHz` 造成的冷起顿挫。
4. **根治锁屏壁纸扩展（`*Poster*`）风暴占满 32 GPU 槽位（`NativeAdrenoPublish.h` + `NativeAdrenoPublish.cpp`）**：
   - 根因：高速冷启动后 `PosterBoard` 后台并发拉起 19 个锁屏壁纸扩展（且 `AegirPoster` 在 `-[CAMetalLayer setPixelFormat:]` 连续崩溃 40 次），将 32 槽占至 `31/32`、GPU 内存池占至 `669/768 MiB`，导致前台应用与 PvZ 游戏触发 `MOUNT_FAIL [1,0xe00002d5,32,4]`。
   - 修复：在 `newUserClient()` 及 `mount()` 锁内增加纯整数（`FP_ARITH=0`）准入保护：优雅拒绝 `AegirPoster`，将其他后台 `*Poster*` 扩展（豁免 `PosterBoard` 本体）限流为每类最多 1 个、总计最多 4 个活跃槽位（保障主锁屏壁纸 `MercuryPosterExtension` 正常 GPU 加速），并将 `NativeAdrenoListedSmallKeep16G` 由 `4` 调至 `2`。
   - 实机验证：Boot 388 与 Boot 389 均实现 **`MOUNT_FAIL=[0,0x0,0,0]`、`VM_RES obj_ref=0 span_ref=0 slot_ref=0`、`BO_FAIL=0`**，峰值槽位由 `32` 降至 **`20`（Boot 388）/ `16`（Boot 389）**，**PvZ 恢复至 `100.40 FPS`**，零 Jetsam / 零游戏崩溃！

---

## 2. 跨轮量化对比表（清洁安装 `--wipe-data`）

| 验收维度 | Boot 385（基线） | Boot 387（Wave 78 全绿） | **Boot 388（Wave 79c 金牌）** | Boot 389（Wave 79c 复验） |
|---|---|---|---|---|
| 共享着色器缓存（`/System/Library/Extensions/NativeAdrenoMetal.cache`） | 未启用 | 0（沙盒外） | **`1,288` 文件 / `9.07 MB`** | **`1,279` 文件 / `8.97 MB`** |
| `vm.swapin_iotier_boost` | 无 | `1` | **`1`** | **`1`** |
| `ufs_inf_ms_end` | — | `113,593 ms` | `116,901 ms` | **`98,540 ms`** |
| 120Hz `anim_bench` 三项（FPS） | `98.91 / 113.58 / 112.91` | `104.99 / 113.99 / 109.51` | **`108.42 / 116.15 / 110.84`** | `102.91 / 114.44 / 112.95` |
| 冷开 App 资源库（FPS / >12ms 卡顿） | `89.35 / 43` | — | **`103.53 / 22`** | — |
| App 资源库首滑（FPS / >12ms 卡顿） | `108.71 / 15` | — | **`120.26 / 0`** | — |
| PvZ 游戏帧率（`game_bench_test`） | `102.63 FPS` | 槽满失败 | **`100.40 FPS` (`ok=1`)** | `ok=1` (`bo_reclaimed_ok=1`) |
| GPU 槽位 / 失败（`slot_peak / slot_ref / MOUNT_FAIL / BO_FAIL`） | `18 / 0 / 0 / 0` | `31 / 4 / 4 / 0` | **`20 / 0 / 0 / 0`** | **`16 / 0 / 0 / 0`** |
| 双/三频 GNSS (`sig_mask / sv_dual_freq`) | `0x12259 / 3` | **`0x926d9 / 17`** (`11.98m`) | `0x2259 / 1` (`mb/tb=0`) | `0x2251` (`mb/tb=0`) |
| CoreLocation / Maps / Safari 实时定位 | `CL 28.86m` | **`CL 14.27m / Maps 1 / Safari 12.87m (Δ21.4m)`** | `CL ok / Maps 1` | **`CL ok / Maps 竖屏无遮挡 1`** |
| 蜂窝 5G SA + 通话 + DSDS SIM1 | `complete` | 超时 | **`complete` (`DSDS=True, 5G SA=True, 通话 ok=1`)** | `SIM2->1 切换` |
| Wi-Fi 5G / 2.4G Safari 载入耗时 | `12.18s / 12.19s` | `47.46s / 18.22s` | **`12.16s / 12.15s`** | **`12.16s / 12.15s`** |
| USB-C 原生 Gen2 传输校验 | `49/49` | `49/49 (0.094s)` | **`49/49 (0.047s)`** | **`49/49 (0.031s)`** |
| 控制中心 + 手电筒 + AWDL + 传感器 + AVPlayer + CoreImage | 全绿 | 全绿 | **全绿（`62/62` PPM）** | 全绿 |
| 静态门禁（`FP_ARITH=0`, 双 GPU `CSSC=0`, `lun5_phys_wr=0`, `args<=1023`） | 全绿 | 全绿 | **全绿（`1021/1023`）** | **全绿（`1021/1023`）** |

---

## 3. 关键文件与构建协作规范

### 3.1 核心隔离源码与脚本路径
- Wave 79c GPU 插件源码与构建脚本：`/root/work/xuanyuan-24B119/gpu-24B119-wave79c`、`D:\unixnu\work-24B119\build_gpu_wave79c.py`
- Wave 79c 内核补丁与 Adreno 830 驱动源码：`D:\unixnu\work-24B119\wave79c-boot388-src\`
- Boot 388 构建与自测：`D:\unixnu\work-24B119\build_boot388_wave79c_coldperf.sh`、`D:\unixnu\work-24B119\build_a830_wave79c_boot388.py`、`D:\unixnu\work-24B119\autotest_boot388.m`
- Boot 389 竖屏防干扰自测：`D:\unixnu\work-24B119\build_boot389_wave79c_gold.sh`、`D:\unixnu\work-24B119\autotest_boot389.m`

### 3.2 协作与红线约束（必须持续遵守）
- **Codex 模型分工（按用户要求）**：
  - 纯源码/脚本编辑会话：全新 `gpt-6.2-sol high`（严禁 resume，与构建会话严格分离）。
  - 纯编译/镜像打包会话：全新 **`gpt-6.3-astra medium`**（节省 token，严禁编辑源码或触碰真机）。
- **资产保护**：严禁修改或删除 Boot 142–389 任何已发布 `esp.img`、诊断归档、`UniXNU-upstream`、`ref-*`；任何新改动必须先复制到新隔离目录。
- **核心红线**：简体中文（iOS 保持 `zh-Hans-CN`）、每次必做清洁安装（`--wipe-data`）、严禁伪造 GPS 坐标、严禁注入 `/arm-io/disp0 supports-apt=1`、保持 `lun5_phys_wr=0` / `42/42 FP_ARITH=0` / 双 GPU `CSSC=0` / `unixnu.toml <= 1023` 纯 ASCII / 蜂窝数据仅限 SIM1 / 默认静音 / `BOOT_ENABLE_LIVE_SMS_SEND=0` / 每次安全回泊 Android A（`boot_a: active=True, successful=True, tries=7`、`location_mode=0`）并恢复 `WindowsBT_Discoverable=False`。
- **主机端 USB 探针提示**：运行 `work-bootNNN/host.ps1` 时务必直接在 `pwsh`（PowerShell 7）中调用（避免 Windows PowerShell 5.1 管道编码触发 `descriptorHS.py CM 5`），且 `probe.py` 与 `bt-window.py` 必须用 Windows Python 在 `t=0` 并行启动。
