# GPU 离线分析包（vangogh / SM7250 / Adreno 620，Linux 7.3）— 只分析，不需要编译

先读 `GPU-PROBLEM-2026-11-23.md`：现象、证据链、已知 recover 失败机制、未验证假设、约束。

| 目录 | 内容 |
|---|---|
| `src-73/` | 当前 7.3 树（分支 h2-debug）中与 GPU 相关的源码原样拷贝：drm/msm adreno、msm_gpu/ringbuffer/devfreq/iommu/gem_submit、arm-smmu、gpucc-sm7250、gdsc、rpmhpd、uapi msm_drm.h、sm7250.dtsi 与板级 dts、内核 .config；`GIT-LOG-gpu-files.txt` 是这些文件的本地提交记录 |
| `src-419-kgsl/` | 4.19 下游原生驱动（实机长期可用）：kgsl/adreno/GMU/HFI/pwrctrl/iommu、msm_kgsl.h、gpucc-lito、gdsc、lito-gpu.dtsi |
| `logs/` | `gpu-sysui-1307.txt`：本次复现的 GPU 卡死与 recover 失败日志；`dmesg-mp23/mp29-full.txt`：同一内核两次完整开机的 dmesg（grep adreno/a6xx/gmu/hangcheck/recover） |
| `docs-old/` | 之前 agent 的 GPU 文档和记忆，**含推断和过时内容，需要核对** |

建议输出：两边在 hang 检测 → GMU 停止 → GX/CX GDSC 塌缩 → 重新上电这条路径上的逐步差异，以及首次 CP fault 的可能原因，附具体文件和行号。
| `vendor-blobs/` | 厂商 Adreno 用户态库（libGLESv2/EGL_adreno、vulkan.adreno、libgsl、libllvm-glnext、adreno_utils）和 GPU 固件（a650_sqe/gmu、a620/a650 zap、a630_sqe），13:50 从手机 /vendor 拉取。用于逆向 kgsl ioctl 用法、对照 turnip 的 msm DRM 接口 |
| `logs/run2/` | 13:50 第二轮（同一镜像 boot-H2M9）：开机 → 关屏 → 5 s → 开屏 → 25 s。**这一轮没有复现**（hangcheck/gdsc 报错 0 次），说明问题是间歇性的。含完整 dmesg、logcat main/crash、getprop、devfreq 状态 |

注意：问题**间歇出现**——13:07 那轮复现了（logs/gpu-sysui-1307.txt），13:50 那轮没复现。
本包没有 GPU devcoredump：系统里 `/sys/class/devcoredump/disabled` 存在，转储被全局关闭，下次需先打开再复现。
