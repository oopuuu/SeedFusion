// SPDX-License-Identifier: GPL-2.0-only
#include "stage.h"
#include "stand.h"

#include "hosts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto.h"
#include "wb.h"

#define CHUNK (4u * 1024 * 1024)
#define NODE 0x4000u
#define MAX_HASH_AREA (512u * 1024 * 1024)

/* How the destination is called in the log and on screen. */
static const char *where_of(VfsRoot r) { return r == VFS_USB ? "U 盘" : "SD 卡"; }

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void wr64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static bool fail(char *err, size_t errn, const char *text) {
    snprintf(err, errn, "%s", text);
    return false;
}

static bool plain_or_ctr_section(Nca *n, int fs_type, NcaSection *s) {
    return nca_section(n, fs_type, 3, s) || nca_section(n, fs_type, 1, s);
}
static bool data_section(Nca *base, Nca *patch, NcaSection *s) {
    return patch ? nca_section(patch, 0, 4, s) : plain_or_ctr_section(base, 0, s);
}

static bool exefs_section(Nca *program, NcaSection *out, char *err, size_t errn) {
    bool pfs = false, decrypts = false, patch = false;
    for (int i = 0; i < 4; i++) {
        NcaSection s;
        if (!nca_section_at(program, i, &s) || s.fs_type != 1) continue;
        pfs = true;
        patch |= s.encryption == 4 || s.encryption == 6;
        if (s.sparse || s.encryption == 2 || s.encryption == 4 || s.encryption == 6) continue;
        uint64_t pfs_off = rd64(s.fs + 0x40);
        uint8_t h[16];
        if (!nca_section_read(program, &s, pfs_off, h, 16) || memcmp(h, "PFS0", 4)) continue;
        decrypts = true;
        uint32_t count = rd32(h + 4), strsize = rd32(h + 8);
        if (!count || count > STAGE_MAX_FILES || strsize > 0x10000) continue;
        size_t table = 16 + 0x18 * (size_t)count + strsize;
        uint8_t *t = malloc(table + 1);
        bool npdm = false;
        if (t && nca_section_read(program, &s, pfs_off, t, table)) {
            t[table] = 0;
            for (uint32_t k = 0; !npdm && k < count; k++) {
                uint32_t at = rd32(t + 16 + 0x18 * k + 16);
                npdm = at < strsize && !strcmp((const char *)t + 16 + 0x18 * count + at, "main.npdm");
            }
        }
        free(t);
        if (npdm) {
            *out = s;
            return true;
        }
    }
    if (patch) return fail(err, errn, "The game's code section is stored as a patch, which SeedSwap can't read yet.");
    if (!pfs) return fail(err, errn, "The game's program has no code section (ExeFS).");
    if (!decrypts) return fail(err, errn, "The game's code does not decrypt: the title key or the keys file does not fit the dump.");
    return fail(err, errn, "The game's program has no main.npdm.");
}

void stage_missing_code(const bool have[4], const char *what, char *err, size_t errn) {
    static const char *const NAMES[4] = {"main.npdm", "main", "rtld", "sdk"};
    char list[48] = "";
    for (int i = 0; i < 4; i++)
        if (!have[i]) snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", list[0] ? ", " : "", NAMES[i]);
    snprintf(err, errn, "%s has no %s.", what, list);
}

bool stage_exefs(Nca *program, uint64_t program_id, StageExefs *out, char *err, size_t errn) {
    memset(out, 0, sizeof(*out));
    NcaSection s;
    if (!exefs_section(program, &s, err, errn)) return false;
    uint64_t pfs_off = rd64(s.fs + 0x40), pfs_size = rd64(s.fs + 0x48);
    if (pfs_off > s.end - s.start || pfs_size > s.end - s.start - pfs_off || pfs_size > STAGE_EXEFS_MAX)
        return fail(err, errn, "The game's code section lies outside its NCA; the dump is damaged.");
    uint8_t h[16];
    if (!nca_section_read(program, &s, pfs_off, h, 16) || memcmp(h, "PFS0", 4))
        return fail(err, errn, "The game's code does not decrypt: the title key or the keys file does not fit the dump.");
    uint32_t count = rd32(h + 4), strsize = rd32(h + 8);
    if (!count || count > STAGE_MAX_FILES || strsize > 0x10000)
        return fail(err, errn, "The game's code section has an unexpected file table.");
    size_t table = 16 + 0x18 * (size_t)count + strsize;
    uint8_t *t = malloc(table + 1);
    if (!t || !nca_section_read(program, &s, pfs_off, t, table)) {
        free(t);
        return fail(err, errn, "The game's code section could not be read.");
    }
    t[table] = 0;
    bool ok = true, have[4] = {0};
    for (uint32_t i = 0; ok && i < count; i++) {
        const uint8_t *r = t + 16 + 0x18 * i;
        uint64_t off = rd64(r), size = rd64(r + 8);
        uint32_t name_at = rd32(r + 16);
        const char *name = name_at < strsize ? (const char *)t + 16 + 0x18 * count + name_at : "";
        if (!name[0] || strlen(name) >= 32 || strchr(name, '/') || strchr(name, '\\') || !strcmp(name, ".") ||
            !strcmp(name, "..") || table + off + size > pfs_size) {
            ok = false;
            break;
        }
        uint8_t *data = malloc(size ? (size_t)size : 1);
        if (!data || !nca_section_read(program, &s, pfs_off + table + off, data, (size_t)size)) {
            free(data);
            ok = false;
            break;
        }
        if (!strcmp(name, "main.npdm")) {
            out->game_npdm = data;
            out->game_npdm_size = (size_t)size;
            have[0] = true;
            continue;
        }
        StageFile *f = &out->files[out->count++];
        snprintf(f->name, sizeof(f->name), "%s", name);
        f->data = data;
        f->size = (size_t)size;
        have[1] |= !strcmp(name, "main");
        have[2] |= !strcmp(name, "rtld");
        have[3] |= !strcmp(name, "sdk");
    }
    free(t);
    if (!ok) {
        stage_exefs_free(out);
        return fail(err, errn, "A file in the game's code section is damaged or could not be read.");
    }
    if (!have[0] || !have[1] || !have[2] || !have[3]) {
        stage_exefs_free(out);
        stage_missing_code(have, "The game's code section", err, errn);
        return false;
    }
    const uint8_t *n = out->game_npdm;
    size_t nn = out->game_npdm_size;
    uint32_t aci = nn >= 0x80 ? rd32(n + 0x70) : 0, aci_size = nn >= 0x80 ? rd32(n + 0x74) : 0;
    if (nn < 0x80 || memcmp(n, "META", 4) || (uint64_t)aci + aci_size > nn || aci_size < 0x40 || memcmp(n + aci, "ACI0", 4) ||
        rd64(n + aci + 0x10) != program_id) {
        stage_exefs_free(out);
        return fail(err, errn, "The game's main.npdm does not name this program; the dump is damaged.");
    }
    return true;
}

void stage_exefs_free(StageExefs *x) {
    for (int i = 0; i < x->count; i++) free(x->files[i].data);
    free(x->game_npdm);
    memset(x, 0, sizeof(*x));
}

StageFile *stage_file(StageExefs *x, const char *name) {
    for (int i = 0; i < x->count; i++)
        if (!strcmp(x->files[i].name, name)) return &x->files[i];
    return NULL;
}

static int subsdk_index(const char *name) {
    if (!name || strlen(name) != 7 || memcmp(name, "subsdk", 6) != 0) return -1;
    if (name[6] < '0' || name[6] > '9') return -1;
    return name[6] - '0';
}

static bool subsdk_hash_match(const StageSubsdkHash *list, int n, uint64_t size, const uint8_t digest[32]) {
    for (int i = 0; i < n; i++)
        if (list[i].size == size && memcmp(list[i].sha256, digest, 32) == 0) return true;
    return false;
}

static bool stage_mem_contains(const uint8_t *hay, size_t hay_len, const char *needle, size_t needle_len) {
    if (!hay || !needle || !needle_len || needle_len > hay_len) return false;
    for (size_t i = 0; i <= hay_len - needle_len; i++) {
        if (hay[i] == (uint8_t)needle[0] && memcmp(hay + i, needle, needle_len) == 0) return true;
    }
    return false;
}

static bool stage_lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len) {
    size_t sp = 0, dp = 0;
    while (sp < src_len) {
        uint8_t token = src[sp++];
        size_t lit_len = (size_t)(token >> 4);
        if (lit_len == 15u) {
            uint8_t b;
            do {
                if (sp >= src_len) return false;
                b = src[sp++];
                if (lit_len > dst_len - dp) return false;
                lit_len += b;
            } while (b == 255u);
        }
        if (lit_len > src_len - sp || lit_len > dst_len - dp) return false;
        if (lit_len) {
            memcpy(dst + dp, src + sp, lit_len);
            sp += lit_len;
            dp += lit_len;
        }
        if (sp >= src_len) break;
        if (src_len - sp < 2u) return false;
        size_t match_off = (size_t)src[sp] | ((size_t)src[sp + 1] << 8);
        sp += 2u;
        if (match_off == 0 || match_off > dp) return false;
        size_t match_len = (size_t)(token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t b;
            do {
                if (sp >= src_len) return false;
                b = src[sp++];
                if (match_len > dst_len - dp) return false;
                match_len += b;
            } while (b == 255u);
        }
        if (match_len > dst_len - dp) return false;
        for (size_t k = 0; k < match_len; k++) dst[dp + k] = dst[dp - match_off + k];
        dp += match_len;
    }
    return dp == dst_len;
}

static bool stage_is_kaihen_builtin_subsdk(const uint8_t *data, size_t size, const uint8_t digest[32]) {
    enum { BUILTIN_MAX = 16384u };
    static const uint8_t KAIHEN_LDR_RO_SHA256[32] = {
        0x61, 0xa9, 0xfc, 0xba, 0x45, 0xa7, 0x0b, 0x16, 0x03, 0xcc, 0x68, 0x56, 0x25, 0xb3, 0xfc, 0x0d,
        0xf0, 0x25, 0x12, 0xb5, 0x2a, 0x61, 0x5d, 0x11, 0xbc, 0xa2, 0xed, 0x07, 0xcd, 0x09, 0x1d, 0x84,
    };
    if (digest && size == 1148u && memcmp(digest, KAIHEN_LDR_RO_SHA256, 32) == 0) return true;
    if (!data || size < 0x100u || size > BUILTIN_MAX || memcmp(data, "NSO0", 4) != 0) return false;

    uint32_t flags = rd32(data + 0x0C);
    uint32_t t_foff = rd32(data + 0x10), t_sz = rd32(data + 0x18), t_csz = rd32(data + 0x60);
    uint32_t r_foff = rd32(data + 0x20), r_sz = rd32(data + 0x28), r_csz = rd32(data + 0x64);
    if (!t_sz || !r_sz || t_sz > BUILTIN_MAX || r_sz > BUILTIN_MAX) return false;

    uint8_t *scratch = malloc((size_t)t_sz + (size_t)r_sz);
    if (!scratch) return false;
    uint8_t *text = scratch, *ro = scratch + t_sz;
    bool ok = true;
    if (flags & 1u) {
        if (t_foff > size || t_csz > size - t_foff || !stage_lz4_decompress_block(data + t_foff, t_csz, text, t_sz))
            ok = false;
    } else if (t_foff > size || t_sz > size - t_foff) {
        ok = false;
    } else {
        memcpy(text, data + t_foff, t_sz);
    }
    if (ok) {
        if (flags & 2u) {
            if (r_foff > size || r_csz > size - r_foff || !stage_lz4_decompress_block(data + r_foff, r_csz, ro, r_sz))
                ok = false;
        } else if (r_foff > size || r_sz > size - r_foff) {
            ok = false;
        } else {
            memcpy(ro, data + r_foff, r_sz);
        }
    }

    bool match = false;
    if (ok && stage_mem_contains(ro, r_sz, "ldr:ro", 6) &&
        stage_mem_contains(ro, r_sz, "_ZN2nn2sm16GetServiceHandle", 27)) {
        for (size_t off = 0; off + 4u <= (size_t)t_sz; off += 4u) {
            uint32_t insn = rd32(text + off);
            if ((insn & 0x7FFFFFE0u) == 0x529FBF60u || insn == 0x0000FDFBu) {
                match = true;
                break;
            }
        }
    }
    free(scratch);
    return match;
}

static int stage_scan_kaihen_subsdks(StageSubsdkHash *out, int max) {
    if (!out || max <= 0) return 0;
    static const char *const DIRS[2] = {"/kaihen/subsdks", "/kaihen/subsdks-sw1"};
    enum { READ_CHUNK = 65536 };
    uint8_t *buf = malloc(READ_CHUNK);
    if (!buf) return 0;
    int count = 0;
    for (int d = 0; d < 2 && count < max; d++) {
        VfsEntry *ents = NULL;
        int n = 0;
        if (vfs_list(VFS_SD, DIRS[d], &ents, &n) != 0 || !ents) {
            free(ents);
            continue;
        }
        for (int i = 0; i < n && count < max; i++) {
            if (ents[i].is_dir || ents[i].size <= 0) continue;
            if (!strcmp(ents[i].name, ".DS_Store") || !strncmp(ents[i].name, "._", 2)) continue;
            char path[320];
            int pl = snprintf(path, sizeof(path), "%s/%s", DIRS[d], ents[i].name);
            if (pl <= 0 || (size_t)pl >= sizeof(path)) continue;
            VfsFile *f = vfs_open(VFS_SD, path, false);
            if (!f) continue;
            int64_t fsz = vfs_size(f);
            if (fsz > 0) {
                FastSha256 ctx;
                fsha256_init(&ctx);
                int64_t off = 0;
                bool ok = true;
                while (off < fsz) {
                    size_t want = (uint64_t)(fsz - off) > READ_CHUNK ? READ_CHUNK : (size_t)(fsz - off);
                    size_t got = 0;
                    if (vfs_read(f, off, buf, want, &got) != 0 || got == 0) {
                        ok = false;
                        break;
                    }
                    fsha256_update(&ctx, buf, got);
                    off += (int64_t)got;
                }
                if (ok && off == fsz) {
                    uint8_t digest[32];
                    fsha256_final(&ctx, digest);
                    if (!subsdk_hash_match(out, count, (uint64_t)fsz, digest)) {
                        out[count].size = (uint64_t)fsz;
                        memcpy(out[count].sha256, digest, 32);
                        count++;
                    }
                }
            }
            vfs_close(f);
        }
        free(ents);
    }
    free(buf);
    return count;
}

#define STRIP_MAX 64

static int strip_plan(const StagePfsFile *f, int count, bool *drop, int *num) {
    StageSubsdkHash *known = calloc(STAGE_MAX_SUBSDK_HASHES, sizeof(*known));
    int nknown = known ? stage_scan_kaihen_subsdks(known, STAGE_MAX_SUBSDK_HASHES) : 0;
    static const uint8_t empty = 0;
    StageSubsdkHash kept[STRIP_MAX];
    int nkept = 0, next = 0, dropped = 0;
    for (int i = 0; i < count; i++) {
        drop[i] = false;
        num[i] = -1;
    }
    for (int d = 0; d <= 9; d++)
        for (int i = 0; i < count; i++) {
            if (subsdk_index(f[i].name) != d) continue;
            uint8_t digest[32];
            fsha256(f[i].data ? f[i].data : &empty, f[i].size, digest);
            const char *reason = NULL;
            if (stage_is_kaihen_builtin_subsdk(f[i].data, f[i].size, digest)) reason = "kaiHEN's own";
            else if (subsdk_hash_match(known, nknown, (uint64_t)f[i].size, digest)) reason = "in SD:/kaihen";
            else if (subsdk_hash_match(kept, nkept, (uint64_t)f[i].size, digest)) reason = "a copy";
            if (reason) {
                drop[i] = true;
                dropped++;
                app_log("exefs: %s left out (%zu bytes, %s)", f[i].name, f[i].size, reason);
            } else {
                kept[nkept].size = (uint64_t)f[i].size;
                memcpy(kept[nkept].sha256, digest, 32);
                nkept++;
                num[i] = next++;
            }
        }
    free(known);
    return dropped;
}

static bool any_subsdk(const StagePfsFile *f, int count) {
    for (int i = 0; i < count; i++)
        if (subsdk_index(f[i].name) >= 0) return true;
    return false;
}

int stage_pfs_strip_injected(StagePfsFile *files, int count, char renamed[][16]) {
    if (!files || count <= 0 || count > STRIP_MAX || !any_subsdk(files, count)) return count;
    bool drop[STRIP_MAX];
    int num[STRIP_MAX];
    if (!strip_plan(files, count, drop, num)) return count;
    int out = 0;
    for (int i = 0; i < count; i++) {
        if (drop[i]) continue;
        int was = subsdk_index(files[i].name);
        files[out] = files[i];
        if (num[i] >= 0 && num[i] != was) {
            snprintf(renamed[out], 16, "subsdk%d", num[i]);
            files[out].name = renamed[out];
        }
        out++;
    }
    return out;
}

int stage_exefs_strip_injected(StageExefs *x) {
    if (!x || x->count <= 0 || x->count > STAGE_MAX_FILES) return 0;
    StagePfsFile f[STAGE_MAX_FILES];
    for (int i = 0; i < x->count; i++) f[i] = (StagePfsFile){x->files[i].name, x->files[i].data, x->files[i].size};
    if (!any_subsdk(f, x->count)) return 0;
    bool drop[STAGE_MAX_FILES];
    int num[STAGE_MAX_FILES];
    int dropped = strip_plan(f, x->count, drop, num);
    if (!dropped) return 0;
    int out = 0;
    for (int i = 0; i < x->count; i++) {
        if (drop[i]) {
            free(x->files[i].data);
            continue;
        }
        int was = subsdk_index(x->files[i].name);
        if (out != i) x->files[out] = x->files[i];
        if (num[i] >= 0 && num[i] != was)
            snprintf(x->files[out].name, sizeof(x->files[out].name), "subsdk%d", num[i]);
        out++;
    }
    memset(&x->files[out], 0, (size_t)(x->count - out) * sizeof(x->files[0]));
    x->count = out;
    return dropped;
}

static const uint8_t HOST_MASKED[32] = {0x3b, 0xc1, 0x52, 0x4a, 0xb3, 0xfe, 0xe8, 0xaa, 0x35, 0x67, 0xb8,
                                        0xae, 0xcc, 0x28, 0x06, 0x91, 0x9d, 0x6e, 0x65, 0xf1, 0x4a, 0xe4,
                                        0xf7, 0x91, 0xb4, 0x8e, 0x4a, 0xd3, 0x74, 0xbf, 0x97, 0x69};
static const uint8_t META_FIELDS[][2] = {{0x0C, 0x0D}, {0x0E, 0x10}, {0x14, 0x18}, {0x1C, 0x20}};

bool host_npdm_valid(const uint8_t *npdm, size_t n) {
    if (n != 1604) return false;
    uint8_t *copy = malloc(n), digest[32];
    if (!copy) return false;
    memcpy(copy, npdm, n);
    for (int i = 0; i < 4; i++) memset(copy + META_FIELDS[i][0], 0, META_FIELDS[i][1] - META_FIELDS[i][0]);
    fsha256(copy, n, digest);
    free(copy);
    return !memcmp(digest, HOST_MASKED, 32);
}

bool stage_npdm(const uint8_t *host, size_t host_size, const uint8_t *game, size_t game_size, uint8_t **out, char *err,
                size_t errn) {
    bool own = host_size == game_size && !memcmp(host, game, host_size);
    if (!own && !host_npdm_valid(host, host_size) && !npdm_acid_signed(host, host_size) &&
        npdm_acid_key_bits(host, host_size) != 3072)
        return fail(err, errn, "The host's NPDM SeedSwap found is not signed by Nintendo.");
    if (game_size < 0x20 || memcmp(game, "META", 4)) return fail(err, errn, "The game's main.npdm is damaged.");
    uint8_t *n = malloc(host_size);
    if (!n) return fail(err, errn, "Not enough memory.");
    memcpy(n, host, host_size);
    for (int i = 0; i < 4; i++)
        memcpy(n + META_FIELDS[i][0], game + META_FIELDS[i][0], META_FIELDS[i][1] - META_FIELDS[i][0]);
    *out = n;
    return true;
}

static int cmp_file(const void *a, const void *b) { return strcmp(((const StagePfsFile *)a)->name, ((const StagePfsFile *)b)->name); }

static size_t pad_of(const StagePfsFile *f, size_t npdm_pad) { return strcmp(f->name, "main.npdm") ? 0 : npdm_pad; }

static size_t pfs0_header(StagePfsFile *f, int n, uint8_t *out, size_t npdm_pad) {
    qsort(f, (size_t)n, sizeof(f[0]), cmp_file);
    size_t names = 0;
    for (int i = 0; i < n; i++) names += strlen(f[i].name) + 1;
    size_t header = 16 + 0x18 * (size_t)n + names;
    if (!out) return header;
    memset(out, 0, header);
    memcpy(out, "PFS0", 4);
    wr32(out + 4, (uint32_t)n);
    wr32(out + 8, (uint32_t)names);
    size_t name_at = 0;
    uint64_t at = 0;
    for (int i = 0; i < n; i++) {
        uint8_t *r = out + 16 + 0x18 * i;
        wr64(r, at);
        wr64(r + 8, f[i].size);
        wr32(r + 16, (uint32_t)name_at);
        memcpy(out + 16 + 0x18 * n + name_at, f[i].name, strlen(f[i].name) + 1);
        name_at += strlen(f[i].name) + 1;
        at += f[i].size + pad_of(&f[i], npdm_pad);
    }
    return header;
}

size_t stage_pfs0_header(StagePfsFile *f, int n, uint8_t *out) { return pfs0_header(f, n, out, 0); }

size_t stage_image_size(size_t unpadded) {
    if (unpadded <= STAGE_EXEFS_PAD) return STAGE_EXEFS_PAD;
    size_t mib = (size_t)1 << 20;
    return (unpadded + mib - 1) / mib * mib + STAGE_EXEFS_ROOM;
}

bool stage_image(const StageExefs *x, const uint8_t *npdm, size_t npdm_size, size_t npdm_pad, uint8_t **image,
                 size_t *unpadded, char *err, size_t errn) {
    StagePfsFile f[STAGE_MAX_FILES + 1];
    int n = 0;
    for (int i = 0; i < x->count; i++) f[n++] = (StagePfsFile){x->files[i].name, x->files[i].data, x->files[i].size};
    f[n++] = (StagePfsFile){"main.npdm", npdm, npdm_size};
    size_t header = pfs0_header(f, n, NULL, npdm_pad), total = header;
    for (int i = 0; i < n; i++) total += f[i].size + pad_of(&f[i], npdm_pad);
    size_t padded = stage_image_size(total);
    if (padded > STAGE_EXEFS_MAX) {
        snprintf(err, errn, "The game's code is %zu bytes, more than the %u MiB a SeedSwap game image can hold.", total,
                 (unsigned)(STAGE_EXEFS_MAX >> 20));
        return false;
    }
    uint8_t *img = calloc(1, padded);
    if (!img) return fail(err, errn, "Not enough memory.");
    pfs0_header(f, n, img, npdm_pad);
    size_t at = header;
    for (int i = 0; i < n; i++) {
        memcpy(img + at, f[i].data, f[i].size);
        at += f[i].size + pad_of(&f[i], npdm_pad);
    }
    *image = img;
    *unpadded = total;
    return true;
}

typedef struct {
    const uint8_t *aci, *acid;
    uint32_t aci_size, acid_size;
    uint32_t acid_hdr;
    const uint8_t *data;
    size_t size;
} Npdm;

static bool npdm_open(const uint8_t *d, size_t n, Npdm *x) {
    if (n < 0x80 || memcmp(d, "META", 4)) return false;
    uint32_t a = rd32(d + 0x70), as = rd32(d + 0x74), b = rd32(d + 0x78), bs = rd32(d + 0x7c);
    if ((uint64_t)a + as > n || (uint64_t)b + bs > n || as < 0x40 || bs < 0x240) return false;
    x->aci = d + a;
    x->aci_size = as;
    x->acid = d + b;
    x->acid_size = bs;
    if (memcmp(x->aci, "ACI0", 4)) return false;
    if (!memcmp(x->acid + 0x200, "ACID", 4)) x->acid_hdr = 0x200;
    else if (bs >= 0x340 && !memcmp(x->acid + 0x300, "ACID", 4)) x->acid_hdr = 0x300;
    else return false;
    return true;
}

static const uint8_t *region(const uint8_t *block, uint32_t block_size, uint32_t at, uint32_t *size) {
    uint32_t off = rd32(block + at), sz = rd32(block + at + 4);
    if ((uint64_t)off + sz > block_size) { *size = 0; return block; }
    *size = sz;
    return block + off;
}

static int cap_id(uint32_t v) {
    int k = 0;
    while (k < 32 && (v >> k & 1)) k++;
    return k;
}

int npdm_fit_acid(uint8_t *npdm, size_t n, char *note, size_t noten) {
    note[0] = 0;
    Npdm x;
    if (!npdm_open(npdm, n, &x)) return -1;
    uint8_t *aci = npdm + (x.aci - npdm);
    uint32_t koff = rd32(aci + 0x30), kn = rd32(aci + 0x34), dn;
    const uint8_t *dk = region(x.acid, x.acid_size, x.acid_hdr + 0x30, &dn);
    if ((uint64_t)koff + kn > x.aci_size) return -1;
    uint8_t *k = aci + koff;
    int changed = 0;
    for (uint32_t i = 0; i + 4 <= kn; i += 4) {
        uint32_t v = rd32(k + i), want = v;
        int id = cap_id(v);
        if (id < 13 || id > 16) continue;
        uint32_t r = 0;
        bool found = false;
        for (uint32_t j = 0; !found && j + 4 <= dn; j += 4)
            if (cap_id(rd32(dk + j)) == id) found = true, r = rd32(dk + j);
        if (!found) want = 0xFFFFFFFFu;
        else if (id == 13 || id == 14) want = r;
        else if (id == 15) {
            uint32_t size = (v >> 16) & 0x3ff, limit = (r >> 16) & 0x3ff;
            if (size > limit) want = (v & ~(0x3ffu << 16)) | limit << 16;
        } else {
            uint32_t flags = (v >> 17) & 7 & (r >> 17) & 7;
            flags &= (uint32_t)-(int32_t)flags;
            want = 0xFFFFu | flags << 17;
        }
        if (want == v) continue;
        char item[64];
        if (id == 14 && want != 0xFFFFFFFFu)
            snprintf(item, sizeof(item), "kernel version %u.%u to %u.%u", v >> 19, (v >> 15) & 0xf, want >> 19,
                     (want >> 15) & 0xf);
        else
            snprintf(item, sizeof(item), "%s %s", id == 13 ? "program type" : id == 14 ? "kernel version"
                     : id == 15 ? "handle table" : "debug flags", want == 0xFFFFFFFFu ? "removed" : "lowered");
        size_t at = strlen(note);
        snprintf(note + at, noten - at, "%s%s", at ? ", " : "", item);
        wr32(k + i, want);
        changed++;
    }
    return changed;
}

int npdm_save_owners(const uint8_t *npdm, size_t n, uint64_t *out, int max) {
    Npdm x;
    if (!npdm_open(npdm, n, &x)) return -1;
    uint32_t fn;
    const uint8_t *f = region(x.aci, x.aci_size, 0x20, &fn);
    if (fn < 0x1c) return fn ? -1 : 0;
    uint32_t so = rd32(f + 0x14), ss = rd32(f + 0x18);
    if (!ss) return 0;
    if (ss < 4 || (uint64_t)so + ss > fn) return -1;
    uint32_t count = rd32(f + so), ids = 4 + ((count + 3) & ~3u);
    if (count > 256 || (uint64_t)ids + 8ull * count > ss) return -1;
    for (uint32_t i = 0; i < count && (int)i < max; i++) out[i] = rd64(f + so + ids + 8 * i);
    return (int)count;
}

static uint64_t fs_flags(const uint8_t *block, uint32_t block_size, uint32_t at) {
    uint32_t n;
    const uint8_t *r = region(block, block_size, at, &n);
    return n >= 12 ? rd64(r + 4) : 0;
}

bool npdm_wants_device_save(const uint8_t *npdm, size_t n) {
    Npdm x;
    if (!npdm_open(npdm, n, &x)) return false;
    return fs_flags(x.aci, x.aci_size, 0x20) >> 18 & 1;
}

typedef struct {
    uint32_t syscalls[8];
    bool thread;
    int lowest, highest, min_core, max_core;
    int handle_table, program_type, debug_flags;
    char kernel_version[12];
    uint32_t other[32];
    int other_count;
} Kcaps;

static void kcaps(const uint8_t *block, uint32_t block_size, uint32_t at, Kcaps *k) {
    memset(k, 0, sizeof(*k));
    k->handle_table = k->program_type = k->debug_flags = -1;
    uint32_t n;
    const uint8_t *r = region(block, block_size, at, &n);
    for (uint32_t i = 0; i + 4 <= n; i += 4) {
        uint32_t v = rd32(r + i);
        int ones = 0;
        while (ones < 32 && (v >> ones & 1)) ones++;
        if (ones == 3) {
            k->thread = true;
            k->lowest = (v >> 4) & 0x3f;
            k->highest = (v >> 10) & 0x3f;
            k->min_core = (v >> 16) & 0xff;
            k->max_core = (v >> 24) & 0xff;
        } else if (ones == 4) {
            uint32_t index = v >> 29, mask = (v >> 5) & 0xffffff;
            for (int b = 0; b < 24; b++)
                if (mask >> b & 1 && index * 24 + b < 256) k->syscalls[(index * 24 + b) / 32] |= 1u << ((index * 24 + b) % 32);
        } else if (ones == 13) k->program_type = (v >> 14) & 7;
        else if (ones == 14) snprintf(k->kernel_version, sizeof(k->kernel_version), "%u.%u", v >> 19, (v >> 15) & 0xf);
        else if (ones == 15) k->handle_table = (v >> 16) & 0x3ff;
        else if (ones == 16) k->debug_flags = (v >> 17) & 7;
        else if (k->other_count < 32) k->other[k->other_count++] = v;
    }
}

static const char *FS_BITS[64] = {
    [0] = "ApplicationInfo", [1] = "BootModeControl", [2] = "Calibration", [3] = "SystemSaveData", [4] = "GameCard",
    [5] = "SaveDataBackUp", [6] = "SaveDataManagement", [7] = "BisAllRaw", [8] = "GameCardRaw",
    [9] = "GameCardPrivate", [10] = "SetTime", [11] = "ContentManager", [12] = "ImageManager", [13] = "CreateSaveData",
    [14] = "SystemSaveDataManagement", [15] = "BisFileSystem", [16] = "SystemUpdate", [17] = "SaveDataMeta",
    [18] = "DeviceSaveData", [19] = "SettingsControl", [20] = "SystemData", [21] = "SdCard", [22] = "宿主",
    [23] = "FillBis", [24] = "CorruptSaveData", [25] = "SaveDataForDebug", [26] = "FormatSdCard", [27] = "GetRightsId",
    [28] = "RegisterExternalKey", [29] = "RegisterUpdatePartition", [30] = "SaveDataTransfer",
    [31] = "DeviceDetection", [32] = "AccessFailureResolution", [33] = "SaveDataTransferVersion2",
    [34] = "RegisterProgramIndexMapInfo", [35] = "CreateOwnSaveData", [36] = "MoveCacheStorage", [62] = "Debug",
    [63] = "FullPermission"};

static bool has_service(const uint8_t *r, uint32_t n, const uint8_t *entry) {
    for (uint32_t at = 0; at < n;) {
        uint32_t len = (r[at] & 7) + 1;
        if (at + 1 + len > n) break;
        if (r[at] == entry[0] && !memcmp(r + at + 1, entry + 1, len)) return true;
        at += 1 + len;
    }
    return false;
}

static int add_line(PolicyLine *out, int n, int max, int level, const char *text) {
    if (n >= max) return n;
    out[n].level = level;
    snprintf(out[n].text, sizeof(out[n].text), "%s", text);
    return n + 1;
}

int stage_policy(const uint8_t *game, size_t game_size, const uint8_t *host, size_t host_size, int device_save,
                 const char *host_name, PolicyLine *out, int max) {
    const char *H = host_name && host_name[0] ? host_name : "该宿主";
    Npdm g, h;
    int n = 0;
    char text[320];
    if (!npdm_open(game, game_size, &g) || !npdm_open(host, host_size, &h))
        return add_line(out, n, max, POLICY_WARNING, "The game's permissions could not be read.");
    bool gaps = false;
    uint32_t gs, hs;
    const uint8_t *gr = region(g.aci, g.aci_size, 0x28, &gs), *hr = region(h.aci, h.aci_size, 0x28, &hs);
    char missing[256] = "";
    bool jit = false;
    for (uint32_t at = 0; at < gs;) {
        uint32_t len = (gr[at] & 7) + 1;
        if (at + 1 + len > gs) break;
        if (!has_service(hr, hs, gr + at)) {
            char name[12];
            snprintf(name, sizeof(name), "%.*s", (int)len, (const char *)gr + at + 1);
            if (!strncmp(name, "jit", 3)) jit = true;
            else if (strlen(missing) + strlen(name) + 3 < sizeof(missing))
                snprintf(missing + strlen(missing), sizeof(missing) - strlen(missing), "%s%s", missing[0] ? ", " : "", name);
        }
        at += 1 + len;
    }
    if (jit) {
        gaps = true;
        snprintf(text, sizeof(text), "The game asks for the JIT service (jit:u), which %s may not use and which Switch 2 "
                 "does not have. It will close at start.", H);
        n = add_line(out, n, max, POLICY_BLOCKER, text);
    }
    if (missing[0]) {
        gaps = true;
        bool answered = game_size > 0x0c && (game[0x0c] & 1) && stand_missing(game, game_size, host, host_size, NULL, 0);
        snprintf(text, sizeof(text), answered ? "The game asks for system services that %s is not allowed to open: %s. "
                 "SeedSwap answers the ones a game can do without with an empty reply, so it can keep running without them."
                 : "The game asks for system services that %s is not allowed to open: %s. Opening them fails; many games "
                 "only use such services optionally and run anyway.", H, missing);
        n = add_line(out, n, max, POLICY_WARNING, text);
    }
    uint64_t host_fs = fs_flags(h.aci, h.aci_size, 0x20) & fs_flags(h.acid, h.acid_size, h.acid_hdr + 0x20);
    uint64_t game_fs = fs_flags(g.aci, g.aci_size, 0x20);
    for (int bit = 0; bit < 64; bit++) {
        if (!((game_fs & ~host_fs) >> bit & 1)) continue;
        gaps = true;
        if (bit == 18) {
            snprintf(text, sizeof(text), "The game declares device save data (a save shared by all users); %s has "
                     "no right to it.%s", H, device_save == 2 ? " The fix applied here redirects it to the account save."
                     : device_save == 1 ? " Its code mounts it (nn::fs::MountDeviceSaveData), and the refused mount "
                     "usually closes the game at start. There is no fix for this game yet."
                     : " Its main program does not mount it directly, so this may not matter.");
            n = add_line(out, n, max, device_save == 2 ? POLICY_NOTE : POLICY_WARNING, text);
        } else {
            char unknown[12];
            snprintf(unknown, sizeof(unknown), "bit%d", bit);
            snprintf(text, sizeof(text), "The game declares the file-system right %s, which %s lacks. A call that "
                     "needs it is refused.", FS_BITS[bit] ? FS_BITS[bit] : unknown, H);
            n = add_line(out, n, max, POLICY_WARNING, text);
        }
    }
    Kcaps gk, hk;
    kcaps(g.aci, g.aci_size, 0x30, &gk);
    kcaps(h.aci, h.aci_size, 0x30, &hk);
    char calls[160] = "";
    bool jit_calls = false;
    for (int s = 0; s < 256; s++)
        if ((gk.syscalls[s / 32] >> (s % 32) & 1) && !(hk.syscalls[s / 32] >> (s % 32) & 1)) {
            if (s == 0x4b || s == 0x4c) jit_calls = true;
            if (strlen(calls) + 32 < sizeof(calls))
                snprintf(calls + strlen(calls), sizeof(calls) - strlen(calls), "%s%#04x%s", calls[0] ? ", " : "", s,
                         s == 0x4b ? " CreateCodeMemory (JIT)" : s == 0x4c ? " ControlCodeMemory (JIT)" : "");
        }
    if (calls[0]) {
        gaps = true;
        snprintf(text, sizeof(text), "The game may use system calls that %s's signed permissions do not include: %s. "
                 "The kernel refuses them%s.", H, calls, jit_calls ? "; a game that needs JIT closes at start" : "");
        n = add_line(out, n, max, jit_calls ? POLICY_BLOCKER : POLICY_WARNING, text);
    }
    if (!(gk.thread && hk.thread && hk.highest <= gk.highest && gk.lowest <= hk.lowest && hk.min_core <= gk.min_core &&
          gk.max_core <= hk.max_core)) {
        gaps = true;
        snprintf(text, sizeof(text), "The game wants thread priorities or CPU cores outside what %s may use. Creating "
                 "such a thread fails.", H);
        n = add_line(out, n, max, POLICY_WARNING, text);
    }
    if (gk.handle_table > (hk.handle_table < 0 ? 0 : hk.handle_table)) {
        gaps = true;
        snprintf(text, sizeof(text), "The game asks for a larger handle table (%d) than %s has (%d); a game that opens "
                 "very many handles could run out.", gk.handle_table, H, hk.handle_table);
        n = add_line(out, n, max, POLICY_WARNING, text);
    }
    if (gk.program_type != hk.program_type || gk.debug_flags != hk.debug_flags) {
        gaps = true;
        snprintf(text, sizeof(text), "The game's kernel settings (program type or debug flags) differ from %s's.", H);
        n = add_line(out, n, max, POLICY_WARNING, text);
    }
    for (int i = 0; i < gk.other_count; i++) {
        bool found = false;
        for (int j = 0; j < hk.other_count; j++) found |= gk.other[i] == hk.other[j];
        if (!found) {
            gaps = true;
            snprintf(text, sizeof(text), "The game declares kernel capabilities (memory maps or interrupts) that %s's do "
                     "not include.", H);
            n = add_line(out, n, max, POLICY_WARNING, text);
            break;
        }
    }
    if (!gaps) {
        snprintf(text, sizeof(text), "Everything the game declares (services, file-system rights, system calls, threads) is "
                 "covered by %s's signed permissions.", H);
        n = add_line(out, n, max, POLICY_OK, text);
    }
    if (strcmp(gk.kernel_version, hk.kernel_version)) {
        snprintf(text, sizeof(text), "The game was built for kernel %s and runs with %s's declared %s (harmless).",
                 gk.kernel_version, H, hk.kernel_version);
        n = add_line(out, n, max, POLICY_NOTE, text);
    }
    uint32_t ggfx = rd32(game + 0x10), hgfx = rd32(host + 0x10);
    if (rd64(g.aci + 0x10) >> 56 == 0x04 && ggfx > hgfx && !NPDM_GFX_RAISABLE(ggfx)) {
        snprintf(text, sizeof(text), "%s has less memory for graphics (%u MiB) than the game was made for (%u MiB). In "
                 "it the game may close when it draws a lot.", H, hgfx >> 20, ggfx >> 20);
        n = add_line(out, n, max, POLICY_WARNING, text);
    }
    return n;
}

typedef struct {
    uint64_t virt, len, phys, upper;
    uint8_t src;
    uint8_t raw;
    uint8_t sparse;
    uint64_t pos;
} Extent;

typedef struct {
    Nca *base, *patch;
    NcaSection bs, ps;
    const uint8_t *fs;
    int levels;
    uint64_t off[6], size[6];
    uint32_t log2[6];
    uint64_t vsize;
    Extent *ext;
    size_t next, cap;
    bool sparse;
    uint8_t *sp_rows;
    uint32_t sp_count;
    uint64_t sp_phys, sp_table, sp_upper;
    bool packed;
    uint64_t pk_off, pk_size;
    uint8_t pk_hdr[16];
    VfsFile *pk_file;
    const uint8_t *table;
    uint64_t table_size, data_size;
    size_t block;
    uint8_t *seen;
    char *err;
    size_t errn;
} Romfs;

static bool push(Romfs *r, Extent e) {
    if (r->next == r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 1024;
        Extent *x = realloc(r->ext, cap * sizeof(Extent));
        if (!x) return false;
        r->ext = x;
        r->cap = cap;
    }
    r->ext[r->next++] = e;
    return true;
}

typedef bool (*TreeRead)(Romfs *r, uint64_t off, void *buf, size_t n);
static bool patch_meta_read(Romfs *r, uint64_t off, void *buf, size_t n) {
    return nca_section_read(r->patch, &r->ps, off, buf, n);
}
static bool sparse_meta_read(Romfs *r, uint64_t off, void *buf, size_t n) {
    return nca_read_ctr(r->base, r->sp_phys + r->sp_table + off, buf, n, r->sp_upper);
}

static bool bucket_tree_from(Romfs *r, TreeRead read, uint64_t table_off, uint64_t table_size, const uint8_t *hdr,
                             size_t entry_size, uint8_t **rows_out, uint32_t *count_out, uint64_t *end_out);
static bool bucket_tree(Romfs *r, uint64_t table_off, uint64_t table_size, const uint8_t *hdr, size_t entry_size,
                        uint8_t **rows_out, uint32_t *count_out, uint64_t *end_out) {
    return bucket_tree_from(r, patch_meta_read, table_off, table_size, hdr, entry_size, rows_out, count_out, end_out);
}
static bool bucket_tree_from(Romfs *r, TreeRead read, uint64_t table_off, uint64_t table_size, const uint8_t *hdr,
                             size_t entry_size, uint8_t **rows_out, uint32_t *count_out, uint64_t *end_out) {
    if (memcmp(hdr, "BKTR", 4)) return fail(r->err, r->errn, "The update's patch tables are damaged (no BKTR header).");
    int32_t count = (int32_t)rd32(hdr + 8);
    if (count <= 0 || count > 10000000) return fail(r->err, r->errn, "The update's patch tables are damaged.");
    uint64_t per_set = (NODE - 0x10) / entry_size, per_node = (NODE - 0x10) / 8;
    uint64_t sets = ((uint64_t)count + per_set - 1) / per_set, l2 = 0;
    if (sets > per_node) {
        l2 = (sets + per_node - 1) / per_node;
        l2 = (sets - (per_node - (l2 - 1)) + per_node - 1) / per_node;
    }
    uint64_t entries_start = table_off + (1 + l2) * NODE;
    if ((1 + l2 + sets) * NODE > table_size) return fail(r->err, r->errn, "The update's patch tables do not fit their area.");
    uint8_t *node = malloc(NODE), *rows = malloc((size_t)count * entry_size);
    if (!node || !rows) {
        free(node);
        free(rows);
        return fail(r->err, r->errn, "Not enough memory.");
    }
    bool ok = read(r, table_off, node, 16) && rd32(node) == 0 && (int32_t)rd32(node + 4) > 0;
    *end_out = ok ? rd64(node + 8) : 0;
    uint32_t got = 0;
    for (uint64_t i = 0; ok && i < sets; i++) {
        ok = read(r, entries_start + i * NODE, node, NODE);
        uint32_t index = rd32(node), n = rd32(node + 4);
        ok = ok && index == i && n > 0 && n <= per_set && got + n <= (uint32_t)count;
        if (ok) {
            memcpy(rows + (size_t)got * entry_size, node + 16, (size_t)n * entry_size);
            got += n;
        }
    }
    free(node);
    if (!ok || got != (uint32_t)count) {
        free(rows);
        return fail(r->err, r->errn, "The update's patch tables do not decrypt or are damaged: the update's ticket or the "
                    "keys file does not fit.");
    }
    *rows_out = rows;
    *count_out = got;
    return true;
}

static const char SPARSE_HOLE[] =
    "This update needs parts of the base game that the cartridge image does not hold: a cartridge that carries an "
    "update keeps only what that update reads. Convert the cartridge image without another update (its own update is "
    "used then), or use a full dump of the base game.";

static bool sparse_load(Romfs *r) {
    const uint8_t *fs = r->bs.fs;
    r->sparse = true;
    int32_t count = (int32_t)rd32(fs + 0x160);
    if (count == 0) return true;
    r->sp_table = rd64(fs + 0x148);
    uint64_t table_size = rd64(fs + 0x150);
    r->sp_phys = rd64(fs + 0x168);
    uint64_t generation = (uint64_t)fs[0x170] | (uint64_t)fs[0x171] << 8;
    r->sp_upper = (r->bs.upper & 0xFFFFFFFF00000000ull) | generation << 16;
    uint64_t end = 0, size = r->bs.end - r->bs.start;
    if (count < 0 || !bucket_tree_from(r, sparse_meta_read, 0, table_size, fs + 0x158, 20, &r->sp_rows, &r->sp_count, &end))
        return fail(r->err, r->errn, "The cartridge's base game is stored sparse, and its map does not decrypt or is "
                    "damaged: the keys file does not fit, or the cartridge image is damaged.");
    bool ok = end == size && rd64(r->sp_rows) == 0;
    for (uint32_t i = 0; ok && i < r->sp_count; i++) {
        const uint8_t *e = r->sp_rows + 20 * (size_t)i;
        uint64_t v = rd64(e), p = rd64(e + 8), stop = i + 1 < r->sp_count ? rd64(e + 20) : size;
        uint32_t storage = rd32(e + 16);
        ok = v < stop && storage <= 1 && (storage || (p + (stop - v) <= r->sp_table && ((p - v) & 15) == 0));
    }
    if (!ok) return fail(r->err, r->errn, "The cartridge's base game is stored sparse, and its map is damaged.");
    return true;
}

static bool push_base(Romfs *r, uint64_t virt, uint64_t len, uint64_t p) {
    if (!r->sparse)
        return push(r, (Extent){virt, len, p, r->bs.upper, 0, 0, 0, 0}) || fail(r->err, r->errn, "Not enough memory.");
    uint64_t size = r->bs.end - r->bs.start;
    while (len) {
        if (!r->sp_count) return fail(r->err, r->errn, SPARSE_HOLE);
        uint32_t lo = 0, hi = r->sp_count;
        while (hi - lo > 1) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (rd64(r->sp_rows + 20 * (size_t)mid) <= p) lo = mid;
            else hi = mid;
        }
        const uint8_t *e = r->sp_rows + 20 * (size_t)lo;
        uint64_t rv = rd64(e), rp = rd64(e + 8), stop = lo + 1 < r->sp_count ? rd64(e + 20) : size;
        if (rd32(e + 16) != 0 || p < rv || p >= stop) return fail(r->err, r->errn, SPARSE_HOLE);
        uint64_t k = stop - p < len ? stop - p : len;
        if (!push(r, (Extent){virt, k, p, r->bs.upper, 0, 0, 1, r->sp_phys + rp + (p - rv)}))
            return fail(r->err, r->errn, "Not enough memory.");
        virt += k;
        p += k;
        len -= k;
    }
    return true;
}

static bool plan(Romfs *r) {
    if (!plain_or_ctr_section(r->base, 0, &r->bs))
        return fail(r->err, r->errn, "The base game's program has no game data (RomFS) section that SeedSwap can read.");
    if (r->patch && !nca_section(r->patch, 0, 4, &r->ps))
        return fail(r->err, r->errn, "The update's program has no patch for the game data (BKTR section).");
    r->fs = r->patch ? r->ps.fs : r->bs.fs;
    if (memcmp(r->fs + 8, "IVFC", 4)) return fail(r->err, r->errn, "The game data has no hash tree (IVFC).");
    uint32_t layers = rd32(r->fs + 0x14);
    if (layers < 2 || layers > 7 || rd32(r->fs + 0x10) > 0x40)
        return fail(r->err, r->errn, "The game data's hash tree has an unexpected shape.");
    r->levels = (int)layers - 1;
    for (int l = 0; l < r->levels; l++) {
        r->off[l] = rd64(r->fs + 0x18 + 0x18 * l);
        r->size[l] = rd64(r->fs + 0x20 + 0x18 * l);
        r->log2[l] = rd32(r->fs + 0x28 + 0x18 * l);
        if (r->log2[l] < 9 || r->log2[l] > 24) return fail(r->err, r->errn, "The game data's hash tree has an unexpected block size.");
    }
    int d = r->levels - 1;
    for (int l = 0; l < d; l++)
        if (r->off[l] + r->size[l] > r->off[d])
            return fail(r->err, r->errn, "The game data's hash tree is laid out in a way SeedSwap does not handle.");
    if (r->off[d] > MAX_HASH_AREA) return fail(r->err, r->errn, "The game data's hash tree is larger than expected.");
    const uint8_t *cfs = r->patch ? r->ps.fs : r->bs.fs;
    r->pk_off = rd64(cfs + 0x178);
    r->pk_size = rd64(cfs + 0x180);
    r->packed = r->pk_off && r->pk_size;
    if (r->packed) {
        memcpy(r->pk_hdr, cfs + 0x188, 16);
        if (memcmp(r->pk_hdr, "BKTR", 4) || r->pk_off > r->size[d] || r->pk_size > r->size[d] - r->pk_off)
            return fail(r->err, r->errn, "The game data's compression table is damaged.");
    }
    if (!memcmp(r->bs.fs + 0x158, "BKTR", 4)) {
        if (!r->patch)
            return fail(r->err, r->errn, "This base game is stored sparse (a cartridge that carries an update keeps only "
                        "what that update reads), so it can only be converted together with an update.");
        if (!sparse_load(r)) return false;
    } else {
        for (int i = 0x148; i < 0x178; i++)
            if (r->bs.fs[i]) return fail(r->err, r->errn, "This game stores its data in a sparse layout that SeedSwap does "
                                         "not read.");
    }
    if (!r->patch) {
        r->vsize = r->bs.end - r->bs.start;
        if (r->off[d] + r->size[d] > r->vsize) return fail(r->err, r->errn, "The game data runs past its section; the dump is damaged.");
        return push_base(r, 0, r->vsize, 0);
    }
    const uint8_t *fs = r->ps.fs;
    for (int i = 0x148; i < 0x178; i++)
        if (fs[i]) return fail(r->err, r->errn, "This update stores its data in a sparse layout that SeedSwap does not "
                               "read.");
    uint8_t *ind = NULL, *ctr = NULL;
    uint32_t nind = 0, nctr = 0;
    uint64_t ctr_end = 0;
    if (!bucket_tree(r, rd64(fs + 0x100), rd64(fs + 0x108), fs + 0x110, 20, &ind, &nind, &r->vsize)) return false;
    if (!bucket_tree(r, rd64(fs + 0x120), rd64(fs + 0x128), fs + 0x130, 16, &ctr, &nctr, &ctr_end)) {
        free(ind);
        return false;
    }
    bool ok = rd64(ind) == 0 && rd64(ctr) == 0 && r->off[d] + r->size[d] <= r->vsize;
    uint64_t base_size = r->bs.end - r->bs.start;
    uint32_t j = 0;
    for (uint32_t i = 0; ok && i < nind; i++) {
        const uint8_t *e = ind + 20 * (size_t)i;
        uint64_t v = rd64(e), p = rd64(e + 8), end = i + 1 < nind ? rd64(ind + 20 * (size_t)(i + 1)) : r->vsize;
        uint32_t storage = rd32(e + 16);
        if (!(v < end) || storage > 1 || p + (end - v) > (storage ? ctr_end : base_size) || (int64_t)p < 0) {
            ok = false;
            break;
        }
        if (storage == 0) {
            if (!push_base(r, v, end - v, p)) {
                free(ind);
                free(ctr);
                return false;
            }
            continue;
        }
        uint64_t at = p, left = end - v, virt = v;
        while (ok && left) {
            while (j + 1 < nctr && rd64(ctr + 16 * (size_t)(j + 1)) <= at) j++;
            while (j > 0 && rd64(ctr + 16 * (size_t)j) > at) j--;
            const uint8_t *c = ctr + 16 * (size_t)j;
            uint64_t c_end = j + 1 < nctr ? rd64(ctr + 16 * (size_t)(j + 1)) : ctr_end;
            if (c_end <= at || c[8] > 1) { ok = false; break; }
            uint64_t k = c_end - at < left ? c_end - at : left;
            uint64_t upper = (r->ps.upper & 0xFFFFFFFF00000000ull) | rd32(c + 12);
            ok = push(r, (Extent){virt, k, at, upper, 1, c[8] == 1, 0, 0});
            at += k;
            virt += k;
            left -= k;
        }
    }
    free(ind);
    free(ctr);
    if (!ok) return fail(r->err, r->errn, "The update's patch tables point outside the game data: the update does not "
                         "belong to this base game, or one of the files is damaged.");
    return true;
}

static int cmp_extent(const void *a, const void *b) {
    const Extent *x = a, *y = b;
    if (x->src != y->src) return x->src < y->src ? -1 : 1;
    return x->phys < y->phys ? -1 : x->phys > y->phys ? 1 : 0;
}

static int cmp_virt(const void *a, const void *b) {
    const Extent *x = a, *y = b;
    return x->virt < y->virt ? -1 : x->virt > y->virt ? 1 : 0;
}

static bool extent_read(Romfs *r, const Extent *e, uint64_t skip, uint8_t *buf, size_t n) {
    if (e->src == 0 && e->sparse)
        return nca_read_ctr_at(r->base, e->pos + skip, r->bs.start + e->phys + skip, buf, n, e->upper);
    if (e->src == 0 && r->bs.encryption == 1) return nca_read_raw(r->base, r->bs.start + e->phys + skip, buf, n);
    if (e->src == 0) return nca_read_ctr(r->base, r->bs.start + e->phys + skip, buf, n, e->upper);
    if (e->raw) return nca_read_raw(r->patch, r->ps.start + e->phys + skip, buf, n);
    return nca_read_ctr(r->patch, r->ps.start + e->phys + skip, buf, n, e->upper);
}

static bool blocks_ok(const uint8_t *table, uint64_t table_size, uint64_t first, const uint8_t *data, size_t size,
                      size_t block) {
    uint8_t digest[32];
    for (size_t at = 0, i = (size_t)first; at < size; at += block, i++) {
        if ((i + 1) * 32 > table_size) return false;
        size_t n = size - at < block ? size - at : block;
        fsha256(data + at, n, digest);
        if (!memcmp(digest, table + 32 * i, 32)) continue;
        if (n == block) return false;
        FastSha256 ctx;
        fsha256_init(&ctx);
        fsha256_update(&ctx, data + at, n);
        static const uint8_t zero[4096];
        for (size_t left = block - n; left;) {
            size_t k = left < sizeof(zero) ? left : sizeof(zero);
            fsha256_update(&ctx, zero, k);
            left -= k;
        }
        fsha256_final(&ctx, digest);
        if (memcmp(digest, table + 32 * i, 32)) return false;
    }
    return true;
}

typedef struct {
    ProgressFn cb;
    uint64_t done, total;
    uint64_t last_ms;
} Progress;

static bool tick(Progress *p, uint64_t add, const char *phase, uint64_t of_done, uint64_t of_total) {
    p->done += add;
    uint64_t now = plat_ms();
    if (!p->cb || (now - p->last_ms < 250 && p->done < p->total)) return true;
    p->last_ms = now;
    char text[160];
    snprintf(text, sizeof(text), "%s: %.2f of %.2f GB", phase, (double)of_done / 1e9, (double)of_total / 1e9);
    return p->cb(p->total ? (float)((double)p->done / (double)p->total) : -1.0f, text);
}

static void mark(uint8_t *bits, uint64_t i) { bits[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static bool marked(const uint8_t *bits, uint64_t i) { return bits[i >> 3] >> (i & 7) & 1; }

static bool piece_ok(const uint8_t *table, uint64_t table_size, uint64_t data_size, size_t block, uint64_t p,
                     const uint8_t *b, size_t k, uint8_t *later) {
    uint64_t q = p + k, nblocks = (data_size + block - 1) / block;
    if (p % block) mark(later, p / block);
    if (q % block && q != data_size) mark(later, q / block);
    uint64_t b0 = (p + block - 1) / block, b1 = q == data_size ? nblocks : q / block;
    if (b1 <= b0) return true;
    uint64_t s = b0 * block, e = b1 * block < data_size ? b1 * block : data_size;
    return blocks_ok(table, table_size, b0, b + (s - p), (size_t)(e - s), block);
}

static bool card_blocks(VfsFile *f, const uint8_t *table, uint64_t table_size, uint64_t data_size, size_t block,
                        const uint8_t *marks, uint8_t *buf, bool header, Progress *pr, RomfsResult *out, bool patched,
                        const char *where, char *err, size_t errn) {
    uint64_t nblocks = (data_size + block - 1) / block, per = CHUNK / block, count = 0, checked = 0;
    for (uint64_t i = 0; i < nblocks; i++) count += marked(marks, i);
    uint64_t bytes = count * block;
    pr->total += bytes;
    for (uint64_t i = 0; i < nblocks;) {
        if (!marked(marks, i)) {
            i++;
            continue;
        }
        uint64_t j = i + 1;
        while (j < nblocks && j - i < per && marked(marks, j)) j++;
        uint64_t at = i * block, end = j * block < data_size ? j * block : data_size;
        size_t k = (size_t)(end - at), got = 0;
        if (vfs_read(f, (int64_t)at, buf, k, &got) != 0 || got != k) {
            snprintf(err, errn, "Reading the game data back from the %s failed (%s).", where, vfs_last_error());
            return false;
        }
        if (at == 0 && header && (k < 8 || rd64(buf) != 0x50))
            return fail(err, errn, "The game data does not start with a RomFS header.");
        if (!blocks_ok(table, table_size, i, buf, k, block)) {
            snprintf(err, errn, "The game data read back from the %s fails its checksum near %.2f GB: the dump or the %s "
                     "is damaged%s.", where, (double)at / 1e9, where,
                     patched ? ", or the update does not fit this base game" : "");
            return false;
        }
        out->card_checked += k;
        checked += k;
        i = j;
        if (!tick(pr, k, where[0] == 'U' ? "Checking the U 盘" : "Checking the SD card", checked, bytes))
            return fail(err, errn, "已停止。");
    }
    return true;
}

bool stage_lz4_block(const uint8_t *src, size_t src_n, uint8_t *dst, size_t dst_n) {
    size_t ip = 0, op = 0;
    while (ip < src_n) {
        uint8_t token = src[ip++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= src_n) return false;
                b = src[ip++];
                lit += b;
            } while (b == 255);
        }
        if (lit > src_n - ip || lit > dst_n - op) return false;
        memcpy(dst + op, src + ip, lit);
        ip += lit;
        op += lit;
        if (ip == src_n) break;
        if (src_n - ip < 2) return false;
        size_t dist = (size_t)src[ip] | (size_t)src[ip + 1] << 8;
        ip += 2;
        if (!dist || dist > op) return false;
        size_t len = token & 15;
        if (len == 15) {
            uint8_t b;
            do {
                if (ip >= src_n) return false;
                b = src[ip++];
                len += b;
            } while (b == 255);
        }
        len += 4;
        if (len > dst_n - op) return false;
        for (size_t i = 0; i < len; i++, op++) dst[op] = dst[op - dist];
    }
    return op == dst_n;
}

enum { PACK_NONE = 0, PACK_ZEROS = 1, PACK_LZ4 = 3 };
#define PACK_ROW 0x18

static bool packed_meta_read(Romfs *r, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read(r->pk_file, (int64_t)off, buf, n, &got) == 0 && got == n;
}

static bool packed_rows(Romfs *r, uint8_t **rows, uint32_t *count, uint64_t *end) {
    if (!bucket_tree_from(r, packed_meta_read, r->pk_off, r->pk_size, r->pk_hdr, PACK_ROW, rows, count, end))
        return fail(r->err, r->errn, "The game data's compression table is damaged.");
    const uint8_t *t = *rows;
    bool ok = *end > 0 && rd64(t) == 0;
    for (uint32_t i = 0; ok && i < *count; i++) {
        const uint8_t *e = t + PACK_ROW * (size_t)i;
        uint64_t v = rd64(e), p = rd64(e + 8), next = i + 1 < *count ? rd64(e + PACK_ROW) : *end;
        uint32_t psize = rd32(e + 0x14);
        uint8_t type = e[0x10];
        if (!(v < next) || p > r->pk_off) ok = false;
        else if (type == PACK_NONE) ok = next - v <= r->pk_off - p;
        else if (type == PACK_LZ4)
            ok = p % 16 == 0 && psize && psize <= r->pk_off - p && psize <= CHUNK && next - v <= CHUNK;
        else if (type != PACK_ZEROS) {
            free(*rows);
            *rows = NULL;
            char text[160];
            snprintf(text, sizeof(text), "The game data uses a kind of compression SeedSwap does not know (type %u).", type);
            return fail(r->err, r->errn, text);
        }
    }
    if (!ok) {
        free(*rows);
        *rows = NULL;
        return fail(r->err, r->errn, "The game data's compression table is damaged.");
    }
    return true;
}

static bool window_ok(Romfs *r, uint64_t win, const uint8_t *data, uint64_t n) {
    uint64_t end = win + n, nblocks = (r->data_size + r->block - 1) / r->block;
    uint64_t i = (win + r->block - 1) / r->block, b1 = end >= r->data_size ? nblocks : end / r->block;
    while (i < b1) {
        if (marked(r->seen, i)) {
            i++;
            continue;
        }
        uint64_t j = i + 1;
        while (j < b1 && !marked(r->seen, j)) j++;
        uint64_t s = i * r->block, e = j * r->block < r->data_size ? j * r->block : r->data_size;
        if (!blocks_ok(r->table, r->table_size, i, data + (s - win), (size_t)(e - s), r->block)) return false;
        for (uint64_t x = i; x < j; x++) mark(r->seen, x);
        i = j;
    }
    return true;
}

static int unpack_put(Wb *w, const uint8_t *ob, size_t held, uint64_t *written) {
    if (*written == 0 && (held < 8 || rd64(ob) != 0x50)) return 1;
    if (held && !wb_put(w, *written, held)) return -1;
    *written += held;
    return 0;
}

static bool unpack(Romfs *r, VfsRoot root, const char *path, Progress *pr, RomfsResult *out) {
    uint8_t *rows = NULL, *in = NULL;
    uint32_t count = 0;
    uint64_t end = 0;
    VfsFile *f = NULL;
    Wb *w = NULL;
    bool ok = false, created = false;
    const char *where = where_of(root);
    if (!packed_rows(r, &rows, &count, &end)) return false;
    in = malloc(CHUNK);
    if (!in) {
        fail(r->err, r->errn, "Not enough memory.");
        goto done;
    }
    int64_t free_now = vfs_free_space(root);
    if (free_now >= 0 && (uint64_t)free_now < end + 64ull * 1024 * 1024) {
        snprintf(r->err, r->errn, "Not enough room on the %s to unpack the game data: it needs %.2f GB, %.2f GB are "
                 "free.", where, (double)end / 1e9, (double)free_now / 1e9);
        goto done;
    }
    pr->total = pr->done + end;
    vfs_delete(root, path);
    if (vfs_create(root, path, (int64_t)end) != 0) {
        snprintf(r->err, r->errn, "SeedSwap could not create a %.2f GB file on the %s (%s).", (double)end / 1e9, where,
                 vfs_last_error());
        goto done;
    }
    created = true;
    f = vfs_open(root, path, true);
    if (!f) {
        snprintf(r->err, r->errn, "SeedSwap could not open %s for writing (%s).", path, vfs_last_error());
        goto done;
    }
    w = root == VFS_USB ? wb_start_inline(wb_vfs_write, f, vfs_last_error, CHUNK)
                        : wb_start(wb_vfs_write, f, vfs_last_error, CHUNK);
    if (!w) {
        fail(r->err, r->errn, "Not enough memory.");
        goto done;
    }
    wb_sample(w, WB_SPOT_EVERY, WB_SPOT_LEN);
    uint64_t t0 = plat_ms();
    FastSha256 whole;
    fsha256_init(&whole);
    uint64_t win = 0, win_n = 0, written = 0;
    size_t held = 0;
    uint8_t *ob = wb_buf(w);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = rows + PACK_ROW * (size_t)i;
        uint64_t v = rd64(e), p = rd64(e + 8), next = i + 1 < count ? rd64(e + PACK_ROW) : end;
        uint8_t type = e[0x10];
        for (uint64_t at = 0; at < next - v;) {
            size_t k = next - v - at < CHUNK ? (size_t)(next - v - at) : CHUNK;
            if (CHUNK - held < k) {
                int put = unpack_put(w, ob, held, &written);
                if (put > 0) goto no_header;
                if (put < 0) goto write_failed;
                held = 0;
                ob = wb_buf(w);
            }
            uint8_t *dst = ob + held;
            if (type == PACK_ZEROS) memset(dst, 0, k);
            else {
                uint64_t from = type == PACK_LZ4 ? p : p + at, n = type == PACK_LZ4 ? rd32(e + 0x14) : k;
                if (from < win || from + n > win + win_n) {
                    win = from / r->block * r->block;
                    if (from + n > win + CHUNK) win = from;
                    win_n = r->pk_off - win < CHUNK ? r->pk_off - win : CHUNK;
                    if (!packed_meta_read(r, win, in, (size_t)win_n)) {
                        snprintf(r->err, r->errn, "Reading the staged game data back from the %s failed (%s).", where,
                                 vfs_last_error());
                        goto done;
                    }
                    if (!window_ok(r, win, in, win_n)) {
                        snprintf(r->err, r->errn, "The game data read back from the %s fails its checksum near "
                                 "%.2f GB: the %s is damaged.", where, (double)win / 1e9, where);
                        goto done;
                    }
                }
                const uint8_t *src = in + (from - win);
                if (type == PACK_NONE) memcpy(dst, src, k);
                else if (!stage_lz4_block(src, (size_t)n, dst, k)) {
                    snprintf(r->err, r->errn, "A compressed block of the game data does not unpack (near %.2f GB): the "
                             "dump is damaged.", (double)v / 1e9);
                    goto done;
                }
            }
            fsha256_update(&whole, dst, k);
            held += k;
            at += k;
            if (!tick(pr, k, "Unpacking the game data", written + held, end)) {
                fail(r->err, r->errn, "已停止。");
                goto done;
            }
        }
    }
    int put = unpack_put(w, ob, held, &written);
    if (put > 0) goto no_header;
    if (put < 0 || !wb_finish(w) || vfs_flush(f) != 0) goto write_failed;
    vfs_close(f);
    f = NULL;
    fsha256_final(&whole, out->sha256);
    out->sha_known = true;
    out->ms += plat_ms() - t0;
    out->wait_ms += wb_wait_ms(w);

    f = vfs_open(root, path, false);
    if (!f || vfs_size(f) != (int64_t)end) {
        snprintf(r->err, r->errn, "The game data file on the %s does not have the size it was written with.", where);
        goto done;
    }
    uint64_t bad = 0;
    int c = wb_check(w, wb_vfs_read, f, &bad);
    if (c < 0) {
        snprintf(r->err, r->errn, "Reading the game data back from the %s failed (%s).", where, vfs_last_error());
        goto done;
    }
    if (c > 0) {
        snprintf(r->err, r->errn, "The game data read back from the %s is not what was written (near %.2f GB): the "
                 "%s is damaged.", where, (double)bad / 1e9, where);
        goto done;
    }
    out->card_checked += (uint64_t)wb_samples(w) * WB_SPOT_LEN;
    out->size = end;
    ok = true;
    goto done;
no_header:
    fail(r->err, r->errn, "The unpacked game data does not start with a RomFS header.");
    goto done;
write_failed:
    snprintf(r->err, r->errn, "Writing to the %s failed (%s).", where, wb_failed(w) ? wb_error(w) : vfs_last_error());
done:
    wb_free(w);
    if (f) vfs_close(f);
    if (!ok && created) vfs_delete(root, path);
    free(rows);
    free(in);
    return ok;
}

bool stage_romfs_packed(Nca *base, Nca *patch) {
    NcaSection s;
    if (!data_section(base, patch, &s)) return false;
    return rd64(s.fs + 0x178) && rd64(s.fs + 0x180);
}

bool stage_romfs_size(Nca *base, Nca *patch, uint64_t *size, char *err, size_t errn) {
    NcaSection s;
    if (!data_section(base, patch, &s) || memcmp(s.fs + 8, "IVFC", 4)) {
        snprintf(err, errn, "The game data section cannot be found.");
        return false;
    }
    uint32_t layers = rd32(s.fs + 0x14);
    if (layers < 2 || layers > 7) {
        snprintf(err, errn, "The game data's hash tree has an unexpected shape.");
        return false;
    }
    *size = rd64(s.fs + 0x20 + 0x18 * (layers - 2));
    return true;
}

bool stage_romfs(VfsRoot root, Nca *base, Nca *patch, const char *path, ProgressFn cb, RomfsResult *out, char *err,
                 size_t errn) {
    memset(out, 0, sizeof(*out));
    Romfs r = {.base = base, .patch = patch, .err = err, .errn = errn};
    uint8_t *hashes = NULL, *buf = NULL, *marks = NULL;
    VfsFile *f = NULL;
    Wb *w = NULL;
    bool ok = false, created = false;
    char packed[300] = "";
    const char *staged = path;
    const char *where = where_of(root);
    if (!plan(&r)) goto done;
    if (r.packed) {
        snprintf(packed, sizeof(packed), "%s.packed", path);
        staged = packed;
    }
    int d = r.levels - 1;
    if (d < 1) {
        fail(err, errn, "The game data's hash tree has only one level.");
        goto done;
    }
    uint64_t data_off = r.off[d], data_size = r.size[d], hash_end = data_off;
    size_t block = (size_t)1 << r.log2[d];
    if (block > CHUNK) {
        fail(err, errn, "The game data uses blocks larger than SeedSwap reads at once.");
        goto done;
    }
    uint64_t nblocks = (data_size + block - 1) / block;
    out->size = data_size;
    out->levels = r.levels;
    out->patched = patch != NULL;
    hashes = malloc(hash_end ? (size_t)hash_end : 1);
    buf = malloc(CHUNK);
    marks = calloc((size_t)(nblocks / 8 + 1), 1);
    if (!hashes || !buf || !marks) {
        fail(err, errn, "Not enough memory.");
        goto done;
    }
    bool compressed = base->ncz || (patch && patch->ncz);
    qsort(r.ext, r.next, sizeof(Extent), compressed ? cmp_extent : cmp_virt);
    Progress pr = {.cb = cb, .total = hash_end + data_size + (r.packed ? data_size : 0)};

    for (size_t i = 0; i < r.next; i++) {
        const Extent *e = &r.ext[i];
        if (e->virt >= hash_end) continue;
        uint64_t len = e->virt + e->len > hash_end ? hash_end - e->virt : e->len;
        for (uint64_t at = 0; at < len;) {
            size_t k = len - at < CHUNK ? (size_t)(len - at) : CHUNK;
            if (!extent_read(&r, e, at, hashes + e->virt + at, k)) {
                fail(err, errn, "The game data could not be read; the dump is cut short or damaged.");
                goto done;
            }
            at += k;
            if (!tick(&pr, k, "Reading the hash tree", pr.done, hash_end)) {
                fail(err, errn, "已停止。");
                goto done;
            }
        }
    }
    const uint8_t *master = r.fs + 0xc8;
    uint32_t master_size = rd32(r.fs + 0x10);
    uint8_t digest[32];
    fsha256(hashes + r.off[0], (size_t)r.size[0], digest);
    bool chain = !memcmp(digest, master, 32) ||
                 blocks_ok(master, master_size, 0, hashes + r.off[0], (size_t)r.size[0], (size_t)1 << r.log2[0]);
    for (int l = 1; chain && l < d; l++)
        chain = blocks_ok(hashes + r.off[l - 1], r.size[l - 1], 0, hashes + r.off[l], (size_t)r.size[l], (size_t)1 << r.log2[l]);
    if (!chain) {
        fail(err, errn, patch ? "The update does not fit this base game: after combining the two, the game data's hash "
                                "tree is wrong. The update was made for another base dump (another region or revision), "
                                "or one of the two files is damaged, or a ticket does not fit."
                              : "The game data fails its own checksums: the dump is damaged, or its ticket and the keys "
                                "file do not fit. Dump or download it again.");
        goto done;
    }
    const uint8_t *table = hashes + r.off[d - 1];
    uint64_t table_size = r.size[d - 1];

    vfs_delete(root, staged);
    if (vfs_create(root, staged, (int64_t)data_size) != 0) {
        snprintf(err, errn, "SeedSwap could not create a %.2f GB file on the %s (%s).", (double)data_size / 1e9, where,
                 vfs_last_error());
        goto done;
    }
    created = true;
    f = vfs_open(root, staged, true);
    if (!f) {
        snprintf(err, errn, "SeedSwap could not open %s for writing (%s).", staged, vfs_last_error());
        goto done;
    }
    /* A FAT volume is not re-entrant and the package is being read from the same
     * drive, so nothing here may write from a second thread. */
    w = root == VFS_USB ? wb_start_inline(wb_vfs_write, f, vfs_last_error, CHUNK)
                        : wb_start(wb_vfs_write, f, vfs_last_error, CHUNK);
    if (!w) {
        fail(err, errn, "Not enough memory.");
        goto done;
    }
    out->threaded = wb_threaded(w);
    uint64_t t0 = plat_ms(), copied = 0, sha_next = 0;
    FastSha256 whole;
    fsha256_init(&whole);
    for (size_t i = 0; i < r.next; i++) {
        const Extent *e = &r.ext[i];
        uint64_t from = e->virt < data_off ? data_off : e->virt;
        uint64_t to = e->virt + e->len < data_off + data_size ? e->virt + e->len : data_off + data_size;
        if (from >= to) continue;
        for (uint64_t at = from; at < to;) {
            uint64_t p = at - data_off;
            size_t k = CHUNK - (size_t)(p % block);
            if (to - at < k) k = (size_t)(to - at);
            uint8_t *b = wb_buf(w);
            if (!extent_read(&r, e, at - e->virt, b, k)) {
                fail(err, errn, "The game data could not be read; the dump is cut short or damaged.");
                goto done;
            }
            if (!piece_ok(table, table_size, data_size, block, p, b, k, marks)) {
                snprintf(err, errn, "The game data fails its checksum near %.2f GB: %s", (double)p / 1e9,
                         patch ? "the update does not fit this base game, or one of the two files is damaged."
                               : "the dump is damaged. Dump or download it again.");
                goto done;
            }
            if (p == sha_next) {
                fsha256_update(&whole, b, k);
                sha_next += k;
            } else sha_next = UINT64_MAX;
            if (!wb_put(w, p, k)) {
                snprintf(err, errn, "Writing to the %s failed (%s).", where, wb_error(w));
                goto done;
            }
            if (e->src == 0) out->from_base += k;
            else out->from_patch += k;
            at += k;
            copied += k;
            if (!tick(&pr, k, "Copying the game data", copied, data_size)) {
                fail(err, errn, "已停止。");
                goto done;
            }
        }
    }
    if (!wb_finish(w) || vfs_flush(f) != 0) {
        snprintf(err, errn, "Writing to the %s failed (%s).", where, wb_failed(w) ? wb_error(w) : vfs_last_error());
        goto done;
    }
    vfs_close(f);
    f = NULL;
    out->ms = plat_ms() - t0;
    out->wait_ms = wb_wait_ms(w);
    if (!r.packed && sha_next == data_size) {
        fsha256_final(&whole, out->sha256);
        out->sha_known = true;
    }

    f = vfs_open(root, staged, false);
    if (!f || vfs_size(f) != (int64_t)data_size) {
        snprintf(err, errn, "The game data file on the %s does not have the size it was written with.", where);
        goto done;
    }
    for (uint64_t m = 0; m < data_size; m += WB_SPOT_EVERY) mark(marks, m / block);
    if (nblocks) mark(marks, nblocks - 1);
    if (copied != data_size) {
        app_log("romfs: the pieces cover %llu of %llu bytes; all of it is read back", (unsigned long long)copied,
                (unsigned long long)data_size);
        memset(marks, 0xff, (size_t)(nblocks / 8 + 1));
    }
    if (r.packed)
        for (uint64_t at = r.pk_off / block * block; at < r.pk_off + r.pk_size && at < data_size; at += block)
            mark(marks, at / block);
    if (!card_blocks(f, table, table_size, data_size, block, marks, buf, !r.packed, &pr, out, patch != NULL, where, err, errn))
        goto done;

    if (r.packed) {
        r.pk_file = f;
        f = NULL;
        r.table = table;
        r.table_size = table_size;
        r.data_size = data_size;
        r.block = block;
        r.seen = marks;
        bool unpacked = unpack(&r, root, path, &pr, out);
        vfs_close(r.pk_file);
        vfs_delete(root, packed);
        if (!unpacked) goto done;
        out->packed = true;
        out->packed_size = data_size;
    }
    out->restarts = (base->ncz ? ncz_restarts(base->ncz) : 0) + (patch && patch->ncz ? ncz_restarts(patch->ncz) : 0);
    ok = true;
done:
    wb_free(w);
    if (f) vfs_close(f);
    if (!ok && created) vfs_delete(root, staged);
    free(hashes);
    free(buf);
    free(marks);
    free(r.ext);
    free(r.sp_rows);
    return ok;
}
