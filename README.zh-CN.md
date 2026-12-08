# ios-mh2lm

在 LG G8X ThinQ（`mh2lm`，高通 SM8150 / 骁龙 855）上运行 iPhone X / D22AP 的 iOS 16.7.16 用户态。本项目继承 [ios-guacamole](https://github.com/wochgn/ios-guacamole) 与 [ios-sweet](https://github.com/dipa-studio/ios-sweet) 的 XNU 移植工作；它们的机型参数和启动命令不能直接用于 G8X。

截至 **2026-12-08**，可进入桌面、打开应用、使用触摸和三键、调节亮度、实际充电，并已完成连续多轮**息屏显示核心真断电与冷上电重建**。最新实机闭环基线为 **`0203`（`full-source`，`mode7 / PV`，`ADT_DISPCC`）**：时钟与显示电源子系统 **`C0`–`C6` + `C9` + 第一层真实息屏（`L1-1`–`L1-4`，含 `C5-02`/`C5-03`/`C5-08`/`C8-07`/`C9-04`/`C9-05`）** 已全部实机收口，详见 [C9-05 交付边界](docs/clock-plan/C9-05-DELIVERY.md)。当前仍是 CPU 软件渲染。

[English](README.md) · [当前状态](docs/STATUS.md) · [文档索引](docs/README.md) · [有效交接](NOTES.md) · [构建指南](docs/BUILD-GUIDE.md)

## 已有能力与边界

| 模块 | 当前状态 |
|---|---|
| 启动、CPU、存储 | LG ABL → Mu-Silicium UEFI → UniXNU / DarwinBoot → 16 KiB 页 XNU；8核、3 GiB 配置窗口，UFS 上的 HFS+ 根卷 |
| 用户态 | iPhone X iOS 16.7.16（20H392）的 launchd、backboardd、SpringBoard、锁屏、桌面及系统应用；根卷包含移植所需配置调整 |
| 显示 | 1125×2436 用户态画布，裁剪到 1080×2340 面板；`SweetMDSS` 持有自有 A 扫描缓冲并重建 `VIG0→LM0→PP0→INTF1` 管线（含核心 GDSC 断电后的 `DISP_INTF_SEL` 硬件 POR 恢复与 Display RSC v2 初始化重跑）；硬件 RD_PTR 约 60 Hz，CPU 仍约 30 Hz 原地拷贝 |
| 面板、背光与息屏断电 | R66456（`PV`）面板、完整 ON/OFF 表、SDR 色彩、HS 亮度恢复及**第一层真实息屏断电（`0198`–`0203`）**：息屏依次下电面板/DSI PHY、归零 `CN0` 与 `[MM1,MM0]`/`MC0`/`SH0`/`ACV`、关断全部 10/10 显示时钟 branch、`MDP`/`AHB` RCG 切回 XO、停转 `disp_cc_pll1` 入 STANDBY（`C5-08`）、真塌缩 `MDSS Core GDSC (0x3000)` 至 `PWR_ON=0`（`C5-03`）并降档显示 ARC；亮屏严格逆序升 ARC → 真冷上电（`C5-02`）→ 恢复核心时钟并完成硬件 POR 冷重建（`C8-07`） |
| 时钟与 RPMh | 单写者 `IOQcomClockProvider`、`IOQcomGCC`（C2）、`IOQcomDispCC`（C5/C6）、`IOQcomRPMhCC`（C4）、双独立 `IOQcomRSCChannel` 执行器（apps `DRV2`/`INTID 37` + display `DRV0`/`INTID 161`）、`IOQcomRPMhVRM`（`ldoc3`）、`IOQcomRPMhARC`（`cx`/`mx`/`mmcx`）、`IOQcomRPMhBCM`（`CN0`）与 `IOQcomDispBCM`（`[MM1,MM0]`）；已退役的旧直写 display RSC 与 `[MM1,MM0]` 兼容路径已于 `C9-04` 彻底清除（`SweetMDSSCore`/`Clock`/`NoC` 代码直写全清零） |
| 输入、USB | Synaptics TouchComm 触摸、三键、DWC3 CDC-ACM 日志已用 IRQ；触摸总线仍为 GPIO 模拟 I²C，USB 仍为板级 gadget |
| 电池 | `runtime3` 已完成 CC→CV→硬件截止并充满；`0196` 修复 PC 500 mA USB 瞬态 AICL/UV 反复弹窗振荡；0169 温度路由挂接已验，自然温度 IRQ 与冷插座 C-to-C PD 角色排查待继续 |
| 日志、关机 | USB 实时日志、UFS 持久日志环，PSCI 关机/重启；整机深睡尚未完成 |

硬件扫描 60 Hz 不代表 UI 达到 60 fps；首次启动像素、console/panic 及受保护的继承时钟（`GCC_DISP_*`、UFS/USB 时钟、共享 `ldoc3`/`ldoa5`、`disp_cc_pll0`）仍依赖 ABL。整机休眠尚未完成：`SweetCPU` 尚未实现 PSCI `CPU_SUSPEND`，旧外设驱动（`sweet_usb`、`sweet_ufs` 等）尚未接入 IOKit Power Plane suspend，息屏期部分缺硬件用户态守护进程仍在循环拉起。详见 [C9-05 交付边界](docs/clock-plan/C9-05-DELIVERY.md)。

GPU、Wi-Fi、蓝牙、蜂窝、音频、相机等尚无本项目已验收驱动。Setup、激活和安全策略仍是移植环境配置，不能视为完整可用的手机系统；AppleKeyStore/AMFI 等兼容实现不提供原机的数据保护能力。已知问题统一记录在 [BUGS](docs/BUGS.md)。

## 构建与测试

内核使用 **CircleCI**，配置为 [circleci.yml](.github/workflows/circleci.yml)，目标 `machine_config=MH2LM` / `kernel_config=DEVELOPMENT`。用户 push 并下载 kernel/buildtree；agent 核对补丁源码、标记与 SHA 后使用 `tools/mk-mh2lm-event-matrix.sh` 打包 ABI608 测试镜像并回读。具体命令见 [构建指南](docs/BUILD-GUIDE.md)。

boot image 的 kernel 段承载 BootShim + Mu FD + LG DTB，32 MiB FAT16 ramdisk 承载 XNU、ADT 与菜单。当前不是 guacamole 的裸机 shim 路线，也不是早期 FV 内512 KiB载荷路线。ADT 的 iPhone X `/product` 属性仍是用户态图形资源的必要输入；Apple 设备树不入 git。

测试使用用户执行的 `fastboot boot`；已有 UFS/HFS+ 根卷无需随每版内核重建。历史 persist4 与最新 a39 临时镜像分开记录，不能由测试通过推断已经持久刷入。分区写入、sudo、push 和设备操作分工见构建指南。

## 路线与资料

当前正在推进 **`C8` 休眠底座**（`C8-01` 软件 SLEEP 需求 → `C8-02` WAKE 需求 → `C8-04` IOKit Power Plane 接入），随后转入**第二层息屏降功耗**（USB/UFS/触控外设 suspend 与后台空转进程止血）及 **CPU idle / PSCI `CPU_SUSPEND`**；显示后续方向为 F5 surface 直扫等。

| 路径 | 用途 |
|---|---|
| `dxb/xnu/`、[XNU说明](xnu/README.md) | `full-source` 分支完整 XNU 内核源码（MH2LM 驱动位于 `iokit/Kernel/arm/` 与 `bsd/dev/`） |
| `tools/` | 产物核对、ADT、镜像打包、日志及本地 ASan/UBSan 验证套件 |
| `docs/`、`docs/clock-plan/`、`NOTES.md` | 计划、时钟交付清单（`C9-05`）、版本证据与有效交接 |
| `shim/`、[GUACAMOLE](GUACAMOLE.md) | 继承的启动实现和一加硬件参考，不是当前 MH2LM 操作入口 |

设备 dump、备份、序列号、Apple 固件/根卷及生成的 kernel/buildtree 不入 git。本仓库不分发 iOS。感谢 Apple 开源项目、BearSSL、blacktop/darwin-xnu-build、UniXNU、Mu-Silicium、ios-guacamole、ios-sweet 及 LG/Qualcomm 开源硬件参考。
