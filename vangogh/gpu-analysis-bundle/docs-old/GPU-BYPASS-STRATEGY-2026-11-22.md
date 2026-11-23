# GPU Hang 临时策略（2026-11-22 03:10）

## 当前状况

### ✅ 已验证
- 显示工作（能进桌面）
- GPU 初始化成功（DRM msm, A620 @ 625MHz）
- 主线关键修复已有（PDC 序列 + SMMU PRR 禁用）

### ❌ 阻塞问题
- **GPU fence 卡死**（~47s 开始，rptr 固定 2368）
- Launcher RenderThread 崩溃 → 黑屏
- ~120s beacon 复位

### 📊 证据
- logcat 77987 行（完整崩溃过程）
- dmesg（GPU 初始化 + hangcheck 循环）
- 时间线清晰（47s/52s/55s三次 hangcheck → 68s 再次崩溃）

---

## 策略选择

### 🎯 **优先级 1：绕过 GPU，先修 WiFi/Modem**

**理由**：
1. 用户目标是 **GPU + WiFi + Modem 基本可用**
2. GPU 问题复杂（主线 A620 实机可用，但当前 hang）
3. WiFi/Modem 不依赖 GPU 3D
4. 软件渲染可以让系统稳定运行

**方案**：
1. ✅ **保持 CONFIG_DRM_MSM=y**（显示需要 KMS）
2. ✅ **vendor init.rc 强制软件渲染**：
   ```
   setprop debug.egl.hw 0
   setprop ro.kernel.qemu 1
   setprop debug.sf.hw 0
   ```
3. ✅ **测试 WiFi/Modem**
4. 🔄 **并行修 GPU**（深度诊断）

---

## 实施步骤

### Step 1：修改 vendor init.rc（强制软件渲染）

**文件**：`vendor/etc/init/hw/init.qcom.rc` 或 vendor ramdisk

**添加**：
```rc
on boot
    # 强制软件渲染（绕过 GPU hang）
    setprop debug.egl.hw 0
    setprop ro.kernel.qemu 1
    setprop debug.sf.hw 0
    setprop debug.hwui.renderer skiagl
```

**验证**：
```bash
adb shell getprop | grep -E "egl.hw|qemu|sf.hw"
```

### Step 2：部署 WiFi 固件

**脚本**：`/mnt/i/Android/out/mainline-73/deploy-wifi-fw-CORRECTED.sh`

**固件来源**：
- `/tmp/wcnfw/firmware-5.bin` (SHA256: fef6539e...)
- `/tmp/wcnfw/board-2.bin` (SHA256: 867e1010...)

**目标路径**：`/vendor/firmware/ath10k/WCN3990/hw1.0/`

### Step 3：测试 WiFi

**镜像**：`boot-sys-r7-WIFIonly.img`（已打包，DT 只开 wifi=okay）

**验证**：
```bash
dmesg | grep -iE "ath10k|wcn"
ip link | grep wlan
```

### Step 4：测试 Modem

**镜像**：`boot-sys-r7-MPSSonly.img`

**验证**：
```bash
dmesg | grep -iE "modem|mpss|glink"
ls /sys/class/remoteproc/
```

---

## 并行：GPU 深度诊断

### 对比源

1. **picasso 7.3 项目**（`/root/参考项目/project_sm7250-mainline/`）
   - 同 SM7250
   - AI 适配，轻度参考

2. **官方 4.19 kernel**（长期验证）
   - 小米原厂
   - GPU 稳定

3. **kernel.org 主线邮件列表**
   - OnePlus Nord A620 实机可用（vkcube 900 帧）
   - 搜索已知问题

### 检查项

- [ ] GMU firmware 版本对比
- [ ] GPU 时钟/电压配置
- [ ] IOMMU domain 配置
- [ ] A620 PDC 序列细节
- [ ] DRM_MSM_GPU_STATE 调试信息

---

## 下一步命令

```bash
# 1. 修改 vendor（强制软件渲染）
# → 需要重新打包 vendor.img 或修改 ramdisk

# 2. boot 测试镜像
fastboot boot /mnt/i/Android/out/mainline-73/boot-sys-r7-WIFIonly.img

# 3. 检查软件渲染生效
adb shell getprop debug.egl.hw  # 应为 0

# 4. 部署 WiFi 固件
bash /mnt/i/Android/out/mainline-73/deploy-wifi-fw-CORRECTED.sh

# 5. 检查 WiFi
adb shell 'dmesg | grep -iE "ath10k|wcn"'
```

---

生成时间：2026-11-22 03:10
设备状态：fastboot (a828ae2f)
