# 叮咚 mini2（DingDong mini2）开源改造

京东叮咚 mini2 官方停服后设备无法继续作为智能音箱使用。本项目在保留官方 2018 签名基线的安全边界内，把它改造成一个可通过 USB 刷机、稳定运行的 Linux + AirPlay 2 接收端：

- 刷入官方签名的 `2018-v2.0.0-minimal` 基线（Slot A），保留原厂 NVRAM/MAC
- 通过通用 `USRDATA` 获得持久化 root / ADB / Dropbear SSH / RNDIS
- 在 `/data` 上部署自编译的 Shairport Sync 5.8.2（AirPlay 2，另有 classic AirPlay 构建）
- 按键 + 12 颗灯环：音量条、月亮键静音/休眠/唤醒、夜间休眠自动灭灯
- O 键独立灯光控制：开关 + 6 种整环灯效（微光夜灯、呼吸、彩虹流转、流星、烛光、音乐律动），可设仅播放时点亮，与音量/状态反馈分开设置
- 局域网 Web 设置页（HTTP 80，移动端 Tab 布局）：灯光、音量/状态反馈、系统（休眠开关、AirPlay 名称、夜间自动熄灯与按键/静音等待）、运行状态；休眠时仍可访问
- 针对小喇叭的固定 EQ、12 档软件音量、淡入淡出和功放时序（抑制“噗”声）

> 当前设备已运行 AirPlay 2 模式；CI 同时构建 `airplay2` 和 `classic` 两种压缩包。

---

## 1. 仓库结构与本地目录

### 1.1 目录树

```text
DingdongMini2/
├── .github/workflows/build-airplay.yml   GitHub Actions：构建 AirPlay 包
├── deploy/airplay/                       设备端部署文件（进入 bundle）
│   ├── install.sh                        设备端安装/升级脚本
│   ├── 90-airplay.sh                     AirPlay 看护脚本 + ringvol/webctl 启动
│   ├── 10-time-sync.sh                   开机校时 hook（无 RTC）
│   ├── shairport-sync.conf               Shairport Sync 配置样例
│   ├── ringvol.conf                      按键/休眠/按键反馈配置样例
│   ├── lighting.conf                     O 键灯光/灯效配置样例
│   ├── web/index.html                    局域网设置页（随 bundle 安装）
│   └── src/
│       ├── ringvol.c                     按键/灯光/反馈/休眠守护进程源码
│       └── webctl.c                      HTTP 设置页与 JSON API 源码
├── scripts/
│   ├── build-airplay.sh                  Linux 交叉编译与打包脚本
│   ├── collect-libs.py                   收集非 glibc 运行库
│   └── set-device-password.sh            通过 USB ADB 修改设备 root 密码
├── flashing/                             刷机入口（Windows .cmd）与检查脚本
│   ├── 0-check-ready.cmd                检查本地刷机环境
│   ├── 1-wait-brom.cmd                  等待并锁定 MTK BROM
│   ├── 2-flash-a-baseline.cmd           一键备份 + 刷 2018 基线
│   ├── 2b-resume-flash.cmd              用已有备份恢复/续刷
│   └── check_ready.py                   环境与基线校验
├── vendor/                              第三方工具与固件仓库（Git 忽略）
│   ├── mt8516-speaker-firmware/         独立 Git 仓库，刷机向导与 2018 基线
│   ├── mtkclient/                       BROM 通信工具
│   ├── platform-tools/                  adb / fastboot r35.0.2
│   ├── venv/                            刷机 Python 虚拟环境
│   ├── zadig-2.9.exe                    Windows BROM WinUSB 驱动安装
│   └── requirements-mtkclient.txt
├── backups/                             冷备份（Git 忽略，必须手工备份）
│   └── <时间戳>/                          NAND 原始/解包备份、日志、hwparam.json
├── build/                               构建中间产物（Git 忽略，可重建）
├── dist/                                构建产物（Git 忽略，可重建）
├── .gitignore / .gitattributes
└── README.md
```

### 1.2 Git 仓库与远端

| 位置 | 说明 |
| :--- | :--- |
| 根目录 `.git` | 本项目仓库。`origin = git@github-dingdong:cairy/dingdong-mini2.git`，本机通过 `~/.ssh/config` 的 `github-dingdong` 别名和 `~/.ssh/github_dingdong` 私钥访问 GitHub |
| `vendor/mt8516-speaker-firmware/.git` | 独立仓库，`origin = https://github.com/duanyudan86/mt8516-speaker-firmware.git`，提供刷机向导、2018 基线镜像与 BROM 工具 |
| `vendor/mtkclient/` | 第三方工具本地副本，不属于本项目 Git 历史 |
| `vendor/platform-tools/` | Google Platform-Tools r35.0.2（**fastboot 不能升级到 >=36**，否则在 `Fetching super` 处卡死） |
| `.github/workflows/build-airplay.yml` | 每次 push 到 `main` 自动构建两种模式并上传 Actions artifact（保留 30 天）；也可用 nightly.link 免登录下载最新成功构建 |

`origin` 中保存的是本项目的脚本、配置、源码和文档。以下内容**不在远端仓库里**。

### 1.3 需要手工备份的内容

| 内容 | 位置 | 说明 |
| :--- | :--- | :--- |
| 128 MB NAND 完整备份 | `backups/<时间戳>/` | `dingdong_mini2_nand_raw_2112.bin`、descrambled、`extracted/partitions/` 全部 GPT 分区、`checksums.sha256`、日志。含本机唯一 NVRAM/MAC，体积大且不可再生，**必须复制到仓库外并妥善保存** |
| 本机硬件参数缓存 | `backups/<时间戳>/hwparam.json` | mtkclient 在 BROM 握手时自动生成的 `hwcode`/`meid`/`socid` 缓存（本机为 `backups/20261220-205831/hwparam.json`）；可重新生成，不参与设备运行；含芯片唯一 ID，**不要提交到 Git**，已随备份保存 |
| 设备 SSH 私钥 | `~/.ssh/dingdong_mini2_ed25519`（公钥 `.pub`） | 用来登录音箱 root 的 Ed25519 私钥；丢了可通过 USB ADB 重装新 key |
| GitHub 推送密钥 | `~/.ssh/github_dingdong`（及 `~/.ssh/config`） | 仅本机可见，影响 `git push origin`；不属于 README 所在仓库 |
| 设备侧配置与密钥 | `/data/etc/shadow`、`/data/etc/wpa_supplicant.conf`、`/data/etc/dropbear/`、`/data/root/.ssh/authorized_keys`、`/data/etc/ringvol.conf`、`/data/etc/lighting.conf`、`/data/etc/shairport-sync.conf` | 重刷 USRDATA 会丢失。含密码/PSK/主机密钥，如需留存请通过 `adb pull` 备份到私密位置 |

> 设备侧配置中 `shadow.backup`（`/data/root/shadow.backup`）是修改 root 密码前的自动备份。  
> 刷机用的 `backups/` 不要上传到公共网盘或 Git 仓库。

### 1.4 可重新生成的内容（无需手工备份）

| 目录 | 说明 |
| :--- | :--- |
| `build/` | 构建缓存与中间文件 |
| `dist/` | 构建出的 `stage/` 和 `tar.gz`；也可从 GitHub Actions artifact 重新下载（保留 30 天） |
| `vendor/` | 第三方工具、SDK 缓存、Python venv；可按 README/步骤重新下载。`vendor/mt8516-speaker-firmware` 可重新 clone |
| `sdk/`、`.work/`、`logs/` | 构建/调试临时目录（`.gitignore` 已忽略） |

### 1.5 构建与发布流程

**推荐：推送到 GitHub 触发 CI**

- push 到 `main` 或手动 `workflow_dispatch` 后，`.github/workflows/build-airplay.yml` 在 Ubuntu 22.04 上分别构建：
  - `dingdong-mini2-airplay-airplay2-5.8.2.tar.gz`（AirPlay 2，含 `nqptp`）
  - `dingdong-mini2-airplay-classic-5.8.2.tar.gz`（仅经典 AirPlay）
- artifact 名字分别为 `dingdong-mini2-airplay-airplay2`、`dingdong-mini2-airplay-classic`，保留 30 天
- `main` 分支构建成功后，可免登录从 nightly.link 下载最新成功构建：`https://nightly.link/cairy/dingdong-mini2/workflows/build-airplay/main/dingdong-mini2-airplay-airplay2.zip`（`classic` 同理；需等待 Actions workflow 整体成功）
- 产物包含：
  - `dingdong-airplay/bin/{shairport-sync,nqptp,ringvol,webctl}`
  - `dingdong-airplay/lib/`（非 glibc 运行库 + 精简 glibc 2.26 运行时）
  - `dingdong-airplay/etc/{shairport-sync.conf,ringvol.conf,lighting.conf}`
  - `dingdong-airplay/share/web/index.html`（设置页）
  - `dingdong-airplay/boot.d/{90-airplay.sh,10-time-sync.sh}`
  - `dingdong-airplay/install.sh`
  - `dingdong-airplay/BUILD-INFO.txt`

**本地 Linux 构建（可选）**

```bash
MODE=airplay2 bash scripts/build-airplay.sh
# 或 MODE=classic
```

- 依赖：Ubuntu 22.04 + `build-essential autoconf automake libtool pkg-config gettext autopoint autoconf-archive flex bison p7zip-full xz-utils curl cmake xxd libplist-utils`
- 工具链默认从 `https://cdn.iflyos.cn/docs/yocto_toolchain_7.3.7z` 下载到 `$HOME/sdk`（`SDK_DIR` 可覆盖），源码缓存位于 `~/.cache/dingdong`
- 版本（见 `BUILD-INFO.txt`）：Shairport Sync 5.8.2、NQPTP 1.2.9、popt 1.19、libconfig 1.7.3、libsoxr 0.1.3、libsodium 1.0.20、libplist 2.6.0、libgpg-error 1.47、libgcrypt 1.10.3
- 设备根文件系统是 glibc **2.24**，SDK 是 glibc **2.26**；bundle 自带 `lib/ld-2.26.so` 和依赖库，由脚本通过 loader 启动

**部署到设备（升级）**

```bash
# 1. 传包（以下文件名以当前版本为准）
./vendor/platform-tools/adb.exe -s DDMINI2-000000 push \
  dist/dingdong-mini2-airplay-airplay2-5.8.2.tar.gz /tmp/dingdong-airplay.tar.gz

# 2. 解包并安装
./vendor/platform-tools/adb.exe -s DDMINI2-000000 shell \
  'rm -rf /tmp/dd-pkg && mkdir -p /tmp/dd-pkg && \
   tar -xzf /tmp/dingdong-airplay.tar.gz -C /tmp/dd-pkg && \
   sh /tmp/dd-pkg/dingdong-airplay/install.sh && \
   rm -rf /tmp/dd-pkg /tmp/dingdong-airplay.tar.gz'

# 3.（可选）install.sh 会停止旧进程并用新文件重新启动服务；需要整机重启时再执行
./vendor/platform-tools/adb.exe -s DDMINI2-000000 reboot
```

`install.sh` 会：

- 安装前先停止 watchdog、webctl、ringvol、shairport-sync、nqptp（避免继续运行已删除的旧二进制）
- 把 bundle 安装到 `/data/opt/shairport`，把 `boot.d/*.sh` 复制到 `/data/etc/boot.d`
- 已有 `/data/etc/shairport-sync.conf` 时保留原配置，仅检查并追加 ringvol 所需 `sessioncontrol` hook
- 已有 `/data/etc/ringvol.conf` / `lighting.conf` 时保留原配置；最新样例位于 `/data/opt/shairport/etc/`，不再生成 `.new` 副本（旧的 `.new` 会被清理）；升级会保留 `run/volume.level` 软件音量档位
- 安装完成后立即以正常启动流程重启全部服务（清除休眠标志、初始化 codec、启动 AirPlay/NQPTP/ringvol/webctl 与看护），设置页位于 `http://<音箱IP>/`

---

## 2. 设备侧固件与内容分布

### 2.1 硬件与系统基线

| 项目 | 实际值 |
| :--- | :--- |
| 型号 | 京东叮咚 mini2（LS-TOP2） |
| SoC | MediaTek MT8516，4×Cortex-A35 `aarch64`（BROM `hwcode=0x8167`） |
| 内存 | 256 MB DDR3L（Linux 可用约 242 MB），另启用 96 MiB ZRAM 压缩交换 |
| 闪存 | 128 MB SLC NAND（东芝/三星两种颗粒均验证过） |
| 系统 | 官方签名 2018 基线 `2018-v2.0.0-minimal`，Linux `4.4.22`，Yocto Linux，rootfs glibc 2.24 |
| 根文件系统 | `/` 只读 ubifs（`ubi0`，`/proc/cmdline` 中 `ubi.mtd=8`） |
| 启动参数 | `console=tty0 console=ttyS0,921600n1 ... ubi.mtd=8 root=ubi0:aud8516p1v2-consys-slc-128-rootfs rootfstype=ubifs ...` |
| 当前内核主机名 | 按 wlan0 MAC 生成，如 `dingdong-mini2-xxxx` |
| 默认 USB 有线网 | RNDIS `rndis0` 固定设备侧 `192.168.7.2/24`（PC 可配 `192.168.7.1/24`） |

> 安全启动链 `SBC=True`：`UBOOT`/`TEE`/`BOOTIMG`/`ROOTFS` 均受 RSA-2048 签名校验。**不要修改/刷入未签名的 `UBOOT`、`NVRAM`、`SEC_RO`、`BOOTIMG1`、`ROOTFS1`、`pgpt`、`BMT_RSV` 等分区。**

### 2.2 NAND 分区表（`/proc/mtd`）

| MTD | 分区名 | 大小 | 当前用途 |
| :--- | :--- | ---: | :--- |
| — | `pgpt` | 768 KiB | GPT 分区表（只读保护） |
| mtd0 | `UBOOT` | 512 KiB | 签名 Little Kernel（只读保护） |
| mtd1 | `NVRAM` | 1 MiB | 原厂 MAC/射频校准（只读保护） |
| mtd2 | `BOOTIMG1` | 5.75 MiB | Slot A 2018 签名内核 + DTB |
| mtd3 | `BOOTIMG2` | 5.75 MiB | **闲置槽位回收** → `ubi3:models` → `/data/models` |
| mtd4 | `SEC_RO` | 512 KiB | 安全只读区（只读保护） |
| mtd5 | `MISC` | 512 KiB | A/B 槽位标志，固定指向 Slot A |
| mtd6 | `TEE1` | 1.5 MiB | Slot A 2018 签名 TEE |
| mtd7 | `TEE2` | 1.5 MiB | 闲置槽位 TEE（未动） |
| mtd8 | `ROOTFS1` | 45 MiB | Slot A 只读根文件系统（`ubi0`，挂载 `/`） |
| mtd9 | `ROOTFS2` | 45 MiB | **闲置槽位回收** → `ubi2:opt` → `/data/opt` |
| mtd10 | `USRDATA` | 19.125 MiB | `ubi1:useradata` → `/data`（persistent，约 13 MiB 可用） |
| — | `BMT_RSV` | 1.125 MiB | NAND 坏块保留池（只读保护） |

当前挂载关系：

```text
/                ubi0:aud8516p1v2-consys-slc-128-rootfs  (ro)
/data            ubi1_0/useradata                        (rw, noatime, compr=zlib)
/data/opt        ubi2:opt   <- mtd9 ROOTFS2               (rw, noatime, compr=zlib)
/data/models     ubi3:models <- mtd3 BOOTIMG2             (rw, noatime, compr=zlib)
/home/root       bind /data/root                          (rw)
/etc/shadow      bind /data/etc/shadow                    (rw 单文件)
```

### 2.3 `/data` 目录内容

| 路径 | 内容/用途 |
| :--- | :--- |
| `/data/etc/baseline-version` | `2018-v2.0.0-minimal` |
| `/data/etc/boot.d/` | 开机 hook（`10-time-sync.sh`、`90-airplay.sh`），由 `custom-boot.sh` 按文件名顺序执行 |
| `/data/etc/shairport-sync.conf` | 当前生效的 Shairport Sync 配置；最新样例在 `/data/opt/shairport/etc/` |
| `/data/etc/ringvol.conf` | 当前生效的按键/休眠/按键反馈配置 |
| `/data/etc/lighting.conf` | 当前生效的 O 键灯光设置（开关、仅播放时点亮、灯效、亮度、速度、各灯效独立 RGB 颜色） |
| `/data/etc/wpa_supplicant.conf` | 持久 Wi-Fi 配置（明文 PSK，权限 600） |
| `/data/etc/shadow` | root 密码（SHA-512 哈希），绑定挂载到 `/etc/shadow` |
| `/data/etc/dropbear/` | Dropbear Ed25519 主机密钥（首次启动自动生成） |
| `/data/root/` | root 家目录，绑定挂载到 `/home/root`；`.ssh/authorized_keys` 为 SSH 公钥；`shadow.backup` 为改密前备份 |
| `/data/opt/shairport/` | AirPlay bundle 安装目录（位于回收的 Slot B） |
| `/data/opt/shairport/{bin,lib,etc,share}` | 二进制（`shairport-sync`、`nqptp`、`ringvol`、`webctl`）、运行库、样例配置、ALSA 配置、`share/web/index.html` |
| `/data/opt/shairport/log/` | 运行日志（`shairport-sync.log`、`nqptp.log`、`ringvol.log`、`webctl.log`） |
| `/data/opt/shairport/run/` | 状态文件（`volume.level`、`playback.state`、`muted`、`sleeping`、`ringvol.sock`、`*.pid`） |
| `/data/models/` | 回收的 mtd3 空卷，预留给模型/其它数据，当前为空 |
| `/data/usr/bin/` | `custom-boot.sh`、`android-gadget-setup`、`dd-init-storage`、`dd-wifi`、`adbd` |
| `/data/usr/sbin/` | `dropbearmulti` 及其符号链接（`dropbear`、`dropbearkey`、`scp`） |
| `/data/nvram/`、`/data/dingdong/`、`/data/misc/` | 原厂遗留目录；不要修改 NVRAM 与 `/data/dingdong/etc/log.txt` |
| `/data/var/`、`/tmp/` | 运行期/临时数据 |

### 2.4 启动流程概览

1. UBOOT 校验 Slot A 的 `BOOTIMG1`、`TEE1`、`ROOTFS1` 后启动内核（`ubi.mtd=8`）
2. `android-gadget-setup` 配置 USB RNDIS + ADB，生成 `/run/systemd/system/dropbear.service` 和 `custom-boot.service`，随后启动 `custom-boot`
3. `custom-boot.sh`（位于 `/data/usr/bin/`）依次完成：
   - 停止原厂 `dingdong`、升级、抓流、日志等无用服务
   - 绑定 `/home/root -> /data/root`、`/etc/shadow -> /data/etc/shadow`
   - 初始化 96 MiB ZRAM swap 与 small-RAM VM 参数
   - 生成/启动 Dropbear（TCP 22）
   - 挂载 Slot B 回收卷 `/data/opt`、`/data/models`
   - 配置 USB RNDIS `192.168.7.2/24`，设置主机名
   - 读取 `/data/etc/wpa_supplicant.conf`，启动 `wpa_supplicant` + `udhcpc` 连 Wi-Fi
   - 清理残留原厂进程；按需保留调试服务（见 4.5 逃生开关）
   - 顺序执行 `/data/etc/boot.d/*.sh`（`10-time-sync.sh` → `90-airplay.sh`）
4. `90-airplay.sh` 启动 ringvol、webctl、NQPTP、Shairport Sync 并进入看护循环

---

## 3. 设备上的服务与操作说明

### 3.1 运行服务/进程一览

| 服务/进程 | 启动方式 | 作用与关键路径 |
| :--- | :--- | :--- |
| `adbd` | 系统 `android-tools-adbd` | USB ADB，**root shell**，不依赖 SSH/密码；用于部署、调试和忘记密码/key 时恢复 |
| `dropbear` | `/data/usr/bin/android-gadget-setup` 生成并启动 `dropbear.service` | SSH TCP 22，启动参数 `-F -E -r /data/etc/dropbear/dropbear_ed25519_host_key -s -p 22`（`-s` = 仅公钥登录） |
| `wpa_supplicant` + `udhcpc` | `custom-boot.sh` 根据 `/data/etc/wpa_supplicant.conf` 启动 | wlan0 连接 Wi-Fi 并通过 DHCP 取地址；配置有 `network={}` 才自动连接 |
| `10-time-sync.sh` | `/data/etc/boot.d` hook | 无 RTC，开机及运行中每 6 小时由 watchdog 触发校时：优先 HTTP `Date` 响应头，失败回退 NTP（`ntp.aliyun.com`、`pool.ntp.org`）；开机日志 `/tmp/custom-boot.log`，周期校时日志 `time-sync.log` |
| `90-airplay.sh watchdog` | `/data/etc/boot.d` hook | 每 30 秒检查/拉起 NQPTP、Shairport Sync、ringvol、webctl，每 6 小时触发一次校时；日志超过 512 KB 轮转为最后 200 行；启动时初始化音频 codec 路由、功放初始静音，若系统有 `iw` 则关闭 wlan0 省电 |
| `nqptp` | `90-airplay.sh`（AirPlay 2 模式） | AirPlay 2 的 PTP 时钟同步服务 |
| `shairport-sync` | `90-airplay.sh` | AirPlay 2（默认端口 7000）或 classic（端口 5000）接收与解码，使用 `/data/etc/shairport-sync.conf` |
| `ringvol` | `90-airplay.sh` | 读取 `/dev/input/event0`、`event1` 的音量/月亮/O 键，写软件音量、控制 LED 灯环与灯效、维护静音/休眠状态文件；监听 `run/ringvol.sock` 控制口 |
| `webctl` | `90-airplay.sh` | 监听 TCP 80 提供设置页与 JSON API；通过 `run/ringvol.sock` 读写灯光/反馈状态，不直接操作 LED 设备；休眠时也保持运行 |

`90-airplay.sh` 的行为：

- `sh /data/etc/boot.d/90-airplay.sh`：正常启动流程，清除休眠标记并拉起看护（开机会自动执行）
- `sh /data/etc/boot.d/90-airplay.sh stop`：停止 `shairport-sync` 和 `nqptp`（休眠时 ringvol 内部调用）
- `sh /data/etc/boot.d/90-airplay.sh start`：清除休眠标记并恢复服务（唤醒时 ringvol 内部调用）
- 只要 `/data/opt/shairport/run/sleeping` 存在，看护脚本就只保证 `ringvol` 和 `webctl` 存活，不启动 AirPlay/NQPTP

> 排障时看 `/tmp/custom-boot.log`（开机流程）、`/data/opt/shairport/log/*.log`（应用日志）、`/data/opt/shairport/run/*`（状态）。

### 3.2 音频、按键与灯光功能

Shairport Sync 5.8.2 源码在构建时打补丁（见 `scripts/build-airplay.sh`）：

- 单声道播放：双声道下混为 mono（设备只有一个小喇叭）
- 固定低音架 EQ：250 Hz 以下 +6 dB RBJ low shelf，带 -3 dB make-up 余量
- 设备侧 12 档软件音量：由 `ringvol` 写 `/data/opt/shairport/run/volume.level`，范围约 -22 dB ～ 0 dB（2 dB/档）；手机端滑条另用 60 dB、`dasl_tapered` 曲线
- 暂停/恢复/断流防噗声：pause 时立即刷新并重写 ALSA 尾部做淡出，重新打开/恢复时淡入；功放按 `accdet switch_control` 时序延后 35 ms 开启、先关功放再下电 codec
- 静音：淡出后关闭功放；恢复时开功放并淡入
- 灯环 `/dev/leds_control`：12 颗 LED 的 48 字节帧协议；固件不要写 `leds_en`（会导致整环闪烁 100 ms）

**设置分层（灯光与反馈互不绑定）**

- **灯光**（`/data/etc/lighting.conf`，O 键专属）
  - O 键短按：灯光总开关（默认关闭）
  - O 键长按（默认 ≥1500 ms）：切到下一个灯效并自动点亮
  - 6 种整环灯效：
    - `nightlight` 微光夜灯：12 颗暖色低亮常亮，床头柔光
    - `breathe` 呼吸：整环暖色明暗呼吸，深谷约 4% 到峰值 100%（速度 100 时约 3 秒周期）
    - `rainbow` 彩虹流转：全彩 HSV 色轮绕环旋转（速度 100 时约 3.2 秒一圈）并叠加与色相同向行进的整环单波亮度（每灯相位差 1/12 周期，亮度 8%–100%，约 1.2 秒走完一圈，串光下仍清晰流动）
    - `comet` 流星：暗底环（5%）+ 加宽彗星光弧旋转：约 2.5 颗灯宽的高亮头部（70%–100%，仅头部混入 40% 白提亮）+ 约 5 颗灯平滑衰减的纯色长尾，配合串光仍保持高对比；播放中加速（待机 1.6 秒/圈、播放 1.1 秒/圈，速度 100 时）
    - `candle` 烛光：针对 12 颗相邻串光、无法完全隔离的灯环，改为整环共用的不规则高频火焰闪烁（多个快慢不同步的周期叠加，主导频率约 1.4–4.4 Hz）+ 绕环行进的暖色高光波 + 少量单灯细闪（整环亮度下限约 1%、峰值 100%），不再是缓慢呼吸而像火焰跳动；`light_speed` 调整闪烁频率（默认饱和暖黄 255/220/0，可按模式调色）
    - `music` 音乐律动：红/绿/蓝三段各 4 颗 LED 跟随低/中/高频能量。由于成品音乐 RMS 偏高且体积压缩，改为节拍瞬态驱动：每段用快速跟随与慢速基线求差值，并按自适应范围归一化，再与全环闪光混合（各段 55% + 全环 45%），同段 4 颗同步从约 15% 跳到近 100% 亮度；各段保持与网页预览一致的饱和基色（红 255/70/24、绿 55/220/130、蓝 75/145/255），只改变亮度不混白；能量取自音量衰减前的 DSP 输入，不受手机/设备音量影响；静音或未播放时保留约 15% 暗底三段基色（避免低占空比下颜色被压暗失真），`light_speed` 调整快速跟随回落速度
  - 亮度 1–100%，动效速度 25–200%（网页以 0.25×–2.0× 倍数显示，刻度与滑块填充一致），即时生效并保存
  - **灯效颜色（每模式独立 RGB，`light_color_<mode> = r,g,b`，0–255）**：网页灯光页“灯效颜色”折叠区提供 R/G/B 三通道滑块，只作用于当前选中灯效并单独保存；“恢复初始设置”按钮把当前灯效恢复为该模式的内置默认颜色。单色类（`nightlight`/`breathe`/`candle`/`comet`）直接以该 RGB 发光（流星头部自动混入 40% 白提亮）；`rainbow`、`music` 保留多色结构，该 RGB 作为通道比例调整整体色调（`255,255,255` 为原色）。旧配置缺少这些键时用默认值。灯效颜色按 sRGB（与网页预览同一色彩空间）定义，输出前经 sRGB→线性查表再乘亮度/动效比例，使灯珠混色与网页显示一致（暖色不再发白），且调光时色相不漂移；状态指示单灯与音量条仍按原始 PWM 值输出
  - **仅在播放时点亮**（`light_only_when_playing`，默认关闭）：开启后只有 `playing` 状态点亮整环，待机/暂停/休眠时整环完全熄灭（音乐律动也不再保留暗底）；关闭时按原逻辑，只要灯光开关开着就持续显示。网页灯光页有对应总开关
  - 灯光默认独立于 AirPlay：未开启“仅在播放时点亮”时，休眠/静音只要灯开着就继续显示（夜灯可以整晚用）；关闭灯光（或仅播放模式下未播放）才回到单颗状态指示
- **按键与状态反馈**（`/data/etc/ringvol.conf`）
  - 音量键：12 档软件音量，按一下增减一档，显示琥珀色音量条；条停留时间由 `bar_hold_ms` 控制（默认 2000 ms）
  - 月亮键短按：播放中静音 ↔ 恢复；未播放进入休眠；休眠中唤醒并启动 AirPlay/NQPTP
  - 月亮键长按：音量重置到 12 档；如处于静音/休眠会同时解除并唤醒
  - 静音后流结束：等待 `mute_sleep_delay_seconds`（默认 5 秒）无新流后自动进入休眠；未静音的正常停播不进休眠，AirPlay 保持在线
  - **音量键反馈** 与 **休眠/静音指示** 完全分开设置（开关与亮度各自独立，均独立于灯光）：
    - `volume_feedback_enabled` / `volume_feedback_brightness`（0–100%）：琥珀色音量条；`bar_hold_ms` 控制停留时长（默认 2000 ms）
    - `status_feedback_enabled` / `status_feedback_brightness`（0–100%）：静音/休眠单颗微光 LED 及状态切换确认
    - 关闭任一项后对应按键功能照常，只是不再显示对应灯光
  - 兼容旧配置：只有旧的 `feedback_enabled` / `feedback_brightness` 时，两者分别作为上述音量/状态开关和亮度的回退值；写入新键后以新键为准
  - 单颗状态指示：灯环编号 `sleep_led_index`（当前 `8` = 月亮键旁边那颗，硬件实测）；RGB 当前 `3/3/3`（极暗）；休眠时在夜间窗口内超过 `night_off_minutes` 后熄灭（默认 22:00–07:00、10 分钟，可在网页“系统”页调整；起止时间相同则关闭自动熄灯）。该夜间自动熄灯只作用于休眠单灯指示，不关闭人为打开的灯光
- **同时发生时的显示优先级**
  1. 瞬时按键反馈：音量条、状态切换时约 1.5 秒的单灯确认
  2. 持久单灯状态指示：仅当灯光当前未点亮（关闭，或仅播放模式下未播放）且 `status_feedback_enabled` 开启时显示静音/休眠单灯（休眠遵循夜间自动熄灭）
  3. 灯光效果：灯光开启且（未设仅播放 或 正在播放）时整环显示当前灯效
  4. 全灭
- 视觉区分：灯光点亮时所有模式都至少展示整环（流星也保留暗底整环）；静音/休眠指示始终是单颗极暗 LED，不会与整环灯光混淆

### 3.3 配置文件与状态文件

| 文件 | 说明 |
| :--- | :--- |
| `/data/etc/ringvol.conf` | 月亮键/O 键键码（`moon_key=249`、`o_key=237`）、夜间时段、休眠夜间熄灯延时、静音后休眠延时、长按时长、休眠灯 RGB/位置、音量反馈 `volume_feedback_enabled`/`volume_feedback_brightness`/`bar_hold_ms`、状态反馈 `status_feedback_enabled`/`status_feedback_brightness`。修改后重启 `ringvol` 或整机生效 |
| `/data/etc/lighting.conf` | O 键灯光配置：`light_enabled`、`light_only_when_playing`、`light_mode`、`light_brightness`、`light_speed`，以及每个灯效独立的 `light_color_<mode> = r,g,b`（0–255，`mode` 为 `nightlight`/`breathe`/`rainbow`/`comet`/`candle`/`music`）。O 键和设置页会自动原子更新并保留注释；手工编辑后重启 `ringvol`（或 `SIGHUP`）生效 |
| `/data/etc/shairport-sync.conf` | `general`（名称、mono、60 dB tapered 音量）、`alsa`（`hw:0,0`、S16_LE）、`dsp`（loudness 补丁）、`sessioncontrol`（ringvol hooks）等 |
| `/data/etc/wpa_supplicant.conf` | Wi-Fi 网络配置；由 `dd-wifi` 或手工编辑维护 |
| `/data/etc/shadow` | root 密码哈希；绑定到 `/etc/shadow`，重启保留 |
| `/data/root/.ssh/authorized_keys` | 允许登录 root 的 SSH 公钥（Dropbear 读 `/home/root/.ssh/authorized_keys`，即同一绑定目录） |
| `/data/opt/shairport/run/volume.level` | 当前音量 1–12 |
| `/data/opt/shairport/run/playback.state` | `playing` / `stopped`，由 sessioncontrol hook 写入 |
| `/data/opt/shairport/run/muted` | 存在即静音状态 |
| `/data/opt/shairport/run/sleeping` | 存在即休眠状态，内容为进入休眠时的 epoch 时间，用于夜间灭灯计时 |
| `/data/opt/shairport/run/ringvol.sock` | ringvol 本地 Unix 控制口（0600）；webctl 通过它读取状态、修改灯光/反馈设置 |
| `/data/opt/shairport/run/*.pid` | 看护/服务进程 PID（含 `webctl.pid`） |
| `/tmp/dingdong.audio.meter` | shairport loudness 浮点阶段写的 3 段音频能量（8 字节：低/中/高 0–100、填充、毫秒时间戳，~20 Hz）；ringvol `music` 灯效读取，超过 400 ms 未更新按静默处理，位于 tmpfs 不写闪存 |

### 3.4 常用操作

**连接设备**

```powershell
cd D:\Code\DingdongMini2
.\vendor\platform-tools\adb.exe devices
.\vendor\platform-tools\adb.exe -s DDMINI2-000000 shell
```

- 当前设备的 ADB 序列号为 `DDMINI2-000000`（以 `adb devices` 为准）；USB 直连不需要密码，shell 默认为 `uid=0(root)`
- Wi-Fi 地址由路由器 DHCP 分配（用 `ip -4 addr show wlan0` 或 `dd-wifi` 输出查看）；USB RNDIS 设备侧固定 `192.168.7.2`

**状态与日志**

```bash
adb shell 'cat /data/etc/baseline-version; cat /data/opt/shairport/run/playback.state; cat /data/opt/shairport/run/volume.level; ls -la /data/opt/shairport/run'
adb shell 'ps | grep -E "shairport|nqptp|ringvol|webctl|dropbear" | grep -v grep'
adb shell 'netstat -ln 2>/dev/null | grep -E ":(22|80|7000|5000) "'
adb shell 'tail -n 40 /data/opt/shairport/log/shairport-sync.log'
adb shell 'tail -n 40 /data/opt/shairport/log/ringvol.log'
adb shell 'tail -n 40 /data/opt/shairport/log/webctl.log'
adb shell 'cat /tmp/custom-boot.log'
```

**Web 设置页 / JSON API**

- 地址：`http://<音箱IP>/`（端口 80；设备休眠时页面和服务仍在线）
- 页面提供灯光、按键/状态反馈、常用运行参数和运行状态；不包含 Wi-Fi、root 密码或系统重刷设置
- 页面无外部 CDN 依赖，手机可直接打开；顶栏实时胶囊 + Tab 导航（灯光 / 反馈 / 系统 / 状态），一次只显示一屏。手机端 Tab 固定在底部便于拇指操作；`≥700px` 的桌面/平板自适应为顶部 Tab 栏、加宽页面并排显示反馈双卡。右上角灯环预览为 SVG 连续圆环（12 段首尾相接），与设备实体灯环一致并随当前灯效/颜色/亮度/速度/播放状态实时变化（静音播放时音乐律动仍按设备实际行为继续跳动）；灯光页“灯效颜色”折叠区用 R/G/B 三滑块分别调整当前灯效颜色并保存；反馈页“休眠/静音指示”卡片可调单灯亮度、RGB 颜色（0–255）与位置（0–11，默认 8 为月亮键旁）；系统页含休眠开关、AirPlay 名称、夜间自动熄灯时段/延时、长按判定阈值与静音自动休眠等待；状态页展示当前状态。支持 `#light`/`#feedback`/`#system`/`#status` 直接定位与键盘方向键切换；切换/滑块修改后立刻写入配置并生效（AirPlay 改名会重启服务约 2 秒）
- API（请求体必须 `Content-Type: application/json`）：
  - `GET /api/status`：音量、播放/静音/休眠状态、`airplay_name`，以及 `light`（含 `colors.<mode>` 各灯效 RGB）、`feedback.volume`、`feedback.status`（含单灯 `r/g/b/index`）、`system`（`night_start`/`night_end`/`night_off_minutes`/`mute_sleep_delay_seconds`/`long_press_ms`）当前设置
  - `PUT /api/light`：`{"enabled":bool,"only_when_playing":bool,"mode":"nightlight|breathe|rainbow|comet|candle|music","brightness":1-100,"speed":25-200,"color_r":0-255,"color_g":0-255,"color_b":0-255,"reset_color":bool}`，字段可任选；`only_when_playing` 写入 `light_only_when_playing`；三个颜色字段必须同时提供，作用于当前（或同一请求中先切换到的）灯效，并写入 `light_color_<mode>`；`reset_color:true` 把当前（或同一请求先切换到的）灯效恢复为内置默认颜色并持久化
  - `PUT /api/feedback`：`{"volume_enabled":bool,"volume_brightness":0-100,"bar_hold_ms":300-10000,"status_enabled":bool,"status_brightness":0-100,"status_r":0-255,"status_g":0-255,"status_b":0-255,"status_index":0-11}`，字段可任选（音量键反馈与休眠/静音指示各自独立；单灯颜色按 PWM 值直通）
  - `PUT /api/sleep`：`{"sleeping":bool}`，等同月亮键短按的休眠/唤醒：`true` 立即写入休眠标志并停止 AirPlay/NQPTP（播放中也可强制休眠），`false` 清除休眠标志、显示音量条并重启 AirPlay 服务；网页“系统”页顶部有“休眠”开关
  - `PUT /api/system`：`{"night_start":"HH:MM","night_end":"HH:MM","night_off_minutes":0-1440,"mute_sleep_delay_seconds":0-120,"long_press_ms":300-5000,"airplay_name":"..."}`，字段可任选；时间/数值写入 `/data/etc/ringvol.conf` 并即时生效（夜间开始=结束则关闭夜间自动熄灯）；`airplay_name` 校验非空、≤63 字节、合法 UTF-8 且不含控制字符/引号/反斜杠，原子改写 `/data/etc/shairport-sync.conf` 的 `general.name`，未休眠时自动重启 AirPlay/NQPTP（约 2 秒中断），休眠中只保存待唤醒后生效
- `webctl` 只通过 `run/ringvol.sock` 转发设置，不直接写 `/dev/leds_control`；ringvol 仍是唯一 LED 控制者和配置持久化写入者
- 仅面向可信局域网：无登录/PIN 保护，不要将 80 端口映射到公网；不通过 HTTP 传输 Wi-Fi PSK（配网仍用 `dd-wifi`）
- 查看访问日志：`adb shell 'tail -n 40 /data/opt/shairport/log/webctl.log'`；服务异常时看护脚本会在 30 秒内拉起

**修改配置并重启**

- 通过 O 键或网页修改灯光、反馈与系统参数：自动写入 `/data/etc/lighting.conf` / `/data/etc/ringvol.conf`，无需重启；网页修改 AirPlay 名称写入 `/data/etc/shairport-sync.conf` 并自动重启 AirPlay/NQPTP
- 手动编辑 `/data/etc/ringvol.conf` 或 `/data/etc/lighting.conf`：`adb push` 后重启设备最稳妥；也可向 ringvol 发 `SIGHUP` 重新加载（`kill -HUP "$(cat /data/opt/shairport/run/ringvol.pid)"`）
- 手动修改 `/data/etc/shairport-sync.conf`：建议重启设备；重启只影响 AirPlay/服务配置（网页改 AirPlay 名称会自动重启服务，无需整机重启）
- 通用重启：`adb.exe -s DDMINI2-000000 reboot`
- 休眠/唤醒：按机身月亮键，或网页“系统”页顶部“休眠”开关（等价）；也可通过 USB 删除/创建 `/data/opt/shairport/run/sleeping` 不推荐手工模拟；灯光开关由 O 键或网页控制

**调试 ringvol 灯光**

```bash
adb shell '/data/opt/shairport/lib/ld-2.26.so --library-path /data/opt/shairport/lib /data/opt/shairport/bin/ringvol test 6'
adb shell '/data/opt/shairport/lib/ld-2.26.so --library-path /data/opt/shairport/lib /data/opt/shairport/bin/ringvol testidx 8'
adb shell '/data/opt/shairport/lib/ld-2.26.so --library-path /data/opt/shairport/lib /data/opt/shairport/bin/ringvol testmode rainbow 3000 30'
adb shell 'cat /data/opt/shairport/log/ringvol.log | tail -20'
```

- `ringvol test L` 显示 L/12 音量条，停留 `bar_hold_ms` 后关闭
- `ringvol testidx N` 显示第 N 颗单灯，停留 `bar_hold_ms` 后关闭
- `ringvol testmode <mode> [毫秒] [亮度]` 预览灯效（`mode` 为 `nightlight|breathe|rainbow|comet|candle|music`，默认 2000 ms）
- 测试命令直接写 LED，会短暂覆盖当前画面；daemon 正在运行时下一次刷新会重新接管，建议先通过网页/O 键验证或停掉 ringvol 再调试

**SSH 登录**

- 私钥：`~/.ssh/dingdong_mini2_ed25519`（本机）；公钥已安装到设备 `/data/root/.ssh/authorized_keys`
- 登录：`ssh -i ~/.ssh/dingdong_mini2_ed25519 root@<音箱IP>`
- 当前 Dropbear 已加 `-s`，**只接受公钥认证**；密码不能用于 SSH 登录
- 主机密钥：`/data/etc/dropbear/dropbear_ed25519_host_key`（每台设备首次启动自动生成）
- key-only 参数写入 `/data/usr/bin/android-gadget-setup` 中生成的 unit；修改 `/run/systemd/system/dropbear.service` 仅本次开机有效

**修改 root 密码（保留作本地 console/恢复凭据）**

由于 `/` 是只读 ubifs，只有 `/etc/shadow` 单文件绑定可写，直接运行 `passwd root` 会因 PAM 无法在只读 `/etc` 建临时文件而报 `Authentication token manipulation error`。使用本仓库脚本：

```powershell
& "C:\Program Files\Git\bin\bash.exe" -lc 'cd /d/Code/DingdongMini2 && bash scripts/set-device-password.sh'
```

脚本会隐藏输入两次密码，用 OpenSSL 在 PC 生成 SHA-512 crypt 哈希，通过 ADB 只替换 `/etc/shadow` 的 root 行；改密前备份到 `/data/root/shadow.backup`。当前设备 root 密码已从基线默认值 `dingdong` 修改（密码不在仓库中记录）。

**USB 恢复 SSH key / 密码（忘记了也能救）**

USB ADB 是独立的 root 通道，和 SSH、AirPlay、休眠状态无关：

```powershell
# 重装/更换 SSH 公钥（新的一行公钥覆盖即可吊销旧 key）
.\vendor\platform-tools\adb.exe -s DDMINI2-000000 push C:\path\to\new_key.pub /data/root/.ssh/authorized_keys
.\vendor\platform-tools\adb.exe -s DDMINI2-000000 shell 'chmod 600 /data/root/.ssh/authorized_keys; chown root:root /data/root/.ssh/authorized_keys'

# 恢复改密前的 shadow 备份
.\vendor\platform-tools\adb.exe -s DDMINI2-000000 shell 'cat /data/root/shadow.backup > /etc/shadow'

# 或者重新运行 scripts/set-device-password.sh 设置新密码
```

- `adb` 权限等价于设备的物理 root 权限；设备请放在可信环境，不要向公网暴露 SSH 22 端口
- 如果 ADB 也不可用，再走 `flashing/` 的 BROM/fastboot 恢复流程（见第 4 节）

### 3.5 当前限制

- 只实现 AirPlay 接收（AirPlay 2 或 classic 构建），没有语音助手、原厂云端/麦克风应用
- 单喇叭单声道 + 固定低音架 EQ；12 档设备侧音量；没有硬件混音器
- 静音是设备本地静音（降为 0 + 关功放），**不能反向让手机自动暂停**；手机进度条仍会继续
- 休眠时主动停止 AirPlay/NQPTP，手机会暂时看不到音箱，按月亮键唤醒后恢复；灯光若开着会继续亮，Web 设置页保持可访问
- Web 设置页当前只做灯光/反馈/常用运行参数（休眠开关、AirPlay 名称、夜间熄灯、按键/静音时间）/运行状态，不提供 Wi-Fi 密码、root 密码、固件刷写等系统设置
- 没有 RTC；离线 boot 时时间可能停在旧日期。联网后 boot hook 会校时，watchdog 运行中也每 6 小时自动重校一次以抵消晶振漂移；仍可手动运行 `/data/etc/boot.d/10-time-sync.sh`

---

## 4. 运维：Wi-Fi、刷机与恢复

### 4.1 Wi-Fi 配网/修改密码

设备提供 `dd-wifi`（`/data/usr/bin/dd-wifi`，位于 `/data`，重刷 USRDATA 后仍在）：

```powershell
# 连接 WPA/WPA2 网络（SSID 与密码各作为一个参数；带空格时内层双引号会原样传给设备端 sh）
.\vendor\platform-tools\adb.exe -s DDMINI2-000000 shell 'dd-wifi "<WiFi名称>" "<WiFi密码>"'

# 开放网络（不提供第二个参数即 key_mgmt=NONE）
.\vendor\platform-tools\adb.exe -s DDMINI2-000000 shell 'dd-wifi "<WiFi名称>"'
```

`dd-wifi` 会：

1. 写入 `/data/etc/wpa_supplicant.conf`（`chmod 600`），持久保存
2. 停止旧的 `wpa_supplicant`/`udhcpc`，重新关联并等待 `wpa_state=COMPLETED`
3. 通过 DHCP 取地址并打印 IP 和 SSH 命令；失败返回非 0

也可以手工编辑 `/data/etc/wpa_supplicant.conf`（参考当前文件结构）：

```text
ctrl_interface=/tmp/wpa_supplicant
update_config=1

network={
    ssid="<WiFi名称>"
    psk="<WiFi密码>"
    key_mgmt=WPA-PSK
}
```

然后重启设备即可自动连接（`custom-boot.sh` 只在文件里存在 `network={` 时启动 Wi-Fi）。配置包含明文 PSK，权限保持 `600`，不要提交到 Git 或发到公开场合。Web 设置页不接收/显示 Wi-Fi PSK，配网仍通过 `dd-wifi` 或 USB ADB 完成。

### 4.2 开机校时

- 设备没有电池 RTC，掉电后时钟会从旧日期开始，且原厂 systemd 已停用 `ntpd`
- `10-time-sync.sh` 在联网后先通过 HTTP `Date` 响应头（`connect.rom.miui.com/generate_204`、`www.baidu.com`、`captive.apple.com`）取 UTC，失败才尝试 NTP；运行中由 watchdog 每 6 小时重跑一次
- 需要手动校时：`adb shell sh /data/etc/boot.d/10-time-sync.sh`，或 `adb shell date -u -s 'YYYY-MM-DD HH:MM:SS'`
- 日志时间戳依赖校时成功

### 4.3 刷机流程与 NAND 备份

刷机入口在 `flashing/`，实际逻辑在 `vendor/mt8516-speaker-firmware/dingdong_setup.py`，完整说明见该仓库的 `docs/`。

**前置条件**

- 自备**支持数据传输**的 Micro-USB 数据线（原装线仅供电）
- Python venv 与依赖：`vendor/venv`，依赖见 `vendor/requirements-mtkclient.txt` 和 `flashing/0-check-ready.cmd`
- MTK BROM 驱动：`vendor/zadig-2.9.exe` 为 `VID_0E8D&PID_0003` 安装 WinUSB
- Platform-Tools 保持 r35.0.2（fastboot >=36 会卡在 `Fetching super`）

**顺序**

1. 运行 `flashing/0-check-ready.cmd` 检查 Python、adb/fastboot、Zadig、基准镜像 sha256
2. 运行 `flashing/1-wait-brom.cmd`；提示后按住 **Vol+ + Vol-** 插入数据 USB 线，进入 BROM 并锁定看门狗
3. 用 Zadig 对 `VID_0E8D&PID_0003` 安装 WinUSB，再运行一次 `1-wait-brom.cmd` 确认
4. 运行 `flashing/2-flash-a-baseline.cmd`：
   - 读取整个 128 MiB NAND 并写入 `backups/<时间戳>/`，做 PRBS-15 解包与 RSA/硬件校验
   - 通过 RAM-boot Fastboot 写入通用 `USRDATA` 并对齐 2018 签名 Slot A
   - 回收 Slot B 格式化 `ubi2:opt`（`/data/opt`）和 `ubi3:models`（`/data/models`）
5. 若中断，可用 `flashing/2b-resume-flash.cmd [备份目录]` 复用已有完整备份继续
6. mtkclient 在 BROM 握手时会在其工作目录生成 `hwparam.json`（`hwcode`/芯片 MEID/`socid` 缓存，可自动重建，不参与设备运行）；不要提交到 Git，建议移入对应 `backups/<时间戳>/hwparam.json` 保存（本机已整理为该位置）

> **注意**：重刷 `USRDATA` 会清掉 `/data` 上的 AirPlay bundle、SSH key、已修改的密码、Wi-Fi 配置和 ringvol 定制。刷完后需要重新配网（向导支持 `--wifi-ssid` / `--wifi-psk`），重新部署 AirPlay bundle、安装 SSH key、改密并应用 key-only 设置。  
> 原厂分区和签名边界不可修改；详细安全边界见 `vendor/mt8516-speaker-firmware/docs/hardware-notes.md`。

**救砖/恢复**

- 首选：USB ADB root shell（大部分误配置可直接修复）
- USRDATA 恢复：`vendor/mt8516-speaker-firmware/docs/02-root-adb-ssh.md` 中的 `flash_usrdata_adb.py` 可将备份的 `extracted/partitions/USRDATA.bin` 写回
- 最底层：按刷机流程重新进 BROM / fastboot；始终保留 `backups/<时间戳>/` 原始全量备份

### 4.4 可选逃生开关

在 `/data/etc/` 创建对应空文件并重启，可保留原厂/调试服务：

| 文件 | 效果 |
| :--- | :--- |
| `keep_btservice` | 保留 `6627_btservice.service`（原厂蓝牙服务，兼容旧脚本） |
| `keep_tty` | 保留 `serial-getty@ttyS0` 和 `getty@tty1` |
| `keep_debug_daemons` | 保留 dbus、udevd、journald、logind、ntpd、btservice、getty 等调试/日志服务 |

### 4.5 常用命令速查

| 目的 | 命令 |
| :--- | :--- |
| 查看 USB 设备 | `vendor/platform-tools/adb.exe devices` |
| 进入 root shell | `vendor/platform-tools/adb.exe -s DDMINI2-000000 shell` |
| 查看基线/状态 | `adb shell 'cat /data/etc/baseline-version; cat /data/opt/shairport/run/playback.state'` |
| 查看服务 | `adb shell 'ps \| grep -E "shairport\|nqptp\|ringvol\|webctl\|dropbear" \| grep -v grep'` |
| 查看日志 | `adb shell 'tail -n 50 /data/opt/shairport/log/shairport-sync.log'` |
| 灯光/反馈设置 | 浏览器打开 `http://<音箱IP>/`；或 `curl http://<音箱IP>/api/status` |
| O 键灯光 | 短按开/关灯光（是否仅播放时点亮由网页开关控制）；长按切换灯效并点亮 |
| 配网/改 Wi-Fi | `adb shell dd-wifi "<SSID>" "<PSK>"` |
| 修改 root 密码 | Git Bash 运行 `bash scripts/set-device-password.sh` |
| key 登录 | `ssh -i ~/.ssh/dingdong_mini2_ed25519 root@<音箱IP>` |
| 重启 | `adb.exe -s DDMINI2-000000 reboot` |
| 手动校时 | `adb shell sh /data/etc/boot.d/10-time-sync.sh` |
| 重新部署 AirPlay 包 | 推送 tar.gz → 解包运行 `install.sh`（会自动重启服务；需要时再整机重启） |
