#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""SeedSwap 转换器 · PC 端

把一个 .nup 包（或已解包的明文 dump 目录）直接转成 SeedSwap-MTP 能跑的游戏目录：

    games/<title id>/
        exefs.nsp      代码镜像（宿主 NPDM + 游戏 META 字段）
        romfs.bin      游戏数据（标准 RomFS 镜像）
        game.ini       库信息
        control.nacp   可选
        icon.jpg       可选（256x256）

转换完把 games/<id> 整个拷到：
    SD 卡：SD:/switch/seedswap/games/<id>
    U 盘：<盘根>/games/<id>

不解密、不需要 prod.keys：.nup 里的文件是明文或 zstd/lz4b 压缩，本工具直接读。
加密的 NSP/XCI 请先用 hactool / nut 解成明文 dump 再来。

代码规格见《SeedSwap-游戏目录格式规范.md》。

注意：本工具只输出 SeedFusion / SeedSwap 认的标准游戏目录（exefs.nsp + romfs.bin 等），
不生成 exefs/ 解包目录，也不支持 NX2-FLOW 的模块/目录结构（那种多余目录会让主机端
R3 回传校验报错并导致游戏文件丢失）。
"""
from __future__ import annotations

import base64
import hashlib
import io
import os
import queue
import struct
import sys
import threading
import time
from pathlib import Path

MiB = 1 << 20
GiB = 1 << 30
EMPTY = 0xFFFFFFFF
NONE = 0xFFFFFFFF

MAX_ENTRIES = 1 << 26
META_MAX = 32 * MiB
STAGE_EXEFS_PAD = 32 * MiB
STAGE_EXEFS_ROOM = 4 * MiB
STAGE_EXEFS_MAX = 512 * MiB
STAGE_MAX_FILES = 16
NACP_SIZE = 0x4000
META_FIELDS = ((0x0C, 0x0D), (0x0E, 0x10), (0x14, 0x18), (0x1C, 0x20))

# 1604 字节的宿主 NPDM（kaiHEN 的 main.npdm 模板）。
# 转换出来的每个游戏都用它当宿主，只把游戏自己的 META 字段覆盖上去。
HOST_NPDM_B64 = ("""
TUVUQQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAIAA
AABAAAAAAAAAAAAAAABBQ0kwAAAAAAAAAAAAAAAAABAAAAAA/wAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAAAAAAA=
""")

VERSION = "1.4"


def align(n: int, a: int) -> int:
    return (n + a - 1) // a * a


def stage_image_size(unpadded: int) -> int:
    if unpadded <= STAGE_EXEFS_PAD:
        return STAGE_EXEFS_PAD
    return align(unpadded, MiB) + STAGE_EXEFS_ROOM


def fmt_bytes(n: float) -> str:
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024 or unit == "TB":
            return f"{n:.2f} {unit}" if unit != "B" else f"{int(n)} B"
        n /= 1024
    return f"{n:.2f} TB"


class ConvertError(Exception):
    pass


# ------------------------------------------------------------------ NPDM


def host_npdm() -> bytes:
    blob = base64.b64decode(HOST_NPDM_B64)
    if len(blob) != 1604:
        raise ConvertError("内置的宿主 NPDM 长度不对，请改用「从已转换游戏提取」")
    return blob


def host_npdm_from_exefs(path: Path) -> bytes:
    data = path.read_bytes()
    if data[:4] != b"PFS0":
        raise ConvertError(f"{path} 不是 exefs.nsp")
    count, names = struct.unpack_from("<II", data, 4)
    table = 16 + 0x18 * count
    for i in range(count):
        off, size, name_at = struct.unpack_from("<QQI", data, 16 + 0x18 * i)
        end = data.index(b"\0", table + name_at)
        if data[table + name_at:end] == b"main.npdm":
            at = table + names + off
            blob = data[at:at + size]
            if len(blob) != 1604:
                raise ConvertError(f"{path} 里的 main.npdm 是 {len(blob)} 字节，不是宿主 NPDM")
            return blob
    raise ConvertError(f"{path} 里没有 main.npdm")


def read_npdm_header(npdm: bytes):
    if len(npdm) < 0x80 or npdm[0:4] != b"META":
        raise ConvertError("main.npdm 不是 META 文件")
    aci = struct.unpack_from("<I", npdm, 0x70)[0]
    aci_size = struct.unpack_from("<I", npdm, 0x74)[0]
    if aci_size < 0x40 or aci + aci_size > len(npdm) or npdm[aci:aci + 4] != b"ACI0":
        raise ConvertError("main.npdm 里没有 ACI0 块")
    program_id = struct.unpack_from("<Q", npdm, aci + 0x10)[0]
    if not program_id:
        raise ConvertError("main.npdm 的 ACI0 没写程序 ID")
    return program_id


def merged_npdm(host: bytes, game: bytes) -> bytes:
    out = bytearray(host)
    for a, b in META_FIELDS:
        out[a:b] = game[a:b]
    return bytes(out)


# ------------------------------------------------------------------ LZ4 block


def lz4_block(src: bytes, raw: int) -> bytes:
    """纯 Python 的 LZ4 block 解压（.nup 里 lz4b 编码的每一块用它）。"""
    dst = bytearray()
    i, n = 0, len(src)
    while i < n:
        token = src[i]
        i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        if lit:
            dst += src[i:i + lit]
            i += lit
        if i >= n:
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        if off == 0 or off > len(dst):
            raise ConvertError("lz4b 数据块损坏（回溯距离越界）")
        ml = token & 0x0F
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - off
        for k in range(ml):
            dst.append(dst[start + k])
    if raw is not None and len(dst) != raw:
        raise ConvertError(f"lz4b 解压长度不对：{len(dst)} != {raw}")
    return bytes(dst)


# ------------------------------------------------------------------ .nup 读取


class Limited:
    """把文件的一段当成独立文件对象读。"""

    def __init__(self, fh, off: int, size: int):
        self.fh, self.off, self.left = fh, off, size
        self.fh.seek(off)

    def read(self, n: int = -1) -> bytes:
        if n is None or n < 0:
            n = self.left
        n = min(n, self.left)
        if n <= 0:
            return b""
        blob = self.fh.read(n)
        self.left -= len(blob)
        return blob


class Nup:
    """NUP v1（a55uka 规格）容器读取器：只读表头与目录，数据按需流式解出。"""

    CODEC_RAW, CODEC_ZSTD, CODEC_LZ4B = 0, 1, 2

    def __init__(self, path: Path):
        self.path = Path(path)
        self.size = self.path.stat().st_size
        with open(self.path, "rb") as fh:
            head = fh.read(0x80)
            if len(head) < 0x80 or head[:4] != b"NUP\x01":
                raise ConvertError("这不是 .nup 文件（文件头不是 NUP\\x01）")
            toc_off, toc_size = struct.unpack_from("<QQ", head, 8)
            digest = head[0x18:0x38]
            ntitles = struct.unpack_from("<I", head, 0x48)[0]
            if toc_off < 0x80 or toc_size < 0x30 or toc_off + toc_size > self.size:
                raise ConvertError("文件表超出文件范围，包被截断了")
            fh.seek(toc_off)
            toc = fh.read(toc_size)
        if len(toc) != toc_size:
            raise ConvertError("文件表读不全")
        if hashlib.sha256(toc).digest() != digest:
            raise ConvertError("文件表校验失败：包损坏了")
        if toc[:4] != b"TOC\x01":
            raise ConvertError("文件表格式不认识（不是 TOC\\x01）")
        n_dir, = struct.unpack_from("<Q", toc, 8)
        n_file, = struct.unpack_from("<Q", toc, 0x10)
        names_off, names_size = struct.unpack_from("<QQ", toc, 0x18)
        if not ntitles or ntitles != struct.unpack_from("<I", head, 0x48)[0] or \
           n_dir < 2 * ntitles or n_dir > MAX_ENTRIES or n_file > MAX_ENTRIES:
            raise ConvertError("文件表布局不认识")
        self.toc = bytearray(toc)
        self.ntitles, self.ndirs, self.nfiles = ntitles, n_dir, n_file
        self.dirs_at = 0x30 + 0x40 * ntitles
        self.files_at = self.dirs_at + 0x18 * n_dir
        self.children_at = self.files_at + 0x50 * n_file
        if self.children_at > names_off or names_off > toc_size or names_size > toc_size - names_off:
            raise ConvertError("文件表不一致：包损坏了")
        self.names_at, self.names_size = names_off, names_size
        capacity = (names_off - self.children_at) // 4
        self._repair_counts(capacity)
        self.nchildren = sum(self.dir(i)["count"] for i in range(n_dir))
        if self.nchildren > capacity:
            raise ConvertError("文件夹条目损坏：包损坏了")
        for i in range(n_dir):
            d = self.dir(i)
            if (d["name_len"] and d["name_off"] + d["name_len"] > names_size) or \
               d["first"] + d["count"] > self.nchildren:
                raise ConvertError("文件夹条目损坏：包损坏了")
        self.titles = []
        for i in range(ntitles):
            r = 0x30 + 0x40 * i
            title_id, root, exefs, romfs, ver = struct.unpack_from("<QIIII", toc, r)
            kind = toc[r + 24]
            blob_off, = struct.unpack_from("<Q", toc, r + 32)
            blob_size, = struct.unpack_from("<I", toc, r + 40)
            self.titles.append({
                "index": i, "title_id": title_id, "root": root, "exefs": exefs, "romfs": romfs,
                "version": ver, "kind": kind, "blob_off": blob_off, "blob_size": blob_size,
            })
        self.check_tree()

    # ---- 基础结构

    def name(self, entry_at: int, name_off: int, name_len: int) -> bytes:
        return bytes(self.toc[self.names_at + name_off: self.names_at + name_off + name_len])

    def _repair_counts(self, capacity: int) -> None:
        """兼容包中部分目录 count 为 0 的情况：按下一个目录的起始位置推算。"""
        wrong = []
        for d in range(self.ndirs):
            e = self.dir(d)
            first, ends = e["first"], e["first"] + e["count"]
            nxt = self.dir(d + 1)["first"] if d + 1 < self.ndirs else capacity
            if ends == nxt or (d + 1 == self.ndirs and ends <= nxt):
                continue
            if e["count"] or nxt < first or d + 1 == self.ndirs or len(wrong) == 64:
                return
            wrong.append(d)
        for d in wrong:
            first = self.dir(d)["first"]
            nxt = self.dir(d + 1)["first"]
            struct.pack_into("<I", self.toc, self.dirs_at + 0x18 * d + 12, nxt - first)

    def dir(self, i: int) -> dict:
        at = self.dirs_at + 0x18 * i
        name_off, name_len, first, count = struct.unpack_from("<IIII", self.toc, at)
        return {"name": self.name(at, name_off, name_len), "name_off": name_off,
                "name_len": name_len, "first": first, "count": count}

    def check_tree(self) -> None:
        """按 SeedSwap 1.11.0 规则校验目录树：允许不同目录共享文件项和未使用目录，
        但拒绝同一目录内重复项、越界引用、共享目录树与环。"""
        total_nodes = self.ndirs + self.nfiles
        seen = bytearray(total_nodes)
        slots = bytearray((self.nchildren + 7) // 8)
        for i in range(self.ndirs):
            d = self.dir(i)
            first, count = d["first"], d["count"]
            for k in range(first, first + count):
                bit = 1 << (k & 7)
                if slots[k >> 3] & bit:
                    raise ConvertError("包的文件夹不构成目录树：包损坏了")
                slots[k >> 3] |= bit
                if self.child_at(k) >= total_nodes:
                    raise ConvertError("包的文件夹不构成目录树：包损坏了")
        dirs = []
        for t in self.titles:
            root = t["root"]
            if root >= self.ndirs or seen[root]:
                raise ConvertError("包的文件夹不构成目录树：包损坏了")
            seen[root] = 1
            dirs.append(root)
        i = 0
        while i < len(dirs):
            d = self.dir(dirs[i])
            i += 1
            first, end = d["first"], d["first"] + d["count"]
            for k in range(first, end):
                v = self.child_at(k)
                if seen[v]:
                    raise ConvertError("包的文件夹不构成目录树：包损坏了")
                seen[v] = 1
                if v < self.ndirs:
                    dirs.append(v)
            for k in range(first, end):
                v = self.child_at(k)
                if v >= self.ndirs:
                    seen[v] = 0

    def child_at(self, k: int) -> int:
        return struct.unpack_from("<I", self.toc, self.children_at + 4 * k)[0]

    def file(self, i: int) -> dict:
        at = self.files_at + 0x50 * i
        name_off, name_len = struct.unpack_from("<II", self.toc, at)
        size, off, stored = struct.unpack_from("<QQQ", self.toc, at + 8)
        sha = self.toc[at + 0x20: at + 0x40]
        codec = self.toc[at + 0x40]
        return {"name": self.name(at, name_off, name_len), "size": size, "off": off,
                "stored": stored, "sha256": sha, "codec": codec}

    def children(self, dir_i: int):
        d = self.dir(dir_i)
        for k in range(d["count"]):
            v = self.child_at(d["first"] + k)
            if v < self.ndirs:
                yield True, v            # 目录
            else:
                yield False, v - self.ndirs  # 文件

    # ---- 数据

    def stream_file(self, entry: dict):
        with open(self.path, "rb") as fh:
            if entry["codec"] == self.CODEC_RAW:
                lim = Limited(fh, entry["off"], entry["stored"])
                left = entry["stored"]
                while left:
                    chunk = lim.read(min(4 * MiB, left))
                    if not chunk:
                        raise ConvertError(f"{entry['name']!r} 没读到头")
                    left -= len(chunk)
                    yield chunk
            elif entry["codec"] == self.CODEC_ZSTD:
                yield from self._stream_zstd(fh, entry)
            elif entry["codec"] == self.CODEC_LZ4B:
                yield from self._stream_lz4b(fh, entry)
            else:
                raise ConvertError(f".nup 里的压缩方式 {entry['codec']} 不认识")

    def _stream_zstd(self, fh, entry: dict):
        """zstd 增量解压：Python 3.14+ 用标准库 compression.zstd，否则用 zstandard 包。"""
        try:
            import compression.zstd as zstd  # Python 3.14+
        except ImportError:
            try:
                import zstandard as zstd
            except ImportError:
                raise ConvertError("这个包用了 zstd 压缩，需要 Python 3.14+ 或先装 zstandard："
                                   "python -m pip install zstandard")
        lim = Limited(fh, entry["off"], entry["stored"])
        dec = zstd.ZstdDecompressor()
        left = entry["size"]
        pending = lim.read(1 * MiB)
        if not pending:
            raise ConvertError(f"{entry['name']!r} 的压缩数据读不到")
        while left > 0:
            chunk = dec.decompress(pending, min(4 * MiB, left))
            pending = b""
            if chunk:
                left -= len(chunk)
                yield chunk
                continue
            if dec.eof:
                break
            pending = lim.read(1 * MiB)
            if not pending:
                raise ConvertError(f"{entry['name']!r} 解压不完整")
        if left:
            raise ConvertError(f"{entry['name']!r} 解压出来少了 {left} 字节")

    def _stream_lz4b(self, fh, entry: dict):
        lim = Limited(fh, entry["off"], entry["stored"])
        head = lim.read(16)
        if len(head) < 16 or head[:4] != b"LZ4B":
            raise ConvertError(f"{entry['name']!r} 的 lz4b 头损坏")
        shift, blocks = struct.unpack_from("<II", head, 4)
        if shift < 12 or shift > 16:
            raise ConvertError(f"{entry['name']!r} 的 lz4b 块大小不对")
        table = lim.read((blocks + 1) * 8)
        offs = struct.unpack_from("<%dQ" % (blocks + 1), table, 0)
        left_data = entry["off"] + entry["stored"]
        for i in range(blocks):
            a, b = offs[i], offs[i + 1]
            if b <= a:
                raise ConvertError(f"{entry['name']!r} 的 lz4b 块长度异常")
            raw = min(1 << shift, entry["size"] - (i << shift))
            blob = lim.read(b - a)
            if len(blob) != b - a:
                raise ConvertError(f"{entry['name']!r} 的 lz4b 块读不全")
            yield blob if len(blob) == raw else lz4_block(blob, raw)

    def read_file(self, entry: dict) -> bytes:
        return b"".join(self.stream_file(entry))

    # ---- 元数据（NACP / icon / 名称）

    def blob(self, title: dict) -> bytes:
        if title["blob_size"] < 8:
            return b""
        with open(self.path, "rb") as fh:
            fh.seek(title["blob_off"])
            return fh.read(title["blob_size"])

    @staticmethod
    def blob_field(blob: bytes, want: int):
        at = 0
        n = len(blob)
        while at + 8 <= n:
            typ, ln = struct.unpack_from("<H", blob, at)[0], struct.unpack_from("<I", blob, at + 4)[0]
            if ln > n - at - 8:
                break
            if typ == want and ln:
                return blob[at + 8: at + 8 + ln]
            at += 8 + ln
        return None

    def title_meta(self, title: dict) -> dict:
        meta = {"name": "", "publisher": "", "version": "", "nacp": None, "icon": None}
        blob = self.blob(title)
        if not blob:
            return meta

        def text(field):
            if not field:
                return ""
            if field[:3] == b"\xff\xd8\xff" or field[:8] == b"\x89PNG\r\n\x1a\n":
                return ""
            try:
                s = field.decode("utf-8", "ignore")
            except Exception:
                return ""
            s = s.split("\0")[0].strip()
            return s if all(31 < ord(c) for c in s) else ""

        meta["name"] = text(self.blob_field(blob, 5))
        meta["publisher"] = text(self.blob_field(blob, 6))
        meta["version"] = text(self.blob_field(blob, 4))
        nacp = self.blob_field(blob, 2)
        if nacp and len(nacp) >= NACP_SIZE and any(nacp[:NACP_SIZE]):
            meta["nacp"] = nacp[:NACP_SIZE]
            if not meta["name"]:
                meta["name"] = nacp[:0x200].split(b"\0")[0].decode("utf-8", "ignore").strip()
            if not meta["publisher"]:
                meta["publisher"] = nacp[0x200:0x300].split(b"\0")[0].decode("utf-8", "ignore").strip()
        icon = self.blob_field(blob, 3)
        if icon and 16 <= len(icon) <= 2 * MiB and icon[:3] == b"\xff\xd8\xff":
            meta["icon"] = icon
        return meta

    # ---- 选标题（和主机端 nup_open 的取舍一致）

    def pick(self, base_index: int | None = None) -> dict:
        bases = [t for t in self.titles if t["kind"] == 0 and t["exefs"] != NONE]
        if not bases:
            raise ConvertError("这个 .nup 里没有本体的代码（只有更新包或缺代码）")
        if base_index is None:
            s2 = [t for t in bases if (t["title_id"] >> 56) == 0x04]
            zero = [t for t in bases if (t["title_id"] & 0xFFF) == 0]
            base = (s2 or zero or bases)[0]
        else:
            base = next((t for t in bases if t["index"] == base_index), bases[0])
        newest = base
        for t in self.titles:
            if t["kind"] != 1 or t["exefs"] == NONE:
                continue
            if (t["title_id"] & 0x00FFFFFFFFFFF000) != (base["title_id"] & 0x00FFFFFFFFFFF000):
                continue
            cur_s2 = (newest["title_id"] >> 56) == 0x04
            t_s2 = (t["title_id"] >> 56) == 0x04
            if cur_s2 and not t_s2:
                continue
            if newest["index"] == base["index"] or (t_s2 and not cur_s2) or \
               (t_s2 == cur_s2 and t["version"] > newest["version"]):
                newest = t
        patch = newest if newest["index"] != base["index"] and newest["romfs"] != NONE else None
        if base["romfs"] == NONE and patch is None:
            raise ConvertError("本体的游戏数据是空的，包里也没有能补上的更新")
        return {"base": base, "patch": patch, "newest": newest}


# ------------------------------------------------------------------ 虚拟目录树


class VDir:
    __slots__ = ("name", "dirs", "files", "parent", "off", "sibling")

    def __init__(self, name: bytes, parent=None):
        self.name = name
        self.dirs: list[VDir] = []
        self.files: list[dict] = []
        self.parent = parent
        self.off = 0
        self.sibling = EMPTY


class DiskFile:
    """磁盘上的文件，写 romfs 时按块流出来。"""

    def __init__(self, path: Path, size: int):
        self.path, self.size, self.sha256 = path, size, None

    def stream(self):
        with open(self.path, "rb") as fh:
            left = self.size
            while left:
                chunk = fh.read(min(4 * MiB, left))
                if not chunk:
                    raise ConvertError(f"{self.path} 在转换过程中变短了")
                left -= len(chunk)
                yield chunk


class NupFile:
    """`.nup` 里的一个文件，边解压边流出来。"""

    def __init__(self, nup: Nup, entry: dict):
        self.nup, self.entry = nup, entry
        self.size = entry["size"]
        self.sha256 = entry["sha256"].hex()

    def stream(self):
        yield from self.nup.stream_file(self.entry)


def tree_from_dir(root: Path) -> VDir:
    def visit(path: Path, parent: VDir | None) -> VDir:
        node = VDir(path.name.encode() if parent else b"", parent)
        for entry in sorted(os.scandir(path), key=lambda e: e.name.encode()):
            p = Path(entry.path)
            if entry.is_symlink():
                raise ConvertError(f"不支持符号链接：{p}")
            if entry.is_dir(follow_symlinks=False):
                node.dirs.append(visit(p, node))
            elif entry.is_file(follow_symlinks=False):
                node.files.append({"name": p.name.encode(), "parent": node,
                                   "src": DiskFile(p, entry.stat().st_size)})
        return node

    return visit(root, None)


def tree_from_nup(nup: Nup, base_i: int, patch_i: int | None) -> VDir:
    def build(idx0: int, idx1: int | None, name: bytes, parent: VDir | None) -> VDir:
        node = VDir(name, parent)
        ordered: list[tuple[bool, object, bytes]] = []   # (is_dir, id, name)
        for side, idx in ((0, idx0), (1, idx1)):
            if idx is None or idx == NONE:
                continue
            for is_dir, i in nup.children(idx):
                nm = nup.dir(i)["name"] if is_dir else nup.file(i)["name"]
                if not nm:
                    raise ConvertError("游戏数据里有空名字的目录项，包损坏了")
                hit = None
                for k, (d, v, n) in enumerate(ordered):
                    if d == is_dir and n == nm:
                        hit = k
                        break
                if hit is not None:
                    if side == 1:
                        ordered[hit] = (is_dir, i, nm)   # 更新覆盖本体
                    continue
                ordered.append((is_dir, i, nm))
        for is_dir, i, nm in ordered:
            if is_dir:
                sub1 = None
                if idx1 is not None and idx1 != NONE:
                    for d2, j in nup.children(idx1):
                        if d2 and nup.dir(j)["name"] == nm:
                            sub1 = j
                            break
                node.dirs.append(build(i, sub1, nm, node))
            else:
                entry = nup.file(i)
                node.files.append({"name": nm, "parent": node, "src": NupFile(nup, entry)})
        node.dirs.sort(key=lambda d: d.name)
        node.files.sort(key=lambda f: f["name"])
        return node

    return build(base_i, patch_i, b"", None)


# ------------------------------------------------------------------ RomFS


def bucket_count(n: int) -> int:
    if n < 3:
        return 3
    if n < 19:
        return n | 1
    while any(n % d == 0 for d in (2, 3, 5, 7, 11, 13, 17)):
        n += 1
    return n


def name_hash(parent: int, name: bytes) -> int:
    h = parent ^ 123456789
    for c in name:
        h = (((h >> 5) | ((h << 27) & 0xFFFFFFFF)) ^ c) & 0xFFFFFFFF
    return h


def flatten(root: VDir):
    dirs, files = [], []

    def visit(node: VDir):
        dirs.append(node)
        for d in node.dirs:
            visit(d)
        for f in node.files:
            files.append(f)

    visit(root)
    return dirs, files


def plan_romfs(root: VDir) -> dict:
    dirs, files = flatten(root)
    doff = foff = dataoff = 0
    for d in dirs:
        d.off = doff
        doff += 0x18 + align(len(d.name), 4)
    for f in files:
        f["off"] = foff
        foff += 0x20 + align(len(f["name"]), 4)
        f["dataoff"] = align(dataoff, 0x10)
        dataoff = f["dataoff"] + f["src"].size
    for d in dirs:
        for children in (d.dirs, d.files):
            for i, child in enumerate(children):
                nxt = EMPTY if i + 1 == len(children) else \
                    (children[i + 1].off if isinstance(children[i + 1], VDir) else children[i + 1]["off"])
                if isinstance(child, VDir):
                    child.sibling = nxt
                else:
                    child["sibling"] = nxt
    dh = [EMPTY] * bucket_count(len(dirs))
    fh = [EMPTY] * bucket_count(len(files))
    dt = bytearray(doff)
    ft = bytearray(foff)
    for d in dirs:
        par = d.parent.off if d.parent else 0
        bucket = name_hash(par, d.name) % len(dh)
        struct.pack_into("<IIIIII", dt, d.off, par, d.sibling,
                         d.dirs[0].off if d.dirs else EMPTY,
                         d.files[0]["off"] if d.files else EMPTY,
                         dh[bucket], len(d.name))
        dt[d.off + 0x18: d.off + 0x18 + len(d.name)] = d.name
        dh[bucket] = d.off
    for f in files:
        par = f["parent"].off
        bucket = name_hash(par, f["name"]) % len(fh)
        struct.pack_into("<IIQQII", ft, f["off"], par, f["sibling"], f["dataoff"],
                         f["src"].size, fh[bucket], len(f["name"]))
        ft[f["off"] + 0x20: f["off"] + 0x20 + len(f["name"])] = f["name"]
        fh[bucket] = f["off"]
    dhb = struct.pack("<" + "I" * len(dh), *dh)
    fhb = struct.pack("<" + "I" * len(fh), *fh)
    dhpos = 0x50
    dtpos = dhpos + len(dhb)
    fhpos = dtpos + len(dt)
    ftpos = fhpos + len(fhb)
    datap = align(ftpos + len(ft), 0x10)
    header = struct.pack("<10Q", 0x50, dhpos, len(dhb), dtpos, len(dt),
                         fhpos, len(fhb), ftpos, len(ft), datap)
    return {"header": header, "dhb": dhb, "dt": bytes(dt), "fhb": fhb, "ft": bytes(ft),
            "data_at": datap, "total": datap + dataoff, "files": files, "dirs": dirs, "data_size": dataoff}


def write_romfs(plan: dict, out_path: Path, progress=None, base_done: int = 0, total_job: int = 1,
                cancel=None) -> str:
    """按块流式写盘：常驻内存只有一个块，90 GB 的包也能直接写进 U 盘。"""
    digest = hashlib.sha256()
    written = 0

    with open(out_path, "wb") as out:
        def put(blob: bytes):
            nonlocal written
            if cancel is not None and cancel.is_set():
                raise ConvertError("已取消")
            out.write(blob)
            digest.update(blob)
            written += len(blob)
            if progress:
                progress(base_done + written, total_job)

        for part in ("header", "dhb", "dt", "fhb", "ft"):
            put(plan[part])
        pad = plan["data_at"] - written
        if pad > 0:
            put(bytes(pad))
        base = plan["data_at"]
        for f in sorted(plan["files"], key=lambda f: (f["dataoff"], f["src"].size)):
            src = f["src"]
            if src.size == 0:
                continue
            want = base + f["dataoff"]
            if want > written:
                put(bytes(want - written))
            elif want < written:
                raise ConvertError("内部错误：文件数据重叠了")
            fdig = hashlib.sha256()
            got = 0
            for chunk in src.stream():
                fdig.update(chunk)
                got += len(chunk)
                put(chunk)
            if got != src.size:
                raise ConvertError(f"{src!r} 读出来 {got} 字节，应该是 {src.size}")
            if src.sha256 and fdig.hexdigest() != src.sha256:
                raise ConvertError("文件校验失败：.nup 里的数据和它记的 SHA-256 不一致（包可能损坏）")
            src.sha256 = fdig.hexdigest()
        if written != plan["total"]:
            raise ConvertError(f"内部错误：写了 {written} 字节，计划 {plan['total']}")
    return digest.hexdigest()


# ------------------------------------------------------------------ exefs.nsp


def build_pfs0(files: list[tuple[str, bytes]]) -> bytes:
    files.sort(key=lambda f: f[0].encode())
    names = b"".join(n.encode() + b"\0" for n, _ in files)
    header = 16 + 0x18 * len(files) + len(names)
    out = bytearray(header)
    out[0:4] = b"PFS0"
    struct.pack_into("<III", out, 4, len(files), len(names), 0)
    name_at = at = 0
    for i, (name, blob) in enumerate(files):
        struct.pack_into("<QQI", out, 16 + 0x18 * i, at, len(blob), name_at)
        base = 16 + 0x18 * len(files)
        out[base + name_at: base + name_at + len(name)] = name.encode()
        name_at += len(name) + 1
        at += len(blob)
    for _, blob in files:
        out += blob
    return bytes(out)


def build_exefs_nsp(files: dict[str, bytes], game_npdm: bytes, host: bytes, program_id: int):
    parts = [(n, b) for n, b in files.items() if n != "main.npdm"]
    have = {n for n, _ in parts}
    for need in ("main", "rtld", "sdk"):
        if need not in have:
            raise ConvertError(f"代码目录里少了 {need}：这个包不是完整的 ExeFS")
    if len(parts) + 1 > STAGE_MAX_FILES:
        raise ConvertError(f"代码目录有 {len(parts) + 1} 个文件，SeedSwap 最多收 16 个")
    parts.append(("main.npdm", merged_npdm(host, game_npdm)))
    img = build_pfs0(parts)
    target = stage_image_size(len(img))
    if target > STAGE_EXEFS_MAX:
        raise ConvertError("代码镜像超过了 SeedSwap 的 512 MiB 上限")
    return img + bytes(target - len(img)), target



# ------------------------------------------------------------------ 校验


def verify_image(path: Path, expect: dict[str, int]) -> None:
    """按宿主的读法过一遍：表结构、目录/兄弟链、哈希查找。

    只读文件头和那几张表（几十 KB 到几 MB），**数据区不进内存**——90 GB 的
    romfs.bin 也是秒级过完，不再像老版本那样把整份读进 RAM 卡死。
    """
    total = path.stat().st_size
    with open(path, "rb") as fh:
        head = fh.read(0x50)
        if len(head) < 0x50:
            raise ConvertError("校验失败：romfs 头不完整")
        hdr = struct.unpack_from("<10Q", head, 0)
        if hdr[0] != 0x50:
            raise ConvertError("校验失败：romfs 头不是 0x50")
        dht_off, dht_len, dte_off, dte_len, fht_off, fht_len, fte_off, fte_len, data_at = hdr[1:]
        for off, length in ((dht_off, dht_len), (dte_off, dte_len), (fht_off, fht_len), (fte_off, fte_len)):
            if off + length > total:
                raise ConvertError("校验失败：romfs 的表越界")
        if data_at > total:
            raise ConvertError("校验失败：数据区起点越界")
        tables_end = max(0x50, dht_off + dht_len, dte_off + dte_len,
                         fht_off + fht_len, fte_off + fte_len)
        if tables_end > 64 * MiB:
            raise ConvertError("校验失败：romfs 的表异常大")
        fh.seek(0)
        blob = fh.read(tables_end)

    def dir_entry(rel):
        at = dte_off + rel
        par, sib, cd, cf, hn, nl = struct.unpack_from("<IIIIII", blob, at)
        return par, sib, cd, cf, blob[at + 0x18: at + 0x18 + nl]

    def file_entry(rel):
        at = fte_off + rel
        par, sib, doff, size, hn, nl = struct.unpack_from("<IIQQII", blob, at)
        return par, sib, doff, size, blob[at + 0x20: at + 0x20 + nl]

    found = {}
    stack = [(0, b"")]
    guard = 0
    while stack:
        rel, prefix = stack.pop()
        guard += 1
        if guard > 500_000:
            raise ConvertError("校验失败：目录链成环了")
        _, _, cd, cf, _ = dir_entry(rel)
        at = cd
        while at != EMPTY:
            par, sib, _, _, nm = dir_entry(at)
            stack.append((at, prefix + nm + b"/"))
            at = sib
        at = cf
        while at != EMPTY:
            par, sib, doff, size, nm = file_entry(at)
            if data_at + doff + size > total:
                raise ConvertError(f"校验失败：{nm!r} 越过数据区")
            found[(prefix + nm).decode("utf-8", "replace")] = size
            at = sib
    if found != expect:
        miss = [k for k in expect if k not in found][:4]
        extra = [k for k in found if k not in expect][:4]
        raise ConvertError(f"校验失败：文件清单不一致（缺 {miss}，多 {extra}）")

    for rel in expect:
        parts = rel.split("/")
        cur = 0
        for i, part in enumerate(parts):
            is_dir = i < len(parts) - 1
            table = dht_off if is_dir else fht_off
            length = dht_len if is_dir else fht_len
            h = name_hash(cur, part.encode())
            at = struct.unpack_from("<I", blob, table + (h % (length // 4)) * 4)[0]
            while at != EMPTY:
                if is_dir:
                    par, _, _, _, nm = dir_entry(at)
                    nxt = struct.unpack_from("<I", blob, dte_off + at + 0x10)[0]
                else:
                    par, _, _, _, nm = file_entry(at)
                    nxt = struct.unpack_from("<I", blob, fte_off + at + 0x18)[0]
                if par == cur and nm.decode("utf-8", "replace") == part:
                    break
                at = nxt
            else:
                raise ConvertError(f"校验失败：{rel} 里的 {part!r} 按哈希查不到")
            if is_dir:
                cur = at


def verify_exefs_nsp(path: Path) -> list[str]:
    data = path.read_bytes()
    count, names = struct.unpack_from("<II", data, 4)
    table = 16 + 0x18 * count
    got = []
    for i in range(count):
        off, size, name_at = struct.unpack_from("<QQI", data, 16 + 0x18 * i)
        end = data.index(b"\0", table + name_at)
        nm = data[table + name_at:end].decode()
        at = table + names + off
        if at + size > len(data):
            raise ConvertError(f"校验失败：exefs.nsp 里的 {nm} 越界")
        got.append(nm)
    if got != sorted(got):
        raise ConvertError("校验失败：exefs.nsp 成员没按名字排序")
    if "main.npdm" not in got:
        raise ConvertError("校验失败：exefs.nsp 没有 main.npdm")
    return got


# ------------------------------------------------------------------ 主流程


def list_base_titles(nup: Nup) -> list[dict]:
    out = []
    for t in nup.titles:
        if t["kind"] != 0 or t["exefs"] == NONE:
            continue
        meta = nup.title_meta(t)
        out.append({"index": t["index"], "title_id": t["title_id"], "version": t["version"],
                    "name": meta["name"], "publisher": meta["publisher"], "version_text": meta["version"]})
    return out


def convert(job: dict, log=lambda s: None, progress=lambda done, total: None) -> dict:
    out_root = Path(job["out_root"])
    need_exefs = job.get("exefs_files")
    host = job.get("host_npdm") or host_npdm()

    nup = None
    if job["kind"] == "nup":
        log(f"读取 {Path(job['path']).name} …")
        nup = Nup(Path(job["path"]))
        picked = nup.pick(job.get("title_index"))
        base, patch, newest = picked["base"], picked["patch"], picked["newest"]
        meta = nup.title_meta(newest)
        if not meta["name"]:
            meta = nup.title_meta(base)
        log(f"本体 {base['title_id']:016x}" + (f" + 更新 v{patch['version']}" if patch else ""))
        code_files = {}
        game_npdm = None
        exefs_idx = newest["exefs"]
        for is_dir, i in nup.children(exefs_idx):
            if is_dir:
                raise ConvertError("exefs 里出现了子目录，包不认识")
            e = nup.file(i)
            nm = e["name"].decode("utf-8", "replace")
            blob = nup.read_file(e)
            if hashlib.sha256(blob).digest() != e["sha256"]:
                raise ConvertError(f"代码文件 {nm} 校验失败（包损坏）")
            if nm == "main.npdm":
                game_npdm = blob
            else:
                code_files[nm] = blob
        if game_npdm is None:
            raise ConvertError("exefs 里没有 main.npdm")
        program_id = read_npdm_header(game_npdm)
        tree = tree_from_nup(nup, base["romfs"], patch["romfs"] if patch else None)
        icon = meta["icon"]
        nacp = meta["nacp"]
        name = meta["name"]
        publisher = meta["publisher"]
        version = meta["version"]
        version_code = int(job.get("version_code") or newest["version"])
        source = f"PC pack: {Path(job['path']).name}" + (f" + update v{patch['version']}" if patch else "")
    else:
        dump = Path(job["path"])
        exefs_dir, romfs_dir = dump / "exefs", dump / "romfs"
        if not exefs_dir.is_dir():
            raise ConvertError(f"{exefs_dir} 不存在")
        if not romfs_dir.is_dir():
            raise ConvertError(f"{romfs_dir} 不存在")
        code_files = {}
        game_npdm = None
        for entry in sorted(exefs_dir.iterdir(), key=lambda e: e.name.encode()):
            if not entry.is_file() or entry.name.startswith("."):
                continue
            blob = entry.read_bytes()
            if entry.name == "main.npdm":
                game_npdm = blob
            else:
                code_files[entry.name] = blob
        if game_npdm is None:
            raise ConvertError("exefs/main.npdm 缺失")
        program_id = read_npdm_header(game_npdm)
        tree = tree_from_dir(romfs_dir)
        icon = nacp = None
        name = publisher = version = ""
        version_code = int(job.get("version_code") or 0)
        control = dump / "control.nacp"
        if control.is_file():
            blob = control.read_bytes()
            if len(blob) >= NACP_SIZE:
                nacp = blob[:NACP_SIZE]
        ico = dump / "icon.jpg"
        if ico.is_file():
            icon = ico.read_bytes()
        source = f"PC pack: {dump.name}"

    name = (job.get("name") or name or "").strip() or f"{program_id:016x}"
    publisher = (job.get("publisher") if job.get("publisher") is not None else publisher) or ""
    version = (job.get("version") or version or "v0").strip()
    tid = f"{program_id:016x}"

    layout = job.get("layout", "usb")
    if layout == "usb":
        gdir = out_root / "games" / tid
    elif layout == "sd":
        gdir = out_root / "switch" / "seedswap" / "games" / tid
    else:
        gdir = out_root / tid

    plan = plan_romfs(tree)
    exefs_bytes, exefs_size = build_exefs_nsp(code_files, game_npdm, host, program_id)
    need = plan["total"] + exefs_size + 64 * 1024
    free = 0
    try:
        import shutil
        probe = gdir
        while not probe.exists() and probe != probe.parent:
            probe = probe.parent
        free = shutil.disk_usage(probe).free
    except Exception:
        pass
    if free and need > free:
        raise ConvertError(f"空间不够：需要 {fmt_bytes(need)}，{gdir.anchor or gdir} 只剩 {fmt_bytes(free)}")

    if gdir.exists():
        if not job.get("overwrite"):
            raise ConvertError(f"{gdir} 已经存在（勾上「覆盖」再转）")
        import shutil as _sh
        _sh.rmtree(gdir)
    gdir.mkdir(parents=True, exist_ok=True)

    total_job = exefs_size + plan["total"]
    log(f"写出 {tid}：代码 {fmt_bytes(exefs_size)}，数据 {fmt_bytes(plan['total'])}，{len(plan['files'])} 个文件")

    def _emit() -> dict:
        (gdir / "exefs.nsp").write_bytes(exefs_bytes)
        exefs_sha = hashlib.sha256(exefs_bytes).hexdigest()
        progress(exefs_size, total_job)

        romfs_sha = write_romfs(plan, gdir / "romfs.bin", progress, exefs_size, total_job,
                                job.get("cancel"))

        ini = "".join([
            f"id={tid}\n", f"name={name}\n", f"publisher={publisher}\n",
            f"version={version}\n", f"version_code={version_code}\n",
            f"base_version_code={version_code}\n", f"title_id={tid.upper()}\n",
            f"exefs_size={exefs_size}\n", f"romfs_size={plan['total']}\n", "bits=64\n",
            f"source={source}\n", f"added={time.strftime('%Y-%m-%d %H:%M')}\n",
            "fixes=\n", "compat_words=\n", "compat_record=\n",
            "status=\n", "notes=\n",
            f"romfs_sha256={romfs_sha}\n", f"exefs_sha256={exefs_sha}\n",
            "previous_version=\n", "previous_version_code=\n",
        ])
        (gdir / "game.ini").write_text(ini, encoding="utf-8", newline="\n")

        if nacp:
            (gdir / "control.nacp").write_bytes(nacp)
        if icon:
            blob = icon
            try:
                from PIL import Image
                im = Image.open(io.BytesIO(icon)).convert("RGB").resize((256, 256), Image.LANCZOS)
                buf = io.BytesIO()
                im.save(buf, format="JPEG", quality=92)
                blob = buf.getvalue()
            except Exception:
                pass
            (gdir / "icon.jpg").write_bytes(blob)

        if job.get("verify", True):
            log("自校验：结构 + 哈希查找 …")
            verify_exefs_nsp(gdir / "exefs.nsp")
            expect = {}
            for f in plan["files"]:
                parts = []
                node = f["parent"]
                while node is not None and node.parent is not None:
                    parts.append(node.name.decode("utf-8", "replace"))
                    node = node.parent
                rel = "/".join(reversed(parts))
                expect[(rel + "/" if rel else "") + f["name"].decode("utf-8", "replace")] = f["src"].size
            verify_image(gdir / "romfs.bin", expect)
        else:
            log("跳过自校验（没勾「转换后自校验」）")

        return {"dir": gdir, "id": tid, "name": name, "version": version,
                "romfs_size": plan["total"], "exefs_size": exefs_size,
                "files": len(plan["files"]), "need": need, "layout": layout}

    try:
        result = _emit()
    except BaseException:
        import shutil as _sh2
        _sh2.rmtree(gdir, ignore_errors=True)
        raise
    log(f"完成：{gdir}")
    return result


# ------------------------------------------------------------------ 命令行


def cli(argv: list[str]) -> int:
    import argparse
    ap = argparse.ArgumentParser(description="把 .nup 或明文 dump 转成 SeedSwap 游戏目录")
    ap.add_argument("--nup", help=".nup 文件")
    ap.add_argument("--dump", help="解包目录（里面有 exefs/ 和 romfs/）")
    ap.add_argument("--out-root", help="输出根目录（U 盘根 / SD 卡根 / 任意文件夹；--list 时不用）")
    ap.add_argument("--layout", choices=("usb", "sd", "dir"), default="usb",
                    help="usb=根目录下的 games/，sd=switch/seedswap/games/，dir=直接放 <根>/<id>")
    ap.add_argument("--name"), ap.add_argument("--publisher")
    ap.add_argument("--version"), ap.add_argument("--version-code", type=int)
    ap.add_argument("--title-index", type=int, help="有多个本体时选第几个（见 --list）")
    ap.add_argument("--host-npdm", help="自定义宿主 NPDM（默认用内置的）")
    ap.add_argument("--overwrite", action="store_true")
    ap.add_argument("--no-verify", action="store_true",
                    help="写完不跑结构/哈希自校验（默认会跑，只读表，很快）")
    ap.add_argument("--list", action="store_true", help="只列出 .nup 里的标题")
    args = ap.parse_args(argv)

    if args.list:
        if not args.nup:
            ap.error("--list 需要 --nup")
        nup = Nup(Path(args.nup))
        for t in nup.titles:
            kind = {0: "本体", 1: "更新", 2: "DLC"}.get(t["kind"], "?")
            meta = nup.title_meta(t)
            print(f"[{t['index']}] {t['title_id']:016x} {kind} v{t['version']} "
                  f"{meta['name']} {meta['publisher']}")
        return 0

    if not args.nup and not args.dump:
        ap.error("要么 --nup，要么 --dump")
    if not args.out_root:
        ap.error("需要 --out-root")

    job = {"kind": "nup" if args.nup else "dump", "path": args.nup or args.dump,
           "out_root": args.out_root, "layout": args.layout, "name": args.name,
           "publisher": args.publisher, "version": args.version, "version_code": args.version_code,
           "title_index": args.title_index, "overwrite": args.overwrite,
           "verify": not args.no_verify}
    if args.host_npdm:
        job["host_npdm"] = Path(args.host_npdm).read_bytes()

    def prog(done, total):
        pct = done * 100 // max(total, 1)
        sys.stdout.write(f"\r{pct:3d}%  {fmt_bytes(done)} / {fmt_bytes(total)}")
        sys.stdout.flush()

    try:
        res = convert(job, log=lambda s: print(s), progress=prog)
    except ConvertError as e:
        print(f"\n失败：{e}")
        return 1
    print(f"\n完成：{res['dir']}")
    return 0


# ------------------------------------------------------------------ 图形界面


def drives() -> list[str]:
    out = []
    for letter in "CDEFGHIJKLMNOPQRSTUVWXYZ":
        root = f"{letter}:\\"
        if os.path.exists(root):
            out.append(root)
    return out


def run_gui(selftest: bool = False) -> int:
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    class App(tk.Tk):
        def __init__(self):
            super().__init__()
            self.title(f"SeedSwap 转换器 v{VERSION} · PC 端")
            self.geometry("900x760")
            self.minsize(840, 660)
            self.q: queue.Queue = queue.Queue()
            self.nup: Nup | None = None
            self.bases: list[dict] = []
            self.running = False
            self.cancelled = threading.Event()
            self._build()
            self.after(120, self._pump)

        # ---- 布局

        def _build(self):
            pad = {"padx": 10, "pady": 4}
            top = ttk.LabelFrame(self, text="1. 输入")
            top.pack(fill="x", **pad)

            self.kind = tk.StringVar(value="nup")
            row = ttk.Frame(top)
            row.pack(fill="x", padx=8, pady=(6, 2))
            ttk.Radiobutton(row, text=".nup 包", variable=self.kind, value="nup",
                            command=self._kind_changed).pack(side="left")
            ttk.Radiobutton(row, text="解包目录（exefs/ + romfs/）", variable=self.kind, value="dump",
                            command=self._kind_changed).pack(side="left", padx=(12, 0))

            row = ttk.Frame(top)
            row.pack(fill="x", padx=8, pady=2)
            self.path_var = tk.StringVar()
            ttk.Entry(row, textvariable=self.path_var).pack(side="left", fill="x", expand=True)
            ttk.Button(row, text="选择…", command=self._browse).pack(side="left", padx=(6, 0))

            self.info = tk.Text(top, height=5, wrap="word", relief="flat", background="#f6f6f6")
            self.info.pack(fill="x", padx=8, pady=(4, 8))
            self.info.configure(state="disabled")

            mid = ttk.LabelFrame(self, text="2. 游戏信息（可改）")
            mid.pack(fill="x", **pad)
            grid = ttk.Frame(mid)
            grid.pack(fill="x", padx=8, pady=6)
            ttk.Label(grid, text="标题").grid(row=0, column=0, sticky="w")
            self.title_box = ttk.Combobox(grid, state="readonly", width=52)
            self.title_box.grid(row=0, column=1, columnspan=3, sticky="we", padx=(6, 0))
            self.title_box.bind("<<ComboboxSelected>>", lambda e: self._fill_meta())
            ttk.Label(grid, text="名称").grid(row=1, column=0, sticky="w", pady=(6, 0))
            self.name_var = tk.StringVar()
            ttk.Entry(grid, textvariable=self.name_var).grid(row=1, column=1, sticky="we", padx=(6, 0), pady=(6, 0))
            ttk.Label(grid, text="发行商").grid(row=1, column=2, sticky="w", padx=(12, 0), pady=(6, 0))
            self.pub_var = tk.StringVar()
            ttk.Entry(grid, textvariable=self.pub_var, width=24).grid(row=1, column=3, sticky="we", pady=(6, 0))
            ttk.Label(grid, text="版本").grid(row=2, column=0, sticky="w", pady=(6, 0))
            self.ver_var = tk.StringVar(value="v0")
            ttk.Entry(grid, textvariable=self.ver_var, width=16).grid(row=2, column=1, sticky="w", padx=(6, 0), pady=(6, 0))
            ttk.Label(grid, text="版本号").grid(row=2, column=2, sticky="w", padx=(12, 0), pady=(6, 0))
            self.code_var = tk.StringVar(value="0")
            ttk.Entry(grid, textvariable=self.code_var, width=24).grid(row=2, column=3, sticky="w", pady=(6, 0))
            grid.columnconfigure(1, weight=1)

            out = ttk.LabelFrame(self, text="3. 输出位置")
            out.pack(fill="x", **pad)
            row = ttk.Frame(out)
            row.pack(fill="x", padx=8, pady=(6, 2))
            self.layout = tk.StringVar(value="usb")
            ttk.Radiobutton(row, text="U 盘（<盘根>/games/<id>）", variable=self.layout,
                            value="usb").pack(side="left")
            ttk.Radiobutton(row, text="SD 卡（switch/seedswap/games/<id>）", variable=self.layout,
                            value="sd").pack(side="left", padx=(10, 0))
            ttk.Radiobutton(row, text="普通文件夹（<根>/<id>）", variable=self.layout,
                            value="dir").pack(side="left", padx=(10, 0))
            row = ttk.Frame(out)
            row.pack(fill="x", padx=8, pady=(2, 2))
            self.drive_var = tk.StringVar()
            self.drive_box = ttk.Combobox(row, textvariable=self.drive_var, state="readonly", width=26)
            self.drive_box.pack(side="left")
            ttk.Button(row, text="刷新盘符", command=self._fill_drives).pack(side="left", padx=(6, 0))
            ttk.Button(row, text="选文件夹…", command=self._browse_out).pack(side="left", padx=(6, 0))
            self.overwrite = tk.BooleanVar(value=True)
            ttk.Checkbutton(row, text="覆盖已有同名游戏", variable=self.overwrite).pack(side="left", padx=(12, 0))
            self.verify = tk.BooleanVar(value=True)
            ttk.Checkbutton(row, text="转换后自校验（结构 + 哈希）",
                            variable=self.verify).pack(side="left", padx=(12, 0))

            act = ttk.Frame(self)
            act.pack(fill="x", **pad)
            self.go = ttk.Button(act, text="开始转换", command=self._start)
            self.go.pack(side="left")
            self.cancel = ttk.Button(act, text="取消", command=self._cancel, state="disabled")
            self.cancel.pack(side="left", padx=(8, 0))
            ttk.Button(act, text="打开输出目录", command=self._open_out).pack(side="left", padx=(8, 0))

            self.bar = ttk.Progressbar(self, maximum=1000)
            self.bar.pack(fill="x", padx=10, pady=(2, 2))
            self.status = tk.StringVar(value="选一个 .nup 或解包目录开始")
            ttk.Label(self, textvariable=self.status).pack(anchor="w", padx=12)

            log = ttk.LabelFrame(self, text="日志")
            log.pack(fill="both", expand=True, **pad)
            self.logbox = tk.Text(log, height=10, wrap="none")
            self.logbox.pack(fill="both", expand=True, padx=6, pady=6)

            self._fill_drives()

        # ---- 小工具

        def _fill_drives(self):
            ds = drives()
            self.drive_box["values"] = ds
            if ds and not self.drive_var.get():
                self.drive_var.set(ds[0])

        def _kind_changed(self):
            self.path_var.set("")
            self.nup = None
            self.bases = []
            self.title_box["values"] = []
            self._say("")

        def _browse(self):
            if self.kind.get() == "nup":
                p = filedialog.askopenfilename(title="选择 .nup", filetypes=[("NUP 包", "*.nup"), ("所有文件", "*.*")])
            else:
                p = filedialog.askdirectory(title="选择解包目录（里面有 exefs 和 romfs）")
            if p:
                self.path_var.set(p)
                self._parse()

        def _browse_out(self):
            p = filedialog.askdirectory(title="选择输出根目录")
            if p:
                self.drive_var.set(p)

        def _say(self, text: str):
            self.info.configure(state="normal")
            self.info.delete("1.0", "end")
            self.info.insert("1.0", text)
            self.info.configure(state="disabled")

        def _log(self, text: str):
            self.logbox.insert("end", text + "\n")
            self.logbox.see("end")

        # ---- 解析

        def _parse(self):
            path = Path(self.path_var.get())
            if not path.exists():
                return
            try:
                if self.kind.get() == "nup":
                    self.nup = Nup(path)
                    self.bases = list_base_titles(self.nup)
                    if not self.bases:
                        raise ConvertError("这个包里没有本体（只有更新或 DLC）")
                    labels = [f"{b['title_id']:016x}  v{b['version']}  {b['name'] or '（无名）'}"
                              for b in self.bases]
                    self.title_box["values"] = labels
                    self.title_box.current(0)
                    self._fill_meta()
                    ctl = self.nup.blob(self.nup.titles[self.bases[0]["index"]])
                    addons = sum(1 for t in self.nup.titles if t["kind"] == 2)
                    updates = sum(1 for t in self.nup.titles if t["kind"] == 1)
                    self._say(f"文件：{path.name}（{fmt_bytes(path.stat().st_size)}）\n"
                              f"标题：本体 {len(self.bases)} 个 · 更新 {updates} 个 · DLC {addons} 个\n"
                              f"控制数据：{'有' if ctl else '没有'}，直接读包内明文，不用密钥")
                else:
                    self.nup = None
                    exefs, romfs = path / "exefs", path / "romfs"
                    if not exefs.is_dir() or not romfs.is_dir():
                        raise ConvertError("这个目录里要有 exefs/ 和 romfs/")
                    npdm = (exefs / "main.npdm").read_bytes()
                    pid = read_npdm_header(npdm)
                    total = sum(p.stat().st_size for p in romfs.rglob("*") if p.is_file())
                    self.bases = [{"index": None, "title_id": pid, "version": 0,
                                   "name": path.name, "publisher": "", "version_text": "v0"}]
                    self.title_box["values"] = [f"{pid:016x}  {path.name}"]
                    self.title_box.current(0)
                    self.name_var.set(path.name)
                    self.pub_var.set("")
                    self.ver_var.set("v0")
                    self.code_var.set("0")
                    self._say(f"解包目录：{path}\n程序 ID：{pid:016x}\n数据：{fmt_bytes(total)}")
            except (ConvertError, OSError, struct.error) as e:
                self._say(f"读不了这个输入：{e}")

        def _fill_meta(self):
            if not self.nup or not self.bases:
                return
            i = max(self.title_box.current(), 0)
            b = self.bases[min(i, len(self.bases) - 1)]
            self.name_var.set(b["name"])
            self.pub_var.set(b["publisher"])
            self.ver_var.set(b["version_text"] or f"v{b['version']}")
            self.code_var.set(str(b["version"]))

        # ---- 运行

        def _start(self):
            if self.running:
                return
            path = self.path_var.get().strip()
            if not path:
                messagebox.showwarning("还没选", "先选一个 .nup 或解包目录")
                return
            out_root = self.drive_var.get().strip()
            if not out_root:
                messagebox.showwarning("还没选", "选一个输出盘符或文件夹")
                return
            try:
                code = int(self.code_var.get() or 0)
            except ValueError:
                messagebox.showwarning("版本号不对", "版本号要填数字")
                return
            job = {"kind": self.kind.get(), "path": path, "out_root": out_root,
                   "layout": self.layout.get(), "name": self.name_var.get().strip(),
                   "publisher": self.pub_var.get().strip(), "version": self.ver_var.get().strip() or "v0",
                   "version_code": code, "overwrite": self.overwrite.get(),
                   "verify": self.verify.get(),
                   "cancel": self.cancelled}
            idx = self.title_box.current()
            if self.kind.get() == "nup" and 0 <= idx < len(self.bases):
                job["title_index"] = self.bases[idx]["index"]
            self.running = True
            self.cancelled.clear()
            self.go.configure(state="disabled")
            self.cancel.configure(state="normal")
            self.bar["value"] = 0
            self.logbox.delete("1.0", "end")
            threading.Thread(target=self._work, args=(job,), daemon=True).start()

        def _work(self, job):
            try:
                res = convert(job,
                              log=lambda s: self.q.put(("log", s)),
                              progress=lambda d, t: self.q.put(("prog", (d, t))))
                self.q.put(("done", res))
            except ConvertError as e:
                self.q.put(("err", str(e)))
            except Exception as e:  # noqa: BLE001
                import traceback
                self.q.put(("log", traceback.format_exc()))
                self.q.put(("err", f"{type(e).__name__}: {e}"))

        def _cancel(self):
            self.cancelled.set()
            self.status.set("正在停下…（当前块写完就停，输出会删掉）")

        def _open_out(self):
            root = self.drive_var.get().strip()
            if not root:
                return
            target = Path(root)
            if self.layout.get() == "usb":
                target = target / "games"
            elif self.layout.get() == "sd":
                target = target / "switch" / "seedswap" / "games"
            if not target.exists():
                target = Path(root)
            try:
                os.startfile(str(target))  # type: ignore[attr-defined]
            except Exception:
                messagebox.showinfo("输出目录", str(target))

        def _pump(self):
            try:
                while True:
                    kind, payload = self.q.get_nowait()
                    if kind == "log":
                        self._log(payload)
                    elif kind == "prog":
                        done, total = payload
                        self.bar["value"] = int(done * 1000 / max(total, 1))
                        self.status.set(f"{fmt_bytes(done)} / {fmt_bytes(total)}  "
                                        f"（{done * 100 // max(total, 1)}%）")
                    elif kind == "done":
                        self.running = False
                        self.go.configure(state="normal")
                        self.cancel.configure(state="disabled")
                        self.bar["value"] = 1000
                        self.status.set(f"转换好了：{payload['id']}  {payload['name']}")
                        self._log("")
                        self._log(f"输出目录：{payload['dir']}")
                        self._log(f"数据 {fmt_bytes(payload['romfs_size'])}，"
                                  f"代码 {fmt_bytes(payload['exefs_size'])}，{payload['files']} 个文件")
                        messagebox.showinfo("完成", f"{payload['name']}（{payload['id']}）转换好了。\n\n"
                                                   f"{payload['dir']}\n\n把这个游戏目录连同上层的 games 一起"
                                                   f"放进 SD 卡 switch/seedswap/ 或 U 盘根目录。")
                    elif kind == "err":
                        self.running = False
                        self.go.configure(state="normal")
                        self.cancel.configure(state="disabled")
                        self.status.set("失败：" + payload)
                        messagebox.showerror("转换失败", payload)
            except queue.Empty:
                pass
            self.after(120, self._pump)

    app = App()
    if selftest:
        app.after(150, lambda: app._log("selftest: 界面已构建，控件齐全"))
        app.after(1200, app.destroy)
    app.mainloop()
    return 0


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "--selftest":
        return run_gui(True)
    if argv and argv[0] == "--cli":
        return cli(argv[1:])
    if argv:
        return cli(argv)
    return run_gui()


if __name__ == "__main__":
    sys.exit(main())
