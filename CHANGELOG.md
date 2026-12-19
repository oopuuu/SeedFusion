# 更新日志 / Changelog

## v1.0.3 (2026-12-19) — 取消「区域语言解锁」+ 跟进 nx2-flow 0.9.0 的 stand-in

- **内嵌 stand-in 模块升级到 nx2-flow 0.9.0 同源版本**：改用 Olmectron/kaihen `nx2-usb-romfs-autoloader-20261208.1` 分支的 standin 源码（数据段含 `SAC1` 服务列表、`SAV1` 存档落卡、`AOC1` DLC 读卡、`ROM1` prepared 映射四个槽位），编译产物与 nx2-flow 0.9.0 发布包里的 `standin.nso` 一致（56,229 字节）；SeedFusion 自己的 `NX2STANDIN-LNG1`「游戏语言」补丁已在源码中重新并入（`standin-lang.nso` 57,317 字节），构建不再依赖 docker，`standin/include` 内置了 fork 的 kaihen 头文件。
- **32 位游戏不再被写入 64 位 stand-in**：stand-in 模块是 AArch64 NSO，32 位游戏进程无法加载；此前在库里给 32 位游戏选了语言仍会被写进 `exefs/subsdkN`。现在按 `main.npdm` 的 META 标志（bit0=64 位）判断，32 位游戏一律跳过（语言也不会被篡改）；32 位游戏经 LayeredFS 以宿主 `main.npdm` 启动、存档由 SeedFusion 原有的备份/还原机制处理。

- **移除库页 `ZL` 语言弹窗里的「解除区域语言（写入补丁）」一行**：该功能是按游戏逐个逆向代码打补丁，内置规则只有《零 红蝶》一条，无法通用，选其它游戏只会提示“没有内置的区域补丁”；弹窗恢复为 16 项语言（4×4 网格）。
- **PC 转换器 v1.4（独立版）**：取消 NX2-FLOW 相关功能——不再提供「解压 exefs.nsp 以适配 nx2-flow」选项，只输出标准游戏目录（`exefs.nsp` + `romfs.bin` + `game.ini` + 可选 `control.nacp`/`icon.jpg`），不生成 `exefs/` 等多余文件夹（上一版 v1.3 生成的多余文件夹会让 SeedFusion 按 R3 回传时校验报错并导致游戏文件丢失）；转换器自带 Python 3.15.2 运行时（内置在软件根目录 `python/` 下，含 tkinter、compression.zstd、Pillow），解压后双击 `启动转换器.bat` 即可运行，电脑上无需安装 Python。
- 1.0.0–1.0.2 已写入过区域补丁的游戏不受影响：旧备份的检测与“任天堂兼容补丁 / 区域补丁互斥”保护仍在。要还原原版，把游戏目录下的 `exefs.nsp.bak`、`game.ini.bak` 改回 `exefs.nsp`、`game.ini` 并删掉多余的 `exefs.nsp` 即可（或继续用 1.0.2 关闭）。

## v1.0.2 (2026-12-18) — 转换后端对齐 SeedSwap 1.11.0

- 修正界面左上角版本号：应用版本与 SeedSwap 转换后端版本拆开，界面与 NACP 显示 `APP_VERSION`（v1.0.2），`VERSION` 仅用于 `game.ini` 的 SeedSwap 后端来源标记（1.11.0）。

### 转换后端（同步 SeedSwap v1.11.0）
- **NUP 转换兼容**：支持多个目录共享同一个文件项、允许包里存在未使用目录，并补齐目录 count 修复与目录树校验（PR62），可转换含共享文件项/空目录的 `.nup`（如《塞尔达传说：旷野之息》NS2 版）。
- **长动态段 / RomFS**：同步长动态段读取、RomFS 挂载路径匹配及 NRO 动态段扫描扩容（PR68）。
- **DLC 修正**：同步 `dlc_game.c` / `fixes.c` 中的 DLC 相关修复。
- **Stand-in 服务**：通过 kaiHEN Service Manager 为游戏申请原本被拒的真实服务，失败时再回退到空应答。

### PC 转换器 v1.2
- 同步 SeedSwap 1.11.0 的 `.nup` 读取规则：支持共享文件项、未使用目录、目录 count 修复和目录树校验。

### 其他
- 新增「金手指」视图：模组页可切换查看金手指，支持 `.pchtxt` 多段单独开关及 `.ips/.ips32` 写入。

## v1.0.1 (2026-12-18) — 运行期间防止息屏

### 新增
- **全程防息屏**：软件打开后在初始化阶段即禁止系统自动息屏与变暗（`appletSetAutoSleepDisabled(true)`、关闭自动休眠/变暗计时、每秒上报用户活跃），并在整个运行期间持续生效；MTP 传输、包转换、U 盘拷贝耗时较长时不会因息屏导致中断或失败。退出软件时恢复系统设置。

### 说明
- 本次仅修改 `source/plat_switch.c`，版本号升级到 1.0.1。

## v1.0.0 (2026-12-17) — 首个 SeedFusion 正式版

SeedFusion 是 SeedSwap-MTP 改名与重写后的首个正式版本。

### 新增 / 重写
- **全新触摸界面**：卡片式布局、手势滚动与拖拽、触摸按钮与弹窗、主页滚动条，重写 `ui.c` / `gfx.c`。
- **中英文界面切换**：右上角 `中 / EN` 按钮，全部界面文案本地离线切换，不联网、不调用任何在线翻译；语言选择写入 `config.ini`。
- **文件管理器**：支持 SD 卡与外接 U 盘文件的复制、移动、粘贴、新建目录与删除，全程触摸操作。
- **模组页**：统一查看、安装与移除 RomFS/LayeredFS 模组。
- **主页管理**：主页条目修复、更新提示隐藏/恢复。
- **按游戏选择语言**：库页 `ZL` 打开语言列表。
- **区域语言解锁**：内置 IPS32 区域补丁（首批《零 红蝶》）。

### 改进
- 游戏库、存档、转换页支持触摸与手势，存档覆盖前自动二次备份。
- USB 设备页在 U 盘直跑场景下体验优化；集成带 exFAT 碎片读取修复的 kaiHEN 20261208.1 + nx2-flow 整合包（独立 zip 发布）。
- 英文界面采用内置人工文案表（`source/i18n_table.c`），模板化占位符保持原格式（`%s`、`%d`、文件路径等不翻译）。

### 说明
- 本版本不含任何游戏内容、密钥或解密功能，仅用于个人合法备份。
- 数据目录继续使用 `SD:/switch/seedswap/`，兼容旧版本数据。

## 历史版本

SeedFusion v1.0.0 之前 SeedSwap-MTP 的更新记录已随旧仓库清理归档，其功能均并入 SeedFusion 1.0.0。