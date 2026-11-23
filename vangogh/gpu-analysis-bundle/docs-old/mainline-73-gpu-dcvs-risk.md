---
name: mainline-73-gpu-dcvs-risk
description: picasso（同 SM7250）GPU 文档警告 DCVS 降档会触发 fw 重写时钟树、真实 3D 负载未验证；7.3 的 GPU fault 可能与此相关
metadata:
  node_type: memory
  type: project
  originSessionId: 03b9d65a-dac4-413d-8688-9a9fae5e579f
  modified: 2026-11-19T19:56:58.268Z
---

**picasso 文档（/root/vangogh-mainline-73/picasso-docs/2026-10-12-gpu-bringup.md §10、2026-10-16-gpu-full-support.md）关键遗留**：

1. picasso 早期 GPU 只跑 XO 19.2MHz；#82 才恢复 GMU 原生 625MHz + IFPC + ACD/带宽。
2. **“devfreq 降档会触发 fw DCVS 重写时钟树——当前无真实 3D 负载未暴露问题，mesa 阶段需回归验证 quirk 幂等门是否足够”**。
3. **“真实 3D 负载下的 DCVS/带宽/LM 边界仍待验证”**。

**对 vangogh 7.3 的推论（未验证）**：turnip/SurfaceFlinger 是**真实 3D 负载**，会触发未验证的 DCVS 路径 → 可能正是每轮 28–51s CP fault 的触发因素之一。

**可测试实验（设备恢复后）**：
- boot H2 后立即 `echo performance > /sys/class/devfreq/3d00000.gpu/governor`（或 min_freq=max_freq），观察 gpu fault 是否消失/推迟。
- 或临时把 GPU max_freq 降到低档（150/275MHz）观察。
- 若固定频率有效 → DCVS 是触发因素，再决定修 DCVS 还是保留固定频率（功耗代价）。

相关：[[mainline-73-gpu-recover-fail]]、[[compare-against-419-official]]、[[mainline-73-display-working-baseline]]。
