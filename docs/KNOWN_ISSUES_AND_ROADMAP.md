# 已知问题与后续路线图

## 1. Boot 387 立即修复项（Wave 79 收尾 + Wave 78 Maps 实拍）

1. **iOS 共享系统着色器缓存目录迁移（修复 Boot 386 回归）**
   - **现象**：Boot 386 将共享缓存可写目录建在 `/private/var/tmp/NativeAdrenoMetal.cache`，iOS 启动阶段 `launchd` 的 `dirs_cleaner` 会清空 `/private/var/tmp`，导致可写目录与 `/System/Library/Extensions/NativeAdrenoMetal.cache` 只读挂载点失效（`exists: false`），并伴随 `AegirPoster` 多次重启与 `VM_RES slot_ref=12` 回归。
   - **修复方案**：将可写目录迁移至不受 `dirs_cleaner` 清理的持久化位置 **`/private/var/ngpu/NativeAdrenoMetal.cache`**（uid `501` `mobile`、gid `0`、mode `0755`），并在内核挂载阶段直接以 `MNT_RDONLY` bindfs 映射至 `/System/Library/Extensions/NativeAdrenoMetal.cache`；同时排查 `AegirPoster` 崩溃栈确保 `slot_ref=0`、`MOUNT_FAIL=[0,0x0,0,0]` 与 PvZ `>100 FPS` 零回退。
2. **Wave 78 Apple Maps 实拍收尾**
   - Boot 386 已达成 `CoreLocation` `10.60m`、Safari 实时定位无遮挡成功截图（`12.165m`）与 `sv_dual_freq=18`；Boot 387 将补齐 Apple Maps 脱离冷启动过渡页后的实景地图与蓝点截图验证，完成 Wave 78 + Wave 79 全量 100% 绿灯。
3. **补齐 `vm.swapin_iotier_boost` sysctl 注册可见性**
   - Boot 386 已编入 `vm_swapin_iotier_boost_enabled` 运行时逻辑；Boot 387 将把 `SYSCTL_INT` / `SYSCTL_SCALABLE_COUNTER` 移至无条件编译块，便于用户态直接读取验证。

## 2. 中长期硬件与体验路线图

- **真实硬件 ALS 自动亮度与贴耳熄屏**：打通 ADSP SSC 真实环境光 lux 与近距传感器上报链路，替代合成测试事件。
- **外放通话杂音治理**：为扬声器通话路由补齐独立限幅与 DSP 增益配置。
- **基带挂断 / 飞行模式真实复位**：为 `CBC_RESET_MODEM` 补齐真实 MPSS 复位路径。
- **SM8750 摄像头（CAMSS）适配**：参考上游最新 `UniXNU/QcomCamera`（SM8550）向 SM8750 迁移。
- **NativeMetal Gen8 (Adreno 830) 评估**：持续跟踪上游 `UniXNU/NativeMetal`（当前仅支持 Adreno 740/750），待 Gen8 PM4/IR3 后端成熟后评估替代 `metal2vulkan` + Turnip，进一步消除冷着色器编译开销。
