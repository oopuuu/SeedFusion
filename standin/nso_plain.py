# SPDX-License-Identifier: GPL-2.0-only
"""(nx2 fork) Rewrites an NSO with its segments stored uncompressed (LZ4 off). The data segment's hash is no longer
checked, since the tool that installs the module writes into it; the other two keep theirs.
usage: nso_plain.py in.nso out.nso"""
import struct
import sys


def lz4_block(src, size):
    out = bytearray()
    at = 0
    while at < len(src):
        token = src[at]
        at += 1
        n = token >> 4
        if n == 15:
            while True:
                b = src[at]
                at += 1
                n += b
                if b != 255:
                    break
        out += src[at:at + n]
        at += n
        if at >= len(src):
            break
        offset = src[at] | src[at + 1] << 8
        at += 2
        m = token & 15
        if m == 15:
            while True:
                b = src[at]
                at += 1
                m += b
                if b != 255:
                    break
        m += 4
        start = len(out) - offset
        if offset <= 0 or start < 0:
            raise ValueError('bad LZ4 offset')
        for k in range(m):
            out.append(out[start + k])
    if len(out) != size:
        raise ValueError(f'LZ4: {len(out)} bytes, expected {size}')
    return bytes(out)


def main(src, dst):
    d = open(src, 'rb').read()
    assert d[:4] == b'NSO0', 'not an NSO'
    h = bytearray(d[:0x100])
    flags = struct.unpack_from('<I', h, 0xC)[0]
    name_off, name_size = struct.unpack_from('<I', h, 0x1C)[0], struct.unpack_from('<I', h, 0x2C)[0]
    name = d[name_off:name_off + name_size] if name_size else b''
    segs = []
    for i, at in enumerate((0x10, 0x20, 0x30)):
        file_off, mem_off, size = struct.unpack_from('<III', h, at)
        file_size = struct.unpack_from('<I', h, 0x60 + 4 * i)[0]
        raw = d[file_off:file_off + file_size]
        segs.append(lz4_block(raw, size) if flags >> i & 1 else raw)
    body = bytearray()
    pos = 0x100
    struct.pack_into('<I', h, 0x1C, pos)
    body += name
    pos += len(name)
    for i, at in enumerate((0x10, 0x20, 0x30)):
        struct.pack_into('<I', h, at, pos)
        struct.pack_into('<I', h, 0x60 + 4 * i, len(segs[i]))
        body += segs[i]
        pos += len(segs[i])
    struct.pack_into('<I', h, 0xC, flags & ~7 & ~(1 << 5))
    open(dst, 'wb').write(bytes(h) + bytes(body))


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
