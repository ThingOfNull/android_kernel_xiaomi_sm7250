# 调试纪实：7.3 基线"突然不开机"是怎么查清的（2026-11-23 凌晨）

> 记录者：Claude（Opus 5.5）。和用户一起，从 01:40 到 04:10。
> 结论标签：**[实机已验证] / [日志推断] / [未验证]**。

## 0. 起点：一个"昨天还好好的"基线

- 2026-11-20 02:17，用户亲眼确认 `boot-VERIFIED-H2-adb21.img`（7.3.0-rc6 内核）能点亮屏幕、进 Lineage 桌面。
- 2026-11-22 10:30 起，同一镜像（sha256 `4f33889d…` 逐字节不变）"黑绿屏、1 秒回 fastboot"。
- 上一个 agent 的判断：data 分区坏了、boot 分区被刷错了（`254bcc3f…`）、USB 枚举不稳……给了一堆"wipe data / 重刷 vendor"的方案。

**第一条教训：先核对"证据"本身。**
- `254bcc3f…` 是 **128 MB 全 0** 的 sha256——boot 分区就是 erase 状态，并没有被刷错。
- 它当作"H2 能跑"的 `dmesg-H2-gpu-hang-full.log` 其实是 **5.10 recovery 的 dmesg**（`Linux version 5.10.270…`）。
- vendor 分区：从 super 的 LP 元数据算出 vendor 区段，设备上 sha256 = `8234d864…`，与 `vendor-VERIFIED-daily.img` 展开后**完全一致** → vendor 没坏。[实机已验证]

## 1. 第一层：ABL 根本没跳进内核 —— dtbo 分区

现象：`fastboot boot H2` 回 `Booting OKAY`，屏幕黑，fastboot 一直在；再 boot 一次报
`Failed to load/authenticate boot image: Load Error`（ABL 已处于脏状态）。

排查过程：
1. 用户刷回官方 13.0.9 底层（排除 ABL 被改坏）→ 现象不变。
2. 5.10 recovery 镜像照样能 boot → ABL 本身没问题，是"对 7.3 镜像"失败。
3. 解开 ABL（`abl.elf` 里 LZMA 压缩的 FV → LinuxLoader.efi），用 Ghidra 反编译 BootLinux，
   得到内核/ramdisk/DTB 放置规则（内核放在 base+0x80000、DTB/ramdisk 在 KernelSize 末尾）。
   据此推算"7.3 内核太大放不下"——**推算出来的模型被下一个实验否定**（ramdisk 缩到 95 字节仍不跳转）。
4. 转而读 **ABL 自己的日志**：`logfs` 分区是个 FAT，里面 `UefiLog0-4.txt` 记录了 XBL/ABL 每次启动的输出：
   ```
   ApplyOverlay: ufdt apply overlay failed
   Error: Dtb overlay failed
   ```
   ABL 会把 **dtbo 分区**里的 overlay 叠加到镜像 DTB 上；dtbo 里装的是 4.19 Lineage 的 dtbo（与 10-26 构建产物一致），
   叠加到 7.3 DTB 失败 → ABL 放弃启动。
5. `fastboot erase dtbo` → ABL 立即跳转 7.3。[实机已验证]
   官方 A12 dtbo 也同样叠加失败（试过）→ 7.3 必须 dtbo 为空。avicii-mainline（OnePlus Nord 主线）README 也是这么要求的。

**第二条教训：bootloader 有日志就先读日志，别先建模推算。** 反编译花了不少时间，`logfs` 一读就给出了答案。

## 2. 第二层：内核跑起来了，但"随机"死掉

dtbo 擦掉后，H2 有时 27 s 硬复位、有时彻底卡死（watchdog 都没救回来）、有时 ~30 s 复位回 fastboot，
misc 里的 VLOG（内核日志落盘）大多数轮次**根本没有更新**。

一路排除：
- 重编内核（从 H2 Image 里 `extract-ikconfig` 拿到原配置，worktree 精确重建）→ 与原版行为一致，不是重编走样。
- 发现 VLOG 写死了 `"sda11"`：UFS 6 个 LUN 异步扫描，sdX 字母不稳定（recovery 里 `sde11` 是 limits）。
  改为按 GPT 分区名找 misc（commit `a91e81e36`），实机打印 `VLOG: misc label -> sda11 (8:11)`。[实机已验证]
- ramoops：复位后 DDR 那块区域是 `0xffffffff`，不可用。
- 改用 **USB 串口控制台**（`vg.serial=1`，g_serial + U_SERIAL_CONSOLE，不依赖用户态和 UFS）：
  拿到日志，`V73BCB: misc partition not found` 一直重复 → **UFS 根本没探测出来**。
  但 Windows 打开 COM 口要 ~8 s，之前的日志被 8 KiB 缓冲丢掉（`[missed 38566 bytes]`）。
- 把 g_serial 控制台缓冲加大到 1 MiB（commit `a0f26cd57`，仅调试）→ 第一次拿到**完整的失败日志**。

用户中途怀疑"是不是我装干接点模块时没插好"——值得认真对待：
- 用干接点短按音量下/电源各 300 ms，recovery 里 `getevent` 看到成对 DOWN/UP，没有卡键。[实机已验证]
- 这一步排除了"按键被一直按住"，但没有排除排线问题；直到下面的完整日志出来。

## 3. 真凶：电池快满时，移植的充电驱动中断风暴

完整串口日志（`out/claude-diag-1123/serial-h2s5.log`）：
```
QG-K: qg_determine_pon_soc: shutdown times exeeds[360]!
QG-K: qg_determine_pon_soc: using SHUTDOWN_SOC @ PON ocv_uv=4349358uV soc=94
pm7250b_charger: smblib_eval_chg_termination: Couldn't read SOC value, rc=-22   ← 每 ~20 ms 一次
... (之后 UFS 再也没探测，VLOG/BCB 找不到 misc)
```
对比同日早些（SOC 61）的成功轮次：UFS 在 1.03 s 正常探测。
- 一夜充电把电池从 61% 充到 94%（ocv 4.349 V，接近浮充电压）。
- 移植的 vendor SMB5 驱动在近满时 `chg-state-change` 中断每 ~20 ms 触发一次（CHG_TERMINATION_WA，且 QG 尚未就绪），启动流程被拖死。
- 这就解释了"同一镜像昨天能开机、今天不能"：**和电量有关**，不是镜像、不是 vendor、也不是硬件。[日志推断 → 见下一节验证]
- 旧驱动还把快充设为 Step-FCC 4 A，与用户"最低默认速度"的要求不符。

处理（用户拍板方案 A，04:0x）：DT 里禁用 `qcom,qpnp-smb5` 与 `qcom,qpnp-qg`（commit `5e1199f8d`），
不改任何充电参数，PMIC 回到硬件/ABL 默认充电（= fastboot、5.10 recovery 的日常状态）。
用户否决了"软件限充 94%"：只在 7.3 下生效、QG 未就绪时无效、等于适配充电。

## 4. 验证

`boot-H2N1-nochg.img`（H2 DTB 仅改两个 status + H2 内核 + VLOG 修复 + 串口）：
- UFS 0.945 s 探测、`VLOG: misc label -> sda11`、`V73BCB: armed boot-recovery`、1.587 s `Run /init`。
- **用户确认：屏幕点亮，进入 Lineage 设置页**（04:08）。[实机已验证]
- 81 s `V73BEACON: boot signal seen`；~135 s 复位落进 recovery（BCB 生效）——已知的 K5"135 s beacon"（vendor vghb.sh 不发心跳），预期内。
- 该轮带 `vg.serial=1`，g_serial 占用 UDC，所以没有 adb（已知，见记忆 serial-vs-adb-udc）。

## 5. 一路学到的东西（给后来者）

| # | 坑 | 做法 |
|---|---|---|
| 1 | 7.3 镜像 ABL 不跳转 | dtbo 必须 erase；看 `logfs/UefiLog*.txt` |
| 2 | ABL 一次失败后报 Load Error | 先 `fastboot reboot bootloader` 再测 |
| 3 | VLOG 不落盘 | 写死 `sda11` → 按 GPT label 找 misc |
| 4 | 早期串口日志丢 | g_serial 控制台缓冲加大（调试构建） |
| 5 | "同镜像时好时坏" | 先找**会变的状态**（这次是电量），不要先怀疑镜像 |
| 6 | 用户刷官方 flash_all | 会顺带刷 dtbo/misc/metadata/cache（metadata 被清空、boot reason 历史丢失） |
| 7 | 上一个 agent 的"证据" | 逐条复核出处（sha、文件来源、内核版本） |

## 6. 工具（/mnt/i/Android/out/claude-tools）

- `devstate.sh`：adb / fastboot / recovery 三态 1 s 轮询
- `tryboot.sh <img>`：干净重启 ABL → `fastboot boot` → 判断是否跳转 → 等 adb/recovery
- `serlog.ps1`：Windows 侧抓 g_serial COM 口到文件

---

# 第二章：modem 首启"DOG 停滞"是怎么查清的（2026-11-23 05:10–06:50）

现象：modem 起来（`remote processor modem is now up`），只注册 SSCTL(43)+servreg 通知(66) 两个服务，从不向 rmtfs 要 EFS、不向 tqftpserv 要文件，
~65 s 后 `DOG detects stalled initialization`。SSR 自动重启后偶尔能好，大多数轮次不行。十几轮里只有 mp11 首启成功过一次。

## 被实验否定的假设（按顺序）
| 轮次 | 假设 | 结果 |
|---|---|---|
| mp11 | tqftpserv 读写目录 `/data/vendor/tmp/tqftpserv` 不存在 | 补上后首启成功一次——**但 mp12 复测失败**，是巧合 |
| mp12–14 | 时序 / vendor rmt_storage 等先跑一会再停 | 失败 |
| mp15–16 | tqftpserv 进程挂了 | 加了带时间戳的重启包装：它活着，只是 **modem 从没发过请求** |
| mp17–18 | 抓 modem coredump 看卡在哪 | 257 MB 全是 0（modem 区受 XPU 保护，AP 读不到） |
| mp19 | 缺下游的代理 DDR 带宽投票（crypto→EBI） | 无变化 |
| mp20 | modem 起来时 IPA 处于 runtime suspend | 强制上电后无变化 |

## 转折
1. 拿 4.19 官方内核的 dmesg 当参照：modem 出复位后 **0.25 s** 就向 rmt_storage 开 `/boot/modem_fs1`。
   我们这边 modem 注册了 SSCTL，却从来不找 rmtfs → 怀疑它**不知道** rmtfs 的存在（QRTR 名字服务通告丢了）。
2. avicii-mainline 的提交列表里有一条 `HACK: net: qrtr: ns: retry announcing local servers after a remote HELLO`。
3. 用户态验证（mp21）：modem up 2 s 后杀掉并重启 rmtfs、tqftpserv，强制产生新的 NEW_SERVER 广播
   → modem **0.1 s 内**开 EFS，55 个服务，无 DOG。假设成立。
4. 回头 grep：失败轮在 `modem is now up` 同一毫秒都有一行 `failed to announce new service`；唯一成功的 mp11 没有。证据一直在日志里，只是没往这看。

## 根因
7.3 的 af_qrtr 把 HELLO 握手挪到了核心层：本端 HELLO 发出前（`hello_sent=false`），所有非 HELLO 包都以 -EAGAIN 丢弃。
modem 的 HELLO 先到 → ns 立即向它通告本地服务 → 第一个就 -EAGAIN → `announce_servers()` 整批中止。之后再没有人重发，modem 永远等不到 rmtfs。
mp11 碰巧本端 HELLO 先发出去了，所以那一次成功。

## 修复
linux-perpetua（Pixel 5a barbet，同 SM7250，modem 可用）已经修过：HELLO 前的控制包进 `tx_backlog`，HELLO 发出后按序冲刷；ns 遇 -EAGAIN 重试且不整批中止。
移植为 `00ef30180`，镜像 `boot-H2M8-qrtrbacklog.img`。mp22、mp23 两轮：up 后 0.17 s 出现 SMP2P 'ipa'，EFS 打开，TFTP 69 次，57 个服务，无 DOG。[实机已验证]

## 这一章的教训
| # | 教训 |
|---|---|
| 8 | "偶尔成功一次"最危险：先复现再下结论（mp11 的目录修复就是巧合） |
| 9 | 和**已知能用**的系统（4.19 官方内核）逐事件对时序，比猜 modem 内部状态有效 |
| 10 | 失败轮和成功轮的 dmesg 做 diff，第一眼就该看 `err` 级别的一行 |
| 11 | 用户态就能做的因果实验（重新通告）比改内核快一个数量级 |
| 12 | 同 SoC 的其他上游移植（perpetua/avicii）往往已经踩过同一个坑 |
