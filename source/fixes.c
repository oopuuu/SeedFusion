// SPDX-License-Identifier: GPL-2.0-only
#include "fixes.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

typedef struct {
    const NsoImage *nso;
    bool wide;
    uint64_t strtab, symtab, strsz;
    uint32_t count;
    uint64_t rela, rela_size, jmprel, jmprel_size;
} Mod;

static bool mod_open(const NsoImage *nso, Mod *m) {
    memset(m, 0, sizeof(*m));
    m->nso = nso;
    m->wide = !nso_is32(nso);
    const uint8_t *img = nso->image;
    uint64_t size = nso->image_size;
    if (size < 8) return false;
    uint32_t mod0 = rd32(img + 4);
    if ((uint64_t)mod0 + 8 > size || memcmp(img + mod0, "MOD0", 4)) return false;
    uint64_t dyn = (uint64_t)mod0 + (uint64_t)(int64_t)(int32_t)rd32(img + mod0 + 4);
    uint64_t hash = 0;
    size_t step = m->wide ? 16 : 8;
    uint64_t entries = nso_dynamic_entries(nso, dyn, (unsigned)step);
    for (uint64_t i = 0; i < entries; i++) {
        const uint8_t *e = img + dyn + step * i;
        uint64_t tag = m->wide ? rd64(e) : rd32(e), val = m->wide ? rd64(e + 8) : rd32(e + 4);
        if (!tag) break;
        switch (tag) {
        case 5: m->strtab = val; break;
        case 6: m->symtab = val; break;
        case 10: m->strsz = val; break;
        case 4: hash = val; break;
        case 7: m->rela = val; break;
        case 8: m->rela_size = val; break;
        case 23: m->jmprel = val; break;
        case 2: m->jmprel_size = val; break;
        }
    }
    if (!m->strtab || !m->symtab || m->strtab >= size || m->symtab >= size) return false;
    size_t entry = m->wide ? 24 : 16;
    if (hash && hash + 8 <= size) m->count = rd32(img + hash + 4);
    else if (m->strtab > m->symtab) m->count = (uint32_t)((m->strtab - m->symtab) / entry);
    return (uint64_t)m->count * entry + m->symtab <= size;
}

static const char *sym_name(const Mod *m, uint32_t i) {
    size_t entry = m->wide ? 24 : 16;
    uint64_t off = m->strtab + rd32(m->nso->image + m->symtab + entry * i);
    if (off >= m->nso->image_size) return "";
    const char *p = (const char *)m->nso->image + off;
    return memchr(p, 0, m->nso->image_size - off) ? p : "";
}

static uint64_t sym_value(const Mod *m, uint32_t i) {
    const uint8_t *s = m->nso->image + m->symtab + (m->wide ? 24 : 16) * (uint64_t)i;
    return m->wide ? rd64(s + 8) : rd32(s + 4);
}

static long sym_defined(const Mod *m, const char *name) {
    for (uint32_t i = 0; i < m->count; i++)
        if (sym_value(m, i) && !strcmp(sym_name(m, i), name)) return (long)i;
    return -1;
}

long long fixes_defined(const NsoImage *nso, const char *name) {
    Mod m;
    if (!mod_open(nso, &m)) return -1;
    long i = sym_defined(&m, name);
    return i < 0 ? -1 : (long long)sym_value(&m, (uint32_t)i);
}

bool fixes_imports(const NsoImage *nso, const char *name) {
    Mod m;
    if (!mod_open(nso, &m)) return false;
    for (uint32_t i = 0; i < m.count; i++)
        if (!sym_value(&m, i) && !strcmp(sym_name(&m, i), name)) return true;
    return false;
}

typedef struct {
    uint64_t offset, addend;
    uint32_t kind, symbol;
} Reloc;

static Reloc *relocs(const Mod *m, int *count) {
    uint64_t starts[2] = {m->rela, m->jmprel}, sizes[2] = {m->rela_size, m->jmprel_size};
    uint64_t total = (sizes[0] + sizes[1]) / 24 + 1;
    Reloc *out = total < 4000000 ? malloc(sizeof(Reloc) * (size_t)total) : NULL;
    int n = 0;
    for (int t = 0; out && t < 2; t++)
        for (uint64_t at = starts[t]; sizes[t] && at + 24 <= starts[t] + sizes[t] && at + 24 <= m->nso->image_size &&
             (uint64_t)n < total; at += 24) {
            const uint8_t *r = m->nso->image + at;
            uint64_t info = rd64(r + 8);
            out[n++] = (Reloc){rd64(r), rd64(r + 16), (uint32_t)info, (uint32_t)(info >> 32)};
        }
    *count = n;
    return out;
}

static long plt64(const Mod *m, uint64_t slot) {
    const NsoImage *nso = m->nso;
    for (uint32_t at = 0; at + 16 <= nso->size[0]; at += 4) {
        uint32_t w0 = rd32(nso->image + at), w1 = rd32(nso->image + at + 4), w3 = rd32(nso->image + at + 12);
        if ((w0 & 0x9F00001Fu) != 0x90000010u || (w1 & 0xFFC003FFu) != 0xF9400211u || w3 != 0xD61F0220u) continue;
        int64_t page = (int64_t)((((w0 >> 5) & 0x7FFFF) << 2) | ((w0 >> 29) & 3));
        if (page & (1 << 20)) page -= 1 << 21;
        if ((uint64_t)((int64_t)(at & ~0xFFFu) + page * 4096) + ((w1 >> 10) & 0xFFF) * 8 == slot) return (long)at;
    }
    return -1;
}

static uint32_t arm_imm(uint32_t w) {
    uint32_t imm = w & 0xFF, rot = ((w >> 8) & 0xF) * 2;
    return rot ? (imm >> rot) | (imm << (32 - rot)) : imm;
}

static long plt32(const Mod *m, uint32_t slot) {
    const NsoImage *nso = m->nso;
    for (uint32_t at = 0; at + 12 <= nso->size[0]; at += 4) {
        uint32_t w0 = rd32(nso->image + at), w1 = rd32(nso->image + at + 4), w2 = rd32(nso->image + at + 8);
        if ((w0 & 0xFFFFF000u) == 0xE28FC000u && (w1 & 0xFFFFF000u) == 0xE28CC000u && (w2 & 0xFFFFF000u) == 0xE5BCF000u &&
            ((at + 8 + arm_imm(w0) + arm_imm(w1) + (w2 & 0xFFF)) & 0xFFFFFFFFu) == slot)
            return (long)at;
    }
    return -1;
}

static int stubs_with(const Mod *m, const char *name, bool prefix, const char *contains, long *out, int max);
static int stubs_of(const Mod *m, const char *name, bool prefix, long *out, int max) {
    return stubs_with(m, name, prefix, NULL, out, max);
}

static int stubs_with(const Mod *m, const char *name, bool prefix, const char *contains, long *out, int max) {
    int n = 0;
    size_t len = strlen(name);
    if (m->wide) {
        int nr = 0;
        Reloc *r = relocs(m, &nr);
        for (int i = 0; i < nr && n < max; i++) {
            if (!r[i].symbol || r[i].symbol >= m->count || sym_value(m, r[i].symbol)) continue;
            const char *s = sym_name(m, r[i].symbol);
            if (prefix ? strncmp(s, name, len) : strcmp(s, name)) continue;
            if (contains && !strstr(s + len, contains)) continue;
            long stub = plt64(m, r[i].offset);
            if (stub >= 0) out[n++] = stub;
        }
        free(r);
    } else {
        for (uint64_t at = m->jmprel; m->jmprel_size && at + 8 <= m->jmprel + m->jmprel_size && n < max; at += 8) {
            uint32_t off = rd32(m->nso->image + at), sym = rd32(m->nso->image + at + 4) >> 8;
            if (!sym || sym >= m->count) continue;
            const char *s = sym_name(m, sym);
            if (prefix ? strncmp(s, name, len) : strcmp(s, name)) continue;
            if (contains && !strstr(s + len, contains)) continue;
            long stub = plt32(m, off);
            if (stub >= 0) out[n++] = stub;
        }
    }
    return n;
}

static int64_t branch_target64(uint32_t word, uint32_t at) {
    if ((word & 0x7C000000u) != 0x14000000u) return -1;
    int64_t off = word & 0x3FFFFFF;
    if (off & 0x2000000) off -= 1 << 26;
    return (int64_t)at + off * 4;
}

static bool is_bl64(uint32_t w) { return w >> 26 == 0x25; }

static int calls64(const NsoImage *nso, long target, uint32_t from, uint32_t to, uint32_t *out, int max) {
    int n = 0;
    for (uint32_t at = from; at + 4 <= to && at + 4 <= nso->size[0]; at += 4) {
        uint32_t w = rd32(nso->image + at);
        if (is_bl64(w) && branch_target64(w, at) == target && n < max) out[n++] = at;
    }
    return n;
}

static int calls32(const NsoImage *nso, long target, uint32_t *out, int max) {
    int n = 0;
    for (uint32_t at = 0; at + 4 < nso->size[0]; at += 4) {
        uint32_t w = rd32(nso->image + at);
        if (w >> 24 != 0xEB) continue;
        int32_t imm = (int32_t)(w & 0xFFFFFF);
        if (imm & 0x800000) imm -= 1 << 24;
        if ((int64_t)at + 8 + (int64_t)imm * 4 == target && n < max) out[n++] = at;
    }
    return n;
}

static uint32_t branch64(uint32_t source, uint32_t target, bool link) {
    int64_t off = (int64_t)target - (int64_t)source;
    return (link ? 0x94000000u : 0x14000000u) | (uint32_t)((off >> 2) & 0x3FFFFFF);
}

static uint64_t adrp_target(uint32_t word, uint32_t at) {
    int64_t pages = (int64_t)((((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3));
    if (pages & (1 << 20)) pages -= 1 << 21;
    return (uint64_t)((int64_t)(at & ~0xFFFu) + pages * 4096);
}

static uint32_t set_adrp(uint32_t word, uint32_t at, uint64_t target) {
    int64_t pages = (int64_t)(target >> 12) - (int64_t)(at >> 12);
    uint32_t p = (uint32_t)pages & ((1u << 21) - 1);
    return (word & 0x9F00001Fu) | (p & 3) << 29 | (p >> 2) << 5;
}

static uint32_t set_imm12(uint32_t word, uint32_t value) { return (word & ~(0xFFFu << 10)) | (value & 0xFFF) << 10; }
static uint32_t set_imm16(uint32_t word, uint32_t value) { return (word & ~(0xFFFFu << 5)) | (value & 0xFFFF) << 5; }

static bool cstring(const NsoImage *nso, uint64_t address, char *out, size_t n) {
    if (address >= nso->image_size) return false;
    const uint8_t *p = nso->image + address;
    const uint8_t *end = memchr(p, 0, nso->image_size - address);
    if (!end || (size_t)(end - p) > 64 || (size_t)(end - p) >= n) return false;
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = 0;
    return true;
}

typedef struct {
    uint32_t adrp, add, reg;
    uint64_t address;
    char text[72];
} StringArg;

static bool string_arg64(const NsoImage *nso, uint32_t call, StringArg *out) {
    const int reach = 10;
    if (call < 4 * reach) return false;
    unsigned moved = 1;
    for (uint32_t at = call - 4; at + 4 * reach >= call; at -= 4) {
        uint32_t w = rd32(nso->image + at);
        if ((w & 0xFFE0FFFFu) == 0xAA0003E0u) moved |= 1u << ((w >> 16) & 31);
        unsigned rd = w & 31;
        if ((w & 0xFFC00000u) == 0x91000000u && rd == ((w >> 5) & 31) && (moved >> rd & 1)) {
            for (uint32_t back = at - 4; back + 4 * (reach + 1) > at && back < at; back -= 4) {
                uint32_t b = rd32(nso->image + back);
                if ((b & 0x9F000000u) == 0x90000000u && (b & 31) == rd) {
                    out->adrp = back;
                    out->add = at;
                    out->reg = rd;
                    out->address = adrp_target(b, back) + ((w >> 10) & 0xFFF);
                    return cstring(nso, out->address, out->text, sizeof(out->text));
                }
                if (back < 4) break;
            }
            return false;
        }
        if (at < 4) break;
    }
    return false;
}

typedef struct {
    uint32_t literal, value, address;
    char text[72];
} StringArg32;

static bool string_arg32(const NsoImage *nso, uint32_t call, StringArg32 *out) {
    const int reach = 8;
    if (call < 4 * reach) return false;
    for (int i = reach - 1; i >= 0; i--) {
        uint32_t at = call - 4 * reach + 4 * (uint32_t)i, w = rd32(nso->image + at);
        if ((w & 0xFFFF0FFFu) != 0xE08F0000u) continue;
        for (int j = i - 1; j >= 0 && j >= i - 3; j--) {
            uint32_t lat = call - 4 * reach + 4 * (uint32_t)j, l = rd32(nso->image + lat);
            if ((l & 0xFF7FF000u) != 0xE51F0000u) continue;
            int64_t imm = (int64_t)(l & 0xFFF) * ((l >> 23) & 1 ? 1 : -1);
            out->literal = (uint32_t)((int64_t)lat + 8 + imm);
            if ((uint64_t)out->literal + 4 > nso->image_size) return false;
            out->value = rd32(nso->image + out->literal);
            out->address = (at + 8 + out->value) & 0xFFFFFFFFu;
            return cstring(nso, out->address, out->text, sizeof(out->text));
        }
        return false;
    }
    return false;
}

static void hex(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static void change(FixRecord *r, const char *module, uint32_t addr, uint32_t old_word, uint32_t new_word,
                   const char *what) {
    if (r->count >= FIX_MAX_CHANGES) return;
    FixChange *c = &r->changes[r->count++];
    snprintf(c->module, sizeof(c->module), "%s", module);
    c->addr = addr;
    c->old_word = old_word;
    c->new_word = new_word;
    snprintf(c->what, sizeof(c->what), "%s", what);
}

static bool not_placed(FixRecord *r, const char *why) {
    r->status = FIX_NOT_PLACED;
    r->count = 0;
    snprintf(r->reason, sizeof(r->reason), "%s", why);
    return false;
}

#define DEVICE "_ZN2nn2fs19MountDeviceSaveDataEPKc"
#define MK8DX 0x0100152000022000ull
#define ACCOUNT_PREFIX "_ZN2nn2fs13MountSaveDataEPKc"

static bool device_64(NsoImage *main, FixRecord *r, const char *dev_name, const char *acc_name) {
    Mod m;
    if (!mod_open(main, &m)) return not_placed(r, "main's symbols cannot be read");
    long dev[4];
    if (stubs_of(&m, DEVICE, false, dev, 4) < 1)
        return not_placed(r, "main does not import nn::fs::MountDeviceSaveData, so there is nothing to redirect");
    uint32_t calls[4];
    if (calls64(main, dev[0], 0, main->size[0], calls, 4) != 1)
        return not_placed(r, "expected one call to MountDeviceSaveData in main");
    uint32_t call = calls[0];
    StringArg device, account;
    if (!string_arg64(main, call, &device))
        return not_placed(r, "the code before the device mount does not form its name the expected way");
    long acc[16];
    int na = stubs_of(&m, ACCOUNT_PREFIX, true, acc, 16);
    uint32_t first = UINT32_MAX;
    uint32_t end = call + 0x100 < main->size[0] ? call + 0x100 : main->size[0];
    for (int i = 0; i < na; i++) {
        uint32_t c[8];
        int n = calls64(main, acc[i], call, end, c, 8);
        for (int k = 0; k < n; k++)
            if (c[k] < first) first = c[k];
    }
    if (first == UINT32_MAX) return not_placed(r, "no MountSaveData call follows the device mount");
    if (!string_arg64(main, first, &account))
        return not_placed(r, "the code before the account mount does not form its name the expected way");
    if (dev_name ? strcmp(device.text, dev_name) || strcmp(account.text, acc_name) : !strcmp(device.text, account.text))
        return not_placed(r, dev_name ? "the mount names are not the ones the fix expects" : "both mounts have one name");
    char what[120];
    if (device.address >> 12 != account.address >> 12) {
        uint32_t old = rd32(main->image + device.adrp);
        snprintf(what, sizeof(what), "adrp x%u: the page of \"%.24s\" -> the page of \"%.24s\"", device.reg, device.text,
                 account.text);
        change(r, "main", device.adrp, old, set_adrp(old, device.adrp, account.address), what);
    }
    uint32_t old = rd32(main->image + device.add);
    snprintf(what, sizeof(what), "add x%u, x%u, #%#x (\"%.24s\") -> #%#x (\"%.24s\")", device.reg, device.reg,
             (unsigned)(device.address & 0xFFF), device.text, (unsigned)(account.address & 0xFFF), account.text);
    change(r, "main", device.add, old, set_imm12(old, (uint32_t)(account.address & 0xFFF)), what);
    change(r, "main", call, rd32(main->image + call), 0x2A1F03E0u, "bl nn::fs::MountDeviceSaveData -> mov w0, wzr");
    return true;
}

static bool device_32(NsoImage *main, FixRecord *r, const char *dev_name, const char *acc_name) {
    Mod m;
    if (!mod_open(main, &m)) return not_placed(r, "main's symbols cannot be read");
    long dev[4];
    if (stubs_of(&m, DEVICE, false, dev, 4) < 1)
        return not_placed(r, "main does not import nn::fs::MountDeviceSaveData, so there is nothing to redirect");
    uint32_t calls[4];
    if (calls32(main, dev[0], calls, 4) != 1) return not_placed(r, "expected one call to MountDeviceSaveData in main");
    uint32_t call = calls[0];
    StringArg32 device, account;
    if (!string_arg32(main, call, &device))
        return not_placed(r, "the code before the device mount does not form its name the expected way");
    long acc[16];
    int na = stubs_of(&m, ACCOUNT_PREFIX, true, acc, 16);
    uint32_t first = UINT32_MAX;
    for (int i = 0; i < na; i++) {
        uint32_t c[64];
        int n = calls32(main, acc[i], c, 64);
        for (int k = 0; k < n; k++)
            if (c[k] > call && c[k] < call + 0x100 && c[k] < first) first = c[k];
    }
    if (first == UINT32_MAX) return not_placed(r, "no MountSaveData call follows the device mount");
    if (!string_arg32(main, first, &account))
        return not_placed(r, "the code before the account mount does not form its name the expected way");
    if (dev_name ? strcmp(device.text, dev_name) || strcmp(account.text, acc_name) : !strcmp(device.text, account.text))
        return not_placed(r, dev_name ? "the mount names are not the ones the fix expects" : "both mounts have one name");
    char what[120];
    change(r, "main", call, rd32(main->image + call), 0xE3A00000u, "bl nn::fs::MountDeviceSaveData -> mov r0, #0");
    snprintf(what, sizeof(what), "the literal that forms the address of \"%.24s\" now forms \"%.24s\"", device.text,
             account.text);
    change(r, "main", device.literal, device.value, device.value + account.address - device.address, what);
    return true;
}

#define SET_HEAP "_ZN2nn2os17SetMemoryHeapSizeEm"
#define ALLOCATE "_ZN2nn2os19AllocateMemoryBlockEPmm"
#define OS_STORAGE "_ZN2nn2os6detail26g_OsResourceManagerStorageE"
#define BLOCK 0x2400000u

static const uint32_t SMO_WORDS[] = {
    0xa9be7bfd, 0x910003fd, 0xf9000bf3, 0x528002a1, 0x128fffc2, 0xaa1f03e3, 0xd4000521, 0x350001c0, 0xaa0103f3,
    0x528002c1, 0x128fffc2, 0xaa1f03e3, 0xd4000521, 0x35000100, 0xcb010260, 0xd1600000, 0x926ba800, 0xd2b9000b,
    0xeb0b001f, 0x9a8b9000, 0x14000002, 0x52b90000, 0xf9400bf3, 0xa8c27bfd, 0xd65f03c0, 0xd503201f, 0xd503201f,
    0xd503201f, 0xa9be7bfd, 0x910003fd, 0xf9000bf3, 0xaa0003f3, 0xaa1303e0, 0x97fff719, 0x34000100, 0xd2a48009,
    0xeb09027f, 0x54000083, 0xd2a08009, 0xcb090273, 0x17fffff8, 0xaa1f03f3, 0xd000cdaa, 0x913c014a, 0xf9000153,
    0xf9400bf3, 0xa8c27bfd, 0xd65f03c0, 0xa9be7bfd, 0x910003fd, 0xf9000bf3, 0xaa0003f3, 0xf900027f, 0x97fff709,
    0x35000260, 0xf9400260, 0xb4000220, 0x94000027, 0xb4000100, 0xd29ff70c, 0xf2a0122c, 0xf86c6809, 0x910dc129,
    0xa9400520, 0x94000018, 0x14000004, 0xf9400260, 0xd2a04801, 0x94000014, 0x2a1f03e0, 0xf9400bf3, 0xa8c27bfd,
    0xd65f03c0, 0xaa1f03e9, 0xf900013f, 0xd503201f, 0xd000cda9, 0x913c0129, 0xf9400128, 0xd2b7f80a, 0xb40000c8,
    0xd2a0480b, 0xcb0b0108, 0xeb0a011f, 0x9a8a9108, 0xd65f03c0, 0xaa0a03e8, 0xd65f03c0, 0x8b010001, 0xeb01001f,
    0x540000a2, 0xf9400009, 0xf9000009, 0x91400400, 0x17fffffb, 0xd65f03c0, 0xa9be7bfd, 0x910003fd, 0xb00082e9,
    0xf9403129, 0xd290fd0c, 0xf2a0120c, 0xcb0c012b, 0xf9000beb, 0xf2402d7f, 0x54000221, 0xd292920c, 0xf2a0010c,
    0x8b0c0160, 0xf9000fe0, 0x52800021, 0x94000011, 0x34000140, 0xf9400fe9, 0xb940012d, 0x528f7fae, 0x72b537ee,
    0x6b0e01bf, 0x54000081, 0xf9400be0, 0xa8c27bfd, 0xd65f03c0, 0xaa1f03e0, 0xa8c27bfd, 0xd65f03c0, 0xd503201f,
    0xd503201f, 0xd503201f, 0xd10103ff, 0xb90033e1, 0xaa0003e2, 0x910003e0, 0xd40000c1, 0x35000160, 0xb94013e9,
    0x34000129, 0xb9401be9, 0xb94033ea, 0x0a0a0129, 0x6b0a013f, 0x54000081, 0x52800020, 0x910103ff, 0xd65f03c0,
    0x2a1f03e0, 0x910103ff, 0xd65f03c0};
#define SMO_NWORDS (sizeof(SMO_WORDS) / sizeof(SMO_WORDS[0]))
enum { E_HEAP_SIZE = 0x000, E_SET_HEAP = 0x070, E_AMB_HOOK = 0x0C0, E_ARENA_SIZE = 0x130 };

typedef struct {
    uint32_t size_site, set_heap_site, allocate_site, skip_from, skip_to, arena_site;
    uint32_t heap_max, recording, arena_max;
    long plt_set_heap, plt_allocate;
    uint32_t cave;
    uint64_t slot;
    uint64_t sdk_ref, sdk_set_heap, sdk_os_got, sdk_heap_manager, main_sdk_ref;
    char sdk_ref_symbol[96];
} SmoPlan;

static bool movz_w_shifted(uint32_t w, uint32_t *reg, uint32_t *value) {
    if ((w & 0xFFE00000u) != 0x52A00000u) return false;
    *reg = w & 31;
    *value = ((w >> 5) & 0xFFFF) << 16;
    return true;
}

static bool decode_bitmask32(uint32_t immr, uint32_t imms, uint32_t *out) {
    uint32_t inverted = ~imms & 0x3F;
    int len = -1;
    for (int b = 5; b >= 0; b--)
        if (inverted >> b & 1) {
            len = b;
            break;
        }
    if (len < 1) return false;
    uint32_t size = 1u << len, levels = size - 1, s = imms & levels, r = immr & levels;
    if (s == levels) return false;
    uint64_t mask = size == 32 ? 0xFFFFFFFFull : ((1ull << size) - 1);
    uint64_t elem = (1ull << (s + 1)) - 1;
    if (r) elem = ((elem >> r) | (elem << (size - r))) & mask;
    uint32_t v = 0;
    for (uint32_t at = 0; at < 32; at += size) v |= (uint32_t)(elem << at);
    *out = v;
    return true;
}

static bool is_import_stub(const Mod *m, uint32_t target) {
    const NsoImage *nso = m->nso;
    if ((uint64_t)target + 16 > nso->size[0]) return false;
    uint32_t w0 = rd32(nso->image + target), w1 = rd32(nso->image + target + 4), w3 = rd32(nso->image + target + 12);
    if ((w0 & 0x9F00001Fu) != 0x90000010u || (w1 & 0xFFC003FFu) != 0xF9400211u || w3 != 0xD61F0220u) return false;
    uint64_t slot = adrp_target(w0, target) + ((w1 >> 10) & 0xFFF) * 8;
    int n = 0;
    Reloc *r = relocs(m, &n);
    bool found = false;
    for (int i = 0; i < n && !found; i++) found = r[i].offset == slot && r[i].symbol;
    free(r);
    return found;
}

static bool mov_w1(uint32_t w, uint32_t *value) {
    if ((w & 0xFF80001Fu) == 0x52800001u) {
        *value = ((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3));
        return true;
    }
    if ((w & 0xFF80001Fu) == 0x12800001u) {
        *value = ~(((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3)));
        return true;
    }
    if ((w & 0xFFC003FFu) == 0x320003E1u)
        return decode_bitmask32((w >> 16) & 0x3F, (w >> 10) & 0x3F, value);
    return false;
}

static bool smo_sdk(FixModule *mods, int count, NsoImage *main, NsoImage *sdk, SmoPlan *p, FixRecord *r) {
    Mod sm, mm;
    if (!mod_open(sdk, &sm) || !mod_open(main, &mm)) return not_placed(r, "the modules' symbols cannot be read");
    int nrel = 0;
    Reloc *rel = relocs(&mm, &nrel);
    if (!rel) return not_placed(r, "not enough memory");
    bool found = false;
    for (int i = 0; i < nrel && !found; i++) {
        if ((rel[i].kind != 257 && rel[i].kind != 1025) || !rel[i].symbol || rel[i].symbol >= mm.count ||
            sym_value(&mm, rel[i].symbol))
            continue;
        const char *name = sym_name(&mm, rel[i].symbol);
        long def = sym_defined(&sm, name);
        if (def < 0) continue;
        bool elsewhere = false;
        for (int k = 0; k < count && !elsewhere; k++) {
            if (mods[k].nso == sdk) continue;
            Mod o;
            if (mod_open(mods[k].nso, &o) && sym_defined(&o, name) >= 0) elsewhere = true;
        }
        if (elsewhere) continue;
        p->main_sdk_ref = rel[i].offset;
        p->sdk_ref = sym_value(&sm, (uint32_t)def) + rel[i].addend;
        snprintf(p->sdk_ref_symbol, sizeof(p->sdk_ref_symbol), "%s", name);
        found = true;
    }
    if (!found) {
        free(rel);
        return not_placed(r, "main holds no load-time pointer into the sdk");
    }
    if (p->main_sdk_ref & 7) {
        free(rel);
        return not_placed(r, "main's pointer into the sdk is not 8-byte aligned");
    }
    long sh = sym_defined(&sm, SET_HEAP);
    p->sdk_set_heap = sh >= 0 ? sym_value(&sm, (uint32_t)sh) : 0;
    if (sh < 0 || p->sdk_set_heap + 0x20 > sdk->size[0] || rd32(sdk->image + p->sdk_set_heap) != 0xA9BF7BFDu) {
        free(rel);
        return not_placed(r, "the sdk's SetMemoryHeapSize does not start the expected way");
    }
    const uint8_t *code = sdk->image + p->sdk_set_heap;
    uint32_t a = rd32(code + 8), l = rd32(code + 12), add = rd32(code + 20);
    if ((a & 0x9F000000u) != 0x90000000u || (l & 0xFFC00000u) != 0xF9400000u || (add & 0xFFC00000u) != 0x91000000u) {
        free(rel);
        return not_placed(r, "the sdk's SetMemoryHeapSize does not find its heap manager the expected way");
    }
    p->sdk_os_got = adrp_target(a, (uint32_t)p->sdk_set_heap + 8) + ((l >> 10) & 0xFFF) * 8;
    p->sdk_heap_manager = (add >> 10) & 0xFFF;
    free(rel);
    int nsr = 0;
    rel = relocs(&sm, &nsr);
    bool storage = false;
    for (int i = 0; rel && i < nsr; i++)
        if (rel[i].offset == p->sdk_os_got)
            storage = rel[i].kind == 1025 && rel[i].symbol < sm.count && !strcmp(sym_name(&sm, rel[i].symbol), OS_STORAGE);
    free(rel);
    if (!storage) return not_placed(r, "the sdk's SetMemoryHeapSize does not use the OS resource manager storage");
    long al = sym_defined(&sm, ALLOCATE);
    bool same = false;
    if (al >= 0) {
        uint64_t at = sym_value(&sm, (uint32_t)al);
        for (int i = 0; i < 8 && at + 4 * (uint64_t)i + 4 <= sdk->size[0]; i++) {
            uint32_t w = rd32(sdk->image + at + 4 * i);
            if ((w & 0xFFC00000u) == 0x91000000u && ((w >> 10) & 0xFFF) == p->sdk_heap_manager) same = true;
            if ((w & 0xFFC00000u) == 0xF9400000u && ((w >> 10) & 0xFFF) * 8 == p->sdk_heap_manager) same = true;
        }
    }
    if (!same) return not_placed(r, "the sdk's AllocateMemoryBlock does not use the same heap manager");
    if (p->sdk_ref >> 32 || p->sdk_set_heap >> 32 || p->sdk_os_got >> 32 || p->main_sdk_ref >> 32)
        return not_placed(r, "an sdk offset does not fit in 32 bits");
    return true;
}

static bool smo_find(FixModule *mods, int count, NsoImage *main, NsoImage *sdk, SmoPlan *p, FixRecord *r) {
    memset(p, 0, sizeof(*p));
    Mod m;
    if (!mod_open(main, &m)) return not_placed(r, "main's symbols cannot be read");
    long s1[4], s2[4];
    if (stubs_of(&m, SET_HEAP, false, s1, 4) < 1) return not_placed(r, "main does not import nn::os::SetMemoryHeapSize");
    if (stubs_of(&m, ALLOCATE, false, s2, 4) < 1) return not_placed(r, "main does not import nn::os::AllocateMemoryBlock");
    p->plt_set_heap = s1[0];
    p->plt_allocate = s2[0];
    long start_sym = sym_defined(&m, "nninitStartup");
    if (start_sym < 0) return not_placed(r, "main does not define nninitStartup (the game leaves heap set-up to the sdk)");
    uint32_t start = (uint32_t)sym_value(&m, (uint32_t)start_sym), end = 0;
    for (uint32_t at = start; at < start + 0x200 && at + 4 <= main->size[0]; at += 4)
        if (rd32(main->image + at) == 0xD65F03C0u) {
            end = at + 4;
            break;
        }
    if (!end) return not_placed(r, "nninitStartup is longer than expected");
    uint32_t calls[64], targets[64];
    int nc = 0;
    for (uint32_t at = start; at < end; at += 4) {
        uint32_t w = rd32(main->image + at);
        if (is_bl64(w) && nc < 64) {
            calls[nc] = at;
            targets[nc++] = (uint32_t)branch_target64(w, at);
        }
    }
    int heap_calls = 0;
    for (int i = 0; i < nc; i++)
        if (targets[i] == p->plt_set_heap) {
            heap_calls++;
            p->set_heap_site = calls[i];
        }
    if (heap_calls != 1) return not_placed(r, "nninitStartup should call SetMemoryHeapSize once");
    p->size_site = p->set_heap_site - 4;
    uint32_t reg, value;
    if (!movz_w_shifted(rd32(main->image + p->size_site), &reg, &value) || reg != 0)
        return not_placed(r, "the heap size is not a constant loaded right before SetMemoryHeapSize");
    p->heap_max = value;
    bool saves = false;
    for (uint32_t at = start; at < p->size_site; at += 4) saves |= (rd32(main->image + at) & 0xFFC07FFFu) == 0xA9007BFDu;
    if (!saves) return not_placed(r, "nninitStartup does not save its return address before setting the heap");
    uint32_t allocs[4];
    int na = 0;
    for (int i = 0; i < nc; i++)
        if (targets[i] == p->plt_allocate && calls[i] > p->set_heap_site && na < 4) allocs[na++] = calls[i];
    if (!na) return not_placed(r, "nninitStartup does not call AllocateMemoryBlock after setting the heap");
    p->allocate_site = allocs[0];
    int blocks = 0;
    bool block_ok = true;
    for (uint32_t at = p->set_heap_site + 4; at < p->allocate_site; at += 4)
        if (movz_w_shifted(rd32(main->image + at), &reg, &value)) {
            blocks++;
            block_ok &= value == BLOCK;
        }
    if (blocks != 1 || !block_ok) return not_placed(r, "the block nninitStartup gives to malloc is not the expected 36 MiB");
    if (na > 2) return not_placed(r, "nninitStartup allocates more blocks than expected");
    if (na > 1) {
        uint32_t second = allocs[1], before = 0;
        int after = -1;
        for (int i = 0; i < nc; i++) {
            if (calls[i] < second) before = calls[i];
            if (calls[i] > second && after < 0) after = i;
        }
        if (after < 0) return not_placed(r, "the code after the second AllocateMemoryBlock is not the expected recording set-up");
        if (!is_import_stub(&m, targets[after]))
            return not_placed(r, "the code after the second AllocateMemoryBlock is not the expected recording set-up");
        p->skip_from = before + 4;
        p->skip_to = calls[after] + 4;
        int inside = 0;
        for (int i = 0; i < nc; i++) inside += calls[i] >= p->skip_from && calls[i] < p->skip_to;
        if (!(p->skip_from <= second && second < p->skip_to) || inside != 2)
            return not_placed(r, "the gameplay-recording set-up in nninitStartup is not the expected two calls");
        bool got = false;
        for (uint32_t at = p->skip_from; at < p->skip_to && !got; at += 4) got = mov_w1(rd32(main->image + at), &p->recording);
        if (!got) return not_placed(r, "the size of the gameplay-recording block could not be read");
    }
    int64_t arena = (int64_t)p->heap_max - BLOCK - p->recording;
    if (arena <= 0 || arena & 0xFFFF) return not_placed(r, "the arena size cannot be derived from the heap size");
    p->arena_max = (uint32_t)arena;
    uint32_t wanted = 0x52A00008u | (((uint32_t)arena >> 16) & 0xFFFF) << 5, sites = 0;
    for (uint32_t at = 4; at + 12 < main->size[0]; at += 4) {
        if (rd32(main->image + at) != wanted) continue;
        bool stored = (rd32(main->image + at + 4) & 0xFFC003FFu) == 0xF90003E8u ||
                      (rd32(main->image + at + 8) & 0xFFC003FFu) == 0xF90003E8u;
        if (stored && is_bl64(rd32(main->image + at - 4))) {
            sites++;
            p->arena_site = at;
        }
    }
    if (sites != 1) return not_placed(r, "expected one place that sets the arena size");
    p->cave = (main->size[0] + 15) & ~15u;
    if (p->cave + 4 * SMO_NWORDS > main->mem[1]) return not_placed(r, "main has too few free bytes after its code for the fix");
    uint64_t data_end = (uint64_t)main->mem[2] + main->size[2] + main->bss_size;
    p->slot = data_end - 0x100;
    uint32_t mod0 = rd32(main->image + 4);
    uint64_t bss_end = (uint64_t)mod0 + (uint64_t)(int64_t)(int32_t)rd32(main->image + mod0 + 12);
    if (data_end & 0xFFF || bss_end > p->slot) return not_placed(r, "main has no unused bytes after its bss for the fix's variable");
    return smo_sdk(mods, count, main, sdk, p, r);
}

static bool smo_build(const SmoPlan *p, uint32_t *w, FixRecord *r) {
    memcpy(w, SMO_WORDS, sizeof(SMO_WORDS));
    uint32_t base = p->cave;
#define AT(i) (base + 4u * (uint32_t)(i))
    w[17] = set_imm16(w[17], p->heap_max >> 16);
    w[21] = set_imm16(w[21], p->heap_max >> 16);
    w[33] = branch64(AT(33), (uint32_t)p->plt_set_heap, true);
    w[53] = branch64(AT(53), (uint32_t)p->plt_allocate, true);
    w[42] = set_adrp(w[42], AT(42), p->slot);
    w[43] = set_imm12(w[43], (uint32_t)(p->slot & 0xFFF));
    w[76] = set_adrp(w[76], AT(76), p->slot);
    w[77] = set_imm12(w[77], (uint32_t)(p->slot & 0xFFF));
    w[59] = set_imm16(w[59], (uint32_t)(p->sdk_os_got & 0xFFFF));
    w[60] = set_imm16(w[60], (uint32_t)(p->sdk_os_got >> 16));
    if (p->sdk_heap_manager >= 0x1000) return not_placed(r, "the sdk's heap manager offset does not fit");
    w[62] = set_imm12(w[62], (uint32_t)p->sdk_heap_manager);
    w[79] = set_imm16(w[79], p->arena_max >> 16);
    w[98] = set_adrp(w[98], AT(98), p->main_sdk_ref);
    w[99] = set_imm12(w[99], (uint32_t)((p->main_sdk_ref & 0xFFF) >> 3));
    w[100] = set_imm16(w[100], (uint32_t)(p->sdk_ref & 0xFFFF));
    w[101] = set_imm16(w[101], (uint32_t)(p->sdk_ref >> 16));
    w[106] = set_imm16(w[106], (uint32_t)(p->sdk_set_heap & 0xFFFF));
    w[107] = set_imm16(w[107], (uint32_t)(p->sdk_set_heap >> 16));
    int null_stores = 0;
    uint64_t end = base + 4 * SMO_NWORDS;
    for (uint32_t i = 0; i < SMO_NWORDS; i++) {
        uint32_t x = w[i], at = AT(i);
        int64_t target = -1;
        if ((x & 0x7C000000u) == 0x14000000u) target = branch_target64(x, at);
        else if ((x & 0xFF000010u) == 0x54000000u || (x & 0x7E000000u) == 0x34000000u) {
            int64_t imm = (x >> 5) & 0x7FFFF;
            if (imm & 0x40000) imm -= 1 << 19;
            target = at + imm * 4;
        } else if ((x & 0x9F000000u) == 0x10000000u) {
            int64_t imm = (int64_t)(((x >> 5) & 0x7FFFF) << 2 | ((x >> 29) & 3));
            if (imm & (1 << 20)) imm -= 1 << 21;
            target = at + imm;
        }
        if (target >= 0 && !(target >= base && (uint64_t)target < end) && target != p->plt_set_heap &&
            target != p->plt_allocate)
            return not_placed(r, "the added code would branch outside itself");
        if ((x & 0x9F000000u) == 0x90000000u) {
            uint64_t page = adrp_target(x, at);
            if (page != (p->slot & ~0xFFFull) && page != (p->main_sdk_ref & ~0xFFFull))
                return not_placed(r, "the added code would address an unexpected page");
        }
        if ((x & 0xFFDFFC1Fu) == 0xD61F0000u) return not_placed(r, "the added code has an indirect branch");
        if ((x & 0xFFE0001Fu) == 0xD4000001u) {
            uint32_t n = (x >> 5) & 0xFFFF;
            if (n != 0x29 && n != 6) return not_placed(r, "the added code would make an unexpected system call");
        }
        if (x == 0xF900013Fu) {
            if (!i || w[i - 1] != 0xAA1F03E9u) return not_placed(r, "unexpected store in the added code");
            null_stores++;
        }
    }
    if (null_stores != 1) return not_placed(r, "the added code should hold exactly one deliberate crash");
    return true;
#undef AT
}

static bool smo_apply(FixModule *mods, int count, NsoImage *main, NsoImage *sdk, FixRecord *r) {
    if (nso_is32(main)) return not_placed(r, "this fix is for the 64-bit game");
    SmoPlan p;
    uint32_t words[SMO_NWORDS];
    if (!smo_find(mods, count, main, sdk, &p, r) || !smo_build(&p, words, r)) return false;
    char what[120];
    uint32_t cave = p.cave;
    snprintf(what, sizeof(what), "mov w0, #%#x (heap size) -> bl heap_size (free memory - 8 MiB, at most that)", p.heap_max);
    change(r, "main", p.size_site, rd32(main->image + p.size_site), branch64(p.size_site, cave + E_HEAP_SIZE, true), what);
    change(r, "main", p.set_heap_site, rd32(main->image + p.set_heap_site), branch64(p.set_heap_site, cave + E_SET_HEAP, true),
           "bl nn::os::SetMemoryHeapSize -> bl set_heap (retries with less)");
    change(r, "main", p.allocate_site, rd32(main->image + p.allocate_site),
           branch64(p.allocate_site, cave + E_AMB_HOOK, true),
           "bl nn::os::AllocateMemoryBlock -> bl amb_hook (then every heap page is written once)");
    if (p.recording) {
        snprintf(what, sizeof(what), "the %u MiB gameplay-recording block is skipped (b %#x)", p.recording >> 20, p.skip_to);
        change(r, "main", p.skip_from, rd32(main->image + p.skip_from), branch64(p.skip_from, p.skip_to, false), what);
    }
    snprintf(what, sizeof(what), "mov w8, #%#x (arena size) -> bl arena_size (heap - 36 MiB, at most that)", p.arena_max);
    change(r, "main", p.arena_site, rd32(main->image + p.arena_site), branch64(p.arena_site, cave + E_ARENA_SIZE, true), what);
    memset(main->image + main->size[0], 0, cave - main->size[0]);
    for (uint32_t i = 0; i < SMO_NWORDS; i++) wr32(main->image + cave + 4 * i, words[i]);
    main->size[0] = cave + 4 * (uint32_t)SMO_NWORDS;
    r->cave_start = cave;
    r->cave_size = 4 * (uint32_t)SMO_NWORDS;
    snprintf(r->note, sizeof(r->note), "sdk offsets read from this game's sdk: heap manager at [sdk+%#llx]+%#llx, base "
             "found through main+%#llx", (unsigned long long)p.sdk_os_got, (unsigned long long)p.sdk_heap_manager,
             (unsigned long long)p.main_sdk_ref);
    return true;
}

#define AL_INIT_OBSERVER "_ZN2nn4diag34InitializeApplicationAbortObserverEv"
#define AL_RECORD 0x138u
#define AL_FRAME 0x180u
#define AL_REC_AT 0x40u
#define AL_FRAMES 32u

typedef struct {
    uint32_t w[160];
    int n;
    uint32_t base;
    int fix_at[24], fix_to[24], nfix;
} AlCode;

static uint32_t al_at(const AlCode *c) { return c->base + 4u * (uint32_t)c->n; }
static void al_put(AlCode *c, uint32_t w) {
    if (c->n < (int)(sizeof(c->w) / sizeof(c->w[0]))) c->w[c->n] = w;
    c->n++;
}
static void al_mov32(AlCode *c, int rd, uint32_t v) {
    al_put(c, 0x52800000u | (v & 0xFFFF) << 5 | (uint32_t)rd);
    if (v >> 16) al_put(c, 0x72A00000u | (v >> 16) << 5 | (uint32_t)rd);
}
static void al_mov64(AlCode *c, int rd, uint64_t v) {
    al_put(c, 0xD2800000u | (uint32_t)(v & 0xFFFF) << 5 | (uint32_t)rd);
    for (uint32_t hw = 1; hw < 4; hw++)
        if ((v >> (16 * hw)) & 0xFFFF) al_put(c, 0xF2800000u | hw << 21 | (uint32_t)((v >> (16 * hw)) & 0xFFFF) << 5 | (uint32_t)rd);
}
static uint32_t al_adr(uint32_t at, uint32_t target, int rd) {
    uint32_t d = (target - at) & 0x1FFFFF;
    return 0x10000000u | (d & 3) << 29 | (d >> 2) << 5 | (uint32_t)rd;
}
static uint32_t al_cond(uint32_t at, uint32_t target, uint32_t cond) {
    return 0x54000000u | (((target - at) >> 2) & 0x7FFFF) << 5 | cond;
}
static void al_label_use(AlCode *c, int label) {
    if (c->nfix < 24) c->fix_at[c->nfix] = c->n, c->fix_to[c->nfix] = label;
    c->nfix++;
}

typedef struct {
    uint32_t hook, displaced, got, cave;
    uint64_t nnmain, main_size, sdk_size;
    long set_auto_abort, delete_file, create_file, open_file, write_file, close_file, commit;
    bool create3;
    char mount[16];
} AlPlan;

static bool al_pc_relative(uint32_t w) {
    return (w & 0x1F000000u) == 0x10000000u || (w & 0x7C000000u) == 0x14000000u || (w & 0xFF000010u) == 0x54000000u ||
           (w & 0x7E000000u) == 0x34000000u || (w & 0x7E000000u) == 0x36000000u || (w & 0x3B000000u) == 0x18000000u ||
           (w & 0xFE1F0000u) == 0xD61F0000u;
}

static bool al_build(const AlPlan *p, AlCode *c) {
    memset(c, 0, sizeof(*c));
    c->base = p->cave;
    enum { L_LOOP, L_STORE, L_WALKED, L_SKIP, L_PATH, L_MOUNT, L_END, L_COUNT };
    int label[L_COUNT];
    for (int i = 0; i < L_COUNT; i++) label[i] = -1;
    al_put(c, 0xA9800000u | ((uint32_t)(-(int32_t)AL_FRAME / 8) & 0x7F) << 15 | 30u << 10 | 31u << 5 | 29u);
    al_put(c, 0x910003FDu);
    al_put(c, 0xA9000000u | (0x10u / 8) << 15 | 20u << 10 | 31u << 5 | 19u);
    al_put(c, 0xAA0003F3u);
    al_put(c, 0x91000000u | AL_REC_AT << 10 | 31u << 5 | 20u);
    al_mov32(c, 9, 0x42415353u);
    al_put(c, 0xB9000000u | 0u << 10 | 20u << 5 | 9u);
    al_mov32(c, 9, 1);
    al_put(c, 0xB9000000u | 1u << 10 | 20u << 5 | 9u);
    al_put(c, set_adrp(0x90000009u, al_at(c), 0));
    al_put(c, 0xF9000000u | 1u << 10 | 20u << 5 | 9u);
    al_put(c, set_adrp(0x9000000Au, al_at(c), p->got));
    al_put(c, 0xF9400000u | ((p->got & 0xFFF) / 8) << 10 | 10u << 5 | 10u);
    al_mov64(c, 11, p->nnmain);
    al_put(c, 0xCB000000u | 11u << 16 | 10u << 5 | 10u);
    al_put(c, 0xF9000000u | 2u << 10 | 20u << 5 | 10u);
    al_put(c, 0xB9400000u | (0x30u / 4) << 10 | 19u << 5 | 11u);
    al_put(c, 0xB9000000u | (0x18u / 4) << 10 | 20u << 5 | 11u);
    al_put(c, 0xB9400000u | (0x28u / 4) << 10 | 19u << 5 | 11u);
    al_put(c, 0xB9000000u | (0x1Cu / 4) << 10 | 20u << 5 | 11u);
    al_mov32(c, 11, (uint32_t)(p->main_size > 0xFFFFFFFFu ? 0xFFFFFFFFu : p->main_size));
    al_put(c, 0xB9000000u | (0x20u / 4) << 10 | 20u << 5 | 11u);
    al_mov32(c, 11, (uint32_t)(p->sdk_size > 0xFFFFFFFFu ? 0xFFFFFFFFu : p->sdk_size));
    al_put(c, 0xB9000000u | (0x24u / 4) << 10 | 20u << 5 | 11u);
    al_put(c, 0xB9400000u | 0u << 10 | 19u << 5 | 11u);
    al_put(c, 0xB9000000u | (0x2Cu / 4) << 10 | 20u << 5 | 11u);
    al_put(c, 0xD53BE020u | 11u);
    al_put(c, 0xF9000000u | (0x30u / 8) << 10 | 20u << 5 | 11u);
    al_put(c, 0xF94003ECu);
    al_put(c, 0xF94007EDu);
    al_put(c, 0x52800000u | 14u);
    al_put(c, 0x910003E9u);
    al_put(c, al_adr(al_at(c), p->cave, 15));
    al_label_use(c, L_END);
    al_put(c, 0x10000010u);
    label[L_LOOP] = c->n;
    al_put(c, 0xEB0F01BFu);
    al_label_use(c, L_STORE);
    al_put(c, 0x54000003u);
    al_put(c, 0xEB1001BFu);
    al_label_use(c, L_SKIP);
    al_put(c, 0x54000003u);
    label[L_STORE] = c->n;
    al_put(c, 0x91000000u | 0x38u << 10 | 20u << 5 | 17u);
    al_put(c, 0xF8207800u | 14u << 16 | 17u << 5 | 13u);
    al_put(c, 0x11000400u | 14u << 5 | 14u);
    al_put(c, 0x7100001Fu | AL_FRAMES << 10 | 14u << 5);
    al_label_use(c, L_WALKED);
    al_put(c, 0x54000002u);
    al_label_use(c, L_WALKED);
    al_put(c, 0xB400000Cu);
    al_put(c, 0xF240081Fu | 12u << 5);
    al_label_use(c, L_WALKED);
    al_put(c, 0x54000001u);
    al_put(c, 0xEB09019Fu);
    al_label_use(c, L_WALKED);
    al_put(c, 0x54000009u);
    al_put(c, 0xCB09018Au);
    al_put(c, 0xF140015Fu | 0x40u << 10);
    al_label_use(c, L_WALKED);
    al_put(c, 0x54000002u);
    al_put(c, 0xA9400000u | 13u << 10 | 12u << 5 | 17u);
    al_put(c, 0xAA0C03E9u);
    al_put(c, 0xAA1103ECu);
    al_put(c, branch64(al_at(c), p->cave + 4u * (uint32_t)label[L_LOOP], false));
    label[L_WALKED] = c->n;
    al_put(c, 0xB9000000u | (0x28u / 4) << 10 | 20u << 5 | 14u);
    al_put(c, 0x52800000u);
    al_put(c, branch64(al_at(c), (uint32_t)p->set_auto_abort, true));
    al_label_use(c, L_PATH);
    al_put(c, 0x10000000u);
    al_put(c, branch64(al_at(c), (uint32_t)p->delete_file, true));
    al_label_use(c, L_PATH);
    al_put(c, 0x10000000u);
    al_mov32(c, 1, AL_RECORD);
    if (p->create3) al_put(c, 0x52800002u);
    al_put(c, branch64(al_at(c), (uint32_t)p->create_file, true));
    al_label_use(c, L_SKIP);
    al_put(c, 0x35000000u);
    al_put(c, 0x91000000u | 0x20u << 10 | 31u << 5 | 0u);
    al_label_use(c, L_PATH);
    al_put(c, 0x10000001u);
    al_put(c, 0x528000C2u);
    al_put(c, branch64(al_at(c), (uint32_t)p->open_file, true));
    al_label_use(c, L_SKIP);
    al_put(c, 0x35000000u);
    al_put(c, 0x52800029u);
    al_put(c, 0xB9000000u | (0x28u / 4) << 10 | 31u << 5 | 9u);
    al_put(c, 0xF9400000u | (0x20u / 8) << 10 | 31u << 5 | 0u);
    al_put(c, 0xD2800001u);
    al_put(c, 0xAA1403E2u);
    al_mov32(c, 3, AL_RECORD);
    al_put(c, 0x91000000u | 0x28u << 10 | 31u << 5 | 4u);
    al_put(c, branch64(al_at(c), (uint32_t)p->write_file, true));
    al_put(c, 0xF9400000u | (0x20u / 8) << 10 | 31u << 5 | 0u);
    al_put(c, branch64(al_at(c), (uint32_t)p->close_file, true));
    al_label_use(c, L_MOUNT);
    al_put(c, 0x10000000u);
    al_put(c, branch64(al_at(c), (uint32_t)p->commit, true));
    label[L_SKIP] = c->n;
    al_put(c, 0xAA1303E0u);
    al_put(c, 0xA9400000u | (0x10u / 8) << 15 | 20u << 10 | 31u << 5 | 19u);
    al_put(c, 0xA8C00000u | (AL_FRAME / 8) << 15 | 30u << 10 | 31u << 5 | 29u);
    al_put(c, p->displaced);
    al_put(c, branch64(al_at(c), p->hook + 4, false));
    label[L_END] = c->n;
    label[L_PATH] = c->n;
    char path[40];
    int plen = snprintf(path, sizeof(path), "%s:/" FIX_ABORT_FILE, p->mount) + 1;
    int pwords = (plen + 3) / 4;
    label[L_MOUNT] = c->n + pwords;
    int mwords = ((int)strlen(p->mount) + 1 + 3) / 4;
    uint8_t text[64] = {0};
    memcpy(text, path, (size_t)plen);
    memcpy(text + 4 * pwords, p->mount, strlen(p->mount) + 1);
    for (int i = 0; i < pwords + mwords; i++) al_put(c, rd32(text + 4 * i));
    if (c->n > (int)(sizeof(c->w) / sizeof(c->w[0])) || c->nfix > 24) return false;
    for (int i = 0; i < c->nfix; i++) {
        int at = c->fix_at[i], to = label[c->fix_to[i]];
        uint32_t from = c->base + 4u * (uint32_t)at, target = c->base + 4u * (uint32_t)to, w = c->w[at];
        if ((w & 0x9F000000u) == 0x10000000u) c->w[at] = al_adr(from, target, (int)(w & 31));
        else if ((w & 0xFF000010u) == 0x54000000u) c->w[at] = al_cond(from, target, w & 0xF);
        else c->w[at] = (w & 0xFF00001Fu) | (((target - from) >> 2) & 0x7FFFF) << 5;
    }
    return true;
}

static bool al_find(FixModule *mods, int count, AlPlan *p, NsoImage **sdk_out, FixRecord *r) {
    NsoImage *main = NULL, *sdk = NULL;
    for (int i = 0; i < count; i++) {
        if (!strcmp(mods[i].name, "main")) main = mods[i].nso;
        if (!strcmp(mods[i].name, "sdk")) sdk = mods[i].nso;
    }
    if (!main || !sdk) return not_placed(r, "the game has no main or no sdk module");
    if (nso_is32(sdk)) return not_placed(r, "not done for 32-bit games yet");
    memset(p, 0, sizeof(*p));
    *sdk_out = sdk;
    long long init = fixes_defined(sdk, AL_INIT_OBSERVER);
    if (init < 0 || (init & 3) || (uint64_t)init + 64 > sdk->size[0])
        return not_placed(r, "the sdk has no application abort observer");
    uint64_t observer = 0;
    for (uint32_t at = (uint32_t)init; at + 8 <= (uint32_t)init + 64; at += 4) {
        uint32_t a = rd32(sdk->image + at), b = rd32(sdk->image + at + 4);
        if ((a & 0x9F00001Fu) == 0x90000001u && (b & 0xFFC003FFu) == 0x91000021u) {
            observer = adrp_target(a, at) + ((b >> 10) & 0xFFF);
            break;
        }
    }
    if (!observer || (observer & 3) || observer + 8 > sdk->size[0]) return not_placed(r, "the abort observer is not found");
    p->hook = (uint32_t)observer;
    p->displaced = rd32(sdk->image + p->hook);
    if (al_pc_relative(p->displaced)) return not_placed(r, "the abort observer starts with a PC-relative instruction");
    static const char *const NAMES[][2] = {
        {"_ZN2nn2fs19SetEnabledAutoAbortEb", NULL},
        {"_ZN2nn2fs10DeleteFileEPKc", NULL},
        {"_ZN2nn2fs10CreateFileEPKcl", "_ZN2nn2fs10CreateFileEPKcli"},
        {"_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", NULL},
        {"_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", NULL},
        {"_ZN2nn2fs9CloseFileENS0_10FileHandleE", NULL},
        {"_ZN2nn2fs6CommitEPKc", "_ZN2nn2fs14CommitSaveDataEPKc"},
    };
    long *slots[] = {&p->set_auto_abort, &p->delete_file, &p->create_file, &p->open_file, &p->write_file, &p->close_file, &p->commit};
    for (int i = 0; i < 7; i++) {
        long long at = fixes_defined(sdk, NAMES[i][0]);
        if (at < 0 && NAMES[i][1]) {
            at = fixes_defined(sdk, NAMES[i][1]);
            if (i == 2) p->create3 = at >= 0;
        }
        if (at < 0 || (at & 3) || (uint64_t)at >= sdk->size[0]) {
            char why[160];
            snprintf(why, sizeof(why), "the sdk does not have %s", NAMES[i][0]);
            return not_placed(r, why);
        }
        *slots[i] = (long)at;
    }
    long long nnmain = fixes_defined(main, "nnMain");
    if (nnmain < 0) return not_placed(r, "main does not export nnMain");
    p->nnmain = (uint64_t)nnmain;
    p->main_size = main->image_size;
    p->sdk_size = sdk->image_size;
    Mod sm;
    if (!mod_open(sdk, &sm)) return not_placed(r, "the sdk's symbols cannot be read");
    int nr = 0;
    Reloc *rel = relocs(&sm, &nr);
    for (int i = 0; rel && i < nr && !p->got; i++)
        if (rel[i].symbol && rel[i].symbol < sm.count && !sym_value(&sm, rel[i].symbol) &&
            !strcmp(sym_name(&sm, rel[i].symbol), "nnMain") && !(rel[i].offset & 7) && rel[i].offset < sdk->image_size)
            p->got = (uint32_t)rel[i].offset;
    free(rel);
    if (!p->got) return not_placed(r, "the sdk does not import nnMain");
    Mod mm;
    if (!mod_open(main, &mm)) return not_placed(r, "main's symbols cannot be read");
    long acc[16];
    int na = stubs_of(&mm, ACCOUNT_PREFIX, true, acc, 16);
    uint32_t first = UINT32_MAX;
    for (int i = 0; i < na; i++) {
        uint32_t c[8];
        int n = calls64(main, acc[i], 0, main->size[0], c, 8);
        for (int k = 0; k < n; k++)
            if (c[k] < first) first = c[k];
    }
    StringArg name;
    if (first == UINT32_MAX || !string_arg64(main, first, &name))
        return not_placed(r, "main does not mount its save by a name SeedSwap can read");
    size_t len = strlen(name.text);
    if (!len || len >= sizeof(p->mount)) return not_placed(r, "the save's mount name is too long");
    for (size_t i = 0; i < len; i++)
        if (!((name.text[i] >= 'a' && name.text[i] <= 'z') || (name.text[i] >= 'A' && name.text[i] <= 'Z') ||
              (name.text[i] >= '0' && name.text[i] <= '9') || name.text[i] == '_'))
            return not_placed(r, "the save's mount name has characters SeedSwap does not expect");
    memcpy(p->mount, name.text, len + 1);
    p->cave = (sdk->size[0] + 15) & ~15u;
    return true;
}

bool fixes_abort_log(FixModule *mods, int count, FixRecord *r, unsigned *changed) {
    memset(r, 0, sizeof(*r));
    snprintf(r->id, sizeof(r->id), FIX_ABORT_LOG);
    snprintf(r->title, sizeof(r->title), "Where the game stopped is noted in its save when it closes with an error");
    r->any_game = true;
    AlPlan p;
    NsoImage *sdk = NULL;
    AlCode c;
    if (!al_find(mods, count, &p, &sdk, r)) return false;
    if (!al_build(&p, &c)) return not_placed(r, "the added code does not fit its buffer");
    uint64_t end = (uint64_t)p.cave + 4u * (uint64_t)c.n;
    if (end > sdk->mem[1] || end > sdk->image_size) return not_placed(r, "no room after the sdk's code");
    for (int i = 0; i < c.n; i++) {
        uint32_t w = c.w[i], at = p.cave + 4u * (uint32_t)i;
        int64_t target = -1;
        if ((w & 0x7C000000u) == 0x14000000u) target = branch_target64(w, at);
        if (target >= 0 && !((uint64_t)target >= p.cave && (uint64_t)target < end) && target != p.hook + 4 &&
            target != p.set_auto_abort && target != p.delete_file && target != p.create_file && target != p.open_file &&
            target != p.write_file && target != p.close_file && target != p.commit)
            return not_placed(r, "the added code would branch somewhere unexpected");
    }
    memset(sdk->image + sdk->size[0], 0, p.cave - sdk->size[0]);
    for (int i = 0; i < c.n; i++) wr32(sdk->image + p.cave + 4u * (uint32_t)i, c.w[i]);
    sdk->size[0] = (uint32_t)end;
    char what[120];
    snprintf(what, sizeof(what), "the application abort observer first notes the abort in %s:/" FIX_ABORT_FILE, p.mount);
    change(r, "sdk", p.hook, p.displaced, branch64(p.hook, p.cave, false), what);
    wr32(sdk->image + p.hook, r->changes[0].new_word);
    r->cave_start = p.cave;
    r->cave_size = 4u * (uint32_t)c.n;
    snprintf(r->note, sizeof(r->note), "observer sdk+%#x, nnMain through sdk+%#x, save mount %s", p.hook, p.got, p.mount);
    r->status = FIX_APPLIED;
    for (int i = 0; i < count; i++)
        if (mods[i].nso == sdk) *changed |= 1u << i;
    return true;
}

bool fixes_abort_text(const uint8_t *rec, size_t n, uint64_t *tick, char *out, size_t outn) {
    if (n < AL_RECORD || rd32(rec) != 0x42415353u || rd32(rec + 4) != 1 || !outn) return false;
    uint64_t sdk = rd64(rec + 8), main = rd64(rec + 0x10), main_size = rd32(rec + 0x20), sdk_size = rd32(rec + 0x24);
    uint32_t result = rd32(rec + 0x18), line = rd32(rec + 0x1c), frames = rd32(rec + 0x28);
    *tick = rd64(rec + 0x30);
    size_t k;
    if (result) k = (size_t)snprintf(out, outn, "error %04u-%04u", 2000 + (result & 0x1FF), (result >> 9) & 0x1FFF);
    else k = (size_t)snprintf(out, outn, "an abort with no error code");
    if (line && k < outn) k += (size_t)snprintf(out + k, outn - k, " (line %u)", line);
    for (uint32_t i = 0; i < frames && i < AL_FRAMES; i++) {
        uint64_t a = rd64(rec + 0x38 + 8 * i);
        if (a < main || a >= main + main_size || k >= outn) continue;
        k += (size_t)snprintf(out + k, outn - k, ", in main+%#llx", (unsigned long long)(a - main - 4));
        break;
    }
    int shown = 0;
    for (uint32_t i = 0; i < frames && i < AL_FRAMES && shown < 10 && k < outn; i++) {
        uint64_t a = rd64(rec + 0x38 + 8 * i);
        const char *sep = shown ? " " : "; return addresses: ";
        if (a >= main && a < main + main_size)
            k += (size_t)snprintf(out + k, outn - k, "%smain+%#llx", sep, (unsigned long long)(a - main));
        else if (a >= sdk && a < sdk + sdk_size)
            k += (size_t)snprintf(out + k, outn - k, "%ssdk+%#llx", sep, (unsigned long long)(a - sdk));
        else
            k += (size_t)snprintf(out + k, outn - k, "%s%#llx", sep, (unsigned long long)a);
        shown++;
    }
    return true;
}

#define APP_ID_ARG "ApplicationId"
#define MAX_SAVE_STUBS 8

typedef struct {
    uint32_t at;
    bool link;
} Site;

static int branches_to(const NsoImage *nso, bool wide, long target, Site *out, int max) {
    int n = 0;
    for (uint32_t at = 0; at + 4 <= nso->size[0]; at += 4) {
        uint32_t w = rd32(nso->image + at);
        int64_t t;
        bool link;
        if (wide) {
            if ((w & 0x7C000000u) != 0x14000000u) continue;
            link = is_bl64(w);
            t = branch_target64(w, at);
        } else {
            if (w >> 24 != 0xEB && w >> 24 != 0xEA) continue;
            link = w >> 24 == 0xEB;
            int32_t imm = (int32_t)(w & 0xFFFFFF);
            if (imm & 0x800000) imm -= 1 << 24;
            t = (int64_t)at + 8 + (int64_t)imm * 4;
        }
        if (t != target) continue;
        if (n < max) out[n] = (Site){at, link};
        n++;
    }
    return n;
}

static long return_zero(const NsoImage *nso, bool wide) {
    for (uint32_t at = 0; at + 8 <= nso->size[0]; at += 4) {
        uint32_t a = rd32(nso->image + at), b = rd32(nso->image + at + 4);
        if (wide ? (a == 0x52800000u || a == 0x2A1F03E0u) && b == 0xD65F03C0u : a == 0xE3A00000u && b == 0xE12FFF1Eu)
            return (long)at;
    }
    return -1;
}

static int save_check_stubs(const NsoImage *main, long *out, int max) {
    Mod m;
    if (!mod_open(main, &m)) return -1;
    return stubs_with(&m, FIX_SAVE_EXISTING, true, APP_ID_ARG, out, max);
}

bool fixes_checks_other_saves(const NsoImage *main) {
    long stubs[MAX_SAVE_STUBS];
    int ns = save_check_stubs(main, stubs, MAX_SAVE_STUBS);
    bool wide = !nso_is32(main);
    for (int i = 0; i < ns; i++) {
        Site s;
        if (branches_to(main, wide, stubs[i], &s, 1)) return true;
    }
    return false;
}

static bool calls_zero(NsoImage *main, const long *stubs, int ns, FixRecord *r, const char *call, const char *means) {
    bool wide = !nso_is32(main);
    long zero = -2;
    char what[120];
    for (int i = 0; i < ns; i++) {
        Site s[FIX_MAX_CHANGES];
        int n = branches_to(main, wide, stubs[i], s, FIX_MAX_CHANGES);
        if (r->count + n > FIX_MAX_CHANGES) {
            snprintf(what, sizeof(what), "main calls %s in more places than the fix handles", call);
            return not_placed(r, what);
        }
        for (int k = 0; k < n; k++) {
            uint32_t old = rd32(main->image + s[k].at), now;
            if (s[k].link) {
                now = wide ? 0x52800000u : 0xE3A00000u;
                snprintf(what, sizeof(what), "bl %s -> mov %s, #0 (%s)", call, wide ? "w0" : "r0", means);
                change(r, "main", s[k].at, old, now, what);
                continue;
            }
            if (zero == -2) zero = return_zero(main, wide);
            int64_t off = zero - (int64_t)s[k].at;
            if (zero < 0 || (wide ? off < -(1ll << 27) || off >= 1ll << 27 : off - 8 < -(1ll << 25) || off - 8 >= 1ll << 25)) {
                snprintf(what, sizeof(what), "a tail call to %s has no \"return 0\" in reach to go to", call);
                return not_placed(r, what);
            }
            now = wide ? branch64(s[k].at, (uint32_t)zero, false) : 0xEA000000u | (uint32_t)(((off - 8) >> 2) & 0xFFFFFF);
            snprintf(what, sizeof(what), "b %s -> b to a \"return 0\" in main (%s)", call, means);
            change(r, "main", s[k].at, old, now, what);
        }
    }
    return true;
}

static bool fix_other_saves(NsoImage *main, const uint64_t *owners, int nowners, FixRecord *r) {
    long stubs[MAX_SAVE_STUBS];
    int ns = save_check_stubs(main, stubs, MAX_SAVE_STUBS);
    if (ns < 0) return not_placed(r, "main's symbols cannot be read");
    if (!calls_zero(main, stubs, ns, r, "nn::fs::IsSaveDataExisting", "no save")) return false;
    if (!r->count) return not_placed(r, "main does not call nn::fs::IsSaveDataExisting for another game");
    size_t k = (size_t)snprintf(r->note, sizeof(r->note), "other games' saves it may check: ");
    for (int i = 0; i < nowners && k + 20 < sizeof(r->note); i++)
        k += (size_t)snprintf(r->note + k, sizeof(r->note) - k, "%s%016llx", i ? ", " : "", (unsigned long long)owners[i]);
    return true;
}

static int play_stats_stubs(const NsoImage *main, long *out, int max) {
    Mod m;
    if (!mod_open(main, &m)) return -1;
    return stubs_of(&m, FIX_PLAY_STATS, true, out, max);
}

bool fixes_asks_play_statistics(const NsoImage *main) {
    long stubs[4];
    int ns = play_stats_stubs(main, stubs, 4);
    Site s;
    for (int i = 0; i < ns; i++)
        if (branches_to(main, !nso_is32(main), stubs[i], &s, 1)) return true;
    return false;
}

static bool play_statistics(NsoImage *main, FixRecord *r) {
    long stubs[4];
    int ns = play_stats_stubs(main, stubs, 4);
    if (ns < 0) return not_placed(r, "main's symbols cannot be read");
    if (!calls_zero(main, stubs, ns, r, "nn::pdm::QueryApplicationPlayStatistics", "none played")) return false;
    if (!r->count) return not_placed(r, "main does not ask for play statistics");
    return true;
}

static long temp_stub(const NsoImage *main) {
    Mod m;
    long stub;
    if (nso_is32(main) || !mod_open(main, &m)) return -1;
    return stubs_of(&m, FIX_TEMP_MOUNT, false, &stub, 1) == 1 ? stub : -1;
}

bool fixes_mounts_temp_storage(const NsoImage *main) {
    long stub = temp_stub(main);
    Site s;
    return stub >= 0 && branches_to(main, true, stub, &s, 1) > 0;
}

static uint64_t x0_before(const NsoImage *nso, uint32_t at) {
    for (uint32_t k = 1; k <= 16 && k * 4 <= at; k++) {
        uint32_t add = rd32(nso->image + at - 4 * k);
        if ((add & 0xFFC003FFu) != 0x91000000u) continue;
        for (uint32_t j = k + 1; j <= k + 8 && j * 4 <= at; j++) {
            uint32_t w = rd32(nso->image + at - 4 * j);
            if ((w & 0x9F00001Fu) != 0x90000000u) continue;
            int64_t page = (int64_t)((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3));
            if (page & (1 << 20)) page -= 1 << 21;
            return (uint64_t)((int64_t)((at - 4 * j) & ~0xFFFu) + page * 4096) + ((add >> 10) & 0xFFF);
        }
        return 0;
    }
    return 0;
}

static bool temp_storage(NsoImage *main, FixRecord *r) {
    if (nso_is32(main)) return not_placed(r, "this fix is for the 64-bit game");
    long stub = temp_stub(main);
    if (stub < 0) return not_placed(r, "main does not import nn::fs::MountTemporaryStorage");
    Site s[2];
    int n = branches_to(main, true, stub, s, 2);
    if (n != 1 || !s[0].link)
        return not_placed(r, n ? "main mounts temporary storage in more than one way" : "main does not mount temporary storage");
    uint64_t name = x0_before(main, s[0].at);
    if (!name || name < main->mem[1] || name + 5 > main->mem[2] || memcmp(main->image + name, "savt", 5))
        return not_placed(r, "the storage main mounts is not named \"savt\"");
    uint32_t word = (uint32_t)(name + 3) & ~3u, old = rd32(main->image + word), now = old;
    now &= ~(0xFFu << 8 * ((name + 3) & 3));
    now |= (uint32_t)'e' << 8 * ((name + 3) & 3);
    change(r, "main", s[0].at, rd32(main->image + s[0].at), 0x52800000u, "bl nn::fs::MountTemporaryStorage -> mov w0, #0");
    change(r, "main", word, old, now, "\"savt\" -> \"save\": TemporaryGame.sav in its account save");
    return true;
}

#define MD2_BUILD "c6b32f4d3d4243ff190b082b4f6aea18"

static bool md2(NsoImage *main, const char *build, FixRecord *r) {
    if (nso_is32(main)) return not_placed(r, "this fix is for the 64-bit game");
    if (strcmp(build, MD2_BUILD))
        return not_placed(r, "made for main build c6b32f4d (version 1.1.3.0); this build's code was not checked");
    const uint32_t cache = 0x694c, cache_to = 0x686c, login = 0x52c5a58, login_to = 0x52c5b8c;
    if (login + 4 > main->size[0]) return not_placed(r, "main is shorter than this build's");
    uint32_t w = rd32(main->image + cache);
    int64_t imm = (w >> 5) & 0x7FFFF;
    if (imm & 0x40000) imm -= 1 << 19;
    if ((w & 0x7F00001Fu) != 0x34000013u || (int64_t)cache + imm * 4 != cache_to)
        return not_placed(r, "main+0x694c is not the cbz w19 the fix expects");
    change(r, "main", cache, w, branch64(cache, cache_to, false),
           "cbz w19 -> b: the engine's path for no cache storage (CacheDataSizeKB == 0)");
    change(r, "main", login, rd32(main->image + login), branch64(login, login_to, false),
           "b: the engine's offline login (UNoInternetPrimaryLoginFlow)");
    return true;
}

typedef struct {
    const char *id, *title;
    uint64_t program;
    const char *builds[3][2];
} FixDef;

#define OE_INITIALIZE "_ZN2nn2oe10InitializeEv"
#define OE_FINISH_LOGO "_ZN2nn2oe17FinishStartupLogoEv"
#define AM_GET_APP_FUNCS "_ZN2nn2am23GetApplicationFunctionsEv"

static bool hf_imports_any(FixModule *mods, int count, const char *name, bool prefix);

typedef struct {
    uint32_t patch_at;
    uint32_t pac;
    uint32_t aut;
    uint32_t ret;
} EntryInfo;

#define HOST_CHECK_WORDS 17

static int host_check_words(uint32_t *w, uint64_t game) {
    static const uint32_t pre[] = {0xA9BF07E0u, 0xA9BF0FE2u, 0x52800241u, 0xD2900022u, 0xF2BFFFE2u,
                                   0xAA1F03E3u, 0xD4000521u, 0xAA0103E9u, 0xA8C10FE2u, 0xA8C107E0u};
    int n = 0;
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++) w[n++] = pre[i];
    for (uint32_t k = 0; k < 4; k++)
        w[n++] = (k ? 0xF280000Au : 0xD280000Au) | k << 21 | (uint32_t)(game >> (16 * k) & 0xFFFF) << 5;
    w[n++] = 0xCA0A0129u;
    w[n++] = 0x9274AD29u;
    w[n++] = 0xB4000009u;
    return n;
}

static EntryInfo inspect_entry64(const NsoImage *sdk, uint32_t fn) {
    uint32_t w = rd32(sdk->image + fn);
    EntryInfo e = {fn, 0, 0, 0xD65F03C0u};
    if (w == 0xD503233Fu) {
        e.patch_at = fn + 4u;
        e.pac = 0xD503233Fu;
        e.aut = 0xD50323BFu;
        e.ret = 0xD65F0BFFu;
    } else if (w == 0xD503237Fu) {
        e.patch_at = fn + 4u;
        e.pac = 0xD503237Fu;
        e.aut = 0xD50323FFu;
        e.ret = 0xD65F0FFFu;
    } else if (w == 0xD503245Fu || w == 0xD50324DFu) {
        e.patch_at = fn + 4u;
    }
    return e;
}

static bool branch64_ok(int64_t from, int64_t to) {
    int64_t d = to - from;
    return !(d & 3) && d >= -(1ll << 27) && d < (1ll << 27);
}

static bool relocate_first64(uint32_t w, uint32_t from, uint32_t to, uint32_t *out) {
    if ((w & 0xFFFFFF3Fu) == 0xD503241Fu || w == 0xD503233Fu || w == 0xD503237Fu) return false;
    if ((w & 0xFC000000u) == 0x94000000u) return false;
    if ((w & 0xFC000000u) == 0x14000000u) {
        int64_t off = w & 0x3FFFFFF;
        if (off & 0x2000000) off -= 1 << 26;
        int64_t target = (int64_t)from + off * 4;
        if (target == (int64_t)from || target < 0 || !branch64_ok(to, target)) return false;
        *out = branch64(to, (uint32_t)target, false);
        return true;
    }
    if ((w & 0x9F000000u) == 0x90000000u) {
        int64_t pages = (int64_t)(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3));
        if (pages & (1 << 20)) pages -= 1 << 21;
        int64_t target = (int64_t)(from & ~0xFFFu) + pages * 4096;
        int64_t delta = (target >> 12) - (int64_t)(to >> 12);
        if (delta < -(1 << 20) || delta >= (1 << 20)) return false;
        uint32_t p = (uint32_t)delta & 0x1FFFFF;
        *out = (w & 0x9F00001Fu) | (p & 3) << 29 | (p >> 2) << 5;
        return true;
    }
    if ((w & 0x9F000000u) == 0x10000000u || (w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u ||
        (w & 0x7E000000u) == 0x36000000u || (w & 0x3B000000u) == 0x18000000u)
        return false;
    *out = w;
    return true;
}

static bool fix_auto_startup_logo(NsoImage *sdk, uint64_t program_id, FixRecord *r) {
    if (nso_is32(sdk)) return not_placed(r, "this fix is for 64-bit games");
    if (sdk->mem[0] != 0) return not_placed(r, "the sdk's code does not start at offset 0");
    long long init_off = fixes_defined(sdk, OE_INITIALIZE);
    long long finish_off = fixes_defined(sdk, OE_FINISH_LOGO);
    long long get_af_off = fixes_defined(sdk, AM_GET_APP_FUNCS);
    if (init_off <= 0 || finish_off <= 0)
        return not_placed(r, "the sdk does not export nn::oe::Initialize and nn::oe::FinishStartupLogo");
    if ((init_off & 3) || (uint64_t)init_off + 8 > sdk->size[0] || (finish_off & 3) ||
        (uint64_t)finish_off + 4 > sdk->size[0] || init_off == finish_off)
        return not_placed(r, "the sdk's nn::oe symbols are outside its code");
    bool has_get_af = get_af_off > 0 && !(get_af_off & 3) && (uint64_t)get_af_off + 4 <= sdk->size[0] &&
                      get_af_off != init_off;
    uint32_t init_at = (uint32_t)init_off, finish_at = (uint32_t)finish_off;
    uint32_t get_af_at = has_get_af ? (uint32_t)get_af_off : 0;
    EntryInfo ei = inspect_entry64(sdk, init_at);
    if ((uint64_t)ei.patch_at + 8 > sdk->size[0])
        return not_placed(r, "the sdk's nn::oe::Initialize is too close to the end of its code");
    uint32_t displaced = rd32(sdk->image + ei.patch_at);
    uint32_t cave = (sdk->size[0] + 15u) & ~15u;
    uint32_t body = 3u + HOST_CHECK_WORDS + (has_get_af ? 2u : 0u) + 3u;
    uint32_t nw = body + (ei.pac ? 1u : 0u) + 2u;
    if (cave < sdk->size[0] || (uint64_t)cave + 4u * nw > sdk->mem[1] || (uint64_t)cave + 4u * nw > sdk->image_size)
        return not_placed(r, "the sdk has too few free bytes after its code for the fix");
    uint32_t orig_at = cave + 4u * body;
    uint32_t reloc_at = orig_at + (ei.pac ? 4u : 0u);
    uint32_t get_af_call_at = cave + 4u * (3u + HOST_CHECK_WORDS);
    uint32_t finish_call_at = get_af_call_at + (has_get_af ? 8u : 0u);
    uint32_t reloc = 0;
    if (!relocate_first64(displaced, ei.patch_at, reloc_at, &reloc))
        return not_placed(r, "nn::oe::Initialize starts with an instruction the fix cannot move");
    if (!branch64_ok(ei.patch_at, cave) || !branch64_ok(cave + 8u, orig_at) ||
        (has_get_af && !branch64_ok(get_af_call_at, get_af_at)) || !branch64_ok(finish_call_at, finish_at) ||
        !branch64_ok(reloc_at + 4u, ei.patch_at + 4u))
        return not_placed(r, "the sdk code cave is out of branch range");
    uint32_t words[3 + HOST_CHECK_WORDS + 2 + 3 + 1 + 2];
    int n = 0;
    words[n++] = 0xA9BF7BFDu;
    words[n++] = 0x910003FDu;
    words[n++] = branch64(cave + 8u, orig_at, true);
    n += host_check_words(words + n, program_id);
    int check = n - 1;
    if (has_get_af) {
        words[n++] = branch64(get_af_call_at, get_af_at, true);
        words[n++] = 0xB4000040u;
    }
    words[n++] = branch64(finish_call_at, finish_at, true);
    words[check] |= (uint32_t)(n - check) << 5;
    words[n++] = 0xA8C17BFDu;
    words[n++] = ei.ret;
    if (ei.pac) words[n++] = ei.pac;
    words[n++] = reloc;
    words[n++] = branch64(reloc_at + 4u, ei.patch_at + 4u, false);
    memset(sdk->image + sdk->size[0], 0, cave - sdk->size[0]);
    for (int i = 0; i < n; i++) wr32(sdk->image + cave + 4u * (uint32_t)i, words[i]);
    sdk->size[0] = cave + 4u * (uint32_t)n;
    r->cave_start = cave;
    r->cave_size = 4u * (uint32_t)n;
    change(r, "sdk", ei.patch_at, displaced, branch64(ei.patch_at, cave, false),
           "nn::oe::Initialize -> wrapper calling nn::oe::FinishStartupLogo, only in a host");
    snprintf(r->note, sizeof(r->note),
             "sdk cave at %#x (%u bytes): calls FinishStartupLogo (%#x) after Initialize (%#x), only in a host", cave,
             r->cave_size, finish_at, init_at);
    return true;
}

#define FS_MOUNT_ROM_IDX "_ZN2nn2fs8MountRomEPKciPvm"
#define FS_MOUNT_ROM_SELF "_ZN2nn2fs8MountRomEPKcPvm"
#define FS_QUERY_ROM_IDX "_ZN2nn2fs22QueryMountRomCacheSizeEPmi"
#define FS_QUERY_ROM_SELF "_ZN2nn2fs22QueryMountRomCacheSizeEPm"

static bool fix_s2e_program0_romfs(NsoImage *sdk, FixRecord *r) {
    if (nso_is32(sdk)) return not_placed(r, "this fix is for 64-bit games");
    if (sdk->mem[0] != 0) return not_placed(r, "the sdk's code does not start at offset 0");
    long long mount_idx_off = fixes_defined(sdk, FS_MOUNT_ROM_IDX);
    long long mount_self_off = fixes_defined(sdk, FS_MOUNT_ROM_SELF);
    long long query_idx_off = fixes_defined(sdk, FS_QUERY_ROM_IDX);
    long long query_self_off = fixes_defined(sdk, FS_QUERY_ROM_SELF);
    bool have_mount = mount_idx_off > 0 && mount_self_off > 0 && !(mount_idx_off & 3) && !(mount_self_off & 3) &&
                      (uint64_t)mount_idx_off + 8 <= sdk->size[0] && (uint64_t)mount_self_off + 4 <= sdk->size[0] &&
                      mount_idx_off != mount_self_off;
    bool have_query = query_idx_off > 0 && query_self_off > 0 && !(query_idx_off & 3) && !(query_self_off & 3) &&
                      (uint64_t)query_idx_off + 8 <= sdk->size[0] && (uint64_t)query_self_off + 4 <= sdk->size[0] &&
                      query_idx_off != query_self_off;
    EntryInfo m_ei = {0}, q_ei = {0};
    if (have_mount) {
        m_ei = inspect_entry64(sdk, (uint32_t)mount_idx_off);
        if ((uint64_t)m_ei.patch_at + 8 > sdk->size[0]) have_mount = false;
    }
    if (have_query) {
        q_ei = inspect_entry64(sdk, (uint32_t)query_idx_off);
        if ((uint64_t)q_ei.patch_at + 8 > sdk->size[0]) have_query = false;
    }
    if (have_mount && have_query && (mount_idx_off == query_idx_off || m_ei.patch_at == q_ei.patch_at))
        return not_placed(r, "the sdk's nn::fs RomFS symbols alias each other");
    if (!have_mount && !have_query)
        return not_placed(r, "the sdk does not export usable nn::fs programIndex RomFS symbols");
    uint32_t nw = (have_mount ? (m_ei.aut ? 8u : 7u) : 0u) + (have_query ? (q_ei.aut ? 6u : 5u) : 0u);
    uint32_t cave = (sdk->size[0] + 15u) & ~15u;
    if (cave < sdk->size[0] || (uint64_t)cave + 4u * nw > sdk->mem[1] || (uint64_t)cave + 4u * nw > sdk->image_size)
        return not_placed(r, "the sdk has too few free bytes after its code for the fix");

    uint32_t words[14];
    int n = 0;
    uint32_t mount_self_at = 0, m_cave = 0, m_disp = 0;
    uint32_t query_self_at = 0, q_cave = 0, q_disp = 0;

    if (have_mount) {
        mount_self_at = (uint32_t)mount_self_off;
        m_cave = cave + 4u * (uint32_t)n;
        m_disp = rd32(sdk->image + m_ei.patch_at);
        uint32_t m_br_at = m_cave + (m_ei.aut ? 0x14u : 0x10u);
        uint32_t m_reloc_at = m_br_at + 4u;
        uint32_t m_reloc = 0;
        if (!relocate_first64(m_disp, m_ei.patch_at, m_reloc_at, &m_reloc))
            return not_placed(r, "nn::fs::MountRom(programIndex) starts with an instruction the fix cannot move");
        if (!branch64_ok(m_ei.patch_at, m_cave) || !branch64_ok(m_br_at, mount_self_at) ||
            !branch64_ok(m_reloc_at + 4u, m_ei.patch_at + 4u))
            return not_placed(r, "the sdk code cave is out of branch range for MountRom");
        words[n++] = 0x7100043Fu;
        words[n++] = m_ei.aut ? 0x540000A8u : 0x54000088u;
        words[n++] = 0xAA0203E1u;
        words[n++] = 0xAA0303E2u;
        if (m_ei.aut) words[n++] = m_ei.aut;
        words[n++] = branch64(m_br_at, mount_self_at, false);
        words[n++] = m_reloc;
        words[n++] = branch64(m_reloc_at + 4u, m_ei.patch_at + 4u, false);
    }
    if (have_query) {
        query_self_at = (uint32_t)query_self_off;
        q_cave = cave + 4u * (uint32_t)n;
        q_disp = rd32(sdk->image + q_ei.patch_at);
        uint32_t q_br_at = q_cave + (q_ei.aut ? 0x0cu : 0x08u);
        uint32_t q_reloc_at = q_br_at + 4u;
        uint32_t q_reloc = 0;
        if (!relocate_first64(q_disp, q_ei.patch_at, q_reloc_at, &q_reloc))
            return not_placed(r, "nn::fs::QueryMountRomCacheSize(programIndex) starts with an instruction the fix cannot move");
        if (!branch64_ok(q_ei.patch_at, q_cave) || !branch64_ok(q_br_at, query_self_at) ||
            !branch64_ok(q_reloc_at + 4u, q_ei.patch_at + 4u))
            return not_placed(r, "the sdk code cave is out of branch range for QueryMountRomCacheSize");
        words[n++] = 0x7100043Fu;
        words[n++] = q_ei.aut ? 0x54000068u : 0x54000048u;
        if (q_ei.aut) words[n++] = q_ei.aut;
        words[n++] = branch64(q_br_at, query_self_at, false);
        words[n++] = q_reloc;
        words[n++] = branch64(q_reloc_at + 4u, q_ei.patch_at + 4u, false);
    }

    memset(sdk->image + sdk->size[0], 0, cave - sdk->size[0]);
    for (int i = 0; i < n; i++) wr32(sdk->image + cave + 4u * (uint32_t)i, words[i]);
    sdk->size[0] = cave + 4u * (uint32_t)n;
    r->cave_start = cave;
    r->cave_size = 4u * (uint32_t)n;
    if (have_mount)
        change(r, "sdk", m_ei.patch_at, m_disp, branch64(m_ei.patch_at, m_cave, false),
               "nn::fs::MountRom(name, 0|1, cache, size) -> MountRom(name, cache, size)");
    if (have_query)
        change(r, "sdk", q_ei.patch_at, q_disp, branch64(q_ei.patch_at, q_cave, false),
               "nn::fs::QueryMountRomCacheSize(out, 0|1) -> QueryMountRomCacheSize(out)");
    snprintf(r->note, sizeof(r->note), "sdk cave at %#x (%u bytes): redirects program 0/1 RomFS to merged RomFS", cave,
             r->cave_size);
    return true;
}

#define FS_GET_ENTRY_TYPE "_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc"

static bool resolve_adrp_add_contains(const NsoImage *nso, uint32_t from, uint32_t to, const char *needle) {
    size_t nlen = strlen(needle);
    for (uint32_t a = from; a + 4 <= to && a + 4 <= nso->size[0]; a += 4) {
        uint32_t w0 = rd32(nso->image + a);
        if ((w0 & 0x9F000000u) != 0x90000000u) continue;
        uint32_t reg = w0 & 0x1Fu;
        int64_t pages = (int64_t)((((w0 >> 5) & 0x7FFFFu) << 2) | ((w0 >> 29) & 3u));
        if (pages & (1 << 20)) pages -= 1 << 21;
        int64_t page = (int64_t)(a & ~0xFFFu) + pages * 4096;
        for (uint32_t b = a + 4; b + 4 <= to && b <= a + 16 && b + 4 <= nso->size[0]; b += 4) {
            uint32_t w1 = rd32(nso->image + b);
            if ((w1 & 0xFFC00000u) == 0x91000000u && ((w1 >> 5) & 0x1Fu) == reg) {
                int64_t addr = page + ((w1 >> 10) & 0xFFFu);
                if (addr >= 0 && (uint64_t)addr < nso->image_size) {
                    size_t avail = (size_t)(nso->image_size - (uint64_t)addr);
                    if (avail > 128) avail = 128;
                    const char *s = (const char *)(nso->image + addr);
                    const char *z = memchr(s, 0, avail);
                    size_t slen = z ? (size_t)(z - s) : 0;
                    for (size_t k = 0; slen >= nlen && k + nlen <= slen; k++)
                        if (memcmp(s + k, needle, nlen) == 0) return true;
                }
            }
            if ((w1 & 0x1Fu) == reg) break;
        }
    }
    return false;
}

static bool find_s2e_merged_conorig(const NsoImage *main, uint32_t *br_at, uint32_t *target_at, bool *is_bne) {
    if (!main || nso_is32(main)) return false;
    Mod m;
    if (!mod_open(main, &m)) return false;
    long ge_stub = -1, mr_stub = -1;
    if (stubs_of(&m, FS_GET_ENTRY_TYPE, false, &ge_stub, 1) != 1) return false;
    if (stubs_of(&m, FS_MOUNT_ROM_IDX, false, &mr_stub, 1) != 1) return false;
    int matches = 0;
    uint32_t found_br = 0, found_target = 0;
    bool found_bne = false;
    for (uint32_t at = 0; at + 4 <= main->size[0]; at += 4) {
        uint32_t cw = rd32(main->image + at);
        if (!is_bl64(cw) || branch_target64(cw, at) != ge_stub) continue;
        uint32_t back = at >= 32 ? at - 32 : 0;
        if (!resolve_adrp_add_contains(main, back, at, ":/")) continue;
        uint32_t cmp_at = 0;
        for (uint32_t p = at + 4; p + 4 <= main->size[0] && p <= at + 24; p += 4) {
            uint32_t w = rd32(main->image + p);
            if ((w & 0xFFFFFC1Fu) == 0x7108081Fu) {
                cmp_at = p;
                break;
            }
        }
        if (!cmp_at) continue;
        uint32_t br = 0, target = 0;
        bool bne = false;
        for (uint32_t p = cmp_at + 4; p + 4 <= main->size[0] && p <= cmp_at + 12; p += 4) {
            uint32_t w = rd32(main->image + p);
            uint32_t cond = w & 0x1Fu;
            if ((w & 0xFF000010u) == 0x54000000u && (cond == 0 || cond == 1)) {
                int32_t imm = (int32_t)((w >> 5) & 0x7FFFFu);
                if (imm & 0x40000) imm -= 1 << 19;
                int64_t dst = (int64_t)p + (int64_t)imm * 4;
                if (dst > (int64_t)p && dst <= (int64_t)p + 0x1000 && (uint64_t)dst + 4 <= main->size[0]) {
                    br = p;
                    target = (uint32_t)dst;
                    bne = (cond == 1);
                }
                break;
            }
        }
        if (!br) continue;
        uint32_t mr_call[4];
        uint32_t scan_lo = bne ? br + 4 : target;
        uint32_t scan_hi = bne ? target : (target + 0x100 <= main->size[0] ? target + 0x100 : main->size[0]);
        if (scan_hi <= scan_lo || calls64(main, mr_stub, scan_lo, scan_hi, mr_call, 4) < 1) continue;
        found_br = br;
        found_target = target;
        found_bne = bne;
        matches++;
    }
    if (matches != 1) return false;
    if (br_at) *br_at = found_br;
    if (target_at) *target_at = found_target;
    if (is_bne) *is_bne = found_bne;
    return true;
}

static bool fix_s2e_merged_conorig(NsoImage *main, FixRecord *r) {
    uint32_t br_at = 0, target_at = 0;
    bool is_bne = false;
    if (!find_s2e_merged_conorig(main, &br_at, &target_at, &is_bne))
        return not_placed(r, "the merged-RomFS conorig probe was not found");
    if (!is_bne && !branch64_ok(br_at, target_at)) return not_placed(r, "the conorig branch target is out of range");
    uint32_t old_w = rd32(main->image + br_at);
    uint32_t new_w = is_bne ? 0xD503201Fu : branch64(br_at, target_at, false);
    change(r, "main", br_at, old_w, new_w, "force conorig + Upgrade Pack mount on merged RomFS");
    if (is_bne)
        snprintf(r->note, sizeof(r->note), "main+%#x: b.ne %#x -> nop (unlocks conorig and aocup Upgrade Pack)",
                 br_at, target_at);
    else
        snprintf(r->note, sizeof(r->note), "main+%#x: b.eq %#x -> b %#x (unlocks conorig and aocup Upgrade Pack)",
                 br_at, target_at, target_at);
    return true;
}

static const FixDef FIXES[] = {
    {"other-game-saves", "Checks for other games' saves (a demo's) answer \"no save\"", 0,
     {{"060f827bd2b38703e9ea11e3210d89bc", "Pikmin 4 1.1.1: main+0x21311f8, runs on a console with it (issue 17)"},
      {"d467f5ad367bbee88c51f8c468143cf2", "Pikmin 3 Deluxe 1.1.3 and 1.2.0: main+0x5490 and main+0xe5f4a0"}}},
    {"play-statistics", "Play statistics asked of other games (a Switch 2 Edition's Switch 1 game) answer \"none\"", 0,
     {{NULL, NULL}}},
    {"device-save", "The device save (shared by all users) goes in the account save", 0, {{NULL, NULL}}},
    {"auto-startup-logo", "The startup logo closes once the game has started, only in a host", 0, {{NULL, NULL}}},
    {"s2e-program0-romfs", "Switch 2 Edition: game data asked for by program number comes from the game's own", 0,
     {{NULL, NULL}}},
    {"s2e-merged-conorig", "Switch 2 Edition: the Switch 1 game's data and the upgrade pack open from the game's own", 0,
     {{"c526c5c1951e3b4f4f773b4a007ca2bf", "Tears of the Kingdom Switch 2 Edition 1.3.0: main+0xbce484"},
      {"36512572b7d36898767be4665557c2ad", "Breath of the Wild Switch 2 Edition 1.7.0: main+0x5ff4"}}},
    {"md2-cache-storage", "Minecraft Dungeons II: no cache storage, offline login", 0x0100a7c01b792000ull,
     {{MD2_BUILD, "1.1.3.0: runs on a console with these two changes (issue 17)"}}},
    {"mk8dx-device-save", "Mario Kart 8 Deluxe: device save redirected to the account save", 0x0100152000022000ull,
     {{"b5c39b5b7c62a88ec25fa897858c874e", "v0 (32-bit): runs on the console with this fix (2026-11-20)"},
      {"158c0c7399aabd7bf83795c2ef3484c7", "v1507328 (64-bit): runs on the console with this fix, Grand Prix included "
                                           "(2026-11-21)"}}},
    {"smo-heap-pretouch", "Super Mario Odyssey: heap sized from free memory and written once before the allocator starts",
     0x0100000000010000ull, {{"3ca12dfaaf9c82da064d1698df79cda1", "v0 (1.0.0): runs on the console with this fix (2026-11-21)"}}},
    {"oot-temporary-storage", "Ocarina of Time: no temporary storage, its file kept in the save", 0x0400486024dec000ull,
     {{"e0f3ccfaf50065ae4ea01eb5aeb13b1a", "v131072: starts on a console with these two changes (nx2-flow issue 52)"}}},
};

int fixes_apply(uint64_t program_id, const uint64_t *other_saves, int nother, bool auto_logo, bool keep_romfs_probe,
                FixModule *modules, int count, FixRecord *out, int max, unsigned *changed) {
    *changed = 0;
    NsoImage *main = NULL, *sdk = NULL;
    int main_i = -1, sdk_i = -1;
    for (int i = 0; i < count; i++) {
        if (!strcmp(modules[i].name, "main")) {
            main = modules[i].nso;
            main_i = i;
        }
        if (!strcmp(modules[i].name, "sdk")) {
            sdk = modules[i].nso;
            sdk_i = i;
        }
    }
    int n = 0;
    for (size_t k = 0; k < sizeof(FIXES) / sizeof(FIXES[0]) && n < max; k++) {
        const FixDef *d = &FIXES[k];
        bool any = !d->program;
        bool is_auto_logo = !strcmp(d->id, "auto-startup-logo");
        bool is_s2e_romfs = !strcmp(d->id, "s2e-program0-romfs");
        bool is_s2e_conorig = !strcmp(d->id, "s2e-merged-conorig");
        bool targets_sdk = is_auto_logo || is_s2e_romfs;
        bool wanted = false;
        if (!any) {
            wanted = d->program == program_id;
        } else if (!strcmp(d->id, "other-game-saves")) {
            wanted = main && nother > 0 && fixes_checks_other_saves(main);
        } else if (!strcmp(d->id, "play-statistics")) {
            wanted = main && fixes_asks_play_statistics(main);
        } else if (!strcmp(d->id, "device-save")) {
            wanted = main && program_id != MK8DX && fixes_imports(main, DEVICE);
        } else if (is_auto_logo) {
            wanted = auto_logo && sdk && !nso_is32(sdk) && fixes_defined(sdk, OE_INITIALIZE) > 0 &&
                     fixes_defined(sdk, OE_FINISH_LOGO) > 0 &&
                     hf_imports_any(modules, count, OE_INITIALIZE, false) &&
                     !hf_imports_any(modules, count, OE_FINISH_LOGO, false);
        } else if (is_s2e_romfs) {
            if ((program_id >> 56) == 0x04 && (program_id & 0xfff) != 0 && sdk && !nso_is32(sdk)) {
                bool has_mount =
                    fixes_defined(sdk, FS_MOUNT_ROM_IDX) > 0 && fixes_defined(sdk, FS_MOUNT_ROM_SELF) > 0;
                bool has_query =
                    fixes_defined(sdk, FS_QUERY_ROM_IDX) > 0 && fixes_defined(sdk, FS_QUERY_ROM_SELF) > 0;
                wanted = has_mount || has_query;
            }
        } else if (is_s2e_conorig) {
            wanted = !keep_romfs_probe && (program_id >> 56) == 0x04 && main && !nso_is32(main) &&
                     find_s2e_merged_conorig(main, NULL, NULL, NULL);
        }
        if (!wanted) continue;
        FixRecord *r = &out[n++];
        memset(r, 0, sizeof(*r));
        snprintf(r->id, sizeof(r->id), "%s", d->id);
        snprintf(r->title, sizeof(r->title), "%s", d->title);
        r->any_game = any;
        NsoImage *target = targets_sdk ? sdk : main;
        int target_i = targets_sdk ? sdk_i : main_i;
        if (!target) {
            not_placed(r, targets_sdk ? "the game has no sdk module" : "the game has no main module");
            continue;
        }
        hex((main ? main : target)->build_id, 16, r->build);
        for (int b = 0; b < 3 && d->builds[b][0]; b++)
            if (!strcmp(d->builds[b][0], r->build)) snprintf(r->build_note, sizeof(r->build_note), "%s", d->builds[b][1]);
        uint8_t *saved = malloc((size_t)target->image_size);
        uint32_t saved_text = target->size[0];
        if (!saved) {
            not_placed(r, "not enough memory");
            continue;
        }
        memcpy(saved, target->image, (size_t)target->image_size);
        bool ok;
        if (!strcmp(d->id, "other-game-saves")) ok = fix_other_saves(main, other_saves, nother, r);
        else if (!strcmp(d->id, "play-statistics")) ok = play_statistics(main, r);
        else if (is_auto_logo) ok = fix_auto_startup_logo(sdk, program_id, r);
        else if (is_s2e_romfs) ok = fix_s2e_program0_romfs(sdk, r);
        else if (is_s2e_conorig) ok = fix_s2e_merged_conorig(main, r);
        else if (!strcmp(d->id, "md2-cache-storage")) ok = md2(main, r->build, r);
        else if (!strcmp(d->id, "mk8dx-device-save"))
            ok = nso_is32(main) ? device_32(main, r, "CommonSave", "UserSave") : device_64(main, r, "CommonSave", "UserSave");
        else if (!strcmp(d->id, "device-save"))
            ok = nso_is32(main) ? device_32(main, r, NULL, NULL) : device_64(main, r, NULL, NULL);
        else if (!strcmp(d->id, "oot-temporary-storage")) ok = temp_storage(main, r);
        else ok = sdk ? smo_apply(modules, count, main, sdk, r) : not_placed(r, "the game has no sdk module");
        if (ok) {
            for (int c = 0; c < r->count; c++) wr32(target->image + r->changes[c].addr, r->changes[c].new_word);
            r->status = FIX_APPLIED;
            *changed |= 1u << target_i;
        } else {
            memcpy(target->image, saved, (size_t)target->image_size);
            target->size[0] = saved_text;
        }
        free(saved);
    }
    return n;
}

#define LANG_COUNT 18
#define LANG_DESIRED "_ZN2nn2oe18GetDesiredLanguageEv"
#define LANG_CONSOLE "_ZN2nn8settings15GetLanguageCodeEPNS0_12LanguageCodeE"

static const char *const LANG_CODE[LANG_COUNT] = {
    "en-US", "en-GB", "ja", "fr", "de", "es-419", "es", "it", "nl", "fr-CA", "pt", "ru", "ko", "zh-Hant", "zh-Hans",
    "pt-BR", "pl", "th",
};
static const struct { const char *code; int lang; } LANG_CONSOLE_CODES[] = {
    {"ja", 2}, {"en-US", 0}, {"fr", 3}, {"de", 4}, {"it", 7}, {"es", 6}, {"zh-CN", 14}, {"ko", 12}, {"nl", 8},
    {"pt", 10}, {"ru", 11}, {"zh-TW", 13}, {"en-GB", 1}, {"fr-CA", 9}, {"es-419", 5}, {"zh-Hans", 14},
    {"zh-Hant", 13}, {"pt-BR", 15}, {"pl", 16}, {"th", 17},
};

static uint64_t lang_word(const char *code) {
    uint64_t v = 0;
    for (int i = 0; i < 8 && code[i]; i++) v |= (uint64_t)(uint8_t)code[i] << (8 * i);
    return v;
}

static int lang_partner(int l) {
    static const int8_t P[LANG_COUNT] = {1, 0, -1, 9, -1, 6, 5, -1, -1, 3, 15, -1, -1, 14, 13, 10, -1, -1};
    return l >= 0 && l < LANG_COUNT ? P[l] : -1;
}

int fixes_language_pick(int console, uint32_t languages) {
    if (console >= 0 && console < LANG_COUNT && (languages >> console & 1)) return console;
    int p = lang_partner(console);
    if (p >= 0 && (languages >> p & 1)) return p;
    if (languages & 1) return 0;
    if (languages & 2) return 1;
    for (int i = 0; i < LANG_COUNT; i++)
        if (languages >> i & 1) return i;
    return -1;
}

uint64_t fixes_language_answer(const char *console_code, uint32_t languages) {
    int lang = -1;
    for (size_t i = 0; i < sizeof(LANG_CONSOLE_CODES) / sizeof(LANG_CONSOLE_CODES[0]); i++)
        if (!strcmp(LANG_CONSOLE_CODES[i].code, console_code)) lang = LANG_CONSOLE_CODES[i].lang;
    int pick = fixes_language_pick(lang < 0 ? 0 : lang, languages);
    if (pick < 0) return 0;
    return lang >= 0 && pick == lang ? lang_word(console_code) : lang_word(LANG_CODE[pick]);
}

bool fixes_language(FixModule *mods, int count, uint32_t languages, FixRecord *r, unsigned *changed) {
    memset(r, 0, sizeof(*r));
    snprintf(r->id, sizeof(r->id), FIX_LANGUAGE);
    snprintf(r->title, sizeof(r->title), "The game follows the console's language, not the host's");
    NsoImage *main = NULL, *sdk = NULL;
    int sdk_i = -1;
    bool elsewhere = false;
    for (int i = 0; i < count; i++) {
        if (!strcmp(mods[i].name, "main")) main = mods[i].nso;
        if (!strcmp(mods[i].name, "sdk")) {
            sdk = mods[i].nso;
            sdk_i = i;
        } else if (fixes_defined(mods[i].nso, LANG_DESIRED) > 0) elsewhere = true;
    }
    if (main)
        for (int i = 0; i < 16; i++) snprintf(r->build + 2 * i, 3, "%02x", main->build_id[i]);
    if (!(languages & ((1u << LANG_COUNT) - 1))) return not_placed(r, "the game's control data lists no languages");
    if (!main || !sdk) return not_placed(r, "the game has no main or sdk module");
    if (nso_is32(main)) return not_placed(r, "32-bit games aren't handled yet");
    long long hook = fixes_defined(sdk, LANG_DESIRED), ask = fixes_defined(sdk, LANG_CONSOLE);
    if (hook <= 0 || elsewhere) return not_placed(r, "nn::oe::GetDesiredLanguage is not defined only in the sdk");
    if (ask <= 0) return not_placed(r, "the sdk has no nn::settings::GetLanguageCode");
    if ((hook & 3) || (ask & 3) || (uint64_t)hook + 4 > sdk->size[0] || (uint64_t)ask >= sdk->size[0])
        return not_placed(r, "the sdk's language functions are not in its code");
    uint64_t def = fixes_language_answer("en-US", languages), table[2 * (sizeof(LANG_CONSOLE_CODES) / sizeof(LANG_CONSOLE_CODES[0])) + 2];
    int nt = 0;
    for (size_t i = 0; i < sizeof(LANG_CONSOLE_CODES) / sizeof(LANG_CONSOLE_CODES[0]); i++) {
        uint64_t a = fixes_language_answer(LANG_CONSOLE_CODES[i].code, languages);
        if (a == def) continue;
        table[nt++] = lang_word(LANG_CONSOLE_CODES[i].code);
        table[nt++] = a;
    }
    table[nt++] = 0;
    table[nt++] = def;
    uint32_t cave = (sdk->size[0] + 15) & ~15u, code = 14, at = (uint32_t)hook;
    uint64_t end = (uint64_t)cave + 4u * code + 8u * (uint64_t)nt;
    if (end > sdk->mem[1] || end > sdk->image_size) return not_placed(r, "the sdk has too few free bytes after its code");
    int64_t reach = (int64_t)cave - (int64_t)hook, call = (int64_t)ask - (int64_t)(cave + 12);
    if (reach >= (1ll << 27) || reach < -(1ll << 27) || call >= (1ll << 27) || call < -(1ll << 27))
        return not_placed(r, "the added code is out of a branch's reach");
    uint32_t w[14] = {
        0xA9BE7BFDu, 0x910003FDu, 0x910043E0u, branch64(cave + 12, (uint32_t)ask, true), 0xF9400BE9u,
        0x10000000u | (uint32_t)((4u * code - 20u) & 3) << 29 | (uint32_t)(((4u * code - 20u) >> 2) & 0x7FFFF) << 5 | 10u,
        0xA8C1314Bu, 0xB400006Bu, 0xEB09017Fu, 0x54FFFFA1u, 0xAA0C03E0u, 0xA8C27BFDu, 0xD65F03C0u, rd32(sdk->image + at),
    };
    memset(sdk->image + sdk->size[0], 0, cave - sdk->size[0]);
    for (uint32_t i = 0; i < code; i++) wr32(sdk->image + cave + 4 * i, w[i]);
    for (int i = 0; i < nt; i++) {
        wr32(sdk->image + cave + 4 * code + 8u * (uint32_t)i, (uint32_t)table[i]);
        wr32(sdk->image + cave + 4 * code + 8u * (uint32_t)i + 4, (uint32_t)(table[i] >> 32));
    }
    sdk->size[0] = (uint32_t)end;
    char what[120], def_text[9] = {0};
    for (int i = 0; i < 8; i++) def_text[i] = (char)(def >> (8 * i));
    snprintf(what, sizeof(what), "nn::oe::GetDesiredLanguage -> the console's language in the game's list");
    change(r, "sdk", at, rd32(sdk->image + at), branch64(at, cave, false), what);
    wr32(sdk->image + at, r->changes[0].new_word);
    r->cave_start = cave;
    r->cave_size = (uint32_t)(end - cave);
    r->any_game = true;
    r->status = FIX_APPLIED;
    snprintf(r->note, sizeof(r->note), "languages %#x, %d console languages answered apart, otherwise %s", languages,
             nt / 2 - 1, def_text);
    *changed |= 1u << sdk_i;
    return true;
}

#define HF_MAGIC "SSHOSTFX"
#define HF_WORDS 1024
#define HF_PATCHES 32
#define HF_CACHE1 "_ZN2nn2fs17MountCacheStorageEPKc"
#define HF_CACHE2 "_ZN2nn2fs17MountCacheStorageEPKci"
#define HF_RAMDISK "_ZN2nn2fs12MountRamDiskEPKcPvm"
#define HF_ALLOC "_ZN2nn2os19AllocateMemoryBlockEPmm"
#define HF_LOGO "_ZN2nn2oe17FinishStartupLogoEv"
#define HF_NGC_INIT1 "_ZN2nn3ngc15ProfanityFilter10InitializeEPvm"
#define HF_NGC_INIT2 "_ZN2nn3ngc15ProfanityFilter10InitializeEPvmb"
#define HF_LOADMODULE "_ZN2nn2ro10LoadModule"

typedef struct {
    uint64_t game;
    uint32_t base, body, w[HF_WORDS];
    int n;
    uint32_t at[HF_PATCHES], old[HF_PATCHES], neu[HF_PATCHES];
    int np;
} HfCave;

static const struct {
    const char *name;
    uint32_t w[6];
    int n;
} HF_NGC[] = {
    {HF_NGC_INIT1, {0x52800000u}, 1},
    {HF_NGC_INIT2, {0x52800000u}, 1},
    {"_ZN2nn3ngc15ProfanityFilter17GetContentVersionEv", {0x52800000u}, 1},
    {"_ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKcm",
     {0xB4000084u, 0xB800443Fu, 0xF1000484u, 0x54FFFFC1u, 0x52800000u}, 5},
    {"_ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKDsm",
     {0xB4000084u, 0xB800443Fu, 0xF1000484u, 0x54FFFFC1u, 0x52800000u}, 5},
    {"_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPcj", {0xB4000041u, 0xB900003Fu, 0x52800000u}, 3},
    {"_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPDsj", {0xB4000041u, 0xB900003Fu, 0x52800000u}, 3},
};

static const char *const HF_HOOKS[] = {
    "_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb",
    "_ZN2nn2oe28SetResumeNotificationEnabledEb",
    "_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb",
    "_ZN2nn2oe42SetGraphicsScaleChangedNotificationEnabledEb",
};

static bool hf_sym(const Mod *m, const char *name, uint64_t *addr, uint64_t *size) {
    long i = sym_defined(m, name);
    if (i < 0) return false;
    *addr = sym_value(m, (uint32_t)i);
    *size = rd64(m->nso->image + m->symtab + 24 * (uint64_t)i + 16);
    return (*addr & 3) == 0 && *addr + 8 <= m->nso->size[0];
}

static uint32_t hf_at(const HfCave *c) { return c->base + 4u * (uint32_t)c->n; }
static void hf_put(HfCave *c, uint32_t w) {
    if (c->n < HF_WORDS) c->w[c->n] = w;
    c->n++;
}

static int hf_check(HfCave *c) {
    uint32_t w[HOST_CHECK_WORDS];
    int n = host_check_words(w, c->game);
    for (int i = 0; i < n; i++) hf_put(c, w[i]);
    return c->n - 1;
}

static void hf_land(HfCave *c, int cb) {
    if (cb < 0 || cb >= HF_WORDS) return;
    uint32_t off = (uint32_t)(c->n - cb);
    c->w[cb] = 0xB4000009u | (off & 0x7FFFFu) << 5;
}

static bool hf_movable(uint32_t w) {
    if ((w & 0x1F000000u) == 0x10000000u) return false;
    if ((w & 0x7C000000u) == 0x14000000u) return false;
    if ((w & 0x7E000000u) == 0x34000000u || (w & 0x7E000000u) == 0x36000000u) return false;
    if ((w & 0xFF000010u) == 0x54000000u) return false;
    if ((w & 0x3B000000u) == 0x18000000u) return false;
    if ((w & 0xFFFFFC1Fu) == 0xD65F0000u || w == 0xD65F0BFFu || w == 0xD65F0FFFu) return false;
    return true;
}

static void hf_patch(HfCave *c, const NsoImage *sdk, uint32_t at, uint32_t word) {
    if (c->np >= HF_PATCHES) return;
    c->at[c->np] = at;
    c->old[c->np] = rd32(sdk->image + at);
    c->neu[c->np++] = word;
}

static uint32_t hf_entry(const NsoImage *sdk, uint64_t fn, uint32_t *ret) {
    uint32_t w = rd32(sdk->image + fn);
    *ret = w == 0xD503233Fu ? 0xD65F0BFFu : w == 0xD503237Fu ? 0xD65F0FFFu : 0xD65F03C0u;
    bool pad = w == 0xD503245Fu || w == 0xD50324DFu || w == 0xD503233Fu || w == 0xD503237Fu;
    return (uint32_t)fn + (pad ? 4u : 0u);
}

static bool hf_imports_any(FixModule *mods, int count, const char *name, bool prefix) {
    for (int i = 0; i < count; i++) {
        if (!strcmp(mods[i].name, "sdk")) continue;
        Mod m;
        if (!mod_open(mods[i].nso, &m)) continue;
        size_t len = strlen(name);
        for (uint32_t k = 0; k < m.count; k++) {
            const char *s = sym_name(&m, k);
            if (prefix ? !strncmp(s, name, len) : !strcmp(s, name)) return true;
        }
    }
    return false;
}

static void hf_record(FixRecord *r, const char *id, const char *title, const NsoImage *main) {
    memset(r, 0, sizeof(*r));
    snprintf(r->id, sizeof(r->id), "%s", id);
    snprintf(r->title, sizeof(r->title), "%s", title);
    r->any_game = true;
    if (main) hex(main->build_id, 16, r->build);
}

static bool hf_ramdisk(const Mod *m, HfCave *c, FixRecord *r, const char *const *names, const char *const *whats,
                       int count, const char *storage) {
    uint64_t f[2] = {0, 0}, fs, ram, rs, alloc, as;
    bool have[2] = {false, false}, any = false;
    for (int k = 0; k < count && k < 2; k++) any |= have[k] = names[k] && hf_sym(m, names[k], &f[k], &fs);
    if (!any) return not_placed(r, storage);
    if (!hf_sym(m, HF_RAMDISK, &ram, &rs) || !hf_sym(m, HF_ALLOC, &alloc, &as))
        return not_placed(r, "the sdk has no nn::fs::MountRamDisk or nn::os::AllocateMemoryBlock");
    uint64_t mal = 0, ms;
    long stub = -1;
    if (!hf_sym(m, "malloc", &mal, &ms) && stubs_of(m, "malloc", false, &stub, 1) == 1) mal = (uint64_t)stub;
    if (!c->body) {
        c->body = hf_at(c);
        static const uint32_t head[] = {0xA9BD7BFDu, 0xA90153F3u, 0x910003FDu, 0xAA0003F3u, 0xD2A02014u,
                                        0xF90013FFu, 0x910083E0u, 0xAA1403E1u};
        for (size_t i = 0; i < sizeof(head) / sizeof(head[0]); i++) hf_put(c, head[i]);
        hf_put(c, branch64(hf_at(c), (uint32_t)alloc, true));
        hf_put(c, 0x35000060u);
        hf_put(c, 0xF94013E1u);
        hf_put(c, 0xB50000C1u);
        hf_put(c, 0xD2A00814u);
        hf_put(c, 0xAA1403E0u);
        hf_put(c, mal ? branch64(hf_at(c), (uint32_t)mal, true) : 0xAA1F03E0u);
        hf_put(c, 0xAA0003E1u);
        hf_put(c, 0xB40000A1u);
        hf_put(c, 0xAA1303E0u);
        hf_put(c, 0xAA1403E2u);
        hf_put(c, branch64(hf_at(c), (uint32_t)ram, true));
        hf_put(c, 0x14000002u);
        hf_put(c, 0x2A1F03E0u);
        hf_put(c, 0xA94153F3u);
        hf_put(c, 0xA8C37BFDu);
        hf_put(c, 0xD65F03C0u);
    }
    bool always = false;
    for (int k = 0; k < count && k < 2; k++) {
        if (!have[k]) continue;
        uint32_t ret, at = hf_entry(m->nso, f[k], &ret), stub_at = hf_at(c), first = rd32(m->nso->image + at);
        int cb = hf_movable(first) ? hf_check(c) : -1;
        always |= cb < 0;
        hf_put(c, 0xA9BF7BFDu);
        hf_put(c, 0x910003FDu);
        hf_put(c, branch64(hf_at(c), c->body, true));
        hf_put(c, 0xA8C17BFDu);
        hf_put(c, ret);
        if (cb >= 0) {
            hf_land(c, cb);
            hf_put(c, first);
            hf_put(c, branch64(hf_at(c), at + 4, false));
        }
        hf_patch(c, m->nso, at, branch64(at, stub_at, false));
        change(r, "sdk", at, first, branch64(at, stub_at, false), whats[k]);
    }
    snprintf(r->note, sizeof(r->note), "16 MiB, 4 MiB from malloc%s when that fails; %s", mal ? "" : " (not found)",
             always ? "also on HOME" : "only in a host");
    return true;
}

static bool hf_ngc(const Mod *m, HfCave *c, FixRecord *r) {
    for (size_t k = 0; k < sizeof(HF_NGC) / sizeof(HF_NGC[0]); k++) {
        uint64_t f, fs;
        if (!hf_sym(m, HF_NGC[k].name, &f, &fs)) continue;
        uint32_t ret, at = hf_entry(m->nso, f, &ret), stub_at = hf_at(c);
        for (int i = 0; i < HF_NGC[k].n; i++) hf_put(c, HF_NGC[k].w[i]);
        hf_put(c, ret);
        hf_patch(c, m->nso, at, branch64(at, stub_at, false));
        change(r, "sdk", at, rd32(m->nso->image + at), branch64(at, stub_at, false), HF_NGC[k].name + 6);
    }
    if (!r->count) return not_placed(r, "the sdk does not define nn::ngc::ProfanityFilter");
    return true;
}

static bool hf_logo(const Mod *m, HfCave *c, FixRecord *r, const char *const *hooks, int nhooks) {
    uint64_t logo, ls;
    if (!hf_sym(m, HF_LOGO, &logo, &ls)) return not_placed(r, "the sdk does not define nn::oe::FinishStartupLogo");
    for (int k = 0; k < nhooks; k++) {
        uint64_t f, fs;
        if (!hf_sym(m, hooks[k], &f, &fs)) continue;
        uint64_t len = fs ? fs : 0x50;
        for (uint64_t off = 4; off + 4 <= len && f + off + 4 <= m->nso->size[0]; off += 4) {
            uint32_t at = (uint32_t)(f + off), w = rd32(m->nso->image + at);
            if (w != 0xD65F03C0u && w != 0xD65F0FFFu && w != 0xD65F0BFFu) continue;
            uint32_t stub_at = hf_at(c);
            int cb = hf_check(c);
            if (w != 0xD65F03C0u) hf_put(c, w == 0xD65F0FFFu ? 0xD50323FFu : 0xD50323BFu);
            hf_put(c, branch64(hf_at(c), (uint32_t)logo, false));
            hf_land(c, cb);
            hf_put(c, w);
            hf_patch(c, m->nso, at, branch64(at, stub_at, false));
            change(r, "sdk", at, w, branch64(at, stub_at, false), "ret -> b nn::oe::FinishStartupLogo, only in a host");
            break;
        }
    }
    if (!r->count) return not_placed(r, "no return found in the nn::oe function the game calls");
    return true;
}

int fixes_host_sdk_with(uint64_t program_id, FixModule *mods, int count, unsigned want, const char *const *hooks,
                        int nhooks, FixRecord *out, int max, unsigned *changed) {
    NsoImage *main = NULL, *sdk = NULL;
    int sdk_i = -1;
    for (int i = 0; i < count; i++) {
        if (!strcmp(mods[i].name, "main")) main = mods[i].nso;
        if (!strcmp(mods[i].name, "sdk")) {
            sdk = mods[i].nso;
            sdk_i = i;
        }
    }
    if (!nhooks) want &= ~(unsigned)FIX_HOST_LOGO;
    static const struct {
        unsigned bit;
        const char *id, *title;
    } KINDS[] = {
        {FIX_HOST_CACHE1 | FIX_HOST_CACHE2, FIX_CACHE_RAMDISK, "Cache storage: a RAM disk in a host, the game's own on HOME"},
        {FIX_HOST_NGC, FIX_PROFANITY, "The profanity filter does nothing, for hosts without its service"},
        {FIX_HOST_LOGO, FIX_STARTUP_LOGO, "The startup logo closes when the game starts, for hosts that wait for the game"},
    };
    HfCave *c = calloc(1, sizeof(HfCave));
    int n = 0;
    Mod m;
    bool ok_sdk = sdk && main && !nso_is32(main) && mod_open(sdk, &m) && m.wide && c;
    if (c) {
        c->base = sdk ? (sdk->size[0] + 15) & ~15u : 0;
        c->game = program_id;
    }
    for (size_t k = 0; k < sizeof(KINDS) / sizeof(KINDS[0]) && n < max; k++) {
        if (!(want & KINDS[k].bit)) continue;
        FixRecord *r = &out[n++];
        hf_record(r, KINDS[k].id, KINDS[k].title, main);
        if (!c) {
            not_placed(r, "not enough memory");
            continue;
        }
        if (!ok_sdk) {
            not_placed(r, !sdk || !main ? "the game has no main or sdk module" : "32-bit games aren't handled yet");
            continue;
        }
        int n0 = c->n, p0 = c->np;
        const char *cache[2] = {want & FIX_HOST_CACHE1 ? HF_CACHE1 : NULL, want & FIX_HOST_CACHE2 ? HF_CACHE2 : NULL};
        static const char *const cache_what[] = {"nn::fs::MountCacheStorage(name) -> a RAM disk in a host",
                                                 "nn::fs::MountCacheStorage(name, index) -> a RAM disk in a host"};
        bool ok = k == 0   ? hf_ramdisk(&m, c, r, cache, cache_what, 2, "the sdk does not define nn::fs::MountCacheStorage")
                  : k == 1 ? hf_ngc(&m, c, r)
                           : hf_logo(&m, c, r, hooks, nhooks);
        if (!ok) {
            c->n = n0;
            c->np = p0;
            if (c->body >= c->base + 4u * (uint32_t)n0) c->body = 0;
        } else r->status = FIX_APPLIED;
    }
    if (!c || !c->np) {
        free(c);
        return n;
    }
    uint64_t end = (uint64_t)c->base + 4u * (uint64_t)c->n + 16u + 8u * (uint64_t)c->np;
    bool fits = c->n <= HF_WORDS && end <= sdk->mem[1] && end <= sdk->image_size && end < (1ull << 27);
    if (!fits) {
        for (int i = 0; i < n; i++)
            if (out[i].status == FIX_APPLIED) not_placed(&out[i], "the sdk has too few free bytes after its code");
        free(c);
        return n;
    }
    memset(sdk->image + sdk->size[0], 0, c->base - sdk->size[0]);
    for (int i = 0; i < c->n; i++) wr32(sdk->image + c->base + 4u * (uint32_t)i, c->w[i]);
    uint32_t t = c->base + 4u * (uint32_t)c->n;
    memcpy(sdk->image + t, HF_MAGIC, 8);
    wr32(sdk->image + t + 8, c->base);
    wr32(sdk->image + t + 12, (uint32_t)c->np);
    for (int i = 0; i < c->np; i++) {
        wr32(sdk->image + t + 16 + 8u * (uint32_t)i, c->at[i]);
        wr32(sdk->image + t + 20 + 8u * (uint32_t)i, c->old[i]);
        wr32(sdk->image + c->at[i], c->neu[i]);
    }
    sdk->size[0] = (uint32_t)end;
    for (int i = 0; i < n; i++)
        if (out[i].status == FIX_APPLIED) {
            out[i].cave_start = c->base;
            out[i].cave_size = (uint32_t)(end - c->base);
        }
    *changed |= 1u << sdk_i;
    free(c);
    return n;
}

int fixes_host_sdk(uint64_t program_id, FixModule *mods, int count, unsigned skip, FixRecord *out, int max,
                   unsigned *changed) {
    NsoImage *main = NULL;
    for (int i = 0; i < count; i++)
        if (!strcmp(mods[i].name, "main")) main = mods[i].nso;
    if (!main) return 0;
    unsigned want = 0;
    if (fixes_imports(main, HF_CACHE1)) want |= FIX_HOST_CACHE1;
    if (fixes_imports(main, HF_CACHE2)) want |= FIX_HOST_CACHE2;
    if (fixes_imports(main, HF_NGC_INIT1) || fixes_imports(main, HF_NGC_INIT2)) want |= FIX_HOST_NGC;
    const char *hooks[2];
    int nhooks = 0;
    if (!hf_imports_any(mods, count, HF_LOGO, false)) {
        for (size_t k = 0; k < sizeof(HF_HOOKS) / sizeof(HF_HOOKS[0]) && !nhooks; k++)
            if (fixes_imports(main, HF_HOOKS[k])) hooks[nhooks++] = HF_HOOKS[k];
        if (!nhooks && hf_imports_any(mods, count, HF_LOADMODULE, true)) {
            hooks[nhooks++] = HF_HOOKS[0];
            hooks[nhooks++] = HF_HOOKS[1];
        }
        if (nhooks) want |= FIX_HOST_LOGO;
    }
    return fixes_host_sdk_with(program_id, mods, count, want & ~skip, hooks, nhooks, out, max, changed);
}
