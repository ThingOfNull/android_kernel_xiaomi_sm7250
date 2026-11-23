---
name: mainline-73-gpu
description: 7.3 主线 GPU 打通（DTS + zap/GMU/SQE 固件入 initramfs，a650 SQE 需 ≥0x95）与 Android 16 图形栈现状：libvulkan 经 ro.hardware.vulkan 在 sphal 加载 turnip，缺 libzstd 会静默回落 stub；turnip 已加载但枚举时 CPU4 卡死（需硬重启）
metadata:
  node_type: memory
  type: project
  originSessionId: 03b9d65a-dac4-413d-8688-9a9fae5e579f
  modified: 2026-11-18T18:22:22.711Z
---

7.3 主线 GPU 与图形栈（2026-11-15 实机验证）：

1. **GPU 已打通（内核侧）**：
   - 板级 DTS `sm7250-xiaomi-vangogh-usbserial.dts` 同时打开
     `&gpucc`、`&gpu_smmu`、`&gpu`、`&gmu`（原来都是 disabled，注释
     “leave for firmware later”）。Image 不变（07649f98…），只改 DTB。
   - 固件必须放 **initramfs**（GPU 在 master bind 时加载，早于 ueventd
     设置 firmware_class path）：`/lib/firmware/qcom/a620_zap.mdt`、
     `a620_zap.b00/.b01/.b02`、`a650_gmu.bin`、`a650_sqe.fw`
     （来源 `/root/vangogh-lineage/out/target/product/vangogh/vendor/firmware/`）。
   - **a650_sqe.fw 版本门槛**：vendor 自带版本 0x93，a6xx 驱动要求
     ≥0x95，报 `a650 SQE ucode is too old. Have version 93 need at least 95`，
     GPU 加载被拒（不是崩溃）。换 linux-firmware 上游 a650_sqe.fw
     （0x112，sha256 c863ceac3a823af215205d7803776bfdc68098c2c2a5d2fd05b4aa77cd336b4b，
     存于 out/mainline-73/firmware/a650_sqe-upstream.fw）后 GMU v2.1.8
     起来，`A620 gfx3d root enabled ... 625000000 Hz`，zap/IFPC 成功。
     **禁止**改内核跳过该版本校验（安全校验，不是探测开关）。
   - GPU 为 DRM component，master bind 时加载；v33 里首次打开
     `/dev/dri/renderD128` 才触发（懒加载/重试）。
   - 遗留：runtime suspend 时 `clk_branch_toggle` WARN "status stuck at
     'off'"（a6xx_gmu_stop → clk_bulk_disable），系统继续运行；TD 待查
     gpucc 时钟 halt/hwcg 配置。

2. **Android 用户态图形栈现状（关键墙）**：系统是 Lineage 23.2/Android 16
   （SDK 36，`/root/vangogh-lineage`），vendor blob 是 MIUI13/Android12。
   - vendor `vendor.qti.hardware.display.composer-service` 在
     `sdm::HWCSession::Init()+1332` SIGSEGV（SDM 需要 vendor SDE 内核接口，
     主线没有）；composer rc 有 `onrestart restart surfaceflinger`。
   - SF 随后 `SkiaGLRenderEngine::chooseEglConfig` abort：
     `no suitable EGLConfig found`（vendor Adreno EGL 需要 `/dev/kgsl-3d0`，
     主线只有 DRM，无 kgsl）。
   - 崩溃连锁：composer 崩→SF restart（surfaceflinger.rc onrestart restart
     zygote）→zygote onrestart restart netd→netd.rc onrestart restart zygote，
     形成 ~5s 互踢循环，system_server 无法稳定。
   - 主线可用组件（树内）：`libEGL_angle`/`libGLESv2_angle` 已构建；
     `external/minigbm` 有 msm backend（DRM_IOCTL_MSM_GEM_NEW）与
     `mapper.minigbm`、`android.hardware.graphics.allocator-service.minigbm`；
     `external/drm_hwcomposer` 有 HWC3 AIDL 服务
     `android.hardware.composer.hwc3-service.drm`。
   - **Mesa turnip/freedreno 有完整源码和 `tu_android.h`，但没有 Android.bp**
     （external/mesa3d 里只有 lavapipe/gfxstream 的 Vulkan targets）。
     要把 GPU 接给 Android，需要自建 turnip Android 构建，
     让 ANGLE(系统 GLES) 走 Vulkan；或为 Mesa GL 设备端构建。
   - **lavapipe 无 Android WSI**（无 VK_KHR_android_surface），ANGLE+
     lavapipe 的纯软件路线不可行；设备端也没有预编译 SwiftShader ICD。
     设备端 EGL 选项只剩 turnip(+ANGLE) 或自建 Mesa GL。

3. **turnip 在 Android 上的加载机制（2026-11-15 实机验证，重要坑）**：
   - Android libvulkan 不是 Khronos ICD loader：`driver.cpp` 用
     `ro.hardware.vulkan`（其次 `ro.board.platform`）拼出
     `vulkan.<值>.so`，经 `android_load_sphal_library()` 在 sphal 命名空间
     加载；`/vendor/etc/vulkan/icd.d/*.json` 无效。vendor build.prop 的值
     决定驱动（system build.prop 未设，vendor 优先）。
   - sphal 搜索路径只有 /odm/lib64、/vendor/lib64(/egl,/hw)；
     `sphal.link.default.shared_libs` 不含 libzstd。stock MIUI vendor 也
     没有 libzstd → turnip 的 NEEDED libzstd 解析失败。
   - **dlopen 失败时 libvulkan 静默使用 stub HAL**：表现为
     `vkCreateInstance=0` + `physical_devices=0`，没有明显报错（logcat 也
     可能被 logd 刷掉）；用 strace 才看到
     `open("/vendor/lib64/libzstd.so")=-1 ENOENT` 后改试 vulkan.lito.so。
   - 修法：vendor build.prop 设 `ro.hardware.vulkan=freedreno`（改 vendor
     分区），并把 Lineage 构建的 libzstd.so 放进 /vendor/lib64。
     镜像 vendor-turnip3.img（sha256 126a5c60…），脚本
     out/mainline-73/make-vendor-turnip3.sh。
   - 修复后 turnip HAL 成功 dlopen/open，`vkCreateInstance=0`；但
     `vkEnumeratePhysicalDevices` 卡死：probe 已 open /dev/dri/renderD128
     并完成 DRM_IOCTL_VERSION 后停滞，CPU4 不再响应 NMI（IRQ 关），
     RCU stall；beacon 562s 触发写 BCB 后也没能完成复位 → 整机卡死，
     adb/fastboot 均不可用，只能长按电源硬重启。下次用后台 probe +
     /proc/<pid>/stack + SysRq-t 抓栈；候选对策：GPU power/control 固定 on、
     先修 a6xx_gmu_stop/clk 路径（TD）。

4. **GPU 首次渲染提交 hang（2026-11-16，未解，当前主墙）**：
   - SF + `debug.renderengine.backend=skiavk` 能初始化 turnip、生成 shader
     cache，但第一次真正渲染提交后 fence 不前进，hangcheck 报 lockup。
   - preemption=1（默认）：hangcheck recover 开始后 <1 s 整机硬复位（串口
     无 panic 文本，疑为 panic 打印未排空）；preemption=0：设备存活但
     recover 报 CP fault，`cx gdsc didn't collapse` 每 5 s 循环。
   - 稳定 fault `iova=0x1093000`（v66 为 0x14000）**是 32 位截断值**：
     SMMU-500 FAR 只有 32 位，真实地址是内核 VM（2^48+offset）里
     `pwrup_reglist` BO（2 页）之后的第一页；fault 出现在 hangcheck 之后，
     很可能是 recover 触发 IFPC/reglist 路径的次生现象，不是 hang 根因。
   - **内建模块参数必须带 `msm.` 前缀**：裸 `enable_preemption=0` 不生效
     （sysfs 仍 -1、nr_rings=4），要写 `msm.enable_preemption=0`。
   - a620 reglist 已按 vendor 5.10 kgsl 移植：
     `a620_ifpc=52`（补 CP_PROTECT 32..47）+ `a620_pwrup=34`
     （去掉多余的 CP_PROTECT(47)/GBIF_PERF*），实机
     `list_offset=104 list_length=172` 与 vendor 一致；hang 仍复现。
   - 长 hangcheck 实验（`/sys/kernel/debug/dri/0/hangcheck_period_ms`）可用于
     延后 recover 抓现场，但需 system_server 稳定（见 ashmem）。
   - 下一步：修 ashmem 让系统进入可交互状态后，用长 hangcheck + SF 首次
     提交抓 devcoredump，判定 hang 是 CP 命令流、CP_PROTECT 还是
     IFPC/GMU 唤醒问题。

5. **2026-11-16 04:00–04:35 结论更新（ashmem/VLOG 已过，hang 收窄）**：
   - **ashmem 已移植**（7.3 无此驱动，Lineage libcutils 走 /dev/ashmem）：
     `drivers/staging/android/ashmem.c`（从 5.10 移植，适配 vma_flags_t /
     vm_flags_clear / mm_get_unmapped_area / shrinker_alloc），
     `CONFIG_ASHMEM=y` 后 system_server 不再崩溃。参考
     [[mainline-73-system-bringup]] 14。
   - **VLOG262 已移植并实机验证**：`drivers/soc/qcom/vangogh-log.c`，
     `CONFIG_VANGOGH_KLOG`，`vangogh.dump=first_ms,interval_ms`，写 misc
     (sda11) 0x10000；复位后 vlog.py 可解析。见
     [[crash-capture-minidump-vlog]]。
   - **hang 与复位**：带 Vulkan 时任意 GPU 提交后 15–34 s 硬复位；
     VLOG 证明无 panic、无 userspace reboot；`panic=0` 仍复位 → 硬件/安全侧
     复位。**不预置 skiavk（无 GPU 提交）时设备稳定存活 92 s+** →
     复位由 GPU 提交触发，且发生在 hangcheck 之前。
   - 排除项：vendor reglist 52/34 已匹配（hang 仍在，preemption=0 也 hang）；
     CP_PROTECT 与 vendor a620 表逐条一致；vendor SQE 0x93（版本号实验）
     行为不变；**不要保留 0x93**（安全门槛），继续用上游 0x112。
   - **IFPC 关闭实验（v79，`msm.a620_ifpc=0` 临时诊断开关）**：设备不再
     硬复位（存活 80 s+），但 GPU 仍 hang；hangcheck 每 ~2 s、recover
     循环且 `cx gdsc didn't collapse`（复位无效）。→ **IFPC 只负责把 hang
     升级为整机复位**，不是 hang 根因。
   - **首个 fault 换成了 CCU 写未映射用户 VA**（28.4 s）：
     `iova=0x10002be00/0x10002c400 dir=WRITE type=TRANSLATION source=CCU`，
     ttbr0=0x12520c000；CP 状态 `rb 00d7/0140，ib1 0x100160000 rem0，
     ib2 0x10013A000 rem0` → IB 已消费完，CCU 写 4 GiB 基址用户页失败。
     这些 fault 无 SS 位，devcoredump 为空。
   - 下一步：hang 前抓 RenderEngine VM 的 gem vmas 与 fault 地址比对
     （是否缺映射/越界），并把 `cx gdsc` 复位失败单独列 TD；
     `msm.a620_ifpc` 开关定稿前移除。

6. **2026-11-16 11:00–12:10 根因定案：GPU 已能正常提交（实机验证）**：
   - `VGFPHYS`（msm_iommu_pagetable_iova_to_phys）证明 fault 地址
     `0x10002be00` 在提交 VM 页表里 **phys=0（完全没映射）**，不是 TLB。
   - 根因 A：`ion_shim` 的 attach sg_table 只填 `sg_dma_address/sg_dma_len`，
     `sg->length=0`、无 page_link；`msm_iommu_pagetable_map()` 按
     `sg->length`/`sg_phys()` 建页表 → 映射为空且返回 0（假成功）。
     修复：`sg_set_page(sgl, pfn_to_page(PHYS_PFN(paddr)), size, 0)`
     （qcom_tzmem 是 dma_alloc_coherent，物理连续、page 有效）。
   - 根因 B：**CONFIG_DMABUF_DEBUG=y** 时 `dma_buf_map_attachment()` 返回
     `dma_buf_wrap_sg_table()` 副本（page_link/length 清零，仅 DMA 视图）。
     实测 `VGMAP ... len0=0 dlen0=0x90000 dma0=0xff700000`。
     修复（保留 DMABUF_DEBUG）：msm_gem_import 在 CPU 视图为空时按
     `sg_dma_address()/sg_dma_len()` 重建 page 数组；
     msm_iommu_pagetable_map 单条 length==0 时回退 DMA 视图。
     两者缺一不可（详见 report §11/§12）。
   - v85 实机：0 次 gpu fault/hangcheck；`/sys/kernel/debug/dri/0/ring`
     `rptr==wptr==284`、fence 前进、rbbm-status 0；GPU 提交/退休正常。
   - 系统墙已转移到 userspace（netd/iptables、PSI、FUSE，见
     [[mainline-73-system-bringup]]）。

相关：[[mainline-73-system-bringup]]、[[mainline-73-display-j9]]、
[[mainline-73-tee-qseecom]]、[[crash-capture-minidump-vlog]]

**Why:** GPU 内核侧已通，卡点转移到 Android 图形用户态；避免重复试错
（lavapipe/SwiftShader/vendor EGL 都不可用）。
**How to apply:** 继续图形时：先做 turnip Android.bp（参考
external/mesa3d/src/gallium/targets/lavapipe/Android.bp），再配
ANGLE ICD、minigbm msm、drm_hwcomposer；每次实机用 vg.stage beacon 回 fastboot。

7. **2026-11-18 深夜：UI 白屏根因=GPU 写 IOVA 0 被判只读（实机 devcoredump 验证）**：
   - 症状：launcher/systemui 渲染若干十秒后 `hangcheck detected gpu lockup rb 0`
     （rptr 冻结），每 2s `cx gdsc didn't collapse`，白屏。
   - 证据：devcoredump（msm devcoredump，ring/BO 为 Adobe ascii85，`z`=零 dword，
     dword 以**大端整数**编码）里 `fault-info: iova=0x0 dir=WRITE
     type=PERMISSION source=UCHE`；ttbr0/PTE 显示 IOVA 0 被只读映射。
   - 根因：sm7250 GFX PRR 寄存器不可用，`msm_iommu.c` 用**只读**零页模拟 PRR；
     而硬件 PRR 会静默丢弃对 NULL 区的写，GPU 运行中确实会写 IOVA 0。
   - 排除：限 GPU max_freq=400MHz 仍 60s 挂死 → 非频率/电压。
   - 修复：零页映射改 `IOMMU_READ|IOMMU_WRITE`（commit `2461b6e3f`）。
     v161 实机跑到 315s hangcheck=0（此前每轮 58–116s 必挂）——初步验证。
   - 遗留 TD-015：真实 fault 后的 `a6xx_recover()`（cx gdsc 折叠失败）仍不可用。

8. **2026-11-19：CP 停顿的寄存器/指令级定位 + vendor 对照（进行中）**：
   - 故障 IB 解码（devcoredump，BO 0x1000D6000，5 dwords）：
     `70460004 / 00000004 / 00004154 / 00000001 / 0000006f` =
     CP_EVENT_WRITE(CACHE_FLUSH_TS) 写 `0x1_0000_4154`（turnip global_bo +
     autotune fence 偏移）。注意 ring 里另有同 opcode 的内核 fence 写
     （目标 memstore 0x1000000000004，control 0x80000004），不要混淆。
   - Mesa 源码：`tu_autotune_on_submit()` **无条件**创建并返回 fence_cs
     （即使 `at->enabled=false` 走 fallback_bypass 也照发），所以这条 5-dword
     IB 每个 submit 都有；禁用 autotune 需要改代码而不能只关开关。
   - 故障寄存器（a6xx_fault_detect_irq VGDBG 实机）：
     `RBBM_STATUS=0x00800007`（CP_BUSY + CP_AHB_BUSY_CX/CP_MASTER +
     GPU_BUSY_IGN_AHB），`RBBM_STATUS3=0`（**无 SMMU stalled-on-fault**）、
     `CP_INTERRUPT_STATUS=0`、`CP_HW_FAULT=0` → CP 的 AHB 事务悬挂，
     无 SMMU fault、无 CP 错误位。
   - **vendor 5.10 KGSL 对照**（`drivers/gpu/msm/adreno_iommu.c`
     `_adreno_iommu_set_pt_v2_a6xx`）：切页表前有 `CP_WAIT_FOR_IDLE`，
     之后 `cp_wait_for_me` + perfctr SRAM init/等待；mainline a6xx 对
     非 a7xx **没有切页表前的 drain**。这是当前最强嫌疑。
   - 新增开关/探针（未验证）：`vangogh.waitidle`（发 CP_WAIT_FOR_IDLE，
     commit `12d72e71c`）、`vangogh.waitfence`（等上一 submit fence，
     `bcb2b8373`）、`vangogh.noreglist`；fault dump 增加 VGSW
     （真实切页表次数、距上次切换 ms、last_seqno/ctx/ring）。
   - 测试链路已修好：vgserial v2 + 禁 vendor USB HAL 后 adb 每轮 ~6-7s
     可用（serial vg），A/B 指标 = uptime 40s 时 hangcheck 数。镜像：
     v173=base+VGSW、v174=waitidle+VGSW、v175=waitfence+VGSW
     （`vangogh.dump=1000,500`）。
   - **2026-11-19 02:04 v173 base 实机一轮：CLEAN**。VLOG262
     （`misc-fail-0218.img`）覆盖 0–68.9s：`hangcheck detected`=0、
     `gpu fault ring`=0；adb 在 ~40s 可用（脚本采样成功，adbd pid 512）。
     该轮 68.9s 是 host adb 请求 `reboot bootloader`（VGEXEC
     ppid_comm=adbd）正常重启，非 GPU 问题。
   - 之前"v173 无 adb"是误判：设备已被 harness 重启进 fastboot，
     而 ABL fastboot 的 USB 偶发不枚举（Windows 0 设备），见
     [[mainline-73-boot-partition-dead]]。

9. **2026-11-19 02:25：ASID 0 vs cbndx+1 —— 当前最强根因假设（待验证）**：
   - 4.19 vendor `arm_smmu_alloc_asid()`：`cfg->asid = cfg->cbndx + 1`（从不分配
     ASID 0，除非 dynamic 才用 idr）。mainline arm-smmu.c:805
     `cfg->asid = cfg->cbndx`（S1）。GPU 固定 cbndx=0
     （`qcom_adreno_smmu_alloc_context_bank`，start=0/count=1）→
     **vendor ASID=1，mainline ASID=0**。
   - mainline `msm_iommu.c` 把 TTBR0 ASID 硬编码 0 传给
     `CP_SMMU_TABLE_UPDATE`；arm-smmu 用 `cfg->asid` 武装 TTBR0/TTBR1 与
     CONTEXTIDR。vendor `CONTEXTIDR = pt->name`（每 pagetable 不同），
     mainline `CP_SMMU_TABLE_UPDATE_2_CONTEXTIDR(0)` 恒 0。
   - 假设：ASID 0 在 Qualcomm SMMU 上不可用于 TTBR0 热切换（vendor 刻意
     +1 避开），导致切页表后 TLB 不失效 → CP 读到旧转换的物理地址 →
     AHB 事务悬挂（status 00800007，无 SMMU fault）。
   - 实验镜像 v176（`boot-sys-r7-v176-safe.img`，sha 前缀 1e6fe4b84daa56ef）：
     cmdline `vangogh.asidoff=1 vangogh.gpuasid=1`；补丁 commit `5128ea9d7`
     已推 GitHub。默认 0 保持 mainline 行为。
   - 已排除：CP_WAIT_FOR_IDLE 前置（v174，FAULT）、ring fence 等待
     （v175，FAULT）；A/B 3 轮/变体数据见 /tmp/gpuab3-gpu2.log。
   - **v176 实测（2026-11-19 02:42）：失败，放弃该路线**。两次独立 boot
     （02:34/02:37 与脚本轮次）均 NO ADB；02:42:58 单独 boot 后 81s 自行回
     fastboot，misc VLOG 哈希与上一版完全相同（无新写入）→ 内核在 VLOG
     dumper 前即异常。ASID+1 影响所有 arm-smmu 客户端（不只 GPU），
     且 GPU cbndx 实际值未验证。补丁保留为开关（默认 0=mainline 行为），
     不再启用。若重启此路线，需先打印 cbndx/pagetable->asid 并用
     `vangogh.asidoff=1` 单开、`vangogh.gpuasid=1` 后开逐步验证。

10. **2026-11-19 03:35 决定性发现：turnip(Vulkan) 提交触发 CP 挂死（实机）**
    - 方法：`/data/local.prop` 写 `debug.renderengine.backend=skiagl` +
      `debug.hwui.renderer=skiagl`（ro.debuggable=1 生效），重启后
      getprop 确认 skiagl（SurfaceFlinger RenderEngine + HWUI 全部走 GL）。
    - 结果：v173 base，uptime 95s **hangcheck=0、gpu fault ring=0**
      （此前 6/8 轮在 26–28s 必 FAULT）。GL 后端下无故障。
    - 含义：故障由 turnip 的 Vulkan 提交触发（autotune CACHE_FLUSH_TS IB，
      地址 0x1_0000_xxxx turnip BO）。驱动页表切换/CP 序列本身在 GL 负载
      下未复现。
    - 注意：debug.* 属性**不能**通过 /system/build.prop 生效（property 服务
      忽略），必须 /data/local.prop（debuggable build）或运行时 setprop。
    - 后续方向：(a) 多轮 GL 统计确认；(b) Mesa/turnip 侧禁用 autotune 或
      修 CACHE_FLUSH_TS 提交；(c) 对比 vendor 5.10 KGSL 对 turnip 的处理。

11. **工具链根治：adb server 队列延迟命令（2026-11-19 03:30）**
    - 现象：client 已退出（WSL timeout 或 PowerShell WaitForExit 成功），但
      adb server 里排队的命令在设备下次 adbd 可用时补发。实测两次：
      42.8s `reboot bootloader`（argc=2）、96.9s `reboot`（argc=1），
      均由 `VGEXEC ppid_comm=adbd` 证实。
    - 根治：每轮操作前 `adb kill-server` + `start-server`；或全部 adb/fastboot
      命令用 PowerShell `Start-Process + WaitForExit + Kill`。
    - 影响：此前多次"NO ADB/启动失败"误判均源于此。
