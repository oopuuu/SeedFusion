// SPDX-License-Identifier: GPL-2.0-only
#include "mods.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "compat/nsofile.h"
#include "compat_game.h"
#include "stage.h"

#define NONE 0xFFFFFFFFu
#define DIR_FIXED 0x18
#define FILE_FIXED 0x20
#define CHUNK (1u << 20)
#define NAME_MAX_LEN 0x300
#define WALK_DEPTH 24
#define PATH_LEN 768
#define CODE_DIR "mods-code"
#define EXEFS_MAX STAGE_EXEFS_MAX
#define PATCH_MAX (16u << 20)
#define PFS_MAX 32

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}
static uint64_t align_up(uint64_t v, uint64_t to) { return (v + to - 1) & ~(to - 1); }

static void hexs(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool unhex(const char *s, uint8_t *out, size_t n) {
    if (strlen(s) < 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        int a = hexval(s[2 * i]), b = hexval(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

static bool build_id(const char *s, size_t n, uint8_t out[32]) {
    if (!n || n % 2 || n > 64) return false;
    memset(out, 0, 32);
    for (size_t i = 0; i < n / 2; i++) {
        int a = hexval(s[2 * i]), b = hexval(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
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

static bool exists(const char *path, bool want_dir, int64_t *size) {
    bool dir = false;
    int64_t s = 0;
    if (vfs_stat(VFS_SD, path, &dir, &s) != 0 || dir != want_dir) return false;
    if (size) *size = s;
    return true;
}

static int vfs_cb(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) != 0 || got != n;
}

static bool read_at(VfsFile *f, uint64_t off, void *buf, size_t n) { return vfs_cb(f, off, buf, n) == 0; }

static bool sha_region(VfsFile *f, uint64_t off, uint64_t size, uint8_t out[32]) {
    uint8_t *buf = malloc(CHUNK);
    Sha256 ctx;
    sha256_init(&ctx);
    bool ok = buf != NULL;
    for (uint64_t p = 0; ok && p < size;) {
        size_t n = size - p > CHUNK ? CHUNK : (size_t)(size - p);
        ok = read_at(f, off + p, buf, n);
        sha256_update(&ctx, buf, n);
        p += n;
    }
    sha256_final(&ctx, out);
    free(buf);
    return ok;
}

static bool zero_fill(VfsFile *f, uint64_t from, uint64_t to) {
    static const uint8_t zero[64];
    while (from < to) {
        size_t n = to - from > sizeof(zero) ? sizeof(zero) : (size_t)(to - from);
        if (vfs_write(f, (int64_t)from, zero, n) != 0) return false;
        from += n;
    }
    return true;
}

static void ini_path(const char *game_dir, char *out, size_t n) { snprintf(out, n, "%s/mods.ini", game_dir); }

static char *ini_read(const char *game_dir) {
    char p[300];
    ini_path(game_dir, p, sizeof(p));
    char *t = read_text(VFS_SD, p, 16 * 1024 * 1024);
    return t ? t : calloc(1, 1);
}

static bool ini_write(const char *game_dir, const char *text) {
    char p[300];
    mkdirs(VFS_SD, game_dir);
    ini_path(game_dir, p, sizeof(p));
    return write_text(VFS_SD, p, text);
}

static bool in_list(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, name, n)) return true;
        p = e ? e + 1 : NULL;
    }
    return false;
}

static bool applied_fp(const char *list, const char *name, uint32_t *fp) {
    size_t n = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > n + 1 && !strncmp(p, name, n) && p[n] == ':') {
            *fp = (uint32_t)strtoul(p + n + 1, NULL, 16);
            return true;
        }
        p = e ? e + 1 : NULL;
    }
    return false;
}

static int applied_count(const char *list) {
    int n = 0;
    for (const char *p = list; p && *p; n++) {
        const char *e = strchr(p, '/');
        p = e ? e + 1 : NULL;
    }
    return n;
}

typedef struct {
    char *rel;
    char *src;
    uint64_t size;
    int order;
    bool *keep;
    int keep_n;
} ModFile;

typedef struct {
    ModFile *v;
    int n, cap;
} FileList;

static bool list_push(FileList *l, const char *rel, const char *src, uint64_t size, int order) {
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 64;
        ModFile *v = realloc(l->v, (size_t)cap * sizeof(*v));
        if (!v) return false;
        l->v = v;
        l->cap = cap;
    }
    ModFile *f = &l->v[l->n];
    f->rel = strdup(rel);
    f->src = strdup(src);
    f->size = size;
    f->order = order;
    f->keep = NULL;
    f->keep_n = 0;
    if (!f->rel || !f->src) {
        free(f->rel);
        free(f->src);
        return false;
    }
    l->n++;
    return true;
}

static void list_free(FileList *l) {
    for (int i = 0; i < l->n; i++) {
        free(l->v[i].rel);
        free(l->v[i].src);
        free(l->v[i].keep);
    }
    free(l->v);
    memset(l, 0, sizeof(*l));
}

static int cmp_entry(const void *a, const void *b) {
    return strcmp(((const VfsEntry *)a)->name, ((const VfsEntry *)b)->name);
}

static bool junk(const char *name) {
    return !strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, ".DS_Store") || !strcmp(name, "Thumbs.db") ||
           !strcmp(name, ".gitkeep") || !strncmp(name, "._", 2);
}

typedef bool (*WalkFn)(void *ctx, const char *rel, const char *src, int64_t size);

static bool walk(const char *dir, const char *rel, int depth, WalkFn fn, void *ctx, bool *too_long) {
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, dir, &e, &n) != 0) return false;
    if (n > 1) qsort(e, (size_t)n, sizeof(*e), cmp_entry);
    bool ok = true;
    for (int i = 0; ok && i < n; i++) {
        if (junk(e[i].name)) continue;
        char p[PATH_LEN], r[PATH_LEN];
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", dir, e[i].name) >= sizeof(p) ||
            (size_t)snprintf(r, sizeof(r), "%s/%s", rel, e[i].name) >= sizeof(r)) {
            *too_long = true;
            continue;
        }
        if (e[i].is_dir) {
            if (depth < WALK_DEPTH) ok = walk(p, r, depth + 1, fn, ctx, too_long);
            else *too_long = true;
        } else ok = fn(ctx, r, p, e[i].size);
    }
    free(e);
    return ok;
}

static const char *const MODULES[] = {"rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4",
                                      "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk"};

static bool is_module(const char *name) {
    for (size_t i = 0; i < sizeof(MODULES) / sizeof(*MODULES); i++)
        if (!strcmp(name, MODULES[i])) return true;
    return false;
}

static const char *ext(const char *name) {
    const char *d = strrchr(name, '.');
    return d ? d : "";
}

static bool is_patch(const char *name) {
    const char *e = ext(name);
    return !strcasecmp(e, ".ips") || !strcasecmp(e, ".ips32") || !strcasecmp(e, ".pchtxt");
}

static bool pchtxt_shadowed(const char *src) {
    char p[PATH_LEN];
    size_t n = strlen(src);
    if (n < 7 || n + 4 >= sizeof(p)) return false;
    memcpy(p, src, n - 7);
    static const char *const BIN[] = {".ips", ".ips32", ".IPS", ".IPS32"};
    for (int i = 0; i < 4; i++) {
        snprintf(p + n - 7, sizeof(p) - (n - 7), "%s", BIN[i]);
        if (exists(p, false, NULL)) return true;
    }
    return false;
}

typedef struct {
    FileList *romfs, *modules, *stubs, *patches;
    int order;
    ModInfo *info;
    uint32_t fp;
    char other[64];
} Collect;

static void fp_add(uint32_t *fp, const char *section, const char *rel, int64_t size) {
    char buf[32];
    snprintf(buf, sizeof(buf), ":%lld;", (long long)size);
    for (const char *s = section; *s; s++) *fp = (*fp ^ (uint8_t)*s) * 16777619u;
    for (const char *s = rel; *s; s++) *fp = (*fp ^ (uint8_t)*s) * 16777619u;
    for (const char *s = buf; *s; s++) *fp = (*fp ^ (uint8_t)*s) * 16777619u;
}

static bool on_romfs(void *ctx, const char *rel, const char *src, int64_t size) {
    Collect *c = ctx;
    fp_add(&c->fp, "romfs", rel, size);
    c->info->romfs_files++;
    c->info->romfs_bytes += size;
    return !c->romfs || list_push(c->romfs, rel, src, (uint64_t)size, c->order);
}

static bool on_exefs(void *ctx, const char *rel, const char *src, int64_t size) {
    Collect *c = ctx;
    const char *name = rel + 1;
    fp_add(&c->fp, "exefs", rel, size);
    if (strchr(name, '/')) {
        if (!c->other[0]) snprintf(c->other, sizeof(c->other), "%s", name);
        return true;
    }
    if (is_patch(name)) {
        if (!strcasecmp(ext(name), ".pchtxt") && pchtxt_shadowed(src)) return true;
        c->info->patches++;
        return !c->patches || list_push(c->patches, rel, src, (uint64_t)size, c->order);
    }
    size_t n = strlen(name);
    if (n > 5 && !strcmp(name + n - 5, ".stub")) {
        char mod[32];
        snprintf(mod, sizeof(mod), "%.*s", (int)(n - 5), name);
        if (!is_module(mod)) {
            if (!c->other[0]) snprintf(c->other, sizeof(c->other), "%s", name);
            return true;
        }
        c->info->modules++;
        return !c->stubs || list_push(c->stubs, mod, src, 0, c->order);
    }
    if (!is_module(name)) {
        if (!c->other[0]) snprintf(c->other, sizeof(c->other), "%s", name);
        return true;
    }
    c->info->modules++;
    return !c->modules || list_push(c->modules, name, src, (uint64_t)size, c->order);
}

static bool on_patch(void *ctx, const char *rel, const char *src, int64_t size) {
    Collect *c = ctx;
    fp_add(&c->fp, "exefs_patches", rel, size);
    if (!is_patch(rel)) return true;
    if (!strcasecmp(ext(rel), ".pchtxt") && pchtxt_shadowed(src)) return true;
    c->info->patches++;
    return !c->patches || list_push(c->patches, rel, src, (uint64_t)size, c->order);
}

static bool has_parts(const char *dir) {
    static const char *const PARTS[] = {"romfs", "exefs", "exefs_patches"};
    for (int i = 0; i < 3; i++) {
        char p[PATH_LEN];
        snprintf(p, sizeof(p), "%s/%s", dir, PARTS[i]);
        if (exists(p, true, NULL)) return true;
    }
    return false;
}

static bool find_root(const char *mod, uint64_t tid, char *out, size_t n) {
    static const char *const WRAP[] = {"", "/atmosphere/contents/%016llx", "/atmosphere/contents/%016llX",
                                       "/contents/%016llx", "/contents/%016llX", "/%016llx", "/%016llX"};
    for (size_t i = 0; i < sizeof(WRAP) / sizeof(*WRAP); i++) {
        char sub[64];
        snprintf(sub, sizeof(sub), WRAP[i], (unsigned long long)tid);
        snprintf(out, n, "%s%s", mod, sub);
        if (has_parts(out)) return true;
    }
    if ((tid >> 56) == 0x04 && (tid & 0xFFFull)) {
        uint64_t app = tid & ~0xFFFull;
        for (size_t i = 1; i < sizeof(WRAP) / sizeof(*WRAP); i++) {
            char sub[64];
            snprintf(sub, sizeof(sub), WRAP[i], (unsigned long long)app);
            snprintf(out, n, "%s%s", mod, sub);
            if (has_parts(out)) return true;
        }
    }
    return false;
}

static void read_mod(const char *mod_dir, uint64_t tid, ModInfo *m, int order, FileList *romfs, FileList *modules,
                     FileList *stubs, FileList *patches) {
    Collect c = {romfs, modules, stubs, patches, order, m, 2166136261u, ""};
    m->romfs_files = m->modules = m->patches = 0;
    m->romfs_bytes = 0;
    bool too_long = false, rooted = find_root(mod_dir, tid, m->root, sizeof(m->root));
    char p[PATH_LEN];
    if (rooted) {
        snprintf(p, sizeof(p), "%s/romfs", m->root);
        if (exists(p, true, NULL)) walk(p, "", 0, on_romfs, &c, &too_long);
        snprintf(p, sizeof(p), "%s/exefs", m->root);
        if (exists(p, true, NULL)) walk(p, "", 0, on_exefs, &c, &too_long);
        snprintf(p, sizeof(p), "%s/exefs_patches", m->root);
        if (exists(p, true, NULL)) walk(p, "", 0, on_patch, &c, &too_long);
    } else snprintf(m->root, sizeof(m->root), "%s", mod_dir);
    static const char *const GLOBAL[] = {"/exefs_patches", "/atmosphere/exefs_patches", "/contents/exefs_patches",
                                         "/atmosphere/contents/exefs_patches"};
    for (size_t i = 0; i < sizeof(GLOBAL) / sizeof(*GLOBAL); i++) {
        snprintf(p, sizeof(p), "%s%s", mod_dir, GLOBAL[i]);
        char mine[PATH_LEN];
        snprintf(mine, sizeof(mine), "%s/exefs_patches", m->root);
        if (rooted && !strcmp(p, mine)) continue;
        if (exists(p, true, NULL)) walk(p, GLOBAL[i], 0, on_patch, &c, &too_long);
    }
    m->fingerprint = c.fp;
    if (!m->romfs_files && !m->modules && !m->patches)
        snprintf(m->problem, sizeof(m->problem), rooted ? "There's nothing in it SeedSwap can use: game files go in "
                 "romfs/, code in exefs/." : "It has no romfs, exefs or exefs_patches folder.");
    else if (too_long) snprintf(m->problem, sizeof(m->problem), "Some of its paths are too long or too deep.");
    else if (c.other[0]) app_log("mods: %s: %s in exefs/ is left out (not a module or a patch)", m->name, c.other);
}

static bool title_dir(uint64_t tid, char *out, size_t n) {
    snprintf(out, n, "%s/%016llx", MODS_DIR, (unsigned long long)tid);
    if (exists(out, true, NULL)) return true;
    snprintf(out, n, "%s/%016llX", MODS_DIR, (unsigned long long)tid);
    if (exists(out, true, NULL)) return true;
    if ((tid >> 56) == 0x04 && (tid & 0xFFFull)) {
        uint64_t app = tid & ~0xFFFull;
        snprintf(out, n, "%s/%016llx", MODS_DIR, (unsigned long long)app);
        if (exists(out, true, NULL)) return true;
        snprintf(out, n, "%s/%016llX", MODS_DIR, (unsigned long long)app);
        return exists(out, true, NULL);
    }
    return false;
}

static bool cheat_dir(uint64_t tid, char *out, size_t n) {
    snprintf(out, n, "%s/%016llx", CHEATS_DIR, (unsigned long long)tid);
    if (exists(out, true, NULL)) return true;
    snprintf(out, n, "%s/%016llX", CHEATS_DIR, (unsigned long long)tid);
    if (exists(out, true, NULL)) return true;
    if ((tid >> 56) == 0x04 && (tid & 0xFFFull)) {
        uint64_t app = tid & ~0xFFFull;
        snprintf(out, n, "%s/%016llx", CHEATS_DIR, (unsigned long long)app);
        if (exists(out, true, NULL)) return true;
        snprintf(out, n, "%s/%016llX", CHEATS_DIR, (unsigned long long)app);
        return exists(out, true, NULL);
    }
    return false;
}

static uint32_t cheat_fp(const char *name, const uint8_t *d, size_t n) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = (h ^ *p) * 16777619u;
    h = (h ^ ':') * 16777619u;
    for (size_t i = 0; i < n; i++) h = (h ^ d[i]) * 16777619u;
    return h;
}

static uint32_t cheat_fp_sel(const ModInfo *m) {
    if (!m->is_pchtxt || m->cheat_count <= 0) return m->cheat_base;
    uint32_t h = m->cheat_base ^ 0x9e3779b9u;
    h *= 16777619u;
    for (int i = 0; i < m->cheat_count; i++)
        h = (h ^ (m->cheats[i].on ? 0xa5u : 0x5au) ^ (uint32_t)i) * 16777619u;
    return h;
}

static bool cheat_mask_get(const char *list, const char *name, uint64_t *mask) {
    size_t nl = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > nl + 1 && !strncmp(p, name, nl) && p[nl] == ':') {
            char buf[32];
            size_t vl = len - nl - 1;
            if (vl < sizeof(buf)) {
                memcpy(buf, p + nl + 1, vl);
                buf[vl] = 0;
                *mask = strtoull(buf, NULL, 16);
                return true;
            }
        }
        p = e ? e + 1 : NULL;
    }
    return false;
}

static bool cheat_read(const char *path, const char *name, ModInfo *m, bool keep_sel) {
    m->patches = 0;
    m->problem[0] = 0;
    bool old_on[CHEAT_MAX_SECTIONS];
    int old_n = keep_sel ? m->cheat_count : 0;
    if (old_n > CHEAT_MAX_SECTIONS) old_n = CHEAT_MAX_SECTIONS;
    for (int i = 0; i < old_n; i++) old_on[i] = m->cheats[i].on;
    m->is_pchtxt = false;
    m->cheat_count = 0;
    void *d = NULL;
    size_t dn = 0;
    if (!read_blob(VFS_SD, path, PATCH_MAX, &d, &dn)) {
        snprintf(m->problem, sizeof(m->problem), "Cheat file could not be read.");
        return false;
    }
    m->cheat_base = cheat_fp(name, d, dn);
    const char *e = ext(name);
    char why[160] = "";
    bool ok = false;
    if (!strcasecmp(e, ".pchtxt")) {
        m->is_pchtxt = true;
        int sc = pchtxt_sections(d, dn, m->cheats, CHEAT_MAX_SECTIONS, why, sizeof(why));
        ok = sc >= 0;
        if (ok) {
            m->cheat_count = sc;
            if (old_n == sc)
                for (int i = 0; i < sc; i++) m->cheats[i].on = old_on[i];
        }
    } else {
        size_t stem = strlen(name) - strlen(e);
        char mod[16];
        uint8_t tmp_id[32];
        snprintf(mod, sizeof(mod), "%.*s", (int)(stem < 15 ? stem : 15), name);
        if (stem < 16 && is_module(mod)) {
            IpsPatch patch;
            ok = ips_parse(d, dn, &patch, why, sizeof(why));
            if (ok) ips_free(&patch);
        } else if (!build_id(name, stem, tmp_id)) {
            snprintf(why, sizeof(why), "its name isn't a build ID");
        } else {
            IpsPatch patch;
            ok = ips_parse(d, dn, &patch, why, sizeof(why));
            if (ok) ips_free(&patch);
        }
    }
    free(d);
    if (!ok) {
        m->cheat_count = 0;
        snprintf(m->problem, sizeof(m->problem), "Cannot use this cheat: %s.", why[0] ? why : "unknown error");
        return false;
    }
    m->fingerprint = cheat_fp_sel(m);
    m->patches = 1;
    return true;
}

static void scan_cheats(uint64_t tid, const char *off, const char *applied, const char *cheat_on, ModSet *out) {
    char dir[96];
    if (!cheat_dir(tid, dir, sizeof(dir))) return;
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, dir, &e, &n) != 0) return;
    if (n > 1) qsort(e, (size_t)n, sizeof(*e), cmp_entry);
    for (int i = 0; i < n; i++) {
        if (e[i].is_dir || junk(e[i].name) || !is_patch(e[i].name) || strchr(e[i].name, ':') ||
            strlen(e[i].name) >= 64)
            continue;
        if (!grow(&out->mods, &out->cap, out->count + 1, sizeof(ModInfo))) break;
        ModInfo *m = &out->mods[out->count++];
        memset(m, 0, sizeof(*m));
        snprintf(m->name, sizeof(m->name), "%s", e[i].name);
        snprintf(m->root, sizeof(m->root), "%s", dir);
        m->is_cheat = true;
        char p[PATH_LEN];
        snprintf(p, sizeof(p), "%s/%s", dir, e[i].name);
        cheat_read(p, m->name, m, false);
        if (m->is_pchtxt && m->cheat_count > 0) {
            uint64_t mask = 0;
            bool have_mask = cheat_mask_get(cheat_on, m->name, &mask);
            if (have_mask) {
                for (int k = 0; k < m->cheat_count; k++) m->cheats[k].on = (mask >> k) & 1u;
            } else if (in_list(off, m->name)) {
                for (int k = 0; k < m->cheat_count; k++) m->cheats[k].on = false;
            }
            m->on = false;
            for (int k = 0; k < m->cheat_count; k++) m->on |= m->cheats[k].on;
            m->fingerprint = cheat_fp_sel(m);
        } else {
            m->on = !in_list(off, m->name);
        }
        uint32_t fp = 0;
        m->applied = applied_fp(applied, m->name, &fp) && fp == m->fingerprint;
    }
    free(e);
}

int mods_scan(uint64_t title_id, const char *game_dir, ModSet *out) {
    memset(out, 0, sizeof(*out));
    char *ini = ini_read(game_dir);
    char *off = ini_dup(ini, "off"), *applied = ini_dup(ini, "applied"), *cheat_on = ini_dup(ini, "cheat_on"),
         state[16] = "";
    ini_get(ini, "state", state, sizeof(state));
    out->applied = applied_count(applied);
    out->partial = !strcmp(state, "applying");
    char dir[96];
    if (title_id && title_dir(title_id, dir, sizeof(dir))) {
        VfsEntry *e = NULL;
        int n = 0;
        if (vfs_list(VFS_SD, dir, &e, &n) == 0) {
            if (n > 1) qsort(e, (size_t)n, sizeof(*e), cmp_entry);
            for (int i = 0; i < n; i++) {
                if (!e[i].is_dir || junk(e[i].name) || strchr(e[i].name, ':') || strlen(e[i].name) >= 64) continue;
                if (!grow(&out->mods, &out->cap, out->count + 1, sizeof(ModInfo))) break;
                ModInfo *m = &out->mods[out->count++];
                memset(m, 0, sizeof(*m));
                snprintf(m->name, sizeof(m->name), "%s", e[i].name);
                char p[PATH_LEN];
                snprintf(p, sizeof(p), "%s/%s", dir, e[i].name);
                read_mod(p, title_id, m, i, NULL, NULL, NULL, NULL);
                m->on = !in_list(off, m->name);
                uint32_t fp = 0;
                m->applied = applied_fp(applied, m->name, &fp) && fp == m->fingerprint;
            }
            free(e);
        }
    }
    if (title_id) scan_cheats(title_id, off, applied, cheat_on, out);
    mods_update_pending(out);
    free(off);
    free(applied);
    free(cheat_on);
    free(ini);
    return out->count;
}

void mods_set_free(ModSet *set) {
    free(set->mods);
    memset(set, 0, sizeof(*set));
}

bool mods_set_copy(ModSet *dst, const ModSet *src) {
    *dst = *src;
    dst->mods = NULL;
    dst->count = dst->cap = 0;
    if (!grow(&dst->mods, &dst->cap, src->count, sizeof(ModInfo))) return false;
    if (src->count) memcpy(dst->mods, src->mods, (size_t)src->count * sizeof(ModInfo));
    dst->count = src->count;
    return true;
}

void mods_update_pending(ModSet *set) {
    int have = 0;
    set->pending = set->partial;
    for (int i = 0; i < set->count; i++) {
        const ModInfo *m = &set->mods[i];
        bool use = m->on && !m->problem[0];
        if (use && m->applied) have++;
        if (use != m->applied) set->pending = true;
    }
    if (set->applied != have) set->pending = true;
}

bool mods_set_on(const char *game_dir, const char *name, bool on) {
    char *ini = ini_read(game_dir);
    char *off = ini_dup(ini, "off");
    size_t cap = (off ? strlen(off) : 0) + strlen(name) + 2;
    char *next = malloc(cap);
    if (!off || !next) {
        free(off);
        free(next);
        free(ini);
        return false;
    }
    next[0] = 0;
    for (const char *p = off; *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len && !(len == strlen(name) && !strncmp(p, name, len)))
            snprintf(next + strlen(next), cap - strlen(next), "%s%.*s", next[0] ? "/" : "", (int)len, p);
        p = e ? e + 1 : p + len;
    }
    if (!on) snprintf(next + strlen(next), cap - strlen(next), "%s%s", next[0] ? "/" : "", name);
    ini_set(&ini, "off", next[0] ? next : NULL);
    bool ok = ini_write(game_dir, ini);
    free(off);
    free(next);
    free(ini);
    return ok;
}

bool mods_cheat_save(const char *game_dir, const char *name, const bool *sel, int n) {
    char *ini = ini_read(game_dir);
    size_t nl = strlen(name);
    char *off = ini_dup(ini, "off");
    size_t offcap = (off ? strlen(off) : 0) + 2;
    char *noff = malloc(offcap);
    if (!noff) {
        free(off);
        free(ini);
        return false;
    }
    noff[0] = 0;
    for (const char *p = off; p && *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len && !(len == nl && !strncmp(p, name, nl)))
            snprintf(noff + strlen(noff), offcap - strlen(noff), "%s%.*s", noff[0] ? "/" : "", (int)len, p);
        p = e ? e + 1 : NULL;
    }
    ini_set(&ini, "off", noff[0] ? noff : NULL);
    free(noff);
    free(off);
    uint64_t mask = 0;
    for (int i = 0; i < n && i < 64; i++)
        if (sel[i]) mask |= 1ULL << i;
    char tok[128];
    snprintf(tok, sizeof(tok), "%s:%llX", name, (unsigned long long)mask);
    char *co = ini_dup(ini, "cheat_on");
    size_t ccap = (co ? strlen(co) : 0) + strlen(tok) + 4;
    char *nco = malloc(ccap);
    if (!nco) {
        free(co);
        free(ini);
        return false;
    }
    nco[0] = 0;
    for (const char *p = co; p && *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        bool mine = len > nl + 1 && !strncmp(p, name, nl) && p[nl] == ':';
        if (len && !mine)
            snprintf(nco + strlen(nco), ccap - strlen(nco), "%s%.*s", nco[0] ? "/" : "", (int)len, p);
        p = e ? e + 1 : NULL;
    }
    snprintf(nco + strlen(nco), ccap - strlen(nco), "%s%s", nco[0] ? "/" : "", tok);
    ini_set(&ini, "cheat_on", nco);
    bool ok = ini_write(game_dir, ini);
    free(nco);
    free(co);
    free(ini);
    return ok;
}

bool mods_built_in(const char *game_dir) {
    char *ini = ini_read(game_dir);
    char a[16] = "", h[8] = "", c[8] = "";
    bool b = (ini_get(ini, "applied", a, sizeof(a)) && a[0]) || (ini_get(ini, "romfs_header", h, sizeof(h)) && h[0]) ||
             (ini_get(ini, "code_changed", c, sizeof(c)) && c[0]) || (ini_get(ini, "code_added", c, sizeof(c)) && c[0]);
    free(ini);
    return b;
}

typedef struct {
    uint64_t h[10];
    uint8_t *dh, *dm, *fh, *fm;
    uint64_t dm_size, fm_size, dm_cap, fm_cap;
} Tables;

static void tables_free(Tables *t) {
    free(t->dh);
    free(t->dm);
    free(t->fh);
    free(t->fm);
    memset(t, 0, sizeof(*t));
}

static bool tables_read(VfsFile *f, const uint8_t header[0x50], uint64_t dm_extra, uint64_t fm_extra, Tables *t) {
    memset(t, 0, sizeof(*t));
    for (int i = 0; i < 10; i++) t->h[i] = rd64(header + 8 * i);
    uint64_t *h = t->h;
    if (h[0] != 0x50 || !h[2] || h[2] % 4 || !h[6] || h[6] % 4 || h[4] < DIR_FIXED || h[4] % 4 || h[8] % 4) return false;
    for (int i = 2; i <= 8; i += 2)
        if (h[i] > 64 * 1024 * 1024) return false;
    if (h[4] + dm_extra >= NONE || h[8] + fm_extra >= NONE) return false;
    t->dm_cap = h[4] + dm_extra;
    t->fm_cap = h[8] + fm_extra;
    t->dh = malloc((size_t)h[2]);
    t->dm = malloc((size_t)t->dm_cap);
    t->fh = malloc((size_t)h[6]);
    t->fm = malloc((size_t)(t->fm_cap ? t->fm_cap : 1));
    if (!t->dh || !t->dm || !t->fh || !t->fm || !read_at(f, h[1], t->dh, (size_t)h[2]) ||
        !read_at(f, h[3], t->dm, (size_t)h[4]) || !read_at(f, h[5], t->fh, (size_t)h[6]) ||
        (h[8] && !read_at(f, h[7], t->fm, (size_t)h[8]))) {
        tables_free(t);
        return false;
    }
    t->dm_size = h[4];
    t->fm_size = h[8];
    return true;
}

static uint32_t name_hash(uint32_t parent, const char *name, size_t n) {
    uint32_t v = parent ^ 123456789u;
    for (size_t i = 0; i < n; i++) {
        v = v >> 5 | v << 27;
        v ^= (uint8_t)name[i];
    }
    return v;
}

static int64_t lookup(const uint8_t *hash, uint64_t hash_size, const uint8_t *meta, uint64_t meta_size, int fixed,
                      uint32_t parent, const char *name, size_t n) {
    uint32_t at = rd32(hash + 4 * (name_hash(parent, name, n) % (hash_size / 4)));
    for (uint64_t guard = meta_size / (uint64_t)fixed + 1; at != NONE && guard; guard--) {
        if ((uint64_t)at + (uint64_t)fixed > meta_size) return -1;
        uint32_t length = rd32(meta + at + fixed - 4);
        if (rd32(meta + at) == parent && length == n && (uint64_t)at + (uint64_t)fixed + n <= meta_size &&
            !memcmp(meta + at + fixed, name, n))
            return at;
        at = rd32(meta + at + fixed - 8);
    }
    return -1;
}

static int64_t find_dir_rec(const Tables *t, uint32_t parent, const char *name, size_t n) {
    return lookup(t->dh, t->h[2], t->dm, t->dm_size, DIR_FIXED, parent, name, n);
}

static int64_t find_file_rec(const Tables *t, uint32_t parent, const char *name, size_t n) {
    return lookup(t->fh, t->h[6], t->fm, t->fm_size, FILE_FIXED, parent, name, n);
}

static bool good_name(const char *s, size_t n) {
    return n && n <= NAME_MAX_LEN && !(n == 1 && s[0] == '.') && !(n == 2 && s[0] == '.' && s[1] == '.');
}

static int64_t make_dir(Tables *t, const char *path, int *made, char *err, size_t errn) {
    uint32_t at = 0;
    while (*path == '/') path++;
    while (*path) {
        const char *slash = strchr(path, '/');
        size_t n = slash ? (size_t)(slash - path) : strlen(path);
        if (!good_name(path, n)) {
            snprintf(err, errn, "A mod has a folder name the game can't use (%.*s).", (int)(n > 40 ? 40 : n), path);
            return -1;
        }
        int64_t next = find_dir_rec(t, at, path, n);
        if (next < 0) {
            if (find_file_rec(t, at, path, n) >= 0) {
                snprintf(err, errn, "A mod has a folder where the game has a file (%.*s).", (int)(n > 60 ? 60 : n), path);
                return -1;
            }
            uint64_t rec = t->dm_size, size = align_up(DIR_FIXED + n, 4);
            if (rec + size > t->dm_cap) {
                snprintf(err, errn, "Internal error: no room for a new RomFS folder.");
                return -1;
            }
            uint8_t *d = t->dm + rec;
            uint32_t bucket = 4 * (name_hash(at, path, n) % (uint32_t)(t->h[2] / 4));
            memset(d, 0, (size_t)size);
            wr32(d, at);
            wr32(d + 4, rd32(t->dm + at + 8));
            wr32(d + 8, NONE);
            wr32(d + 12, NONE);
            wr32(d + 16, rd32(t->dh + bucket));
            wr32(d + 20, (uint32_t)n);
            memcpy(d + DIR_FIXED, path, n);
            wr32(t->dh + bucket, (uint32_t)rec);
            wr32(t->dm + at + 8, (uint32_t)rec);
            t->dm_size += size;
            (*made)++;
            next = (int64_t)rec;
        }
        at = (uint32_t)next;
        path += n;
        while (*path == '/') path++;
    }
    return at;
}

typedef struct {
    uint8_t old_header[0x50], new_header[0x50];
    uint64_t data_at, tables_at, new_size;
    uint8_t *tables;
    size_t tables_size;
    uint64_t *offset;
    int replaced, added, dirs;
} ModPlan;

static void plan_free(ModPlan *p) {
    free(p->tables);
    free(p->offset);
    memset(p, 0, sizeof(*p));
}

static bool romfs_mod_plan(VfsFile *f, const uint8_t header[0x50], uint64_t append_at, const ModFile *e, int n,
                           ModPlan *p, char *err, size_t errn) {
    memset(p, 0, sizeof(*p));
    uint64_t dm_extra = 0, fm_extra = 0;
    for (int i = 0; i < n; i++) {
        const char *s = e[i].rel;
        while (*s) {
            while (*s == '/') s++;
            const char *slash = strchr(s, '/');
            size_t len = slash ? (size_t)(slash - s) : strlen(s);
            if (slash) dm_extra += align_up(DIR_FIXED + len, 4);
            else fm_extra += align_up(FILE_FIXED + len, 4);
            s += len;
        }
    }
    Tables t;
    if (!tables_read(f, header, dm_extra, fm_extra, &t)) {
        snprintf(err, errn, "The game's romfs.bin doesn't have RomFS tables SeedSwap can read.");
        return false;
    }
    p->offset = calloc((size_t)(n ? n : 1), sizeof(uint64_t));
    if (!p->offset) {
        snprintf(err, errn, "Not enough memory for the mods.");
        tables_free(&t);
        return false;
    }
    bool ok = false;
    uint64_t at = append_at;
    for (int i = 0; i < n; i++) {
        const char *path = e[i].rel, *slash = strrchr(path, '/');
        const char *name = slash ? slash + 1 : path;
        size_t nl = strlen(name);
        char dir[PATH_LEN];
        snprintf(dir, sizeof(dir), "%.*s", (int)(slash ? slash - path : 0), path);
        if (!good_name(name, nl)) {
            snprintf(err, errn, "A mod has a file name the game can't use (%.40s).", name);
            goto done;
        }
        int64_t d = make_dir(&t, dir, &p->dirs, err, errn);
        if (d < 0) goto done;
        if (find_dir_rec(&t, (uint32_t)d, name, nl) >= 0) {
            snprintf(err, errn, "A mod has a file where the game has a folder (%.60s).", path);
            goto done;
        }
        at = align_up(at, 16);
        p->offset[i] = at;
        at += e[i].size;
        int64_t r = find_file_rec(&t, (uint32_t)d, name, nl);
        if (r >= 0) {
            wr64(t.fm + r + 8, p->offset[i] - t.h[9]);
            wr64(t.fm + r + 16, e[i].size);
            p->replaced++;
        } else {
            uint64_t rec = t.fm_size, size = align_up(FILE_FIXED + nl, 4);
            if (rec + size > t.fm_cap) {
                snprintf(err, errn, "Internal error: no room for a new RomFS file.");
                goto done;
            }
            uint8_t *fr = t.fm + rec;
            uint32_t bucket = 4 * (name_hash((uint32_t)d, name, nl) % (uint32_t)(t.h[6] / 4));
            memset(fr, 0, (size_t)size);
            wr32(fr, (uint32_t)d);
            wr32(fr + 4, rd32(t.dm + d + 12));
            wr64(fr + 8, p->offset[i] - t.h[9]);
            wr64(fr + 16, e[i].size);
            wr32(fr + 24, rd32(t.fh + bucket));
            wr32(fr + 28, (uint32_t)nl);
            memcpy(fr + FILE_FIXED, name, nl);
            wr32(t.fh + bucket, (uint32_t)rec);
            wr32(t.dm + d + 12, (uint32_t)rec);
            t.fm_size += size;
            p->added++;
        }
    }
    {
        uint64_t T = align_up(at, 16);
        size_t total = (size_t)(t.h[2] + t.dm_size + t.h[6] + t.fm_size);
        p->tables = malloc(total);
        if (!p->tables) {
            snprintf(err, errn, "Not enough memory for the new RomFS tables.");
            goto done;
        }
        uint8_t *o = p->tables;
        memcpy(o, t.dh, (size_t)t.h[2]);
        memcpy(o + t.h[2], t.dm, (size_t)t.dm_size);
        memcpy(o + t.h[2] + t.dm_size, t.fh, (size_t)t.h[6]);
        memcpy(o + t.h[2] + t.dm_size + t.h[6], t.fm, (size_t)t.fm_size);
        uint64_t h[10] = {0x50, T, t.h[2], T + t.h[2], t.dm_size, T + t.h[2] + t.dm_size, t.h[6],
                          T + t.h[2] + t.dm_size + t.h[6], t.fm_size, t.h[9]};
        memcpy(p->old_header, header, 0x50);
        for (int i = 0; i < 10; i++) wr64(p->new_header + 8 * i, h[i]);
        p->data_at = append_at;
        p->tables_at = T;
        p->tables_size = total;
        p->new_size = T + total;
        ok = true;
    }
done:
    tables_free(&t);
    if (!ok) plan_free(p);
    return ok;
}

static bool romfs_lookup(const Tables *t, const char *path, uint64_t *offset, uint64_t *size) {
    bool ok = false;
    uint32_t at = 0;
    const char *s = path;
    while (*s == '/') s++;
    for (;;) {
        const char *slash = strchr(s, '/');
        size_t n = slash ? (size_t)(slash - s) : strlen(s);
        if (!slash) {
            int64_t r = find_file_rec(t, at, s, n);
            if (r >= 0) {
                *offset = t->h[9] + rd64(t->fm + r + 8);
                *size = rd64(t->fm + r + 16);
                ok = true;
            }
            break;
        }
        int64_t d = find_dir_rec(t, at, s, n);
        if (d < 0) break;
        at = (uint32_t)d;
        s = slash + 1;
        while (*s == '/') s++;
    }
    return ok;
}

static bool ips_push(IpsPatch *p, uint32_t offset, uint32_t size, const uint8_t *data, uint8_t fill) {
    if (p->count == p->cap) {
        int cap = p->cap ? p->cap * 2 : 64;
        IpsRecord *r = realloc(p->rec, (size_t)cap * sizeof(*r));
        if (!r) return false;
        p->rec = r;
        p->cap = cap;
    }
    p->rec[p->count++] = (IpsRecord){offset, size, data, fill};
    return true;
}

void ips_free(IpsPatch *p) {
    free(p->rec);
    free(p->store);
    memset(p, 0, sizeof(*p));
}

bool ips_parse(const uint8_t *d, size_t n, IpsPatch *out, char *err, size_t errn) {
    memset(out, 0, sizeof(*out));
    bool wide = n >= 5 && !memcmp(d, "IPS32", 5);
    if (!wide && !(n >= 5 && !memcmp(d, "PATCH", 5))) {
        snprintf(err, errn, "not an IPS or IPS32 patch");
        return false;
    }
    if (!(out->store = malloc(n ? n : 1))) {
        snprintf(err, errn, "not enough memory");
        return false;
    }
    memcpy(out->store, d, n);
    const uint8_t *b = out->store;
    size_t at = 5, ow = wide ? 4 : 3;
    for (;;) {
        if (at + ow > n) {
            snprintf(err, errn, "the patch ends without its end mark");
            goto bad;
        }
        uint32_t off = wide ? (uint32_t)b[at] << 24 | (uint32_t)b[at + 1] << 16 | (uint32_t)b[at + 2] << 8 | b[at + 3]
                            : (uint32_t)b[at] << 16 | (uint32_t)b[at + 1] << 8 | b[at + 2];
        if ((wide && off == 0x45454f46u) || (!wide && off == 0x454f46u)) break;
        at += ow;
        if (at + 2 > n) {
            snprintf(err, errn, "the patch is cut short");
            goto bad;
        }
        uint32_t size = (uint32_t)b[at] << 8 | b[at + 1];
        at += 2;
        bool ok;
        if (size) {
            if (at + size > n) {
                snprintf(err, errn, "the patch is cut short");
                goto bad;
            }
            ok = ips_push(out, off, size, b + at, 0);
            at += size;
        } else {
            if (at + 3 > n) {
                snprintf(err, errn, "the patch is cut short");
                goto bad;
            }
            uint32_t run = (uint32_t)b[at] << 8 | b[at + 1];
            ok = ips_push(out, off, run, NULL, b[at + 2]);
            at += 3;
        }
        if (!ok) {
            snprintf(err, errn, "not enough memory");
            goto bad;
        }
    }
    return true;
bad:
    ips_free(out);
    return false;
}

static size_t pch_strip(const char *line, size_t n, const char **start) {
    char quote = 0;
    size_t end = n;
    for (size_t i = 0; i < n; i++) {
        char c = line[i];
        if (quote) {
            if (c == '\\') i++;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') quote = c;
        else if (c == '/' || c == '#') {
            end = i;
            break;
        }
    }
    size_t a = 0;
    while (a < end && (line[a] == ' ' || line[a] == '\t' || line[a] == '\r')) a++;
    while (end > a && (line[end - 1] == ' ' || line[end - 1] == '\t' || line[end - 1] == '\r')) end--;
    *start = line + a;
    return end - a;
}

static bool pch_word(const char *s, size_t n, const char *word) {
    size_t w = strlen(word);
    if (n < w || strncasecmp(s, word, w)) return false;
    for (size_t i = w; i < n; i++)
        if (s[i] != ' ' && s[i] != '\t') return false;
    return true;
}

static long pch_string(const char *s, size_t n, uint8_t *buf, size_t cap) {
    char quote = s[0];
    size_t o = 0, i = 1;
    bool closed = false;
    for (; i < n; i++) {
        char c = s[i];
        if (c == quote) {
            closed = true;
            i++;
            break;
        }
        int v = (uint8_t)c;
        if (c == '\\') {
            if (++i >= n) return -1;
            char e = s[i];
            if (e == 'x') {
                int a = i + 1 < n ? hexval(s[i + 1]) : -1;
                if (a < 0) return -1;
                v = a;
                i++;
                int b = i + 1 < n ? hexval(s[i + 1]) : -1;
                if (b >= 0) {
                    v = v << 4 | b;
                    i++;
                }
            } else if (e >= '0' && e <= '7') {
                v = 0;
                int k = 0;
                while (k < 3 && i < n && s[i] >= '0' && s[i] <= '7') v = v * 8 + (s[i++] - '0'), k++;
                i--;
                if (v > 255) return -1;
            } else {
                static const char *const MAP = "a\ab\be\033f\fn\nr\rt\tv\v??\\\\\"\"''";
                const char *m = NULL;
                for (const char *q = MAP; *q; q += 2)
                    if (*q == e) m = q;
                if (!m) return -1;
                v = (uint8_t)m[1];
            }
        }
        if (o >= cap) return -1;
        buf[o++] = (uint8_t)v;
    }
    if (!closed) return -1;
    for (; i < n; i++)
        if (s[i] != ' ' && s[i] != '\t') return -1;
    if (o >= cap) return -1;
    buf[o++] = 0;
    return (long)o;
}

static void pch_title(char *dst, size_t cap, const char *src, size_t n) {
    while (n && (src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\r')) n--;
    while (n && (*src == ' ' || *src == '\t')) src++, n--;
    if (n >= 2 && src[0] == '[' && src[n - 1] == ']') {
        src++, n -= 2;
        while (n && (*src == ' ' || *src == '\t')) src++, n--;
        while (n && (src[n - 1] == ' ' || src[n - 1] == '\t')) n--;
    }
    size_t lim = n < cap ? n : cap - 1;
    if (lim < n)
        while (lim > 0 && ((unsigned char)src[lim] & 0xc0) == 0x80) lim--;
    memcpy(dst, src, lim);
    dst[lim] = 0;
}

static bool pchtxt_core(const char *text, size_t n, const bool *keep, int keep_n, IpsPatch *out,
                        CheatSection *secs, int max_secs, int *sec_count, char *err, size_t errn) {
    memset(out, 0, sizeof(*out));
    if (sec_count) *sec_count = 0;
    if (secs && max_secs > 0) memset(secs, 0, (size_t)max_secs * sizeof(*secs));
    if (n >= 3 && (uint8_t)text[0] == 0xef && (uint8_t)text[1] == 0xbb && (uint8_t)text[2] == 0xbf) text += 3, n -= 3;
    if (!(out->store = malloc(n + 16))) {
        snprintf(err, errn, "not enough memory");
        return false;
    }
    size_t used = 0;
    bool enabled = false;
    int64_t shift = 0;
    int line_no = 0;
    int cur = -1, total = 0;
    bool use_sec = secs && max_secs > 0 && sec_count;
    char title[48] = "";
    bool has_title = false;
    for (size_t at = 0; at < n;) {
        size_t ls = at, e = at;
        while (e < n && text[e] != '\n' && text[e] != '\r') e++;
        line_no++;
        const char *linep = text + ls;
        size_t rn = e - ls;
        at = e < n && text[e] == '\r' && e + 1 < n && text[e + 1] == '\n' ? e + 2 : e + 1;
        size_t ra = 0;
        while (ra < rn && (linep[ra] == ' ' || linep[ra] == '\t')) ra++;
        bool is_title = false;
        const char *tsrc = NULL;
        size_t tlen = 0;
        if (ra + 1 < rn && linep[ra] == '/' && linep[ra + 1] == '/') {
            is_title = true;
            tsrc = linep + ra + 2;
            tlen = rn - ra - 2;
        } else if (ra < rn && (linep[ra] == '#' || linep[ra] == ';')) {
            is_title = true;
            tsrc = linep + ra + 1;
            tlen = rn - ra - 1;
        } else if (ra < rn && linep[ra] == '[') {
            size_t re = rn;
            while (re > ra && (linep[re - 1] == ' ' || linep[re - 1] == '\t' || linep[re - 1] == '\r')) re--;
            if (re > ra && linep[re - 1] == ']') {
                is_title = true;
                tsrc = linep + ra;
                tlen = re - ra;
            }
        }
        if (is_title) {
            if (!has_title && tsrc && tlen) {
                char tmp[48];
                pch_title(tmp, sizeof(tmp), tsrc, tlen);
                if (tmp[0]) {
                    snprintf(title, sizeof(title), "%s", tmp);
                    has_title = true;
                }
            }
            continue;
        }
        const char *s;
        size_t len = pch_strip(linep, rn, &s);
        if (!len) continue;
        if (pch_word(s, len, "@stop")) break;
        if (len > 8 && !strncasecmp(s, "@nsobid-", 8)) {
            size_t k = 8;
            while (k < len && hexval(s[k]) >= 0) k++;
            size_t rest = k;
            while (rest < len && (s[rest] == ' ' || s[rest] == '\t')) rest++;
            uint8_t id[32];
            if (rest != len || !build_id(s + 8, k - 8, id)) {
                snprintf(err, errn, "line %d: a bad @nsobid", line_no);
                goto bad;
            }
            if (out->have_id && memcmp(id, out->build_id, 32)) {
                snprintf(err, errn, "line %d: more than one build ID", line_no);
                goto bad;
            }
            memcpy(out->build_id, id, 32);
            out->have_id = true;
            if (total == 0) {
                has_title = false;
                title[0] = 0;
            }
            continue;
        }
        if (pch_word(s, len, "@enabled")) { enabled = true; continue; }
        if (pch_word(s, len, "@disabled")) { enabled = false; continue; }
        if (len > 5 && !strncasecmp(s, "@flag", 5) && (s[5] == ' ' || s[5] == '\t')) {
            const char *f = s + 5;
            while (*f == ' ' || *f == '\t') f++;
            size_t fl = len - (size_t)(f - s);
            if (pch_word(f, fl, "print_values")) continue;
            if (fl > 12 && !strncasecmp(f, "offset_shift", 12) && (f[12] == ' ' || f[12] == '\t')) {
                char num[40];
                const char *v = f + 12;
                while (*v == ' ' || *v == '\t') v++;
                snprintf(num, sizeof(num), "%.*s", (int)(len - (size_t)(v - s)), v);
                const char *q = num;
                bool neg = *q == '-';
                if (*q == '-' || *q == '+') q++;
                bool hex = q[0] == '0' && (q[1] == 'x' || q[1] == 'X');
                char *endp = NULL;
                long long val = strtoll(hex ? q + 2 : q, &endp, hex ? 16 : 10);
                if (neg) val = -val;
                if (*q < '0' || *q > '9' || endp == (hex ? q + 2 : q) || *endp || (hex && hexval(q[2]) < 0)) {
                    snprintf(err, errn, "line %d: a bad offset_shift", line_no);
                    goto bad;
                }
                shift = val;
                continue;
            }
            snprintf(err, errn, "line %d: a flag SeedSwap doesn't know", line_no);
            goto bad;
        }
        if (s[0] == '@') {
            static const char *const ENDIAN[] = {"@little", "@big", "@little_endian", "@big_endian", "@little-endian",
                                                 "@big-endian", "@littleendian", "@bigendian"};
            bool known = false;
            for (size_t k = 0; k < sizeof(ENDIAN) / sizeof(*ENDIAN); k++) known |= pch_word(s, len, ENDIAN[k]);
            if (known) continue;
            snprintf(err, errn, "line %d: a directive SeedSwap doesn't know", line_no);
            goto bad;
        }
        size_t k = 0;
        while (k < len && k < 8 && hexval(s[k]) >= 0) k++;
        if (!k || k >= len || (s[k] != ' ' && s[k] != '\t')) {
            if (!enabled) continue;
            snprintf(err, errn, "line %d: expected an offset and bytes", line_no);
            goto bad;
        }
        uint64_t off = 0;
        for (size_t q = 0; q < k; q++) off = off << 4 | (uint64_t)hexval(s[q]);
        int64_t shifted = (int64_t)off + shift;
        const char *v = s + k;
        while (*v == ' ' || *v == '\t') v++;
        size_t vl = len - (size_t)(v - s);
        uint8_t *dst = out->store + used;
        long bytes;
        if (v[0] == '"' || v[0] == '\'') bytes = pch_string(v, vl, dst, n + 16 - used);
        else {
            bytes = 0;
            int half = -1;
            for (size_t q = 0; q < vl; q++) {
                if (v[q] == ' ' || v[q] == '\t') continue;
                int h = hexval(v[q]);
                if (h < 0) { bytes = -1; break; }
                if (half < 0) half = h;
                else {
                    dst[bytes++] = (uint8_t)(half << 4 | h);
                    half = -1;
                }
            }
            if (half >= 0 || bytes == 0) bytes = -1;
        }
        if (bytes < 0) {
            if (!enabled) continue;
            snprintf(err, errn, "line %d: bad patch bytes", line_no);
            goto bad;
        }
        if (shifted < 0 || (uint64_t)shifted + (uint64_t)bytes > 0x100000000ull) {
            if (!enabled) continue;
            snprintf(err, errn, "line %d: the offset is out of range", line_no);
            goto bad;
        }
        if (use_sec) {
            if (cur < 0 || has_title) {
                if (total < max_secs) {
                    CheatSection *cs = &secs[total];
                    memset(cs, 0, sizeof(*cs));
                    if (has_title) snprintf(cs->name, sizeof(cs->name), "%s", title);
                    else snprintf(cs->name, sizeof(cs->name), "Cheat %d", total + 1);
                    cs->on = enabled;
                    cur = total++;
                } else if (max_secs > 0) cur = max_secs - 1;
                has_title = false;
                title[0] = 0;
            }
            if (cur >= 0) secs[cur].records++;
        }
        bool include = keep ? (cur >= 0 && cur < keep_n && keep[cur]) : enabled;
        if (include) {
            if (!ips_push(out, (uint32_t)shifted, (uint32_t)bytes, dst, 0)) {
                snprintf(err, errn, "not enough memory");
                goto bad;
            }
            used += (size_t)bytes;
        }
    }
    if (!out->have_id) {
        snprintf(err, errn, "it has no @nsobid line");
        goto bad;
    }
    if (sec_count) *sec_count = total;
    return true;
bad:
    ips_free(out);
    if (sec_count) *sec_count = 0;
    return false;
}

bool pchtxt_parse(const char *text, size_t n, IpsPatch *out, char *err, size_t errn) {
    return pchtxt_core(text, n, NULL, 0, out, NULL, 0, NULL, err, errn);
}

bool pchtxt_parse_sel(const char *text, size_t n, const bool *keep, int keep_n, IpsPatch *out, char *err,
                      size_t errn) {
    if (!keep) return pchtxt_parse(text, n, out, err, errn);
    CheatSection tmp[CHEAT_MAX_SECTIONS];
    int cnt = 0;
    return pchtxt_core(text, n, keep, keep_n, out, tmp, CHEAT_MAX_SECTIONS, &cnt, err, errn);
}

int pchtxt_sections(const char *text, size_t n, CheatSection *out, int max, char *err, size_t errn) {
    IpsPatch tmp;
    int cnt = 0;
    if (!pchtxt_core(text, n, NULL, 0, &tmp, out, max, &cnt, err, errn)) return -1;
    ips_free(&tmp);
    return cnt;
}

static bool ips_apply(NsoImage *nso, const IpsPatch *p, unsigned *mask, unsigned *grown, char *err, size_t errn) {
    for (int i = 0; i < p->count; i++) {
        const IpsRecord *r = &p->rec[i];
        uint64_t lo = r->offset < 0x100 ? 0x100 : r->offset, end = (uint64_t)r->offset + r->size;
        while (lo < end) {
            uint64_t addr = lo - 0x100;
            int seg = -1;
            uint64_t limit = 0;
            for (int s = 0; s < 3; s++) {
                uint64_t lim = s < 2 ? nso->mem[s + 1] : (uint64_t)nso->mem[2] + nso->size[2] + nso->bss_size;
                if (nso->mem[s] <= addr && addr < lim) seg = s, limit = lim;
            }
            if (seg < 0 || limit > nso->image_size) {
                snprintf(err, errn, "it writes outside the module (at 0x%llx)", (unsigned long long)lo);
                return false;
            }
            uint64_t n = end - lo < limit - addr ? end - lo : limit - addr, need = addr - nso->mem[seg] + n;
            if (r->data) memcpy(nso->image + addr, r->data + (lo - r->offset), (size_t)n);
            else memset(nso->image + addr, r->fill, (size_t)n);
            if (need > nso->size[seg]) {
                if (seg == 2) nso->bss_size -= (uint32_t)(need - nso->size[seg]);
                nso->size[seg] = (uint32_t)need;
                *grown |= 1u << seg;
            }
            *mask |= 1u << seg;
            lo += n;
        }
    }
    return true;
}

typedef struct {
    char name[64];
    const uint8_t *data;
    size_t size;
    uint8_t *own;
} PfsFile;

static int cmp_pfs(const void *a, const void *b) { return strcmp(((const PfsFile *)a)->name, ((const PfsFile *)b)->name); }

static bool pfs0_write(PfsFile *files, int n, size_t min_size, uint8_t **out, size_t *out_size) {
    qsort(files, (size_t)n, sizeof(*files), cmp_pfs);
    size_t strings = 0;
    for (int i = 0; i < n; i++) strings += strlen(files[i].name) + 1;
    size_t head = 0x10 + 0x18 * (size_t)n + strings;
    size_t padded_head = align_up(head, 0x20);
    strings += padded_head - head;
    size_t data = 0;
    for (int i = 0; i < n; i++) data += files[i].size;
    size_t unpadded = padded_head + data, total = stage_image_size(unpadded);
    if (total < min_size) total = min_size;
    uint8_t *img = calloc(1, total);
    if (!img) return false;
    memcpy(img, "PFS0", 4);
    wr32(img + 4, (uint32_t)n);
    wr32(img + 8, (uint32_t)strings);
    size_t so = 0, dofs = 0;
    for (int i = 0; i < n; i++) {
        uint8_t *e = img + 0x10 + 0x18 * (size_t)i;
        wr64(e, dofs);
        wr64(e + 8, files[i].size);
        wr32(e + 16, (uint32_t)so);
        memcpy(img + 0x10 + 0x18 * (size_t)n + so, files[i].name, strlen(files[i].name) + 1);
        so += strlen(files[i].name) + 1;
        memcpy(img + padded_head + dofs, files[i].data, files[i].size);
        dofs += files[i].size;
    }
    *out = img;
    *out_size = total;
    return true;
}

typedef struct {
    IpsPatch patch;
    uint8_t id[32];
    char module[16];
    char name[96];
    bool used;
} LoadedPatch;

static bool module_list_has(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, name, n)) return true;
        p = e ? e + 1 : NULL;
    }
    return false;
}

static void list_add(char *list, size_t cap, const char *name) {
    if (!module_list_has(list, name))
        snprintf(list + strlen(list), cap - strlen(list), "%s%s", list[0] ? "," : "", name);
}

static bool replace_file(const char *path, const uint8_t *data, size_t size, char *err, size_t errn) {
    char part[320], old[320];
    snprintf(part, sizeof(part), "%s.part", path);
    snprintf(old, sizeof(old), "%s.old", path);
    vfs_delete(VFS_SD, part);
    VfsFile *f = vfs_create(VFS_SD, part, 0) == 0 ? vfs_open(VFS_SD, part, true) : NULL;
    bool ok = f && vfs_write(f, 0, data, size) == 0 && vfs_flush(f) == 0 && vfs_size(f) == (int64_t)size;
    if (f) vfs_close(f);
    if (ok) {
        void *back = NULL;
        size_t bn = 0;
        ok = read_blob(VFS_SD, part, size + 1, &back, &bn) && bn == size && !memcmp(back, data, size);
        free(back);
    }
    if (!ok) {
        vfs_delete(VFS_SD, part);
        snprintf(err, errn, "%s could not be written (or did not read back): %s", path, vfs_last_error());
        return false;
    }
    vfs_delete(VFS_SD, old);
    if (exists(path, false, NULL) && vfs_rename(VFS_SD, path, old) != 0) {
        vfs_delete(VFS_SD, part);
        snprintf(err, errn, "%s could not be moved aside.", path);
        return false;
    }
    if (vfs_rename(VFS_SD, part, path) != 0) {
        vfs_rename(VFS_SD, old, path);
        snprintf(err, errn, "The new %s could not be moved into place.", path);
        return false;
    }
    vfs_delete(VFS_SD, old);
    return true;
}


static bool code_apply(const char *exefs_path, const char *game_dir, FileList *modules, FileList *stubs,
                       FileList *patches, ModResult *res, char *changed, size_t cn, char *added, size_t an, char *err,
                       size_t errn) {
    changed[0] = added[0] = 0;
    if (!modules->n && !stubs->n && !patches->n) return true;
    void *img_v = NULL;
    size_t img_n = 0;
    if (!read_blob(VFS_SD, exefs_path, EXEFS_MAX, &img_v, &img_n)) {
        snprintf(err, errn, "The game's exefs.nsp could not be read.");
        return false;
    }
    uint8_t *img = img_v;
    Pfs0Entry ent[PFS_MAX];
    int ne = pfs0_list(img, img_n, ent, PFS_MAX);
    PfsFile files[PFS_MAX + 16];
    LoadedPatch *lp = calloc((size_t)(patches->n ? patches->n : 1), sizeof(*lp));
    int nf = 0, nlp = 0;
    bool ok = false, main_whole = false;
    char kept_dir[300];
    snprintf(kept_dir, sizeof(kept_dir), "%s/" CODE_DIR, game_dir);
    if (ne <= 0 || !lp) {
        snprintf(err, errn, "The game's exefs.nsp isn't an ExeFS image SeedSwap can read.");
        goto out;
    }
    for (int i = 0; i < ne; i++) {
        snprintf(files[nf].name, sizeof(files[nf].name), "%s", ent[i].name);
        files[nf].data = img + ent[i].offset;
        files[nf].size = (size_t)ent[i].size;
        files[nf].own = NULL;
        nf++;
    }
    for (int i = 0; i < patches->n; i++) {
        const ModFile *f = &patches->v[i];
        void *d = NULL;
        size_t dn = 0;
        LoadedPatch *L = &lp[nlp];
        const char *base = strrchr(f->rel, '/');
        base = base ? base + 1 : f->rel;
        snprintf(L->name, sizeof(L->name), "%s", base);
        char why[160] = "";
        bool good = read_blob(VFS_SD, f->src, PATCH_MAX, &d, &dn);
        if (good && !strcasecmp(ext(base), ".pchtxt")) {
            good = f->keep ? pchtxt_parse_sel(d, dn, f->keep, f->keep_n, &L->patch, why, sizeof(why))
                           : pchtxt_parse(d, dn, &L->patch, why, sizeof(why));
            if (good) memcpy(L->id, L->patch.build_id, 32);
        } else if (good) {
            size_t stem = strlen(base) - strlen(ext(base));
            char mod[16];
            snprintf(mod, sizeof(mod), "%.*s", (int)(stem < 15 ? stem : 15), base);
            if (stem < 16 && is_module(mod)) snprintf(L->module, sizeof(L->module), "%s", mod);
            else good = build_id(base, stem, L->id);
            if (!good) snprintf(why, sizeof(why), "its name isn't a build ID");
            else good = ips_parse(d, dn, &L->patch, why, sizeof(why));
        } else snprintf(why, sizeof(why), "it could not be read");
        free(d);
        if (!good) {
            snprintf(err, errn, "The patch %s can't be used: %s.", base, why);
            goto out;
        }
        nlp++;
    }
    for (int k = 0; k < nf; k++) {
        PfsFile *pf = &files[k];
        if (!is_module(pf->name)) continue;
        const ModFile *rep = NULL, *stub = NULL;
        for (int i = 0; i < modules->n; i++)
            if (!strcmp(modules->v[i].rel, pf->name) && (!rep || modules->v[i].order >= rep->order)) rep = &modules->v[i];
        for (int i = 0; i < stubs->n; i++)
            if (!strcmp(stubs->v[i].rel, pf->name) && (!stub || stubs->v[i].order >= stub->order)) stub = &stubs->v[i];
        if (stub && (!rep || stub->order >= rep->order)) {
            if (!strcmp(pf->name, "main")) main_whole = true;
            list_add(changed, cn, pf->name);
            pf->size = (size_t)-1;
            res->modules++;
            continue;
        }
        if (rep) {
            void *d = NULL;
            size_t dn = 0;
            if (!read_blob(VFS_SD, rep->src, EXEFS_MAX, &d, &dn) || dn < 0x100 || memcmp(d, "NSO0", 4)) {
                free(d);
                snprintf(err, errn, "The mod's %s isn't a module SeedSwap can use.", pf->name);
                goto out;
            }
            NsoImage chk;
            char why[120];
            if (nso_load(d, dn, &chk, why, sizeof(why)) != 0) {
                free(d);
                snprintf(err, errn, "The mod's %s doesn't load: %s.", pf->name, why);
                goto out;
            }
            nso_free(&chk);
            if (!strcmp(pf->name, "main")) main_whole = true;
            pf->own = d;
            pf->data = d;
            pf->size = dn;
            list_add(changed, cn, pf->name);
            res->modules++;
            continue;
        }
        bool any = false;
        for (int i = 0; i < nlp; i++)
            any |= (pf->size >= 0x60 && !memcmp(pf->data + 0x40, lp[i].id, 32)) || !strcmp(lp[i].module, pf->name);
        if (!any) continue;
        NsoImage nso;
        char why[120];
        if (nso_load(pf->data, pf->size, &nso, why, sizeof(why)) != 0) {
            snprintf(err, errn, "The game's %s doesn't load: %s.", pf->name, why);
            goto out;
        }
        unsigned mask = 0, grown = 0;
        for (int i = 0; i < nlp; i++) {
            if (memcmp(nso.build_id, lp[i].id, 32) && strcmp(lp[i].module, pf->name)) continue;
            char e2[120];
            if (!ips_apply(&nso, &lp[i].patch, &mask, &grown, e2, sizeof(e2))) {
                nso_free(&nso);
                snprintf(err, errn, "The patch %s can't be applied to %s: %s.", lp[i].name, pf->name, e2);
                goto out;
            }
            if (!lp[i].used) res->patches++;
            lp[i].used = true;
        }
        if (mask) {
            uint8_t *nb = NULL;
            size_t nn = 0;
            if (nso_build(&nso, mask, &nb, &nn) != 0) {
                nso_free(&nso);
                snprintf(err, errn, "The patched %s could not be written.", pf->name);
                goto out;
            }
            for (int sg = 0; sg < 3; sg++)
                if (grown & (1u << sg)) wr32(nb + 0x18 + 0x10 * sg, nso.size[sg]);
            if (grown) wr32(nb + 0x3c, nso.bss_size);
            pf->own = nb;
            pf->data = nb;
            pf->size = nn;
            list_add(changed, cn, pf->name);
            res->modules++;
        }
        nso_free(&nso);
    }
    for (int i = 0; i < modules->n; i++) {
        const ModFile *m = &modules->v[i];
        bool have = false, later = false;
        for (int k = 0; k < nf; k++) have |= !strcmp(files[k].name, m->rel);
        for (int j = 0; j < modules->n; j++) later |= j != i && !strcmp(modules->v[j].rel, m->rel) && modules->v[j].order > m->order;
        if (have || later || nf >= PFS_MAX + 16) continue;
        void *d = NULL;
        size_t dn = 0;
        if (!read_blob(VFS_SD, m->src, EXEFS_MAX, &d, &dn) || dn < 0x100 || memcmp(d, "NSO0", 4)) {
            free(d);
            snprintf(err, errn, "The mod's %s isn't a module SeedSwap can use.", m->rel);
            goto out;
        }
        snprintf(files[nf].name, sizeof(files[nf].name), "%s", m->rel);
        files[nf].data = files[nf].own = d;
        files[nf].size = dn;
        nf++;
        list_add(added, an, m->rel);
        res->modules++;
    }
    for (int i = 0; i < nlp; i++)
        if (!lp[i].used) {
            res->unmatched++;
            app_log("mods: %s matches none of the game's modules (another version?)", lp[i].name);
        }
    if (!changed[0] && !added[0]) {
        ok = true;
        goto out;
    }
    mkdirs(VFS_SD, kept_dir);
    for (int i = 0; i < ne; i++) {
        if (!module_list_has(changed, ent[i].name)) continue;
        char p[340];
        snprintf(p, sizeof(p), "%s/%s", kept_dir, ent[i].name);
        if (!replace_file(p, img + ent[i].offset, (size_t)ent[i].size, err, errn)) goto out;
    }
    {
        PfsFile keep[PFS_MAX + 16];
        int nk = 0;
        for (int k = 0; k < nf; k++)
            if (files[k].size != (size_t)-1) keep[nk++] = files[k];
        uint8_t *out_img = NULL;
        size_t out_n = 0;
        if (!pfs0_write(keep, nk, img_n, &out_img, &out_n)) {
            snprintf(err, errn, "Not enough memory for the new code image.");
            goto out;
        }
        char old_key[17] = "", new_key[17] = "";
        bool have_key = compat_image_key(exefs_path, old_key);
        char key_file[340];
        snprintf(key_file, sizeof(key_file), "%s/compat-key", kept_dir);
        vfs_delete(VFS_SD, key_file);
        if (have_key && main_whole && !write_text(VFS_SD, key_file, old_key)) {
            free(out_img);
            snprintf(err, errn, "%s could not be written.", key_file);
            goto out;
        }
        ok = replace_file(exefs_path, out_img, out_n, err, errn);
        free(out_img);
        if (ok && have_key && !main_whole && compat_image_key(exefs_path, new_key))
            compat_rekey(game_dir, old_key, new_key);
    }
out:
    for (int k = 0; k < nf; k++) free(files[k].own);
    for (int i = 0; i < nlp; i++) ips_free(&lp[i].patch);
    free(lp);
    free(img);
    return ok;
}

static bool code_undo(const char *exefs_path, const char *game_dir, const char *changed, const char *added, char *err,
                      size_t errn) {
    if (!changed[0] && !added[0]) return true;
    void *img_v = NULL;
    size_t img_n = 0;
    if (!read_blob(VFS_SD, exefs_path, EXEFS_MAX, &img_v, &img_n)) {
        snprintf(err, errn, "The game's exefs.nsp could not be read.");
        return false;
    }
    uint8_t *img = img_v;
    Pfs0Entry ent[PFS_MAX];
    int ne = pfs0_list(img, img_n, ent, PFS_MAX);
    PfsFile files[PFS_MAX + 16];
    int nf = 0;
    bool ok = false;
    if (ne <= 0) {
        snprintf(err, errn, "The game's exefs.nsp isn't an ExeFS image SeedSwap can read.");
        goto out;
    }
    for (int i = 0; i < ne; i++) {
        if (module_list_has(added, ent[i].name) || module_list_has(changed, ent[i].name)) continue;
        snprintf(files[nf].name, sizeof(files[nf].name), "%s", ent[i].name);
        files[nf].data = img + ent[i].offset;
        files[nf].size = (size_t)ent[i].size;
        files[nf].own = NULL;
        nf++;
    }
    for (const char *p = changed; *p && nf < PFS_MAX + 16;) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char name[64], path[360];
        snprintf(name, sizeof(name), "%.*s", (int)len, p);
        snprintf(path, sizeof(path), "%s/" CODE_DIR "/%s", game_dir, name);
        void *d = NULL;
        size_t dn = 0;
        if (!read_blob(VFS_SD, path, EXEFS_MAX, &d, &dn) || dn < 0x100) {
            free(d);
            snprintf(err, errn, "The game's own %s (kept in %s) could not be read, so the code mods can't be taken off.",
                     name, path);
            goto out;
        }
        snprintf(files[nf].name, sizeof(files[nf].name), "%s", name);
        files[nf].data = files[nf].own = d;
        files[nf].size = dn;
        nf++;
        p = e ? e + 1 : p + len;
    }
    {
        uint8_t *out_img = NULL;
        size_t out_n = 0;
        if (!pfs0_write(files, nf, 0, &out_img, &out_n)) {
            snprintf(err, errn, "Not enough memory for the code image.");
            goto out;
        }
        char old_key[17] = "", new_key[17] = "", key_file[340];
        snprintf(key_file, sizeof(key_file), "%s/" CODE_DIR "/compat-key", game_dir);
        char *kept = read_text(VFS_SD, key_file, 64);
        bool have_key = kept && strlen(kept) == 16 ? (snprintf(old_key, sizeof(old_key), "%s", kept), true)
                                                    : compat_image_key(exefs_path, old_key);
        free(kept);
        ok = replace_file(exefs_path, out_img, out_n, err, errn);
        free(out_img);
        if (ok && have_key && compat_image_key(exefs_path, new_key)) compat_rekey(game_dir, old_key, new_key);
        if (ok) vfs_delete(VFS_SD, key_file);
    }
    if (ok)
        for (const char *p = changed; *p;) {
            const char *e = strchr(p, ',');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            char path[360];
            snprintf(path, sizeof(path), "%s/" CODE_DIR "/%.*s", game_dir, (int)len, p);
            vfs_delete(VFS_SD, path);
            p = e ? e + 1 : p + len;
        }
out:
    for (int k = 0; k < nf; k++) free(files[k].own);
    free(img);
    return ok;
}

static int cmp_romfs(const void *a, const void *b) {
    const ModFile *x = a, *y = b;
    int c = strcmp(x->rel, y->rel);
    return c ? c : x->order - y->order;
}

static void romfs_dedupe(FileList *l) {
    if (l->n > 1) qsort(l->v, (size_t)l->n, sizeof(*l->v), cmp_romfs);
    int o = 0;
    for (int i = 0; i < l->n; i++) {
        if (i + 1 < l->n && !strcmp(l->v[i].rel, l->v[i + 1].rel)) {
            free(l->v[i].rel);
            free(l->v[i].src);
            continue;
        }
        l->v[o++] = l->v[i];
    }
    l->n = o;
}

typedef struct {
    ProgressFn cb;
    uint64_t done, total;
    float from, to;
} Prog;

static bool prog(Prog *p, const char *text) {
    if (!p->cb) return true;
    float f = p->total ? p->from + (p->to - p->from) * (float)((double)p->done / (double)p->total) : p->from;
    return p->cb(f, text);
}

static bool copy_in(VfsFile *dst, uint64_t at, const ModFile *f, uint8_t sha[32], uint8_t *buf, Prog *pg, char *err,
                    size_t errn) {
    VfsFile *src = vfs_open(VFS_SD, f->src, false);
    if (!src) {
        snprintf(err, errn, "%s could not be opened.", f->src);
        return false;
    }
    Sha256 ctx;
    sha256_init(&ctx);
    bool ok = vfs_size(src) == (int64_t)f->size;
    if (!ok) snprintf(err, errn, "%s changed size while the mods were being built in.", f->src);
    for (uint64_t p = 0; ok && p < f->size;) {
        size_t n = f->size - p > CHUNK ? CHUNK : (size_t)(f->size - p);
        size_t got = 0;
        ok = vfs_read(src, (int64_t)p, buf, n, &got) == 0 && got == n && vfs_write(dst, (int64_t)(at + p), buf, n) == 0;
        if (!ok) snprintf(err, errn, "%s could not be copied into romfs.bin: %s", f->rel, vfs_last_error());
        sha256_update(&ctx, buf, n);
        p += n;
        pg->done += n;
        if (ok && !prog(pg, "Copying the mods' files…")) {
            snprintf(err, errn, "已停止。");
            ok = false;
        }
    }
    sha256_final(&ctx, sha);
    vfs_close(src);
    return ok;
}

typedef struct {
    FileList romfs, modules, stubs, patches;
    char *names;
} Gathered;

static void names_add(char **s, const char *name, uint32_t fp) {
    size_t have = *s ? strlen(*s) : 0, need = have + strlen(name) + 11;
    char *p = realloc(*s, need);
    if (!p) return;
    snprintf(p + have, need - have, "%s%s:%08x", have ? "/" : "", name, (unsigned)fp);
    *s = p;
}

static void gathered_free(Gathered *g) {
    free(g->names);
    g->names = NULL;
    list_free(&g->romfs);
    list_free(&g->modules);
    list_free(&g->stubs);
    list_free(&g->patches);
}

static bool gather(uint64_t tid, const ModSet *set, const char *names, Gathered *g, char *err, size_t errn) {
    memset(g, 0, sizeof(*g));
    char dir[96], cdir[96];
    bool have_dir = title_dir(tid, dir, sizeof(dir));
    bool have_cdir = cheat_dir(tid, cdir, sizeof(cdir));
    if (!have_dir && !have_cdir) return true;
    for (int i = 0; set && i < set->count; i++) {
        const ModInfo *m = &set->mods[i];
        if (names ? !in_list(names, m->name) : (!m->on || m->problem[0])) continue;
        if (m->is_cheat) {
            if (!have_cdir) {
                snprintf(err, errn, "%s: cheat folder is missing.", m->name);
                gathered_free(g);
                return false;
            }
            char p[PATH_LEN];
            snprintf(p, sizeof(p), "%s/%s", cdir, m->name);
            ModInfo again = *m;
            if (!cheat_read(p, m->name, &again, true)) {
                snprintf(err, errn, "%s: %s", m->name, again.problem);
                gathered_free(g);
                return false;
            }
            int64_t sz = 0;
            if (!exists(p, false, &sz) || sz < 0) sz = 0;
            if (!list_push(&g->patches, m->name, p, (uint64_t)sz, i)) {
                snprintf(err, errn, "Not enough memory for the cheats.");
                gathered_free(g);
                return false;
            }
            if (again.is_pchtxt && again.cheat_count > 0) {
                bool *keep = malloc((size_t)again.cheat_count * sizeof(bool));
                if (!keep) {
                    snprintf(err, errn, "Not enough memory for the cheats.");
                    gathered_free(g);
                    return false;
                }
                for (int k = 0; k < again.cheat_count; k++) keep[k] = again.cheats[k].on;
                g->patches.v[g->patches.n - 1].keep = keep;
                g->patches.v[g->patches.n - 1].keep_n = again.cheat_count;
            }
            names_add(&g->names, m->name, again.fingerprint);
            continue;
        }
        if (!have_dir) {
            snprintf(err, errn, "%s: mod folder is missing.", m->name);
            gathered_free(g);
            return false;
        }
        char p[PATH_LEN];
        snprintf(p, sizeof(p), "%s/%s", dir, m->name);
        ModInfo again = *m;
        again.problem[0] = 0;
        read_mod(p, tid, &again, i, &g->romfs, &g->modules, &g->stubs, &g->patches);
        if (again.problem[0]) {
            snprintf(err, errn, "%s: %s", m->name, again.problem);
            gathered_free(g);
            return false;
        }
        names_add(&g->names, m->name, again.fingerprint);
    }
    romfs_dedupe(&g->romfs);
    return true;
}

static bool header_write(VfsFile *rf, const uint8_t h[0x50]) {
    uint8_t back[0x50];
    return vfs_write(rf, 8, h + 8, 0x48) == 0 && vfs_flush(rf) == 0 && read_at(rf, 0, back, 0x50) && !memcmp(back, h, 0x50);
}

static bool apply_gathered(const char *folder, const char *game_dir, Gathered *g, ProgressFn cb, ModResult *res,
                           char *err, size_t errn) {
    char romfs[300], exefs[300];
    snprintf(romfs, sizeof(romfs), "%s/romfs.bin", folder);
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    char *ini = ini_read(game_dir);
    bool ok = false, header_done = false;
    VfsFile *rf = NULL;
    ModPlan plan = {0};
    uint8_t *buf = NULL;
    uint8_t (*sha)[32] = NULL;
    char changed[256] = "", added[256] = "";
    if (g->romfs.n) {
        rf = vfs_open(VFS_SD, romfs, true);
        int64_t size = rf ? vfs_size(rf) : -1;
        uint8_t header[0x50];
        if (!rf || size < 0x50 || !read_at(rf, 0, header, 0x50)) {
            snprintf(err, errn, "The game's romfs.bin could not be opened: %s", vfs_last_error());
            goto out;
        }
        uint64_t append_at = (uint64_t)size;
        char last[200] = "";
        uint8_t last_h[0x50];
        int64_t last_size = ini_get_i64(ini, "last_size", -1);
        if (ini_get(ini, "last_header", last, sizeof(last)) && unhex(last, last_h, 0x50) && !memcmp(last_h, header, 0x50) &&
            last_size >= 0x50 && last_size <= size)
            append_at = (uint64_t)last_size;
        if (!romfs_mod_plan(rf, header, align_up(append_at, 16), g->romfs.v, g->romfs.n, &plan, err, errn)) goto out;
        uint64_t need = plan.new_size > (uint64_t)size ? plan.new_size - (uint64_t)size : 0;
        int64_t free_space = vfs_free_space(VFS_SD);
        if (free_space >= 0 && (uint64_t)free_space < need + 16 * 1024 * 1024) {
            char a[32];
            fmt_bytes((int64_t)need, a, sizeof(a));
            snprintf(err, errn, "Not enough free space on the SD card (the mods need about %s).", a);
            goto out;
        }
        char hex[0xa1];
        hexs(header, 0x50, hex);
        ini_set(&ini, "state", "applying");
        ini_set(&ini, "romfs_header", hex);
        hexs(plan.new_header, 0x50, hex);
        ini_set(&ini, "romfs_new", hex);
        char v[32];
        snprintf(v, sizeof(v), "%lld", (long long)append_at);
        ini_set(&ini, "romfs_size", v);
        if (!ini_write(game_dir, ini)) {
            snprintf(err, errn, "无法写入 mods.ini。");
            goto out;
        }
        buf = malloc(CHUNK);
        sha = calloc((size_t)g->romfs.n, 32);
        if (!buf || !sha) {
            snprintf(err, errn, "Not enough memory for the mods.");
            goto out;
        }
        Prog pg = {cb, 0, 0, 0.02f, 0.8f};
        for (int i = 0; i < g->romfs.n; i++) pg.total += g->romfs.v[i].size;
        uint64_t cursor = plan.data_at;
        if (cursor > (uint64_t)size && !zero_fill(rf, (uint64_t)size, cursor)) {
            snprintf(err, errn, "romfs.bin could not be written: %s", vfs_last_error());
            goto out;
        }
        for (int i = 0; i < g->romfs.n; i++) {
            if (!zero_fill(rf, cursor, plan.offset[i]) ||
                !copy_in(rf, plan.offset[i], &g->romfs.v[i], sha[i], buf, &pg, err, errn)) {
                if (!err[0]) snprintf(err, errn, "romfs.bin could not be written: %s", vfs_last_error());
                goto out;
            }
            cursor = plan.offset[i] + g->romfs.v[i].size;
        }
        uint8_t want[32], got[32];
        sha256(plan.tables, plan.tables_size, want);
        if (!zero_fill(rf, cursor, plan.tables_at) ||
            vfs_write(rf, (int64_t)plan.tables_at, plan.tables, plan.tables_size) != 0 || vfs_flush(rf) != 0 ||
            !sha_region(rf, plan.tables_at, plan.tables_size, got) || memcmp(want, got, 32)) {
            snprintf(err, errn, "The new RomFS tables could not be written (or did not read back).");
            goto out;
        }
        if (cb) cb(0.82f, "Pointing romfs.bin at the mods…");
        header_done = true;
        if (!header_write(rf, plan.new_header)) {
            snprintf(err, errn, "romfs.bin's header could not be written.");
            goto out;
        }
        pg.done = 0;
        pg.from = 0.84f;
        pg.to = 0.95f;
        Tables back;
        if (!tables_read(rf, plan.new_header, 0, 0, &back)) {
            snprintf(err, errn, "romfs.bin's new tables don't read back; the mods were taken off again.");
            goto out;
        }
        for (int i = 0; i < g->romfs.n; i++) {
            uint64_t at = 0, len = 0;
            if (!romfs_lookup(&back, g->romfs.v[i].rel, &at, &len) || at != plan.offset[i] ||
                len != g->romfs.v[i].size || !sha_region(rf, at, len, got) || memcmp(got, sha[i], 32)) {
                snprintf(err, errn, "romfs.bin doesn't read back as intended (%.80s); the mods were taken off again.",
                         g->romfs.v[i].rel);
                tables_free(&back);
                goto out;
            }
            pg.done += len;
            prog(&pg, "Reading the mods back…");
        }
        tables_free(&back);
        res->replaced = plan.replaced;
        res->added = plan.added;
        res->bytes = (int64_t)(plan.new_size - plan.data_at);
    }
    if (cb) cb(0.96f, "Building the code mods…");
    if (!code_apply(exefs, game_dir, &g->modules, &g->stubs, &g->patches, res, changed, sizeof(changed), added,
                    sizeof(added), err, errn))
        goto out;
    ini_set(&ini, "state", NULL);
    ini_set(&ini, "applied", g->names);
    ini_set(&ini, "code_changed", changed[0] ? changed : NULL);
    ini_set(&ini, "code_added", added[0] ? added : NULL);
    if (!g->romfs.n) {
        ini_set(&ini, "romfs_header", NULL);
        ini_set(&ini, "romfs_new", NULL);
        ini_set(&ini, "romfs_size", NULL);
    }
    if (!ini_write(game_dir, ini)) {
        snprintf(err, errn, "无法写入 mods.ini。");
        if (changed[0] || added[0]) {
            char e2[200];
            code_undo(exefs, game_dir, changed, added, e2, sizeof(e2));
        }
        goto out;
    }
    if (res->unmatched)
        snprintf(res->note, sizeof(res->note), "%d patch%s %s for another version of the game and %s left out.",
                 res->unmatched, res->unmatched == 1 ? "" : "es", res->unmatched == 1 ? "is" : "are",
                 res->unmatched == 1 ? "was" : "were");
    ok = true;
out:
    if (!ok && header_done && rf) header_write(rf, plan.old_header);
    if (!ok && g->romfs.n) {
        ini_set(&ini, "state", NULL);
        ini_set(&ini, "applied", NULL);
        ini_set(&ini, "romfs_header", NULL);
        ini_set(&ini, "romfs_new", NULL);
        ini_set(&ini, "romfs_size", NULL);
        ini_write(game_dir, ini);
    }
    if (rf) vfs_close(rf);
    plan_free(&plan);
    free(buf);
    free(sha);
    free(ini);
    return ok;
}

bool mods_remove(const char *folder, const char *game_dir, char *err, size_t errn) {
    char *ini = ini_read(game_dir);
    char hex[200] = "", changed[256] = "", added[256] = "";
    ini_get(ini, "romfs_header", hex, sizeof(hex));
    ini_get(ini, "code_changed", changed, sizeof(changed));
    ini_get(ini, "code_added", added, sizeof(added));
    char exefs[300], romfs[300];
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    snprintf(romfs, sizeof(romfs), "%s/romfs.bin", folder);
    bool ok = true;
    if (changed[0] || added[0]) {
        ok = code_undo(exefs, game_dir, changed, added, err, errn);
        if (ok) {
            ini_set(&ini, "code_changed", NULL);
            ini_set(&ini, "code_added", NULL);
        }
    }
    if (ok && hex[0]) {
        uint8_t h[0x50], mine[0x50], now[0x50];
        char mine_hex[200] = "";
        ini_get(ini, "romfs_new", mine_hex, sizeof(mine_hex));
        VfsFile *rf = vfs_open(VFS_SD, romfs, true);
        ok = rf && unhex(hex, h, 0x50) && read_at(rf, 0, now, 0x50);
        bool ours = ok && unhex(mine_hex, mine, 0x50) && !memcmp(now, mine, 0x50);
        bool reuse = ok && (ours || !memcmp(now, h, 0x50));
        if (ok && ours) ok = header_write(rf, h);
        if (rf) vfs_close(rf);
        if (!ok) snprintf(err, errn, "romfs.bin's own header could not be written back.");
        else {
            char size[32] = "";
            ini_get(ini, "romfs_size", size, sizeof(size));
            ini_set(&ini, "last_header", reuse ? hex : NULL);
            ini_set(&ini, "last_size", reuse && size[0] ? size : NULL);
            ini_set(&ini, "romfs_header", NULL);
            ini_set(&ini, "romfs_new", NULL);
            ini_set(&ini, "romfs_size", NULL);
            if (!reuse) app_log("mods: romfs.bin of %s changed since the mods were built in; its header stays", folder);
        }
    }
    if (ok) {
        ini_set(&ini, "applied", NULL);
        ini_set(&ini, "state", NULL);
        ini_set(&ini, "code_off", NULL);
    }
    if (!ini_write(game_dir, ini) && ok) {
        snprintf(err, errn, "无法写入 mods.ini。");
        ok = false;
    }
    free(ini);
    if (ok) app_log("mods: taken off %s", folder);
    else app_log("ERROR mods: not taken off %s: %s", folder, err);
    return ok;
}

bool mods_apply(const char *folder, const char *game_dir, uint64_t title_id, const ModSet *set, ProgressFn cb,
                ModResult *res, char *err, size_t errn) {
    memset(res, 0, sizeof(*res));
    err[0] = 0;
    if (mods_built_in(game_dir)) {
        if (cb) cb(0.01f, "Taking the mods off…");
        if (!mods_remove(folder, game_dir, err, errn)) return false;
    }
    Gathered g;
    if (!gather(title_id, set, NULL, &g, err, errn)) return false;
    bool ok = !g.romfs.n && !g.modules.n && !g.stubs.n && !g.patches.n
                  ? true
                  : apply_gathered(folder, game_dir, &g, cb, res, err, errn);
    if (ok)
        app_log("mods: %s built into %s: %d file%s replaced, %d added (%lld bytes), %d module%s, %d patch%s%s",
                g.names ? g.names : "none", folder, res->replaced, res->replaced == 1 ? "" : "s", res->added,
                (long long)res->bytes, res->modules, res->modules == 1 ? "" : "s", res->patches,
                res->patches == 1 ? "" : "es", res->unmatched ? " (some for another version)" : "");
    else app_log("ERROR mods: not built in: %s", err);
    gathered_free(&g);
    return ok;
}

bool mods_code_off(const char *folder, const char *game_dir, bool *was_on, char *err, size_t errn) {
    *was_on = false;
    char *ini = ini_read(game_dir);
    char changed[256] = "", added[256] = "", exefs[300];
    ini_get(ini, "code_changed", changed, sizeof(changed));
    ini_get(ini, "code_added", added, sizeof(added));
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    bool ok = true;
    if (changed[0] || added[0]) {
        ok = code_undo(exefs, game_dir, changed, added, err, errn);
        if (ok) {
            ini_set(&ini, "code_changed", NULL);
            ini_set(&ini, "code_added", NULL);
            ini_set(&ini, "code_off", "1");
            ok = ini_write(game_dir, ini);
            *was_on = true;
        }
    }
    free(ini);
    return ok;
}

static char *plain_names(const char *applied) {
    size_t n = strlen(applied) + 1;
    char *out = malloc(n);
    if (!out) return NULL;
    out[0] = 0;
    for (const char *p = applied; *p;) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        const char *colon = memchr(p, ':', len);
        size_t nl = colon ? (size_t)(colon - p) : len;
        snprintf(out + strlen(out), n - strlen(out), "%s%.*s", out[0] ? "/" : "", (int)nl, p);
        p = e ? e + 1 : p + len;
    }
    return out;
}

bool mods_code_on(const char *folder, const char *game_dir, uint64_t title_id, char *err, size_t errn) {
    char *ini = ini_read(game_dir);
    char off[8] = "";
    ini_get(ini, "code_off", off, sizeof(off));
    char *names = off[0] ? ini_dup(ini, "applied") : NULL;
    free(ini);
    if (!off[0]) return true;
    char *plain = names ? plain_names(names) : NULL;
    free(names);
    if (!plain) {
        snprintf(err, errn, "内存不足。");
        return false;
    }
    ModSet set;
    mods_scan(title_id, game_dir, &set);
    Gathered g;
    bool got = gather(title_id, &set, plain, &g, err, errn);
    mods_set_free(&set);
    free(plain);
    if (!got) return false;
    char changed[256] = "", added[256] = "", exefs[300];
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", folder);
    ModResult res = {0};
    bool ok = code_apply(exefs, game_dir, &g.modules, &g.stubs, &g.patches, &res, changed, sizeof(changed), added,
                         sizeof(added), err, errn);
    gathered_free(&g);
    if (!ok) return false;
    ini = ini_read(game_dir);
    ini_set(&ini, "code_changed", changed[0] ? changed : NULL);
    ini_set(&ini, "code_added", added[0] ? added : NULL);
    ini_set(&ini, "code_off", NULL);
    ok = ini_write(game_dir, ini);
    free(ini);
    return ok;
}

bool mods_suspend(const char *folder, const char *game_dir, char **names, char *err, size_t errn) {
    *names = NULL;
    if (!mods_built_in(game_dir)) return true;
    char *ini = ini_read(game_dir);
    char *applied = ini_dup(ini, "applied");
    free(ini);
    *names = applied ? plain_names(applied) : NULL;
    free(applied);
    if (mods_remove(folder, game_dir, err, errn)) return true;
    free(*names);
    *names = NULL;
    return false;
}

bool mods_resume(const char *folder, const char *game_dir, uint64_t title_id, const char *names, ProgressFn cb,
                 char *err, size_t errn) {
    if (!names || !names[0]) return true;
    ModSet set;
    mods_scan(title_id, game_dir, &set);
    Gathered g;
    bool got = gather(title_id, &set, names, &g, err, errn);
    mods_set_free(&set);
    if (!got) return false;
    ModResult res = {0};
    bool ok = apply_gathered(folder, game_dir, &g, cb, &res, err, errn);
    app_log(ok ? "mods: %s back in %s" : "ERROR mods: %s not back in %s", g.names ? g.names : "none", folder);
    gathered_free(&g);
    return ok;
}

#define KAIHEN_LIST "kaihen-files.txt"
#define KAIHEN_PATCHES "/kaihen/exefs_patches"

typedef struct {
    char *text;
    size_t len, cap;
} Lines;

static bool lines_add(Lines *l, const char *path) {
    size_t n = strlen(path) + 1;
    if (l->len + n + 1 > l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 4096;
        while (cap < l->len + n + 1) cap *= 2;
        char *t = realloc(l->text, cap);
        if (!t) return false;
        l->text = t;
        l->cap = cap;
    }
    memcpy(l->text + l->len, path, n - 1);
    l->text[l->len + n - 1] = '\n';
    l->len += n;
    l->text[l->len] = 0;
    return true;
}

static void patch_dir(uint64_t tid, int i, char *out, size_t n) {
    snprintf(out, n, KAIHEN_PATCHES "/seedswap-%016llx-%02d", (unsigned long long)tid, i);
}

static void kaihen_delete(const char *list, uint64_t tid) {
    for (const char *p = list; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char path[PATH_LEN];
        if (len && len < sizeof(path)) {
            memcpy(path, p, len);
            path[len] = 0;
            vfs_delete(VFS_SD, path);
        }
        p = e ? e + 1 : NULL;
    }
    char prefix[48];
    snprintf(prefix, sizeof(prefix), "seedswap-%016llx-", (unsigned long long)tid);
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, KAIHEN_PATCHES, &e, &n) != 0) return;
    for (int i = 0; i < n; i++) {
        if (!e[i].is_dir || strncasecmp(e[i].name, prefix, strlen(prefix))) continue;
        char d[320];
        snprintf(d, sizeof(d), KAIHEN_PATCHES "/%s", e[i].name);
        vfs_rmtree(VFS_SD, d);
    }
    free(e);
}

static void kaihen_clear(const char *rec_dir, uint64_t tid) {
    char p[300];
    snprintf(p, sizeof(p), "%s/" KAIHEN_LIST, rec_dir);
    char *t = read_text(VFS_SD, p, 16 * 1024 * 1024);
    kaihen_delete(t, tid);
    free(t);
    vfs_delete(VFS_SD, p);
}

static bool put_file(const char *src, const char *dst, uint64_t size, uint8_t *buf, Prog *pg, char *err, size_t errn) {
    char dir[PATH_LEN];
    snprintf(dir, sizeof(dir), "%s", dst);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = 0;
        mkdirs(VFS_SD, dir);
    }
    VfsFile *in = src ? vfs_open(VFS_SD, src, false) : NULL;
    VfsFile *out = (in || !src) && vfs_create(VFS_SD, dst, 0) == 0 ? vfs_open(VFS_SD, dst, true) : NULL;
    bool made = out != NULL, ok = (in || !src) && out;
    if (!ok) snprintf(err, errn, "%s could not be %s: %s", in || !src ? dst : src, in || !src ? "created" : "opened", vfs_last_error());
    for (uint64_t p = 0; ok && src && p < size;) {
        size_t n = size - p > CHUNK ? CHUNK : (size_t)(size - p), got = 0;
        ok = vfs_read(in, (int64_t)p, buf, n, &got) == 0 && got == n && vfs_write(out, (int64_t)p, buf, n) == 0;
        if (!ok) snprintf(err, errn, "%s could not be copied: %s", dst, vfs_last_error());
        p += n;
        pg->done += n;
        if (ok && !prog(pg, "Copying the mods' files…")) {
            snprintf(err, errn, "已停止。");
            ok = false;
        }
    }
    if (ok && vfs_flush(out) != 0) {
        snprintf(err, errn, "%s 无法写入：%s", dst, vfs_last_error());
        ok = false;
    }
    if (in) vfs_close(in);
    if (out) vfs_close(out);
    if (!ok && made) vfs_delete(VFS_SD, dst);
    return ok;
}

static bool ips32_bytes(const IpsPatch *p, uint8_t **out, size_t *n) {
    size_t cap = 16;
    for (int i = 0; i < p->count; i++) cap += p->rec[i].size + 6 * (p->rec[i].size / 0xffff + 1);
    uint8_t *b = malloc(cap), *o = b;
    if (!b) return false;
    memcpy(o, "IPS32", 5);
    o += 5;
    for (int i = 0; i < p->count; i++) {
        const IpsRecord *r = &p->rec[i];
        for (uint32_t at = 0; at < r->size;) {
            uint32_t len = r->size - at > 0xffff ? 0xffff : r->size - at, off = r->offset + at;
            if (off == 0x45454f46u) {
                free(b);
                return false;
            }
            if (at + len < r->size && off + len == 0x45454f46u) len--;
            o[0] = (uint8_t)(off >> 24), o[1] = (uint8_t)(off >> 16), o[2] = (uint8_t)(off >> 8), o[3] = (uint8_t)off;
            o[4] = (uint8_t)(len >> 8), o[5] = (uint8_t)len;
            if (r->data) memcpy(o + 6, r->data + at, len);
            else memset(o + 6, r->fill, len);
            o += 6 + len;
            at += len;
        }
    }
    memcpy(o, "EEOF", 4);
    *out = b;
    *n = (size_t)(o + 4 - b);
    return true;
}

static const ModFile *last_of(const FileList *l, const char *name) {
    const ModFile *best = NULL;
    for (int i = 0; i < l->n; i++)
        if (!strcmp(l->v[i].rel, name) && (!best || l->v[i].order >= best->order)) best = &l->v[i];
    return best;
}

bool mods_kaihen_remove(const char *rec_dir, uint64_t title_id, char *err, size_t errn) {
    kaihen_clear(rec_dir, title_id);
    char *ini = ini_read(rec_dir);
    ini_set(&ini, "applied", NULL);
    bool ok = ini_write(rec_dir, ini);
    free(ini);
    if (!ok) snprintf(err, errn, "无法写入 mods.ini。");
    else app_log("mods: taken out of kaiHEN's folder for %016llx", (unsigned long long)title_id);
    return ok;
}

bool mods_kaihen_apply(const char *dir, const char *rec_dir, uint64_t title_id, const ModSet *set, ProgressFn cb,
                       ModResult *res, char *err, size_t errn) {
    memset(res, 0, sizeof(*res));
    err[0] = 0;
    if (cb) cb(0.01f, "Taking the old copies out…");
    if (!mods_kaihen_remove(rec_dir, title_id, err, errn)) return false;
    Gathered g;
    if (!gather(title_id, set, NULL, &g, err, errn)) return false;
    Prog pg = {cb, 0, 0, 0.02f, 0.97f};
    for (int i = 0; i < g.romfs.n; i++) pg.total += g.romfs.v[i].size;
    for (int i = 0; i < g.modules.n; i++) pg.total += g.modules.v[i].size;
    int64_t free_space = vfs_free_space(VFS_SD);
    Lines list = {0};
    uint8_t *buf = malloc(CHUNK);
    char dst[PATH_LEN], first[80] = "";
    int skipped = 0, npatch = 0;
    bool ok = buf != NULL;
    if (!ok) snprintf(err, errn, "Not enough memory for the mods.");
    if (ok && free_space >= 0 && (uint64_t)free_space < pg.total + 16 * 1024 * 1024) {
        char a[32];
        fmt_bytes((int64_t)pg.total, a, sizeof(a));
        snprintf(err, errn, "Not enough free space on the SD card (the mods need about %s).", a);
        ok = false;
    }
    for (int i = 0; ok && i < g.romfs.n; i++) {
        const ModFile *f = &g.romfs.v[i];
        if ((size_t)snprintf(dst, sizeof(dst), "%s/romfs%s", dir, f->rel) >= sizeof(dst)) continue;
        if (exists(dst, false, NULL) || exists(dst, true, NULL)) {
            if (!skipped++) snprintf(first, sizeof(first), "%.70s", f->rel);
            pg.done += f->size;
            continue;
        }
        ok = put_file(f->src, dst, f->size, buf, &pg, err, errn) && lines_add(&list, dst);
        res->added++;
        res->bytes += (int64_t)f->size;
    }
    for (size_t k = 0; ok && k < sizeof(MODULES) / sizeof(*MODULES); k++) {
        const ModFile *m = last_of(&g.modules, MODULES[k]), *s = last_of(&g.stubs, MODULES[k]);
        if (!m && !s) continue;
        bool stub = s && (!m || s->order >= m->order);
        snprintf(dst, sizeof(dst), "%s/exefs/%s%s", dir, MODULES[k], stub ? ".stub" : "");
        if (exists(dst, false, NULL)) {
            if (!skipped++) snprintf(first, sizeof(first), "exefs/%s", MODULES[k]);
            continue;
        }
        ok = put_file(stub ? NULL : m->src, dst, stub ? 0 : m->size, buf, &pg, err, errn) && lines_add(&list, dst);
        res->modules++;
    }
    for (int i = 0; ok && i < g.patches.n; i++) {
        const ModFile *f = &g.patches.v[i];
        const char *base = strrchr(f->rel, '/');
        base = base ? base + 1 : f->rel;
        char pd[96], idhex[65];
        uint8_t id[32];
        patch_dir(title_id, npatch, pd, sizeof(pd));
        if (!strcasecmp(ext(base), ".pchtxt")) {
            void *d = NULL;
            size_t dn = 0, bn = 0;
            uint8_t *bytes = NULL;
            IpsPatch p;
            char why[160] = "";
            bool good = read_blob(VFS_SD, f->src, PATCH_MAX, &d, &dn) &&
                        (f->keep ? pchtxt_parse_sel(d, dn, f->keep, f->keep_n, &p, why, sizeof(why))
                                 : pchtxt_parse(d, dn, &p, why, sizeof(why)));
            free(d);
            if (!good) {
                snprintf(err, errn, "The patch %s can't be used: %s.", base, why[0] ? why : "it could not be read");
                ok = false;
                break;
            }
            hexs(p.build_id, 32, idhex);
            good = ips32_bytes(&p, &bytes, &bn);
            ips_free(&p);
            snprintf(dst, sizeof(dst), "%s/%s.ips32", pd, idhex);
            mkdirs(VFS_SD, pd);
            VfsFile *out = good && vfs_create(VFS_SD, dst, 0) == 0 ? vfs_open(VFS_SD, dst, true) : NULL;
            ok = out && vfs_write(out, 0, bytes, bn) == 0 && vfs_flush(out) == 0;
            if (out) vfs_close(out);
            free(bytes);
            if (!ok) snprintf(err, errn, "%s could not be written.", dst);
            ok = ok && lines_add(&list, dst);
        } else {
            size_t stem = strlen(base) - strlen(ext(base));
            if (!build_id(base, stem, id)) {
                res->unmatched++;
                app_log("mods: %s is not named by a build ID, so kaiHEN can't use it", base);
                continue;
            }
            snprintf(dst, sizeof(dst), "%s/%s", pd, base);
            ok = put_file(f->src, dst, f->size, buf, &pg, err, errn) && lines_add(&list, dst);
        }
        res->patches++;
        npatch++;
    }
    if (ok && !err[0]) {
        char p[300];
        mkdirs(VFS_SD, rec_dir);
        snprintf(p, sizeof(p), "%s/" KAIHEN_LIST, rec_dir);
        ok = write_text(VFS_SD, p, list.text ? list.text : "");
        char *ini = ini_read(rec_dir);
        ini_set(&ini, "applied", g.names);
        ok = ok && ini_write(rec_dir, ini);
        free(ini);
        if (!ok) snprintf(err, errn, "SeedSwap's list of the copied files could not be written.");
    } else ok = false;
    if (!ok) {
        if (!err[0]) snprintf(err, errn, "The mods could not be copied: %s", vfs_last_error());
        kaihen_delete(list.text, title_id);
        app_log("ERROR mods: not copied into kaiHEN's folder: %s", err);
    } else {
        if (skipped)
            snprintf(res->note, sizeof(res->note), "%d file%s left out: the game's kaiHEN folder already has %s of that "
                     "name (%s).", skipped, skipped == 1 ? " was" : "s were", skipped == 1 ? "one" : "files", first);
        else if (res->unmatched)
            snprintf(res->note, sizeof(res->note), "%d patch%s left out: kaiHEN takes patches named by build ID only.",
                     res->unmatched, res->unmatched == 1 ? " was" : "es were");
        app_log("mods: %s copied into %s: %d file%s (%lld bytes), %d module%s, %d patch%s, %d left out",
                g.names ? g.names : "none", dir, res->added, res->added == 1 ? "" : "s", (long long)res->bytes,
                res->modules, res->modules == 1 ? "" : "s", res->patches, res->patches == 1 ? "" : "es", skipped);
    }
    free(list.text);
    free(buf);
    gathered_free(&g);
    return ok;
}

void mods_forget(const char *game_dir) {
    char p[300];
    ini_path(game_dir, p, sizeof(p));
    if (!exists(p, false, NULL)) return;
    char *ini = ini_read(game_dir);
    char changed[256] = "";
    ini_get(ini, "code_changed", changed, sizeof(changed));
    for (const char *p = changed; *p;) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char path[360];
        snprintf(path, sizeof(path), "%s/" CODE_DIR "/%.*s", game_dir, (int)len, p);
        vfs_delete(VFS_SD, path);
        p = e ? e + 1 : p + len;
    }
    static const char *const KEYS[] = {"applied",   "state",        "romfs_header", "romfs_new", "romfs_size",
                                       "last_header", "last_size", "code_changed", "code_added", "code_off"};
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(*KEYS); i++) ini_set(&ini, KEYS[i], NULL);
    ini_write(game_dir, ini);
    free(ini);
}
