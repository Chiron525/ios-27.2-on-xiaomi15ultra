# 小米 15 Ultra（`xuanyuan` / SM8750）iOS 27.2 (`24B119`) 金牌基线交接文档 — Boot 394（Wave 80：12 GiB RAM + 2 GiB GPU VRAM 池 + 1.5 GiB UFS 缓存 + 120Hz 打断动画流畅度）

- **生成时间**：2026-12-21
- **不可破坏最新金牌基线镜像**：`phase3-anim-boot394/esp.img`（`134,217,728` 字节，SHA-256：`356365cf718268f84398ca094130518afea8221742e51634a6a70bfa651184b0`，WDT=`840s`，仅本地构建，不入库）
- **同源对照实测镜像（Boot 393，同款 Wave 80 内核与驱动，WDT=`780s`）**：SHA-256：`fdefb1fd0fed9fcd79c67cbaa0c1e88d30ab6303ddd578d1a4e738ab8d55a0aa`
- **ESP 驻留 16 GiB 内存窗口热替换驱动**：`::/EFI/UniXNU/Drivers/DarwinBoot.efi`（`44,032` 字节，SHA-256：`e09223c2bafccb28fce89688f4d9164a611aff15c307f731114dd51aeeb994c5`，无需改动 `boot_b`）
- **开源仓库同步**：`https://github.com/Chiron525/ios-27.2-on-xiaomi15ultra`（`main` 分支，SHA-256 对象格式，纯源码与补丁、零专有固件、零个人敏感信息）。

---

## 1. Wave 80 核心技术突破总览

### 1.1 解锁 12.000 GiB 物理内存（8 GiB → 12 GiB，+50%）
1. **ESP 驻留 `DarwinBoot.efi` 热替换（Boot 391 验证）**：
   - 将 `WindowSize.h` 上限放宽至 `16 GiB`（`0x400000000ULL`），在 `DarwinBoot.c` 中通过 `LocateHandleBuffer` + `ReinstallProtocolInterface` 在不改动 `boot_b` 的前提下由 ESP 内的 `Drivers/DarwinBoot.efi` 热替换旧加载器；在 ADT `/chosen/darwinboot-memory-size` 注入 `0x300000000`（`12.000 GiB`，窗口终址严格低于 Android DT `0xBEC008000` 保留区 `704 MiB`）。
2. **XNU 4 KiB 引导页表扩容（Boot 392 实机启动验证）**：
   - 补丁：`patches/wave80-xnu/zzzz-24B119-wave80-4k-bootstrap-16g.patch`
   - 将 `osfmk/arm/pmap/pmap.h` 中 `BOOTSTRAP_TABLE_SIZE` 由 `ARM_PGBYTES * 20`（`81,920 B`，仅覆盖 8 GiB）扩容至 `ARM_PGBYTES * 40`（`163,840 B`，覆盖至 18 GiB），消除 `start.s:Lbootstrap_tables_exhausted` 自旋。
   - 实机验证（Boot 392 / 393 / 394 连续三轮）：`vm_page_bootstrap: 3067171 free pages, 78557 wired pages`（总计 `3,145,728` 页 = **`12.000 GiB`**），`hw.memsize = 12,884,901,888` 字节。

### 1.2 修复 12 GiB `!ARM_LARGE_MEMORY` KVA 预算，满额启用 2,048 MiB GPU 显存池 + 1,536 MiB UFS 缓存
- 补丁：`patches/wave80-xnu/zzzz-24B119-wave80-12g-kva-budget.patch`
  1. `osfmk/vm/vm_compressor.c`：在 `!ARM_LARGE_MEMORY` 且未显式指定 `vm_compression_limit` 时将压缩池 VA 封顶至 `4 GiB`（回收 `8.0 GiB` KVA）。
  2. `osfmk/kern/zalloc.c`：在 `!ARM_LARGE_MEMORY` 下将 `ZONE_MAP_VA_SIZE` 由 `16 GiB` 调为 `12 GiB`（保持 `ZONE_MAP_MAX = 8 GiB` 不变，回收 `4.0 GiB` KVA）。
  3. `osfmk/vm/vm_kern.c`：`kmem_add_extra_claims()` 将数据段 KVA 按 `5/8` 共享 / `3/8` 私有切分，使 `kmem_data_shared_range` 跃升至约 `6.67 GiB`。
  4. `osfmk/conf/Makefile.arm64`：通过 `*_CWARNFLAGS_ADD += -mgeneral-regs-only` 为全部 5 个重编 XNU C 目标强制整型编译，9/9 目标实测 `FP_ARITH=0`。
- 配套驱动扩容：
  - **GPU 显存池（`NativeAdrenoMemory.cpp` + `xpool=2048`）**：`PoolMaxSlabs=16`、`PoolExtentCapacity=32768`，步进 `{1024, 512, ...}`；实机满额分配 **`2,048 MiB`**，`fell_back=0`（2,523–2,584 次池分配零回退），真实峰值 GPU 显存达 **`1,590 MiB`（Boot 393）/ `1,671 MiB`（Boot 394）**，`MOUNT_FAIL=[0,0x0,0,0]`、`slot_ref=0`、`BO_FAIL=0`。
  - **UFS 缓存（`build_storage_wave80.py` + `xy-ufs-cache=1536`）**：`SystemOS=1536 slots`（`1.5 GiB`）、`OS=384 slots`（`384 MiB`），实机连续两轮均达到 `alloc=1536 afail=0` 与 `alloc=384 afail=0`；全流程 UFS 解压耗时 `ufs_inf_ms_end` 由 Boot 388 的 `116,901 ms` 暴降至 **`65,943 ms`**（**-43.6%**），`ufs_misses_end` 由 `20,848` 降至 **`12,540`**（**-39.9%**）。

### 1.3 完善软件打断动画流畅度（CPUFreq + GPU DCVS + Display 120Hz 异步单调保活）
1. **`NativeLegacyDisplay.cpp`**：原子 CAS 单调截止时间 `xyExtendAnimUntil()` + 无锁 `native_legacy_drr_wake()` 立即延展 `500 ms` 120Hz 窗口并抑制 PSCI 休眠。
2. **`XuanyuanCpuFreq.cpp`**：`80 ms` 防抖可打断触控提频续期、解除单线程场景 `d0` 锁低频并提升 `d1` 响频速度。
3. **`A830Dcvs.h` / `A830Dcvs.cpp`**：`touchBoostKhz=900000`、`lateHoldMs=200`、晚帧 `+2` 档位提频、`effTargetBusy=400` 及更高 `animFloorKhz`。
4. **新增 4 项飞行中软件打断基准（`wave80_interrupt_bench`）**：
   - **Boot 393**：`ok=true`，均 **`98.31 FPS`**（最低 `96.34 FPS`，3 App 极速反跳 `100.88 FPS`，`761` 帧）。
   - **Boot 394**：`ok=true`，均 **`102.95 FPS`**（`settings_to_home 119.61 FPS`，`rapid_3app_bounce 99.91 FPS`，最大围栏等待仅 **`7.89 ms`**，`798` 帧）。

---

## 2. 跨轮量化验收对比（清洁安装 `--wipe-data`）

| 验收维度 | Boot 388（Wave 79c 基线） | **Boot 393（Wave 80 WDT=780）** | **Boot 394（Wave 80 金牌 WDT=840）** |
|---|---|---|---|
| 物理内存 `hw.memsize` | `8.000 GiB` | **`12.000 GiB`** (`3,145,728` 页) | **`12.000 GiB`** (`3,145,728` 页) |
| 清洁开机就绪时间 `ready_uptime` | `108.5 s` | **`100.7 s`** (`-7.8 s`) | **`100.6 s`** (`-7.9 s`) |
| 多 App 切换后空闲内存 / `pageouts` | `73 MiB` / `16,442` | **`968 MiB` (13.2×)** / **`536` (-96.7%)** | **`1,011 MiB` (13.8×)** / **`2,701` (-83.6%)** |
| GPU 显存池 `POOL` / 回退 / 真实峰值 | `768 MiB` / 有回退 / 封顶 | **`2,048 MiB` / `fell_back=0` / 峰值 `1,590 MiB`** | **`2,048 MiB` / `fell_back=0` / 峰值 `1,671 MiB`** |
| GPU 健康（`MOUNT_FAIL / slot_ref / BO_FAIL`） | `[0,0x0,0,0]` / `0` / `0` | **`[0,0x0,0,0]` / `0` / `0`** | **`[0,0x0,0,0]` / `0` / `0`** |
| UFS 缓存（`SystemOS / OS`）与解压总耗时 | `1024 / 256` (`116,901 ms`) | **`1536 / 384 afail=0` (`65,943 ms`, -43.6%)** | **`1536 / 384 afail=0`** |
| 29 项共享 `anim_bench` 平均 / 最低 FPS | `105.51` / `73.25` (`22/29 ≥95`) | **`108.77` / `82.41`** (`27/29 ≥95`) | **`108.64` / `86.88`** (`27/29 ≥95`) |
| 原最卡三项：`multi_exit_photos` / `exit_1` / `warm_open_2` | `73.25` / `74.00` / `87.96` | **`101.87` / `97.18` / `119.66`** | **`101.90` / `108.25` / `120.28`** |
| Wave 80 飞行中打断压测 `wave80_interrupt_bench` | 未引入 | **`ok=true` 均 `98.31 FPS`**（低 `96.34`） | **`ok=true` 均 `102.95 FPS`**（围栏最大 `7.89 ms`） |
| 蜂窝 5G SA + 通话 + DSDS SIM1 + `lun5_phys_wr` | PASS (`lun5=0`) | *(780s 截止线位移跳过)* | **`complete` (`nr_sa=True`, HTTP 200, 通话 `6.94s`, `rat_switch=complete`, `lun5=0`)** |
| Wi-Fi 5G/2.4G + Safari + AWDL 21/21 + 蓝牙/BT音频 | PASS | **PASS** | **PASS** |
| USB-C 原生 Gen2（早/晚双探针 + `49/49` 校验） | PASS | **PASS (`49/49`, `0.032s`)** | **PASS (`49/49`, `0.157s`)** |
| 双/三频 GNSS + Apple 地图 + 零伪造坐标 | PASS (`140m`) | **PASS (`64.8m` CL 定位、竖屏 Maps 全彩、L1+L5 SV、`fake=false`)** | *(蜂窝后 WDT 等待)* |
| 共享着色器缓存 + PvZ 游戏基准 | `1,288` 文件 / `100.40 FPS` | **`1,317` 文件 / `9.43 MB`，PvZ `ok=1`（中位 `8.453ms` = 118.3 FPS）** | *(蜂窝后 WDT 等待)* |
| 自动亮度 / 手电筒 / 传感器 / 马达 / 音频 / 视频 / AVPlayer / CoreImage / UFS AHIT / 息屏 / 充电 | PASS | 暗室 `als=0` 外全绿 | **全部 100% PASS（`sensor_autobrightness_test ok=1` 等全绿）** |
| 静态门禁与稳定性（`panic / trap / CSSC / FP_ARITH / args`） | `0 / 0 / 0 / 0 / 1021` | **`0 / 0 / 0 / 0 (9/9) / 1022`** | **`0 / 0 / 0 / 0 (9/9) / 1022`** |
