# 叮咚 A1（LLSS-A001）AirPlay 2 改造项目笔记

状态总览（2027-01-01）：eMMC 全盘备份完成并校验通过；原厂固件结构已初步摸清；下一步是解出原厂 `/system` 里的驱动模块、WiFi 固件与功放配置，然后搭主线 Linux 的首次启动镜像。

## 1. 目标与需求

- **设备**：叮咚 A1 智能音箱（型号 LLSS-A001），因官方停服已无法使用，希望改造成可用的 AirPlay 2 音箱。
- **功能目标（第一阶段）**：手机/电脑通过 AirPlay 2 推送到 A1 播放，音质优先（原厂 DLNA 实测反应慢、音效差，不作为方案）。
- **约束**：
  - 只通过机身上的 Micro-USB 接口操作（无暴露 UART，不焊接）。
  - 尽量不做硬件改动；如需不可逆操作，必须先有完整备份且验证过恢复路径。
  - 开发与构建可重复（沿用本仓库的 GitHub Actions 产物分支方式）。
- **后续可选**：按键（播放/暂停/音量）、灯效、本地音源等；语音麦克风（2×CX20810）暂不做。

## 2. 硬件事实

| 项目 | 内容 | 来源/状态 |
| --- | --- | --- |
| SoC | 全志 R16 / A33（FEL 上报 `AWUSBFEX soc=00001667(A33)`，平台 `sun8iw5p1`） | 已验证 |
| 内存 | 512 MB DDR3（U-Boot DRAM 456 MHz 可跑） | 待以主线 dmesg 复核 |
| 存储 | eMMC 3,959,422,976 B（7,733,248×512 B 扇区），mmc dev 1 | 已验证 |
| PMIC | AXP223（RSB 0x3a3），DCDC1 供 eMMC 3.0 V | U-Boot DTS + diag 已验证 |
| 音频 | R16 I2S → TAS5731M → 5 个喇叭；原厂内核有 `tipa_reinit.ko` | 已从原厂镜像确认存在；TAS5731M 初始化需从原厂解出 |
| 麦克风 | 2× 科胜讯 CX20810（原厂内核 `i2c_cx20810`） | 原厂内核字符串，暂不做 |
| WiFi/BT | AP6210（2.4 GHz；原厂用 `bcmdhd.ko`，属 Broadcom 系） | 原厂 init 脚本；具体芯片型号与固件/nvram 待解出 |
| 按键/灯 | 原厂有 `sunxi-keyboard.ko`、`/dev/power_led`、`i2c_operator_device` | 待解出引脚 |
| 供电/接口 | 15 V 电源；底部 Micro-USB 仅 OTG 数据（不能供电） | 已知 |

## 3. 已完成的验证与工具链

### 3.1 FEL 与 eMMC 访问（已验证）

- Windows 用 WinUSB 驱动 + `vendor/a1/sunxi-tools-mingw64-530adfa/sunxi-fel.exe`，FEL 设备 `VID_1F3A&PID_EFE8`；每次 FEL 需断电重启。
- U-Boot 由 GitHub Actions 构建：推送 `a1-uboot-build` 分支（改 `a1/uboot/**` 触发），产物推到 `a1-uboot-out` 分支（含 `build-info.txt`、`u-boot-a1_backup*.bin`、`config-*.txt`、`logs/`）。拉取方式：`git ls-remote origin refs/heads/a1-uboot-out` 等新提交 → `git fetch origin refs/heads/a1-uboot-out` → `git show FETCH_HEAD:<file>`。
- 当前可用 U-Boot 配置：`a1_backup_456_defconfig`（DRAM 456 MHz）；补丁 `a1/uboot/sunxi-a1-uboot.patch`；`a1/umass`/`diag` 机制见下。
- 已验证的启动方式：`a1\fel-ums.cmd`（管理员）→ `sunxi-fel -v uboot vendor\a1\uboot\u-boot-a1_backup_456.bin`，bootcmd 为 `ums 0 mmc 1 || ums 0 diag 0`。

### 3.2 关键发现（避免重复踩坑）

- **eMMC 是 mmc dev 1**：`arch/arm/dts/sunxi-u-boot.dtsi` 强制 `mmc1 = &mmc2`，覆盖了板级 DTS 的 `mmc0 = &mmc2`；`mmc 0` 和 `mmc 2` 找不到设备。
- **eMMC 初始化**：CMD1 重试约 50 次才响应；切到 HS 52 MHz 后 CMD8 超时，自动回落 legacy 8-bit 25 MHz 可稳定工作。容量 7,733,248 扇区。
- **只读 UMS 固件**：`f_mass_storage.c` 已打补丁——忽略 START STOP UNIT（否则 Windows 枚举后几秒就卸载）、写入直接拒绝并返回成功、LUN 标只读；`ums_write_sector` 永不落盘。
- **诊断兜底**：`ums 0 diag 0` 暴露 8 MiB 只读 "A1 diag" 盘，内含 U-Boot 侧诊断文本；`a1\read-diag.cmd` / `a1\read-diag.py` 以管理员读取 `\\.\PhysicalDriveN`。diag 文本区的 NUL 处理已在 reader 中修复。
- **Windows 侧怪癖**：
  - UMS 盘在 `Win32_DiskDrive` 里可见（Index 2），但 `Get-Disk` 会隐藏它；`a1/emmc-backup.py` 已改为两者合并枚举。
  - 枚举需要 10–60 s，等待时轮询，不要过早判失败。
  - 读裸盘必须管理员权限（`CreateFileW` 失败 err=5）。
  - WMI 的 `Size/TotalSectors` 是按 CHS 截断的（3,956,359,680），真实容量以 `IOCTL_DISK_GET_LENGTH_INFO` 为准（3,959,422,976）。
- **调试手段教训**：给 `mmc.c` 加 `#define DEBUG` + `CONSOLE_RECORD` 会拖慢初始化并阻塞串口；需要日志时用 `GD_FLG_SILENT` + console record，平时不要带 DEBUG 构建。
- U-Boot 串口（UART0 PB4/PB5）仅存在于 DTS，机身未引出，不要依赖。

### 3.3 全盘备份（已完成，2027-01-01）

- 镜像：`backups/a1-20270101-162619/emmc-full.img`（3,959,422,976 B，7,733,248 扇区）
- SHA256：`6662b3ab01685ef06e93a7d00718981b2c61751d7403be577f7a2927ece64cd1`
- 过程：`a1\backup-emmc.cmd --auto`（管理员）读全盘 420 s（9.0 MiB/s），再回读逐字节比对 412 s 通过；元数据 `backup.json`；结构报告 `inspect.txt`。
- 恢复思路：需要时构建**可写** UMS 固件（放开 `ums_write_sector` 与只读标志），用管理员脚本按偏移写回；未实际演练前，恢复属于"有备份但未验证写回"状态。

## 4. 原厂固件结构（从备份离线解析，阶段 0 初步）

镜像 LBA 起点 → 内容（字节偏移 = LBA×512）：

| 区域 | 偏移 | 大小/说明 | 解析状态 |
| --- | --- | --- | --- |
| boot0 | 0x2000（eGON.BT0 头在 0x2004） | 全志启动头 | 已确认 |
| 引导区 | ~0x1200000–0x1500000（18–21 MiB） | `U-Boot 2011.09-rc1 (Mar 05 2018)` / `sun8iw5p1` 串 | 已确认字符串 |
| boot 镜像 | 0x5400000（84 MiB） | `ANDROID!`：kernel 10,207,384 B @0x40008000；ramdisk 1,306,301 B @0x41000000 gzip | 已解出到 `.work/a1-analyze/` |
| 系统 /system | 0x6400000（LBA 204800） | ext4，inodes 49152，blocks 196608×4K ≈ 805 MB，last mount `/system` | 已识别，待解包 |
| 数据 /data | 0x36400000（LBA 1777664） | ext4，inodes 16384，blocks 65536×4K = 256 MB，last mount `/data` | 已识别，待解包 |
| recovery 镜像 | 0x47400000（1140 MiB） | `ANDROID!`：同 kernel；ramdisk 4,067,827 B | 已解出 |
| 未分配区 | 0x46400000–0x66400000 | ~512 MB，几乎全 0 | 忽略 |
| FAT16 资源盘 | LBA 73728（36 MiB） | label `Volumn`，`bootlogo.bmp`、`fonts*.sft`、电量图、`magic.bin` | 已列出 |
| FAT32 资源盘 | LBA 3350528（0x66400000） | label `Vbox`，TTS/唤醒词 `ivw/*.jet`、铃声 mp3、`res.zip` 等（BPB 声明 3,891,200 扇区） | 已列出 |

- MBR（有 55AA）三项：part1 type 0x0b start 3,350,528 len 4,481,024（声明值超过盘尾，实际按 FAT32 BPB 为准）；part2 type 0x06 start 73,728 len 65,536；part3 type 0x05 start 1 len 3,211,264（异常项）。
- 原厂系统是 **Android 4.x 风格 + Linux 3.4.39（gcc 编译，sun8iw5p1）**，ramdisk 里是 `init.sun8i.rc`、`adbd`、`healthd`、`nand.ko` 等。
- 原厂 init 证据：WiFi 用 `bcmdhd.ko` + `wpa_supplicant`；音频/功放在 `on property:sys.boot_completed=1` 时 `insmod /system/vendor/modules/tipa_reinit.ko`；设备节点有 `/dev/snd/pcmC0D0p`、`/dev/i2c-2`、`/dev/pa_eq`、`/dev/pa_dev`、`/dev/power_led`、`/dev/ivw_key`。
- 原厂 kernel 里可见 `ap6210`、`sunxi-i2s`、`i2c_cx20810`、`ivw_key_*` 等符号；**未见 `tas5731` 直接字样**，功放初始化可能在 `tipa*`/用户态。

**阶段 0 待做**：写一个最小 ext4 只读解析器（或找 ext4 工具）解出 `/system`（重点 `vendor/modules/*.ko`、`etc/wifi`、`firmware`、`bin`/`lib` 里的音频初始化脚本、`build.prop`、`fstab.sun8i`）和 `/data`（wifi 配置、私有分区数据），并解出 kernel 里可能的 DTB/配置；整理出 I2S/I2C 引脚、TAS5731M 地址与初始化序列、AP6210 GPIO/固件文件名/nvram。

## 5. 路线决策（已定）

**主线 U-Boot/SPL + 主线 Linux + Buildroot 最小 rootfs + shairport-sync（AirPlay 2）**

- 理由：R16/A33 的主线支持完整（MMC、AXP223、MUSB OTG gadget、I2S/sun4i-i2s、SDIO WiFi 的 brcmfmac）；板级差异集中在 DTS；构建可放 CI；不依赖已停服的原厂闭源固件。
- 不选现成 R16/Tina 移植：闭源、板级（PMIC/I2S/WiFi GPIO）不同，无 UART 时更难排查。
- **无 UART 调试方案**：Linux 侧启用 USB gadget 串口（g_serial，Windows 侧 COM 口）与 USB 网卡（RNDIS/ECM，SSH）。首次烧录后插 Micro-USB 即可看 dmesg 和交互，后续更新不必反复进 FEL。
- **烧录路径**：FEL 启动 U-Boot → 可写 UMS 或 U-Boot 命令写 eMMC；最终把主线 U-Boot SPL + U-Boot 写入 eMMC，实现脱离 FEL 开机；异常可随时用 FEL/备份回滚。
- 已知技术点：主线 `tas571x` 只支持 TAS5707/5711/5717/5719/5721，不含 TAS5731M；需按原厂做法写极小 codec 驱动或用户态 I2C 初始化 + I2S 通路（`simple-audio-card` + 占位 codec）。

## 6. 阶段计划与验收

### 阶段 0：离线解析原厂固件（进行中）

- [x] 全盘备份与校验
- [x] FAT16/FAT32 分区列出
- [x] 定位并解出原厂 boot/recovery 镜像与 ramdisk 文件清单
- [x] 识别 `/system`、`/data` 为 ext4 及原厂 Android 4.x / Linux 3.4.39
- [ ] 解包 `/system`、`/data`：驱动模块、WiFi 固件/nvram、TAS5731M 初始化、按键/灯、fstab 分区表
- [ ] 提炼硬件映射表（引脚、I2C 地址、GPIO、杜邦/电源时序）
- 验收：得到可直接写进主线 DTS 的板级参数清单与 WiFi 固件文件。

### 阶段 1：首个可调试的 Linux 镜像（待开始）

- 写 `sun8i-a33-a1.dts`（eMMC、PMIC、USB OTG gadget、按键、LED、I2C、I2S→TAS5731M、SDIO WiFi）
- Buildroot 最小 rootfs：busybox、g_serial、g_ether/RNDIS、dnsmasq/sshd、alsa-utils、wpa_supplicant
- CI 构建产物：`Image`、`sun8i-a33-a1.dtb`、rootfs/initramfs、烧写脚本
- 首次上机：用户在 FEL 下运行脚本；系统启动后通过 USB COM/网口拿到 shell
- 验收：COM 口看到完整 dmesg；eMMC、PMIC、I2C 总线扫描到 TAS5731M、WiFi SDIO 可识别。

### 阶段 2：音频与 WiFi 打通（待开始）

- I2S + TAS5731M 初始化，播放测试音；调音量/静音/上下电防噗声
- AP6210 brcmfmac 加载固件+nvram，扫描并连上 2.4 GHz WiFi
- 验收：喇叭稳定出声；设备入网并可 SSH。

### 阶段 3：AirPlay 2 与交互（待开始）

- shairport-sync（AirPlay 2）构建与开机自启；固定主机名/配对
- 按键（播放/暂停/音量/配网）、指示灯（可选）
- 验收：iPhone/Mac 能发现并推送播放；按键可用。

### 阶段 4：独立运行与收尾（待开始）

- 主线 U-Boot SPL + U-Boot 写入 eMMC，脱离 FEL 冷启动
- 固件升级流程、恢复原厂备份的脚本与演练
- 验收：断电重启直接进系统；恢复脚本可将设备还原为备份镜像。

## 7. 仓库文件与命令索引

| 路径 | 用途 |
| --- | --- |
| `a1/uboot/sunxi-a1-uboot.patch` | 主线 U-Boot v2025.10 的 A1 补丁（DTS、只读 UMS、diag、bootcmd=`ums 0 mmc 1 \|\| ums 0 diag 0`） |
| `vendor/a1/uboot/u-boot-a1_backup_456.bin` | 当前 FEL 引导的 U-Boot（DRAM 456 MHz，sha256 `765180b7…`） |
| `a1/fel-ums.cmd` | 管理员运行：检查 FEL 并启动只读 eMMC UMS |
| `a1/emmc-backup.cmd` / `a1/emmc-backup.py` | 管理员运行：整盘读取+校验，输出到 `backups/a1-<stamp>/` |
| `a1/read-diag.cmd` / `a1/read-diag.py` | 管理员运行：读取 diag 8 MiB 盘并保存 `backups/a1-diag.txt` |
| `a1/inspect-emmc.py` | 解析备份的 MBR/eGON 信息 |
| `backups/a1-20270101-162619/` | 原厂 eMMC 全盘镜像 + backup.json + inspect.txt（不入 git） |
| `.work/a1-analyze/` | 从备份抽出的原厂 boot/recovery kernel 与 ramdisk（临时，不入 git） |
| `.github/workflows/build-a1-uboot.yml` | U-Boot CI（产物分支 `a1-uboot-out`） |

常用操作（需用户配合）：

1. 让音箱进 FEL（断电再上电；具体按键方式按现有操作习惯），回复"已进入"。
2. 管理员运行 `a1\fel-ums.cmd` 或后续新脚本（FEL 引导固件）。
3. 等 Windows 枚举（10–60 s），确认盘符/设备后运行对应管理员脚本。

## 8. 风险与待验证清单

- [ ] TAS5731M 的 I2C 初始化序列/寄存器与驱动方案（最大不确定点）
- [ ] AP6210 具体型号（BCM43362/其它）、SDIO 总线与 WiFi 使能 GPIO、固件与 nvram 来源（从 `/system` 提取）
- [ ] 原厂 MBR 异常项与超盘尾声明值不影响我们的新布局（计划重写分区表）
- [ ] 写回 eMMC 的恢复脚本尚未实现/演练；实现时保持"写使能固件仅在管理员脚本中短时使用"
- [ ] eMMC HS 52MHz 不稳定，主线内核需限制在 legacy/25 MHz 或验证更稳模式
- [ ] 无 UART 情况下主线内核早期启动（DRAM/时钟）若失败，只能靠 FEL 重新引导与备份恢复；先做最小镜像，保留 diag
- [ ] 灯控/CX20810 麦克风明确列为后续可选，避免范围蔓延

## 9. 用户配合事项

1. 设备保持断电待命；收到"进 FEL"时上电并告知。
2. 提供 2.4 GHz WiFi 的 SSID/密码（阶段 2 入网用）。
3. 保留 Micro-USB 数据线 + 15 V 电源；需要时以管理员运行 `.cmd`。
4. 阶段 2/3 帮忙听声确认、按机身按键、用 iPhone/Mac 测 AirPlay。

## 10. 变更记录

- 2027-01-01：建立本文档；记录备份完成（sha256 `6662b3ab…`）、原厂分区/Android 4.x/Linux 3.4.39 初判、路线与阶段计划。
