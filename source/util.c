// SPDX-License-Identifier: GPL-2.0-only
#include "util.h"

#include <stdarg.h>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <stdatomic.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char SS_ROOT[SS_PATH_MAX] = SS_ROOT_OLD, SS_CONFIG[SS_PATH_MAX] = SS_ROOT_OLD;
char NSP_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/nsp", HOME_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/home",
     HOSTS_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/hosts", MODS_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/mods", CHEATS_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/cheats",
     NUPKG_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/home-build", KLFS_HOSTS_INI[SS_PATH_MAX] = SS_ROOT_OLD "/kaihen-hosts.ini",
     COMPAT_PATCHER[SS_PATH_MAX] = SS_ROOT_OLD "/system/cmptldr.nso",
     COMPAT_PATCHER_TRY[SS_PATH_MAX] = SS_ROOT_OLD "/system/cmptldr.try",
     LEGACY_HOST_NPDM[SS_PATH_MAX] = SS_ROOT_OLD "/system/seedsow-main.npdm",
     CONFIG_INI[SS_PATH_MAX] = SS_ROOT_OLD "/config.ini", LOG_PATH[SS_PATH_MAX] = SS_ROOT_OLD "/log.txt",
     GAMES_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/games", SAVES_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/saves",
     BACKUPS_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/backups", SYSTEM_DIR[SS_PATH_MAX] = SS_ROOT_OLD "/system",
     STATE_INI[SS_PATH_MAX] = SS_ROOT_OLD "/state.ini", JOURNAL_INI[SS_PATH_MAX] = SS_ROOT_OLD "/journal.ini";

void ss_paths_set(const char *root, const char *config) {
    snprintf(SS_ROOT, sizeof(SS_ROOT), "%s", root);
    snprintf(SS_CONFIG, sizeof(SS_CONFIG), "%s", config);
    snprintf(NSP_DIR, sizeof(NSP_DIR), "%s/nsp", root);
    snprintf(HOME_DIR, sizeof(HOME_DIR), "%s/home", root);
    snprintf(HOSTS_DIR, sizeof(HOSTS_DIR), "%s/hosts", root);
    snprintf(MODS_DIR, sizeof(MODS_DIR), "%s/mods", root);
    snprintf(CHEATS_DIR, sizeof(CHEATS_DIR), "%s/cheats", root);
    snprintf(NUPKG_DIR, sizeof(NUPKG_DIR), "%s/home-build", root);
    snprintf(KLFS_HOSTS_INI, sizeof(KLFS_HOSTS_INI), "%s/kaihen-hosts.ini", root);
    snprintf(COMPAT_PATCHER, sizeof(COMPAT_PATCHER), "%s/system/cmptldr.nso", root);
    snprintf(COMPAT_PATCHER_TRY, sizeof(COMPAT_PATCHER_TRY), "%s/system/cmptldr.try", root);
    snprintf(LEGACY_HOST_NPDM, sizeof(LEGACY_HOST_NPDM), "%s/system/seedsow-main.npdm", root);
    snprintf(CONFIG_INI, sizeof(CONFIG_INI), "%s/config.ini", config);
    snprintf(LOG_PATH, sizeof(LOG_PATH), "%s/log.txt", config);
    snprintf(GAMES_DIR, sizeof(GAMES_DIR), "%s/games", root);
    snprintf(SAVES_DIR, sizeof(SAVES_DIR), "%s/saves", root);
    snprintf(BACKUPS_DIR, sizeof(BACKUPS_DIR), "%s/backups", root);
    snprintf(SYSTEM_DIR, sizeof(SYSTEM_DIR), "%s/system", root);
    snprintf(STATE_INI, sizeof(STATE_INI), "%s/state.ini", root);
    snprintf(JOURNAL_INI, sizeof(JOURNAL_INI), "%s/journal.ini", root);
}

void ss_paths_init(void) {
    bool dir = false, old = false, used_new = false;
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_stat(VFS_SD, SS_ROOT_OLD, &dir, NULL) == 0 && dir && vfs_list(VFS_SD, SS_ROOT_OLD, &e, &n) == 0) {
        old = n > 0;
        free(e);
    }
    used_new = vfs_stat(VFS_SD, SS_CONFIG_NEW, &dir, NULL) == 0 && dir;
    if (old && !used_new) ss_paths_set(SS_ROOT_OLD, SS_ROOT_OLD);
    else ss_paths_set(SS_ROOT_NEW, SS_CONFIG_NEW);
    if (old && used_new)
        app_log("SD:%s has files, but SeedSwap uses SD:%s and SD:%s on this card; move what you need there",
                SS_ROOT_OLD, SS_ROOT_NEW, SS_CONFIG_NEW);
}

bool ini_get(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *p = text; p && *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            size_t vl = len - kl - 1;
            if (vl && p[kl + 1 + vl - 1] == '\r') vl--;
            if (vl >= n) vl = n - 1;
            memcpy(out, p + kl + 1, vl);
            out[vl] = 0;
            return true;
        }
        p = eol ? eol + 1 : NULL;
    }
    if (n) out[0] = 0;
    return false;
}

char *ini_dup(const char *text, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = text; p && *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            size_t vl = len - kl - 1;
            if (vl && p[kl + vl] == '\r') vl--;
            char *out = malloc(vl + 1);
            if (out) {
                memcpy(out, p + kl + 1, vl);
                out[vl] = 0;
            }
            return out;
        }
        p = eol ? eol + 1 : NULL;
    }
    return calloc(1, 1);
}

void ini_text_set(char **text, const char *key, const char *value) {
    const char *t = *text ? *text : "";
    size_t kl = strlen(key), cap = strlen(t) + (value ? strlen(value) : 0) + kl + 4;
    char *out = malloc(cap), *o = out;
    if (!out) return;
    bool done = false;
    for (const char *line = t; *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (!(len > kl && !strncmp(line, key, kl) && line[kl] == '=')) {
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

int64_t ini_get_i64(const char *text, const char *key, int64_t def) {
    char v[32];
    return ini_get(text, key, v, sizeof(v)) && v[0] ? strtoll(v, NULL, 10) : def;
}

bool read_blob(VfsRoot r, const char *path, size_t max, void **out, size_t *len) {
    *out = NULL;
    VfsFile *f = vfs_open(r, path, false);
    if (!f) return false;
    int64_t size = vfs_size(f);
    if (size < 0 || (size_t)size > max) { vfs_close(f); return false; }
    char *buf = malloc((size_t)size + 1);
    size_t got = 0;
    bool ok = buf && vfs_read(f, 0, buf, (size_t)size, &got) == 0 && got == (size_t)size;
    vfs_close(f);
    if (!ok) { free(buf); return false; }
    buf[size] = 0;
    *out = buf;
    if (len) *len = (size_t)size;
    return true;
}

char *read_text(VfsRoot r, const char *path, size_t max) {
    void *b = NULL;
    if (read_blob(r, path, max, &b, NULL)) return b;
    char tmp[600];
    bool dir = false;
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.new", path) < sizeof(tmp) && vfs_stat(r, path, &dir, NULL) != 0 &&
        read_blob(r, tmp, max, &b, NULL))
        return b;
    return NULL;
}

const char *title_keys_path(void) {
    static char own[SS_PATH_MAX + 16];
    snprintf(own, sizeof(own), "%s/title.keys", SS_ROOT);
    const char *places[] = {"/switch/title.keys", own};
    for (size_t k = 0; k < sizeof(places) / sizeof(*places); k++) {
        bool dir = false;
        if (vfs_stat(VFS_SD, places[k], &dir, NULL) == 0 && !dir) return places[k];
    }
    return NULL;
}

#define TITLE_KEYS_MAX (4u * 1024 * 1024)

char *keys_read(const char *keys_path) {
    char *keys = keys_path && keys_path[0] ? read_text(VFS_SD, keys_path, 256 * 1024) : NULL;
    const char *tk = keys ? title_keys_path() : NULL;
    if (!tk) return keys;
    char *titles = read_text(VFS_SD, tk, TITLE_KEYS_MAX);
    if (!titles) {
        app_log("%s could not be read (more than %u MiB?)", tk, TITLE_KEYS_MAX >> 20);
        return keys;
    }
    size_t a = strlen(keys), b = strlen(titles);
    char *both = malloc(a + b + 2);
    if (both) {
        memcpy(both, keys, a);
        both[a] = '\n';
        memcpy(both + a + 1, titles, b + 1);
    }
    memset(titles, 0, b);
    free(titles);
    if (!both) return keys;
    memset(keys, 0, a);
    free(keys);
    return both;
}

static bool write_whole(VfsRoot r, const char *path, const char *text, size_t n) {
    bool dir = false;
    if (vfs_stat(r, path, &dir, NULL) == 0) vfs_delete(r, path);
    if (vfs_create(r, path, (int64_t)n) != 0) return false;
    VfsFile *f = vfs_open(r, path, true);
    if (!f) return false;
    bool ok = vfs_write(f, 0, text, n) == 0 && vfs_flush(f) == 0;
    vfs_close(f);
    return ok;
}

bool write_text(VfsRoot r, const char *path, const char *text) {
    size_t n = strlen(text);
    char tmp[600];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.new", path) >= sizeof(tmp)) return write_whole(r, path, text, n);
    if (!write_whole(r, tmp, text, n)) {
        vfs_delete(r, tmp);
        return false;
    }
    bool dir = false;
    if (vfs_stat(r, path, &dir, NULL) == 0 && vfs_delete(r, path) != 0) {
        vfs_delete(r, tmp);
        return false;
    }
    return vfs_rename(r, tmp, path) == 0;
}

static char g_log[16384];
static size_t g_log_len;
#ifdef __SWITCH__
static Mutex g_log_mutex;
#else
static atomic_flag g_log_lock = ATOMIC_FLAG_INIT;
#endif

static void log_lock(void) {
#ifdef __SWITCH__
    mutexLock(&g_log_mutex);
#else
    while (atomic_flag_test_and_set_explicit(&g_log_lock, memory_order_acquire)) plat_sleep_ms(1);
#endif
}

static void log_unlock(void) {
#ifdef __SWITCH__
    mutexUnlock(&g_log_mutex);
#else
    atomic_flag_clear_explicit(&g_log_lock, memory_order_release);
#endif
}

void app_log(const char *fmt, ...) {
    char line[512], stamp[32];
    plat_now(stamp, sizeof(stamp), false);
    int k = snprintf(line, sizeof(line), "[%s] ", stamp);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + k, sizeof(line) - (size_t)k, fmt, ap);
    va_end(ap);
    strncat(line, "\n", sizeof(line) - strlen(line) - 1);
    size_t n = strlen(line);
    log_lock();
    if (g_log_len + n >= sizeof(g_log)) {
        size_t drop = g_log_len / 2;
        memmove(g_log, g_log + drop, g_log_len - drop);
        g_log_len -= drop;
    }
    memcpy(g_log + g_log_len, line, n + 1);
    g_log_len += n;
    const char *path = LOG_PATH;
    bool dir = false;
    int64_t size = 0;
    if (vfs_stat(VFS_SD, path, &dir, &size) != 0) {
        mkdirs(VFS_SD, SS_CONFIG);
        if (vfs_create(VFS_SD, path, 0) == 0) size = 0;
        else goto done;
    } else if (size > 512 * 1024) {
        vfs_delete(VFS_SD, path);
        if (vfs_create(VFS_SD, path, 0) == 0) size = 0;
        else goto done;
    }
    VfsFile *f = vfs_open(VFS_SD, path, true);
    if (f) {
        vfs_write(f, size, line, n);
        vfs_flush(f);
        vfs_close(f);
    }
done:
    log_unlock();
}

const char *app_log_tail(void) { return g_log; }

void uid_hex(const Uid *u, char out[33]) {
    for (int i = 0; i < 16; i++) snprintf(out + i * 2, 3, "%02x", u->b[i]);
}

bool uid_parse(const char *hex, Uid *u) {
    if (!hex || strlen(hex) < 32) return false;
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (sscanf(hex + i * 2, "%2x", &v) != 1) return false;
        u->b[i] = (uint8_t)v;
    }
    return true;
}

void fmt_bytes(int64_t n, char *out, size_t sz) {
    if (n < 0) snprintf(out, sz, "?");
    else if (n >= 1000LL * 1000 * 1000) snprintf(out, sz, "%.2f GB", (double)n / 1e9);
    else if (n >= 1000 * 1000) snprintf(out, sz, "%.1f MB", (double)n / 1e6);
    else if (n >= 1000) snprintf(out, sz, "%.1f KB", (double)n / 1e3);
    else snprintf(out, sz, "%lld B", (long long)n);
}

bool mkdirs(VfsRoot r, const char *path) {
    char cur[512];
    size_t n = 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && n > 0) {
            cur[n] = 0;
            if (vfs_mkdir(r, cur) != 0) return false;
        }
        if (n + 1 >= sizeof(cur)) return false;
        cur[n++] = *p;
    }
    cur[n] = 0;
    return n <= 1 || vfs_mkdir(r, cur) == 0;
}

bool tree_stats(VfsRoot r, const char *path, TreeStats *st) {
    VfsEntry *e;
    int n;
    if (vfs_list(r, path, &e, &n) != 0) return false;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        char sub[768];
        snprintf(sub, sizeof(sub), "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", e[i].name);
        if (e[i].is_dir) {
            st->dirs++;
            ok = tree_stats(r, sub, st);
        } else {
            st->files++;
            st->bytes += e[i].size;
        }
    }
    free(e);
    return ok;
}

static bool copy_file(VfsRoot sr, const char *src, VfsRoot dr, const char *dst, int64_t size, int64_t total,
                      int64_t *done, ProgressFn cb) {
    if (vfs_create(dr, dst, size) != 0) return false;
    VfsFile *in = vfs_open(sr, src, false), *out = vfs_open(dr, dst, true);
    bool ok = in && out;
    static uint8_t buf[1 << 20];
    for (int64_t at = 0; ok && at < size;) {
        size_t want = size - at < (int64_t)sizeof(buf) ? (size_t)(size - at) : sizeof(buf), got = 0;
        ok = vfs_read(in, at, buf, want, &got) == 0 && got == want && vfs_write(out, at, buf, got) == 0;
        at += (int64_t)got;
        *done += (int64_t)got;
        if (ok && cb && !cb(total > 0 ? (float)((double)*done / (double)total) : -1.f, dst)) ok = false;
    }
    if (ok) ok = vfs_flush(out) == 0;
    vfs_close(in);
    vfs_close(out);
    if (!ok) app_log("copy %s -> %s failed: %s", src, dst, vfs_last_error());
    return ok;
}

typedef struct { int64_t budget, pending; int (*commit)(void); } CommitPlan;

static int64_t save_blocks(int64_t n) { return (n + 0x3FFF) & ~(int64_t)0x3FFF; }

static bool copy_tree_in(VfsRoot sr, const char *src, VfsRoot dr, const char *dst, int64_t total, int64_t *done,
                         ProgressFn cb, CommitPlan *plan) {
    if (dst[0] && strcmp(dst, "/") && !mkdirs(dr, dst)) return false;
    VfsEntry *e;
    int n;
    if (vfs_list(sr, src, &e, &n) != 0) return false;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        char s[768], d[768];
        snprintf(s, sizeof(s), "%s%s%s", src, src[strlen(src) - 1] == '/' ? "" : "/", e[i].name);
        snprintf(d, sizeof(d), "%s%s%s", dst, dst[strlen(dst) - 1] == '/' ? "" : "/", e[i].name);
        if (!e[i].is_dir && plan && plan->budget > 0) {
            int64_t need = save_blocks(e[i].size);
            if (plan->pending > 0 && plan->pending + need > plan->budget) {
                if (plan->commit() != 0) { ok = false; break; }
                plan->pending = 0;
            }
            plan->pending += need;
        }
        ok = e[i].is_dir ? copy_tree_in(sr, s, dr, d, total, done, cb, plan)
                         : copy_file(sr, s, dr, d, e[i].size, total, done, cb);
    }
    free(e);
    return ok;
}

bool copy_tree(VfsRoot sr, const char *src, VfsRoot dr, const char *dst, int64_t total, int64_t *done, ProgressFn cb) {
    return copy_tree_in(sr, src, dr, dst, total, done, cb, NULL);
}

bool copy_tree_commit(VfsRoot sr, const char *src, VfsRoot dr, const char *dst, int64_t total, int64_t *done,
                      ProgressFn cb, int64_t budget, int (*commit)(void)) {
    CommitPlan plan = {budget, 0, commit};
    return copy_tree_in(sr, src, dr, dst, total, done, cb, &plan);
}

bool tree_save_room(VfsRoot r, const char *path, int64_t *blocks, int64_t *largest) {
    VfsEntry *e;
    int n;
    if (vfs_list(r, path, &e, &n) != 0) return false;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        char sub[768];
        snprintf(sub, sizeof(sub), "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", e[i].name);
        if (e[i].is_dir) {
            *blocks += 0x4000;
            ok = tree_save_room(r, sub, blocks, largest);
        } else {
            int64_t b = save_blocks(e[i].size);
            *blocks += b;
            if (b > *largest) *largest = b;
        }
    }
    free(e);
    return ok;
}

bool grow(void *list, int *cap, int need, size_t size) {
    if (need <= *cap) return true;
    int n = *cap > 0 ? *cap : 16;
    while (n < need) {
        if (n > (1 << 28)) return false;
        n *= 2;
    }
    void *old, *p;
    memcpy(&old, list, sizeof(old));
    if (!(p = realloc(old, (size_t)n * size))) return false;
    memset((char *)p + (size_t)*cap * size, 0, (size_t)(n - *cap) * size);
    memcpy(list, &p, sizeof(p));
    *cap = n;
    return true;
}

bool clear_dir(VfsRoot r, const char *path) {
    VfsEntry *e;
    int n;
    if (vfs_list(r, path, &e, &n) != 0) return false;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        char s[768];
        snprintf(s, sizeof(s), "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", e[i].name);
        ok = (e[i].is_dir ? vfs_rmtree(r, s) : vfs_delete(r, s)) == 0;
    }
    free(e);
    return ok;
}
