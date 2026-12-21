// SPDX-License-Identifier: GPL-2.0-only
#include "dlc_game.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "aoc.h"
#include "compat/nsofile.h"
#include "compat_game.h"
#include "crypto.h"
#include "dlcpkg.h"
#include "dumpcheck.h"
#include "nup.h"
#include "stage.h"

#define CHUNK (1024 * 1024)
#define HEADER_MAX 0x8000

static const struct { uint64_t id; const char *name; } KNOWN[] = {
    {0x0100152000023001ull, "Booster Course Pass"},
    {0x01007EF00011F003ull, "Switch 2 Edition upgrade"},
    {0x0100F2C0115B7001ull, "Switch 2 Edition upgrade"},
    {0x0100F43008C45001ull, "Switch 2 Edition upgrade"},
};

const char *dlc_known_name(uint64_t title_id) {
    for (size_t i = 0; i < sizeof(KNOWN) / sizeof(*KNOWN); i++)
        if (KNOWN[i].id == title_id) return KNOWN[i].name;
    return "";
}

static int vfs_cb(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) != 0 || got != n;
}

static bool read_at(VfsFile *f, int64_t off, void *buf, size_t n) { return vfs_cb(f, (uint64_t)off, buf, n) == 0; }

static void hexs(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static bool unhex(const char *s, uint8_t *out, size_t n) {
    if (strlen(s) < 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return false;
        out[i] = (uint8_t)v;
    }
    return true;
}

static void ini_set(char **text, const char *key, const char *value) {
    const char *t = *text ? *text : "";
    size_t kl = strlen(key), cap = strlen(t) + (value ? strlen(value) : 0) + kl + 4;
    char *out = malloc(cap), *o = out;
    if (!out) return;
    bool done = false;
    for (const char *line = t; *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        bool match = len > kl && !strncmp(line, key, kl) && line[kl] == '=';
        if (!match) {
            memcpy(o, line, len);
            o += len;
            *o++ = '\n';
        } else if (value && !done) {
            o += sprintf(o, "%s=%s\n", key, value);
            done = true;
        }
        line += len + (nl ? 1 : 0);
    }
    if (value && !done) o += sprintf(o, "%s=%s\n", key, value);
    *o = 0;
    free(*text);
    *text = out;
}

static bool exists(const char *path, int64_t *size) {
    bool dir = false;
    int64_t s = 0;
    bool ok = vfs_stat(VFS_SD, path, &dir, &s) == 0 && !dir;
    if (size) *size = s;
    return ok;
}

typedef struct {
    uint8_t header[HEADER_MAX];
    size_t header_size;
    Pfs0Entry entries[64];
    int count;
    int64_t size;
} Image;

static bool load_entry(VfsFile *f, const Image *x, const char *name, uint8_t **data, size_t *size, int *index) {
    for (int i = 0; i < x->count; i++)
        if (!strcmp(x->entries[i].name, name)) {
            *size = (size_t)x->entries[i].size;
            *data = malloc(*size ? *size : 1);
            *index = i;
            return *data && read_at(f, (int64_t)x->entries[i].offset, *data, *size);
        }
    return false;
}

static bool has_text(const uint8_t *buf, size_t n, const char *text) {
    size_t k = strlen(text);
    for (size_t i = 0; i + k <= n; i++)
        if (buf[i] == (uint8_t)text[0] && !memcmp(buf + i, text, k)) return true;
    return false;
}

static int romfs_nros_mount(VfsFile *rf, const uint8_t header[0x50]) {
    uint64_t h[10];
    memcpy(h, header, sizeof(h));
    if (!rf || h[0] != 0x50 || !h[8] || h[8] > (64u << 20)) return -1;
    uint8_t *fm = malloc((size_t)h[8]), *strtab = NULL;
    int verdict = -1, nros = 0;
    if (!fm || !read_at(rf, (int64_t)h[7], fm, (size_t)h[8])) goto out;
    verdict = 0;
    for (size_t pos = 0; pos + 0x20 <= h[8] && verdict == 0;) {
        uint64_t off, size;
        uint32_t nl;
        memcpy(&off, fm + pos + 8, 8);
        memcpy(&size, fm + pos + 16, 8);
        memcpy(&nl, fm + pos + 28, 4);
        if (pos + 0x20 + nl > h[8]) break;
        const char *name = (const char *)fm + pos + 0x20;
        pos += 0x20 + ((nl + 3) & ~3u);
        if (nl < 4 || strncasecmp(name + nl - 4, ".nro", 4) || size < 0x80) continue;
        nros++;
        uint64_t base = h[9] + off;
        uint8_t hdr[0x80], mod0[8], dyn[0x1000];
        int32_t rel;
        uint32_t m0;
        if (!read_at(rf, (int64_t)base, hdr, sizeof(hdr)) || memcmp(hdr + 0x10, "NRO0", 4)) continue;
        memcpy(&m0, hdr + 4, 4);
        if (m0 + 8 > size || !read_at(rf, (int64_t)(base + m0), mod0, 8)) continue;
        memcpy(&rel, mod0 + 4, 4);
        int64_t d = (int64_t)m0 + rel;
        uint64_t seg_end = 0;
        for (int s = 0; s < 3; s++) {
            uint32_t seg_off, seg_size;
            memcpy(&seg_off, hdr + 0x20 + 8 * s, 4);
            memcpy(&seg_size, hdr + 0x24 + 8 * s, 4);
            if (d >= 0 && (uint64_t)d >= seg_off && (uint64_t)d < (uint64_t)seg_off + seg_size)
                seg_end = (uint64_t)seg_off + seg_size;
        }
        if (seg_end > size) seg_end = size;
        if (d < 0 || (uint64_t)d + 16 > seg_end) continue;
        uint64_t str_at = 0, str_size = 0;
        bool ended = false, unread = false;
        for (uint64_t at = (uint64_t)d; !ended && at + 16 <= seg_end; at += sizeof(dyn)) {
            size_t dn = seg_end - at < sizeof(dyn) ? (size_t)(seg_end - at) & ~(size_t)15 : sizeof(dyn);
            if (!read_at(rf, (int64_t)(base + at), dyn, dn)) { unread = true; break; }
            for (size_t i = 0; i + 16 <= dn; i += 16) {
                uint64_t tag, val;
                memcpy(&tag, dyn + i, 8);
                memcpy(&val, dyn + i + 8, 8);
                if (!tag) { ended = true; break; }
                if (tag == 5 && !str_at) str_at = val;
                if (tag == 10 && !str_size) str_size = val;
            }
        }
        if (unread || !ended || !str_at || !str_size || str_size > (4u << 20) || str_at + str_size > size) continue;
        uint8_t *t = realloc(strtab, (size_t)str_size);
        if (!t) { verdict = -1; break; }
        strtab = t;
        if (!read_at(rf, (int64_t)(base + str_at), strtab, (size_t)str_size)) { verdict = -1; break; }
        if (has_text(strtab, (size_t)str_size, "MountAddOnContent")) verdict = 1;
    }
    if (verdict == 0 && !nros) verdict = -2;
out:
    free(strtab);
    free(fm);
    return verdict;
}

static int load_code(uint8_t *data, size_t size, NsoImage *nso, char *why, size_t whyn) {
    int r = nso_load(data, size, nso, why, whyn);
    if (r && strstr(why, "too large") && size >= 0x100) {
        memset(data + 0x3c, 0, 4);
        r = nso_load(data, size, nso, why, whyn);
    }
    return r;
}

static int image_mounts_add_ons(const char *exefs, VfsFile *rf, const uint8_t romfs_header[0x50]) {
    Image *x = calloc(1, sizeof(Image));
    VfsFile *f = vfs_open(VFS_SD, exefs, false);
    int verdict = -1, modules = 0;
    bool loads = false;
    if (!x || !f) goto out;
    x->size = vfs_size(f);
    size_t want = x->size < HEADER_MAX ? (size_t)x->size : HEADER_MAX;
    if (x->size < 0x10 || !read_at(f, 0, x->header, want) ||
        (x->count = pfs0_parse(x->header, want, (uint64_t)x->size, x->entries, 64, &x->header_size)) < 0)
        goto out;
    verdict = 0;
    for (int i = 0; i < x->count && verdict == 0; i++) {
        const char *n = x->entries[i].name;
        if (!strcmp(n, "sdk") || !strcmp(n, "rtld")) continue;
        uint8_t *data = NULL;
        size_t size = 0;
        int index;
        NsoImage nso = {0};
        char why[100];
        if (!load_entry(f, x, n, &data, &size, &index)) verdict = -1;
        else if (size >= 4 && !memcmp(data, "NSO0", 4)) {
            if (load_code(data, size, &nso, why, sizeof(why))) verdict = -1;
            else {
                modules++;
                if (aoc_module_mounts(&nso)) verdict = 1;
                if (aoc_module_loads(&nso)) loads = true;
            }
        }
        nso_free(&nso);
        free(data);
    }
    if (verdict == 0 && !modules) verdict = -1;
    if (verdict == 0 && loads) {
        int r = romfs_nros_mount(rf, romfs_header);
        if (r != -2) verdict = r;
    }
out:
    if (f) vfs_close(f);
    free(x);
    return verdict;
}

static bool patch_image(const char *src, const char *part, const int *indices, int count, uint8_t digest[32],
                        int64_t *out_size_p, DlcResult *res, ProgressFn cb, float from, float to, char *err,
                        size_t errn) {
    bool ok = false;
    Image *x = calloc(1, sizeof(Image));
    VfsFile *f = vfs_open(VFS_SD, src, false), *o = NULL;
    uint8_t *main_file = NULL, *sdk_file = NULL, *new_sdk = NULL, *buf = NULL;
    size_t main_size = 0, sdk_size = 0, new_size = 0;
    int mi = -1, si = -1;
    NsoImage main_nso = {0}, sdk_nso = {0};
    char why[200];
    if (!x || !f) { snprintf(err, errn, "%s could not be opened.", src); goto out; }
    x->size = vfs_size(f);
    size_t want = x->size < HEADER_MAX ? (size_t)x->size : HEADER_MAX;
    if (x->size < 0x10 || !read_at(f, 0, x->header, want) ||
        (x->count = pfs0_parse(x->header, want, (uint64_t)x->size, x->entries, 64, &x->header_size)) < 0 ||
        !load_entry(f, x, "main", &main_file, &main_size, &mi) || !load_entry(f, x, "sdk", &sdk_file, &sdk_size, &si)) {
        snprintf(err, errn, "%s is not a game image SeedSwap can read (no main or sdk).", src);
        goto out;
    }
    if (cb) cb(from + 0.1f * (to - from), "Reading the game's code…");
    if (load_code(main_file, main_size, &main_nso, why, sizeof(why)) || nso_load(sdk_file, sdk_size, &sdk_nso, why, sizeof(why))) {
        snprintf(err, errn, "The game's code could not be loaded: %s", why);
        goto out;
    }
    AocSites s;
    if (!aoc_locate(&sdk_nso, &main_nso, &s, err, errn)) goto out;
    int changed = aoc_apply(&sdk_nso, &s, indices, count, err, errn);
    if (changed < 0) goto out;
    if (cb) cb(from + 0.3f * (to - from), "Checking the new code in the interpreter…");
    if (!aoc_check(&sdk_nso, &s, indices, count, why, sizeof(why))) {
        snprintf(err, errn, "The new sdk code does not behave as intended: %s Nothing was changed.", why);
        goto out;
    }
    res->changed = changed;
    snprintf(res->mount_name, sizeof(res->mount_name), "%s", s.mount_name);
    if (nso_build(&sdk_nso, 1, &new_sdk, &new_size)) { snprintf(err, errn, "The new sdk could not be built."); goto out; }
    {
        NsoImage back = {0};
        bool same = !nso_load(new_sdk, new_size, &back, why, sizeof(why)) && back.size[0] == sdk_nso.size[0] &&
                    !memcmp(back.image, sdk_nso.image, back.image_size < sdk_nso.image_size ? back.image_size : sdk_nso.image_size);
        nso_free(&back);
        if (!same) { snprintf(err, errn, "The rebuilt sdk does not read back as intended."); goto out; }
    }
    Pfs0Entry entries[64];
    uint64_t total = x->header_size;
    for (int i = 0; i < x->count; i++) {
        entries[i] = x->entries[i];
        if (i == si) entries[i].size = new_size;
        total += entries[i].size;
    }
    int64_t out_size = x->size;
    if (total > (uint64_t)x->size) {
        if (total > STAGE_EXEFS_MAX || stage_image_size((size_t)total) > STAGE_EXEFS_MAX) {
            snprintf(err, errn, "The changed game no longer fits in a SeedSwap image (%llu bytes).",
                     (unsigned long long)total);
            goto out;
        }
        out_size = (int64_t)stage_image_size((size_t)total);
    }
    buf = malloc(CHUNK);
    vfs_delete(VFS_SD, part);
    o = buf && vfs_create(VFS_SD, part, out_size) == 0 ? vfs_open(VFS_SD, part, true) : NULL;
    if (!o) { snprintf(err, errn, "%s could not be created: %s", part, vfs_last_error()); goto out; }
    Sha256 ctx;
    sha256_init(&ctx);
    size_t hs = pfs0_header(x->header, entries, x->count, buf);
    bool w = vfs_write(o, 0, buf, hs) == 0;
    sha256_update(&ctx, buf, hs);
    int64_t at = (int64_t)hs;
    for (int i = 0; w && i < x->count; i++) {
        for (uint64_t done = 0; w && done < entries[i].size;) {
            size_t n = entries[i].size - done > CHUNK ? CHUNK : (size_t)(entries[i].size - done);
            const uint8_t *data = buf;
            if (i == si) data = new_sdk + done;
            else w = read_at(f, (int64_t)(x->entries[i].offset + done), buf, n);
            w = w && vfs_write(o, at, data, n) == 0;
            sha256_update(&ctx, data, n);
            at += (int64_t)n;
            done += n;
        }
    }
    memset(buf, 0, CHUNK);
    while (w && at < out_size) {
        size_t n = out_size - at > CHUNK ? CHUNK : (size_t)(out_size - at);
        w = vfs_write(o, at, buf, n) == 0;
        sha256_update(&ctx, buf, n);
        at += (int64_t)n;
        if (cb) cb(from + (0.4f + 0.3f * (float)at / (float)out_size) * (to - from), "Writing the new game image…");
    }
    w = w && vfs_flush(o) == 0;
    vfs_close(o);
    o = NULL;
    sha256_final(&ctx, digest);
    if (!w) { snprintf(err, errn, "Writing %s failed: %s", part, vfs_last_error()); goto out; }
    {
        VfsFile *r = vfs_open(VFS_SD, part, false);
        uint8_t back[32];
        sha256_init(&ctx);
        bool rb = r && vfs_size(r) == out_size;
        for (int64_t p = 0; rb && p < out_size;) {
            size_t n = out_size - p > CHUNK ? CHUNK : (size_t)(out_size - p);
            rb = read_at(r, p, buf, n);
            sha256_update(&ctx, buf, n);
            p += (int64_t)n;
            if (cb) cb(from + (0.7f + 0.3f * (float)p / (float)out_size) * (to - from), "Reading it back…");
        }
        sha256_final(&ctx, back);
        if (r) vfs_close(r);
        if (!rb || memcmp(back, digest, 32)) { snprintf(err, errn, "%s did not read back from the SD card as written.", part); goto out; }
    }
    if (out_size_p) *out_size_p = out_size;
    ok = true;
out:
    if (!ok) vfs_delete(VFS_SD, part);
    if (o) vfs_close(o);
    if (f) vfs_close(f);
    nso_free(&main_nso);
    nso_free(&sdk_nso);
    free(main_file);
    free(sdk_file);
    free(new_sdk);
    free(buf);
    free(x);
    return ok;
}

typedef struct {
    int index;
    uint64_t title_id;
    uint8_t *image;
    size_t size;
    uint64_t at;
    char name[16];
    int is_signed;
    char label[40];
} Built;

static bool id_listed(const char *list, uint64_t id) {
    char want[20];
    snprintf(want, sizeof(want), "%016llx", (unsigned long long)id);
    for (const char *p = list; (p = strstr(p, want)); p += 16)
        if ((p == list || p[-1] == ',') && (p[16] == 0 || p[16] == ',')) return true;
    return false;
}

static DlcVerdict judge_new(const DlcPackage *pkg, const char *label, const Built *built, int nbuilt,
                            const char *const *siblings, int nsiblings, const char *nsp_path, const char *keys,
                            char *msg, size_t msgn) {
    DlcPack me = {label, pkg->image, pkg->image ? pkg->image_size : 0, pkg->is_signed ? 1 : 0};
    if (pkg->is_signed || pkg->from_nup) { msg[0] = 0; return DLC_OK; }
    if (pkg->stream) {
        snprintf(msg, msgn, "%s isn't signed by Nintendo, and it is too big to check here. Use an original dump of it.",
                 label);
        return DLC_REFUSE;
    }
    DlcPack *others = malloc(((size_t)nbuilt + 8) * sizeof(DlcPack));
    DlcPackage read[8];
    int n = 0, nread = 0;
    if (!others) {
        snprintf(msg, msgn, "Not enough memory.");
        return DLC_REFUSE;
    }
    for (int i = 0; i < nbuilt; i++)
        others[n++] = (DlcPack){built[i].label, built[i].image, built[i].image ? built[i].size : 0, built[i].is_signed};
    for (int i = 0; i < nsiblings && nread < 8; i++) {
        if (!siblings[i] || !strcmp(siblings[i], nsp_path)) continue;
        VfsFile *f = vfs_open(VFS_SD, siblings[i], false);
        if (!f) continue;
        char e[200];
        DlcPackage *p = &read[nread];
        bool ok = dlcpkg_read(vfs_cb, f, (uint64_t)vfs_size(f), keys, p, e, sizeof(e));
        vfs_close(f);
        if (!ok) continue;
        if (p->application_id != pkg->application_id || p->title_id == pkg->title_id) { dlcpkg_free(p); continue; }
        others[n++] = (DlcPack){"another pack", p->image, p->image ? p->image_size : 0, p->is_signed ? 1 : 0};
        nread++;
    }
    DlcVerdict v = dlc_judge(&me, others, n, msg, msgn);
    for (int i = 0; i < nread; i++) dlcpkg_free(&read[i]);
    free(others);
    return v;
}

static int count_ids(const char *list) {
    int n = 1;
    for (const char *p = list; p && *p; p++) n += *p == ',';
    return n;
}

static int parse_ids(const char *list, uint64_t *ids, int max) {
    int n = 0;
    for (const char *p = list; p && *p && n < max;) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        ids[n++] = strtoull(p, NULL, 16);
        p = strchr(p, ',');
    }
    return n;
}

static bool sha_region(VfsFile *f, int64_t off, int64_t size, uint8_t out[32], ProgressFn cb, const char *name,
                       float from, float to, bool *cancelled) {
    uint8_t *buf = malloc(CHUNK);
    FastSha256 ctx;
    fsha256_init(&ctx);
    bool ok = buf != NULL;
    int64_t next_cb = 0;
    for (int64_t p = 0; ok && p < size;) {
        size_t n = size - p > CHUNK ? CHUNK : (size_t)(size - p);
        ok = read_at(f, off + p, buf, n);
        if (ok) fsha256_update(&ctx, buf, n);
        p += (int64_t)n;
        if (ok && cb && (p >= next_cb || p == size)) {
            next_cb = p + (16ll << 20);
            char text[160];
            snprintf(text, sizeof(text), "Checking %s (%lld of %lld MB)…",
                     name && name[0] ? name : "add-on content", (long long)(p >> 20), (long long)(size >> 20));
            float frac = from + (to - from) * (float)((double)p / (double)(size ? size : 1));
            if (!cb(frac, text)) {
                if (cancelled) *cancelled = true;
                ok = false;
                break;
            }
        }
    }
    fsha256_final(&ctx, out);
    free(buf);
    return ok;
}

typedef struct {
    const char *path;
    DlcPackage pkg;
    Nup *nup;
    const NupTitle *nup_title;
    bool owns_nup;
    int index;
    char name[96], file[16];
    bool take;
    uint8_t sha[32];
} NewPack;

static bool nup_pack_fill(Nup *n, const NupTitle *t, NewPack *p, char *err, size_t errn) {
    uint64_t image = 0, low = t ? t->title_id & 0xFFFull : 0;
    if (!t || low == 0 || low == 0x800 || t->title_id < 0x1000) {
        snprintf(err, errn, "The .nup's ID %016llx isn't an add-on's.", (unsigned long long)(t ? t->title_id : 0));
        return false;
    }
    if (!nup_romfs_size(n, t, &image, err, errn)) return false;
    memset(&p->pkg, 0, sizeof(p->pkg));
    p->pkg.title_id = t->title_id;
    p->pkg.application_id = (t->title_id & ~0xFFFull) - 0x1000;
    p->pkg.version = t->version;
    p->pkg.image_size = (size_t)image;
    p->pkg.from_nup = true;
    snprintf(p->pkg.data_nca, sizeof(p->pkg.data_nca), "romfs");
    p->nup = n;
    p->nup_title = t;
    return true;
}

static bool grow_packs(NewPack **np, int *cap, int need) {
    if (need <= *cap) return true;
    int next = *cap ? *cap * 2 : 8;
    while (next < need) next *= 2;
    NewPack *grown = realloc(*np, (size_t)next * sizeof(NewPack));
    if (!grown) return false;
    memset(grown + *cap, 0, (size_t)(next - *cap) * sizeof(NewPack));
    *np = grown;
    *cap = next;
    return true;
}

static bool is_nup_file(VfsFile *f) {
    uint8_t h[4];
    return read_at(f, 0, h, 4) && nup_is_header(h, 4);
}

static void skip_note(DlcResult *out, const char *text) {
    size_t at = strlen(out->skipped);
    if (at + 8 < sizeof(out->skipped)) snprintf(out->skipped + at, sizeof(out->skipped) - at, "%s%s", at ? " " : "", text);
    app_log("DLC: left out: %s", text);
}

static int rf_write(void *user, uint64_t off, const void *buf, size_t n) {
    return vfs_write((VfsFile *)user, (int64_t)off, buf, n);
}

static bool zero_fill(VfsFile *f, int64_t from, int64_t to) {
    static const uint8_t zero[16];
    while (from < to) {
        size_t n = to - from > 16 ? 16 : (size_t)(to - from);
        if (vfs_write(f, from, zero, n) != 0) return false;
        from += (int64_t)n;
    }
    return true;
}

typedef struct {
    ProgressFn cb;
    const char *name;
    float from, to;
} Copying;

static bool copy_progress(void *user, uint64_t done, uint64_t total) {
    Copying *c = user;
    if (!c->cb) return true;
    char text[160];
    snprintf(text, sizeof(text), "Copying %s (%llu of %llu MB)…", c->name, (unsigned long long)(done >> 20),
             (unsigned long long)(total >> 20));
    return c->cb(c->from + (c->to - c->from) * (float)((double)done / (double)(total ? total : 1)), text);
}

bool dlc_for_game(uint64_t dlc_app_id, uint64_t game_id) {
    if (dlc_app_id == (game_id & ~0xFFFull)) return true;
    return (game_id >> 56) == 0x04 && (dlc_app_id >> 56) == 0x01 &&
           (dlc_app_id & 0x00FFFFFFFFFFF000ull) == (game_id & 0x00FFFFFFFFFFF000ull);
}

bool dlc_same_id(uint64_t a, uint64_t b, uint64_t game_id) {
    if (a == b) return true;
    uint8_t ha = (uint8_t)(a >> 56), hb = (uint8_t)(b >> 56);
    return (game_id >> 56) == 0x04 && ((ha == 0x04 && hb == 0x01) || (ha == 0x01 && hb == 0x04)) &&
           (a & 0x00FFFFFFFFFFFFFFull) == (b & 0x00FFFFFFFFFFFFFFull);
}

static bool dlc_add_set(const char *const *paths, int npaths, bool strict, const char *keys_path, const char *folder,
                        const char *game_dir, uint64_t program_id, int64_t version_code, const char *const *siblings,
                        int nsiblings, ProgressFn cb, Nup *stream_nup, DlcStreamFn stream_fn, void *stream_user,
                        DlcResult *out, char *err, size_t errn) {
    memset(out, 0, sizeof(*out));
    bool ok = false, header_written = false;
    char *keys = NULL, *ini = NULL, *list = NULL, *signed_list = NULL, *ids_text = NULL, *signed_ids = NULL;
    NewPack *np = NULL;
    int np_cap = 0, npacks = 0;
    Built *built = NULL;
    uint64_t *ids = NULL, *final_ids = NULL;
    int *indices = NULL;
    RomfsNewFile *files = NULL;
    int nbuilt = 0, nnew = 0;
    RomfsPlan plan = {0};
    VfsFile *rf = NULL;
    const uint64_t base_id = (program_id & ~0xFFFull) + 0x1000;
    char exefs[300], romfs[300], ini_path[300], part[300], nocompat[300], nocompat_part[300], kept[300], hex[200];
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    snprintf(romfs, sizeof(romfs), "%s/romfs.bin", folder);
    snprintf(ini_path, sizeof(ini_path), "%s/game.ini", game_dir);
    snprintf(part, sizeof(part), "%s/exefs.nsp.part", folder);
    snprintf(nocompat, sizeof(nocompat), "%s/" COMPAT_ORIGINAL, game_dir);
    snprintf(nocompat_part, sizeof(nocompat_part), "%s/" COMPAT_ORIGINAL ".part", game_dir);
    snprintf(kept, sizeof(kept), "%s/" DLC_KEPT_IMAGE, game_dir);
    uint8_t old_header[0x50], base_header[0x50];
    if (npaths < 1 || !grow_packs(&np, &np_cap, npaths)) {
        snprintf(err, errn, npaths < 1 ? "No add-on content was given." : "Not enough memory.");
        goto out;
    }

    if (cb) cb(0.01f, "Reading the add-on content…");
    keys = keys_read(keys_path);
    if (!keys) {
        bool all_nup = true;
        for (int k = 0; k < npaths; k++) all_nup &= nup_is_name(paths[k]);
        if (!all_nup) { snprintf(err, errn, "The keys file %s could not be read.", keys_path); goto out; }
        keys = strdup("");
    }
    ini = read_text(VFS_SD, ini_path, GAME_INI_MAX);
    if (!ini) ini = strdup("");
    char base_hex[200] = "", probe[2];
    bool signed_known = ini && ini_get(ini, "dlc_signed", probe, sizeof(probe));
    list = ini ? ini_dup(ini, "dlc") : NULL;
    signed_list = ini ? ini_dup(ini, "dlc_signed") : NULL;
    int id_room = list ? count_ids(list) : 0;
    ids = malloc(((size_t)id_room + 1) * sizeof(*ids));
    built = calloc((size_t)id_room + 1, sizeof(*built));
    if (!ini || !list || !signed_list || !ids || !built) {
        snprintf(err, errn, "Not enough memory.");
        goto out;
    }
    int nids = parse_ids(list, ids, id_room);
    for (int k = 0; k < npaths; k++) {
        const char *base = strrchr(paths[k], '/');
        const char *short_name = base ? base + 1 : paths[k];
        if (cb && npaths > 1) cb(0.01f + 0.02f * (float)k / (float)npaths, "Reading the add-on content…");
        VfsFile *nf = stream_nup ? NULL : vfs_open(VFS_SD, paths[k], false);
        if (!stream_nup && !nf) {
            char e[400];
            snprintf(e, sizeof(e), "%s could not be opened.", paths[k]);
            if (strict) { snprintf(err, errn, "%s", e); goto out; }
            skip_note(out, e);
            continue;
        }
        bool is_nup = stream_nup != NULL || is_nup_file(nf);
        Nup *nup = stream_nup;
        int sub_count = 1;
        char open_err[400] = "";
        if (is_nup) {
            char e2[300];
            nup = stream_nup ? stream_nup : nup_open(vfs_cb, nf, (uint64_t)vfs_size(nf), e2, sizeof(e2));
            if (!nup) {
                if (strict) snprintf(open_err, sizeof(open_err), "%s", e2);
                else snprintf(open_err, sizeof(open_err), "%s: %s", short_name, e2);
            } else {
                sub_count = nup_addon_count(nup);
                if (!sub_count) {
                    if (!stream_nup) nup_close(nup);
                    nup = NULL;
                    if (strict) snprintf(open_err, sizeof(open_err), "This .nup holds a game, not DLC.");
                    else snprintf(open_err, sizeof(open_err), "%s: This .nup holds a game, not DLC.", short_name);
                }
            }
        }
        if (open_err[0]) {
            if (nf) vfs_close(nf);
            if (strict) { snprintf(err, errn, "%s", open_err); goto out; }
            skip_note(out, open_err);
            continue;
        }
        for (int a = 0; a < sub_count; a++) {
            if (!grow_packs(&np, &np_cap, npacks + 1)) {
                if (nup && a == 0 && !stream_nup) nup_close(nup);
                if (nf) vfs_close(nf);
                snprintf(err, errn, "Not enough memory.");
                goto out;
            }
            int idx = npacks++;
            NewPack *p = &np[idx];
            p->path = paths[k];
            snprintf(p->name, sizeof(p->name), "%s", short_name);
            if (nup) {
                p->nup = nup;
                p->owns_nup = !stream_nup && (a == 0);
            }
            char e[400] = "", why[300] = "";
            bool read_ok = nup ? nup_pack_fill(nup, nup_addon(nup, a), p, why, sizeof(why))
                               : dlcpkg_read(vfs_cb, nf, (uint64_t)vfs_size(nf), keys, &p->pkg, why, sizeof(why));
            if (!read_ok) {
                if (strict) snprintf(e, sizeof(e), "%s", why);
                else snprintf(e, sizeof(e), "%s: %s", p->name, why);
            }
            if (!e[0]) {
                DlcPackage *pkg = &p->pkg;
                p->index = (int)((int64_t)pkg->title_id - (int64_t)(pkg->application_id + 0x1000));
                const char *known = dlc_known_name(pkg->title_id);
                if (known[0]) snprintf(p->name, sizeof(p->name), "%s", known);
                else snprintf(p->name, sizeof(p->name), "add-on content %d", p->index);
                if (strict && sub_count == 1) {
                    snprintf(out->title_id, sizeof(out->title_id), "%016llx", (unsigned long long)pkg->title_id);
                    out->index = p->index;
                    out->version = pkg->version;
                    out->required_version = pkg->required_version;
                    snprintf(out->name, sizeof(out->name), "%s", p->name);
                }
                bool twice = false;
                for (int j = 0; j < idx; j++)
                    if (np[j].take && dlc_same_id(np[j].pkg.title_id, pkg->title_id, program_id)) twice = true;
                bool in = false;
                for (int i = 0; i < nids; i++)
                    if (dlc_same_id(ids[i], pkg->title_id, program_id)) in = true;
                if (!dlc_for_game(pkg->application_id, program_id))
                    snprintf(e, sizeof(e), "This add-on content is for the game %016llx, not for this one (%016llx).",
                             (unsigned long long)pkg->application_id, (unsigned long long)program_id);
                else if (p->index < 0 || p->index > AOC_MAX_INDEX)
                    snprintf(e, sizeof(e), "The add-on content's ID %016llx is not one of this game's add-on content IDs.",
                             (unsigned long long)pkg->title_id);
                else if (version_code >= 0 && pkg->required_version > version_code)
                    snprintf(e, sizeof(e), "%s needs version %u or later of the game; the library holds version %lld. "
                             "Update the game first (prepare_game.py with the update, or the console converter once it "
                             "handles updates).", p->name, pkg->required_version, (long long)version_code);
                else if (in) snprintf(e, sizeof(e), "%s is already built into this game.", p->name);
                else if (twice) snprintf(e, sizeof(e), "%s is on the card twice; it goes in once.", p->name);
            }
            if (e[0]) {
                if (strict) { if (nf) vfs_close(nf); snprintf(err, errn, "%s", e); goto out; }
                skip_note(out, e);
                continue;
            }
            p->take = true;
            nnew++;
        }
        if (nf) vfs_close(nf);
    }
    if (!nnew) {
        snprintf(err, errn, "None of them could be added. %s", out->skipped);
        goto out;
    }
    rf = vfs_open(VFS_SD, romfs, true);
    int64_t romfs_size = rf ? vfs_size(rf) : -1;
    if (stream_nup && !nids) {
        uint64_t logical = 0;
        char le[200];
        if (!nup_romfs_size(stream_nup, nup_newest(stream_nup), &logical, le, sizeof(le))) {
            snprintf(err, errn, "The streamed base RomFS size could not be calculated: %s", le);
            goto out;
        }
        romfs_size = (int64_t)logical;
    }
    if (!rf || romfs_size < 0x50 || !read_at(rf, 0, old_header, 0x50)) {
        snprintf(err, errn, "The game's romfs.bin could not be opened for writing: %s", vfs_last_error());
        goto out;
    }
    memcpy(base_header, old_header, 0x50);
    if (nids) {
        if (!ini_get(ini, "romfs_base_header", base_hex, sizeof(base_hex)) || !unhex(base_hex, base_header, 0x50)) {
            snprintf(err, errn, "game.ini does not record romfs.bin's header from before its add-on content, so another one "
                     "cannot be added here. Add them together on the PC (prepare_game.py).");
            goto out;
        }
        for (int i = 0; i < nids; i++) {
            Built *b = &built[nbuilt];
            memset(b, 0, sizeof(*b));
            const uint64_t id_base = (ids[i] & 0xFF00000000000000ull) | (base_id & 0x00FFFFFFFFFFFFFFull);
            b->index = (int)((int64_t)ids[i] - (int64_t)id_base);
            b->title_id = ids[i];
            aoc_image_name(b->index, b->name);
            char path[64];
            snprintf(path, sizeof(path), "/" AOC_DIRECTORY "/%s", b->name);
            uint64_t at = 0, len = 0;
            bool found = romfs_find(vfs_cb, rf, old_header, path, &at, &len);
            if (found && len > DLCPKG_MAX_IMAGE) b->at = at;
            else if (!found || !(b->image = malloc(len ? (size_t)len : 1)) ||
                     !read_at(rf, (int64_t)at, b->image, (size_t)len)) {
                free(b->image);
                b->image = NULL;
                snprintf(err, errn, "The add-on content already built in (%s) could not be read back from romfs.bin.", path);
                goto out;
            }
            b->size = (size_t)len;
            b->is_signed = signed_known ? id_listed(signed_list, ids[i]) : -1;
            const char *kn = dlc_known_name(ids[i]);
            if (kn[0]) snprintf(b->label, sizeof(b->label), "%s", kn);
            else snprintf(b->label, sizeof(b->label), "add-on content %d", b->index);
            nbuilt++;
        }
    }
    {
        if (cb) cb(0.03f, "Checking that the dumps are originals…");
        int mounts = -2, warned = 0;
        char first_warning[sizeof(out->warning)] = "";
        for (int k = 0; k < npacks; k++) {
            NewPack *p = &np[k];
            if (!p->take) continue;
            char msg[sizeof(out->warning)];
            DlcVerdict v = judge_new(&p->pkg, p->name, built, nbuilt, siblings, nsiblings, p->path, keys, msg,
                                     sizeof(msg));
            if (v == DLC_REFUSE && mounts == -2) mounts = image_mounts_add_ons(exefs, rf, old_header);
            if (v == DLC_REFUSE && mounts == 0) {
                app_log("DLC: let in, as this game never opens add-on files; the dump check said: %s", msg);
                snprintf(msg, sizeof(msg), "%s isn't signed by Nintendo. This game never opens add-on files, so it "
                         "was added anyway.", p->name);
                v = DLC_WARN;
            }
            if (v == DLC_REFUSE) {
                if (strict) { snprintf(err, errn, "%s", msg); goto out; }
                skip_note(out, msg);
                p->take = false;
                nnew--;
                continue;
            }
            if (v == DLC_WARN) {
                if (!warned++) snprintf(first_warning, sizeof(first_warning), "%s", msg);
                app_log("DLC: %s", msg);
            }
        }
        if (warned == 1) snprintf(out->warning, sizeof(out->warning), "%s", first_warning);
        else if (warned > 1)
            snprintf(out->warning, sizeof(out->warning), "%d of them aren't signed by Nintendo, so they may be rebuilt "
                     "dumps. If the game crashes, remove the DLC again.", warned);
        if (!nnew) {
            snprintf(err, errn, "None of them could be added. %s", out->skipped);
            goto out;
        }
    }
    memset(keys, 0, strlen(keys));
    out->first = nids == 0;
    out->added = nnew;
    if (!strict || npacks > 1) {
        for (int k = 0; k < npacks; k++)
            if (np[k].take) {
                if (nnew == 1) snprintf(out->name, sizeof(out->name), "%s", np[k].name);
                snprintf(out->title_id, sizeof(out->title_id), "%016llx", (unsigned long long)np[k].pkg.title_id);
                out->index = np[k].index;
                out->version = np[k].pkg.version;
                out->required_version = np[k].pkg.required_version;
                break;
            }
        if (nnew > 1) snprintf(out->name, sizeof(out->name), "%d add-ons", nnew);
    }
    indices = malloc(((size_t)nbuilt + (size_t)nnew + 1) * sizeof(*indices));
    final_ids = malloc(((size_t)nbuilt + (size_t)nnew + 1) * sizeof(*final_ids));
    files = malloc(((size_t)nbuilt + (size_t)nnew + 1) * sizeof(*files));
    ids_text = calloc(1, 17 * ((size_t)nbuilt + (size_t)nnew) + 1);
    signed_ids = calloc(1, 17 * ((size_t)nbuilt + (size_t)nnew) + 1);
    if (!indices || !final_ids || !files || !ids_text || !signed_ids) {
        snprintf(err, errn, "Not enough memory.");
        goto out;
    }
    for (int i = 0; i < nbuilt; i++) {
        indices[i] = built[i].index;
        final_ids[i] = built[i].title_id;
        files[i] = (RomfsNewFile){built[i].name, built[i].image, built[i].size, built[i].at};
    }
    int count = nbuilt;
    for (int k = 0; k < npacks; k++) {
        if (!np[k].take) continue;
        aoc_image_name(np[k].index, np[k].file);
        indices[count] = np[k].index;
        final_ids[count] = np[k].pkg.title_id;
        files[count++] = (RomfsNewFile){np[k].file, np[k].pkg.image, np[k].pkg.image_size, 0};
    }
    for (int i = 1; i < count; i++)
        for (int j = i; j > 0 && indices[j] < indices[j - 1]; j--) {
            int t = indices[j]; indices[j] = indices[j - 1]; indices[j - 1] = t;
            uint64_t tid = final_ids[j]; final_ids[j] = final_ids[j - 1]; final_ids[j - 1] = tid;
            RomfsNewFile tf = files[j]; files[j] = files[j - 1]; files[j - 1] = tf;
        }

    if (!romfs_plan(vfs_cb, rf, base_header, (uint64_t)romfs_size, AOC_DIRECTORY, files, count, &plan, err, errn)) goto out;
    out->tail_bytes = (int64_t)(plan.tail_size + plan.streamed);
    int64_t free_space = vfs_free_space(VFS_SD);
    if (free_space >= 0 && free_space < out->tail_bytes + 2 * 33 * 1024 * 1024 + 16 * 1024 * 1024) {
        snprintf(err, errn, "Not enough free space on the SD card (needs about %lld MB).",
                 (long long)((out->tail_bytes + 82 * 1024 * 1024) >> 20));
        goto out;
    }

    uint8_t digest[32], digest_nc[32];
    int64_t new_exefs_size = 0;
    if (!patch_image(exefs, part, indices, count, digest, &new_exefs_size, out, cb, 0.05f, 0.45f, err, errn)) goto out;
    bool have_nocompat = exists(nocompat, NULL);
    if (have_nocompat &&
        !patch_image(nocompat, nocompat_part, indices, count, digest_nc, NULL, out, cb, 0.45f, 0.8f, err, errn)) {
        vfs_delete(VFS_SD, part);
        goto out;
    }

    if (stream_fn && !stream_fn(&plan, files, count, rf, stream_user, err, errn)) goto undo;
    if (stream_fn) header_written = true;
    if (cb) cb(0.82f, "Appending the add-on content to romfs.bin…");
    if (!stream_fn) {
        uint8_t want[32], got[32], head[0x50];
        bool w = true;
        int64_t cursor = romfs_size;
        for (int i = 0; w && i < count; i++) {
            if (files[i].data || files[i].at) continue;
            int k = 0;
            while (k < npacks && !(np[k].take && !strcmp(np[k].file, files[i].name))) k++;
            if (k == npacks || (!np[k].pkg.stream && !np[k].nup)) {
                snprintf(err, errn, "Internal error: %s has no data.", files[i].name);
                goto undo;
            }
            w = zero_fill(rf, cursor, (int64_t)plan.file_offset[i]);
            VfsFile *src = w ? vfs_open(VFS_SD, np[k].path, false) : NULL;
            Copying cp = {cb, np[k].name, 0.82f, 0.88f};
            if (src && np[k].nup) {
                nup_set_reader(np[k].nup, vfs_cb, src);
                w = nup_romfs_write(np[k].nup, np[k].nup_title, rf_write, rf, plan.file_offset[i], np[k].sha,
                                    copy_progress, &cp, err, errn);
                nup_set_reader(np[k].nup, vfs_cb, NULL);
            } else
                w = src && dlcpkg_copy(&np[k].pkg, vfs_cb, src, rf_write, rf, plan.file_offset[i], np[k].sha,
                                       copy_progress, &cp, err, errn);
            if (src) vfs_close(src);
            if (!w) {
                if (!src) snprintf(err, errn, "%s could not be opened again.", np[k].path);
                goto undo;
            }
            cursor = (int64_t)(plan.file_offset[i] + files[i].size);
            app_log("DLC: %s: %lld bytes copied from its dump into romfs.bin", np[k].name, (long long)files[i].size);
        }
        w = zero_fill(rf, cursor, (int64_t)plan.tail_at) &&
            vfs_write(rf, (int64_t)plan.tail_at, plan.tail, plan.tail_size) == 0 && vfs_flush(rf) == 0;
        sha256(plan.tail, plan.tail_size, want);
        w = w && vfs_size(rf) == (int64_t)plan.new_size &&
            sha_region(rf, (int64_t)plan.tail_at, (int64_t)plan.tail_size, got, NULL, NULL, 0.0f, 0.0f, NULL) &&
            !memcmp(want, got, 32);
        if (!w) {
            snprintf(err, errn, "The add-on content could not be appended to romfs.bin (or did not read back); the game "
                     "is unchanged.");
            goto undo;
        }
        if (cb) cb(0.89f, "Pointing romfs.bin at the new file tables…");
        header_written = true;
        w = vfs_write(rf, 8, plan.new_header + 8, 0x48) == 0 && vfs_flush(rf) == 0 && read_at(rf, 0, head, 0x50) &&
            !memcmp(head, plan.new_header, 0x50);
        uint64_t verify_total = 0, verify_done = 0;
        for (int i = 0; i < count; i++)
            if (!files[i].data && !files[i].at) verify_total += files[i].size;
        bool cancelled = false;
        for (int i = 0; w && i < count; i++) {
            char path[64];
            snprintf(path, sizeof(path), "/" AOC_DIRECTORY "/%s", files[i].name);
            uint64_t at = 0, len = 0;
            uint8_t *back = NULL;
            w = romfs_find(vfs_cb, rf, plan.new_header, path, &at, &len) && len == files[i].size &&
                at == plan.file_offset[i];
            if (w && files[i].data)
                w = (back = malloc(len ? (size_t)len : 1)) && read_at(rf, (int64_t)at, back, (size_t)len) &&
                    !memcmp(back, files[i].data, (size_t)len);
            else if (w && !files[i].at) {
                int k = 0;
                while (k < npacks && !(np[k].take && !strcmp(np[k].file, files[i].name))) k++;
                float f0 = 0.89f + 0.07f * (float)((double)verify_done / (double)(verify_total ? verify_total : 1));
                float f1 = 0.89f + 0.07f * (float)((double)(verify_done + len) / (double)(verify_total ? verify_total : 1));
                w = k < npacks &&
                    sha_region(rf, (int64_t)at, (int64_t)len, got, cb, np[k].name, f0, f1, &cancelled) &&
                    !memcmp(got, np[k].sha, 32);
                verify_done += len;
            }
            free(back);
        }
        w = w && romfs_count_files(vfs_cb, rf, plan.new_header) == romfs_count_files(vfs_cb, rf, base_header) + count;
        if (!w) {
            if (cancelled) snprintf(err, errn, "已停止。");
            else snprintf(err, errn, "romfs.bin does not read back as intended after the header was rewritten; the old "
                          "header was put back and the game is unchanged.");
            goto undo;
        }
    }

    if (cb) cb(0.97f, "Putting the new game image in place…");
    {
        char old_key[17] = "", new_key[17] = "";
        compat_image_key(exefs, old_key);
        mkdirs(VFS_SD, game_dir);
        bool moved = out->first && !exists(kept, NULL) ? vfs_rename(VFS_SD, exefs, kept) == 0 : vfs_delete(VFS_SD, exefs) == 0;
        if (!moved || vfs_rename(VFS_SD, part, exefs) != 0) {
            if (!exists(exefs, NULL) && out->first) vfs_rename(VFS_SD, kept, exefs);
            snprintf(err, errn, "The new game image could not be moved into place.");
            goto undo;
        }
        if (have_nocompat) {
            char kept_nc[300];
            snprintf(kept_nc, sizeof(kept_nc), "%s/exefs-nocompat-nodlc.nsp", game_dir);
            if (out->first && !exists(kept_nc, NULL)) vfs_rename(VFS_SD, nocompat, kept_nc);
            else vfs_delete(VFS_SD, nocompat);
            vfs_rename(VFS_SD, nocompat_part, nocompat);
        }
        if (out->first) {
            static const char *RECORDS[][2] = {{"compat.ini", "compat-nodlc.ini"}, {"compat.json", "compat-nodlc.json"}};
            for (int i = 0; i < 2; i++) {
                char from[300], to[300];
                snprintf(from, sizeof(from), "%s/%s", game_dir, RECORDS[i][0]);
                snprintf(to, sizeof(to), "%s/%s", game_dir, RECORDS[i][1]);
                char *t = exists(to, NULL) ? NULL : read_text(VFS_SD, from, 64 * 1024);
                if (t) write_text(VFS_SD, to, t);
                free(t);
            }
        }
        if (compat_image_key(exefs, new_key) && old_key[0]) compat_rekey(game_dir, old_key, new_key);
    }

    {
        char names[DLC_NAMES_TEXT] = "", v[64];
        size_t text_n = 17 * (size_t)count + 1, ids_at = 0, signed_at = 0;
        bool names_full = false;
        for (int i = 0; i < count; i++) {
            uint64_t id = final_ids[i];
            const char *n = dlc_known_name(id);
            char fallback[40], item[160];
            snprintf(fallback, sizeof(fallback), "add-on content %d", indices[i]);
            ids_at += (size_t)snprintf(ids_text + ids_at, text_n - ids_at, "%s%016llx", i ? "," : "",
                                       (unsigned long long)id);
            if (names_full) continue;
            size_t at = strlen(names);
            snprintf(item, sizeof(item), "%s%s", i ? ", " : "", n[0] ? n : fallback);
            if (at + strlen(item) + 24 >= sizeof(names)) {
                snprintf(names + at, sizeof(names) - at, " and %d more", count - i);
                names_full = true;
            } else snprintf(names + at, sizeof(names) - at, "%s", item);
        }
        ini_set(&ini, "dlc", ids_text);
        ini_set(&ini, "dlc_names", names);
        for (int i = 0; i < count; i++) {
            uint64_t id = final_ids[i];
            int fresh = -1;
            for (int k = 0; k < npacks; k++)
                if (np[k].take && np[k].pkg.title_id == id) fresh = k;
            bool s = fresh >= 0 ? np[fresh].pkg.is_signed : signed_known && id_listed(signed_list, id);
            if (s)
                signed_at += (size_t)snprintf(signed_ids + signed_at, text_n - signed_at, "%s%016llx",
                                              signed_at ? "," : "", (unsigned long long)id);
        }
        if (signed_known || nids == 0) ini_set(&ini, "dlc_signed", signed_ids);
        snprintf(v, sizeof(v), "%lld", (long long)plan.new_size);
        ini_set(&ini, "romfs_size", v);
        if (new_exefs_size > 0) {
            snprintf(v, sizeof(v), "%lld", (long long)new_exefs_size);
            ini_set(&ini, "exefs_size", v);
        }
        char have[200] = "";
        if (!ini_get(ini, "romfs_base_header", have, sizeof(have)) || !have[0]) {
            hexs(old_header, 0x50, hex);
            ini_set(&ini, "romfs_base_header", hex);
            snprintf(v, sizeof(v), "%lld", (long long)romfs_size);
            ini_set(&ini, "romfs_base_size", v);
        }
        ini_set(&ini, "romfs_sha256", NULL);
        hexs(digest, 32, hex);
        ini_set(&ini, "exefs_sha256", hex);
        if (!write_text(VFS_SD, ini_path, ini)) app_log("DLC: game.ini could not be written");
    }
    if (nnew == 1)
        app_log("DLC: %s (%s, number %d) built into %016llx: %d sdk instructions, mount \"%s\", %lld bytes appended to romfs.bin",
                out->name, out->title_id, out->index, (unsigned long long)program_id, out->changed, out->mount_name,
                (long long)out->tail_bytes);
    else
        app_log("DLC: %d add-ons built into %016llx together (%d in all): %d sdk instructions, mount \"%s\", %lld bytes appended to "
                "romfs.bin", nnew, (unsigned long long)program_id, count, out->changed, out->mount_name,
                (long long)out->tail_bytes);
    if (cb) cb(1.f, "Done");
    ok = true;
    goto out;

undo:
    if (header_written && rf) {
        vfs_write(rf, 8, old_header + 8, 0x48);
        vfs_flush(rf);
    }
    vfs_delete(VFS_SD, part);
    vfs_delete(VFS_SD, nocompat_part);
out:
    if (rf) vfs_close(rf);
    for (int i = 0; built && i < nbuilt; i++) free(built[i].image);
    free(built);
    free(ids);
    free(list);
    free(signed_list);
    free(indices);
    free(final_ids);
    free(files);
    free(ids_text);
    free(signed_ids);
    romfs_plan_free(&plan);
    for (int k = 0; np && k < npacks; k++) {
        dlcpkg_free(&np[k].pkg);
        if (np[k].owns_nup) nup_close(np[k].nup);
    }
    free(np);
    if (keys) {
        memset(keys, 0, strlen(keys));
        free(keys);
    }
    free(ini);
    if (!ok) app_log("DLC: not built in: %s", err);
    return ok;
}

bool dlc_add(const char *nsp_path, const char *keys_path, const char *folder, const char *game_dir, uint64_t program_id,
             int64_t version_code, const char *const *siblings, int nsiblings, ProgressFn cb, DlcResult *out, char *err,
             size_t errn) {
    return dlc_add_set(&nsp_path, 1, true, keys_path, folder, game_dir, program_id, version_code, siblings, nsiblings, cb,
                       NULL, NULL, NULL, out, err, errn);
}

bool dlc_add_many(const char *const *nsp_paths, int npaths, const char *keys_path, const char *folder,
                  const char *game_dir, uint64_t program_id, int64_t version_code, const char *const *siblings,
                  int nsiblings, ProgressFn cb, DlcResult *out, char *err, size_t errn) {
    return dlc_add_set(nsp_paths, npaths, false, keys_path, folder, game_dir, program_id, version_code, siblings,
                       nsiblings, cb, NULL, NULL, NULL, out, err, errn);
}

bool dlc_add_many_stream(const char *const *nsp_paths, int npaths, const char *keys_path, const char *folder,
                         const char *game_dir, uint64_t program_id, int64_t version_code, const char *const *siblings,
                         int nsiblings, ProgressFn cb, Nup *stream_nup, DlcStreamFn stream_fn, void *stream_user,
                         DlcResult *out, char *err, size_t errn) {
    return dlc_add_set(nsp_paths, npaths, false, keys_path, folder, game_dir, program_id, version_code, siblings,
                       nsiblings, cb, stream_nup, stream_fn, stream_user, out, err, errn);
}

bool dlc_patch_exefs_only(const char *exefs_path, const int *indices, int count,
                          ProgressFn cb, char *err, size_t errn) {
    if (!exefs_path || count <= 0) return true;
    char part[320];
    snprintf(part, sizeof(part), "%s.aocpart", exefs_path);
    uint8_t digest[32];
    int64_t out_size = 0;
    DlcResult res = {0};
    if (!patch_image(exefs_path, part, indices, count, digest, &out_size, &res, cb, 0.0f, 1.0f, err, errn)) {
        vfs_delete(VFS_SD, part);
        return false;
    }
    vfs_delete(VFS_SD, exefs_path);
    if (vfs_rename(VFS_SD, part, exefs_path) != 0) {
        snprintf(err, errn, "%s could not be replaced (%s).", exefs_path, vfs_last_error());
        vfs_delete(VFS_SD, part);
        return false;
    }
    return true;
}

bool dlc_none(const char *folder, const char *game_dir, bool *done, char *err, size_t errn) {
    *done = false;
    char exefs[300], part[300], nocompat[300], nocompat_part[300], kept[300], kept_nc[300], ini_path[300], aside[300];
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    snprintf(part, sizeof(part), "%s/exefs.nsp.part", folder);
    snprintf(aside, sizeof(aside), "%s/exefs.nsp.undo", folder);
    snprintf(nocompat, sizeof(nocompat), "%s/" COMPAT_ORIGINAL, game_dir);
    snprintf(nocompat_part, sizeof(nocompat_part), "%s/" COMPAT_ORIGINAL ".part", game_dir);
    snprintf(kept, sizeof(kept), "%s/" DLC_KEPT_IMAGE, game_dir);
    snprintf(kept_nc, sizeof(kept_nc), "%s/exefs-nocompat-nodlc.nsp", game_dir);
    snprintf(ini_path, sizeof(ini_path), "%s/game.ini", game_dir);
    char *ini = read_text(VFS_SD, ini_path, GAME_INI_MAX), list[20] = "";
    bool has_dlc = ini && ini_get(ini, "dlc", list, sizeof(list)) && list[0];
    if (has_dlc || exists(kept, NULL)) {
        free(ini);
        return true;
    }
    if (!ini) ini = strdup("");
    int none[1] = {0};
    DlcResult res;
    memset(&res, 0, sizeof(res));
    uint8_t digest[32], digest_nc[32];
    int64_t new_exefs_size = 0;
    char why[300];
    if (!patch_image(exefs, part, none, 0, digest, &new_exefs_size, &res, NULL, 0, 1, why, sizeof(why))) {
        app_log("DLC: no add-on content answers built in: %s", why);
        free(ini);
        return true;
    }
    bool have_nocompat = exists(nocompat, NULL);
    if (have_nocompat &&
        !patch_image(nocompat, nocompat_part, none, 0, digest_nc, NULL, &res, NULL, 0, 1, why, sizeof(why))) {
        vfs_delete(VFS_SD, part);
        app_log("DLC: no add-on content answers built in: %s", why);
        free(ini);
        return true;
    }
    char old_key[17] = "", new_key[17] = "";
    compat_image_key(exefs, old_key);
    mkdirs(VFS_SD, game_dir);
    vfs_delete(VFS_SD, aside);
    if (vfs_rename(VFS_SD, exefs, kept) != 0 || vfs_rename(VFS_SD, part, exefs) != 0) {
        if (!exists(exefs, NULL)) vfs_rename(VFS_SD, kept, exefs);
        vfs_delete(VFS_SD, part);
        vfs_delete(VFS_SD, nocompat_part);
        free(ini);
        snprintf(err, errn, "The new game image could not be moved into place.");
        return false;
    }
    if (have_nocompat && vfs_rename(VFS_SD, nocompat, kept_nc) == 0) vfs_rename(VFS_SD, nocompat_part, nocompat);
    else vfs_delete(VFS_SD, nocompat_part);
    static const char *RECORDS[][2] = {{"compat.ini", "compat-nodlc.ini"}, {"compat.json", "compat-nodlc.json"}};
    for (int i = 0; i < 2; i++) {
        char from[300], to[300];
        snprintf(from, sizeof(from), "%s/%s", game_dir, RECORDS[i][0]);
        snprintf(to, sizeof(to), "%s/%s", game_dir, RECORDS[i][1]);
        char *t = read_text(VFS_SD, from, 64 * 1024);
        if (t) write_text(VFS_SD, to, t);
        free(t);
    }
    if (compat_image_key(exefs, new_key) && old_key[0]) compat_rekey(game_dir, old_key, new_key);
    char hex[65];
    hexs(digest, 32, hex);
    ini_set(&ini, "exefs_sha256", hex);
    if (new_exefs_size > 0) {
        char szv[32];
        snprintf(szv, sizeof(szv), "%lld", (long long)new_exefs_size);
        ini_set(&ini, "exefs_size", szv);
    }
    if (!write_text(VFS_SD, ini_path, ini)) app_log("DLC: game.ini could not be written");
    free(ini);
    *done = true;
    app_log("DLC: none built in, so the game's add-on content questions answer none (%d sdk instructions)", res.changed);
    return true;
}

bool dlc_remove(const char *folder, const char *game_dir, char *err, size_t errn) {
    char exefs[300], kept[300], aside[300], ini_path[300], romfs[300];
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    snprintf(kept, sizeof(kept), "%s/" DLC_KEPT_IMAGE, game_dir);
    snprintf(aside, sizeof(aside), "%s/exefs.nsp.undo", folder);
    snprintf(ini_path, sizeof(ini_path), "%s/game.ini", game_dir);
    snprintf(romfs, sizeof(romfs), "%s/romfs.bin", folder);
    int64_t ks = 0, cs = 0;
    if (!exists(kept, &ks) || !exists(exefs, &cs) || ks < 0x10 || cs < 0x10) {
        snprintf(err, errn, "The game image without add-on content (%s) is not on the SD card, so there is nothing to "
                 "go back to.", kept);
        return false;
    }
    char *ini = read_text(VFS_SD, ini_path, GAME_INI_MAX);
    char base_hex[200] = "";
    uint8_t base[0x50];
    bool have_header = ini && ini_get(ini, "romfs_base_header", base_hex, sizeof(base_hex)) && unhex(base_hex, base, 0x50);
    vfs_delete(VFS_SD, aside);
    if (vfs_rename(VFS_SD, exefs, aside) != 0 || vfs_rename(VFS_SD, kept, exefs) != 0) {
        vfs_rename(VFS_SD, aside, exefs);
        free(ini);
        snprintf(err, errn, "The files could not be moved.");
        return false;
    }
    vfs_delete(VFS_SD, aside);
    static const char *BACK[][2] = {{"compat-nodlc.ini", "compat.ini"}, {"compat-nodlc.json", "compat.json"},
                                    {"exefs-nocompat-nodlc.nsp", COMPAT_ORIGINAL}};
    for (int i = 0; i < 3; i++) {
        char from[300], to[300];
        snprintf(from, sizeof(from), "%s/%s", game_dir, BACK[i][0]);
        snprintf(to, sizeof(to), "%s/%s", game_dir, BACK[i][1]);
        if (!exists(from, NULL)) continue;
        vfs_delete(VFS_SD, to);
        vfs_rename(VFS_SD, from, to);
    }
    if (have_header) {
        VfsFile *rf = vfs_open(VFS_SD, romfs, true);
        uint8_t head[0x50];
        bool w = rf && vfs_write(rf, 8, base + 8, 0x48) == 0 && vfs_flush(rf) == 0 && read_at(rf, 0, head, 0x50) &&
                 !memcmp(head, base, 0x50);
        if (rf) vfs_close(rf);
        if (!w) app_log("DLC removed, but romfs.bin's old header could not be written back (the game still works)");
    }
    if (ini) {
        char v[32];
        snprintf(v, sizeof(v), "%lld", (long long)ks);
        ini_set(&ini, "exefs_size", v);
        ini_set(&ini, "dlc", NULL);
        ini_set(&ini, "dlc_names", NULL);
        ini_set(&ini, "dlc_signed", NULL);
        ini_set(&ini, "romfs_sha256", NULL);
        ini_set(&ini, "exefs_sha256", NULL);
        write_text(VFS_SD, ini_path, ini);
        free(ini);
    }
    app_log("DLC removed: %s is the image without add-on content again", exefs);
    bool none = false;
    char e2[300];
    if (!dlc_none(folder, game_dir, &none, e2, sizeof(e2))) app_log("DLC: %s", e2);
    return true;
}
