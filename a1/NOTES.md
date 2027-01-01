# 叮咚 A1（LLSS-A001）AirPlay 2 改造项目笔记

状态总览（2027-01-01）：eMMC 全盘备份完成并校验通过；阶段 0（原厂固件离线解析）完成；阶段 1 首版镜像已由 CI（`.github/workflows/build-a1-linux.yml`，commit `f8cca1b`）构建成功，产物已取到 `vendor/a1/linux/`，待上机验证 FEL→Linux 首次启动（PA 总线、LED GPIO、LRADC 键值留待上机确认）。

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
| 内存 | 512 MB DDR3（U-Boot DRAM 456 MHz 可跑；原厂 sys_config `dram_clk=504`、`dram_type=3`） | U-Boot 已验证；主线 dmesg 待复核 |
| 存储 | eMMC 3,959,422,976 B（7,733,248×512 B 扇区），mmc dev 1；引脚 SDC2：CLK PC05、CMD PC06、D0–D7 PC08–PC15（AF3），RST PC16 | 已验证 |
| PMIC | AXP223（RSB，PL00 SCK / PL01 SDA；原厂 `[pmu1_para]` 写 `pmu_twi_id=1 addr=52` 属旧式配置）；DCDC1 3.0 V 供 eMMC，DCDC2 1.1 V，DCDC3 1.2 V，ALDO2 2.5 V，ALDO3 3.0 V，DLDO4 3.3 V | U-Boot DTS + diag 已验证；sys_config.h 值见 §4.2 |
| 音频 | R16 I2S0（PB04 BCLK / PB05 LRCK / PB06 DOUT0，PB07 DIN，AF2，SoC 主模式，无 MCLK；16-bit/32-bit 帧）→ TAS5731M（I²C 0x1b，驱动只在 i2c-0 上 probe；PA 控制脚 PH09）→ 5 个喇叭 | sys_config + `i2c_tipa` 反汇编确认（§4.3） |
| WiFi/BT | AP6210（BCM43362 SDIO + BCM20710 BT）；SDIO 走 SDC1/mmc1：CLK PG00、CMD PG01、D0–D3 PG02–PG05（AF2，4-bit）；`wl_regon`=PL06、`wl_host_wake`=PL07、`bt_regon`=PL08、`bt_host_wake`=PL09、`bt_wake`=PL10；BT UART1 PG06–PG09；WiFi 供电 AXP `dldo1`（+`dldo2` 为 ext1） | sys_config 确认；主线 brcmfmac 待验证 |
| 按键/灯 | 原厂有 `sunxi-keyboard.ko`（LRADC 按键）、`/dev/power_led`、`leds-sunxi.ko`（`red_led`/`green_led`/`blue_led`）；**引脚/通道未在 sys_config 中**，待从模块反汇编或上机探测 | 未解出 |
| 其他接口 | TWI0 = PH02/PH03（AF2），TWI1 = PH04/PH05（AF2），TWI2 = PE12/PE13（AF3，`/dev/i2c-2` 给用户态）；USB0 OTG（`usbc0`，检测 VBUS 走 AXP，ID 脚 PB00），USB1 Host（VBUS 使能 PH07）；SPI0 PC00–PC03（at25df641，未焊/未用）；LCD LVDS 1280×800（lcd0，非本项目）；`motor_para`/`3g_para`/`nand0_para` 属 EVB 模板残留，无对应器件 | sys_config |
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
- 原厂系统是 **Android 4.4.2 + Linux 3.4.39（sun8iw5p1，astar_evb / polaris，exdroid4.4.2_r2-a33-v2.1，构建 2018-03-05）**，ramdisk 里是 `init.sun8i.rc`、`adbd`、`healthd`、`nand.ko` 等。
- 原厂 init 证据：WiFi 用 `bcmdhd.ko` + `wpa_supplicant`；音频/功放在 `on property:sys.boot_completed=1` 时 `insmod /system/vendor/modules/tipa_reinit.ko`；设备节点有 `/dev/snd/pcmC0D0p`、`/dev/i2c-2`、`/dev/pa_eq`、`/dev/pa_dev`、`/dev/power_led`、`/dev/ivw_key`。
- 原厂 kernel 里可见 `ap6210`、`sunxi-i2s`、`i2c_cx20810`、`ivw_key_*` 等符号；**未见 `tas5731` 直接字样**，功放初始化可能在 `tipa*`/用户态。

### 4.1 `/system` 初步解包结果（`.work/a1-analyze/system/`，未入 git）

- **WiFi/BT（AP6210 = BCM43362 + BCM20710）**
  - `vendor/modules/bcmdhd.ko`（编译 2017-07-31，含 `delay 100ms for BCM43362`、SDIO alias `v02D0d4330`）
  - 固件：`fw_bcm40181a2.bin`、`fw_bcm40181a2_apsta.bin`、`fw_bcm40181a2_p2p.bin`
  - NVRAM：`nvram_ap6210.txt`（boardtype 0x0598，devid 0x4343，macaddr 默认 00:90:4c:07:71:12，含 PA 参数）
  - 蓝牙固件：`bcm20710a1.hcd`
  - 主线可用 `brcmfmac`（SDIO ID 0x4330 → `brcmfmac43362-sdio.bin/.txt`；需把原厂 fw/nvram 改名适配并验证，nvram 末尾有无关 HTML 片段需清理）
- **音频/功放**
  - 原厂内核**内建** `i2c_tipa` 驱动（字符串：`Timothy:detect tipa (%x) on i2c adapter (%d)`、`tipa_set_eq()`、`new speaker`、`[I2S0]`），说明功放挂在 I2C 上、走 I2S0，由 TI PA 驱动控制。
  - `vendor/modules/tipa_reinit.ko`（`init tipa parameters`，引用 `sound/soc/sunxi/i2s0`），系统启动完成后加载做功放参数重初始化。
  - HAL：`lib/hw/audio.primary.polaris.so` + `lib/libcodec_audio.so`，默认 48 kHz 立体声 16-bit；设备节点 `/dev/snd/pcmC0D0p`、`/dev/pa_eq`、`/dev/pa_dev`、`/dev/au_base`。
  - 功放的 I2C 地址、寄存器初始化序列/ALSA 限制：已解出，见 §4.3。
- **按键/灯**
  - 按键：`sunxi-keyboard.ko`，`usr/keylayout/sunxi-keyboard.kl`（HOME keycode 102、BACK 28、MENU 139、VOL- 115、VOL+ 114）。
  - 灯：`leds-sunxi.ko`，`bin/lights_leds.sh` 显示 `/sys/class/leds/{red,green,blue}_led`；另有 `/dev/power_led`。
  - 原厂固件 `vendor/modules/config.txt`（WiFi 国家码/省电参数）已提取。
- **板级配置（sys_config/script.bin）**：位于镜像 0x135e000（引导区内），39,716 B，已完整解码，见 §4.2。

### 4.2 板级配置 sys_config 解码结果

- **位置/格式**：镜像 0x135e000 起 0x9b24 字节，header `4b 00 00 00 24 9b 00 00 01 00 00 00 02 00 00 00` = 75 sections / filesize 39716 / version 1.2。这是全志旧版 `script_bin` v1.2 布局：section 表 40 B/项（name[32] + len + offset），entry 40 B/项（name[32] + offset + pattern），offset 以 32-bit word 计，`pattern=(type<<16)|words`，type 1=单 word、2=字节串/字符串、4=GPIO 6 word（port, num, mul, pull, drv, data）、5=空/未知。仓库自带的 `sunxi-fexc` 解析此 blob 会报 `invalid section offset: 754`（版本不同），已自写解码器 `.work/parse_sysconfig.py` → `.work/a1-analyze/sys_config.fex`（902 行）。
- **时钟/供电**：`dcdc1=3000 dcdc2=1100 dcdc3=1200 dcdc5=1500 aldo2=2500 aldo3=3000 dldo4=3300`；`pll3=297 pll4=300 pll6=600 pll8=408 pll9=480 pll10=297 apb2=60`；DRAM `dram_clk=504 type=3`；`dvfs_table` 最高 1200 MHz LV3=1320 mV；`[pmu1_para]` `pmu_twi_id=1 addr=52` 是旧式模板值，实际 PMIC 走 RSB（`[s_rsb0] PL00/PL01 AF2`）。
- **I2C/UART/SPI**：`[twi_para] twi_port=2`（PE12/PE13）；`[twi0]` PH02/PH03 AF2，`[twi1]` PH04/PH05 AF2，`[twi2]` PE12/PE13 AF3，三者 `twi_used=1`；`[uart0] uart_used=0`（调试口 PF02/PF04），`[uart1]` PG06–PG09 AF2（BT，`[bt_para] bt_uart_id=1`）；`[spi0]` PC00–PC03 AF3（at25df641，板上未用）。**注意**：`twi_para` 指 TWI2，而功放驱动 `i2c_tipa` 只在 adapter nr=0 上 probe（§4.3）——两者矛盾，上机后用 `i2cdetect` 在两条总线找 0x1b 定论。
- **MMC/eMMC/SDIO**：eMMC 走 SDC2（`card2_boot_para`/`mmc2_para`）：CLK PC05、CMD PC06、D0–D7 PC08–PC15（AF3，8 线，`sdc_2xmode/sdc_ddrmode=1`，`emmc_rst=PC16`，`sdc_power_supply=axp22_dcdc1`）；`mmc0_para` 未使用（PF 口）；`mmc1_para` = **WiFi SDIO**（`sdc_isio=1`，4 线）：CLK PG00、CMD PG01、D0–D3 PG02–PG05（AF2）。
- **WiFi/BT（`[wifi_para]`）**：`wifi_sdc_id=1`、`wifi_mod_sel=2`（AP6xxx）、`wifi_power=axp22_dldo1`、`wifi_power_ext1=axp22_dldo2`；`ap6xxx_wl_regon=PL06`、`wl_host_wake=PL07`（EINT）、`bt_regon=PL08`、`bt_wake=PL10`、`bt_host_wake=PL09`（EINT），均为普通 GPIO 高有效（data=0），`ap6xxx_lpo_use_apclk=1`；`[wakeup_src_para]` 也用 PL07/PL09/PL02。
- **I2S0（`[i2s0]`）**：`used=1 channel=2 master=4(SoC 主) select=1 audio_format=1 signal_inversion=1 over_sample_rate=256 sample_resolution=16 word_select_size=32 pcm_sync_period=256 msb_lsb_first=0 slot_width=8 frame_width=1`；引脚 **BCLK=PB04、LRCK=PB05、DOUT0=PB06、DIN=PB07（AF2）**，MCLK 未用；`[i2s1]` 也用（PG10–PG13，24-bit，audio_format=3，接另一路 codec/麦克风）。
- **音频（`[audio0]`）**：`audio_used=1 headphone_direct_used=1 pa_single_vol=62 pa_double_used=0 headphone_vol=59 cap_vol=5`，**`audio_pa_ctrl=PH09`**（普通 GPIO 输出，data=0），`headphone_mute_used=0 aif2_used=0 aif3_used=0 agc_used=0 drc_used=0`，`DAC_VOL_CTRL_SPK=41120`。
- **USB**：`[usbc0]` `port_type=2`(OTG) `detect_type=1`，ID 脚 PB00，VBUS 检测走 AXP；`[usbc1]` host，VBUS 使能 PH07；`usb_feature vid=0x1f3a mass_storage_id=0x1000 adb_id=0x1001`。
- **其余**：`[key_detect_en] keyen_flag=1`、`[fel_key] 7/2`；`[motor_para]`/`[3g_para]`/`[nand0_para]`/`[disp_init]/[lcd0_para]`（1280×800 LVDS，PD18–PD27，背光 PH06）/`[csi0]`/`[gsensor]` 等属公版 EVB 模板残留；**没有 `[leds_para]`，也没有按键 section**——灯和按键的 GPIO/LRADC 通道不在 sys_config 里（由 `leds-sunxi.ko`/`sunxi-keyboard.ko` 内部默认或模块参数决定，待反汇编/上机探测）。

### 4.3 功放 TAS5731M 与原厂 `i2c_tipa` 驱动（反汇编 `boot-kernel.bin`，VA = 0xc0008000 + 文件偏移）

- **总线与地址**：`i2c_tipa` probe（`0xc046dd0c`）检查 `client->adapter->nr == 0`（偏移 0x198）且 `client->addr == 0x1b`，否则返回 0x13；成功则把 `client->name` 改为 `"i2c_tipa"`。即 7-bit 地址 **0x1b（TAS5731M ADR 拉高）**，只绑定 **i2c-0**（对应 sys_config 的 TWI0 = PH02/PH03；与 `[twi_para] twi_port=2` 矛盾，见 §4.2）。上机用 `i2cdetect -y 0` / `-y 2` 找 0x1b 确认。
- **全局状态**：`0xc0b24c10`；`+0xa0` = tipa 的 i2c_client，`+0xa4` 起为 CCU/寄存器映射，`+0x74` i2s0_used、`+0x78/+0x7c` 时钟句柄、`+0x80..+0x9c` 保存的 i2s0 寄存器快照。
- **I2C 发送**：`tipa_send(client, buf, len)`（`0xc046de64`）直接调 `i2c_master_send`（`0xc03b7574`）并比较返回值与 len，失败打印 `Timothy:send to tipa error, length: %d`。
- **初始化序列**：`tipa_hw_init`（`0xc046dea8`）先对 I2S/CCU 做软复位，然后 `filp_open("/mnt/private/ULI/factory/snum.txt", O_RDONLY)` 读 16 B，判断第 7 字节（偏移 6）是否为 `'1'`(0x31)：是 → **new speaker** 表，否/打开失败 → **old speaker** 表；逐一发送 62 条后，再发 2 字节 `07 30`（主音量 0 dB）。表格式：**每条 22 字节**，`[0]`=长度 L（2/5/9/13/17/21），`[1..L]`=实际 I2C 写字节（`reg, data...`），其余补 0；new 表数据起始 `0xc09a3c80`（数据 `0xc09a3c81`，62 条到 `0xc09a41d5`），old 表起始 `0xc09a41d7`（数据 `0xc09a41d8`，62 条到 `0xc09a472c`）。两表已导出为 `.work/a1-analyze/tipa-init-{new,old}.txt`。
- **new 表 62 条完整内容**（每行 `reg data...`）：

```
00 60 | 07 ff | 1b 00 | 1b c0 | 06 00 | 1a 95 | 0a 22 | 09 2a | 08 2a | 14 48
13 a0 | 12 60 | 11 b8 | 0e d1 | 20 00 89 77 72 | 10 02 | 0b 00 | 10 02 | 1c 02 | 19 30
25 01 01 32 45 | 50 0f 70 80 10
29 00 7a 35 d3 03 0b 94 59 00 7a 35 d3 00 f4 28 98 03 8b 51 4b
2a 00 83 3f 84 03 16 62 9e 00 6d 01 3f 00 e9 9d 62 03 8f bf 3d
2b 00 7d 18 89 03 2b 5e 4b 00 66 a9 db 00 d4 a1 b5 03 9c 3d 9b
2c 00 83 3f 84 03 56 1d 91 00 6d 01 3f 00 a9 e2 6f 03 8f bf 3d
2d 00 84 bc 08 00 59 2e e5 00 64 4f f7 03 a6 d1 1b 03 96 f4 00
2e 00 80 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00   (all-pass)
2f 00 a4 09 3a 03 a2 21 f6 00 25 bd 20 00 2c d7 72 03 e7 40 3e
58 00 80 00 ... (all-pass)
59 00 80 00 ... (all-pass)
5a 00 00 1b 47 00 00 36 8f 00 00 1b 47 00 f5 57 65 03 8a 3b 7c
5b 00 7f 59 95 03 01 4c d6 00 7f 59 95 00 fe b2 52 03 81 4b fd
3a 00 00 44 32 00 7f bb cd | 3b 00 00 55 33 00 7f aa c7 | 3c 00 00 02 46 00 7f fd b9
40 fc ed 5e 10 | 41 03 86 63 94 | 42 00 14 45 69 | 46 00 00 00 03
39 00 00 00 00 00 00 00 00
3d 00 00 2d 7a 00 7f d2 84 | 3e 00 00 44 32 00 7f bb cd | 3f 00 00 01 b2 00 7f fe 4a
43 fd 57 ab 4c | 44 03 88 88 8a | 45 00 0b 88 03 | 46 00 00 00 03
52 00 80 00 00 00 00 00 00 00 00 00 00
60 00 00 00 00 00 80 00 00
56 00 80 00 00
53 00 80 00 00 00 00 00 00 00 00 00 00 00 80 00 00
54 00 80 00 00 00 00 00 00 00 00 00 00 00 80 00 00
57 00 02 00 00
51 00 80 00 00 00 00 00 00 00 00 00 00
55 00 80 00 00 00 00 00 00 00 00 00 00
52 00 80 00 00 00 00 00 00 00 00 00 00
07 35 | 21 00 00 42 03 | 05 8c | 07 30 | 06 00
```

- **old 表与 new 表的差异**（其余 34 条完全相同）：`0a/09/08` 为 `1c/1e/1e`；`29/2a/2b/2c/2d/2f/5a/5b` 的 BQ 系数、`3a/3b/3c/40/41/42/3d/3e/3f/43/44/45` 的 DRC 参数不同（`2e/58/59` 在 new 表里被置成全通 `00 80 00…`，old 表有实际系数）。
- **`tipa_reinit.ko`**：`.init.text` 只调用内建导出的 `tipa_hw_init_append_sn()` 再 `printk("tipa_init.c->tipa_module_exit()\n")`；原厂在 `sys.boot_completed=1` 时 insmod，即**再跑一遍 new speaker 初始化表**（snum.txt 存在时生效）。
- **`tipa_hw_reinit`**（`0xc046e2e8`）：恢复保存的 i2s0 寄存器后，构造缓冲 `05 50 0f 70 80 XX`（XX=0x10 当参数≠0，否则 0x90），但实际 `i2c_master_send(client, buf, 5)` 只发前 5 字节 `05 50 0f 70 80`（与表项 21 `50 0f 70 80 10` 差一字节，疑似原厂 off-by-one；是否真生效上机看）。表项 21 的 `50 0f 70 80 10` 是 TAS5731M 寄存器 0x50（Bank Switch Control），`0f 70 80 XX` 是切 bank 序列。
- **`tipa_set_eq(arg)`**（`0xc046e35c`）：发 2 字节 `07 <arg>`（寄存器 0x07 = Master Volume），同时把 arg 缓存到 `0xc09a3a28+0xd03`；名字来自内核字符串 `Timothy:sunxi-i2s0.c->tipa_set_eq(), on_off = %d`。后续实现音量/EQ 时以 TAS5731M 数据手册为准，不必照抄。
- **驱动侧其他**：`tipa_set_vol`/相关（`0xc046e584` 等）用 i2c 读 1 字节/写寄存器，供 `/dev/pa_dev`、`/dev/pa_eq` 之类的用户态接口或 `tipa_reinit` 调用。
- **主线方案对应**：W=1（new speaker）时在 rootfs 首次启动后由用户态脚本用 `i2cset -y 0 0x1b` 按表顺序写入（或写一个最小 codec/辅助驱动）；I2S 用 `simple-audio-card` + `allwinner,sun8i-a33` 的 `sun4i-i2s`（I2S0 为 DAI0，PB04–PB07 引脚组），`audio_pa_ctrl` PH09 先拉低/后拉高按时序上下电（原厂 data=0 初值），喇叭保护在阶段 2 调。

**阶段 0 结论**：板级映射已齐（§2 + §4.2 + §4.3）。剩下三个只能上机的确认项：① 功放在 i2c-0 还是 i2c-2；② LED 三色 GPIO；③ 按键 LRADC 通道/键值。它们都不阻塞阶段 1 的 DTS/内核（先按 TWI0 + 预留 TWI2、LED/按键后补）。

## 5. 路线决策（已定）

**主线 U-Boot/SPL + 主线 Linux + Buildroot 最小 rootfs + shairport-sync（AirPlay 2）**

- 理由：R16/A33 的主线支持完整（MMC、AXP223、MUSB OTG gadget、I2S/sun4i-i2s、SDIO WiFi 的 brcmfmac）；板级差异集中在 DTS；构建可放 CI；不依赖已停服的原厂闭源固件。
- 不选现成 R16/Tina 移植：闭源、板级（PMIC/I2S/WiFi GPIO）不同，无 UART 时更难排查。
- **无 UART 调试方案**：Linux 侧启用 USB gadget 串口（g_serial，Windows 侧 COM 口）与 USB 网卡（RNDIS/ECM，SSH）。首次烧录后插 Micro-USB 即可看 dmesg 和交互，后续更新不必反复进 FEL。
- **烧录路径**：FEL 启动 U-Boot → 可写 UMS 或 U-Boot 命令写 eMMC；最终把主线 U-Boot SPL + U-Boot 写入 eMMC，实现脱离 FEL 开机；异常可随时用 FEL/备份回滚。
- 已知技术点：主线 `tas571x` 只支持 TAS5707/5711/5717/5719/5721，不含 TAS5731M；需按原厂做法写极小 codec 驱动或用户态 I2C 初始化 + I2S 通路（`simple-audio-card` + 占位 codec）。

## 6. 阶段计划与验收

### 阶段 0：离线解析原厂固件（已完成）

- [x] 全盘备份与校验
- [x] FAT16/FAT32 分区列出
- [x] 定位并解出原厂 boot/recovery 镜像与 ramdisk 文件清单
- [x] 识别 `/system`、`/data` 为 ext4 及原厂 Android 4.4.2 / Linux 3.4.39
- [x] 解出 `/system` 关键文件：bcmdhd.ko、fw_bcm40181a2*.bin、nvram_ap6210.txt、bcm20710a1.hcd、tipa_reinit.ko、audio HAL、按键/灯信息
- [x] 反汇编 `i2c_tipa` + 解码 sys_config：功放 I2C 地址 0x1b、62 条初始化表（new/old）、I2S0 引脚/时钟、PA 控制脚 PH09
- [x] 确认 AP6210 SDIO 控制器（SDC1/pg 口）、WL_REG_ON PL06 / host-wake PL07、BT 脚、供电 DLDO1
- [x] 提炼硬件映射表（§2 + §4.2 + §4.3）
- [ ] 上机待确认（不阻塞阶段 1）：PA 在 i2c-0 还是 i2c-2；LED GPIO；LRADC 按键通道
- 验收：得到可直接写进主线 DTS 的板级参数清单与 WiFi 固件文件（已满足）。

### 阶段 1：首个可调试的 Linux 镜像（CI 构建完成，待上机验证）

- 写 `sun8i-a33-a1.dts`（eMMC、PMIC、USB OTG gadget、按键、LED、I2C、I2S→TAS5731M、SDIO WiFi）
- Buildroot 最小 rootfs：busybox、g_serial、g_ether/RNDIS、dnsmasq/sshd、alsa-utils、wpa_supplicant
- CI 构建产物：`Image`、`sun8i-a33-a1.dtb`、rootfs/initramfs、烧写脚本
- 首次上机：用户在 FEL 下运行脚本；系统启动后通过 USB COM/网口拿到 shell
- 验收：COM 口看到完整 dmesg；eMMC、PMIC、I2C 总线扫描到 TAS5731M、WiFi SDIO 可识别。

首版实现（Phase 1a，最小启动镜像，先验证启动链路与 USB 调试通道）：
- DTS `a1/linux/sun8i-a33-a1.dts`：eMMC（mmc2 8-bit，`max-frequency=25000000` 保守值）、AXP223（RSB，`power_sply` 的 7 路电源按原值固定 always-on）、USB OTG 固定 peripheral、I2C0 + I2C2 使能。**未启用** WiFi SDIO（DLDO1/DLDO2 电压未知，留阶段 2）、I2S/功放（阶段 2）、UART0（PB4/PB5 实际是 I2S 引脚，不要占用）。
- 内核配置片段 `a1/linux/a1.config`（叠加在 `sunxi_defconfig` 上）：`CONFIGFS_FS` + `USB_CONFIGFS` + ACM + RNDIS + `USB_MUSB_GADGET`，关掉 DRM/媒体/声卡/CAN/ATA/SPI/IR/NFS/以太网/USB 主机等无关子系统压缩 zImage。
- Buildroot `a1/rootfs/a1_defconfig`（2026.02.3，Bootlin armv7-eabihf glibc 外部工具链）：busybox + dropbear + i2c-tools，gzip cpio initramfs；overlay 里 `S10mount`、`S40usbgadget`（configfs 建 ACM `ttyGS0` + RNDIS `usb0`，含 MS OS 描述符让 Windows 自动装驱动；设备 IP 192.168.7.2，busybox udhcpd 分配 192.168.7.10–20）、`/etc/udhcpd.conf`；root 密码 `a1`，getty 在 `ttyGS0`。
- U-Boot 补丁新增 `a1_linux_defconfig`：DRAM 456、`CMD_BOOTZ`、`LMB`，`bootcmd = bootz 0x42000000 0x43000000 0x44000000`（zImage / rootfs.cpio.gz / dtb）。
- FEL 启动流程：`a1\fel-linux.cmd`（管理员）→ `sunxi-fel -v -p uboot u-boot-a1_linux.bin write 0x42000000 zImage write 0x43000000 rootfs.cpio.gz write 0x44000000 sun8i-a33-a1.dtb`；sunxi-fel 在退出时才启动 U-Boot（先完成全部 write）。产物从 `a1-linux-out` 分支取到 `vendor/a1/linux/`。
- Windows 侧：设备枚举为 "Dingdong A1 Gadget"（PID 1d6b:0104，复合设备），出现一个 COM 口（CDC ACM）和一个 RNDIS 网卡；COM 打开回车得到 `a1 login:`（root / a1），`dmesg` 看完整启动日志；网卡拿到 192.168.7.x 后可 `ssh root@192.168.7.2`。
- 首次启动验收目标：COM 口登录 + dmesg 正常、`mmcblk2` 分区可读、`/sys/kernel/debug/regulator/regulator_summary` 列出 AXP223 各路电压、`i2cdetect -y 0` / `-y 2` 找 0x1b（PA 总线定论）。

CI 构建结果（commit `f8cca1b`，产物 `a1-linux-out` @ `74ce6a15`，已提取到 `vendor/a1/linux/`）：
- 产物与 sha256：`u-boot-a1_linux.bin` 483,392 B `c53c9010…`（含 SPL，已过 check-spl-size）、`zImage` 4,253,016 B `ee7087e6…`、`sun8i-a33-a1.dtb` 21,274 B `b904b3c4…`、`rootfs.cpio.gz` 2,779,469 B `4d79e6e6…`；另有 `fel-linux.cmd`、生成的三份 config 与 `logs/` 供排查。
- 首次构建踩坑：`merge_config.sh -m -O` 没能把 `a1.config` 合并到 sunxi_defconfig 的 .config（结果基本是默认值），改为把片段直接 `cat >>` 到 `.config` 再 `make olddefconfig`（`bc56380`）后通过；`kernel-step.log` 里的 `override: reassigning to symbol …` 是预期提示。
- 首次构建发现 busybox 默认配置没编 `udhcpd`（Buildroot 2026.02.3 `busybox.config` 里 `# CONFIG_UDHCPD is not set`），RNDIS 侧没人发 DHCP；修复：新增 `a1/rootfs/busybox.fragment`（`CONFIG_UDHCPD=y` + `FEATURE_UDHCPD_WRITE_LEASES_EARLY`），`a1_defconfig` 加 `BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES="board/a1/busybox.fragment"`，CI 拷贝片段并断言 busybox 配置/二进制含 udhcpd。新 rootfs 内已确认有 `usr/sbin/udhcpd` 与 `etc/init.d/S40usbgadget` 里的启动逻辑。
- 上机前已知的不确定项（都属于"启动后看日志再修"级别）：① USB PHY 的 VBUS 检测未接 AXP `usb_power_supply`，依赖 sun4i-usb-phy 的 fallback 上报；若 gadget 不枚举，先在 DTS 打开 `&usb_power_supply` 并给 `&usbphy` 加 `usb0_vbus_power-supply`。② `bootargs` 用 U-Boot 默认（可能仍是 `console=ttyS0,115200`，不影响 getty 在 ttyGS0；需要的话在 `a1_linux_defconfig` 固化 `console=tty0` 等）。③ RNDIS 若 DHCP 没起来：Windows 侧手动给该网卡设静态 IP 192.168.7.1/255.255.255.0 即可 `ssh root@192.168.7.2`。④ 设备端 IP 配置依赖 busybox `ip`（已确认 `CONFIG_IP=y`），失败会退回 `ifconfig`。
- 首轮上机操作：设备断电 → 进 FEL 后回复"已进入" → 管理员运行 `a1\fel-linux.cmd` → 等上传（约 30–90 s）并启动（约 30 s），看设备管理器新增的 COM 口（"Dingdong A1 Gadget"）与 RNDIS 网卡；串口按回车登录 `root` / `a1`，采集 `dmesg`、`ls -l /dev/mmcblk*`、`cat /proc/partitions`、`cat /sys/kernel/debug/regulator/regulator_summary`、`i2cdetect -y 0`、`i2cdetect -y 2` 回贴。

首次上机调试记录（FEL 启动，2027-01-01）：
- **bootz 的 raw initrd 必须带 size**：U-Boot v2025.10 `select_ramdisk()`（`boot/image-board.c`）对裸 initrd 要求 `<addr>:<size>` 十六进制格式，否则打印 `Wrong Ramdisk Image Format` 并让 `bootz` 返回失败（回落到 U-Boot 提示符）；另 `CONFIG_SUPPORT_RAW_INITRD=y`、LMB 与 FDT/重叠检查均通过。rootfs 大小每次构建都变，所以 CI 先建 rootfs，再把 `0x%x` 大小 sed 注入 `configs/a1_linux_defconfig` 的 `bootcmd`（`bootz 0x42000000 0x43000000:<size> 0x44000000`），并断言注入成功、U-Boot 晚于 rootfs 构建（`07edd6f`）。用 `|| ums 0 mmc 1` 作为 bootz 失败的可见标记（`5bfff86`、`77fb190`）。
- **USB 调试控制台**：内核配置 `CONFIG_USB_G_SERIAL=y` + `CONFIG_U_SERIAL_CONSOLE=y`（legacy g_serial 启动时绑定唯一 UDC 并注册 `ttyGS0` 控制台，打印早期内核日志）；U-Boot `BOOTARGS` 固化 `console=ttyGS0,115200 g_serial.use_acm=1 g_serial.use_obex=0 g_serial.idVendor=0x1d6b g_serial.idProduct=0x0104 usbcore.autosuspend=-1`。g_serial 占用 UDC 后 configfs 复合 gadget 无法绑定（`UDC core: g1: couldn't find an available UDC or it's busy`），所以 `S40usbgadget` 发现 `/sys/class/tty/ttyGS0` 存在就直接退出（`71ab2c9`）；RNDIS/SSH 暂不可用，调试走 COM 口。
- **上机验证到的启动链**：CPU `[410fc075]` rev5、512 MB RAM、4 核 SMP、PSCI v0.1、`Machine model: Dingdong A1 (LLSS-A001)`、initramfs 解包、Buildroot rcS、`a1 login:` 在 ttyGS0、dropbear 启动。`S41heartbeat` 每 2 s 往 `/dev/console` 打 `[hb uptime=…]`，确认用户态存活（`71ab2c9`）。
- **Windows 抓串口**：设备在 COM 口出现前约 1–2 s 才枚举（VID_1d6b:0104，"USB 串行设备"），COM 号每次可能变；`.work/capture-com.ps1` 每 150 ms 轮询 `Win32_PnPEntity` 发现端口即打开（需 DtrEnable/RtsEnable），并在 `sunxi-fel` 上传前启动。
- **30 s 后 USB 断连的根因（已定位并修复）**：内核 regulator 延迟清理（`regulator_init_complete_work` 30 s 后跑 `regulator_late_cleanup`）关闭无消费者的开机默认开启电源轨，日志 `[30.555380] dc1sw: disabling`、`[30.556094] dc5ldo: disabling`，随后 USB 端口立刻被关闭；`dc1sw: disabling` 后系统仍能发出 `dc5ldo` 那条日志，说明 DC1SW 无碍，**第一凶手是 DC5LDO**（A33 上是 VDD_CPUS，PMIC 上电默认开启、原厂 `power_sply` 从不关闭它；参考板 A33-OlinuXino 也把 `reg_dc5ldo` 标 `always-on` 作 `vdd-cpus`），关闭瞬间 CPU 停摆。修复：`a1/linux/sun8i-a33-a1.dts` 给 `&reg_dc5ldo` 加 `regulator-always-on`（`cce0bd2`）；`dc1sw`（原厂 `lcd_power`，本板无 LCD）故意保持关闭。
- **只修 DC5LDO 还不够：紧接着是 ALDO1**。`cce0bd2` 构建后仍在 ~30 s 死机（心跳停在 `uptime=29.48`，COM7 仍枚举但打开报"设备没有发挥作用"）；加临时启动参数 `regulator_ignore_unused`（`aaf4e32`）验证：日志 `[30.555380] regulator: Not disabling unused regulators`，心跳越过 90 s、COM7 可登录 → 证明延迟清理是 30 s 问题的唯一原因。清理按 regulator 注册顺序继续关下一个"默认开启但无消费者"的轨：`aldo1`（PMIC 复位默认开 3.0 V，A33 参考板作 `vcc-io`）。修复：给 `&reg_aldo1` 加 `regulator-always-on` 并去掉诊断参数（`e5ad063`）。
- **稳定运行验证（`e5ad063`）**：日志只剩 `[30.555348] dc1sw: disabling`，心跳持续，COM7 可登录 `root/a1`，uptime > 400 s 存活。`regulator_summary`（t≈139 s，诊断构建，当时 aldo1 尚未常开）各轨符合预期：vdd-cpus 1100 mV 开，vcc-3v0 供 mmc vmmc；dc1sw/dc4/dldo1-3/eldo1-3/ldo_io* 关。dmesg：`AXP20x variant AXP223 found`、`sunxi-wdt` timeout 16 s nowayout=0、`mmc0:0001 004G60 3.69 GiB`（`mmcblk0p1..p13`、`mmcblk0boot0/1`；p1 声明 4481024 扇区超出盘尾被截断）、`clk: Disabling unused clocks` 正常。pinctrl vcc-pc/pe/ph/pl 仍落到 dummy regulator（缺 pinctrl 供电声明，暂不影响）。
- **I2C 现场**：Linux 适配器编号与预想不同——初始化时 `/dev/i2c-0` = `i2c@1c2ac00`（TWI0 PH2/PH3，PA 应挂这里），`/dev/i2c-1` = `i2c@1c2b000`（PH4/PH5，板上无器件，`i2cdetect -y 1` 干净空表）；`i2c@1c2b400`（TWI2 PE12/PE13）在无 aliases 时未拿到 `/dev/i2c-2`。对 `i2c-0` 跑 `i2cdetect`：每次传输超时（`mv64xxx: I2C bus locked, block: 1, time_left: 0`，每 ~2 s 一次）+ 扫描全 `0x00`；控制台 shell 因此阻塞、g_serial 控制台 tx 积压（`gs_start_tx` 等主机读 IN 请求），心跳日志仍在但 shell 看起来卡死。**教训：不要在控制台 shell 里直接无超时地 i2cdetect i2c-0**。
- **I2C 诊断弯路（已排除）**：用 `devmem` 读 PIO DATA 寄存器判断 PH2/PH3 电平（读回全 0）——对照实验（PH6 输出高读 0x40、输入上拉读 0x40、输出低读 0）证明 PIO DATA 读不回输入引脚真实电平，所有"线被拉低"结论作废。
- **DLDO1/DLDO2 = WiFi 3.3 V，且就是 I2C 超时的原因（已验证）**：反汇编原厂内核 `wifi_pm`（`.work/a1-analyze/boot-kernel.bin` 0xc002e4e4–0xc002e844）得 `regulator_set_voltage(reg, 3300000, 3300000)` 再 `regulator_enable`，配合 sys_config `wifi_power=axp22_dldo1`、`wifi_power_ext1=axp22_dldo2`。DTS 把两轨设 always-on 3.3 V 并加 `aliases { i2c0; i2c2; }`（`bb2c6f1`）后上机（构建 `cf25cd2c`）：`/dev/i2c-0`、`/dev/i2c-2` 编号与原厂一致，TWI0 扫描正常：**0x1b（TAS5731M，已用 `i2cget 0x1b 0x00..0x03` 读到 `0x6c 0x00 0x00 0xa0` 验证）**、0x35、0x3b、0x64；TWI2 扫描到 0x3c、0x3f、0x40、0x43（三个非 PA 器件的身份待查，估计含两颗 CX20810）。结论：之前 TWI0 全部超时的根因是 DLDO1/2 未上电（外设/上拉无电把总线拖住），不是引脚复用。
- 本轮相关 commit：`77fb190`、`5bfff86`、`07edd6f`、`71ab2c9`、`cce0bd2`、`e3f1c70`、`aaf4e32`、`e5ad063`、`bb2c6f1`。

### 阶段 2：音频与 WiFi 打通（进行中）
- 固件侧 I2C 完成：`i2c-0` 上 0x1b = TAS5731M（读 `00=0x6c 01=0x00 02=0x00 03=0xa0`），`i2c-0` 另有 0x35/0x3b/0x64，`i2c-2` 有 0x3c/0x3f/0x40/0x43（待查）。
- Phase 2a（`1f2e992`/`595d7d0`，CI 构建中）改动：
  - DTS：`wifi_pwrseq`（PL06 复位，mmc-pwrseq-simple）+ `&mmc1`（`mmc1_pg_pins`，vmmc/vqmmc = `reg_dldo1`，4-bit，non-removable，keep-power-in-suspend）；`i2s0_pins`（PB4–PB7 AF2 i2s0）+ `&dai` 使能；`a1-sound` = simple-audio-card（format i2s，A33 为 bitclock/frame master，mclk-fs 256，codec = `linux,spdif-dit` 哑 codec）；`audio-pa-regulator`（regulator-fixed，PH9 常开高）。
  - 内核配置：去掉 `# CONFIG_SND is not set`/`# CONFIG_SOUND is not set`，加 `CONFIG_SND`/`SND_SOC`/`SND_SUN4I_I2S`/`SND_SIMPLE_CARD`/`SND_SOC_SPDIF`、`CONFIG_WIRELESS`/`CFG80211`/`BRCMFMAC`/`BRCMFMAC_SDIO`。
  - rootfs：`/lib/firmware/brcm/brcmfmac43362-sdio.bin`（= 原厂 `fw_bcm40181a2.bin`，43362a2 5.90.195.89）+ `brcmfmac43362-sdio.txt`（原厂 `nvram_ap6210.txt`，去 CRLF 和末尾 `<div></div>`）；`/usr/share/a1/tipa-new.txt`（62 条 new speaker 表，`0x..` 格式）、`pa-init.sh`（逐条 `i2ctransfer -y 0 wN@0x1b`）、`test-tone.wav`（440 Hz 1.2 s 双声道 44.1k/16b）；Buildroot 加 `alsa-utils`（aplay/amixer/speaker-test）、`iw`、`wpa_supplicant`（+cli/passphrase）。
  - CI：新增内核符号与 rootfs 文件断言；`.gitattributes` 增加 `a1/rootfs/overlay/lib/firmware/** binary`、`**/*.wav binary`（曾因 `a1/rootfs/overlay/** text eol=lf` 把固件 CRLF→LF 转坏，`595d7d0` 用 `git add --renormalize` 修回，sha256 27f93a78…）。
- Phase 2a 构建踩坑：① `CONFIG_BRCMFMAC` 依赖 `CONFIG_WLAN` 菜单（sunxi_defconfig 关着），补 `CONFIG_WLAN=y`（`7681373`）；② `pa-init.sh` 在 Git 索引里是 644（Windows `core.fileMode=false` 丢了 +x），`git update-index --chmod=+x` 修正（`8009efb`）；固件二进制曾被 `a1/rootfs/overlay/** text eol=lf` 转坏，已加 binary 规则。
- 上机验证（2027-01-01 夜，构建 `7fccb64`，PA 为安全起见暂不使能）：
  - **WiFi 打通**：`mmc0`（`1c10000.mmc`）识别 SDIO 卡，`brcmfmac: using brcm/brcmfmac43362-sdio for chip BCM43362/1`，加载固件 `wl0: Nov 25 2013 version 5.90.195.89.13 FWID 01-c2d628b1`，生成 `wlan0`（MAC 28:ed:e0:3b:63:b1）。`brcmfmac43362-sdio.dingdong,a1.bin`/`clm_blob`/`txcap_blob` 的 `-2` 无害（回落到 `brcmfmac43362-sdio.bin`）。`wpa_passphrase` 写 `/etc/wpa_supplicant.conf`，`wpa_supplicant -B -i wlan0 -c ... -D nl80211` 连上 2.4G（ch3 / 2422 MHz，-37 dBm），`udhcpc -i wlan0 -b -q -n` 拿到 192.168.11.211/24，ping 223.5.5.5 通（~24 ms）。注意 S40 因 ttyGS0 提前退出，/var/run、/var/log 未建，wpa_cli 控制 socket 建不了（需后续在 rootfs 脚本或 S40 补 mkdir）。
  - **声卡注册成功**：`/proc/asound/cards` → card 0 `a1-tas5731m` [simple-card]；`aplay -l` 见 `1c22c00.dai-dit-hifi dit-hifi-0` 播放设备。**未做发声测试**（用户要求夜间静音）：DTS 暂时去掉 `audio-pa` 的 always-on/boot-on，PH9 上电为低。
- 下一步：白天允许出声时恢复 PH9 使能（regulator-always-on 或用户态 gpio），`sh /usr/share/a1/pa-init.sh` 后 `aplay -D hw:0,0 /usr/share/a1/test-tone.wav`；再验证 WiFi 开机自连与 SSH（RNDIS 与 g_serial 规范）。
- 验收：喇叭稳定出声；设备入网并可 SSH。

### 阶段 2 原始说明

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
| `a1/uboot/sunxi-a1-uboot.patch` | 主线 U-Boot v2025.10 的 A1 补丁（DTS、只读 UMS、diag、`a1_backup*` 和 `a1_linux_defconfig`） |
| `vendor/a1/uboot/u-boot-a1_backup_456.bin` | 当前 FEL 引导的 U-Boot（DRAM 456 MHz，sha256 `765180b7…`） |
| `a1/fel-ums.cmd` | 管理员运行：检查 FEL 并启动只读 eMMC UMS |
| `a1/linux/sun8i-a33-a1.dts` | 主线 Linux 板级 DTS（阶段 1，见 §6） |
| `a1/linux/a1.config` | 内核配置片段（叠加在 `sunxi_defconfig`） |
| `a1/rootfs/a1_defconfig` + `a1/rootfs/overlay/` + `a1/rootfs/busybox.fragment` | Buildroot 配置、rootfs overlay（gadget/DHCP/getty 等）与 busybox 配置片段（启用 udhcpd） |
| `a1/fel-linux.cmd` | 管理员运行：FEL 加载 U-Boot + zImage + initramfs + dtb 并从 RAM 启动 Linux（产物在 `vendor/a1/linux/`） |
| `.github/workflows/build-a1-linux.yml` | Linux 镜像 CI（产物分支 `a1-linux-out`） |
| `a1/emmc-backup.cmd` / `a1/emmc-backup.py` | 管理员运行：整盘读取+校验，输出到 `backups/a1-<stamp>/` |
| `a1/read-diag.cmd` / `a1/read-diag.py` | 管理员运行：读取 diag 8 MiB 盘并保存 `backups/a1-diag.txt` |
| `a1/inspect-emmc.py` | 解析备份的 MBR/eGON 信息 |
| `backups/a1-20270101-162619/` | 原厂 eMMC 全盘镜像 + backup.json + inspect.txt（不入 git） |
| `.work/a1-analyze/` | 从备份抽出的原厂 boot/recovery kernel 与 ramdisk、sys_config 解码结果、PA 初始化表（临时，不入 git） |
| `.work/parse_sysconfig.py` | 自写 script_bin v1.2 解码器（`.work/a1-analyze/sys_config.fex`） |
| `.work/disasm_a1.py` | 带字符串注解的 ARM 反汇编器：`python disasm_a1.py <文件偏移hex> <结束偏移hex>`（文件偏移 = VA − 0xc0008000） |
| `.work/fatls.py` / `.work/ext4ls.py` | 离线列 FAT/ext4 分区内容的工具 |
| `.github/workflows/build-a1-uboot.yml` | U-Boot CI（产物分支 `a1-uboot-out`） |

常用操作（需用户配合）：

1. 让音箱进 FEL（断电再上电；具体按键方式按现有操作习惯），回复"已进入"。
2. 管理员运行 `a1\fel-ums.cmd` 或后续新脚本（FEL 引导固件）。
3. 等 Windows 枚举（10–60 s），确认盘符/设备后运行对应管理员脚本。

## 8. 风险与待验证清单

- [x] ~~TAS5731M 的 I2C 初始化序列/寄存器与驱动方案~~ → 已解出（0x1b、new/old 表 62 条、I2S0 PB04–PB06、PH09）；主线用用户态 i2cset 或最小驱动
- [x] ~~功放所在 I2C 总线矛盾~~ → 定论：TAS5731M 在 TWI0 / Linux `i2c-0`，地址 0x1b（DLDO1/2 上电后扫描+读寄存器确认）；sys_config 的 `twi_para=TWI2` 只是残留配置，TWI2 上是 0x3c/0x3f/0x40/0x43 四个其它器件
- [ ] AP6210 主线 `brcmfmac`：原厂 fw_bcm40181a2.bin 改名为 `brcmfmac43362-sdio.bin`、nvram 清理末尾 HTML 后作 `.txt`，需实机验证能否起卡；SDIO 引脚 PG00–PG05、WL_REG_ON PL06
- [ ] LED 三色 GPIO 与 LRADC 按键通道/键值不在 sys_config，待上机或用模块反汇编补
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
- 2027-01-01：完成 `/system` ext4 初步解包（自写 `.work/ext4ls.py`）：确认 AP6210=BCM43362+BCM20710 及固件/nvram、TI PA（`i2c_tipa`） 音频架构、按键/灯信息；提取文件位于 `.work/a1-analyze/system/`。下一步：反汇编 `i2c_tipa` 拿功放初始序列与引脚。
- 2027-01-01：阶段 0 完成——解码原厂 sys_config（`.work/parse_sysconfig.py`），反汇编 `i2c_tipa` 得到 PA 地址 0x1b、62 条 new/old 初始化表（`.work/a1-analyze/tipa-init-*.txt`）、I2S0/PA/AP6210 全部引脚与供电；更新 §2/§4.2/§4.3/§6/§8。待上机确认项 3 个（PA 总线、LED GPIO、LRADC 键值）。下一步进入阶段 1：主线 DTS + Buildroot 镜像。
- 2027-01-01：阶段 1 首版文件提交——`a1/linux/sun8i-a33-a1.dts` + `a1.config`、Buildroot `a1/rootfs/`（a1_defconfig + overlay：configfs ACM/RNDIS gadget、udhcpd、getty ttyGS0）、U-Boot 补丁新增 `a1_linux_defconfig`（bootcmd `bootz 0x42000000 0x43000000 0x44000000`）、`a1/fel-linux.cmd`、CI `.github/workflows/build-a1-linux.yml`（产物分支 `a1-linux-out`）。WiFi/I2S/功放留待阶段 2。
- 2027-01-01：阶段 1 CI 构建通过（`bc56380` 修内核片段合并方式；`f8cca1b` 用 busybox fragment 启用 udhcpd），产物提取到 `vendor/a1/linux/`，rootfs 已离线核验（getty ttyGS0、gadget 脚本、dropbear、i2c-tools、udhcpd、无 CRLF）。更新 §6/§7；下一步按 §6 首轮上机操作在 FEL 下启动 Linux 验证。
