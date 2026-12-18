# SeedFusion v1.0.2

**English: [README.en.md](README.en.md)**

Switch 2 上的一个自制工具（NRO）：**电脑投包 / 卡上包 → 自动转换进游戏库 → 在库里一键换游戏**，
还可以把游戏库放到 U 盘上、由 kaiHEN 直接在 U 盘上运行游戏。界面支持**中文 / 英文实时切换**。

所有功能都不是单纯的融合，它的目的只有一个---解决SD卡容量小的痛点。
起初是机内SD卡容量越来越小了，但是想要安装游戏就需要双倍大的空间，于是MTP即时转换功能诞生了，它只要求你的SD卡有一份游戏空间就可转化进游戏库。
但是感觉SD卡容量还是不够用，于是USB挂载功能诞生了，它解决最大痛点就是大部分大游戏只要你外接硬盘/U盘不是太烂，就可以进行游玩。
其他小功能/文件管理器也是有了外接硬盘顺手做的，方便操作。

> SeedFusion 1.0.0 是原 SeedSwap-MTP 的延续（全新重写的界面与触摸交互、文件管理器、模组页、主页管理、
> 内置中英文切换等）。软件内部部分文件名、日志、配置路径仍沿用 `seedswap` 字样，用于兼容旧数据目录。
>
> **转换后端已对齐上游 SeedSwap 1.11.0 版本**（包解析、NUP/NSP/XCI 转换流程与库格式均与 SeedSwap 1.11.0 同源）。

---

## ⚠️ 警告与免责声明（请先阅读）

1. **本项目仅供个人学习、研究与技术交流使用，禁止任何形式的商业用途与盗版传播。**
2. **本项目与任天堂（Nintendo）没有任何关联，未获得任天堂的认可、授权或赞助。**
   “Nintendo”“Nintendo Switch”等是其各自权利人的商标，本文仅用于说明兼容性。
3. **本仓库不包含、不分发、不提供任何游戏内容、游戏镜像样本、密钥（title keys / prod.keys）、
   任天堂专有代码或任何盗版资源，也不提供任何获取游戏的途径。** 转换的对象只能是**你自己拥有并合法备份/导出的包**。
4. **本工具不进行任何解密，也不绕过任何加密、签名校验或访问控制。** 它只对**已解密**的包做格式转换与库管理，
   不接触密钥；工具运行所依赖的第三方自制环境（kaiHEN、nx2-flow 等）由各自项目及使用者自行负责。
5. **使用风险自担。** 修改主机系统、运行自制软件可能导致主机故障、数据丢失、存档损坏或被平台限制（Ban）等后果，
   作者不对因此产生的任何直接或间接损失负责。请在使用前备份主机与存档，并自行确认所在地区的法律法规。
6. 若您认为本项目的任何内容侵犯了您的合法权益，请通过 GitHub Issue 联系，我们会及时处理。
7. 下载或使用本项目即表示您已阅读并同意以上全部内容；如不同意，请立即停止使用并删除所有相关文件。

---

## 一、功能一览

| 能力 | 说明 |
|---|---|
| **MTP 投递盘** | 「MTP」页开启后，电脑上出现一个盘。拖入 `.nsp/.nsz/.xci/.xcz/.nup`，**边拷边转**，拷完即入库 |
| **卡上包转换** | 「转换」页列出卡上与 U 盘上的包，转换进库；可分别选择转换至 SD 卡或 U 盘 |
| **游戏库** | 一个游戏一个目录，多宿主槽位切换，每个游戏存档独立收好，切换时自动备份/恢复 |
| **U 盘扫描 / 转换 / 直跑** | 支持整盘卷、MBR、GPT；装好带 nx2 的 kaiHEN 后，游戏本体留在 U 盘、仅代码拷入宿主目录即可直接运行 |
| **exFAT 碎片盘优化** | 修正 kaiHEN `usbms` 对碎片 exFAT 的读取回退，U 盘游戏读取从约 3 MiB/s 提升到约 59 MiB/s |
| **模组管理** | 「模组」页统一查看、安装/移除游戏 RomFS/LayeredFS 模组；内置 applet guard，换手柄/软键盘/弹窗不再卡死 |
| **金手指** | 「模组」页可切到「金手指」，支持 `SD:/switch/seedswap/cheats/<标题 ID>/` 下的 `.pchtxt`（多段可单独开关）、`.ips/.ips32`；按 A 开关，按 X 写入游戏，重启生效 |
| **存档管理** | 「存档」页查看、备份、恢复各游戏存档，操作前自动另存备份 |
| **主页管理** | 「主页」页管理 Switch 主页的游戏条目与更新提示、修复主页条目、启动自制程序 |
| **文件管理器** | 触摸操作，支持 SD 卡与 U 盘文件的复制、移动、粘贴、新建目录、删除、可操作外接硬盘 |
| **按游戏选择语言** | 游戏库中按 `ZL` 打开语言列表，给游戏指定它“以为自己在跑的语言”，救回缺失中文显示的港版/亚版游戏 |
| **区域语言解锁** | 给区域被编译进代码的游戏安装区域补丁（IPS32，写入 `SD:/kaihen/exefs_patches`，不改动游戏文件；目前内置《零 红蝶》） |
| **全新触摸界面** | 卡片式布局、手势滚动/拖拽、右下角与底部操作按钮、弹窗与主页滚动条均支持触摸 |
| **中英文切换** | 界面右上角 `中 / EN` 按钮，切换全部界面文字（含弹窗、提示、日志页），纯本地离线，选择保存到 `config.ini` |
| **运行期间防息屏** | 软件打开后全程禁止系统自动息屏与变暗（退出时恢复），MTP 传输、包转换、U 盘拷贝耗时再长也不会因息屏中断 |
| **安全拔盘** | 「USB设备」页安全刷缓存并卸载，拔出前请先执行 |

---

## 🔧 重点：我们如何解决「U 盘运行游戏慢」

**问题根因**：kaiHEN 的 U 盘驱动 `usbms/usbms.c` 在打开文件时，只有**连续存放**的 exFAT 文件才会建立区段表（extent table，之后可以按大块直读）；一旦 `romfs.bin` 是**碎片文件**（被分成多段不连续的簇），它就不建区段表，回退给 FatFs **每次 512 字节**沿 FAT 簇链一段段读取。每次读取因此被拆成大量小 USB 命令，实测只有约 **3 MiB/s、17.3 万条 USB 命令**，游戏加载和运行明显卡顿。

**解决方法**：修改 kaiHEN 的 `usbms/usbms.c` —— 打开文件时调用 exFAT 的 `CREATE_LINKMAP` 命令，一次性走完整条 FAT 簇链，把碎片文件也建成完整的区段表；之后的读取按区段表大块直读，不再回退到 FatFs 的 512 字节逐簇读。整个过程只改这一个文件，不修改游戏文件。

**实测效果（《马里奥赛车世界》，同一只 U 盘 / 同一读卡器）**：

| 指标 | 修复前 | 修复后 |
|---|---|---|
| 读取速度 | 约 3 MiB/s | **约 59 MiB/s** |
| USB 命令数 | 约 17.3 万 | **约 1.75 万** |
| 实机体验 | 明显卡顿 | 《马里奥赛车世界》《辐射 4》均非常流畅 |

**发布方式**：Releases 只提供这一个修改过的文件，打包为 `kaiHEN-20261208.1-hen-main-exfat-fix.zip`，压缩包内路径为 `kaihen/bin/hen/main`（即改好的 hen `main`，319,201 字节，SHA-256 `AF6B4900FF3E24DAD53A6808BA8F9BEFE88A3EEC05D0FFE2BA4825C83BCA1E36`，基于 kaiHEN 20261208.1 + nx2-flow fork，仅替换了 exFAT 碎片读取这一处），并附带 `使用说明.txt`。

**⚠️ 本项目不提供整合包，以下三样必须一起配合才能用**：
1. **kaiHEN 20261208.1（底包）** —— 下载 `kaiHEN-20261208.1.zip`：<https://github.com/SeanHeuc/kaihen/releases/tag/20261208.1>
2. **nx2-flow fork（在 kaiHEN 20261208.1 上的 nx2 改版）** —— 下载 `kaihen-nx2-fork-20261208.1.zip`：<https://github.com/Olmectron/nx2-flow/releases/download/v0.8.2/kaihen-nx2-fork-20261208.1.zip> （解压到 SD 卡根目录覆盖；nx2-flow 项目：<https://github.com/Olmectron/nx2-flow>）
3. **本项目修改过的 hen `main`** —— 本页的 `kaiHEN-20261208.1-hen-main-exfat-fix.zip`（在 **kaiHEN 20261208.1 + nx2-flow fork** 的基础上仅修复 exFAT 碎片读取，解压覆盖 `SD:/kaihen/bin/hen/main`）。

前两者提供 nx2 的 RomFS 重定向环境（从 U 盘直跑游戏），本文件负责修复碎片 exFAT 读取慢；**三者缺一不可**——只装 nx2-flow/kaiHEN 不换本文件，U 盘游戏仍然只有约 3 MiB/s；只换本文件不装前两者，则没有 nx2 重定向环境，无法从 U 盘直跑。

**使用方法**：
1. 先装好上面第 1 项 kaiHEN 20261208.1，再用第 2 项 nx2-flow fork（`kaihen-nx2-fork-20261208.1.zip`）覆盖。
2. 先备份 SD 卡上的 `SD:/kaihen/bin/hen/main`（改名为 `main.bak` 或拷到电脑）。
3. 把下载的 `kaiHEN-20261208.1-hen-main-exfat-fix.zip` **解压到 SD 卡根目录**，解压后路径为 `SD:/kaihen/bin/hen/main`，覆盖原文件。
4. **完全关机再开机**（不是 Reload kaiHEN，也不是仅重启软件），让新的 hen 生效。
5. 从 U 盘启动游戏；可查看 `SD:/kaihen/layeredfs/usb-status.txt`，出现 `usbms: a file of N runs ... read straight from the drive` 即表示碎片文件已走区段表直读。

---

## 二、环境要求

- **Switch 2**（U 盘子系统仅支持 Switch 2 的 `usb:hs` 服务，Switch 1 不适用）。
- **kaiHEN 20261208.1 或更新版本**，并已安装自制加载环境（hbmenu / ounceshell）。
- **U 盘直跑**需要三样一起配合：**kaiHEN 20261208.1 底包 + nx2-flow fork 改版 + 本项目修改过的 hen `main`**。
  - kaiHEN 20261208.1：<https://github.com/SeanHeuc/kaihen/releases/tag/20261208.1>
  - nx2-flow fork：<https://github.com/Olmectron/nx2-flow/releases/download/v0.8.2/kaihen-nx2-fork-20261208.1.zip> （nx2-flow 项目：<https://github.com/Olmectron/nx2-flow>）
  先安装 kaiHEN 20261208.1 底包并覆盖 nx2-flow fork，然后把本项目 `kaiHEN-20261208.1-hen-main-exfat-fix.zip` 中的 `kaihen/bin/hen/main` 解压到 SD 卡根目录覆盖原文件（先备份），
  再**完全关机再开机**，详见上方「重点：我们如何解决 U 盘运行游戏慢」。**三者缺一不可**。
- U 盘分区：整盘一个卷（无分区表）、MBR、GPT 均可，文件系统 FAT32 / exFAT；游戏放在 `/games/<title id>/`。
- 速度参考：主机底部 USB-C（USB 3.2）约 86 MB/s；上方 USB-C（USB 2.0）/ 底座 USB-A 约 15 MB/s。大游戏建议插底部接口。

---

## 三、安装

1. 到 [Releases](https://github.com/yunwo-newbee/SeedFusion/releases/latest) 下载 `SeedFusion-v1.0.2.zip`（软件 + 英文免责声明 DISCLAIMER.md + 许可证 + 中英文 README 整合包）。
2. 解压后把其中的 `SeedFusion.nro` 放到 `SD:/switch/SeedFusion.nro`（`switch/` 下任意子目录均可，hbmenu 能扫描到）。
3. 主页 → hbmenu → 运行 **SeedFusion**。
4. 需要 U 盘直跑 / 修复 U 盘读速时：把 Release 里的 `kaiHEN-20261208.1-hen-main-exfat-fix.zip` 解压到 SD 卡根目录（内含 `kaihen/bin/hen/main`，先备份原文件），再完全关机重启。

**Releases 里各附件说明**：

| 附件 | 用途 |
|---|---|
| `SeedFusion-v1.0.2.zip` | **软件 + 英文免责声明 DISCLAIMER.md + 许可证 + 中英文 README 整合包**：解压后把 `SeedFusion.nro` 放进 `SD:/switch/` |
| `SeedFusion-PC-Converter-v1.2.zip` | **PC 端转换器**（Windows，`.pyw` + 使用说明）：在电脑上把 `.nup` 转成 `games/<id>/`，只支持 SeedFusion 库格式，拷到 `SD:/switch/seedswap/games/` 或 U 盘根目录 `games/` |
| `kaiHEN-20261208.1-hen-main-exfat-fix.zip` | **唯一修改过的 kaiHEN 文件**（压缩包内为 `kaihen/bin/hen/main`），修复 U 盘游戏读取慢；解压到 SD 卡根目录覆盖后完全关机重启。不再提供整包 kaiHEN |

> 数据目录沿用 `SD:/switch/seedswap/`，旧版本的数据（`games/`、`saves/`、`backups/`）可直接沿用，无需清空。

---

## 四、使用教程

### 1. 电脑投包（最常用）
1. 打开 SeedFusion，切到「MTP」页，按 `A` 开启。
2. 电脑资源管理器出现一个便携设备。
3. 把包拖进去，**拷完那一刻即已转换完成并入库**。
4. 电脑端弹出设备，Switch 上按 `B` 断开。

### 2. 转换卡上/U 盘上的包
1. 进入「转换」页，按 `Y` 刷新。
2. 选中包后按 `A`，选择「转换至 SD 卡」或「转换至 U 盘」。
3. 转换完成回到「游戏库」页即可看到游戏。

### 3. 在游戏库中切换游戏
1. 进入「游戏库」页，选中游戏按 `A` 切换。
2. 存档会自动按游戏 ID 收回各自槽位并在下次切换回来时恢复。
3. 选中游戏按 `ZL` 可打开语言列表，为其指定运行语言。

### 4. 从 U 盘直接运行
1. 确认「USB设备」页右栏显示 nx2 fork 已生效。
2. 「游戏库」页按 `L / R` 翻到 U 盘项目（排在列表末尾，带名字、发行商、版本与图标）。
3. 选中按 `A`：自动把宿主里的旧游戏收回卡上 → 拷贝该游戏的 `exefs.nsp` 到宿主目录 → 写入 `nx2.ini` 指向 `usb:/games/<id>/romfs.bin`。
4. 运行期间 **U 盘必须保持插入**，不要同时用 SeedFusion 读写该盘。
5. 在「USB设备」页按 `X` 安全卸载后再拔盘。

### 5. 存档 / 模组 / 主页 / 文件管理
- **存档页**：查看、备份、恢复存档；覆盖前会自动再备份一份。
- **模组页**：安装或移除已放入对应目录的模组；修改模组前请先退出正在运行的游戏。
- **主页页**：管理主页游戏条目、隐藏/恢复更新提示、修复主页条目。
- **文件管理器**：触摸操作，可在 SD 卡与 U 盘之间复制、移动、新建文件夹、删除文件。

### 6. 切换语言
- 点击界面右上角 **`中 / EN`** 胶囊按钮即可切换界面语言，开关状态写入 `SD:/switch/seedswap/config.ini` 的 `lang` 项（`zh` / `en`）。

### 7. 退出
- 按 `+` 退出软件；任何弹窗打开时 `+` 也可退出。退出前请确认没有正在进行的转换或写入任务。

---

## 五、按键速查

| 页面 | 按键 |
|---|---|
| 游戏库 | `A` 切换 / 从 U 盘运行，`ZL` 语言列表，`R3` 在 SD 与 U 盘间搬运，`X` 补丁，`Y` 删除，`-` 宿主，`+` 退出 |
| 转换 | `A` 转换选中包，`Y` 刷新，`L/R` 翻页 |
| 主页 / 存档 / 模组 | 页面底部有当前页的完整按键提示，支持触摸 |
| MTP | `A` 开启，`B` 断开 |
| USB设备 | `Y` 扫描，`A` 转换选中包，`X` 安全卸载 |
| 右上角 `中 / EN` | 触摸切换界面语言（任意页面可用） |

---

## 六、文件位置

```
SD:/switch/seedswap/
├── games/<title id>/        # 游戏目录：exefs.nsp、romfs.bin、control.nacp、icon.jpg、game.ini
├── saves/                   # 每个游戏独立存档槽
├── backups/                 # 备份
├── log.txt                  # 运行日志（每次启动重写，排障先看它）
└── config.ini               # 配置（含 lang 语言项）

U盘:/games/<title id>/       # 与卡上同结构
SD:/kaihen/contents/<宿主>/  # 从 U 盘运行时临时写入 exefs.nsp、nx2.ini、usbplay.txt
SD:/kaihen/exefs_patches/    # 区域补丁 IPS32（由 SeedFusion 写入）
SD:/kaihen/layeredfs/usb-status.txt  # 从 U 盘运行时的状态与排障信息
```

---

## 七、排障

| 现象 | 排查位置 |
|---|---|
| 从 U 盘运行提示无法启动 | `SD:/kaihen/layeredfs/usb-status.txt`、`SD:/kaihen/layeredfs/status.txt` |
| 转换 / 搬运 / 挂载失败 | `SD:/switch/seedswap/log.txt` |
| 提示 kaiHEN 需要更新 | 当前 kaiHEN 不是 nx2 fork，需先装 kaiHEN 20261208.1 并覆盖 nx2-flow fork（`kaihen-nx2-fork-20261208.1.zip`） |
| U 盘游戏读取慢 / 卡顿 | 把 Release 里的 `kaiHEN-20261208.1-hen-main-exfat-fix.zip` 解压到 SD 卡根目录覆盖 `kaihen/bin/hen/main` 并完全关机重启 |
| U 盘不识别 | 换底部 USB-C 口；确认分区为 MBR/GPT/整盘卷，文件系统 FAT32 或 exFAT |
| 装了模组后换手柄卡死 | 查看 `SD:/kaihen/seedswap-sig-status.txt` 的 `applet guard` 状态 |
| 界面显示 `?` | 预渲染字库只包含 GB2312 一级汉字及常用字符，生僻字/部分繁体可能缺字 |

---

## 八、已知限制

- 汉字字库为预渲染的 GB2312 一级 3755 字，二级生僻字与部分繁体显示为 `?`。
- 转换是单线程顺序进行，大包耗时主要在解压与写盘。
- U 盘直跑期间 U 盘不可拔出；对 `romfs.bin` 为只读访问。
- 英文界面文案为内置人工翻译，极少数长句在极小控件内可能被省略号截断。

---

## 九、自己编译

需要 devkitPro（devkitA64、libnx、libounce、portlibs 的 zstd/zlib/json-c）：

```bash
export DEVKITPRO=/opt/devkitpro
make -j8            # 产物 SeedFusion.nro
```

修改了中文界面文案需重新生成字库（需要 Python + Pillow + 字体文件）：

```bash
python assets/make_fonts.py
```

`Makefile` 中的 `VERSION` 是转换后端对齐的 SeedSwap 版本（写入 `game.ini` 的来源标记），NACP 版本号在 `nacptool` 那一行；修改后请 `rm -rf build` 全量重编。

---

## 十、引用的库、上游项目与具体方法

SeedFusion 基于 GPL-2.0 生态构建，完整源码位于本仓库（`source/`、`libhaze/`、`standin/`、`plugin/`、`third_party/`、`libhaze` 等）。

| 库 / 项目 | 许可证 | 本项目调用的内容 / 方法 |
|---|---|---|
| **SeedSwap**（Hinoaaaaaf212/SeedSwap，原始版本来自社区，**本项目转换后端已对齐 SeedSwap 1.11.0**） | GPL-2.0 | 转换后端与库格式来源：NSP/XCI/NUP 解析与解包、`nup_romfs()` 等转换流程、库目录结构（`exefs.nsp` + `romfs.bin` + `control.nacp`），以及部分原始文件头。本项目在其上重写界面（`ui.c`、`gfx.c`、`home.c` 等）、扩展 U 盘与模组/存档能力 |
| **libhaze**（neofaucheur） | GPL-2.0 | MTP 协议响应端：`haze::PtpResponder`、`haze::AsyncUsbServer`、`haze::FileSystemProxyImpl`、文件回调（Create/Write/Read/Close Session）等，用于电脑投递盘 |
| **libnx**（devkitPro） | ISC/Zlib | Switch 系统服务封装：`fs` 文件系统、`usb:hs` 域服务（OpenClientSession/QueryAvailableInterface/AcquireInterface/BindBuffer）、`hid` 触摸输入、`pad`/`applet`、线程与互斥量等 |
| **libounce** | 随 kaiHEN 提供 | Switch 2 运行时环境、图形与输入初始化、NRO 加载规格 |
| **kaiHEN**（底包：SeanHeuc/kaihen 20261208.1；上游：ouncebrew/kaihen） | GPL-2.0 | 运行时环境。本项目修改了 `usbms/usbms.c`：用 `CREATE_LINKMAP` 为碎片 exFAT 文件建区段表，解决 U 盘游戏读取慢的问题，并以单个文件形式发布 |
| **nx2-flow**（Olmectron） | GPL-2.0 / MIT | RomFS 重定向（读取 `nx2.ini` 将宿主 RomFS 指向 `usb:/games/<id>/romfs.bin`）；nx2-flow fork 包基于 kaiHEN 20261208.1 提供 nx2 改动 |
| **FatFs**（ChaN） | FatFs License | 挂载 FAT32/exFAT 并访问 U 盘文件：`f_mount`、`f_open`、`f_read`、`f_write`、`f_stat`、`f_mkdir`、`f_unlink`、`f_rename` 等，经 `diskio` 对接自写 USB 大容量存储驱动（Bulk-Only/SCSI） |
| **zstd**（含 zstd-zbic） | BSD-3-Clause / MIT | 解压 NSP/NUP 中的 zstd 压缩块：`ZSTD_createDStream`、`ZSTD_initDStream`、`ZSTD_decompressStream`、`ZSTD_decompressDCtx` 等 |
| **zlib** | Zlib | 压缩与校验辅助：`deflateInit2` / `deflate` / `deflateEnd`，及 stb 内部的 zlib 解码 |
| **json-c** | MIT | 解析游戏元数据与外部清单：`json_tokener_parse_ex`、`json_object_object_get`、`json_pointer_get` 等 |
| **stb_image / stb_image_write**（Sean Barrett） | MIT / Public Domain | 图标读取（`stbi_load_from_memory`）与重新编码（`stbi_write_jpg_to_func`） |
| **Ubuntu 字体 / 微软雅黑** | 各自字体许可（Ubuntu Font Licence 等） | 仅构建期由 `assets/make_fonts.py` 预渲染为 8-bit alpha 字库图集 `source/font_data.c`，运行时只查表贴图，不内置字体文件 |
| **devkitPro / devkitA64 / portlibs** | 各自许可 | 编译链与 `switch2` 运行库 |

### 上游项目说明
- 上游转换后端：<https://github.com/Hinoaaaaaf212/SeedSwap>（GPL-2.0）。本项目的包转换逻辑与其保持同源，**已对齐 SeedSwap 1.11.0 版本**，SeedFusion 的转换问题可先对照上游 1.11.0 确认是否同源；本仓库修复与增强的是界面、触摸、U 盘读写、模组/存档管理及中英文切换等。
- kaiHEN 20261208.1（底包）：<https://github.com/SeanHeuc/kaihen/releases/tag/20261208.1>（底包仓库；其上游为 <https://github.com/ouncebrew/kaihen>，GPL-2.0）
- nx2-flow / nx2-flow fork：<https://github.com/Olmectron/nx2-flow>（fork 包 <https://github.com/Olmectron/nx2-flow/releases/download/v0.8.2/kaihen-nx2-fork-20261208.1.zip>）
- libhaze：<https://github.com/neofaucheur/libhaze>

---

## 十一、许可证

- 本项目：**GPL-2.0-only**，全文见 [LICENSE](LICENSE)。
- Releases 中的 `kaiHEN-20261208.1-hen-main-exfat-fix.zip`（内含 `kaihen/bin/hen/main`）是 kaiHEN（GPL-2.0，20261208.1 底包来自 <https://github.com/SeanHeuc/kaihen>，上游 <https://github.com/ouncebrew/kaihen>）修改后的单个二进制文件，遵循 GPL-2.0；对应源码请以上游仓库及本说明所述 `usbms/usbms.c` 改动为准。
- 如果你再分发本项目的产物，请保留本许可证、上游许可证与源码地址，并遵守 GPL-2.0 的开源义务。

## 致谢

- SeedSwap 上游作者与社区（Hinoaaaaaf212/SeedSwap）
- SeanHeuc（kaiHEN 20261208.1 底包）
- ouncebrew（kaiHEN 上游）
- Olmectron（nx2-flow）
- neofaucheur（libhaze）
- ChaN（FatFs）
- devkitPro / libnx 社区