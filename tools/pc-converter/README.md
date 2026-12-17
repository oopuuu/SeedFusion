# PC 端转换器 · SeedSwap 转换器 v1.1

把 `.nup` 包（或已解包的明文 dump）**在电脑上**转成 SeedSwap-MTP 能跑的游戏目录，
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
- **U 盘**：`<盘根>/games/<id>`——就是 SeedSwap-MTP「U盘」页认的那一层

不需要密钥：`.nup` 里的内容是明文或 zstd / lz4b 压缩，本工具直接读，不解密。
加密的 NSP / XCI 请先用 hactool / nut 解成明文 dump 再来。

## 环境

- Windows + Python 3.14 以上（自带 `compression.zstd`，界面用 tkinter）。
- Python 3.13 及以下也能跑，但要先装 `python -m pip install zstandard`。
- 可选 Pillow：装了会把封面图缩成 256×256；没装就原样写进去。
- 常驻内存只有几 MB 的块，90 GB 的包也不会把内存吃爆，但目标盘要有足够空间。

## 图形界面

1. 双击 `SeedSwap转换器.pyw`（双击没反应就是 `.pyw` 没关联到 Python：Shift + 右键 → 打开方式 → `pythonw.exe`）。
2. 「1. 输入」选「.nup 包」或「解包目录」（含 `exefs/` 和 `romfs/` 的文件夹）。
3. 标题 / 发行商 / 版本会自动读出来，可以手改；一个包里有多份本体时用「标题」下拉换。
4. 「3. 输出位置」选 **U 盘**（`<盘根>/games/<id>`）、**SD 卡**（`switch/seedswap/games/<id>`）或普通文件夹。
   同一行右边两个勾：**覆盖已有同名游戏**、**转换后自校验（结构 + 哈希）**。
   自校验只读 romfs 的头和表（几十 KB 到几 MB），不碰数据区，90 GB 的包也是秒级；不想跑就取消。
5. 「开始转换」。有进度条和日志，结束会弹窗告诉目录；「打开输出目录」直接跳到 `games` 那一层。
   中途「取消」会把写了一半的目录删掉，不留垃圾。

## 命令行（批量）

```bat
python "SeedSwap转换器.pyw" --list --nup a.nup
python "SeedSwap转换器.pyw" --nup a.nup --out-root E:\ --layout usb --overwrite
python "SeedSwap转换器.pyw" --dump D:\dump\game --out-root E:\ --layout sd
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

## 许可与声明

与本仓库同许可 **GPL-2.0**。只用于你自己合法备份的游戏；本目录不含任何游戏内容，也不含任何密钥。

英文简述：a Windows GUI/CLI tool that converts a `.nup` (or an unpacked plaintext dump) into
`games/<title id>/` (`exefs.nsp` + `romfs.bin` + `game.ini` + optional `control.nacp` / `icon.jpg`) on
the PC, so a 90 GB package does not have to be converted on the console. Copy the resulting `games`
folder to `SD:/switch/seedswap/games/` or to `<drive>/games/`. No keys, no decryption.
