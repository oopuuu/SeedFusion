# PC 端转换器 · SeedFusion PC 转换器 v1.4（独立版，内置 Python）

把 `.nup` 包（或已解包的明文 dump）**在电脑上**转成 SeedFusion / SeedSwap 能跑的游戏目录，
省掉「在主机上转几个小时」这一步：

```
games/<title id>/
    exefs.nsp      代码镜像（宿主 NPDM + 游戏 META）
    romfs.bin      游戏数据（标准 RomFS 镜像，边解压边写）
    game.ini       库信息（名字 / 发行商 / 版本）
    control.nacp   有就带上
    icon.jpg       有就带上（自动缩到 256×256）
```

转完把整个 `games` 拷到卡上或盘上：

- **SD 卡**：`SD:/switch/seedswap/games/<id>`
- **U 盘**：`<盘根>/games/<id>`——就是 SeedFusion「U盘」页认的那一层

> **只支持标准游戏目录**：不生成 `exefs/` 解包目录，也不支持 NX2-FLOW 的模块 / 映射结构。
> 上一版 v1.3 的“解压 exefs.nsp 以适配 nx2-flow”选项已取消——它会在游戏目录里留下
> nx2-flow 用的多余文件夹，SeedFusion 按 R3 回传时会校验报错并导致该游戏文件丢失。
> 用 v1.3 转过的游戏目录请删掉重新用 v1.4 转换。

不需要密钥：`.nup` 里的内容是明文或 zstd / lz4b 压缩，本工具直接读，不解密。
加密的 NSP / XCI 请先用 hactool / nut 解成明文 dump 再来。

## 环境（脱离环境，自带 Python）

Release 里的 `SeedFusion-PC-Converter-v1.4.zip` 解压后是一个完整文件夹：

```
SeedFusion-PC-Converter-v1.4/
    启动转换器.bat          ← 双击这个启动图形界面
    SeedSwap转换器.pyw      ← 转换器本体（纯 Python 标准库）
    使用说明.txt
    python/                 ← 内置 Python 3.15.2 运行时（含 tkinter、compression.zstd、Pillow）
```

- 电脑上**不需要安装 Python**，也不依赖环境变量或注册表；整个文件夹可拷到别的 Windows 电脑直接用。
- 命令行请用内置解释器：`python\python.exe "SeedSwap转换器.pyw" ...`（见下）。
- 源码仓库里的 `SeedSwap转换器.pyw` 仍可直接用系统 Python 3.14+ 运行；`python/` 运行时只随 Release 压缩包分发。
- 常驻内存只有几 MB 的块，90 GB 的包也不会把内存吃爆，但目标盘要有足够空间。

## 图形界面

1. 双击 `启动转换器.bat`（或直接用内置 Python 运行 `python\pythonw.exe SeedSwap转换器.pyw`）。
2. 「1. 输入」选「.nup 包」或「解包目录」（含 `exefs/` 和 `romfs/` 的文件夹）。
3. 标题 / 发行商 / 版本会自动读出来，可以手改；一个包里有多份本体时用「标题」下拉换。
4. 「3. 输出位置」选 **U 盘**（`<盘根>/games/<id>`）、**SD 卡**（`switch/seedswap/games/<id>`）或普通文件夹。
   同一行右边两个勾：**覆盖已有同名游戏**、**转换后自校验（结构 + 哈希）**。
   自校验只读 romfs 的头和表（几十 KB 到几 MB），不碰数据区，90 GB 的包也是秒级；不想跑就取消。
5. 「开始转换」。有进度条和日志，结束会弹窗告诉目录；「打开输出目录」直接跳到 `games` 那一层。
   中途「取消」会把写了一半的目录删掉，不留垃圾。

## 命令行（批量）

```bat
python\python.exe "SeedSwap转换器.pyw" --list --nup a.nup
python\python.exe "SeedSwap转换器.pyw" --nup a.nup --out-root E:\ --layout usb --overwrite
python\python.exe "SeedSwap转换器.pyw" --dump D:\dump\game --out-root E:\ --layout sd
```

| 参数 | 作用 |
|---|---|
| `--layout usb` | 写到 `<root>/games/<id>` |
| `--layout sd` | 写到 `<root>/switch/seedswap/games/<id>` |
| `--layout dir` | 写到 `<root>/<id>` |
| `--name` / `--publisher` / `--version` / `--version-code` | 覆盖自动读出来的信息 |
| `--title-index N` | 包里有多份本体时选第 N 个（先用 `--list` 看） |
| `--host-npdm f` | 换一个宿主 NPDM（默认用内置的 1604 字节那份） |
| `--no-verify` | 写完不跑结构 / 哈希自校验（默认跑，只读表，很快） |

## 版本记录

- **v1.4**：取消 NX2-FLOW 相关功能（只输出标准游戏目录，不生成 `exefs/` 解包目录）；脱离环境，自带 Python 3.15.2 运行时（内置在压缩包的 `python/` 下）。
- **v1.3**：曾加入“解压 exefs.nsp 以适配 nx2-flow”选项——已废弃/取消。
- **v1.2**：对齐 SeedSwap 1.11.0 的 `.nup` 读取规则（共享文件项、未使用目录、目录 count 修复与目录树校验）。
- **v1.1**：转换后自校验（只读 romfs 头表，大包秒级）；界面加“转换后自校验”勾选，命令行 `--no-verify`。

## 它自己会做的检查

- `.nup` 文件头与每个文件条目的 SHA-256 都校验，包损坏直接报错，不写半成品（边读边算，不额外读盘）。
- 写完后按宿主的读法再走一遍：目录链、兄弟链、按名字哈希查找，逐项对文件清单和大小。
  只读 romfs 的头和那几张表，数据区不进内存——90 GB 的 `romfs.bin` 也是秒级；可用
  「转换后自校验」或 `--no-verify` 关掉。
- 写之前先看目标盘剩余空间，不够就拦下来（需要 romfs + 32 MB 起的代码镜像）。

## 做不到的事（和主机端一致）

- 不做主机侧的 compat 补丁和 fixes / compat_words（PC 端没有对应补丁表）。
- 不拆 DLC 目录（`.nup` 里的 addon 不会单独变成 dlc 目录）。
- 不解密：加密包先解包。
- 「添加进主页」仍然要在主机上做。
- 不支持 NX2-FLOW 的模块/目录结构（`exefs/` 解包目录、`romfs.map` 等）。

## 许可与声明

与本仓库同许可 **GPL-2.0**。只用于你自己合法备份的游戏；本目录不含任何游戏内容，也不含任何密钥。
内置 Python 运行时（`python/`，仅随 Release 压缩包分发）按 PSF License 分发，许可证见 `python/LICENSE.txt`。

英文简述：a Windows GUI/CLI tool (bundled standalone Python runtime in the release zip) that converts a
`.nup` (or an unpacked plaintext dump) into `games/<title id>/` (`exefs.nsp` + `romfs.bin` + `game.ini` +
optional `control.nacp` / `icon.jpg`) on the PC. Standard library folder only - no NX2-FLOW module /
`exefs/` folder is produced. Copy the resulting `games` folder to `SD:/switch/seedswap/games/` or to
`<drive>/games/`. No keys, no decryption.
