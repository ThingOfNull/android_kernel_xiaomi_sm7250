---
name: mainline-73-gpu-recover-fail
description: 7.3 GPU CP 错误后 recover 失败（cx gdsc 不塌缩）的机制分析；4.19 kgsl 用直接电源控制可恢复
metadata:
  node_type: memory
  type: project
  originSessionId: 03b9d65a-dac4-413d-8688-9a9fae5e579f
  modified: 2026-11-19T19:14:45.093Z
---

**现象（实机 2026-11-20，H2 系统）**：
- GPU CP 错误：`a6xx_irq *ERROR* gpu fault ring 0 fence 401 status 00800005`（51.3s），`cpstat1=8000471f`、`hwfault=0`、rptr 卡 704。
- hangcheck 在 129.8s 触发，`offending task: RenderEngine (surfaceflinger)`。
- recover 每 ~3s 重试一次全部失败：`a6xx_recover *ERROR* cx gdsc didn't collapse`（r1.log 52.4/55.8s…）。系统 CPU 侧仍活（触摸/VLOG 正常），但 GPU 不可用 → 黑屏只剩状态栏。

**机制**（源码推断）：
- `a6xx_recover()` 设 `a6xx_gpu->hung = true`，然后 `dev_pm_genpd_synced_poweroff(gmu->cxpd)` + `pm_runtime_put_sync()`，等 `gmu->pd_gate` 1s。
- GMU 停止依赖 runtime PM → `a6xx_gmu_stop()`（hung 时 `a6xx_gmu_force_off`：撤 RPMh 票、CM3_SYSRESET）。
- `gpu_cx_gdsc`（gpucc-sm7250.c:271，`.gds_hw_ctrl=0x1540`，flags=VOTABLE）在 GMU 仍持票/未停时无法塌缩 → 超时。
- 4.19 kgsl（aod-510/kernel419 drivers/gpu/msm）用 `a6xx_reset()`/`kgsl_pwrctrl_change_state()` 直接电源控制，不依赖 genpd/runtime PM → 能恢复。

**修复候选（未验证）**：在 recover 的 synced_poweroff 前显式 `a6xx_gmu_force_off`；或在 GMU 不响应时绕过 genpd 直接写 GDSCR SW_OVERRIDE。需先加诊断 printk 确认 runtime suspend 是否触发。

相关：[[mainline-73-gpu]]、[[mainline-73-display-working-baseline]]、[[compare-against-419-official]]。
