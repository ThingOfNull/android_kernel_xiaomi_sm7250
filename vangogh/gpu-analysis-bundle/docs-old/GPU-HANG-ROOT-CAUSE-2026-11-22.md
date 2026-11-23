# GPU Hang 根因分析（2026-11-22 02:59）

## 执行摘要

**问题**：H2 基线能进桌面，但 ~45-55s 开始 GPU hangcheck 循环，导致 Launcher RenderThread 崩溃，~90s 黑屏，~120s beacon 复位。

**根因**：**GPU 提交的命令卡住**（fence 无法完成），触发 hangcheck → recover 循环，最终用户空间渲染线程 abort。

**关键证据**：logcat 77987 行完整记录（`/mnt/i/Android/logs/logcat-H2-gpu-crash-*.log`）。

---

## 时间线（2026-11-22 02:53 启动）

| 时间 | 事件 | 详情 |
|------|------|------|
| 0s | boot H2 基线 | `boot-VERIFIED-H2-adb21.img` |
| ~40s | adb 可用 | `device` 状态 |
| ~72s | boot_completed=1 | SurfaceFlinger (785) + Launcher (4470) 运行 |
| **47s** | **首次 GPU hangcheck** | `lockup rb 0`, fence 279→280, offending: RenderEngine (SF) |
| **49s** | 第2次 hangcheck | fence 280→281, offending: RenderEngine (SF) |
| **52s** | 第3次 hangcheck | fence 281→286, offending: RenderThread (Launcher PID 4470) |
| **55s** | **Launcher 崩溃** | `Fatal signal 6 (SIGABRT)` in RenderThread PID 4490 |
| 58s | Launcher 重启 | PID 4789 |
| **68s** | Launcher 再次崩溃 | PID 4789 RenderThread abort |
| ~90s | 用户报告黑屏 | 电源键点亮后只有状态栏 |
| ~120s | beacon 复位 | 进 recovery，uptime 重置为 16s |

---

## Kernel 日志（GPU hangcheck 循环）

```
[   47.288] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002: hangcheck detected gpu lockup rb 0!
[   47.288] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002:     completed fence: 279
[   47.288] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002:     submitted fence: 280
[   47.289] E msm_dpu: [drm:recover_worker] *ERROR* 06020002: hangcheck recover!
[   47.289] E msm_dpu: [drm:recover_worker] *ERROR* 06020002: offending task: RenderEngine (/system/bin/surfaceflinger)
[   47.289] I revision: 0 (06020002)
[   47.289] I rb 0    : fence:    280/280
[   47.289] I rptr    : 2368
[   47.289] I rb wptr : 7736

[   49.300] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002: hangcheck detected gpu lockup rb 0!
[   49.300] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002:     completed fence: 280
[   49.300] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002:     submitted fence: 281
[   49.301] E msm_dpu: [drm:recover_worker] *ERROR* 06020002: hangcheck recover!
[   49.301] E msm_dpu: [drm:recover_worker] *ERROR* 06020002: offending task: RenderEngine (/system/bin/surfaceflinger)

[   52.308] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002: hangcheck detected gpu lockup rb 0!
[   52.309] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002:     completed fence: 281
[   52.309] E msm_dpu: [drm:hangcheck_handler] *ERROR* 06020002:     submitted fence: 286
[   52.309] E msm_dpu: [drm:recover_worker] *ERROR* 06020002: hangcheck recover!
[   52.309] E msm_dpu: [drm:recover_worker] *ERROR* 06020002: offending task: RenderThread (com.android.launcher3)
[   52.309] I rb 0    : fence:    282/286
[   52.309] I rptr    : 2368
[   52.309] I rb wptr : 7982
```

**关键特征**：
- `rptr` (read pointer) 固定在 **2368**（GPU 卡在这里，不再消费命令）
- `wptr` (write pointer) 持续增长（7736 → 7771 → 7982）（CPU 继续提交）
- `fence` 差距扩大（280 → 281 → 286）

---

## 用户空间崩溃

### Launcher RenderThread SIGABRT

```
10-25 17:45:55.520  4470  4490 F libc    : Fatal signal 6 (SIGABRT), code -1 (SI_QUEUE) in tid 4490 (RenderThread), pid 4470 (droid.launcher3)
10-25 17:45:55.906   842   878 I ActivityManager: Process com.android.launcher3 (pid 4470) has died: fg  BFGS
10-25 17:45:55.907   842   878 W ActivityManager: Scheduling restart of crashed service com.android.launcher3/com.android.quickstep.TouchInteractionService in 10000ms
```

### SurfaceFlinger present 失败

```
10-25 17:45:47.446   785   785 E SurfaceFlinger: presentAndGetReleaseFences: present failed for display 0: BAD_DISPLAY (2)
```

---

## 根因假设

### 假设 1：GPU 命令执行卡死（最可能）

**证据**：
- `rptr` 固定不动（2368）
- `wptr` 持续增长（CPU 提交命令但 GPU 不消费）
- **无 GPU fault/SMMU fault**（不是内存访问错误）

**可能原因**：
1. **GPU 寄存器配置错误**（时钟/电源/总线）
2. **固件/微码问题**（SQE/GMU）
3. **命令流格式错误**（turnip 生成的命令 GPU 无法执行）
4. **IOMMU 映射问题**（虽然无 SMMU fault，但可能静默卡死）

### 假设 2：Hangcheck 恢复机制失效

**证据**：
- `recover_worker` 被调用
- 但 GPU 从未恢复（`rptr` 始终 2368）

**可能原因**：
- `a6xx_recover()` 路径不完整（与 5.10 TD-015 类似）
- CX gdsc 未 collapse（无法真正复位 GPU）

---

## 对比：5.10 vs 7.3

### 5.10（已修好）
- **问题**：同样有 GPU hangcheck
- **修复**：
  - SMR mask 初始化
  - EARLY_MAP 容忍
  - cont_splash RW 映射
  - DRM_MODE_FLAG_ALL 包含 vendor 位

### 7.3（当前）
- ✅ 显示已工作（进桌面）
- ✅ GPU 初始化成功（DRM msm 1.13.0, A620 625MHz）
- ❌ **GPU 命令执行卡死**（新问题，5.10 文档未提及）

---

## 下一步诊断

### 优先级 1：确认 GPU 是否真的初始化正确

**方法 A：检查 GPU 寄存器状态**
```bash
# 需要 root + CONFIG_DEBUG_FS
adb shell cat /sys/kernel/debug/dri/0/gpu
adb shell cat /sys/kernel/debug/dri/0/gem
```

**方法 B：查看 GPU firmware 加载**
```bash
dmesg | grep -iE "loaded.*firmware|sqe|gmu|zap"
```

**方法 C：检查 IOMMU domain**
```bash
dmesg | grep -iE "iommu.*gpu|smmu.*gpu|domain.*adreno"
```

### 优先级 2：禁用 GPU 硬件加速（验证绕过）

**方法 A：软件渲染**
```bash
# 修改 vendor init.rc 或 system/build.prop
setprop debug.egl.hw 0
setprop ro.kernel.qemu 1
```

**方法 B：DRM fbdev-only**（不用 GPU 3D）
- 内核 cmdline 加 `nomodeset`（禁用 KMS）
- 或修改 DRM 驱动只注册 fbdev（不注册 renderD128）

### 优先级 3：参考 kernel.org 主线邮件列表

**搜索关键词**：
- "SM7250 GPU hang"
- "A620 Adreno hang"
- "msm drm hangcheck"
- "freedreno turnip hang"

---

## 参考 kernel.org 主线（用户要求）

根据用户指示，**优先参考 Linux 官方主线内核的 SM7250 适配邮件列表**，而非 GitHub AI 项目。

**行动**：
1. 搜索 LKML / dri-devel / freedreno 邮件列表
2. 查找 SM7250 / A620 GPU 相关 patch series
3. 对比主线代码与当前内核的差异

---

## 紧急绕过方案（保证基本可用）

如果 GPU 问题短期无法修复，**先禁用 GPU 硬件加速，让系统稳定运行**：

1. **软件渲染**：`setprop debug.egl.hw 0`
2. **测试 WiFi/Modem**（不依赖 GPU）
3. **并行修 GPU**

---

生成时间：2026-11-22 02:59
下一步：搜索 kernel.org 主线 SM7250 GPU 相关邮件/patch
