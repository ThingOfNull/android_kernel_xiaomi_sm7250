# GPU/WiFi/Modem 状态报告（2026-11-22 02:47）

## 关键发现

### ✅ GPU 已初始化（DRM 驱动）
**实机验证**（H2 基线，dmesg 完整日志）：

```
[    1.101893] adreno 3d00000.gpu: supply vdd not found, using dummy regulator
[    1.102030] adreno 3d00000.gpu: supply vddcx not found, using dummy regulator
[    1.121642] platform 3d6a000.gmu: Dynamic GPU bandwidth enabled with 13 GMU levels
[    1.122062] msm_dpu ae01000.display-controller: bound 3d00000.gpu (ops a3xx_ops)
[    1.141686] [drm] Initialized msm 1.13.0 for ae01000.display-controller on minor 0
[    1.142130] msm_dpu ae01000.display-controller: [drm:adreno_request_fw] loaded qcom/a650_gmu.bin from new location
[    1.142960] [drm] Loaded GMU firmware v2.1.8
[    1.196220] adreno 3d00000.gpu: A620 gfx3d root enabled by GMU, target 625000000 Hz (cfg=0x101)
[    1.534877] msm_dpu ae01000.display-controller: [drm] fb0: msmdrmfb frame buffer device
```

**设备节点**：
- ✅ `/dev/dri/card0` 存在（DRM 显示）
- ✅ `/dev/dri/renderD128` 存在（GPU 渲染）
- ❌ `/dev/kgsl-3d0` 不存在（**正常**，7.3 主线用 DRM 不用 KGSL）

**固件加载**：
- ✅ `qcom/a650_sqe.fw`（SQE 微码）
- ✅ `qcom/a650_gmu.bin`（GMU 固件 v2.1.8）
- ✅ `qcom/a620_zap.mdt`（TZ 保护内存初始化）

---

## 当前问题

### ❌ 黑屏 + 只显示状态栏
**用户报告**（2026-11-22 02:46）：
- 开机后进桌面（boot_completed=1, 72s）
- ~90s 后黑屏
- 电源键点亮后**只有状态栏显示，桌面内容不显示**
- ~120s beacon 复位进 recovery

**可能原因**：
1. **GPU 渲染故障**（turnip/drm_hwc 初始化后崩溃）
2. **Launcher 崩溃**（com.android.launcher3 退出）
3. **SurfaceFlinger Layer 问题**（状态栏 Layer 正常，桌面 Layer 异常）

**诊断需要**：
- Launcher logcat（检查崩溃）
- SurfaceFlinger dumpsys（检查 Layer 状态）
- GPU dmesg（检查 fault/hang）

---

## 对比分析：H2 vs 交接文档

### 交接文档声称（存疑）
> "H2 + vendor-adb21 实机验证屏幕点亮进桌面（2026-11-20 02:17）"

### 本次实测（2026-11-22 02:40-02:46）
- ✅ 屏幕点亮（用户确认：企鹅 + 光标 → 黑屏 → 开机）
- ✅ 进桌面（用户确认："开机了 进桌面了"）
- ✅ boot_completed=1（72s）
- ✅ SurfaceFlinger (PID 787) + Launcher (PID 1908) 运行
- ❌ **~90s 后黑屏，电源键后只有状态栏**
- ❌ ~120s beacon 复位

**结论**：
- **H2 基线能进桌面，但不稳定**
- **可能在 ~90s 时触发 GPU 问题导致黑屏**
- 交接文档的"可开机"描述**不完整**（未提黑屏问题）

---

## WiFi 状态

### ❌ 未移植
- `wlan0` 不存在
- H2 基线内核（commit `c8fe1ddad`）**早于** WiFi commit（`64db3b74c`）
- 需要构建包含 WiFi 的新内核

---

## 下一步计划

### 优先级 1：修复黑屏（GPU 稳定性）
**方案 A：禁用 GPU 硬件加速（快速验证）**
- 修改 vendor init.rc：`setprop debug.egl.hw 0`
- 或在 boot 镜像 cmdline 加 `nomodeset`
- 目的：排除 GPU 渲染问题

**方案 B：查日志定位根因**
- 下次启动时持续监控 logcat（Launcher/SurfaceFlinger/hwcomposer）
- 抓取黑屏前后的 dmesg（GPU fault）
- 检查 `/sys/fs/pstore/console-ramoops-0`（如可用）

**方案 C：参考 5.10 最终版本**
- 读取 `/mnt/i/Android/5.10-最后文档`（用户建议）
- 对比 5.10 中 GPU 如何修好的

### 优先级 2：WiFi 移植
**依赖**：GPU 稳定后再测试

**步骤**：
1. 基于 `gpu-hang-debug` 分支（HEAD `c074883e6`，含 WiFi commit）
2. 构建新内核
3. 打包 boot 镜像
4. 部署 WiFi 固件（用修正版脚本）
5. 测试 wlan0

---

## 参考优先级（用户指示）

1. **kernel.org 主线邮件列表**（官方上游，最高优先）
2. **4.19 官方内核**（长期验证）
3. **5.10 最后文档**（已修好的部分）
4. picasso 7.3（AI 适配，轻度参考）

---

## 技术债

### TD-NEW-001：H2 黑屏根因
- 症状：~90s 黑屏，电源键后只有状态栏
- 需要：持续监控 + 日志定位

### TD-NEW-002：beacon 自动复位
- H2 基线 `vg.beacon=120` → ~120s 复位
- 日常化需要 disarm（TD-012 已有方案，未实机）

---

生成时间：2026-11-22 02:47
下一步：读取 5.10 最后文档，查看 GPU 修复方案
