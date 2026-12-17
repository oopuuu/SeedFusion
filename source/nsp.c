// SPDX-License-Identifier: GPL-2.0-only
#include "nsp.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "nup.h"
#include "util.h"

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcasecmp(s + a - b, suffix);
}

static bool parse_hex16(const char *s, uint64_t *out) {
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        int c = tolower((unsigned char)s[i]);
        if (c >= '0' && c <= '9') v = v << 4 | (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v << 4 | (uint64_t)(c - 'a' + 10);
        else return false;
    }
    *out = v;
    return true;
}

static int kind_of(uint64_t tid) {
    if (!tid) return NSP_UNKNOWN;
    unsigned low = (unsigned)(tid & 0xfff);
    if ((tid & 0x1000ull) == 0) return low < 0x800 ? NSP_BASE : NSP_UPDATE;
    return NSP_DLC;
}

uint64_t nsp_base_id(uint64_t tid) {
    unsigned low = (unsigned)(tid & 0xfff);
    if (low == 0) return tid;
    if (low == 0x800) return tid & ~0xfffULL;
    if ((tid & 0x1000ULL) == 0) return tid & ~0xfffULL;
    return (tid & ~0xfffULL) - 0x1000;
}

const char *nsp_kind_name(int kind) {
    switch (kind) {
    case NSP_BASE: return "本体游戏";
    case NSP_UPDATE: return "更新";
    case NSP_DLC: return "DLC";
    default: return "Unknown";
    }
}

bool nsp_name_is_id(const char *s) {
    size_t n = strlen(s), digits = 0;
    for (size_t i = 0; i < n; i++) {
        if (isxdigit((unsigned char)s[i])) digits++;
        else if (!strchr("[]() _-", s[i])) return false;
    }
    return digits == 16 || digits == 32;
}

void nsp_name_from_file(const char *file, char *out, size_t outn) {
    const char *f = strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
    const char *br = strchr(f, '['), *dot = strrchr(f, '.');
    size_t nl = br ? (size_t)(br - f) : dot ? (size_t)(dot - f) : strlen(f);
    while (nl && f[nl - 1] == ' ') nl--;
    if (nl >= outn) nl = outn - 1;
    memcpy(out, f, nl);
    out[nl] = 0;
    if (nsp_name_is_id(out)) out[0] = 0;
}

static void parse_file_name(NspInfo *n) {
    const char *f = n->file;
    nsp_name_from_file(f, n->name, sizeof(n->name));
    for (const char *p = f; (p = strchr(p, '[')); p++) {
        const char *q = strchr(p, ']');
        if (!q) break;
        size_t len = (size_t)(q - p - 1);
        if (len == 16 && !n->title_id) parse_hex16(p + 1, &n->title_id);
        else if (len < sizeof(n->version) && p[1] == 'v' && isdigit((unsigned char)p[2]))
            snprintf(n->version, sizeof(n->version), "%.*s", (int)len, p + 1);
    }
    n->kind = kind_of(n->title_id);
}

bool nsp_is_dump(const char *f) {
    return ends_with(f, ".nsp") || ends_with(f, ".nsz") || ends_with(f, ".xci") || ends_with(f, ".xcz") || ends_with(f, ".nup");
}

static void scan_dir(const char *dir, NspInfo **out, int *cap, int *count) {
    VfsEntry *e;
    int k;
    if (vfs_list(VFS_SD, dir, &e, &k) != 0) return;
    for (int i = 0; i < k; i++) {
        if (e[i].is_dir || !nsp_is_dump(e[i].name)) continue;
        NspInfo n;
        memset(&n, 0, sizeof(n));
        snprintf(n.file, sizeof(n.file), "%s", e[i].name);
        snprintf(n.container, sizeof(n.container), "%s", e[i].name + strlen(e[i].name) - 4);
        for (char *c = n.container; *c; c++) *c = (char)tolower((unsigned char)*c);
        snprintf(n.path, sizeof(n.path), "%s/%s", strcmp(dir, "/") ? dir : "", e[i].name);
        n.size = e[i].size;
        parse_file_name(&n);
        if (!strcmp(n.container, ".nup")) nsp_inspect(&n);
        if (grow(out, cap, *count + 1, sizeof(NspInfo))) (*out)[(*count)++] = n;
    }
    free(e);
}

static int cmp_nsp(const void *a, const void *b) {
    const NspInfo *x = a, *y = b;
    int c = (x->kind == NSP_DLC) - (y->kind == NSP_DLC);
    if (c) return c;
    c = strcasecmp(x->name, y->name);
    return c ? c : x->kind - y->kind;
}

void nsp_sort(NspInfo *out, int count) { qsort(out, (size_t)count, sizeof(NspInfo), cmp_nsp); }

int nsp_scan(NspInfo **out, int *cap) {
    int count = 0;
    scan_dir(NSP_DIR, out, cap, &count);
    scan_dir("/", out, cap, &count);
    if (count) nsp_sort(*out, count);
    return count;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

bool nsp_inspect(NspInfo *n) {
    n->inspected = true;
    VfsFile *f = vfs_open(VFS_SD, n->path, false);
    if (!f) { snprintf(n->err, sizeof(n->err), "cannot open: %s", vfs_last_error()); return false; }
    uint8_t h[0x400];
    size_t got = 0;
    bool ok = vfs_read(f, 0, h, sizeof(h), &got) == 0 && got == sizeof(h) && !memcmp(h, "PFS0", 4);
    if (!ok && got >= 0x80 && !memcmp(h, "NUP\x01", 4)) {
        uint64_t toc_off = rd64(h + 8);
        uint8_t toc_hdr[0x30];
        const uint64_t max_toc_off = (uint64_t)INT64_MAX - 0x30u - 64u * 0x40u;
        if (toc_off < 0x80 || toc_off > max_toc_off ||
            (n->size > 0 && toc_off + 0x30u > (uint64_t)n->size) ||
            vfs_read(f, (int64_t)toc_off, toc_hdr, sizeof(toc_hdr), &got) != 0 ||
            got != sizeof(toc_hdr) || memcmp(toc_hdr, "TOC\x01", 4)) {
            vfs_close(f);
            snprintf(n->err, sizeof(n->err), "a .nup SeedSwap cannot read");
            return false;
        }
        uint32_t titles = rd32(toc_hdr + 4);
        if (!titles || titles > 64) {
            vfs_close(f);
            snprintf(n->err, sizeof(n->err), "a .nup SeedSwap cannot read");
            return false;
        }
        size_t recs_size = 0x40u * (size_t)titles;
        uint8_t *recs = (n->size <= 0 || toc_off + 0x30u + recs_size <= (uint64_t)n->size) ? malloc(recs_size) : NULL;
        if (!recs || vfs_read(f, (int64_t)(toc_off + 0x30), recs, recs_size, &got) != 0 || got != recs_size) {
            free(recs);
            vfs_close(f);
            snprintf(n->err, sizeof(n->err), "a .nup SeedSwap cannot read");
            return false;
        }
        uint32_t newest = 0, addon_version = 0;
        uint64_t base_s2 = 0, base0 = 0, base_prog = 0, addon = 0, upd = 0;
        bool file_named = n->name[0] != 0;
        int name_rank = 0;
        for (uint32_t i = 0; i < titles; i++) {
            const uint8_t *r = recs + 0x40u * (size_t)i;
            uint64_t tid = rd64(r), rec_at = rd64(r + 32);
            uint32_t exefs_dir = rd32(r + 12);
            uint32_t what = r[24], rec_size = rd32(r + 40);
            bool rec_ok = rec_size >= 8 && rec_size <= 8u * 1024 * 1024 && rec_at <= (uint64_t)INT64_MAX &&
                          (n->size <= 0 || (rec_at <= (uint64_t)n->size && rec_size <= (uint64_t)n->size - rec_at));
            bool is_s2 = (tid >> 56) == 0x04;
            int rank = what == 1 ? (is_s2 ? 5 : 3) : what == 0 ? (is_s2 ? 4 : 2) : 1;
            uint8_t *rec = !file_named && rank > name_rank && rec_ok ? malloc(rec_size) : NULL;
            if (rec && vfs_read(f, (int64_t)rec_at, rec, rec_size, &got) == 0 && got == rec_size) {
                char tmp[sizeof(n->name)] = "";
                nup_record_name(rec, rec_size, tmp, sizeof(tmp));
                if (tmp[0]) {
                    snprintf(n->name, sizeof(n->name), "%s", tmp);
                    name_rank = rank;
                }
            }
            free(rec);
            if (what == 0) {
                if ((tid >> 56) == 0x04 && exefs_dir != NUP_NONE && (tid & 0xfff) < 0x800 && !base_s2) base_s2 = tid;
                else if ((tid & 0xfff) == 0 && !base0) base0 = tid;
                else if (exefs_dir != NUP_NONE && (tid & 0xfff) < 0x800 && !base_prog) base_prog = tid;
            }
            if (what == 1 && exefs_dir != NUP_NONE && ((tid >> 56) == 0x04 || !(tid & 0x7ff))) {
                uint32_t ver = rd32(r + 20);
                bool u_s2 = (tid >> 56) == 0x04, cur_s2 = (upd >> 56) == 0x04;
                if (!upd || (u_s2 && !cur_s2) || (u_s2 == cur_s2 && ver > newest)) {
                    newest = ver;
                    upd = tid;
                }
            }
            if (what == 2 && !addon) {
                addon = tid;
                addon_version = rd32(r + 20);
            }
        }
        free(recs);
        vfs_close(f);
        uint64_t base = base_s2 ? base_s2 : base0 ? base0 : base_prog;
        if (!base && upd) base = upd & ~0x800ull;
        else if (base && upd && (upd >> 56) == 0x04 && (base >> 56) != 0x04 &&
                 (upd & 0x00FFFFFFFFFFF000ull) == (base & 0x00FFFFFFFFFFF000ull))
            base = upd & ~0x800ull;
        if (base) {
            n->title_id = base;
            n->kind = NSP_BASE;
        } else if (addon) {
            n->title_id = addon;
            n->version[0] = 0;
            if (addon_version) snprintf(n->version, sizeof(n->version), "v%u", addon_version);
            n->kind = NSP_DLC;
        } else {
            n->kind = n->title_id ? kind_of(n->title_id) : NSP_BASE;
        }
        n->with_update = newest != 0;
        if (!n->version[0] && newest) snprintf(n->version, sizeof(n->version), "v%u", newest);
        n->ok = true;
        return true;
    }
    if (!ok && got == sizeof(h)) {
        bool xci = !memcmp(h + 0x100, "HEAD", 4) ||
                   (vfs_read(f, 0x1000, h, sizeof(h), &got) == 0 && got == sizeof(h) && !memcmp(h + 0x100, "HEAD", 4));
        vfs_close(f);
        if (!xci) { snprintf(n->err, sizeof(n->err), "not a game dump (no PFS0 table, no cartridge header)"); return false; }
        if (!n->title_id) n->kind = NSP_BASE;
        n->ok = true;
        return true;
    }
    uint32_t count = ok ? rd32(h + 4) : 0, strsz = ok ? rd32(h + 8) : 0;
    if (!ok || count == 0 || count > 4096 || strsz > 512 * 1024) {
        snprintf(n->err, sizeof(n->err), "not a PFS0 container");
        vfs_close(f);
        return false;
    }
    size_t hsz = 0x10 + (size_t)count * 0x18 + strsz;
    uint8_t *buf = malloc(hsz + 1);
    ok = buf && vfs_read(f, 0, buf, hsz, &got) == 0 && got == hsz;
    vfs_close(f);
    if (!ok) { free(buf); snprintf(n->err, sizeof(n->err), "short read"); return false; }
    buf[hsz] = 0;
    const char *names = (const char *)buf + 0x10 + count * 0x18;
    int64_t data = (int64_t)hsz, end = 0;
    uint64_t best = 0, name_tid = n->title_id;
    bool has_base = false, has_update = false;
    n->cnmts = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *ent = buf + 0x10 + i * 0x18;
        uint64_t off = rd64(ent), size = rd64(ent + 8);
        uint32_t no = rd32(ent + 16);
        if (no >= strsz) continue;
        const char *nm = names + no;
        if ((int64_t)(off + size) + data > end) end = (int64_t)(off + size) + data;
        n->files++;
        if (ends_with(nm, ".cnmt.nca") || ends_with(nm, ".cnmt.ncz")) {
            n->cnmt = true;
            n->cnmts++;
        }
        if (ends_with(nm, ".nca") || ends_with(nm, ".ncz")) n->ncas++;
        if (ends_with(nm, ".tik")) {
            n->ticket = true;
            uint64_t tid;
            if (strlen(nm) >= 36 && parse_hex16(nm, &tid)) {
                if (!best || kind_of(tid) < kind_of(best)) best = tid;
                has_base |= kind_of(tid) == NSP_BASE;
                has_update |= kind_of(tid) == NSP_UPDATE;
            }
        }
    }
    free(buf);
    if (best) n->title_id = best;
    if (has_update && !has_base && n->cnmts >= 2 && kind_of(name_tid) == NSP_BASE && nsp_base_id(best) == name_tid) {
        n->title_id = name_tid;
        has_base = true;
    }
    n->with_update = has_base && has_update;
    n->kind = kind_of(n->title_id);
    if (end > n->size) { snprintf(n->err, sizeof(n->err), "file is cut short (%lld of %lld bytes)", (long long)n->size, (long long)end); return false; }
    n->ok = true;
    return true;
}
