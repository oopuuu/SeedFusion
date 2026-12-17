/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "usbmove.h"
#include "usbmsc.h"
#include "pkg.h"
#include "util.h"

#define MB (1024u * 1024u)

/* One buffer for both directions: FatFs moves it straight into the bulk pipe,
 * and 1 MiB keeps a 9 GB game down to a few thousand round trips. */
static unsigned char *g_buf;

static unsigned char *buf(void) {
    if (!g_buf) g_buf = malloc(MB);
    return g_buf;
}

static void drop_buf(void) {
    free(g_buf);
    g_buf = NULL;
}

int64_t usbmove_size(const char *id) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/%s", GAMES_DIR, id);
    VfsEntry *e;
    int n;
    if (vfs_list(VFS_SD, dir, &e, &n) != 0) return 0;
    int64_t total = 0;
    for (int i = 0; i < n; i++)
        if (!e[i].is_dir) total += e[i].size;
    free(e);
    return total;
}

bool usbmove_write_ok(char *err, size_t errn) {
    static const char probe[] = "/_seedmtp_probe.bin";
    if (!usbmsc_mount()) {
        snprintf(err, errn, "%s", usbmsc_error());
        return false;
    }
    unsigned char *b = buf();
    if (!b) { snprintf(err, errn, "内存不足"); return false; }
    for (int i = 0; i < 4096; i++) b[i] = (unsigned char)(i * 7 + 11);

    void *w = usbmsc_create(probe);
    if (!w) { snprintf(err, errn, "%s", usbmsc_error()); return false; }
    const int wr = usbmsc_write(w, b, 4096);
    const int fin = usbmsc_finish(w);
    if (wr != 0 || fin != 0) {
        snprintf(err, errn, "%s", usbmsc_error());
        usbmsc_unlink(probe);
        return false;
    }

    void *r = usbmsc_open(probe);
    if (!r) {
        /* The first read after the first write came back as a disk error on
         * hardware; dropping and remounting the volume once clears that state,
         * so retry before declaring the stick unwritable. */
        char first[220];
        snprintf(first, sizeof(first), "%s", usbmsc_error());
        seedmtp_note("usb: 自检读回来失败（%s），重挂一次再试", first);
        usbmsc_umount();
        if (usbmsc_mount()) r = usbmsc_open(probe);
        if (!r) {
            snprintf(err, errn, "写进去了，但读不回来：%s", usbmsc_error());
            usbmsc_unlink(probe);
            return false;
        }
    }
    unsigned char *back = b + 8192;
    size_t got = 0;
    int rd = usbmsc_read(r, 0, back, 4096, &got);
    usbmsc_close(r);
    usbmsc_unlink(probe);
    if (rd != 0 || got != 4096 || memcmp(back, b, 4096) != 0) {
        snprintf(err, errn, "写进去的内容读回来不一样，U 盘写入不可靠");
        return false;
    }
    return true;
}

/* Small text file off the drive, NUL-terminated. The caller frees. */
static char *usb_text(const char *path, size_t max) {
    void *h = usbmsc_open(path);
    if (!h) return NULL;
    char *t = malloc(max + 1);
    if (!t) { usbmsc_close(h); return NULL; }
    size_t got = 0;
    const int rd = usbmsc_read(h, 0, (unsigned char *)t, max, &got);
    usbmsc_close(h);
    if (rd != 0 || !got) { free(t); return NULL; }
    t[got] = 0;
    return t;
}

bool usbmove_icon(const char *id, void **jpeg, size_t *n) {
    *jpeg = NULL;
    *n = 0;
    if (!usbmsc_ready()) return false;
    char p[420];
    snprintf(p, sizeof(p), "/games/%s/icon.jpg", id);
    bool d = false;
    int64_t sz = -1;
    if (usbmsc_stat(p, &d, &sz) != 0 || d || sz <= 0 || sz > 1024 * 1024) return false;
    void *h = usbmsc_open(p);
    if (!h) return false;
    unsigned char *b = malloc((size_t)sz);
    size_t got = 0;
    const int rd = b ? usbmsc_read(h, 0, b, (size_t)sz, &got) : -1;
    usbmsc_close(h);
    if (!b || rd != 0 || got != (size_t)sz) { free(b); return false; }
    *jpeg = b;
    *n = got;
    return true;
}

int usbmove_ids(char ids[][24], char (*names)[128], char (*pubs)[64], char (*vers)[24], int max) {
    if (!usbmsc_ready()) return 0;
    VfsEntry *e;
    int n;
    if (usbmsc_list("/games", &e, &n) != 0) return 0;
    int m = 0;
    for (int i = 0; i < n && m < max; i++) {
        if (!e[i].is_dir || !e[i].name[0] || e[i].name[0] == '.') continue;
        /* Same test the export itself makes: exefs.nsp and romfs.bin are what
         * makes a folder a game. control.nacp is only the name plate, and some
         * converted games do not carry one - requiring it here used to hide a
         * freshly sent game from the library. */
        char exefs[560], romfs[560], path[512];
        snprintf(exefs, sizeof(exefs), "/games/%s/exefs.nsp", e[i].name);
        snprintf(romfs, sizeof(romfs), "/games/%s/romfs.bin", e[i].name);
        bool d = false;
        if (usbmsc_stat(exefs, &d, NULL) != 0 || d) continue;
        if (usbmsc_stat(romfs, &d, NULL) != 0 || d) continue;
        snprintf(ids[m], 24, "%s", e[i].name);
        names[m][0] = 0;
        if (pubs) pubs[m][0] = 0;
        if (vers) vers[m][0] = 0;
        /* game.ini travels with the copy, so the drive shows the same plate the
         * card did instead of the bare title id. */
        snprintf(path, sizeof(path), "/games/%s/game.ini", e[i].name);
        char *ini = usb_text(path, 4096);
        if (ini) {
            ini_get(ini, "name", names[m], 128);
            if (pubs) ini_get(ini, "publisher", pubs[m], 64);
            if (vers) ini_get(ini, "version", vers[m], 24);
            free(ini);
        }
        if (!names[m][0]) {
            snprintf(path, sizeof(path), "/games/%s/control.nacp", e[i].name);
            if (usbmsc_stat(path, &d, NULL) == 0 && !d) {
                void *h = usbmsc_open(path);
                if (h) {
                    static unsigned char nacp[0x4000];
                    size_t got = 0;
                    if (usbmsc_read(h, 0, nacp, sizeof(nacp), &got) == 0 && got > 0)
                        pkg_nacp_names(nacp, got, names[m], 128, NULL, 0);
                    usbmsc_close(h);
                }
            }
        }
        if (!names[m][0]) snprintf(names[m], 128, "%s", ids[m]);
        m++;
    }
    free(e);
    return m;
}

/* ---------------- card -> drive ---------------- */

bool usbmove_export(const char *id, ProgressFn cb, char *err, size_t errn) {
    char src[512];
    snprintf(src, sizeof(src), "%s/%s", GAMES_DIR, id);
    bool is_dir = false;
    if (vfs_stat(VFS_SD, src, &is_dir, NULL) != 0 || !is_dir) {
        snprintf(err, errn, "卡上没有 %s", src);
        return false;
    }
    if (!usbmsc_mount()) { snprintf(err, errn, "%s", usbmsc_error()); return false; }

    VfsEntry *e;
    int n;
    if (vfs_list(VFS_SD, src, &e, &n) != 0) { snprintf(err, errn, "读不出 %s", src); return false; }
    /* A game that has been switched into a host keeps its files there, so the
     * library folder is left behind empty. Sending that would "succeed" while
     * moving nothing, and the card copy would then be deleted. */
    bool has_exefs = false, has_romfs = false;
    for (int i = 0; i < n; i++) {
        if (e[i].is_dir) continue;
        if (!strcmp(e[i].name, "exefs.nsp")) has_exefs = true;
        else if (!strcmp(e[i].name, "romfs.bin")) has_romfs = true;
    }
    if (!has_exefs || !has_romfs) {
        snprintf(err, errn, "%s 里没有 exefs.nsp / romfs.bin，游戏文件大概已经切换进宿主目录了：先在库页切到别的游戏，"
                            "等它回到库里再传。", src);
        free(e);
        return false;
    }
    int64_t total = 0, largest = 0;
    for (int i = 0; i < n; i++)
        if (!e[i].is_dir) {
            total += e[i].size;
            if (e[i].size > largest) largest = e[i].size;
        }
    const int64_t freeb = usbmsc_free();
    if (freeb >= 0 && freeb < total + 8 * MB) {
        char a[32], b[32];
        fmt_bytes((unsigned long long)total, a, sizeof(a));
        fmt_bytes((unsigned long long)(freeb > 0 ? freeb : 0), b, sizeof(b));
        snprintf(err, errn, "U 盘空间不够：要 %s，剩 %s", a, b);
        free(e);
        return false;
    }
    if (largest > 0 && !buf()) { snprintf(err, errn, "内存不足"); free(e); return false; }

    if (usbmsc_mkdir("/games") != 0) {
        snprintf(err, errn, "U 盘上建不了 games 目录：%s", usbmsc_error());
        free(e);
        return false;
    }
    char dst[320];
    snprintf(dst, sizeof(dst), "/games/%s", id);
    bool created = true;
    if (usbmsc_stat(dst, &created, NULL) == 0 && created) {
        snprintf(err, errn, "U 盘上已经有 %s，先搬走它再传这一份。", dst);
        free(e);
        return false;
    }
    created = true;
    if (usbmsc_mkdir(dst) != 0) {
        snprintf(err, errn, "U 盘上建不了 %s：%s", dst, usbmsc_error());
        free(e);
        return false;
    }

    bool ok = true;
    int64_t done = 0;
    for (int i = 0; i < n && ok; i++) {
        if (e[i].is_dir) continue;
        char sp[600], dp[400];
        snprintf(sp, sizeof(sp), "%s/%s", src, e[i].name);
        snprintf(dp, sizeof(dp), "%s/%s", dst, e[i].name);
        VfsFile *f = vfs_open(VFS_SD, sp, false);
        void *w = f ? usbmsc_create(dp) : NULL;
        if (!f || !w) {
            snprintf(err, errn, "打不开 %s（%s）", e[i].name, f ? usbmsc_error() : vfs_last_error());
            if (f) vfs_close(f);
            if (w) usbmsc_finish(w);
            ok = false;
            break;
        }
        int64_t at = 0;
        while (ok && at < e[i].size) {
            size_t got = 0;
            if (vfs_read(f, at, g_buf, MB, &got) != 0 || !got) {
                snprintf(err, errn, "读 %s 失败（%s）", e[i].name, vfs_last_error());
                ok = false;
                break;
            }
            if (usbmsc_write(w, g_buf, got) != 0) {
                snprintf(err, errn, "写 %s 失败（%s）", e[i].name, usbmsc_error());
                ok = false;
                break;
            }
            at += (int64_t)got;
            done += (int64_t)got;
            if (cb && !cb(total ? (float)((double)done / (double)total) : 0.f, e[i].name)) {
                snprintf(err, errn, "已取消");
                ok = false;
            }
        }
        const int fin = usbmsc_finish(w);   /* always closed, even after a failure */
        if (ok && fin != 0) {
            snprintf(err, errn, "写 %s 落盘失败（%s）", e[i].name, usbmsc_error());
            ok = false;
        }
        vfs_close(f);
        if (!ok) break;
        bool d = false;
        int64_t sz = -1;
        if (usbmsc_stat(dp, &d, &sz) != 0 || d || sz != e[i].size) {
            snprintf(err, errn, "%s 拷到 U 盘后大小不对（%lld / %lld）", e[i].name, (long long)sz,
                     (long long)e[i].size);
            ok = false;
        }
    }
    free(e);
    drop_buf();
    if (!ok) {
        /* Nothing on the card was touched yet, so the half-written copy on the
         * drive is all there is to take back. */
        if (created) {
            VfsEntry *g;
            int gn;
            if (usbmsc_list(dst, &g, &gn) == 0) {
                for (int i = 0; i < gn; i++) {
                    char p[400];
                    snprintf(p, sizeof(p), "%s/%s", dst, g[i].name);
                    usbmsc_unlink(p);
                }
                free(g);
            }
            usbmsc_unlink(dst);
        }
        return false;
    }

    if (vfs_rmtree(VFS_SD, src) != 0) {
        snprintf(err, errn, "已完整拷到 U 盘，但删不掉卡上的 %s（%s）", src, vfs_last_error());
        return false;
    }
    app_log("usb move out: %s -> %s, %lld bytes", src, dst, (long long)total);
    return true;
}

/* ---------------- drive -> card ---------------- */

bool usbmove_import(const char *id, ProgressFn cb, char *err, size_t errn) {
    char usbdir[320];
    snprintf(usbdir, sizeof(usbdir), "/games/%s", id);
    bool d = false;
    if (usbmsc_stat(usbdir, &d, NULL) != 0 || !d) {
        snprintf(err, errn, "U 盘上没有 %s", usbdir);
        return false;
    }
    VfsEntry *e;
    int n;
    if (usbmsc_list(usbdir, &e, &n) != 0) { snprintf(err, errn, "读不出 %s：%s", usbdir, usbmsc_error()); return false; }
    int64_t total = 0;
    for (int i = 0; i < n; i++)
        if (!e[i].is_dir) total += e[i].size;

    char dst[512];
    snprintf(dst, sizeof(dst), "%s/%s", GAMES_DIR, id);
    bool exists = false;
    if (vfs_stat(VFS_SD, dst, &exists, NULL) == 0 && exists) {
        snprintf(err, errn, "卡上已经有 %s，先处理掉它再搬这一份。", dst);
        free(e);
        return false;
    }
    if (total > 0) {
        const int64_t freeb = vfs_free_space(VFS_SD);
        if (freeb > 0 && freeb < total + 64 * MB) {
            char a[32], b[32];
            fmt_bytes((unsigned long long)total, a, sizeof(a));
            fmt_bytes((unsigned long long)freeb, b, sizeof(b));
            snprintf(err, errn, "卡上空间不够：要 %s，剩 %s", a, b);
            free(e);
            return false;
        }
    }
    vfs_mkdir(VFS_SD, GAMES_DIR);
    const bool created = vfs_mkdir(VFS_SD, dst) == 0;
    if (!created) {
        bool have = false;
        if (vfs_stat(VFS_SD, dst, &have, NULL) != 0 || !have) {
            snprintf(err, errn, "卡上建不了 %s", dst);
            free(e);
            return false;
        }
    }
    if (total > 0 && !buf()) { snprintf(err, errn, "内存不足"); free(e); return false; }

    bool ok = true;
    int64_t done = 0;
    for (int i = 0; i < n && ok; i++) {
        if (e[i].is_dir) continue;
        char sp[400], dp[600];
        snprintf(sp, sizeof(sp), "%s/%s", usbdir, e[i].name);
        snprintf(dp, sizeof(dp), "%s/%s", dst, e[i].name);
        void *r = usbmsc_open(sp);
        if (!r) { snprintf(err, errn, "读不了 %s（%s）", sp, usbmsc_error()); ok = false; break; }
        if (vfs_create(VFS_SD, dp, e[i].size) != 0) {
            snprintf(err, errn, "卡上建不了 %s（%s）", e[i].name, vfs_last_error());
            usbmsc_close(r);
            ok = false;
            break;
        }
        VfsFile *w = vfs_open(VFS_SD, dp, true);
        if (!w) {
            snprintf(err, errn, "卡上写不了 %s（%s）", e[i].name, vfs_last_error());
            usbmsc_close(r);
            ok = false;
            break;
        }
        int64_t at = 0;
        while (ok && at < e[i].size) {
            size_t want = (size_t)((e[i].size - at) < (int64_t)MB ? (e[i].size - at) : (int64_t)MB);
            size_t got = 0;
            if (usbmsc_read(r, at, g_buf, want, &got) != 0 || !got) {
                snprintf(err, errn, "读 U 盘上的 %s 失败（%s）", e[i].name, usbmsc_error());
                ok = false;
                break;
            }
            if (vfs_write(w, at, g_buf, got) != 0) {
                snprintf(err, errn, "写卡上的 %s 失败（%s）", e[i].name, vfs_last_error());
                ok = false;
                break;
            }
            at += (int64_t)got;
            done += (int64_t)got;
            if (cb && !cb(total ? (float)((double)done / (double)total) : 0.f, e[i].name)) {
                snprintf(err, errn, "已取消");
                ok = false;
            }
        }
        if (ok && vfs_flush(w) != 0) { snprintf(err, errn, "落盘失败（%s）", vfs_last_error()); ok = false; }
        vfs_close(w);
        usbmsc_close(r);
        if (!ok) break;
        bool have = false;
        int64_t sz = -1;
        if (vfs_stat(VFS_SD, dp, &have, &sz) != 0 || have || sz != e[i].size) {
            snprintf(err, errn, "%s 拷到卡上后大小不对（%lld / %lld）", e[i].name, (long long)sz,
                     (long long)e[i].size);
            ok = false;
        }
    }
    if (ok) {
        for (int i = 0; i < n; i++) {
            char sp[400];
            snprintf(sp, sizeof(sp), "%s/%s", usbdir, e[i].name);
            if (usbmsc_unlink(sp) != 0) {
                snprintf(err, errn, "已拷到卡上，但删不掉 U 盘上的 %s", e[i].name);
                ok = false;
                break;
            }
        }
        if (ok && usbmsc_unlink(usbdir) != 0) {
            snprintf(err, errn, "已拷到卡上，但删不掉 U 盘上的目录 %s", usbdir);
            ok = false;
        }
    }
    free(e);
    drop_buf();
    if (!ok) {
        /* The drive copy is untouched; take back the half-copied directory so
         * the card does not keep a broken game that looks installed. */
        if (created) vfs_rmtree(VFS_SD, dst);
        return false;
    }
    app_log("usb move in: %s -> %s, %lld bytes", usbdir, dst, (long long)total);
    return true;
}
