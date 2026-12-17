#include <stdio.h>
#include <string.h>

// SPDX-License-Identifier: GPL-2.0-only
#include "platform.h"
#include "streamsrc.h"
#include "usbmsc.h"

/* A path that the MTP server feeds: reads are served from RAM, nothing is stored. */
static StreamSrc *g_stream;
static char g_stream_path[768];

void vfs_bind_stream(const char *path, StreamSrc *s) {
    snprintf(g_stream_path, sizeof(g_stream_path), "%s", path ? path : "");
    g_stream = s;
}

static bool is_stream_path(const char *path) {
    return g_stream && g_stream_path[0] && path && strcmp(path, g_stream_path) == 0;
}

#include "util.h"
#include "vfs_raw.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { K_PLAIN, K_DIR, K_SIB, K_ALT };

static void delete_parts(VfsRoot r, const char *path);

static char g_lerr[256];
static bool g_lset;

static void lerr(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_lerr, sizeof(g_lerr), fmt, ap);
    va_end(ap);
    g_lset = true;
}

const char *vfs_last_error(void) { return g_lset ? g_lerr : pvfs_last_error(); }

static int64_t vfs_part_size(void) {
#ifndef __SWITCH__
    const char *e = getenv("SEEDSWAP_PART_SIZE");
    if (e && atoll(e) > 0) return atoll(e);
#endif
    return 0xFFFF0000ll;
}

static int64_t fat32_max(void) {
#ifndef __SWITCH__
    const char *e = getenv("SEEDSWAP_FAT32_MAX");
    if (e && atoll(e) > 0) return atoll(e);
#endif
    return 0xFFFFFFFFll;
}

static bool dump_name(const char *path) {
    const char *dot = strrchr(path, '.'), *slash = strrchr(path, '/');
    if (!dot || (slash && dot < slash)) return false;
    return !strcasecmp(dot, ".nsp") || !strcasecmp(dot, ".nsz") || !strcasecmp(dot, ".xci") || !strcasecmp(dot, ".xcz") ||
           !strcasecmp(dot, ".nup");
}

static bool parts_folder_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return dump_name(path) || !strcmp(slash ? slash + 1 : path, "romfs.bin");
}

static int parts_kind(const char *path) { return parts_folder_name(path) ? K_DIR : K_SIB; }

typedef struct { char form; int start, width; } AltWay;
static const AltWay ALT[] = {
    {'n', 1, 3}, {'n', 0, 3}, {'n', 1, 2}, {'n', 0, 1}, {'n', 1, 1}, {'n', 0, 4}, {'n', 1, 4}, {'w', 1, 0},
    {'w', 0, 0}, {'l', 0, 0}, {'x', 0, 0}, {'m', 1, 0}, {'m', 0, 0}, {'M', 1, 3}, {'M', 0, 3},
};
#define ALT_N ((int)(sizeof(ALT) / sizeof(ALT[0])))

static bool alt_name(const AltWay *w, const char *path, int i, char *out, size_t n) {
    const int k = i + w->start;
    const char *slash = strrchr(path, '/'), *base = slash ? slash + 1 : path, *dot = strrchr(base, '.');
    out[0] = 0;
    switch (w->form) {
    case 'n': snprintf(out, n, "%s.%0*d", path, w->width, k); return true;
    case 'w': snprintf(out, n, "%s.part%d", path, k); return true;
    case 'l':
        if (k >= 26 * 26) return false;
        snprintf(out, n, "%s.%c%c", path, 'a' + k / 26, 'a' + k % 26);
        return true;
    case 'x':
        if (k > 9 || !dot || strcasecmp(dot, ".nup")) return false;
        snprintf(out, n, "%.*s%c", (int)strlen(path) - 1, path, '0' + k);
        return true;
    case 'm':
    case 'M':
        if (!dot || dot == base) return false;
        if (w->form == 'm') snprintf(out, n, "%.*s.part%d%s", (int)(dot - path), path, k, dot);
        else snprintf(out, n, "%.*s.%0*d%s", (int)(dot - path), path, w->width, k, dot);
        return true;
    }
    return false;
}

static void part_name(int kind, const char *path, int i, char *out, size_t n) {
    if (kind == K_DIR) snprintf(out, n, "%s/%02d", path, i);
    else if (kind == K_SIB) snprintf(out, n, "%s.%02d", path, i);
    else if (kind >= K_ALT && kind < K_ALT + ALT_N) alt_name(&ALT[kind - K_ALT], path, i, out, n);
    else snprintf(out, n, "%s", path);
}

static bool raw_file(VfsRoot r, const char *path, int64_t *size) {
    bool dir = false;
    return pvfs_stat(r, path, &dir, size) == 0 && !dir;
}

static bool put_size(int64_t **s, int *cap, int64_t **want, int i, int64_t v) {
    if (!want) return true;
    if (!grow(s, cap, i + 1, sizeof(**s))) return false;
    (*s)[i] = v;
    return true;
}

static int lookup(VfsRoot r, const char *path, int *kind, int *n, int64_t **sizes) {
    bool dir = false, ok = true;
    int64_t size = 0, *s = NULL;
    int cap = 0, t = -1;
    char p[1024];
    *n = 0;
    if (sizes) *sizes = NULL;
    if (pvfs_stat(r, path, &dir, &size) == 0) {
        if (!dir) {
            *kind = K_PLAIN;
            *n = 1;
            ok = put_size(&s, &cap, sizes, 0, size);
            t = 0;
            goto done;
        }
        if (!parts_folder_name(path)) return 1;
        *kind = K_DIR;
    } else {
        *kind = K_SIB;
    }
    for (int i = 0; ok; i++) {
        part_name(*kind, path, i, p, sizeof(p));
        if (!raw_file(r, p, &size)) break;
        ok = put_size(&s, &cap, sizes, i, size);
        ++*n;
    }
    if (*n) {
        t = 0;
        goto done;
    }
    if (*kind == K_DIR) {
        t = 1;
        goto done;
    }
    if (!dump_name(path)) goto done;
    for (int w = 0; ok && t < 0 && w < ALT_N; w++) {
        int c = 0;
        for (; ok; c++) {
            if (!alt_name(&ALT[w], path, c, p, sizeof(p)) || !raw_file(r, p, &size)) break;
            ok = put_size(&s, &cap, sizes, c, size);
        }
        if (c >= 2) {
            *kind = K_ALT + w;
            *n = c;
            t = 0;
        }
    }
done:
    if (!ok) {
        free(s);
        lerr("%s 的各部分内存不足", path);
        return -1;
    }
    if (t == 0 && sizes) *sizes = s;
    else free(s);
    return t;
}

int vfs_stat(VfsRoot r, const char *path, bool *is_dir, int64_t *size) {
    g_lset = false;
    if (r == VFS_USB) return usbmsc_stat(path, is_dir, size);
    if (usbmsc_is_path(path)) return usbmsc_stat(path, is_dir, size);
    if (r == VFS_SD && is_stream_path(path)) {
        if (is_dir) *is_dir = false;
        if (size) *size = (int64_t)stream_size(g_stream);
        return 0;
    }
    if (r != VFS_SD) return pvfs_stat(r, path, is_dir, size);
    int kind, n;
    int64_t *sizes = NULL;
    int t = lookup(r, path, &kind, &n, size ? &sizes : NULL);
    if (t < 0) return -1;
    if (is_dir) *is_dir = t == 1;
    if (size) {
        *size = 0;
        for (int i = 0; t == 0 && i < n; i++) *size += sizes[i];
    }
    free(sizes);
    return 0;
}

static bool part_suffix(const char *name, size_t *base_len, int *num) {
    size_t l = strlen(name), d = 0;
    while (d < l && name[l - 1 - d] >= '0' && name[l - 1 - d] <= '9') d++;
    if (d < 2 || d > 4 || d + 2 > l || name[l - 1 - d] != '.' || (d > 2 && name[l - d] == '0')) return false;
    *base_len = l - d - 1;
    *num = atoi(name + l - d);
    return true;
}

static int find_entry(const VfsEntry *e, int n, const char *name, size_t len) {
    for (int i = 0; i < n; i++)
        if (strlen(e[i].name) == len && !strncmp(e[i].name, name, len)) return i;
    return -1;
}

static int find_file(const VfsEntry *e, int n, const char *name) {
    int j = find_entry(e, n, name, strlen(name));
    return j >= 0 && !e[j].is_dir ? j : -1;
}

static int alt_parts(const VfsEntry *e, int n, const char *whole, int *idx) {
    char p[300];
    if (!dump_name(whole) || find_entry(e, n, whole, strlen(whole)) >= 0) return -1;
    snprintf(p, sizeof(p), "%s.00", whole);
    if (find_file(e, n, p) >= 0) return -1;
    for (int w = 0; w < ALT_N; w++) {
        int c = 0;
        while (c < n && alt_name(&ALT[w], whole, c, p, sizeof(p)) && (idx[c] = find_file(e, n, p)) >= 0) c++;
        if (c >= 2) return w | c << 8;
    }
    return -1;
}

static void alt_group(VfsEntry *e, int n, int i, bool *drop, int *idx) {
    char whole[3][256];
    const char *name = e[i].name, *dot = strrchr(name, '.');
    int m = 0;
    if (!dot || dot == name) return;
    snprintf(whole[m++], sizeof(whole[0]), "%.*s", (int)(dot - name), name);
    if (strlen(dot) == 4 && dot[3] >= '0' && dot[3] <= '9') {
        snprintf(whole[m], sizeof(whole[0]), "%s", name);
        whole[m++][strlen(name) - 1] = dot[3] >= 'A' && dot[3] <= 'Z' ? 'P' : 'p';
    }
    for (const char *c = dot - 1; c > name; c--)
        if (*c == '.') {
            snprintf(whole[m++], sizeof(whole[0]), "%.*s%s", (int)(c - name), name, dot);
            break;
        }
    for (int k = 0; k < m; k++) {
        int got = alt_parts(e, n, whole[k], idx);
        if (got < 0 || idx[0] != i) continue;
        const int parts = got >> 8;
        int64_t total = 0;
        for (int j = 0; j < parts; j++) total += e[idx[j]].size;
        for (int j = 1; j < parts; j++) drop[idx[j]] = true;
        snprintf(e[i].name, sizeof(e[i].name), "%s", whole[k]);
        e[i].size = total;
        return;
    }
}

int vfs_list(VfsRoot r, const char *dir, VfsEntry **out, int *count) {
    g_lset = false;
    if (r == VFS_USB) {
        if (usbmsc_list(dir, out, count) != 0) { lerr("%s", usbmsc_error()); return -1; }
        return 0;
    }
    if (pvfs_list(r, dir, out, count) != 0 || r != VFS_SD) return r != VFS_SD ? 0 : -1;
    VfsEntry *e = *out;
    int n = *count, m = 0;
    bool *drop = calloc((size_t)n + 1, 1), *group = calloc((size_t)n + 1, 1);
    int *idx = malloc(((size_t)n + 1) * sizeof(int));
    if (!drop || !group || !idx) { free(drop); free(group); free(idx); return 0; }
    for (int i = 0; i < n; i++)
        if (!e[i].is_dir && !drop[i]) alt_group(e, n, i, drop, idx);
    free(idx);
    for (int i = 0; i < n; i++) {
        size_t bl;
        int num;
        if (drop[i]) continue;
        if (e[i].is_dir && parts_folder_name(e[i].name)) {
            char p[1024];
            int kind, parts;
            int64_t *sizes = NULL;
            size_t dl = strlen(dir);
            snprintf(p, sizeof(p), "%.*s/%s", (int)(dl && dir[dl - 1] == '/' ? dl - 1 : dl), dir, e[i].name);
            if (lookup(r, p, &kind, &parts, &sizes) == 0) {
                e[i].is_dir = false;
                e[i].size = 0;
                for (int k = 0; k < parts; k++) e[i].size += sizes[k];
            }
            free(sizes);
        } else if (!e[i].is_dir && part_suffix(e[i].name, &bl, &num)) {
            if (find_entry(e, n, e[i].name, bl) >= 0) continue;
            if (num != 0) {
                drop[i] = true;
                continue;
            }
            group[i] = true;
        }
    }
    for (int i = 0; i < n; i++) {
        size_t bl;
        int num;
        if (!group[i] || !part_suffix(e[i].name, &bl, &num)) continue;
        int64_t total = e[i].size;
        for (int k = 1;; k++) {
            char q[300];
            snprintf(q, sizeof(q), "%.*s.%02d", (int)bl, e[i].name, k);
            int j = find_entry(e, n, q, strlen(q));
            if (j < 0 || e[j].is_dir) break;
            total += e[j].size;
        }
        e[i].name[bl] = 0;
        e[i].size = total;
    }
    for (int i = 0; i < n; i++)
        if (!drop[i]) e[m++] = e[i];
    free(drop);
    free(group);
    *count = m;
    return 0;
}

struct VfsFile {
    VfsRoot r;
    int kind, n, cap;
    bool write;
    StreamSrc *stream;
    void *usb;              /* a file on the USB volume, read straight through */
    void *usbw;             /* a file on the USB volume being written */
    PVfsFile **p;
    int64_t *start;
    char path[768];
};

static bool file_room(VfsFile *f, int need) {
    if (need <= f->cap) return true;
    int cap = f->cap ? f->cap : 4;
    while (cap < need) cap *= 2;
    PVfsFile **p = realloc(f->p, (size_t)cap * sizeof(*p));
    if (!p) return false;
    f->p = p;
    int64_t *s = realloc(f->start, ((size_t)cap + 1) * sizeof(*s));
    if (!s) return false;
    if (!f->start) s[0] = 0;
    f->start = s;
    f->cap = cap;
    return true;
}

static void file_free(VfsFile *f) {
    free(f->p);
    free(f->start);
    free(f);
}

VfsFile *vfs_open(VfsRoot r, const char *path, bool write) {
    g_lset = false;
    VfsFile *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->r = r;
    f->write = write;
    snprintf(f->path, sizeof(f->path), "%s", path);
    int64_t *sizes = NULL;
    if (r == VFS_USB) {
        if (write) {
            f->usbw = usbmsc_create(path);
            if (!f->usbw) { lerr("打开 %s：%s", path, usbmsc_error()); free(f); return NULL; }
        } else {
            f->usb = usbmsc_open(path);
            if (!f->usb) { lerr("打开 %s：%s", path, usbmsc_error()); free(f); return NULL; }
        }
        f->kind = K_PLAIN;
        f->n = 0;
        return f;
    }
    if (!write && usbmsc_is_path(path)) {
        f->usb = usbmsc_open(path);
        if (!f->usb) { lerr("打开 %s：%s", path, usbmsc_error()); free(f); return NULL; }
        f->kind = K_PLAIN;
        f->n = 0;
        return f;
    }
    if (!write && is_stream_path(path)) {
        f->kind = K_PLAIN;
        f->n = 1;
        f->stream = g_stream;
        return f;
    }
    if (r != VFS_SD) {
        f->kind = K_PLAIN;
        f->n = 1;
    } else if (lookup(r, path, &f->kind, &f->n, &sizes) != 0) {
        lerr("open %s: no such file", path);
        free(f);
        return NULL;
    }
    if (!file_room(f, f->n)) {
        lerr("打开 %s：内存不足", path);
        free(sizes);
        file_free(f);
        return NULL;
    }
    for (int i = 0; i < f->n; i++) {
        char p[1024];
        part_name(f->kind, path, i, p, sizeof(p));
        f->p[i] = pvfs_open(r, p, write);
        if (!f->p[i]) {
            for (int k = 0; k < i; k++) pvfs_close(f->p[k]);
            free(sizes);
            file_free(f);
            return NULL;
        }
        f->start[i + 1] = f->start[i] + (f->kind == K_PLAIN || !sizes ? 0 : sizes[i]);
    }
    free(sizes);
    return f;
}

static int part_at(const VfsFile *f, int64_t off) {
    for (int i = 0; i < f->n - 1; i++)
        if (off < f->start[i + 1]) return i;
    return f->n - 1;
}

int vfs_read(VfsFile *f, int64_t off, void *buf, size_t n, size_t *got) {
    g_lset = false;
    if (f->usb) return usbmsc_read(f->usb, off, buf, n, got);
    if (f->usbw) return usbmsc_read(f->usbw, off, buf, n, got);
    if (f->stream) return stream_read(f->stream, (uint64_t)off, buf, n, got);
    if (f->kind == K_PLAIN) return pvfs_read(f->p[0], off, buf, n, got);
    size_t done = 0;
    while (done < n) {
        int i = part_at(f, off);
        int64_t end = f->start[i + 1];
        if (off >= end) break;
        size_t want = n - done;
        if ((int64_t)want > end - off) want = (size_t)(end - off);
        size_t k = 0;
        if (pvfs_read(f->p[i], off - f->start[i], (char *)buf + done, want, &k) != 0) {
            if (got) *got = done;
            return -1;
        }
        done += k;
        off += (int64_t)k;
        if (k < want) break;
    }
    if (got) *got = done;
    return 0;
}

int vfs_write(VfsFile *f, int64_t off, const void *buf, size_t n) {
    g_lset = false;
    if (f->usbw) {
        if (usbmsc_write_at(f->usbw, off, buf, n) != 0) { lerr("%s", usbmsc_error()); return -1; }
        return 0;
    }
    if (f->kind == K_PLAIN) {
        if (pvfs_write(f->p[0], off, buf, n) == 0) return 0;
        int64_t size = pvfs_size(f->p[0]);
        if (f->r != VFS_SD || !f->write || off + (int64_t)n <= fat32_max() || size < 0 || off > size) return -1;
        char p[1024], aside[1024];
        const int kind = parts_kind(f->path);
        part_name(kind, f->path, 0, p, sizeof(p));
        snprintf(aside, sizeof(aside), "%s.whole", f->path);
        pvfs_flush(f->p[0]);
        pvfs_close(f->p[0]);
        delete_parts(f->r, f->path);
        bool moved = kind == K_SIB ? pvfs_rename(f->r, f->path, p) == 0
                                   : pvfs_rename(f->r, f->path, aside) == 0 && vfs_mkdir(f->r, f->path) == 0 &&
                                         pvfs_rename(f->r, aside, p) == 0;
        if (!moved || !(f->p[0] = pvfs_open(f->r, p, true))) {
            lerr("%s grew past 4 GB and could not be kept in parts (%s)", f->path, pvfs_last_error());
            if (!raw_file(f->r, f->path, NULL)) {
                if (kind == K_SIB) {
                    pvfs_rename(f->r, p, f->path);
                } else {
                    if (raw_file(f->r, p, NULL)) pvfs_rename(f->r, p, aside);
                    pvfs_rmtree(f->r, f->path);
                    pvfs_rename(f->r, aside, f->path);
                }
            }
            f->p[0] = pvfs_open(f->r, f->path, true);
            if (!f->p[0]) f->n = 0;
            return -1;
        }
        f->kind = kind;
        f->start[0] = 0;
        f->start[1] = size;
        app_log("%s: past 4 GB, now kept in parts", f->path);
    }
    const int64_t part = vfs_part_size();
    size_t done = 0;
    while (done < n) {
        int i = part_at(f, off);
        bool last = i == f->n - 1;
        int64_t cap = f->start[i + 1] - f->start[i];
        if (last && cap < part) cap = part;
        int64_t end = f->start[i] + cap;
        if (off > f->start[f->n]) { lerr("write past the end of %s", f->path); return -1; }
        if (off >= end) {
            if (!file_room(f, f->n + 1)) { lerr("%s：内存不足，无法再分配一块", f->path); return -1; }
            char p[1024];
            part_name(f->kind, f->path, f->n, p, sizeof(p));
            if (pvfs_create(f->r, p, 0) != 0 || !(f->p[f->n] = pvfs_open(f->r, p, true))) return -1;
            f->start[f->n + 1] = f->start[f->n];
            f->n++;
            continue;
        }
        size_t want = n - done;
        if ((int64_t)want > end - off) want = (size_t)(end - off);
        if (pvfs_write(f->p[i], off - f->start[i], (const char *)buf + done, want) != 0) return -1;
        done += want;
        off += (int64_t)want;
        if (last && off > f->start[i + 1]) f->start[i + 1] = off;
    }
    return 0;
}

int vfs_flush(VfsFile *f) {
    if (f->usbw) {
        if (usbmsc_sync(f->usbw) != 0) { lerr("%s", usbmsc_error()); return -1; }
        return 0;
    }
    int rc = 0;
    for (int i = 0; i < f->n; i++)
        if (pvfs_flush(f->p[i]) != 0) rc = -1;
    return rc;
}

int64_t vfs_size(VfsFile *f) {
    if (f->usb) return usbmsc_size(f->usb);
    if (f->usbw) return usbmsc_written(f->usbw);
    if (f->stream) return (int64_t)stream_size(f->stream);
    if (f->kind == K_PLAIN) return pvfs_size(f->p[0]);
    int64_t total = 0;
    for (int i = 0; i < f->n; i++) {
        int64_t s = pvfs_size(f->p[i]);
        if (s < 0) return -1;
        f->start[i] = total;
        total += s;
    }
    f->start[f->n] = total;
    return total;
}

void vfs_close(VfsFile *f) {
    if (!f) return;
    if (f->usbw) {
        /* Sync and close; a failing flush was already reported by vfs_flush. */
        usbmsc_finish(f->usbw);
        free(f);
        return;
    }
    if (f->usb) {
        usbmsc_close(f->usb);
        free(f);
        return;
    }
    if (f->stream) {
        free(f);
        return;
    }
    for (int i = 0; i < f->n; i++) pvfs_close(f->p[i]);
    file_free(f);
}

static void delete_parts(VfsRoot r, const char *path) {
    for (int i = 0, miss = 0; miss < 64; i++) {
        char p[1024];
        part_name(K_SIB, path, i, p, sizeof(p));
        if (raw_file(r, p, NULL)) {
            pvfs_delete(r, p);
            miss = 0;
        } else {
            miss++;
        }
    }
}

int vfs_create(VfsRoot r, const char *path, int64_t size) {
    g_lset = false;
    if (r == VFS_USB) {
        const int64_t cap = usbmsc_max_file();
        if (cap > 0 && size > cap) {
            lerr("%s 要占 %.2f GB，这块盘上的文件最大只能 %.2f GB。把它格式化成 exFAT 再转。",
                 path, (double)size / 1e9, (double)cap / 1e9);
            return -1;
        }
        void *h = usbmsc_create(path);
        if (!h) { lerr("建不了 %s：%s", path, usbmsc_error()); return -1; }
        if (usbmsc_finish(h) != 0) { lerr("建不了 %s：%s", path, usbmsc_error()); return -1; }
        return 0;
    }
    if (r != VFS_SD || size <= fat32_max()) return pvfs_create(r, path, size);
    if (vfs_stat(r, path, NULL, NULL) == 0) { lerr("create %s: it exists", path); return -1; }
    if (pvfs_create(r, path, size) == 0) return 0;
    char first[200];
    snprintf(first, sizeof(first), "%s", pvfs_last_error());
    const int64_t part = vfs_part_size();
    int parts = (int)((size + part - 1) / part);
    const int kind = parts_kind(path);
    if (kind == K_DIR && vfs_mkdir(r, path) != 0) {
        lerr("create %s (as one file: %s; in parts: %s)", path, first, pvfs_last_error());
        return -1;
    }
    for (int i = 0; i < parts; i++) {
        char p[1024];
        part_name(kind, path, i, p, sizeof(p));
        int64_t s = i == parts - 1 ? size - (int64_t)i * part : part;
        if (pvfs_create(r, p, s) != 0) {
            lerr("create %s (as one file: %s; in parts: %s)", path, first, pvfs_last_error());
            if (kind == K_DIR) pvfs_rmtree(r, path);
            else delete_parts(r, path);
            return -1;
        }
    }
    app_log("%s: %.2f GB in %d parts (the card takes no file this big)", path, (double)size / 1e9, parts);
    return 0;
}

int vfs_delete(VfsRoot r, const char *path) {
    g_lset = false;
    if (r == VFS_USB) {
        /* usbmsc_unlink refuses a folder; a folder here is a half-written game
         * that is being taken back, so it goes with everything in it. */
        bool dir = false;
        if (usbmsc_stat(path, &dir, NULL) != 0) return 0;
        if (dir) {
            if (usbmsc_rmtree(path) != 0) { lerr("%s", usbmsc_error()); return -1; }
            return 0;
        }
        if (usbmsc_unlink(path) != 0) { lerr("%s", usbmsc_error()); return -1; }
        return 0;
    }
    if (r != VFS_SD) return pvfs_delete(r, path);
    int kind, n;
    int t = lookup(r, path, &kind, &n, NULL);
    if (t != 0) { lerr("delete %s: no such file", path); return -1; }
    int rc = kind == K_DIR ? pvfs_rmtree(r, path) : kind == K_PLAIN ? pvfs_delete(r, path) : 0;
    for (int i = 0; kind >= K_ALT && i < n; i++) {
        char p[1024];
        part_name(kind, path, i, p, sizeof(p));
        if (pvfs_delete(r, p) != 0) rc = -1;
    }
    delete_parts(r, path);
    return rc;
}

int vfs_rmtree(VfsRoot r, const char *path) {
    g_lset = false;
    if (r == VFS_USB) {
        if (usbmsc_rmtree(path) != 0) { lerr("%s", usbmsc_error()); return -1; }
        return 0;
    }
    return pvfs_rmtree(r, path);
}

int vfs_rename(VfsRoot r, const char *from, const char *to) {
    g_lset = false;
    if (r == VFS_USB) {
        if (usbmsc_rename(from, to) != 0) { lerr("%s", usbmsc_error()); return -1; }
        return 0;
    }
    if (r != VFS_SD) return pvfs_rename(r, from, to);
    int kind, n;
    int t = lookup(r, from, &kind, &n, NULL);
    if (t < 0) { lerr("rename: %s missing", from); return -1; }
    const int to_kind = parts_kind(to);
    if (t == 1 || kind == K_PLAIN || (kind == K_DIR && to_kind == K_DIR)) {
        if (t == 0 && vfs_stat(r, to, NULL, NULL) == 0) { lerr("rename target exists: %s", to); return -1; }
        return pvfs_rename(r, from, to);
    }
    if (vfs_stat(r, to, NULL, NULL) == 0) { lerr("rename target exists: %s", to); return -1; }
    delete_parts(r, to);
    if (to_kind == K_DIR && vfs_mkdir(r, to) != 0) { lerr("rename %s: %s", from, pvfs_last_error()); return -1; }
    for (int i = 0; i < n; i++) {
        char a[1024], b[1024];
        part_name(kind, from, i, a, sizeof(a));
        part_name(to_kind, to, i, b, sizeof(b));
        if (pvfs_rename(r, a, b) != 0) {
            char e[200];
            snprintf(e, sizeof(e), "%s", pvfs_last_error());
            for (int k = 0; k < i; k++) {
                part_name(kind, from, k, a, sizeof(a));
                part_name(to_kind, to, k, b, sizeof(b));
                pvfs_rename(r, b, a);
            }
            if (to_kind == K_DIR) pvfs_rmtree(r, to);
            lerr("rename %s part %d: %s", from, i, e);
            return -1;
        }
    }
    if (kind == K_DIR) pvfs_rmtree(r, from);
    return 0;
}
