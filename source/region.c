/* SPDX-License-Identifier: GPL-2.0-only */
#include "region.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto.h"
#include "region_core.h"

#define REGION_EXEFS_MAX (512u * 1024 * 1024)
#define REGION_IO_CHUNK (1u << 20)
#define REGION_INI_MAX (1u << 20)
#define REGION_PATH_MAX 700

static bool load_all(VfsRoot root, const char *path, uint8_t **out, size_t *n) {
    void *v = NULL;
    *out = NULL;
    *n = 0;
    if (!read_blob(root, path, REGION_EXEFS_MAX, &v, n)) return false;
    *out = v;
    return true;
}

bool region_backup_exists(const RegionTarget *t) {
    if (!t->exefs_bak[0]) return false;
    bool is_dir = false;
    int64_t size = -1;
    return vfs_stat(t->root, t->exefs_bak, &is_dir, &size) == 0 && !is_dir && size > 0;
}

/* Create parent directories for a file path on `root` (USB mkdir is not
 * recursive, so create component by component). */
static bool ensure_parent(VfsRoot root, const char *path, char *err, size_t errn) {
    char dir[600];
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) return true;
    size_t len = (size_t)(slash - path);
    if (len >= sizeof(dir)) {
        snprintf(err, errn, "路径太长：%s", path);
        return false;
    }
    memcpy(dir, path, len);
    dir[len] = 0;
    if (root == VFS_USB) {
        char part[600];
        for (size_t i = 1; i <= len; i++) {
            if (dir[i] != '/' && dir[i] != 0) continue;
            memcpy(part, dir, i);
            part[i] = 0;
            bool d = false;
            if (vfs_stat(root, part, &d, NULL) == 0) {
                if (!d) {
                    snprintf(err, errn, "%s 不是目录", part);
                    return false;
                }
                continue;
            }
            if (vfs_mkdir(root, part) != 0) {
                snprintf(err, errn, "建不了目录 %s：%s", part, vfs_last_error());
                return false;
            }
        }
        return true;
    }
    if (!mkdirs(root, dir)) {
        snprintf(err, errn, "建不了目录 %s：%s", dir, vfs_last_error());
        return false;
    }
    return true;
}

bool region_write_file(VfsRoot root, const char *path, const uint8_t *data, size_t n, char *err, size_t errn) {
    char part[640], old[640];
    if (!ensure_parent(root, path, err, errn)) return false;
    snprintf(part, sizeof(part), "%s.part", path);
    snprintf(old, sizeof(old), "%s.old", path);
    vfs_delete(root, part);
    vfs_delete(root, old);
    if (vfs_create(root, part, (int64_t)n) != 0) {
        snprintf(err, errn, "建不了 %s：%s", part, vfs_last_error());
        return false;
    }
    VfsFile *f = vfs_open(root, part, true);
    bool ok = f != NULL;
    if (ok) {
        size_t done = 0;
        while (done < n) {
            size_t want = n - done > REGION_IO_CHUNK ? REGION_IO_CHUNK : n - done;
            if (vfs_write(f, (int64_t)done, data + done, want) != 0) {
                ok = false;
                break;
            }
            done += want;
        }
        if (ok && vfs_flush(f) != 0) ok = false;
    }
    if (f) vfs_close(f);
    if (!ok) {
        vfs_delete(root, part);
        snprintf(err, errn, "写不进 %s：%s", path, vfs_last_error());
        return false;
    }
    /* Read back before replacing the real file. */
    VfsFile *v = vfs_open(root, part, false);
    ok = v != NULL && vfs_size(v) == (int64_t)n;
    uint8_t *buf = ok ? malloc(REGION_IO_CHUNK) : NULL;
    ok = ok && buf != NULL;
    for (size_t at = 0; ok && at < n;) {
        size_t want = n - at > REGION_IO_CHUNK ? REGION_IO_CHUNK : n - at, got = 0;
        if (vfs_read(v, (int64_t)at, buf, want, &got) != 0 || got != want || memcmp(buf, data + at, want) != 0)
            ok = false;
        at += got;
    }
    if (v) vfs_close(v);
    free(buf);
    if (!ok) {
        vfs_delete(root, part);
        snprintf(err, errn, "%s 写完后读回校验没通过，原文件未动。", path);
        return false;
    }
    bool is_dir = false;
    int64_t old_sz = -1;
    bool existed = vfs_stat(root, path, &is_dir, &old_sz) == 0 && !is_dir;
    if (existed && vfs_rename(root, path, old) != 0) {
        vfs_delete(root, part);
        snprintf(err, errn, "无法移开旧文件 %s：%s", path, vfs_last_error());
        return false;
    }
    if (vfs_rename(root, part, path) != 0) {
        if (existed) vfs_rename(root, old, path);
        vfs_delete(root, part);
        snprintf(err, errn, "无法放入新文件 %s：%s", path, vfs_last_error());
        return false;
    }
    if (existed) vfs_delete(root, old);
    return true;
}

static bool report(ProgressFn cb, float frac, const char *text) {
    return !cb || cb(frac, text);
}

/* ---- path helpers ------------------------------------------------------- */

static void path_dir(const char *path, char *out, size_t n) {
    const char *slash = strrchr(path, '/');
    if (!n) return;
    if (!slash) {
        out[0] = 0;
        return;
    }
    size_t len = (size_t)(slash - path);
    if (len >= n) len = n - 1;
    memcpy(out, path, len);
    out[len] = 0;
}

static void sibling_path(const char *path, const char *name, char *out, size_t n) {
    char dir[REGION_PATH_MAX];
    path_dir(path, dir, sizeof(dir));
    snprintf(out, n, "%s/%s", dir, name);
}

static void with_suffix(const char *path, const char *suffix, char *out, size_t n) {
    snprintf(out, n, "%s%s", path, suffix);
}

static void sha_hex(const uint8_t *data, size_t n, char out[65]) {
    static const char HEX[] = "0123456789abcdef";
    uint8_t h[32];
    fsha256(data, n, h);
    for (int i = 0; i < 32; i++) {
        out[2 * i] = HEX[h[i] >> 4];
        out[2 * i + 1] = HEX[h[i] & 15];
    }
    out[64] = 0;
}

/* Copies the original game.ini text (or builds a minimal one when there was
 * none) and puts the patched exefs.nsp's SHA-256 and size into it. */
static char *ini_with_exefs(const char *orig, uint64_t title_id, const char *sha, size_t size) {
    char *t = NULL;
    if (orig && orig[0]) {
        t = strdup(orig);
    } else {
        char head[96];
        snprintf(head, sizeof(head), "id=%016llx\ntitle_id=%016llX\n", (unsigned long long)title_id,
                 (unsigned long long)title_id);
        t = strdup(head);
    }
    if (!t) return NULL;
    char num[32];
    snprintf(num, sizeof(num), "%zu", size);
    ini_text_set(&t, "exefs_sha256", sha);
    ini_text_set(&t, "exefs_size", num);
    return t;
}

static void drop_backups(const RegionTarget *t) {
    vfs_delete(t->root, t->exefs_bak);
    vfs_delete(t->root, t->game_ini_bak);
}

/* Removes a region-base.nsp left in the library folder by the older build,
 * where that name held the original backup. Only called once the new state is
 * safely in place. */
static void drop_legacy_base(const RegionTarget *t) {
    char p[REGION_PATH_MAX], exdir[REGION_PATH_MAX], inidir[REGION_PATH_MAX];
    if (t->game_ini[0]) {
        sibling_path(t->game_ini, REGION_TEMP_NAME, p, sizeof(p));
        vfs_delete(t->root, p);
        path_dir(t->game_ini, inidir, sizeof(inidir));
        if (t->exefs[0]) {
            path_dir(t->exefs, exdir, sizeof(exdir));
            if (strcmp(exdir, inidir)) {
                sibling_path(t->exefs, REGION_TEMP_NAME, p, sizeof(p));
                vfs_delete(t->root, p);
            }
        }
    }
}

/* ---- state changes ------------------------------------------------------ */

/* Original untouched: keep exefs.nsp/game.ini as .bak, put the generated
 * region-base.nsp in place as exefs.nsp and write a new game.ini carrying the
 * patched exefs.nsp hash. Rolls back every rename on failure. */
static bool commit_apply(const RegionTarget *t, const uint8_t *patched, size_t patched_n, const char *orig_ini,
                         char *err, size_t errn) {
    char tmp_ex[REGION_PATH_MAX], tmp_ini[REGION_PATH_MAX], sha[65];
    sibling_path(t->exefs, REGION_TEMP_NAME, tmp_ex, sizeof(tmp_ex));
    with_suffix(t->game_ini, ".new", tmp_ini, sizeof(tmp_ini));
    sha_hex(patched, patched_n, sha);
    char *new_ini = ini_with_exefs(orig_ini, t->title_id, sha, patched_n);
    if (!new_ini) {
        snprintf(err, errn, "内存不足，无法生成新的 game.ini。");
        return false;
    }
    if (!region_write_file(t->root, tmp_ex, patched, patched_n, err, errn)) {
        free(new_ini);
        return false;
    }
    if (!region_write_file(t->root, tmp_ini, (const uint8_t *)new_ini, strlen(new_ini), err, errn)) {
        vfs_delete(t->root, tmp_ex);
        free(new_ini);
        return false;
    }
    free(new_ini);

    vfs_delete(t->root, t->exefs_bak);
    vfs_delete(t->root, t->game_ini_bak);
    if (vfs_rename(t->root, t->exefs, t->exefs_bak) != 0) {
        snprintf(err, errn, "原版 exefs.nsp 改名为 exefs.nsp.bak 失败：%s", vfs_last_error());
        vfs_delete(t->root, tmp_ex);
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    if (vfs_rename(t->root, tmp_ex, t->exefs) != 0) {
        snprintf(err, errn, "region-base.nsp 改名为 exefs.nsp 失败：%s", vfs_last_error());
        vfs_rename(t->root, t->exefs_bak, t->exefs);
        vfs_delete(t->root, tmp_ex);
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    bool ini_dir = false;
    bool had_ini = vfs_stat(t->root, t->game_ini, &ini_dir, NULL) == 0 && !ini_dir;
    if (had_ini && vfs_rename(t->root, t->game_ini, t->game_ini_bak) != 0) {
        snprintf(err, errn, "原版 game.ini 改名为 game.ini.bak 失败：%s", vfs_last_error());
        vfs_delete(t->root, t->exefs);
        vfs_rename(t->root, t->exefs_bak, t->exefs);
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    if (vfs_rename(t->root, tmp_ini, t->game_ini) != 0) {
        snprintf(err, errn, "写入新的 game.ini 失败：%s", vfs_last_error());
        if (had_ini) vfs_rename(t->root, t->game_ini_bak, t->game_ini);
        vfs_delete(t->root, t->exefs);
        vfs_rename(t->root, t->exefs_bak, t->exefs);
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    drop_legacy_base(t);
    return true;
}

/* The file already carries the patch (older Mod / IPS / previous build):
 * reconstruct the untouched original from its patch words as exefs.nsp.bak,
 * keep game.ini.bak, and update game.ini to match the active exefs.nsp. */
static bool commit_adopt(const RegionTarget *t, const uint8_t *orig, size_t orig_n, const uint8_t *cur, size_t cur_n,
                         const char *orig_ini, char *err, size_t errn) {
    char tmp_ini[REGION_PATH_MAX], sha[65];
    with_suffix(t->game_ini, ".new", tmp_ini, sizeof(tmp_ini));
    sha_hex(cur, cur_n, sha);
    char *new_ini = ini_with_exefs(orig_ini, t->title_id, sha, cur_n);
    if (!new_ini) {
        snprintf(err, errn, "内存不足，无法生成新的 game.ini。");
        return false;
    }
    if (!region_write_file(t->root, tmp_ini, (const uint8_t *)new_ini, strlen(new_ini), err, errn)) {
        free(new_ini);
        return false;
    }
    free(new_ini);
    if (!region_write_file(t->root, t->exefs_bak, orig, orig_n, err, errn)) {
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    bool ini_dir = false;
    bool had_ini = vfs_stat(t->root, t->game_ini, &ini_dir, NULL) == 0 && !ini_dir;
    vfs_delete(t->root, t->game_ini_bak);
    if (had_ini && vfs_rename(t->root, t->game_ini, t->game_ini_bak) != 0) {
        snprintf(err, errn, "原版 game.ini 改名为 game.ini.bak 失败：%s", vfs_last_error());
        vfs_delete(t->root, t->exefs_bak);
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    if (vfs_rename(t->root, tmp_ini, t->game_ini) != 0) {
        snprintf(err, errn, "更新 game.ini 失败：%s", vfs_last_error());
        if (had_ini) vfs_rename(t->root, t->game_ini_bak, t->game_ini);
        vfs_delete(t->root, t->exefs_bak);
        vfs_delete(t->root, tmp_ini);
        return false;
    }
    drop_legacy_base(t);
    return true;
}

/* Puts exefs.nsp.bak back as exefs.nsp and game.ini.bak back as game.ini.
 * When the original had no game.ini.bak, only its exefs hash is refreshed. */
static bool commit_restore(const RegionTarget *t, const uint8_t *base, size_t base_n, char *err, size_t errn) {
    char old_ex[REGION_PATH_MAX], old_ini[REGION_PATH_MAX], sha[65];
    with_suffix(t->exefs, ".old", old_ex, sizeof(old_ex));
    with_suffix(t->game_ini, ".old", old_ini, sizeof(old_ini));
    vfs_delete(t->root, old_ex);
    vfs_delete(t->root, old_ini);
    bool dir = false;
    bool had_ex = vfs_stat(t->root, t->exefs, &dir, NULL) == 0 && !dir;
    if (had_ex && vfs_rename(t->root, t->exefs, old_ex) != 0) {
        snprintf(err, errn, "当前 exefs.nsp 无法移开：%s", vfs_last_error());
        return false;
    }
    if (vfs_rename(t->root, t->exefs_bak, t->exefs) != 0) {
        snprintf(err, errn, "exefs.nsp.bak 无法改回 exefs.nsp：%s", vfs_last_error());
        if (had_ex) vfs_rename(t->root, old_ex, t->exefs);
        return false;
    }
    bool ini_dir = false;
    bool has_ini_bak = vfs_stat(t->root, t->game_ini_bak, &ini_dir, NULL) == 0 && !ini_dir;
    bool had_ini = vfs_stat(t->root, t->game_ini, &ini_dir, NULL) == 0 && !ini_dir;
    bool ini_ok = true;
    char tmp_ini[REGION_PATH_MAX];
    with_suffix(t->game_ini, ".new", tmp_ini, sizeof(tmp_ini));
    if (has_ini_bak) {
        /* Restore game.ini.bak, keeping exefs_sha256 pinned to the bytes that
         * were actually put back (they can differ from the pre-patch file when
         * the backup was reconstructed from patch words). */
        char *bak = read_text(t->root, t->game_ini_bak, REGION_INI_MAX);
        if (!bak) {
            snprintf(err, errn, "读不出 game.ini.bak：%s", vfs_last_error());
            ini_ok = false;
        } else {
            sha_hex(base, base_n, sha);
            char *ni = ini_with_exefs(bak, t->title_id, sha, base_n);
            free(bak);
            if (!ni) {
                snprintf(err, errn, "内存不足，无法还原 game.ini。");
                ini_ok = false;
            } else if (!region_write_file(t->root, tmp_ini, (const uint8_t *)ni, strlen(ni), err, errn)) {
                free(ni);
                ini_ok = false;
            } else {
                free(ni);
                if (had_ini && vfs_rename(t->root, t->game_ini, old_ini) != 0) {
                    snprintf(err, errn, "当前 game.ini 无法移开：%s", vfs_last_error());
                    ini_ok = false;
                } else if (vfs_rename(t->root, tmp_ini, t->game_ini) != 0) {
                    snprintf(err, errn, "还原后的 game.ini 无法放回：%s", vfs_last_error());
                    if (had_ini) vfs_rename(t->root, old_ini, t->game_ini);
                    ini_ok = false;
                }
            }
        }
        if (!ini_ok) vfs_delete(t->root, tmp_ini);
    } else if (had_ini) {
        char *ini = read_text(t->root, t->game_ini, REGION_INI_MAX);
        if (ini) {
            sha_hex(base, base_n, sha);
            char *ni = ini_with_exefs(ini, t->title_id, sha, base_n);
            free(ini);
            if (ni) {
                char e2[200] = "";
                if (!region_write_file(t->root, t->game_ini, (const uint8_t *)ni, strlen(ni), e2, sizeof(e2))) {
                    snprintf(err, errn, "game.ini 的 exefs_sha256 没能同步更新：%s", e2);
                    ini_ok = false;
                }
                free(ni);
            }
        }
    }
    if (!ini_ok) {
        /* Put the patched file and the backup back exactly as they were. */
        vfs_rename(t->root, t->exefs, t->exefs_bak);
        if (had_ex) vfs_rename(t->root, old_ex, t->exefs);
        return false;
    }
    if (has_ini_bak) vfs_delete(t->root, t->game_ini_bak);
    if (has_ini_bak && had_ini) vfs_delete(t->root, old_ini);
    if (had_ex) vfs_delete(t->root, old_ex);
    drop_legacy_base(t);
    return true;
}

/* A file that carries the patch but has no backup (older Mod / IPS): write
 * the reconstructed original back over exefs.nsp and refresh game.ini. */
static bool commit_revert(const RegionTarget *t, const uint8_t *orig, size_t orig_n, char *err, size_t errn) {
    char tmp_ex[REGION_PATH_MAX], old_ex[REGION_PATH_MAX], sha[65];
    sibling_path(t->exefs, REGION_TEMP_NAME, tmp_ex, sizeof(tmp_ex));
    with_suffix(t->exefs, ".old", old_ex, sizeof(old_ex));
    if (!region_write_file(t->root, tmp_ex, orig, orig_n, err, errn)) return false;
    vfs_delete(t->root, old_ex);
    if (vfs_rename(t->root, t->exefs, old_ex) != 0) {
        snprintf(err, errn, "当前 exefs.nsp 无法移开：%s", vfs_last_error());
        vfs_delete(t->root, tmp_ex);
        return false;
    }
    if (vfs_rename(t->root, tmp_ex, t->exefs) != 0) {
        snprintf(err, errn, "原版 region-base.nsp 无法改名为 exefs.nsp：%s", vfs_last_error());
        vfs_rename(t->root, old_ex, t->exefs);
        vfs_delete(t->root, tmp_ex);
        return false;
    }
    bool dir = false;
    bool ini_ok = true;
    if (vfs_stat(t->root, t->game_ini, &dir, NULL) == 0 && !dir) {
        char *ini = read_text(t->root, t->game_ini, REGION_INI_MAX);
        if (ini) {
            sha_hex(orig, orig_n, sha);
            char *ni = ini_with_exefs(ini, t->title_id, sha, orig_n);
            free(ini);
            if (ni) {
                char e2[200] = "";
                if (!region_write_file(t->root, t->game_ini, (const uint8_t *)ni, strlen(ni), e2, sizeof(e2))) {
                    snprintf(err, errn, "game.ini 的 exefs_sha256 没能同步更新：%s", e2);
                    ini_ok = false;
                }
                free(ni);
            }
        }
    }
    if (!ini_ok) {
        vfs_delete(t->root, t->exefs);
        vfs_rename(t->root, old_ex, t->exefs);
        return false;
    }
    if (vfs_delete(t->root, old_ex) != 0) app_log("region patch: leftover %s could not be removed", old_ex);
    drop_legacy_base(t);
    return true;
}

RegionOutcome region_toggle(const RegionTarget *t, bool want_on, ProgressFn cb, char *err, size_t errn) {
    if (!region_recipe_exists(t->title_id)) {
        snprintf(err, errn, "这个游戏还没有内置的区域补丁。");
        return REGION_RES_FAILED;
    }
    if (!report(cb, 0.03f, "读取游戏文件")) return REGION_RES_FAILED;
    uint8_t *cur = NULL;
    size_t cur_n = 0;
    if (!load_all(t->root, t->exefs, &cur, &cur_n)) {
        snprintf(err, errn, "读不出 %s：%s", t->exefs, vfs_last_error());
        return REGION_RES_FAILED;
    }
    RegionOutcome out = REGION_RES_FAILED;
    uint8_t *base_img = NULL;
    size_t base_img_n = 0;
    char why[240] = "";
    bool have_base = region_backup_exists(t);
    RegionWords words = region_inspect(cur, cur_n, t->title_id, why, sizeof(why));

    /* The game changed build after a patch was applied: the old backup no
     * longer matches this file and must never be restored over it. */
    if (have_base && words == REGION_WORDS_BAD_BUILD) {
        bool base_valid = false;
        if (load_all(t->root, t->exefs_bak, &base_img, &base_img_n)) {
            char bw[160] = "";
            RegionWords bs = region_inspect(base_img, base_img_n, t->title_id, bw, sizeof(bw));
            base_valid = bs == REGION_WORDS_OLD || bs == REGION_WORDS_NEW;
        }
        free(base_img);
        base_img = NULL;
        base_img_n = 0;
        if (base_valid) {
            drop_backups(t);
            app_log("region patch: dropped stale backup %s (%s)", t->exefs_bak, why);
            have_base = false;
            if (!want_on) {
                out = REGION_RES_STALE_BACKUP;
                goto done;
            }
        }
    }
    if (words == REGION_WORDS_BAD_FILE || words == REGION_WORDS_BAD_BUILD || words == REGION_WORDS_BAD_RECIPE) {
        snprintf(err, errn, "%s", why[0] ? why : "游戏文件读不出 main 模块。");
        goto done;
    }

    if (want_on) {
        if (have_base) {
            if (words == REGION_WORDS_NEW) {
                out = REGION_RES_NOTHING;
                goto done;
            }
            if (words == REGION_WORDS_OLD) {
                /* Leftover backup beside an unpatched file: drop it and apply. */
                drop_backups(t);
                have_base = false;
            }
        }
        if (words == REGION_WORDS_MIXED) {
            snprintf(err, errn, "%s", why[0] ? why : "目标指令状态不一致，没有改动任何文件。");
            goto done;
        }
        char *ini = read_text(t->root, t->game_ini, REGION_INI_MAX);
        if (words == REGION_WORDS_NEW) {
            /* Already patched (older Mod / IPS): reconstruct the original. */
            if (!report(cb, 0.3f, "生成原版备份")) {
                free(ini);
                goto done;
            }
            uint8_t *orig = NULL;
            size_t orig_n = 0;
            if (!region_build(cur, cur_n, t->title_id, false, &orig, &orig_n, err, errn)) {
                free(ini);
                goto done;
            }
            if (!report(cb, 0.65f, "保存原版备份")) {
                free(orig);
                free(ini);
                goto done;
            }
            bool ok = commit_adopt(t, orig, orig_n, cur, cur_n, ini, err, errn);
            free(orig);
            free(ini);
            if (!ok) goto done;
            region_cleanup_legacy(t->title_id);
            app_log("region patch: adopted existing patch in %s (%s)", t->exefs, t->name ? t->name : "?");
            out = REGION_RES_ADOPTED;
            goto done;
        }
        /* words == REGION_WORDS_OLD */
        uint8_t *patched = NULL;
        size_t patched_n = 0;
        if (!report(cb, 0.3f, "重建打过补丁的代码模块")) {
            free(ini);
            goto done;
        }
        if (!region_build(cur, cur_n, t->title_id, true, &patched, &patched_n, err, errn)) {
            free(ini);
            goto done;
        }
        if (!report(cb, 0.62f, "生成 region-base.nsp 并备份原文件")) {
            free(patched);
            free(ini);
            goto done;
        }
        bool ok = commit_apply(t, patched, patched_n, ini, err, errn);
        free(patched);
        free(ini);
        if (!ok) goto done;
        region_cleanup_legacy(t->title_id);
        app_log("region patch: applied to %s (%s, %zu bytes; exefs.nsp.bak + game.ini.bak kept)", t->exefs,
                t->name ? t->name : "?", patched_n);
        out = REGION_RES_APPLIED;
        goto done;
    }

    /* want_on == false */
    if (!have_base) {
        if (words == REGION_WORDS_OLD) {
            out = REGION_RES_NOTHING;
            goto done;
        }
        if (words == REGION_WORDS_NEW) {
            if (!report(cb, 0.3f, "把代码改回原样")) goto done;
            uint8_t *orig = NULL;
            size_t orig_n = 0;
            if (!region_build(cur, cur_n, t->title_id, false, &orig, &orig_n, err, errn)) goto done;
            if (!report(cb, 0.7f, "写回 exefs.nsp 并同步 game.ini")) {
                free(orig);
                goto done;
            }
            bool ok = commit_revert(t, orig, orig_n, err, errn);
            free(orig);
            if (!ok) goto done;
            region_cleanup_legacy(t->title_id);
            app_log("region patch: reverted foreign patch in %s (%s)", t->exefs, t->name ? t->name : "?");
            out = REGION_RES_REVERTED;
            goto done;
        }
        snprintf(err, errn, "%s", why[0] ? why : "目标指令状态不一致，没有改动任何文件。");
        goto done;
    }

    /* A backup exists: it must be the untouched original of this build. */
    if (!load_all(t->root, t->exefs_bak, &base_img, &base_img_n)) {
        snprintf(err, errn, "原版备份读不出来（%s）：%s", t->exefs_bak, vfs_last_error());
        goto done;
    }
    char bwhy[160] = "";
    RegionWords bw = region_inspect(base_img, base_img_n, t->title_id, bwhy, sizeof(bwhy));
    if (bw != REGION_WORDS_OLD) {
        /* Backup belongs to another build or is unusable: drop it instead of
         * overwriting the game with mismatched code. */
        app_log("region patch: dropped unusable backup %s (%s)", t->exefs_bak, bwhy);
        drop_backups(t);
        free(base_img);
        base_img = NULL;
        base_img_n = 0;
        if (words == REGION_WORDS_NEW) {
            if (!report(cb, 0.4f, "把代码改回原样")) goto done;
            uint8_t *orig = NULL;
            size_t orig_n = 0;
            if (!region_build(cur, cur_n, t->title_id, false, &orig, &orig_n, err, errn)) goto done;
            bool ok = report(cb, 0.75f, "写回 exefs.nsp 并同步 game.ini") &&
                      commit_revert(t, orig, orig_n, err, errn);
            free(orig);
            if (!ok) goto done;
            region_cleanup_legacy(t->title_id);
            out = REGION_RES_REVERTED;
            goto done;
        }
        if (words == REGION_WORDS_OLD) {
            out = REGION_RES_STALE_BACKUP;
            goto done;
        }
        snprintf(err, errn, "%s", why[0] ? why : "目标指令状态不一致，没有改动任何文件。");
        goto done;
    }
    if (words == REGION_WORDS_NEW) {
        if (!report(cb, 0.7f, "还原 exefs.nsp 和 game.ini")) goto done;
        if (!commit_restore(t, base_img, base_img_n, err, errn)) goto done;
        region_cleanup_legacy(t->title_id);
        app_log("region patch: restored original %s and game.ini (%s)", t->exefs, t->name ? t->name : "?");
        out = REGION_RES_RESTORED;
        goto done;
    }
    if (words == REGION_WORDS_OLD) {
        /* The game file is already original; the backups are redundant. */
        drop_backups(t);
        drop_legacy_base(t);
        region_cleanup_legacy(t->title_id);
        out = REGION_RES_RESTORED;
        goto done;
    }
    snprintf(err, errn, "%s", why[0] ? why : "目标指令状态不一致，没有改动任何文件。");

done:
    free(base_img);
    free(cur);
    if (out != REGION_RES_FAILED) report(cb, 1.f, "完成");
    return out;
}

void region_cleanup_legacy(uint64_t title_id) {
    char dir[160];
    snprintf(dir, sizeof(dir), "/kaihen/exefs_patches/seedswap-region-%016llx", (unsigned long long)title_id);
    bool is_dir = false;
    if (vfs_stat(VFS_SD, dir, &is_dir, NULL) != 0 || !is_dir) return;
    if (vfs_rmtree(VFS_SD, dir) == 0) app_log("region patch: removed old runtime IPS folder %s", dir);
}

void region_cleanup_legacy_all(void) {
    for (int i = 0; i < region_recipe_count(); i++) region_cleanup_legacy(region_recipe_title(i));
}
