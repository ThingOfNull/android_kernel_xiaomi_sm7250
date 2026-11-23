# GPU hang / 135s 复位 调查记录（2026-11-20 凌晨）

内核实验分支：`/root/vangogh-mainline-73/source` → `gpu-hang-debug`（起点提交 f8e1a3644）。
规则：不贸然回退；先理解根因，针对性最小改动，每个实验提交并记录。

## 症状

- H2 + vendor-adb21 可进桌面（用户实机确认），但约 135s 整机复位到 recovery（5.10）。
- 曾出现黑屏/黑绿条纹（v17 vendor 组合）、黑屏只剩状态栏+小白条（GPU 卡住时 SystemUI 残帧）。

## 1. watchdog 核查（用户质疑“是不是我们的 watchdog”）

| 机制 | 配置 | 结论 |
|---|---|---|
| dead-man beacon | `vangogh.hb=30`；需 vghb.sh 写 `/proc/vg_heartbeat` | beacon 定时器从未 arm（cmdline 无 `vg.beacon=`）；vendor-adb21 的 vghb.sh 只写一次 `/proc/vg_beacon`（"0"）后退出，**从不写 heartbeat** |
| vg_reboot | `vangogh.reboot=300`，每 CPU 300s 定时器 → do_kernel_restart | 300s，不是 135s |
| APSS WDT | qcom-wdt：`min(max_timeout, 300)` = 300s，"no pings" | 300s，不是 135s |
| watchdogd | 软件 reboot 会留 `VLOG: software reboot requested` | VLOG 无此记录（但 do_kernel_restart 路径也不触发该 notifier） |

**K1 实验（决定性）**：cmdline 去掉 `vangogh.hb=30` 与 `vangogh.reboot=300`（镜像
`boot-sys-r7-K1-nowd.img`），系统仍在 ~135s 复位（up=134 时存活，随后 uptime 归零）。
→ **135s 复位不是我们的 watchdog 参数**。最可能：ABL 武装的 PMIC PON WDT（~128s），
fastboot boot 路径不 disarm；正常从 boot 分区启动会 disarm（7.3 boot 分区当前不可启动，待修）。

## 2. GPU hang 证据（H2 轮，misc VLOG）

```
[51.3s] adreno 3d00000.gpu: [drm:a6xx_irq] *ERROR* gpu fault ring 0 fence 401
        status 00800005 rb 02f8/02f8 ib1 0x103143000/0424 ib2 0x1031E3D28/05d5
VGREG: rbbm3=00000000 cpint=00000000 hwfault=00000000 cpstat1=8000471f sqecntl=00000001
rptr: 704（卡死，多次打印不变）
[129.8s] hangcheck detected gpu lockup rb 0; offending task: RenderEngine (surfaceflinger)
        a6xx_recover *ERROR* cx gdsc didn't collapse
```

- **不是 IOMMU fault**（无 `*** gpu fault: iova=... dir=... source=...`）；hwfault=0。
- 是 **CP 卡住**（status 00800005 + cpstat1=8000471f）；commit 2461b6e3f 修的
  iova=0x0 UCHE WRITE 是另一条 fault，可写 NULL page 已在 H2 内核中。
- 11-19 的 GPU 提交（ASID offset / vendorseq / PDC TCS3）默认**不启用**
  （cmdline 无 `vangogh.asidoff=`/`vangogh.vendorseq`），默认配置下不生效。

## 3. 4.19 官方内核对比（用户指定基线）

| 固件 | 4.19 官方（/vendor/firmware/） | 7.3 initramfs | 差异 |
|---|---|---|---|
| a650_sqe.fw | b4c27420fd6a5c6b… | c863ceac3a823a…（11-16 换入） | **不同** |
| a650_gmu.bin | df79fa8482fcc758… | df79fa8482fcc758… | 相同 |
| a620_zap.* | ec9b9d5a… 等 | ec9b9d5a… 等 | 相同 |

→ 假设：SQE 固件版本差异导致 CP 行为异常。实验 L2：7.3 内核 + 4.19 官方 SQE。

## 4. 实验矩阵

| 镜像 | cmdline | SQE | 结果 |
|---|---|---|---|
| boot-VERIFIED-H2-adb21.img | cmdline-F | 7.3 | 51.3s CP 错误、129.8s hangcheck、135s 复位（可显示基线） |
| boot-sys-r7-K1-nowd.img | 去 hb/reboot | 7.3 | 仍 ~135s 复位（无 GPU 观察） |
| boot-sys-r7-L1-sqe419.img | 污染（ABL 拼入 dtb bootargs：asidoff=1/gpuasid=1/vg.beacon=120） | 4.19 | 变量不纯，弃用 |
| boot-sys-r7-L2-sqe419-clean.img | cmdline-F（dtb bootargs 已 fdtput 统一） | 4.19 | 观察中 |

## 5. 打包注意

- fastboot boot 时 ABL 会把 **dtb 的 /chosen/bootargs** 与 header cmdline 拼接；
  旧 dtb bootargs 会带进 `vangogh.asidoff=1` 等调试参数。
- **打包前必须 `fdtput -t s <dtb> /chosen bootargs "<cmdline>"`** 与 header cmdline 保持一致
  （与 recovery 打包同一条教训）。
- mkbootimg 参数：header v2、pagesize 0x1000、kernel_offset 0x8000、ramdisk_offset 0x3100000、
  tags_offset 0x100、dtb_offset 0x3300000、os_version 16.0.0、os_patch_level 2026-10。

## 6. PMIC WDT 实测排除（2026-11-20 03:11，pmicwd2.ko 实机）

模块 `/root/pmicwd2/`（读 PON 寄存器，compatible `qcom,pm8998-pon`）在 H2 系统 insmod 输出：

```
pon@800 base=0x800 poff1=00 poff2=00 rt_sts=04 s1=1f s2=01 s2ctl=01 s2ctl2=00
PMIC_WD_REASON1_BIT2=0  WD_EN_BIT7=0
```

- **PMIC WDT 未使能**（s2ctl2 BIT7=0）。
- **PON 无复位原因记录**（poff1/poff2=0）→ 不是 PMIC WDT / PS_HOLD / UVLO 复位。
- 135s 复位候选收窄为：PSCI/SCM reset 或 APSS WDT（DT timeout=300，不符）。
- boot 分区实测：原为**全 0 空分区**；写入 H2 后从 boot 分区正常启动（49s 出 adb），但 **PMIC WDT 并未因此 disarm，仍 ~135s 复位**。

## 7. 待做

- 135s 复位：查 PSCI/SCM restart 调用者；或在内核加"复位原因标记"（VLOG panic hook 已在 vangogh-log.c:236，若 panic 应留痕，实际无 panic 记录）。
- GPU：多轮采样 fault 频率 + devcoredump；对比 4.19 kgsl 的 a6xx fault 处理（用户指定 4.19 基线）。

## 8. GPU fault 细节（2026-11-20 03:15 实机，hang_debug=Y）

两次 fault 的寄存器现场：
```
[26.66s] gpu fault ring 0 fence be status 00800007 rb 01cb/01cb ib1 0x10047C000/0005 ib2 0x1001690D8/0000
         VGREG: rbbm3=00000000 cpint=00000000 hwfault=00000000 cpstat1=8200430f sqecntl=00000001
[51.3s]  gpu fault ring 0 fence 401 status 00800005 rb 02f8/02f8 ib1 0x103143000/0424 ib2 0x1031E3D28/05d5
         VGREG: rbbm3=00000000 cpint=00000000 hwfault=00000000 cpstat1=8000471f sqecntl=00000001
```
- rptr == wptr（命令全被读走），但 GPU 卡在 IB1 内部（rem 剩 5 dword / 0x424 dword）。
- hwfault=0、无 SMMU fault 日志 → 不是地址错误，是 CP 在 IB 里等待/执行卡死。
- devcoredump 节点存在（devcd1，failing_device=3d00000.gpu）但 data 为空；已启用 hang_debug=Y，等 hangcheck 时的完整寄存器 dump。

## 9. J2 事故（2026-11-20 03:35）：boot 分区写入无 watchdog 内核导致设备卡死

- 实验目的：验证 v119daily 内核（11-17，GPU 代码更早）是否也有 CP fault。
- 做法：J2 = v119daily 内核 + H2 ramdisk + cmdline-F + `vg.nogserial=1`，`dd` 到 boot 分区后重启。
- 结果：设备启动即卡死，无 adb / 无 fastboot / USB 未枚举 / 无自动复位。
- 根因：v119daily 内核构建于 11-17，**早于** `vangogh.reboot`（11-18 c71458b5e）与 dead-man heartbeat（11-18 4ccbf4b3c），cmdline 里的 `vangogh.hb/reboot` 对该内核无效 → 无 watchdog → 卡死即永久。
- 教训（已写入 memory `boot-partition-write-needs-watchdog`）：写 boot 分区前必须确认目标内核支持 watchdog 参数；实验镜像优先 fastboot boot；每轮后 boot 分区恢复为已验证 H2。
- 恢复（设备回来后执行）：把 `boot-VERIFIED-H2-adb21.img` dd 回 boot 分区（recovery 里 /data 或 H2 里均可）。

## 10. W1/W2（PMIC WDT 内核）实验记录（2026-11-20 09:24-09:36）

### W1 失败（用错 dtb）
- W1 = 新构建 Image（50b51c4b，含 CONFIG_PM8916_WATCHDOG=y）+ **构建的 vangogh-r7.dtb** + H2 ramdisk + cmdline-F。
- dd 到 boot 分区后启动失败落 fastboot（09:28:09）。
- 原因：用了**构建的新 dtb**而非已验证的 h2-dtb（缺 panel/dt 内容）。
- 恢复：fastboot flash boot H2 ✓（09:28:18）。

### W2 失败（DT 节点 + 新内核）
- W2 = 新 Image + **h2-dtb + fdtput 加 pon@800/watchdog**（fdtget 确认节点存在）+ H2 ramdisk + cmdline-F。
- dd 后 09:30:01 曾短暂 adb（uname 7.3），但 `/proc/config.gz` 显示 **PM8916_WATCHDOG=m**（与 Image 内嵌 y 矛盾——疑为跑回了 H2 内核），随后设备无响应（09:33 起 6 分钟无 adb/fastboot）。
- **教训**：dd boot 分区前必须确认恢复路径可达（fastboot/recovery）；dtb 修改与内核构建要分开验证。

### 已验证
- **build-r7/Image（50b51c4b）内嵌 config 确认 CONFIG_PM8916_WATCHDOG=y**，vmlinux 有 pm8916_wdt 符号（内置）。
- **fdtput 的 watchdog 节点在 w2-dtb 中有效**（fdtget 确认）。
- 待查：ABL 是否把 boot image 的 dtb 传给内核（H2 的 DT model 正确但 W2 的 watchdog 节点没出现）。

### 待设备恢复
- 恢复 boot 分区 = H2（fastboot flash 或 recovery dd）。
- 重新验证 PMIC WDT：先 fastboot boot（不落盘）或确认 boot image dtb 传递路径。

## 11. PMIC WDT 模块方案（2026-11-20 11:56-12:05）

**不换内核**的安全方案：`/root/pmicwd3/pmicwd3.ko`（源码在 /root/pmicwd3/pmicwd3.c）
- 通过 platform_bus 找 `qcom,pm8998-pon`，沿用 pmicwd2 已验证的 regmap 路径。
- 写 PON：S1_TIMER=127、S2_TIMER=0、S2_CTL=WARM、S2_CTL2 EN=1（启用 PMIC PON WDT）。
- 内核 workqueue 每 30s 写 PET（喂狗）。
- 模块参数 `nopet=1` 可跳过喂狗做复位验证。

**实机验证（11:56-11:57，H2 系统）**：
- insmod 成功：`pmicwd3: PMIC WDT enabled, timeout 127s, pet every 30000ms`。
- PET 日志正常（57.9s、89.0s，每 ~31s）。
- 之后设备在 H2 的 ~135s 复位窗口重启，未能在重启后立即 insmod nopet=1（H2 启动期间无 adb），nopet 复位验证待设备恢复后重做。

**注意**：PMIC WDT 的复位验证（nopet）预期 127s 后硬复位；与现有 ~135s 复位叠加时，先到者生效。

## 12. PMIC WDT 部署完成（2026-11-20 12:07-12:10，实机验证）

**不改内核、不重建 vendor 的方案**（此前 W1/W2 内核方式均导致设备卡死）：
1. `pmicwd3.ko`：PON WDT（S1=127s、WARM、EN=1）+ 30s PET workqueue；`nopet=1` 测试参数。
2. `adb remount` 后 push 到 `/vendor/lib/modules/`，并 push `/vendor/etc/init/pmicwd3.rc`
   （`on post-fs-data → insmod`）。
3. **overlay 持久**（/mnt/scratch 在 /data）→ 重启后自动加载。

**实机验证**：
- 重启后 dmesg `pmicwd3: PMIC WDT enabled, timeout 127s, pet every 30000ms`
- PET 41.9/72.6/103.3s（每 ~31s），`lsmod` 有 pmicwd3
- 与 `vangogh.reboot=300`、~135s 复位形成多层防护

**结论**：用户要求的"多几层 watchgo"已落地——PMIC PON WDT 是独立于 CPU/中断的硬件复位源，
userspace/内核卡死时 PET 停止，127s 后强制复位。

## 13. GPU 频率实验与 12:29 失联（2026-11-20 12:23-12:40）

**背景**：picasso 文档警告 devfreq 降档会触发 fw DCVS 重写时钟树，真实 3D 负载边界未验证。
假设：turnip/SF 的真实渲染触发未验证的 DCVS 路径 → 每轮 28-51s 的 CP fault。

**devfreq 现状（12:23 实机）**：
- governor：`userspace simple_ondemand`（无 performance）
- min_freq=150000000、max_freq=625000000、cur_freq=625000000
- 通过写 `min_freq=625000000` 成功固定最高频（读回 min=max=cur=625M）

**12:26 轮（对照组观察）**：
- 12:26:05 recovery `adb reboot` → 12:26:07 H2 启动
- **uptime 124s 时 `dmesg | grep -c "gpu fault"` = 0**——与"每轮 28-51s 必现"矛盾！
- SF running、boot_completed=1、gpuservice 每秒重试 stats 服务（未装，属常态）
- 12:28:14（uptime 124s）写入 min_freq=max_freq=625M，读回 CUR=625M
- 12:28:22 左右 ~135s 复位 → 12:28:41 recovery

**12:29 失联**：
- 12:29:03 recovery `adb reboot`
- 至 12:40 设备**完全无 USB 枚举**（Windows 无 Android/ADB/Fastboot/Qualcomm 设备，无未知设备）
- 既无 adb 也无 fastboot，无 135s 复位迹象（recovery 会给 adb）
- **未证实因果**：12:28 的 min_freq 写入（触发了 picasso 警告的 DCVS 路径）可能是诱因；
  也可能是 ABL/recovery-reboot 冷启动偶发（同类偶发曾记录于 fastboot boot 30-40% 失败率）
- 需要用户物理重启（音量下+电源）恢复

**待验证**：
1. 设备恢复后第一轮先做**不写 min_freq 的对照组**（全程记录 fault 时间线）；
2. 再逐轮写 min_freq，观察是否再次复现失联（≥2 次才算因果证据）；
3. 若 min_freq 写入确有风险 → 改走 DT/init 服务在启动早期固定频率（不晚于 SF 启动）。

## 14. 12:29/12:56 两次失联的对照分析（2026-11-20 12:50-13:05）

**时间线**（实机观察）：
| 时间 | 事件 | 结果 |
|---|---|---|
| 12:26:05 | recovery `adb reboot` | H2 正常启动（12:26:07，从 boot 分区） |
| 12:28:14 | H2 写 `min_freq=max_freq=625M` | 12:28:22 135s 复位回 recovery |
| 12:29:03 | recovery `adb reboot` | **无 USB 枚举 20+ 分钟**（用户物理重启） |
| 12:53:xx | 用户长按电源后**出现在 fastboot**（VID_18D1:D00D） | USB 正常 |
| 12:54:01 | `fastboot boot H2` | H2 正常启动（12:54:10） |
| 12:56:31 | H2 135s 复位回 recovery（12:56:42） | 正常 |
| 12:56:52 | recovery `adb reboot` | **再次无 USB 枚举** |

**结论**：
1. **12:29 失联的 min_freq 假说被证伪**：12:56 轮完全没有写 devfreq，同样失联。
   真因指向 **recovery 的 `adb reboot`（warm PSCI reset）路径**：warm reboot 后设备
   不再有 USB 枚举（fastboot 也没有），而冷启动（长按电源 / user 按键）后 fastboot 正常。
2. **H2 从 boot 分区启动与 135s 复位都正常**（12:26、12:56 均验证）。
3. **对照轮 fault 数据缺失**：12:54-12:56 轮尝试监控，`exec > >(tee)` 缓冲丢了采样行；
   复位后 VLOG262 立刻被 recovery 的早期日志覆盖（recovery 1.8s 即写 misc），
   无法事后取上一轮 H2 日志。**后续必须在 H2 内实时采样**（>> 追加文件，不用 tee）。

**工作流修正（后续一律执行）**：
1. 设备进入 fastboot（用户按键：长按电源 10-20s → 音量下+电源）后，用
   `fastboot boot <img>` 启动实验镜像（**不写 boot 分区**）。
2. H2 内只做只读/内存内实验；**禁止在 recovery 里 `adb reboot`**（改用
   `adb reboot bootloader` 之前需先验证 warm reset → fastboot 的 USB 枚举是否正常）。
3. 需要下一轮时，优先请用户按键进 fastboot；再测试 `adb reboot bootloader` 自动化。

**待验证**：
- recovery 里 `adb reboot bootloader` 是否让 warm reset 落到可枚举的 fastboot。
- 若可行，再把 vg_bcb_recovery 的 cmd 改为 `bootonce-bootloader`（ABL 不清除）实现
  135s 复位后自动进 fastboot 的无人值守循环（需先确认 fastboot USB 枚举稳定）。

## 15. fault 复现方法确认 + boot 分区 = N1 镜像（2026-11-20 13:00-13:30 实机）

**核心结论：fault 由「turnip 初始化」触发，可稳定复现。**

### 复现方法（实机验证）
`fastboot boot` 或 boot 分区启动 H2/N1 系统后，在 adb 可用时运行：
```
adb shell vg-vulkan-probe     # 每 1-2s 一次，连续跑
```
- **fault 在 uptime 24-26s 出现**（13:16 轮 24-26s、13:21 轮 26.49s；与 03:15 历史 26.66s 一致）。
- 不跑 probe 的轮次：12:54/13:03（H2）、13:06/13:12（N1）均 **0 fault**（采样到 107-135s）。
- 触发点：`vkCreateInstance` + `vkEnumeratePhysicalDevices`（turnip 首次建立 GPU 上下文）。

### fault 现场（13:21:47 保存 `dmesg-fault2-*.log`）
```
[26.49s] gpu fault ring 0 fence c5 status 00800007 rb 029c/029c ib1 .../0000 ib2 .../0000
VGREG: rbbm3=0 cpint=0 hwfault=0 cpstat1=8200430e sqecntl=1
VGSW: total=55 ago_ms=20 last_seqno=194 last_ctx=23 last_ring=0
hangcheck recover: offending task: RenderThread (com.android.systemui)
[cx gdsc didn't collapse]  ← 只出现一次
后续：systemui 进程崩溃（crash_dump64），系统继续运行（无每 3s 重试）
```
- **ib1/ib2 剩余为 0**（本次 IB 已执行完，CP 卡在 ring 层面）——与历史 ib1 剩余 0x424 不同。
- 20ms 前刚做过 pagetable switch（VGSW）→ 与「pagetable 切换后 CP 卡死」假设吻合。

### **重大发现：boot 分区里是 N1 镜像，不是 H2**
- 13:06/13:12/13:21 的「boot 分区启动」轮次，内核 cmdline 含
  `vangogh.asidoff=1 vangogh.gpuasid=1`（N1 实验参数），内核 7.3.0-rc6-vangogh-r7+
  #3 Fri Nov 20 01:45:25。
- 12:54/13:03 的 `fastboot boot boot-VERIFIED-H2-adb21.img` 才是真 H2（cmdline-F，无 asidoff）。
- **含义**：之前所有「boot 分区启动」轮次都在跑 N1（ASID 实验），不是基线。

### 待验证（决定下一步方向）
| 实验 | 方法 | 目的 |
|---|---|---|
| H2 + probe | `fastboot boot boot-VERIFIED-H2-adb21.img` 后跑 probe | asidoff/gpuasid 是否 fault 诱因 |
| GMUDIAG1 + probe | `fastboot boot boot-sys-r7-GMUDIAG1.img` | `vangogh.gmuhung=1` 是否让 CX 塌缩成功；VGDBG 打印 rpm 状态 |

### 其他操作事实（本次会话）
- **fastboot 只能用户按键（音量下+电源）进入**：recovery 的 `reboot bootloader`
  实测进 boot 分区；H2 的 `reboot bootloader` → recovery；手动写 BCB
  `bootonce-bootloader` 被 ABL 忽略（仍启动 boot 分区）。
- **`adb kill-server` 可修复部分「失联」**：设备 USB 已枚举（Windows 显示
  Android Composite ADB Interface）但 adb.exe 看不到时，重启 server 即恢复。
- 12:29/12:56 的「无 USB 枚举卡死」仍是偶发启动失败（4 次尝试中 2 次），
  未定位；用户物理重启可恢复。

## 16. 135s 复位来源澄清 + H2 dtb 调试参数（2026-11-20 23:35-23:50 实机）

### 135s 复位 = `vg.beacon=120`（我们的 beacon 定时器）
- H2 镜像（boot-VERIFIED-H2-adb21.img）**dtb 的 bootargs** 含
  `vg.nogserial=1 vg.beacon=120 vangogh.asidoff=1 vangogh.gpuasid=1 ...`
  （header cmdline 是 cmdline-F，两者 ABL 拼接后生效）。
- **启动 → beacon 定时器 120s → 复位到 recovery**，加上启动耗时 ≈ 135s，
  与「~135s 复位」完全吻合。
- **修正 §2/§11 的旧结论**：K1 实验去掉的 `vangogh.hb/reboot`（300s 定时器）而
  **beacon=120 仍在 dtb bootargs 里**，所以「去掉参数仍 135s 复位」不能排除
  我们的 watchdog——**135s 复位就是我们自己的 beacon**。
- 含义：beacon（120s）比 dead-man hb（30s×N）/vg_reboot（300s）/PMIC WDT（127s）
  都先触发，是当前主要复位源。**日常使用时需调整或 disarm**（用户铁律：不可关）。

### H2 启动依赖的两个 dtb 参数
- `vg.nogserial=1`：否则 g_serial 抢 UDC → 无 adb（H2clean 试过，USB 完全无枚举）。
- `vg.beacon=120`：否则无 135s 复位（只剩 300s vg_reboot）。

### asidoff 实验（进行中）
- 23:44 写入 H2clean（单 dtb=cmdline-F，无 asidoff）→ 启动后**无 adb 无复位**：
  证实缺 nogserial/beacon 的两个后果（设备可能活着但 USB gadget 冲突）。
- **H2clean2** 已打包（`boot-sys-r7-H2clean2.img` a0b8ce37）：
  H2 kernel + H2 ramdisk + h2-dtb，bootargs = cmdline-F + `vg.nogserial=1 vg.beacon=120`
  （无 asidoff/gpuasid）。**用途**：asidoff 对照 + probe 触发。
- 预期 300s 后 vg_reboot 复位（若心跳路径正常）；否则需用户长按电源。

## 17. boot 镜像打包教训（2026-11-20 23:50-23:56，H2clean 系列实机）

为做 asidoff 对照，基于 H2 原镜像重建了 4 个变体，前 3 个都启动失败：
| 镜像 | 构造 | 结果 | 根因 |
|---|---|---|---|
| H2clean | kernel 提取 + h2-dtb，bootargs=cmdline-F | fbcon 卡死 | 缺 `ramoops_memreserve`/`lpm_levels.sleep_disabled=1` 等 H2 原参数 |
| H2clean2 | 同上 + nogserial+beacon | 未测（被 H2clean3 取代） | — |
| H2clean3 | bootargs=ORIG(823B) 同时写 header 与 dtb | 启动失败无 USB | **header cmdline 只有 512 字节**，ORIG 823 字节被截断 |
| H2clean4 | header=cmdline-F，kernel 取自 dd 页对齐段（+2040B padding） | 启动失败无 USB | **kernel 段含 padding**，kernel_size=48631808 与原版不符 |
| H2clean5 | header=cmdline-F，kernel 精确 48629768B，dtb=ORIG-no-asidoff | 待验证 | — |

**规则（后续打包必须遵守）**：
1. **header cmdline ≤ 512 字节**（`mkbootimg.py` 不报错但会截断）；长参数放
   **dtb bootargs**（无长度限制，ABL 拼接后生效）。
2. **kernel 段必须精确**：从原镜像按 header 的 `kernel_size` 截取
   （`d[4096:4096+kernel_size]`），**不要**用页对齐后的 dd 段（多出 padding 会
   改变 header、ABL 加载长度不一致）。
3. 基于已验证 H2 镜像做最小改动时，保留其 dtb bootargs 的 `ramoops_memreserve`、
   `lpm_levels.sleep_disabled=1`、`console=ttyGS0` 等全部原参数。
4. `vg.nogserial` 已改为 opt-in（`vg.serial=1` 才绑定 g_serial，见
   drivers/usb/gadget/legacy/serial.c），缺它不会抢 UDC——之前的假设已排除。

## 18. GPU fault 根因假设：多 context 页表切换 + TLB（2026-11-21 00:00-00:15 源码分析）

### 触发链（结合 probe 复现）
1. `vg-vulkan-probe` 的 `vkEnumeratePhysicalDevices` 打开 `/dev/dri/card0`
   → msm 创建**新的 GPU 页表/context（VGSW last_ctx=23）**。
2. 新 context 打开后 **20ms**（VGSW ago_ms=20），systemui RenderThread 的下一次
   提交在页表切换路径上卡死：`status 00800007`（CP_BUSY|AHB_BUSY_CP|AHB_BUSY_CX）、
   rptr==wptr、ib1/ib2 剩余 0、**无 SMMU fault、RBBM_STATUS3=0**。
3. 一切与「页表切换后 in-flight AHB/UCHE 事务用旧页表挂起」一致。

### 源码事实
- `a6xx_set_pagetable()` 在切换时发 `CP_SMMU_TABLE_UPDATE`（TTBR0+ASID）、
  `CP_MEM_WRITE`、`CP_EVENT_WRITE(CACHE_INVALIDATE)`；
  **不做 TLB 全局失效**（`iommu_flush_iotlb_all` 仅在 unmap 路径调用，
  msm_iommu.c:175）。
- 所有 GPU 页表共享**同一个 ASID**（`pagetable->asid = vg_gpu_asid`，默认 0，
  H2 上 =1）；上游注释说明这是为了避免 flush 影响 TTBR1 页表。
- **A620/qsmmu-v500 上多 context 共享 ASID** → 切换 TTBR0 时旧 TLB 条目不失效
  → CP 可能命中陈旧翻译。**这是当前最强的根因假设（未证实）**。

### 修复候选（需新内核镜像 + fastboot boot 验证）
1. `vangogh.waitidle=1`：切换前 `CP_WAIT_FOR_IDLE`（vendor 4.19 行为）——
   用 probe 触发**重测**（此前 M1 测 vendorseq 用的旧触发方式，不可比）。
2. `vangogh.vendorseq=1`：切换前后完整 drain + CACHE 失效——重测。
3. **每页表唯一 ASID**（新方案）：msm_iommu 给每个 pagetable 分配独立 ASID，
   CP 切换时写不同 ASID → TLB 按 ASID 隔离。

### asidoff=1 是启动必需（实机验证）
- 去掉 `vangogh.asidoff=1`（H2clean/H2clean5）→ 启动在 ~1.9s 卡死。
- 机制：cbndx 0 的 ASID 从 1 变 0。**GPU 被 pin 在 cbndx 0，但早期设备（UFS）
  先分配 cbndx 0**，其 ASID 随之下移；vendor bootloader/固件状态要求 ASID=1。
- 结论：**asidoff=1 不能去掉**；如需 GPU ASID 实验，只能改 `vg_gpu_asid`
  的默认值（msm_iommu.c），不能动 arm-smmu 侧。

## 19. 重打包字节级验证（2026-11-21 01:01）

- 用 H2 镜像拆出的精确段（kernel 48,629,768 / ramdisk 1,543,630 /
  dtb 102,558）+ cmdline-F 重新打包 → `boot-sys-r7-H2raw.img`，sha256
  `4f33889d…` 与 `boot-VERIFIED-H2-adb21.img` **逐字节相同**。
- **打包管线可靠**；H2clean6-ok 与 H2 的差异只有 dtb 1 字节 padding
  （offset 96559，0x6f→0x04；两份 dtb 反编译 DTS 完全一致）+ header id。
- 因此 00:59 H2clean6-ok 的 "90s 无 adb" 不能用镜像内容解释，需按
  "引导/USB 枚举偶发"重测；**重测前先在同会话 boot H2 基线做对照**。
- **决定性对照**：01:05:20 `fastboot boot boot-sys-r7-H2raw.img`（字节相同于
  H2 基线），01:06:52 仍 90s 无 adb（BOOT_FAILED）→ 当前设备状态下**基线镜像
  也不能按 90s 窗口判定**；失败归因环境/引导/USB 枚举。判定窗口改为 ≥180s
  （含 ~135s beacon→recovery），并同会话 boot H2 对照。
- 设备状态（01:06:52 之后）：用户要求暂停设备操作；未再做重测。
