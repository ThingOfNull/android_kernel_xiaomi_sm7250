# vangogh (SM7250, Adreno 620) Linux 7.3 GPU 问题说明 — 交给离线分析 agent

> 写于 2026-11-23 13:20，分支 `h2-debug`（worktree `/root/vangogh-mainline-73/wt-h2`）。
> 标签：**[实机已验证] / [日志推断] / [源码推断] / [未验证]**。之前 agent 写的 GPU 文档（见 §6）里有推断和过时内容，请当作数据核对后再用，不要直接当结论。

## 1. 用户看到的现象（2026-11-23 实机）
- 首次开机能进 Lineage 桌面，可以操作。
- **关屏以后再按电源键：亮屏延迟很大或者不亮；亮了以后不能滑动解锁。** [实机已验证，用户报告 + 我复现]
- 复现方法：`input keyevent 26`（关屏）→ 4 s → `input keyevent 26`（开屏）。之后 15 s 内 `dumpsys display` 一直是 `mActualState=OFF`。[实机已验证]
- 注意：测试镜像带 `vangogh.reboot=300` 硬截止，开机满 300 s 会强制复位并黑屏回 fastboot。这条与 GPU 无关，分析日志时不要混淆。

## 2. 证据链 [实机已验证]
原始日志：`/mnt/i/Android/out/claude-diag-1123/gpu-sysui-1307.txt`
```
[177.82] adreno 3d00000.gpu: [drm:a6xx_recover] *ERROR* cx gdsc didn't collapse
[179.78] msm_dpu ...: [drm:hangcheck_handler] *ERROR* 06020002: hangcheck detected gpu lockup rb 0!
[179.78]   completed fence: 345   submitted fence: 351
[179.78] [drm:recover_worker] *ERROR* 06020002: hangcheck recover!
[179.78] [drm:recover_worker] *ERROR* 06020002: offending task: RenderThread (com.android.launcher3)
```
用户态（`logcat -b crash`）：
- `com.android.systemui` 每约 13 s 死一次（`ActivityManager: Process com.android.systemui ... has died`，连续 5 次以上）。
- 崩溃原因：`Abort message: 'VK_ERROR_DEVICE_LOST (RenderThread): No details: VK_EXT_device_fault not available/enabled.'`
- 同样的崩溃也出现在 launcher3（7 次）、bluetooth、settings。
- `debug.hwui.renderer = skiavk`：HWUI 走 Vulkan（turnip，跑在 msm DRM 上）。

**因果链** [日志推断]：GPU 环卡死 → hangcheck → `a6xx_recover` 失败（cx GDSC 无法塌缩）→ GPU 一直不可用 → turnip 报 `VK_ERROR_DEVICE_LOST` → HWUI abort → SystemUI（含锁屏/Keyguard）反复崩溃 → 亮屏要等 Keyguard 响应，所以延迟大；锁屏界面不存在，所以不能滑动解锁。

**未验证**：为什么"首次开机正常、关屏后才出问题"。假设 A：关屏时 GPU runtime suspend，恢复上电（GMU 重启 / 时钟或带宽恢复）后第一次提交就卡死。假设 B：与关屏无关，GPU 迟早会卡，只是关屏操作恰好暴露。区分方法：开机后不碰屏幕，观察 hangcheck 出现的时间；再对比一次关屏/开屏后的时间。

## 3. 已知的 recover 失败机制（来自 2026-11-20 的分析）[源码推断]
- `a6xx_recover()`（`drivers/gpu/drm/msm/adreno/a6xx_gpu.c:1910`）：设 `hung=true` → `dev_pm_genpd_synced_poweroff(gmu->cxpd)` + `pm_runtime_put_sync()` → 等 `gmu->pd_gate` 1 s → 超时打印 `cx gdsc didn't collapse`（:1968）。
- `gpu_cx_gdsc`（`drivers/clk/qcom/gpucc-sm7250.c:271`，hw_ctrl 0x1540，VOTABLE）：GMU 还在投票或没停下来时，GDSC 塌缩不了。
- 4.19 kgsl 不依赖 genpd / runtime PM，而是用 `a6xx_reset` / `kgsl_pwrctrl_change_state` 直接控制电源，所以能恢复（4.19 官方内核长期稳定）。
- 修复候选 [未验证]：在 synced_poweroff 之前显式调用 `a6xx_gmu_force_off`；或者 GMU 不响应时绕过 genpd，直接操作 GDSCR。
- 另一个疑点 [未验证]：picasso（同 SoC）的文档提醒，DCVS 降频会触发固件重写时钟树，真实 3D 负载下从未验证过。实验方法：把 devfreq 固定成 performance，看 fault 会不会消失或推迟。

**注意：recover 失败只是"挂了以后起不来"。最初为什么会卡死（CP fault 或 hang）是另一个根因，同样需要查。** 之前有过 IOVA 0 只读、ASID 等假设（见 §6），都未定案。

## 4. 给分析 agent 的对比材料（本次已提交）
4.19 原生驱动（下游 Lineage `kernel/xiaomi/sm7250`，commit `6286bb3d9dff`，在 4.19 上实机长期可用）：
`vangogh/reference/kgsl-4.19/`
| 路径 | 内容 | 对照的 7.3 文件 |
|---|---|---|
| `drivers/gpu/msm/adreno_a6xx.c`、`adreno_a6xx_gmu.c`、`kgsl_gmu.c`、`kgsl_hfi.c` | GPU/GMU 启停、reset、HFI | `drivers/gpu/drm/msm/adreno/a6xx_gpu.c`、`a6xx_gmu.c`、`a6xx_hfi.c` |
| `drivers/gpu/msm/kgsl_pwrctrl.c`、`kgsl_pwrscale.c` | 电源状态机、DCVS | `drivers/gpu/drm/msm/msm_gpu_devfreq.c`、a6xx_gmu 的 OPP/投票 |
| `drivers/gpu/msm/adreno.c`、`adreno_dispatch.c`、`adreno_ringbuffer.c` | 提交、hang 检测、fault 恢复 | `msm_gpu.c`（hangcheck/recover_worker）、`msm_ringbuffer.c` |
| `drivers/gpu/msm/kgsl_iommu.c` | SMMU 上下文、ASID、TTBR 切换 | `drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c`、`adreno_gpu.c` 的 pagetable |
| `drivers/clk/qcom/gpucc-lito.c`、`gdsc-regulator.c`、`gdsc.c/.h` | GPU CC 与 GDSC 控制 | `drivers/clk/qcom/gpucc-sm7250.c`、`gdsc.c` |
| `dts/lito-gpu.dtsi` | 下游 GPU/GMU/GDSC/OPP/带宽 DT | `arch/arm64/boot/dts/qcom/sm7250.dtsi` 的 gpu/gmu 节点 |
| `include/uapi/linux/msm_kgsl.h` | kgsl 用户态 ioctl 接口 | `include/uapi/drm/msm_drm.h`（turnip 用的接口） |

接口层面的根本差异：
- **4.19**：vendor Adreno 用户态驱动（`/vendor/lib64/egl/*adreno*`、`hw/vulkan.adreno.so`）→ `/dev/kgsl-3d0`（kgsl ioctl）。
- **7.3**：mesa turnip（Vulkan）→ `/dev/dri/renderD128`（msm DRM ioctl）；HWUI 用 skiavk。vendor blob 在 7.3 上不能用（没有 kgsl）。
- 建议重点：hang/recover 的电源顺序（GMU → GX/CX GDSC → 时钟 → RPMh 票）、fault 后的 SMMU 处理、IFPC/DCVS 策略。两边对照，找出 7.3 上缺了哪一步。

## 5. 当前树的状态（仅供定位）
- 分支 `h2-debug` 最新提交：`8e44538ca`（内核 .config 快照 `vangogh/h2-debug.config`，构建方法见该提交说明）。
- 当前镜像 `/mnt/i/Android/out/mainline-73/boot-H2M9-wifi.img`：modem、WiFi、SIM 都可用，GPU 问题如上。
- 已有的 GPU 相关本地改动：`496626ed0`（VGMAP 刷屏降级）；之前的 GPU 改动见 `git log -- drivers/gpu/drm/msm drivers/iommu`。
- 崩溃取证：VLOG 会把 kmsg 周期写进 misc（偏移 64K）；devcoredump 可以抓 GPU dump（`/sys/class/devcoredump`）。

## 6. 之前的 GPU 文档（需核对）
`/mnt/i/Android/GPU-HANG-DEBUG-2026-11-20.md`、`GPU-HANG-ROOT-CAUSE-2026-11-22.md`、`GPU-BYPASS-STRATEGY-2026-11-22.md`、`GPU-WIFI-STATUS-2026-11-22.md`；
记忆 `mainline-73-gpu`、`mainline-73-gpu-recover-fail`、`mainline-73-gpu-dcvs-risk`。

## 7. 约束（用户要求）
- 禁止为了"表面正常"关掉功能或加隐藏旁路；软件渲染之类的显式开关只能作为临时手段，并且必须记录。
- 保留 watchdog 和 adb；不改电池或充电参数；不刷 abl/xbl 等底层分区。
- 功能对比以 4.19 官方内核为准，不用 5.10。

## 8. 2026-11-24 阶段冻结（用户决定转向 WiFi 等其他设备）

### 已证实 [实机已验证]
- **recover 已修**：分支 `gpu-recover-fix` a4212d903（graceful GMU shutdown → cold restart）。fault 后 11–13 s 内 GPU 重新初始化（`VGREC hw-init-end needs_hw_init=0`），桌面/设置可继续渲染。镜像 `out/mainline-73/boot-H2G12-graceful.img`。
- **首次 fault 规律**：base4 32.5 s、fq1 32.0 s、hw1 32.4 s、ab-hbb-2 44.2 s；base3/cap1 整轮无 fault。均为 RenderThread（前三次 com.android.systemui，ab-hbb-2 为 com.android.launcher3，status 00800005），RBBM_STATUS `00800007`（CP busy + CP/CX AHB master busy），`RBBM_STATUS3=0`（无 SMMU stall），rptr==wptr。
- **恢复后可能再 fault**（fq1：恢复后 26 ms 再次 fault，之后约 11 s 循环，status 变为 `00E01005`），期间 UI ANR。
- **UBWC HBB 14（H6）无效**：分支 `gpu-hbb14` 6f9e0ac9c，`boot-H2G13-hbb14.img`；显示正常，但 ab-hbb-2 仍在 44.2 s fault。
- **150 MHz OPP 只影响卡顿不影响 fault**：simple_ondemand 大部分时间停在 150 MHz → UI 慢（SystemUI 90th 48 ms）；min_freq 提到 275 MHz 后 fault 仍出现。
- devcoredump 可用（`msm.rd_full=1`），hw1 抓到 1 MB dump：`claude-diag-1124/hw1/devcd-1.txt`；解码工具 `out/claude-tools/cmdstream/decode_devcd.py`。
- hwuimacro（skiavk）600 帧 backdropblur 无 fault——单纯 GPU 负载不触发。

### 推断（未证实）
- [推断] dump 中 CP_ROQ 位置推算 SQE 停在 IB1 `CP_EVENT_WRITE PC_CCU_RESOLVE_TS`（event 0x1a, dword `70460004 0000001a 00004000 00000001 00000000`），非报告所说 CACHE_FLUSH_TS。
- [推断] 首次 fault 集中在开机 ~32 s（SystemUI 首批渲染），更像开机流程中某一时刻（DCVS/带宽/时钟迁移）而非负载强度。

### 下一步最有价值的验证（按性价比）
1. H1 动态带宽：去掉 `qcom,gpu-bw-levels-kBps`（回落单级 BW 表，与 avicii 一致），≥3 轮记录首次 fault。
2. H4：cmdline `vangogh.waitidle=1`（已有开关），≥3 轮。
3. H2：`msm.disable_acd=1`，≥3 轮（acd1 只跑了 50 s）。
4. 每次 fault 都抓 devcoredump，比较卡点是否总是 event 0x1a。
工具：`claude-tools/abrun.sh <img> <outdir>`（单轮 A/B），`devcdwatch.sh`。
