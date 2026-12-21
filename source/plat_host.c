// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "platform.h"
#include "sigcmd.h"
#include "titleinfo.h"
#include "util.h"
#include "vfs_raw.h"

#include <dirent.h>
#include <pthread.h>
#include <semaphore.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

static uint32_t g_px[SCREEN_W * SCREEN_H];
static Canvas g_canvas = {g_px, SCREEN_W, SCREEN_H, SCREEN_W};
static char g_sd[512], g_saves[512], g_out[512], g_err[256];
static char *g_script;
static char *g_tok;
static uint64_t g_down, g_frames;
static char g_save_dir[600];
static bool g_save_open, g_quit;
static char g_shot[128];
static Uid g_mounted;
static int64_t g_pending;

struct PVfsFile { int fd; VfsRoot r; };

const char *pvfs_last_error(void) { return g_err; }

static void host_path(VfsRoot r, const char *path, char *out, size_t n) {
    snprintf(out, n, "%s%s", r == VFS_SAVE ? g_save_dir : g_sd, path);
}

bool plat_init(void) {
    const char *sd = getenv("SEEDSWAP_SD"), *sv = getenv("SEEDSWAP_SAVES"), *out = getenv("SEEDSWAP_OUT");
    if (!sd || !sv) { fprintf(stderr, "set SEEDSWAP_SD and SEEDSWAP_SAVES\n"); return false; }
    snprintf(g_sd, sizeof(g_sd), "%s", sd);
    snprintf(g_saves, sizeof(g_saves), "%s", sv);
    snprintf(g_out, sizeof(g_out), "%s", out ? out : ".");
    const char *s = getenv("SEEDSWAP_SCRIPT");
    g_script = strdup(s ? s : "shot:main");
    return true;
}

void plat_exit(void) { free(g_script); }

static uint64_t parse_btn(const char *t) {
    static const struct { const char *n; uint64_t b; } map[] = {
        {"A", BTN_A}, {"B", BTN_B}, {"X", BTN_X}, {"Y", BTN_Y}, {"L", BTN_L}, {"R", BTN_R}, {"ZL", BTN_ZL},
        {"ZR", BTN_ZR}, {"PLUS", BTN_PLUS}, {"MINUS", BTN_MINUS}, {"UP", BTN_UP}, {"DOWN", BTN_DOWN},
        {"LEFT", BTN_LEFT}, {"RIGHT", BTN_RIGHT}};
    for (size_t i = 0; i < sizeof(map) / sizeof(*map); i++)
        if (!strcmp(t, map[i].n)) return map[i].b;
    return 0;
}

bool plat_loop(void) {
    if (g_quit) return false;
    g_down = 0;
    g_shot[0] = 0;
    char *tok = strtok_r(g_frames++ ? NULL : g_script, ",", &g_tok);
    if (!tok) return false;
    if (!strncmp(tok, "shot:", 5)) snprintf(g_shot, sizeof(g_shot), "%s", tok + 5);
    else if (strcmp(tok, "_")) g_down = parse_btn(tok);
    return true;
}

uint64_t plat_buttons_down(void) { return g_down; }
uint64_t plat_buttons_held(void) { return 0; }
bool plat_touch_get(PlatTouch *out) { if (out) memset(out, 0, sizeof(*out)); return true; }
uint64_t plat_ms(void) { return g_frames * 16; }
void plat_sleep_ms(int ms) { (void)ms; }

struct PlatThread {
    pthread_t t;
    void (*fn)(void *);
    void *arg;
};
struct PlatSem { sem_t s; };

static void *thread_entry(void *p) {
    PlatThread *t = p;
    t->fn(t->arg);
    return NULL;
}

PlatThread *plat_thread_start(void (*fn)(void *), void *arg) {
    const char *no = getenv("SEEDSWAP_NO_THREAD");
    if (no && *no == '1') return NULL;
    PlatThread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&t->t, NULL, thread_entry, t) != 0) {
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(PlatThread *t) {
    if (!t) return;
    pthread_join(t->t, NULL);
    free(t);
}

PlatSem *plat_sem_new(int count) {
    PlatSem *s = malloc(sizeof(*s));
    if (s && sem_init(&s->s, 0, (unsigned)count) != 0) {
        free(s);
        return NULL;
    }
    return s;
}
void plat_sem_wait(PlatSem *s) {
    while (sem_wait(&s->s) != 0 && errno == EINTR) {}
}
void plat_sem_post(PlatSem *s) { sem_post(&s->s); }
void plat_sem_free(PlatSem *s) {
    if (!s) return;
    sem_destroy(&s->s);
    free(s);
}
void plat_keep_awake(bool on) { (void)on; }
void plat_awake_beat(void) {}
bool plat_poll_stop(void) { return getenv("SEEDSWAP_STOP_PATCHER") != NULL; }

bool plat_now(char *out, size_t n, bool compact) {
    const char *fixed = getenv("SEEDSWAP_TIME");
    if (!fixed) fixed = "2026-11-20 19:00";
    if (!compact) { snprintf(out, n, "%s", fixed); return true; }
    snprintf(out, n, "%.4s%.2s%.2sT%.2s%.2s%02llu", fixed, fixed + 5, fixed + 8, fixed + 11, fixed + 14,
             (unsigned long long)(g_frames % 60));
    return true;
}

Canvas *plat_frame_begin(void) { return &g_canvas; }

void plat_frame_end(void) {
    if (!g_shot[0]) return;
    char path[700];
    snprintf(path, sizeof(path), "%s/%s.ppm", g_out, g_shot);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    for (int i = 0; i < SCREEN_W * SCREEN_H; i++) {
        uint32_t p = g_px[i];
        unsigned char rgb[3] = {(unsigned char)(p & 0xff), (unsigned char)((p >> 8) & 0xff), (unsigned char)((p >> 16) & 0xff)};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    fprintf(stderr, "wrote %s\n", path);
}

int pvfs_stat(VfsRoot r, const char *path, bool *is_dir, int64_t *size) {
    if (r == VFS_SAVE && !g_save_open) return -1;
    char p[1024];
    host_path(r, path, p, sizeof(p));
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    if (is_dir) *is_dir = S_ISDIR(st.st_mode);
    if (size) *size = S_ISDIR(st.st_mode) ? 0 : st.st_size;
    return 0;
}

int pvfs_list(VfsRoot r, const char *dir, VfsEntry **out, int *count) {
    *out = NULL;
    *count = 0;
    if (r == VFS_SAVE && !g_save_open) return -1;
    char p[1024];
    host_path(r, dir, p, sizeof(p));
    DIR *d = opendir(p);
    if (!d) { snprintf(g_err, sizeof(g_err), "opendir %s: %s", p, strerror(errno)); return -1; }
    int cap = 16, n = 0;
    VfsEntry *e = malloc(sizeof(*e) * (size_t)cap);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) e = realloc(e, sizeof(*e) * (size_t)(cap *= 2));
        char q[1400];
        snprintf(q, sizeof(q), "%s/%s", p, de->d_name);
        struct stat st;
        stat(q, &st);
        snprintf(e[n].name, sizeof(e[n].name), "%s", de->d_name);
        e[n].is_dir = S_ISDIR(st.st_mode);
        e[n].size = e[n].is_dir ? 0 : st.st_size;
        n++;
    }
    closedir(d);
    *out = e;
    *count = n;
    return 0;
}

static int save_room_for(int64_t size);

static bool fat32_refuses(VfsRoot r, int64_t end) {
    const char *m = getenv("SEEDSWAP_FAT32_MAX");
    return r == VFS_SD && getenv("SEEDSWAP_FAT32") && end > (m ? atoll(m) : 0xFFFFFFFFll);
}

int pvfs_create(VfsRoot r, const char *path, int64_t size) {
    if (r == VFS_SAVE && (!g_save_open || save_room_for(size) != 0)) return -1;
    if (fat32_refuses(r, size)) { snprintf(g_err, sizeof(g_err), "create %s: file too large (FAT32)", path); return -1; }
    char p[1024];
    host_path(r, path, p, sizeof(p));
    int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0 || ftruncate(fd, size) != 0) { snprintf(g_err, sizeof(g_err), "create %s: %s", p, strerror(errno)); if (fd >= 0) close(fd); return -1; }
    close(fd);
    return 0;
}

static bool locked(VfsRoot r, const char *path) {
    const char *l = getenv("SEEDSWAP_LOCKED");
    if (r != VFS_SD || !l) return false;
    size_t n = strlen(path);
    for (const char *p = l; (p = strstr(p, path)); p += n)
        if ((p == l || p[-1] == ',') && (p[n] == 0 || p[n] == ',')) return true;
    return false;
}

PVfsFile *pvfs_open(VfsRoot r, const char *path, bool write) {
    if (locked(r, path)) { snprintf(g_err, sizeof(g_err), "open %s: locked", path); return NULL; }
    char p[1024];
    host_path(r, path, p, sizeof(p));
    int fd = open(p, write ? O_RDWR : O_RDONLY);
    if (fd < 0) { snprintf(g_err, sizeof(g_err), "open %s: %s", p, strerror(errno)); return NULL; }
    PVfsFile *f = malloc(sizeof(*f));
    f->fd = fd;
    f->r = r;
    return f;
}

int pvfs_read(PVfsFile *f, int64_t off, void *buf, size_t n, size_t *got) {
    ssize_t k = pread(f->fd, buf, n, off);
    if (got) *got = k > 0 ? (size_t)k : 0;
    return k < 0 ? -1 : 0;
}
int pvfs_write(PVfsFile *f, int64_t off, const void *buf, size_t n) { if (fat32_refuses(f->r, off + (int64_t)n)) { snprintf(g_err, sizeof(g_err), "write: file too large (FAT32)"); return -1; } return pwrite(f->fd, buf, n, off) == (ssize_t)n ? 0 : -1; }
int pvfs_flush(PVfsFile *f) { return fsync(f->fd); }
int64_t pvfs_size(PVfsFile *f) { struct stat st; return fstat(f->fd, &st) == 0 ? st.st_size : -1; }
void pvfs_close(PVfsFile *f) { if (f) { close(f->fd); free(f); } }

int vfs_mkdir(VfsRoot r, const char *path) {
    char p[1024];
    host_path(r, path, p, sizeof(p));
    return mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -1;
}
int pvfs_delete(VfsRoot r, const char *path) { char p[1024]; host_path(r, path, p, sizeof(p)); return unlink(p); }

int pvfs_rmtree(VfsRoot r, const char *path) {
    VfsEntry *e;
    int n;
    if (pvfs_list(r, path, &e, &n) != 0) return -1;
    for (int i = 0; i < n; i++) {
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s/%s", path, e[i].name);
        if (e[i].is_dir) pvfs_rmtree(r, sub);
        else pvfs_delete(r, sub);
    }
    free(e);
    char p[1024];
    host_path(r, path, p, sizeof(p));
    return rmdir(p);
}

int pvfs_rename(VfsRoot r, const char *from, const char *to) {
    char a[1024], b[1024];
    host_path(r, from, a, sizeof(a));
    host_path(r, to, b, sizeof(b));
    if (access(b, F_OK) == 0) { snprintf(g_err, sizeof(g_err), "rename target exists: %s", b); return -1; }
    return rename(a, b);
}

static int64_t g_free_bonus = 0;

void plat_set_free_bonus(int64_t bytes) { g_free_bonus = bytes > 0 ? bytes : 0; }

int64_t vfs_free_space(VfsRoot r) {
    (void)r;
    const char *fake = getenv("SEEDSWAP_FREE");
    if (fake) return strtoll(fake, NULL, 10);
    struct statvfs s;
    if (statvfs(g_sd, &s) != 0) return -1;
    return (int64_t)s.f_bavail * (int64_t)s.f_frsize + g_free_bonus;
}

static uint64_t g_title = SEEDSOW_TITLE;
static char g_title_dir[600];

static const char *saves_root_of(uint64_t title, char *buf, size_t n) {
    if (title == SEEDSOW_TITLE) return g_saves;
    snprintf(buf, n, "%s/%016llx", g_saves, (unsigned long long)title);
    return buf;
}

static const char *saves_root(void) { return saves_root_of(g_title, g_title_dir, sizeof(g_title_dir)); }

void save_set_title(uint64_t title) {
    if (title != g_title) save_unmount();
    g_title = title ? title : SEEDSOW_TITLE;
}

uint64_t save_title(void) { return g_title; }

int save_list_users(Uid *out, int max) { return save_list_users_of(g_title, out, max); }

int save_list_users_of(uint64_t title, Uid *out, int max) {
    char root[600];
    DIR *d = opendir(saves_root_of(title, root, sizeof(root)));
    if (!d) return errno == ENOENT ? 0 : -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < max) {
        if (strlen(de->d_name) != 32) continue;
        for (int i = 0; i < 16; i++) {
            unsigned v;
            sscanf(de->d_name + i * 2, "%2x", &v);
            out[n].b[i] = (uint8_t)v;
        }
        n++;
    }
    closedir(d);
    return n;
}

static Uid g_allowed;
static bool g_allowed_set;

void save_allow_only(const Uid *uid) {
    g_allowed_set = uid != NULL;
    if (uid) g_allowed = *uid;
}

int save_create_device(uint64_t title, int64_t size, int64_t journal) {
    (void)title;
    (void)size;
    (void)journal;
    return 0;
}

int save_find_files(uint64_t title, const Uid *uid, const char *const *names, int n, char *found, size_t fn) {
    char h[33], path[800], buf[600];
    const char *root = saves_root_of(title, buf, sizeof(buf));
    for (int i = 0; i < 16; i++) snprintf(h + i * 2, 3, "%02x", uid->b[i]);
    const char *locked = getenv("SEEDSWAP_SAVE_LOCKED");
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", root, h);
    if ((locked && strstr(locked, h)) || stat(path, &st) != 0) {
        snprintf(g_err, sizeof(g_err), "open save (read-only check) %s: can't", h);
        return -1;
    }
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof(path), "%s/%s/%s", root, h, names[i]);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            if (found) snprintf(found, fn, "%s", names[i]);
            return 1;
        }
    }
    return 0;
}

typedef struct {
    size_t max;
    SaveFileCheck check;
    void *ctx;
    char *found;
    size_t fn;
    int files;
    size_t root_len;
} SaveWalk;

static int walk_save(SaveWalk *w, const char *dir, int depth) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int hit = 0;
    struct dirent *de;
    while (!hit && w->files < 256 && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char path[1200];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) hit = walk_save(w, path, depth - 1);
            continue;
        }
        w->files++;
        if (!S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > w->max) continue;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        uint8_t *buf = malloc((size_t)st.st_size);
        if (buf && fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size &&
            w->check(path + w->root_len, buf, (size_t)st.st_size, w->ctx)) {
            hit = 1;
            if (w->found) snprintf(w->found, w->fn, "%s", path + w->root_len);
        }
        free(buf);
        fclose(f);
    }
    closedir(d);
    return hit;
}

int save_check_files(uint64_t title, const Uid *uid, const char *dir, int depth, size_t max_bytes, SaveFileCheck check,
                     void *ctx, char *found, size_t fn) {
    char h[33], root[800], buf[600], start[1000];
    for (int i = 0; i < 16; i++) snprintf(h + i * 2, 3, "%02x", uid->b[i]);
    snprintf(root, sizeof(root), "%s/%s", saves_root_of(title, buf, sizeof(buf)), h);
    const char *locked = getenv("SEEDSWAP_SAVE_LOCKED");
    struct stat st;
    if ((locked && strstr(locked, h)) || stat(root, &st) != 0) {
        snprintf(g_err, sizeof(g_err), "open save (read-only check) %s: can't", h);
        return -1;
    }
    snprintf(start, sizeof(start), "%s%s", root, strcmp(dir, "/") ? dir : "");
    SaveWalk w = {max_bytes, check, ctx, found, fn, 0, strlen(root)};
    return walk_save(&w, start, depth);
}

int save_mount(const Uid *uid, bool write) {
    (void)write;
    char h[33];
    for (int i = 0; i < 16; i++) snprintf(h + i * 2, 3, "%02x", uid->b[i]);
    if (!g_allowed_set || memcmp(g_allowed.b, uid->b, 16)) {
        snprintf(g_err, sizeof(g_err), "refused: not the play user's save (%s)", h);
        return -1;
    }
    snprintf(g_save_dir, sizeof(g_save_dir), "%s/%s", saves_root(), h);
    struct stat st;
    if (stat(g_save_dir, &st) != 0) { snprintf(g_err, sizeof(g_err), "no save for %s", h); return -1; }
    g_save_open = true;
    g_mounted = *uid;
    g_pending = 0;
    return 0;
}
static void size_file(const Uid *uid, char *out, size_t n) {
    char h[33];
    for (int i = 0; i < 16; i++) snprintf(h + i * 2, 3, "%02x", uid->b[i]);
    snprintf(out, n, "%s/%s.size", saves_root(), h);
}

static int64_t blocks(int64_t n) { return (n + 0x3FFF) & ~(int64_t)0x3FFF; }

static int64_t tree_used(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int64_t sum = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char q[1400];
        snprintf(q, sizeof(q), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(q, &st) != 0) continue;
        sum += S_ISDIR(st.st_mode) ? tree_used(q) : blocks(st.st_size);
    }
    closedir(d);
    return sum;
}

int save_commit(void) {
    if (!g_save_open) return -1;
    g_pending = 0;
    return 0;
}
void save_unmount(void) { g_save_open = false; g_pending = 0; }

int save_get_size(const Uid *uid, int64_t *data, int64_t *journal) {
    if (!g_allowed_set || memcmp(g_allowed.b, uid->b, 16)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    char p[600];
    size_file(uid, p, sizeof(p));
    *data = *journal = 32LL << 20;
    FILE *f = fopen(p, "r");
    if (f) {
        long long d = 0, j = 0;
        if (fscanf(f, "%lld %lld", &d, &j) == 2) { *data = d; *journal = j; }
        fclose(f);
    }
    return 0;
}

int save_extend(const Uid *uid, int64_t data, int64_t journal) {
    int64_t now_d, now_j;
    if (save_get_size(uid, &now_d, &now_j) != 0) return -1;
    if (g_save_open) { snprintf(g_err, sizeof(g_err), "the save is open"); return -1; }
    if (data < now_d || journal < now_j || (data | journal) & 0xFFFFF) {
        snprintf(g_err, sizeof(g_err), "refused: %lld + %lld is not a growth of %lld + %lld", (long long)data,
                 (long long)journal, (long long)now_d, (long long)now_j);
        return -1;
    }
    const char *no = getenv("SEEDSWAP_NO_EXTEND");
    if (no && *no == '1') { snprintf(g_err, sizeof(g_err), "ExtendSaveData failed (0x4602)"); return -1; }
    char p[600];
    size_file(uid, p, sizeof(p));
    FILE *f = fopen(p, "w");
    if (!f) { snprintf(g_err, sizeof(g_err), "write %s: %s", p, strerror(errno)); return -1; }
    fprintf(f, "%lld %lld\n", (long long)data, (long long)journal);
    fclose(f);
    return 0;
}

static int save_room_for(int64_t size) {
    int64_t d, j;
    if (save_get_size(&g_mounted, &d, &j) != 0) return 0;
    if (tree_used(g_save_dir) + blocks(size) > d) { snprintf(g_err, sizeof(g_err), "write the save: 2002-0034 (the save is full)"); return -1; }
    if (g_pending + blocks(size) > j) { snprintf(g_err, sizeof(g_err), "write the save: 2002-0035 (the journal is full; commit first)"); return -1; }
    g_pending += blocks(size);
    return 0;
}

int user_list_all(Uid *out, int max) {
    const char *a = getenv("SEEDSWAP_ACCOUNTS");
    if (!a) return -1;
    int n = 0;
    for (const char *p = a; *p && n < max;) {
        size_t k = strcspn(p, ",");
        if (k == 32) {
            for (int i = 0; i < 16; i++) {
                unsigned v;
                sscanf(p + i * 2, "%2x", &v);
                out[n].b[i] = (uint8_t)v;
            }
            n++;
        }
        p += k + (p[k] == ',');
    }
    return n;
}

bool user_name(const Uid *uid, char *out, size_t n) {
    const char *u = getenv("SEEDSWAP_USERS");
    if (!u) return false;
    char h[33];
    for (int i = 0; i < 16; i++) snprintf(h + i * 2, 3, "%02x", uid->b[i]);
    const char *p = strstr(u, h);
    if (!p || p[32] != '=') return false;
    p += 33;
    size_t k = strcspn(p, ",");
    snprintf(out, n, "%.*s", (int)k, p);
    return true;
}

int plat_layeredfs(void) {
    const char *k = getenv("SEEDSWAP_KLFS");
    return k ? (atoi(k) > 3 ? 3 : atoi(k) < 0 ? 0 : atoi(k)) : -1;
}

#define SIGNATURE_SETTING "/kaihen/layeredfs/signature_patches.txt"

SigSource plat_signature_source(void) {
    const char *s = getenv("SEEDSWAP_SIG");
    if (!s) return plat_layeredfs() >= 3 ? SIGSRC_HEN : SIGSRC_NONE;
    if (!strcmp(s, "hen")) return SIGSRC_HEN;
    if (!strcmp(s, "plugin")) return SIGSRC_PLUGIN;
    if (!strcmp(s, "plugin-nofs")) return SIGSRC_PLUGIN_NO_FS;
    if (!strcmp(s, "plugin-oldhen")) return SIGSRC_PLUGIN_OLD_HEN;
    if (!strcmp(s, "plugin-outdated")) return SIGSRC_PLUGIN_OUTDATED;
    return SIGSRC_NONE;
}

int plat_hen_protocol(void) {
    const char *p = getenv("SEEDSWAP_HEN_PROTOCOL");
    return p ? atoi(p) : 14;
}

static const char *signature_setting(void) {
    return plat_signature_source() == SIGSRC_HEN ? SIGNATURE_SETTING : SIGCMD_SETTING;
}

int plat_signature_patches(void) {
    SigSource src = plat_signature_source();
    if (src != SIGSRC_HEN && src != SIGSRC_PLUGIN) return -1;
    char *t = read_text(VFS_SD, signature_setting(), 16);
    int on = t && !strncmp(t, "on", 2);
    free(t);
    return on;
}

int plat_signature_patches_set(bool on) {
    SigSource src = plat_signature_source();
    if (src == SIGSRC_NONE) return 0xf601;
    const char *path = signature_setting();
    mkdirs(VFS_SD, src == SIGSRC_HEN ? "/kaihen/layeredfs" : "/kaihen/config");
    return write_text(VFS_SD, path, on ? "on\n" : "off\n") ? 0 : 0xf602;
}

int plat_signature_plugin_install(void) {
    static const char stand_in[] = "seedswap-sig (PC preview)\n";
    char *t = read_text(VFS_SD, SIGCMD_PLUGIN_FILE, 64);
    bool same = t && !strcmp(t, stand_in);
    free(t);
    if (same) return 0;
    mkdirs(VFS_SD, "/kaihen/plugins");
    return write_text(VFS_SD, SIGCMD_PLUGIN_FILE, stand_in) ? 1 : -1;
}

int plat_read_program_policy(uint64_t program, uint8_t **npdm, size_t *n, uint8_t info[0x1a4]) {
    const char *root = getenv("SEEDSWAP_PROGRAMS");
    char p[600];
    *npdm = NULL;
    *n = 0;
    if (!root) return -1;
    snprintf(p, sizeof(p), "%s/%016llx/codeinfo.bin", root, (unsigned long long)program);
    FILE *f = fopen(p, "rb");
    bool ok = f && fread(info, 1, 0x1a4, f) == 0x1a4;
    if (f) fclose(f);
    if (!ok) return -1;
    snprintf(p, sizeof(p), "%s/%016llx/main.npdm", root, (unsigned long long)program);
    f = fopen(p, "rb");
    uint8_t *d = f ? malloc(0x10000) : NULL;
    size_t got = d ? fread(d, 1, 0x10000, f) : 0;
    if (f) fclose(f);
    if (!got) { free(d); return -1; }
    *npdm = d;
    *n = got;
    return 0;
}

int plat_error_reports(ErrorReport *out, int max) {
    const char *s = getenv("SEEDSWAP_ERPT");
    if (!s) return -1;
    int n = 0;
    while (*s && n < max) {
        ErrorReport *e = &out[n];
        memset(e, 0, sizeof(*e));
        char *end = NULL;
        e->time = strtoll(s, &end, 10);
        if (!end || *end != ',') break;
        s = end + 1;
        size_t k = strcspn(s, ",");
        snprintf(e->code, sizeof(e->code), "%.*s", (int)(k < sizeof(e->code) ? k : sizeof(e->code) - 1), s);
        s += k + (s[k] == ',');
        k = strcspn(s, ";");
        snprintf(e->program, sizeof(e->program), "%.*s", (int)(k < sizeof(e->program) ? k : sizeof(e->program) - 1), s);
        s += k + (s[k] == ';');
        n++;
    }
    return n;
}

int apps_list(AppEntry **list) {
    const char *a = getenv("SEEDSWAP_APPS");
    *list = NULL;
    if (!a) return -1;
    int n = 0, cap = 0;
    for (const char *p = a; *p && grow(list, &cap, n + 1, sizeof(AppEntry));) {
        AppEntry *out = *list;
        size_t k = strcspn(p, ",");
        char id[17] = "";
        const char *eq = memchr(p, '=', k);
        if (eq && eq - p == 16) {
            memset(&out[n], 0, sizeof(out[n]));
            memcpy(id, p, 16);
            out[n].id = strtoull(id, NULL, 16);
            snprintf(out[n].name, sizeof(out[n].name), "%.*s", (int)(k - 17), eq + 1);
            const char *s2 = getenv("SEEDSWAP_SWITCH2");
            out[n].platform = s2 && strstr(s2, id) ? 1 : 0;
            n++;
        }
        p += k;
        if (*p == ',') p++;
    }
    return n;
}

int plat_read_system_patcher(uint8_t **out, size_t *size, char *err, size_t errn) {
    *out = NULL;
    *size = 0;
    const char *fail = getenv("SEEDSWAP_SYSTEM_PATCHER_FAIL");
    const char *p = getenv("SEEDSWAP_SYSTEM_PATCHER");
    if (fail || !p) {
        snprintf(err, errn, "%s", fail ? fail : "kaiHEN didn't give SeedSwap access to the system files (preview).");
        return -1;
    }
    FILE *f = fopen(p, "rb");
    if (!f) { snprintf(err, errn, "The system's patcher couldn't be opened (preview: %s).", p); return -1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 ? malloc((size_t)n) : NULL;
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        snprintf(err, errn, "The system's patcher couldn't be read (preview).");
        return -1;
    }
    fclose(f);
    *out = buf;
    *size = (size_t)n;
    return 0;
}

static char g_home_err[200];
static bool g_home_is_open;
static HomeWhere g_home_where;
static void hexs(const uint8_t *b, int n, char *out) { for (int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); }
static int home_failed(const char *call) {
    const char *f = getenv("SEEDSWAP_HOME_FAIL");
    if (f && !strcmp(f, call)) { snprintf(g_home_err, sizeof(g_home_err), "%s failed (preview: SEEDSWAP_HOME_FAIL)", call); return 1; }
    return 0;
}
static int home_path_in(char *out, size_t n, HomeWhere where, const char *dir, const char *name, const char *ext) {
    const char *h = getenv("SEEDSWAP_HOME");
    if (!h) { snprintf(g_home_err, sizeof(g_home_err), "no SEEDSWAP_HOME (preview)"); return -1; }
    const char *in = where == HOME_NAND && strcmp(dir, "launch") && strcmp(dir, "avm") ? "/nand" : "";
    snprintf(out, n, "%s%s", h, in);
    mkdir(out, 0755);
    snprintf(out, n, "%s%s/%s", h, in, dir);
    mkdir(out, 0755);
    snprintf(out, n, "%s%s/%s/%s%s", h, in, dir, name, ext);
    return 0;
}
static int home_path(char *out, size_t n, const char *dir, const char *name, const char *ext) {
    return home_path_in(out, n, g_home_where, dir, name, ext);
}
const char *home_last_error(void) { return g_home_err; }
int home_open(HomeWhere where) {
    if (home_failed("home_open") || home_failed(where == HOME_NAND ? "home_open_nand" : "home_open_sd")) return -1;
    const char *h = getenv("SEEDSWAP_HOME");
    struct stat st;
    if (!h || stat(h, &st) || !S_ISDIR(st.st_mode)) { snprintf(g_home_err, sizeof(g_home_err), "no SEEDSWAP_HOME folder (preview)"); return -1; }
    g_home_where = where;
    g_home_is_open = true;
    return 0;
}
void home_close(void) { g_home_is_open = false; }
int64_t home_free_space(void) {
    if (!g_home_is_open) return -1;
    if (g_home_where == HOME_SD) return vfs_free_space(VFS_SD);
    const char *f = getenv("SEEDSWAP_NAND_FREE");
    return f ? strtoll(f, NULL, 10) : -1;
}
int home_record_exists(uint64_t app) {
    if (!g_home_is_open || home_failed("home_record_exists")) return -1;
    char id[17], path[600];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)app);
    const char *a = getenv("SEEDSWAP_APPS");
    if (a && strstr(a, id)) return 1;
    for (int w = HOME_SD; w <= HOME_NAND; w++) {
        if (home_path_in(path, sizeof(path), (HomeWhere)w, "records", id, ".txt")) return -1;
        if (access(path, F_OK) == 0) return 1;
    }
    return 0;
}
int home_placeholder_create(const uint8_t content[16], uint8_t placeholder_out[16], int64_t size) {
    static uint64_t counter;
    if (!g_home_is_open || home_failed("home_placeholder_create")) return -1;
    memset(placeholder_out, 0, 16);
    memcpy(placeholder_out, content, 8);
    uint64_t c = ++counter;
    memcpy(placeholder_out + 8, &c, 8);
    char name[33], path[600];
    hexs(placeholder_out, 16, name);
    if (home_path(path, sizeof(path), "placeholders", name, ".nca")) return -1;
    FILE *f = fopen(path, "wb");
    if (!f || ftruncate(fileno(f), size)) { if (f) fclose(f); snprintf(g_home_err, sizeof(g_home_err), "create %s", path); return -1; }
    fclose(f);
    return 0;
}
int home_placeholder_write(const uint8_t placeholder[16], int64_t off, const void *buf, size_t n) {
    if (!g_home_is_open || home_failed("home_placeholder_write")) return -1;
    char name[33], path[600];
    hexs(placeholder, 16, name);
    if (home_path(path, sizeof(path), "placeholders", name, ".nca")) return -1;
    FILE *f = fopen(path, "r+b");
    struct stat st;
    if (!f || fstat(fileno(f), &st) || off < 0 || (uint64_t)off + n > (uint64_t)st.st_size ||
        fseeko(f, off, SEEK_SET) || fwrite(buf, 1, n, f) != n) {
        if (f) fclose(f);
        snprintf(g_home_err, sizeof(g_home_err), "write placeholder %s at %lld", name, (long long)off);
        return -1;
    }
    fclose(f);
    return 0;
}
int home_placeholder_has(const uint8_t placeholder[16]) {
    char name[33], path[600];
    hexs(placeholder, 16, name);
    if (home_path(path, sizeof(path), "placeholders", name, ".nca")) return -1;
    return access(path, F_OK) == 0;
}
int home_placeholder_delete(const uint8_t placeholder[16]) {
    char name[33], path[600];
    hexs(placeholder, 16, name);
    if (home_path(path, sizeof(path), "placeholders", name, ".nca")) return -1;
    unlink(path);
    return 0;
}
int home_content_register(const uint8_t content[16], const uint8_t placeholder[16]) {
    if (!g_home_is_open || home_failed("home_content_register")) return -1;
    char name[33], from[600], to[600];
    hexs(placeholder, 16, name);
    if (home_path(from, sizeof(from), "placeholders", name, ".nca")) return -1;
    hexs(content, 16, name);
    if (home_path(to, sizeof(to), "contents", name, ".nca")) return -1;
    if (rename(from, to)) { snprintf(g_home_err, sizeof(g_home_err), "register %s", name); return -1; }
    return 0;
}
bool home_content_has(const uint8_t content[16]) {
    char name[33], path[600];
    hexs(content, 16, name);
    return !home_path(path, sizeof(path), "contents", name, ".nca") && access(path, F_OK) == 0;
}
int home_content_size(const uint8_t content[16], int64_t *size) {
    if (!g_home_is_open || home_failed("home_content_size")) return -1;
    char name[33], path[600];
    struct stat st;
    hexs(content, 16, name);
    if (home_path(path, sizeof(path), "contents", name, ".nca")) return -1;
    if (stat(path, &st)) { snprintf(g_home_err, sizeof(g_home_err), "no content %s", name); return -1; }
    *size = st.st_size;
    return 0;
}
int home_content_read(const uint8_t content[16], int64_t off, void *buf, size_t n) {
    if (!g_home_is_open || home_failed("home_content_read")) return -1;
    char name[33], path[600];
    hexs(content, 16, name);
    if (home_path(path, sizeof(path), "contents", name, ".nca")) return -1;
    FILE *f = fopen(path, "rb");
    bool ok = f && !fseeko(f, off, SEEK_SET) && fread(buf, 1, n, f) == n;
    if (f) fclose(f);
    if (!ok) snprintf(g_home_err, sizeof(g_home_err), "read content %s at %lld", name, (long long)off);
    return ok ? 0 : -1;
}
int home_content_delete(const uint8_t content[16]) {
    if (home_failed("home_content_delete")) return -1;
    char name[33], path[600];
    hexs(content, 16, name);
    if (home_path(path, sizeof(path), "contents", name, ".nca")) return -1;
    unlink(path);
    return 0;
}
static int home_write_file(const char *dir, const char *name, const char *ext, const void *data, size_t n) {
    char path[600];
    if (home_path(path, sizeof(path), dir, name, ext)) return -1;
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(data, 1, n, f) != n) { if (f) fclose(f); snprintf(g_home_err, sizeof(g_home_err), "write %s", path); return -1; }
    fclose(f);
    return 0;
}
int home_meta_set(const uint8_t key[16], const void *meta, size_t n) {
    if (!g_home_is_open || home_failed("home_meta_set")) return -1;
    char name[33];
    hexs(key, 16, name);
    return home_write_file("meta", name, ".bin", meta, n);
}
int home_meta_get(const uint8_t key[16], void *out, size_t max, size_t *n) {
    if (!g_home_is_open || home_failed("home_meta_get")) return -1;
    char name[33], path[600];
    hexs(key, 16, name);
    if (home_path(path, sizeof(path), "meta", name, ".bin")) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(g_home_err, sizeof(g_home_err), "no content list %s", name); return -1; }
    size_t got = fread(out, 1, max, f);
    bool more = fgetc(f) != EOF;
    fclose(f);
    if (more) { snprintf(g_home_err, sizeof(g_home_err), "content list %s too long", name); return -1; }
    *n = got;
    return 0;
}
int home_meta_remove(const uint8_t key[16]) {
    if (home_failed("home_meta_remove")) return -1;
    char name[33], path[600];
    hexs(key, 16, name);
    if (home_path(path, sizeof(path), "meta", name, ".bin")) return -1;
    unlink(path);
    return 0;
}
int home_record_push_with(uint64_t app, const uint8_t (*keys)[16], int n, const uint8_t (*more)[24], int nm) {
    if (!g_home_is_open || home_failed("home_record_push")) return -1;
    char id[17], path[600], line[56];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)app);
    if (home_path(path, sizeof(path), "records", id, ".txt")) return -1;
    FILE *f = fopen(path, "ab");
    if (!f) return -1;
    for (int i = 0; i < n; i++) { hexs(keys[i], 16, line); fprintf(f, "%s\n", line); }
    for (int i = 0; i < nm; i++) { hexs(more[i], 24, line); fprintf(f, "%s\n", line); }
    fclose(f);
    return 0;
}
int home_record_push(uint64_t app, const uint8_t (*keys)[16], int n) {
    return home_record_push_with(app, keys, n, NULL, 0);
}
static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
int home_record_list(uint64_t app, uint8_t (*out)[24], int max, int *n) {
    *n = 0;
    if (!g_home_is_open || home_failed("home_record_list")) return -1;
    char id[17], path[600], line[128];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)app);
    for (int w = HOME_SD; w <= HOME_NAND; w++) {
        if (home_path_in(path, sizeof(path), (HomeWhere)w, "records", id, ".txt")) return -1;
        FILE *f = fopen(path, "rb");
        while (f && fgets(line, sizeof(line), f)) {
            size_t l = strcspn(line, "\r\n");
            if (l != 32 && l != 48) continue;
            if (*n >= max) { fclose(f); return 0; }
            uint8_t *r = out[*n];
            memset(r, 0, 24);
            bool ok = true;
            for (size_t i = 0; i < l / 2; i++) {
                int hi = hexval(line[2 * i]), lo = hexval(line[2 * i + 1]);
                if (hi < 0 || lo < 0) ok = false;
                else r[i] = (uint8_t)(hi << 4 | lo);
            }
            if (!ok) continue;
            if (l == 32) r[16] = w == HOME_NAND ? 4 : 5;
            (*n)++;
        }
        if (f) fclose(f);
    }
    const char *a = getenv("SEEDSWAP_APPS");
    if (!*n && a && strstr(a, id) && max > 0) {
        memset(out[0], 0, 24);
        for (int i = 0; i < 8; i++) out[0][i] = (uint8_t)(app >> (8 * i));
        out[0][12] = 0x80;
        out[0][16] = 5;
        *n = 1;
    }
    return 0;
}
int home_record_delete(uint64_t app) {
    if (home_failed("home_record_delete")) return -1;
    char id[17], path[600];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)app);
    for (int w = HOME_SD; w <= HOME_NAND; w++) {
        if (home_path_in(path, sizeof(path), (HomeWhere)w, "records", id, ".txt")) return -1;
        unlink(path);
    }
    return 0;
}
int home_move_install(HomeWhere from, HomeWhere to, uint64_t app,
                      const uint8_t (*keys)[16], int nkeys,
                      const uint8_t (*contents)[16], int ncontents,
                      bool (*cb)(float, const char *), bool *stopped) {
    *stopped = false;
    if (from == to || nkeys <= 0 || ncontents <= 0) {
        snprintf(g_home_err, sizeof(g_home_err), "nothing to move (preview)");
        return -1;
    }
    bool *made = calloc((size_t)ncontents, sizeof(bool));
    bool *meta_set = calloc((size_t)nkeys, sizeof(bool));
    bool *meta_had = calloc((size_t)nkeys, sizeof(bool));
    uint8_t *buf = malloc(4u << 20);
    int r = -1;
    int64_t total = 0, done = 0;
    if (!made || !meta_set || !meta_had || !buf) { snprintf(g_home_err, sizeof(g_home_err), "no memory (preview)"); goto done; }
    for (int i = 0; i < ncontents; i++) {
        char name[33], src[600], dst[600];
        hexs(contents[i], 16, name);
        if (home_path_in(src, sizeof(src), from, "contents", name, ".nca") ||
            home_path_in(dst, sizeof(dst), to, "contents", name, ".nca")) goto rollback;
        if (access(dst, F_OK) == 0) continue;
        struct stat st;
        if (stat(src, &st)) { snprintf(g_home_err, sizeof(g_home_err), "no content %s", name); goto rollback; }
        total += st.st_size;
    }
    for (int i = 0; i < ncontents; i++) {
        char name[33], src[600], dst[600], part[620];
        hexs(contents[i], 16, name);
        if (home_path_in(src, sizeof(src), from, "contents", name, ".nca") ||
            home_path_in(dst, sizeof(dst), to, "contents", name, ".nca")) goto rollback;
        if (access(dst, F_OK) == 0) continue;
        struct stat st;
        if (stat(src, &st)) { snprintf(g_home_err, sizeof(g_home_err), "no content %s", name); goto rollback; }
        FILE *in = fopen(src, "rb");
        snprintf(part, sizeof(part), "%s.part", dst);
        FILE *out = in ? fopen(part, "wb") : NULL;
        if (!in || !out) {
            if (in) fclose(in);
            if (out) fclose(out);
            snprintf(g_home_err, sizeof(g_home_err), "copy %s", name);
            goto rollback;
        }
        bool ok = true;
        for (int64_t off = 0; off < st.st_size && ok;) {
            size_t k = st.st_size - off < (int64_t)(4u << 20) ? (size_t)(st.st_size - off) : (4u << 20);
            ok = fread(buf, 1, k, in) == k && fwrite(buf, 1, k, out) == k;
            off += (int64_t)k;
            done += (int64_t)k;
            if (ok && cb && !cb(total > 0 ? (float)done / (float)total : 1.0f, "正在移动游戏")) {
                *stopped = true;
                ok = false;
            }
        }
        fclose(in);
        if (fclose(out)) ok = false;
        if (!ok || rename(part, dst)) {
            unlink(part);
            if (*stopped) r = -1;
            else snprintf(g_home_err, sizeof(g_home_err), "copy %s", name);
            goto rollback;
        }
        made[i] = true;
    }
    for (int i = 0; i < nkeys; i++) {
        char name[33], src[600], dst[600];
        hexs(keys[i], 16, name);
        if (home_path_in(src, sizeof(src), from, "meta", name, ".bin") ||
            home_path_in(dst, sizeof(dst), to, "meta", name, ".bin")) goto rollback;
        FILE *in = fopen(src, "rb");
        if (!in) { snprintf(g_home_err, sizeof(g_home_err), "no content list %s", name); goto rollback; }
        struct stat st;
        if (fstat(fileno(in), &st) || st.st_size <= 0 || (uint64_t)st.st_size > (16u << 20)) {
            fclose(in);
            snprintf(g_home_err, sizeof(g_home_err), "content list %s too long", name);
            goto rollback;
        }
        uint8_t *meta = malloc((size_t)st.st_size);
        bool ok = meta && fread(meta, 1, (size_t)st.st_size, in) == (size_t)st.st_size;
        fclose(in);
        meta_had[i] = access(dst, F_OK) == 0;
        FILE *out = ok ? fopen(dst, "wb") : NULL;
        if (out) {
            ok = fwrite(meta, 1, (size_t)st.st_size, out) == (size_t)st.st_size;
            if (fclose(out)) ok = false;
        } else ok = false;
        free(meta);
        if (!ok) { snprintf(g_home_err, sizeof(g_home_err), "write content list %s", name); goto rollback; }
        meta_set[i] = true;
    }
    {
        char id[17], path[600], line[40];
        snprintf(id, sizeof(id), "%016llx", (unsigned long long)app);
        if (home_path_in(path, sizeof(path), to, "records", id, ".txt")) goto rollback;
        FILE *f = fopen(path, "wb");
        if (!f) { snprintf(g_home_err, sizeof(g_home_err), "write the HOME record"); goto rollback; }
        for (int i = 0; i < nkeys; i++) { hexs(keys[i], 16, line); fprintf(f, "%s\n", line); }
        fclose(f);
        if (home_path_in(path, sizeof(path), from, "records", id, ".txt")) goto rollback;
        unlink(path);
    }
    for (int i = 0; i < ncontents; i++) {
        char name[33], path[600];
        hexs(contents[i], 16, name);
        if (!home_path_in(path, sizeof(path), from, "contents", name, ".nca")) unlink(path);
    }
    for (int i = 0; i < nkeys; i++) {
        char name[33], path[600];
        hexs(keys[i], 16, name);
        if (!home_path_in(path, sizeof(path), from, "meta", name, ".bin")) unlink(path);
    }
    r = 0;
    goto done;
rollback:
    for (int i = 0; i < ncontents; i++) {
        if (!made[i]) continue;
        char name[33], path[600];
        hexs(contents[i], 16, name);
        if (!home_path_in(path, sizeof(path), to, "contents", name, ".nca")) unlink(path);
    }
    for (int i = 0; i < nkeys; i++) {
        if (!meta_set[i] || meta_had[i]) continue;
        char name[33], path[600];
        hexs(keys[i], 16, name);
        if (!home_path_in(path, sizeof(path), to, "meta", name, ".bin")) unlink(path);
    }
done:
    free(made);
    free(meta_set);
    free(meta_had);
    free(buf);
    return r;
}
int home_launch_version(uint64_t app, uint32_t version) {
    if (home_failed("home_launch_version")) return -1;
    char id[17], text[16];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)app);
    snprintf(text, sizeof(text), "%u\n", version);
    return home_write_file("launch", id, ".txt", text, strlen(text));
}
int home_control_invalidate(uint64_t app) { (void)app; return home_failed("home_control_invalidate") ? -1 : 0; }
int home_version_list_read(VersionEntry *out, uint32_t max, uint32_t *count) {
    *count = 0;
    char path[600];
    if (home_failed("home_version_list_read") || home_path(path, sizeof(path), "avm", "version-list", ".bin"))
        return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    *count = (uint32_t)fread(out, sizeof(*out), max, f);
    fclose(f);
    return 0;
}
int home_version_list_write(const VersionEntry *e, uint32_t count) {
    char path[600];
    if (home_failed("home_version_list_write") || home_path(path, sizeof(path), "avm", "version-list", ".bin"))
        return -1;
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(e, sizeof(*e), count, f) == count;
    if (f) fclose(f);
    return ok ? 0 : -1;
}

bool plat_https_get(const char *url, uint8_t **out, size_t *n, size_t max, HttpsProgressFn progress, void *user,
                    char *err, size_t errn) {
    *out = NULL;
    *n = 0;
    if (!getenv("SEEDSWAP_NET")) {
        snprintf(err, errn, "No network in the PC preview (SEEDSWAP_NET).");
        return false;
    }
    if (progress && !progress(0, 0, user)) {
        snprintf(err, errn, "已停止。");
        return false;
    }
    char cur[1100];
    snprintf(cur, sizeof(cur), "%s", url);
    for (int hop = 0; hop < 8; hop++) {
        for (const char *c = cur; *c; c++)
            if (*c == '\'' || *c == '\\') {
                snprintf(err, errn, "Odd address.");
                return false;
            }
        char host[256] = "", path[1100] = "/";
        if (sscanf(cur, "https://%255[^/]%1099s", host, path) < 1 ||
            titleinfo_host_policy(host, path) == TITLEINFO_HOST_REFUSED) {
            snprintf(err, errn, "Refused: %.200s", cur);
            return false;
        }
        char tmp[] = "/tmp/seedswap-get-XXXXXX";
        int fd = mkstemp(tmp);
        if (fd < 0) {
            snprintf(err, errn, "No temporary file.");
            return false;
        }
        close(fd);
        char cmd[1800], status[1200] = "";
        snprintf(cmd, sizeof(cmd), "curl -s -m 30 --max-redirs 0 -A '" TITLEINFO_USER_AGENT "' -H 'Accept: "
                 TITLEINFO_ACCEPT "' -H 'Accept-Language: " TITLEINFO_ACCEPT_LANGUAGE
                 "' -o '%s' -w '%%{http_code} %%{redirect_url}' '%s'", tmp, cur);
        FILE *f = popen(cmd, "r");
        if (!f || !fgets(status, sizeof(status), f)) status[0] = 0;
        if (f) pclose(f);
        int code = atoi(status);
        const char *loc = strchr(status, ' ');
        if (code >= 300 && code < 400 && loc && loc[1]) {
            unlink(tmp);
            snprintf(cur, sizeof(cur), "%s", loc + 1);
            continue;
        }
        void *b = NULL;
        size_t len = 0;
        bool ok = code == 200;
        if (ok) {
            FILE *in = fopen(tmp, "rb");
            ok = in && fseek(in, 0, SEEK_END) == 0 && (len = (size_t)ftell(in)) > 0 && len <= max &&
                 fseek(in, 0, SEEK_SET) == 0 && (b = malloc(len)) && fread(b, 1, len, in) == len;
            if (in) fclose(in);
        }
        unlink(tmp);
        if (!ok) {
            free(b);
            snprintf(err, errn, "The download failed (%d).", code);
            return false;
        }
        *out = b;
        *n = len;
        return true;
    }
    snprintf(err, errn, "Too many redirects.");
    return false;
}

bool plat_keyboard(const char *guide, const char *initial, char *out, size_t outn) {
    (void)guide;
    (void)initial;
    const char *t = getenv("SEEDSWAP_KEYBOARD");
    if (!t || !*t) return false;
    snprintf(out, outn, "%s", t);
    return true;
}
