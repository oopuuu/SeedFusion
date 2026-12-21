// SPDX-License-Identifier: GPL-2.0-only
#include "convert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "compat/nsofile.h"
#include "compat_words.h"
#include "crypto.h"
#include "fixes.h"
#include "mods.h"
#include "nsp.h"
#include "nup.h"
#include "nup_stream.h"
#include "stage.h"
#include "ui.h"
#include "wb.h"

#define DEVICE_SAVE "_ZN2nn2fs19MountDeviceSaveDataEPKc"

/* Where the converted copy goes. The card is the default; a package picked on the
 * drive can go straight back onto that drive instead, which is the only way to
 * convert a game bigger than the card has room for. One conversion runs at a
 * time, so a file-static is enough. */
static VfsRoot g_dst = VFS_SD;

void convert_set_dst(VfsRoot r) { g_dst = r == VFS_USB ? VFS_USB : VFS_SD; }

VfsRoot convert_dst(void) { return g_dst; }

const char *convert_dst_where(void) { return g_dst == VFS_USB ? "U 盘" : "SD 卡"; }

static const struct {
    uint64_t id;
    const char *name, *note;
} PROGRAM_NOTES[] = {
    {0x010049900f546000ull, "Super Mario 3D All-Stars (menu)", "the launcher menu: on Seedsow it closes about 10 s in"},
    {0x010049900f546001ull, "Super Mario 64 (3D All-Stars)", "needs JIT, which Seedsow cannot give; closes at start"},
    {0x010049900f546002ull, "Super Mario Sunshine (3D All-Stars)", "plays; its code module needs kaiHEN's RO"},
    {0x010049900f546003ull, "Super Mario Galaxy (3D All-Stars)", "32-bit; closes at start, cause unknown"},
};

static int vfs_cb(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) == 0 && got == n ? 0 : -1;
}

typedef struct {
    VfsFile *f[2];
    Pkg *base, *update;
    Nup *nup;
    NupStream *stream;
} Dumps;

static void dumps_close(Dumps *d) {
    if (d->update && d->update != d->base) pkg_close(d->update);
    if (d->base) pkg_close(d->base);
    nup_close(d->nup);
    for (int i = 0; i < 2; i++)
        if (d->f[i]) vfs_close(d->f[i]);
    memset(d, 0, sizeof(*d));
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool dumps_open(const char *base_path, const char *update_path, const char *keys_path, Dumps *d, char *err,
                       size_t errn) {
    memset(d, 0, sizeof(*d));
    if (nup_is_name(base_path)) {
        if (update_path && update_path[0] && strcmp(update_path, base_path)) {
            snprintf(err, errn, "A .nup already holds its update; it can't be combined with another update dump.");
            return false;
        }
        char e2[300];
        d->f[0] = vfs_open(VFS_SD, base_path, false);
        if (!d->f[0]) {
            snprintf(err, errn, "%s cannot be opened (%s).", base_name(base_path), vfs_last_error());
            return false;
        }
        d->nup = nup_open(vfs_cb, d->f[0], (uint64_t)vfs_size(d->f[0]), e2, sizeof(e2));
        if (!d->nup) {
            snprintf(err, errn, "%s: %s", base_name(base_path), e2);
            dumps_close(d);
            return false;
        }
        if (!nup_base(d->nup)) {
            snprintf(err, errn, "%s is DLC, not a game. Add the game to the library first, then add this to it.",
                     base_name(base_path));
            dumps_close(d);
            return false;
        }
        return true;
    }
    char *keys = keys_read(keys_path);
    if (!keys) {
        snprintf(err, errn, "prod.keys is missing: the dumps are encrypted. Put your console's keys file at "
                 "SD:/switch/prod.keys.");
        return false;
    }
    const char *paths[2] = {base_path, update_path && update_path[0] && strcmp(update_path, base_path) ? update_path : NULL};
    char e2[300];
    bool ok = true;
    for (int i = 0; ok && i < 2; i++) {
        if (!paths[i]) continue;
        d->f[i] = vfs_open(VFS_SD, paths[i], false);
        if (!d->f[i]) {
            snprintf(err, errn, "%s cannot be opened (%s).", base_name(paths[i]), vfs_last_error());
            ok = false;
            break;
        }
        Pkg *p = pkg_open(vfs_cb, d->f[i], (uint64_t)vfs_size(d->f[i]), keys, e2, sizeof(e2));
        if (!p) {
            snprintf(err, errn, "%s: %s", base_name(paths[i]), e2);
            ok = false;
            break;
        }
        if (i == 0) d->base = p;
        else d->update = p;
    }
    memset(keys, 0, strlen(keys));
    free(keys);
    if (!ok) {
        dumps_close(d);
        return false;
    }
    if (!d->update && pkg_meta(d->base, META_PATCH, 0) && update_path && update_path[0]) d->update = d->base;
    if (!d->update && pkg_meta(d->base, META_PATCH, 0) && pkg_meta(d->base, META_APPLICATION, 0)) d->update = d->base;
    char what[300];
    const PkgMeta *app = pkg_meta(d->base, META_APPLICATION, 0);
    if (!app) {
        pkg_describe(d->base, what, sizeof(what));
        snprintf(err, errn, "%s does not contain a base game (it holds: %s).%s", base_name(base_path), what,
                 pkg_meta(d->base, META_PATCH, 0) ? " It is an update: an update alone cannot be converted, it only holds "
                 "the differences. Put the base game's dump on the SD card too."
                 : pkg_meta(d->base, META_AOC, 0) ? " It is add-on content (DLC): add it to its game instead." : "");
        dumps_close(d);
        return false;
    }
    if (d->update) {
        bool belongs = false;
        for (int k = 0; pkg_meta(d->update, META_PATCH, k); k++) belongs |= pkg_meta(d->update, META_PATCH, k)->other_id == app->title_id;
        if (!belongs) {
            pkg_describe(d->update, what, sizeof(what));
            snprintf(err, errn, "The update does not belong to the base game: %s holds %s, but the game is %016llx.",
                     base_name(update_path && update_path[0] ? update_path : base_path), what,
                     (unsigned long long)app->title_id);
            dumps_close(d);
            return false;
        }
    }
    return true;
}

static const PkgMeta *patch_of(const Dumps *d) {
    const PkgMeta *app = pkg_meta(d->base, META_APPLICATION, 0);
    for (int k = 0; d->update && app && pkg_meta(d->update, META_PATCH, k); k++)
        if (pkg_meta(d->update, META_PATCH, k)->other_id == app->title_id) return pkg_meta(d->update, META_PATCH, k);
    return NULL;
}

static void name_fallback(char *name, size_t n, uint64_t program_id, const char *path) {
    if (lib_name_ok(name)) return;
    nsp_name_from_file(path, name, n);
    if (!name[0]) snprintf(name, n, "%s", lib_console_name(program_id));
    if (!name[0]) snprintf(name, n, "%016llx", (unsigned long long)program_id);
}

static int library_index(const Library *L, uint64_t program_id) {
    char id[24];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)program_id);
    for (int i = 0; i < L->count; i++)
        if (!L->games[i].builtin && !L->games[i].unknown && !strcasecmp(L->games[i].id, id)) return i;
    return -1;
}

bool convert_plan(const Library *L, const char *base_path, const char *update_path, const char *keys_path,
                  ConvertPlan *plan, char *err, size_t errn) {
    memset(plan, 0, sizeof(*plan));
    Dumps d;
    if (!dumps_open(base_path, update_path, keys_path, &d, err, errn)) return false;
    snprintf(plan->base_path, sizeof(plan->base_path), "%s", base_path);
    snprintf(plan->base_file, sizeof(plan->base_file), "%s", base_name(base_path));
    if (d.nup) {
        const NupTitle *b = nup_base(d.nup), *t = nup_newest(d.nup);
        uint64_t prog_id = t->title_id & ~0x800ull;
        plan->app_id = prog_id;
        plan->base_version = b->version;
        plan->has_update = t->update;
        plan->update_version = t->update ? t->version : 0;
        if (t->update) snprintf(plan->update_path, sizeof(plan->update_path), "%s", base_path);
        snprintf(plan->base_kind, sizeof(plan->base_kind), ".nup");
        if (t->update) snprintf(plan->update_kind, sizeof(plan->update_kind), ".nup");
        ConvertProgram *c = &plan->programs[plan->count++];
        c->program_id = prog_id;
        c->with_update = t->update;
        nup_name(d.nup, c->name, sizeof(c->name));
        name_fallback(c->name, sizeof(c->name), c->program_id, base_path);
        if (!nup_romfs_size(d.nup, t, &c->romfs_size, err, errn)) {
            dumps_close(&d);
            return false;
        }
        c->library = library_index(L, c->program_id);
        c->relation = c->library >= 0 ? lib_version_relation(&L->games[c->library], (int64_t)t->version) : VER_UNKNOWN;
        plan->sd_free = vfs_free_space(VFS_SD);
        plan->dst = g_dst;
        plan->dst_free = vfs_free_space(g_dst);
        dumps_close(&d);
        return true;
    }
    if (d.update) snprintf(plan->update_path, sizeof(plan->update_path), "%s", d.update == d.base ? base_path : update_path);
    const PkgMeta *app = pkg_meta(d.base, META_APPLICATION, 0), *patch = patch_of(&d);
    plan->app_id = app->title_id;
    plan->base_version = app->version;
    plan->has_update = patch != NULL;
    plan->update_version = patch ? patch->version : 0;
    snprintf(plan->base_kind, sizeof(plan->base_kind), "%s", pkg_kind_name(d.base->kind));
    if (d.update) snprintf(plan->update_kind, sizeof(plan->update_kind), "%s", pkg_kind_name(d.update->kind));
    PkgProgram progs[CONVERT_MAX_PROGRAMS];
    int n = pkg_programs(d.base, d.update, progs, CONVERT_MAX_PROGRAMS);
    if (!n) {
        snprintf(err, errn, "The base game's content list names no program; the dump is incomplete.");
        dumps_close(&d);
        return false;
    }
    for (int i = 0; i < n; i++) {
        ConvertProgram *c = &plan->programs[plan->count++];
        c->index = progs[i].index;
        c->program_id = progs[i].program_id;
        c->with_update = progs[i].patch_entry >= 0;
        PkgControl ctl;
        bool have = pkg_control(d.base, c->with_update ? d.update : NULL, c->index, &ctl);
        if (have) {
            if (!plan->display_version[0]) snprintf(plan->display_version, sizeof(plan->display_version), "%s", ctl.display_version);
            snprintf(c->name, sizeof(c->name), "%s", ctl.name);
            pkg_control_free(&ctl);
        }
        name_fallback(c->name, sizeof(c->name), c->program_id, c->index ? "" : base_path);
        for (size_t k = 0; k < sizeof(PROGRAM_NOTES) / sizeof(PROGRAM_NOTES[0]); k++)
            if (PROGRAM_NOTES[k].id == c->program_id) {
                snprintf(c->name, sizeof(c->name), "%s", PROGRAM_NOTES[k].name);
                snprintf(c->note, sizeof(c->note), "%s", PROGRAM_NOTES[k].note);
            }
        if (n > 1 && !c->note[0] && strlen(c->name) + 16 < sizeof(c->name))
            snprintf(c->name + strlen(c->name), sizeof(c->name) - strlen(c->name), " (program %d)", c->index);
        Nca base, upd;
        char e2[200];
        if (progs[i].base_entry >= 0 && nca_open(d.base, progs[i].base_entry, &base, e2, sizeof(e2))) {
            bool up = c->with_update && nca_open(d.update, progs[i].patch_entry, &upd, e2, sizeof(e2));
            stage_romfs_size(&base, up ? &upd : NULL, &c->romfs_size, e2, sizeof(e2));
            c->romfs_packed = stage_romfs_packed(&base, up ? &upd : NULL);
            if (up) nca_close(&upd);
            nca_close(&base);
        } else if (progs[i].base_entry < 0 && progs[i].patch_entry >= 0 &&
                   nca_open(d.update, progs[i].patch_entry, &upd, e2, sizeof(e2))) {
            stage_romfs_size(&upd, NULL, &c->romfs_size, e2, sizeof(e2));
            c->romfs_packed = stage_romfs_packed(&upd, NULL);
            nca_close(&upd);
        }
        c->library = library_index(L, c->program_id);
        int64_t code = c->with_update ? (int64_t)plan->update_version : (int64_t)plan->base_version;
        c->relation = c->library >= 0 ? lib_version_relation(&L->games[c->library], code) : VER_UNKNOWN;
    }
    plan->sd_free = vfs_free_space(VFS_SD);
    plan->dst = g_dst;
    plan->dst_free = vfs_free_space(g_dst);
    dumps_close(&d);
    return true;
}

bool convert_plan_stream(const Library *L, NupStream *stream, ConvertPlan *plan, char *err, size_t errn) {
    memset(plan, 0, sizeof(*plan));
    if (!stream) return false;
    Nup *n = nup_open(nup_stream_read, stream, stream->size, err, errn);
    if (!n) return false;
    const NupTitle *b = nup_base(n), *t = nup_newest(n);
    if (!b || !t) {
        snprintf(err, errn, "The NUP does not contain a game.");
        nup_close(n);
        return false;
    }
    uint64_t prog_id = t->title_id & ~0x800ull;
    plan->app_id = prog_id;
    plan->base_version = b->version;
    plan->has_update = t->update;
    plan->update_version = t->update ? t->version : 0;
    if (t->update) snprintf(plan->update_path, sizeof(plan->update_path), "%s", stream->name);
    snprintf(plan->base_path, sizeof(plan->base_path), "%s", stream->name);
    snprintf(plan->base_file, sizeof(plan->base_file), "%s", base_name(stream->name));
    snprintf(plan->base_kind, sizeof(plan->base_kind), ".nup");
    if (t->update) snprintf(plan->update_kind, sizeof(plan->update_kind), ".nup");
    ConvertProgram *c = &plan->programs[plan->count++];
    c->program_id = prog_id;
    c->with_update = t->update;
    nsp_name_from_file(stream->name, c->name, sizeof(c->name));
    name_fallback(c->name, sizeof(c->name), c->program_id, stream->name);
    if (!nup_romfs_size(n, t, &c->romfs_size, err, errn) || !nup_exefs_image_capacity(n, t, &c->code_image_size, err, errn)) {
        nup_close(n);
        return false;
    }
    for (int i = 0; i < nup_addon_count(n); i++) {
        uint64_t addon_size = 0;
        if (!nup_romfs_size(n, nup_addon(n, i), &addon_size, err, errn)) {
            nup_close(n);
            return false;
        }
        c->romfs_size = ((c->romfs_size + 15) & ~15ull) + addon_size;
    }
    c->library = library_index(L, c->program_id);
    c->relation = c->library >= 0 ? lib_version_relation(&L->games[c->library], (int64_t)t->version) : VER_UNKNOWN;
    plan->sd_free = vfs_free_space(VFS_SD);
    plan->dst = VFS_SD;
    plan->dst_free = plan->sd_free;
    nup_close(n);
    return true;
}

const char *convert_blocker(const Library *L, const ConvertPlan *plan, int program, bool allow_older) {
    static char why[400];
    const ConvertProgram *c = &plan->programs[program];
    if (L->journal_pending) return "An unfinished switch needs attention first (see the Log tab).";
    if (c->library >= 0) {
        const Game *g = &L->games[c->library];
        if (c->relation == VER_OLDER && !allow_older)
            return "The library holds a newer version of this game. Its save may not load in an older one.";
        if (!g->active && !g->builtin && g->host >= 0) {
            snprintf(why, sizeof(why), "This game is in %s now. Choose that host (-) first.", lib_game_host(L, g)->name);
            return why;
        }
    }
    uint64_t need = c->romfs_size * (c->romfs_packed ? 2 : 1) + STAGE_EXEFS_PAD + 64ull * 1024 * 1024;
    const char *where = plan->dst == VFS_USB ? "U 盘" : "SD 卡";
    if (plan->dst == VFS_USB) {
        /* An older copy on the drive is deleted before the new one is written,
         * so its bytes count as free. */
        char oldp[200];
        int64_t osz = 0;
        bool odir = false;
        snprintf(oldp, sizeof(oldp), "/games/%016llx/romfs.bin", (unsigned long long)c->program_id);
        if (vfs_stat(VFS_USB, oldp, &odir, &osz) == 0 && osz > 0) need = need > (uint64_t)osz ? need - (uint64_t)osz : 0;
    }
    if (plan->dst_free >= 0 && (uint64_t)plan->dst_free < need) {
        snprintf(why, sizeof(why), "Not enough room on the %s: the game needs %.2f GB while it is built, %.2f GB are "
                 "free.%s", where, (double)need / 1e9, (double)plan->dst_free / 1e9,
                 c->library >= 0 && plan->dst == VFS_SD
                     ? " The old version stays until the new one is checked, so both have to fit."
                     : plan->dst == VFS_USB ? " The free space has to hold the game while the package is still on the drive."
                                            : "");
        return why;
    }
    return NULL;
}

static ProgressFn g_cb;
static float g_from, g_to;
static bool scaled(float frac, const char *text) {
    if (!g_cb) return true;
    return g_cb(frac < 0 ? -1.0f : g_from + (g_to - g_from) * frac, text);
}
static void phase(ProgressFn cb, float from, float to) {
    g_cb = cb;
    g_from = from;
    g_to = to;
}

static bool exists(const char *path, int64_t *size) {
    bool dir = false;
    return vfs_stat(g_dst, path, &dir, size) == 0 && !dir;
}

static bool file_sha(const char *path, uint8_t out[32], int64_t *size) {
    VfsFile *f = vfs_open(g_dst, path, false);
    uint8_t *buf = malloc(1u << 20);
    int64_t n = f ? vfs_size(f) : -1;
    bool ok = f && buf && n >= 0;
    FastSha256 c;
    fsha256_init(&c);
    for (int64_t at = 0; ok && at < n;) {
        size_t k = n - at < (1 << 20) ? (size_t)(n - at) : (1u << 20), got = 0;
        ok = vfs_read(f, at, buf, k, &got) == 0 && got == k;
        if (ok) fsha256_update(&c, buf, k);
        at += (int64_t)k;
    }
    fsha256_final(&c, out);
    free(buf);
    if (f) vfs_close(f);
    if (size) *size = n;
    return ok;
}

static bool write_checked(const char *path, const uint8_t *data, size_t n, char *err, size_t errn) {
    vfs_delete(g_dst, path);
    VfsFile *f = NULL;
    if (vfs_create(g_dst, path, (int64_t)n) != 0 || !(f = vfs_open(g_dst, path, true)) || vfs_write(f, 0, data, n) != 0 ||
        vfs_flush(f) != 0) {
        snprintf(err, errn, "Writing %s failed (%s).", path, vfs_last_error());
        if (f) vfs_close(f);
        vfs_delete(g_dst, path);
        return false;
    }
    vfs_close(f);
    uint8_t want[32], got_digest[32];
    int64_t got_size = -1;
    fsha256(data, n, want);
    bool ok = file_sha(path, got_digest, &got_size) && got_size == (int64_t)n;
    if (!ok || memcmp(want, got_digest, 32)) {
        snprintf(err, errn, "%s did not read back as it was written; the %s may be failing.", path, convert_dst_where());
        vfs_delete(g_dst, path);
        return false;
    }
    return true;
}

static void hexs(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static void append(char *dst, size_t n, const char *sep, const char *text) {
    size_t at = strlen(dst);
    if (at + 2 >= n) return;
    snprintf(dst + at, n - at, "%s%s", at ? sep : "", text);
}

static const char *OLD_RECORDS[] = {"compat.ini", "compat.json", "exefs-nocompat.nsp", "exefs-plain.nsp", "exefs-nodlc.nsp",
                                    "exefs-nocompat-nodlc.nsp", "compat-nodlc.ini", "compat-nodlc.json"};

static bool replace_file(const char *part, const char *target, char *err, size_t errn) {
    char old[300];
    snprintf(old, sizeof(old), "%s.old", target);
    vfs_delete(g_dst, old);
    bool had = exists(target, NULL);
    if (had && vfs_rename(g_dst, target, old) != 0) {
        snprintf(err, errn, "%s could not be moved aside (%s).", target, vfs_last_error());
        return false;
    }
    if (vfs_rename(g_dst, part, target) != 0) {
        snprintf(err, errn, "%s could not be put in place (%s).", target, vfs_last_error());
        if (had) vfs_rename(g_dst, old, target);
        return false;
    }
    if (had) vfs_delete(g_dst, old);
    return true;
}

typedef struct {
    char key[32];
    char value[320];
} IniField;

static void ini_add(IniField *f, int *n, const char *key, const char *value) {
    if (!value || !value[0]) return;
    snprintf(f[*n].key, sizeof(f[*n].key), "%s", key);
    snprintf(f[*n].value, sizeof(f[*n].value), "%s", value);
    for (char *p = f[*n].value; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';
    (*n)++;
}

static bool ini_write(const char *path, const IniField *f, int nf) {
    size_t cap = 8192, at = 0;
    char *text = malloc(cap);
    if (!text) return false;
    text[0] = 0;
    for (int i = 0; i < nf && at < cap; i++) at += (size_t)snprintf(text + at, cap - at, "%s=%s\n", f[i].key, f[i].value);
    bool ok = write_text(g_dst, path, text);
    free(text);
    return ok;
}

static bool nup_read_control(Nup *n, PkgControl *out) {
    memset(out, 0, sizeof(*out));
    uint8_t *nacp = malloc(NACP_SIZE);
    bool ok = false;
    if (nacp && nup_nacp(n, nacp)) ok = pkg_control_from_nacp(nacp, NACP_SIZE, out);
    free(nacp);
    if (!out->display_version[0]) nup_display_version(n, out->display_version, sizeof(out->display_version));
    if (!out->publisher[0]) nup_publisher(n, out->publisher, sizeof(out->publisher));
    if (!out->name[0]) nup_name(n, out->name, sizeof(out->name));
    bool got_icon = nup_icon(n, &out->icon, &out->icon_size);
    return ok || got_icon || out->display_version[0] || out->publisher[0];
}

static bool nup_has_addon_id(const Nup *n, uint64_t want, uint64_t program_id) {
    if (!n) return false;
    int count = nup_addon_count(n);
    for (int i = 0; i < count; i++) {
        const NupTitle *t = nup_addon(n, i);
        if (t && dlc_same_id(t->title_id, want, program_id)) return true;
    }
    return false;
}

typedef struct {
    int count;
    const NupTitle **title;
    int *index;
    uint64_t *offset;
    uint64_t *size;
    uint8_t (*sha)[32];
    uint64_t base_size;
    uint64_t payload_end;
} StreamDlc;

static void stream_dlc_free(StreamDlc *sd) {
    if (!sd) return;
    free(sd->title);
    free(sd->index);
    free(sd->offset);
    free(sd->size);
    free(sd->sha);
    memset(sd, 0, sizeof(*sd));
}

static uint64_t align16u(uint64_t v) { return (v + 15) & ~15ull; }

static bool stream_dlc_prepare(Nup *nup, const NupTitle *base, uint64_t program_id, StreamDlc *out,
                               char *err, size_t errn) {
    memset(out, 0, sizeof(*out));
    int count = nup_addon_count(nup);
    if (count <= 0) return true;
    out->title = calloc((size_t)count, sizeof(*out->title));
    out->index = calloc((size_t)count, sizeof(*out->index));
    out->offset = calloc((size_t)count, sizeof(*out->offset));
    out->size = calloc((size_t)count, sizeof(*out->size));
    out->sha = calloc((size_t)count, sizeof(*out->sha));
    if (!out->title || !out->index || !out->offset || !out->size || !out->sha) {
        stream_dlc_free(out);
        snprintf(err, errn, "Not enough memory for the bundled add-on plan.");
        return false;
    }
    if (!nup_romfs_size(nup, base, &out->base_size, err, errn)) {
        stream_dlc_free(out);
        return false;
    }
    out->count = count;
    for (int i = 0; i < count; i++) {
        const NupTitle *t = nup_addon(nup, i);
        uint64_t low = t ? t->title_id & 0xFFFull : 0;
        if (!t || !low || low == 0x800 || t->title_id < 0x1000) {
            snprintf(err, errn, "The .nup's ID %016llx isn't an add-on's.", (unsigned long long)(t ? t->title_id : 0));
            stream_dlc_free(out);
            return false;
        }
        uint64_t application = (t->title_id & ~0xFFFull) - 0x1000;
        int index = (int)((int64_t)t->title_id - (int64_t)(application + 0x1000));
        if (!dlc_for_game(application, program_id)) {
            snprintf(err, errn, "The bundled add-on %016llx is for the game %016llx, not for this one (%016llx).",
                     (unsigned long long)t->title_id, (unsigned long long)application, (unsigned long long)program_id);
            stream_dlc_free(out);
            return false;
        }
        if (index < 0 || index > AOC_MAX_INDEX) {
            snprintf(err, errn, "The bundled add-on's ID %016llx is not one of this game's add-on content IDs.",
                     (unsigned long long)t->title_id);
            stream_dlc_free(out);
            return false;
        }
        for (int j = 0; j < i; j++)
            if (dlc_same_id(out->title[j]->title_id, t->title_id, program_id)) {
                snprintf(err, errn, "The bundled add-on %016llx is in the .nup twice.", (unsigned long long)t->title_id);
                stream_dlc_free(out);
                return false;
            }
        out->title[i] = t;
        out->index[i] = index;
        if (!nup_romfs_size(nup, t, &out->size[i], err, errn)) {
            stream_dlc_free(out);
            return false;
        }
    }
    for (int i = 1; i < count; i++)
        for (int j = i; j > 0 && out->index[j] < out->index[j - 1]; j--) {
            int ti = out->index[j]; out->index[j] = out->index[j - 1]; out->index[j - 1] = ti;
            const NupTitle *tt = out->title[j]; out->title[j] = out->title[j - 1]; out->title[j - 1] = tt;
            uint64_t ts = out->size[j]; out->size[j] = out->size[j - 1]; out->size[j - 1] = ts;
        }
    uint64_t cursor = align16u(out->base_size);
    for (int i = 0; i < count; i++) {
        cursor = align16u(cursor);
        out->offset[i] = cursor;
        cursor += out->size[i];
    }
    out->payload_end = cursor;
    app_log("convert: bundled .nup add-on stream plan: base=%llu bytes, %d add-on(s), payload end=%llu",
            (unsigned long long)out->base_size, count, (unsigned long long)out->payload_end);
    return true;
}

static int wb_write_sink(void *user, uint64_t off, const void *buf, size_t n) {
    return wb_write((Wb *)user, off, buf, n) ? 0 : -1;
}

typedef struct {
    ProgressFn cb;
} StreamCopyProgress;

static bool stream_copy_progress(void *user, uint64_t done, uint64_t total) {
    StreamCopyProgress *cp = user;
    if (!cp->cb) return true;
    char text[160];
    snprintf(text, sizeof(text), "Copying the game and bundled add-on data (%.2f of %.2f GB)",
             (double)done / 1e9, (double)total / 1e9);
    return cp->cb(total ? (float)((double)done / (double)total) : -1.0f, text);
}

typedef struct {
    ProgressFn cb;
} DirectCopyProgress;

static bool direct_copy_progress(void *user, uint64_t done, uint64_t total) {
    DirectCopyProgress *cp = user;
    if (!cp->cb) return true;
    char text[160];
    snprintf(text, sizeof(text), "Copying game data straight into HOME (%.2f of %.2f GB)",
             (double)done / 1e9, (double)total / 1e9);
    return cp->cb(total ? (float)((double)done / (double)total) : -1.0f, text);
}

static bool stream_combined_romfs(Nup *nup, const NupTitle *base, StreamDlc *sd, const char *path, ProgressFn cb,
                                  RomfsResult *out, char *err, size_t errn) {
    memset(out, 0, sizeof(*out));
    if (!sd->count) {
        snprintf(err, errn, "Internal error: no bundled add-ons were planned.");
        return false;
    }
    VfsFile *f = NULL;
    Wb *wb = NULL;
    NupRomfsOutput *outs = NULL;
    bool ok = false, created = false;
    uint8_t base_sha[32] = {0};
    uint64_t t0 = plat_ms();
    vfs_delete(VFS_SD, path);
    if (vfs_create(VFS_SD, path, (int64_t)sd->payload_end) != 0) {
        snprintf(err, errn, "SeedSwap could not create a %.2f GB file on the SD card (%s).",
                 (double)sd->payload_end / 1e9, vfs_last_error());
        goto done;
    }
    created = true;
    f = vfs_open(VFS_SD, path, true);
    if (!f) {
        snprintf(err, errn, "SeedSwap could not open %s for writing (%s).", path, vfs_last_error());
        goto done;
    }
    wb = wb_start(wb_vfs_write, f, vfs_last_error, 1u << 20);
    if (!wb) {
        snprintf(err, errn, "Not enough memory.");
        goto done;
    }
    wb_sample(wb, WB_SPOT_EVERY, WB_SPOT_LEN);
    out->threaded = wb_threaded(wb);
    outs = calloc((size_t)sd->count + 1, sizeof(*outs));
    if (!outs) {
        snprintf(err, errn, "Not enough memory for the combined RomFS output plan.");
        goto done;
    }
    outs[0] = (NupRomfsOutput){base, wb_write_sink, wb, 0, base_sha};
    for (int i = 0; i < sd->count; i++)
        outs[i + 1] = (NupRomfsOutput){sd->title[i], wb_write_sink, wb, sd->offset[i], sd->sha[i]};
    StreamCopyProgress cp = {cb};
    bool wrote = nup_romfs_write_multi(nup, outs, (size_t)sd->count + 1, stream_copy_progress, &cp, err, errn);
    bool finished = wb_finish(wb);
    if (wrote && !finished) {
        snprintf(err, errn, "Writing to the SD card failed (%s).", wb_error(wb));
        wrote = false;
    }
    if (!wrote) {
        if (wb_failed(wb)) snprintf(err, errn, "Writing to the SD card failed (%s).", wb_error(wb));
        goto done;
    }
    if (vfs_flush(f) != 0) {
        snprintf(err, errn, "Writing to the SD card failed (%s).", vfs_last_error());
        goto done;
    }
    vfs_close(f);
    f = vfs_open(VFS_SD, path, false);
    if (!f || vfs_size(f) != (int64_t)sd->payload_end) {
        snprintf(err, errn, "The game data file on the SD card does not have the size it was written with.");
        goto done;
    }
    uint64_t bad = 0;
    int check = wb_check(wb, wb_vfs_read, f, &bad);
    if (check < 0) {
        snprintf(err, errn, "Reading the game data back from the SD card failed (%s).", vfs_last_error());
        goto done;
    }
    if (check > 0) {
        snprintf(err, errn, "The game data read back from the SD card differs from what was written (near %.2f GB): the "
                 "SD card may be damaged.", (double)bad / 1e9);
        goto done;
    }
    out->size = sd->base_size;
    memcpy(out->sha256, base_sha, 32);
    out->sha_known = true;
    out->ms = plat_ms() - t0;
    out->wait_ms = wb_wait_ms(wb);
    out->card_checked = (uint64_t)wb_samples(wb) * WB_SPOT_LEN;
    out->patched = base->update;
    ok = true;
done:
    if (!ok && created) vfs_delete(VFS_SD, path);
    if (f) vfs_close(f);
    wb_free(wb);
    free(outs);
    return ok;
}

static bool fill_zero_stream(VfsFile *f, uint64_t from, uint64_t to) {
    static const uint8_t zero[4096];
    while (from < to) {
        size_t n = to - from < sizeof(zero) ? (size_t)(to - from) : sizeof(zero);
        if (vfs_write(f, (int64_t)from, zero, n) != 0) return false;
        from += n;
    }
    return true;
}

static bool sha_region_file(VfsFile *f, uint64_t off, uint64_t size, uint8_t out[32]) {
    uint8_t *buf = malloc(1u << 20);
    if (!buf) return false;
    FastSha256 ctx;
    fsha256_init(&ctx);
    bool ok = true;
    for (uint64_t at = 0; ok && at < size;) {
        size_t want = size - at < (1u << 20) ? (size_t)(size - at) : (1u << 20), got = 0;
        ok = vfs_read(f, (int64_t)(off + at), buf, want, &got) == 0 && got == want;
        if (ok) fsha256_update(&ctx, buf, want);
        at += want;
    }
    fsha256_final(&ctx, out);
    free(buf);
    return ok;
}

static const uint8_t *stream_dlc_sha(const StreamDlc *sd, const char *name) {
    if (!sd) return NULL;
    for (int i = 0; i < sd->count; i++) {
        char want[16];
        aoc_image_name(sd->index[i], want);
        if (!strcmp(want, name)) return sd->sha[i];
    }
    return NULL;
}

typedef struct {
    Nup *nup;
    const NupTitle *base;
    const StreamDlc *stream;
} CombinedDlcWrite;

static bool combined_dlc_write(const RomfsPlan *plan, const RomfsNewFile *files, int count, VfsFile *romfs, void *user,
                               char *err, size_t errn) {
    CombinedDlcWrite *ctx = user;
    uint8_t want[32], got[32], head[0x50];
    uint64_t cursor = plan->append_at;
    for (int i = 0; i < count; i++) {
        if (files[i].data || files[i].at) continue;
        if (!fill_zero_stream(romfs, cursor, plan->file_offset[i])) {
            snprintf(err, errn, "The add-on alignment gap could not be written (%s).", vfs_last_error());
            return false;
        }
        uint64_t end = plan->file_offset[i] + files[i].size;
        if (end > cursor) cursor = end;
    }
    if (!fill_zero_stream(romfs, cursor, plan->tail_at) ||
        vfs_write(romfs, (int64_t)plan->tail_at, plan->tail, plan->tail_size) != 0 || vfs_flush(romfs) != 0) {
        snprintf(err, errn, "The new RomFS tables could not be written (%s).", vfs_last_error());
        return false;
    }
    fsha256(plan->tail, plan->tail_size, want);
    if (vfs_size(romfs) != (int64_t)plan->new_size ||
        !sha_region_file(romfs, plan->tail_at, plan->tail_size, got) || memcmp(want, got, 32)) {
        snprintf(err, errn, "The new RomFS tables did not read back as written; the game is unchanged.");
        return false;
    }
    if (vfs_write(romfs, 8, plan->new_header + 8, 0x48) != 0 || vfs_flush(romfs) != 0) {
        snprintf(err, errn, "The RomFS header could not be rewritten (%s).", vfs_last_error());
        goto fail;
    }
    size_t got_head = 0;
    if (vfs_read(romfs, 0, head, sizeof(head), &got_head) != 0 || got_head != sizeof(head) ||
        memcmp(head, plan->new_header, sizeof(head))) {
        snprintf(err, errn, "The rewritten RomFS header did not read back.");
        goto fail;
    }
    for (int i = 0; i < count; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/" AOC_DIRECTORY "/%s", files[i].name);
        uint64_t at = 0, len = 0;
        if (!romfs_find(vfs_cb, romfs, plan->new_header, path, &at, &len) || len != files[i].size ||
            at != plan->file_offset[i]) {
            snprintf(err, errn, "The new RomFS tables do not point at %s as intended.", files[i].name);
            goto fail;
        }
        if (files[i].data) {
            uint8_t *back = malloc(len ? (size_t)len : 1);
            size_t got_back = 0;
            bool same = back && vfs_read(romfs, (int64_t)at, back, (size_t)len, &got_back) == 0 &&
                        got_back == len && !memcmp(back, files[i].data, (size_t)len);
            free(back);
            if (!same) {
                snprintf(err, errn, "%s did not read back as intended.", files[i].name);
                goto fail;
            }
        } else if (!files[i].at) {
            const uint8_t *sha = stream_dlc_sha(ctx->stream, files[i].name);
            if (!sha) {
                snprintf(err, errn, "No checksum was recorded for the streamed add-on %s.", files[i].name);
                goto fail;
            }
            app_log("DLC: checking streamed add-on %s (%llu bytes)", files[i].name, (unsigned long long)len);
            if (!sha_region_file(romfs, at, len, got) || memcmp(got, sha, 32)) {
                snprintf(err, errn, "The streamed add-on %s does not read back as written; the SD card may be damaged.",
                         files[i].name);
                goto fail;
            }
        }
    }
    long before = romfs_count_files(vfs_cb, romfs, plan->old_header);
    long after = romfs_count_files(vfs_cb, romfs, plan->new_header);
    if (before < 0 || after != before + count) {
        snprintf(err, errn, "romfs.bin does not read back as intended after the header was rewritten.");
        goto fail;
    }
    app_log("DLC: combined NUP data finalized in romfs.bin without a second input pass");
    return true;
fail:
    vfs_write(romfs, 8, plan->old_header + 8, 0x48);
    vfs_flush(romfs);
    return false;
}

static void dlc_again(const char *old_ids, const Nup *bundled_nup, const char *keys_path, const char *folder,
                      const char *gdir, uint64_t program_id, int64_t version_code, ConvertResult *res) {
    if (!old_ids[0]) return;
    NspInfo *list = NULL;
    int cap = 0, n = nsp_scan(&list, &cap);
    char *ids = strdup(old_ids), added[sizeof(res->dlc)] = "", failed[sizeof(res->dlc)] = "";
    int nadded = 0;
    const char **siblings = malloc(((size_t)n + 1) * sizeof(*siblings)), **paths = malloc(((size_t)n + 1) * sizeof(*paths));
    int nsib = 0;
    for (int i = 0; siblings && i < n; i++)
        if (list[i].kind == NSP_DLC && dlc_for_game(nsp_base_id(list[i].title_id), program_id))
            siblings[nsib++] = list[i].path;
    int npaths = 0;
    for (char *tok = ids ? strtok(ids, ",") : NULL; tok; tok = strtok(NULL, ",")) {
        uint64_t want = strtoull(tok, NULL, 16);
        if (nup_has_addon_id(bundled_nup, want, program_id)) continue;
        int found = -1;
        for (int i = 0; i < n; i++)
            if (list[i].kind == NSP_DLC && dlc_same_id(list[i].title_id, want, program_id)) found = i;
        if (found >= 0 && paths && siblings) {
            paths[npaths++] = list[found].path;
            continue;
        }
        char line[200];
        snprintf(line, sizeof(line), "%s not added: its dump isn't on the SD card",
                 dlc_known_name(want)[0] ? dlc_known_name(want) : tok);
        append(failed, sizeof(failed), "; ", line);
    }
    if (npaths) {
        DlcResult dr;
        char e2[900], line[300];
        bool ok = npaths == 1 ? dlc_add(paths[0], keys_path, folder, gdir, program_id, version_code, siblings, nsib, NULL,
                                        &dr, e2, sizeof(e2))
                              : dlc_add_many(paths, npaths, keys_path, folder, gdir, program_id, version_code, siblings,
                                             nsib, NULL, &dr, e2, sizeof(e2));
        if (ok) {
            nadded = dr.added;
            snprintf(line, sizeof(line), "%s added again%s", dr.name,
                     !dr.warning[0] ? "" : nadded > 1 ? " (not all signed by Nintendo)" : " (not signed by Nintendo)");
            append(added, sizeof(added), "; ", line);
            if (dr.skipped[0]) {
                snprintf(line, sizeof(line), "left out: %s", dr.skipped);
                append(failed, sizeof(failed), "; ", line);
            }
        } else {
            snprintf(line, sizeof(line), "DLC not added: %s", e2);
            append(failed, sizeof(failed), "; ", line);
        }
    }
    if (added[0]) append(res->dlc, sizeof(res->dlc), "; ", added);
    if (failed[0]) append(res->dlc, sizeof(res->dlc), "; ", failed);
    free(ids);
    free(siblings);
    free(paths);
    free(list);
}

static bool convert_run_impl(Library *L, const ConvertPlan *plan, int program, bool allow_older, const char *keys_path,
                             NupStream *stream, NupWriteFn tee_write, void *tee_user, bool direct_home, bool skip_romfs,
                             ProgressFn cb, ConvertResult *res, char *err, size_t errn) {
    memset(res, 0, sizeof(*res));
    uint64_t started = plat_ms();
    const VfsRoot saved_dst = g_dst;
    if (stream || skip_romfs) g_dst = VFS_SD;
    const ConvertProgram *c = &plan->programs[program];
    if (skip_romfs) {
        if (L->journal_pending) {
            snprintf(err, errn, "An unfinished switch needs attention first (see the Log tab).");
            g_dst = saved_dst;
            return false;
        }
        int64_t sd_free = vfs_free_space(VFS_SD);
        if (sd_free >= 0 && (uint64_t)sd_free < STAGE_EXEFS_PAD + 64ull * 1024 * 1024) {
            snprintf(err, errn, "Not enough room on the SD card for temporary code files.");
            g_dst = saved_dst;
            return false;
        }
    } else {
        const char *why = convert_blocker(L, plan, program, allow_older);
        if (why) {
            snprintf(err, errn, "%s", why);
            g_dst = saved_dst;
            return false;
        }
    }
    Dumps d;
    if (stream) {
        memset(&d, 0, sizeof(d));
        d.stream = stream;
        d.nup = nup_open(nup_stream_read, stream, stream->size, err, errn);
        if (!d.nup) {
            g_dst = saved_dst;
            return false;
        }
    } else if (!dumps_open(plan->base_path, plan->update_path, keys_path, &d, err, errn)) {
        g_dst = saved_dst;
        return false;
    }
    PkgProgram progs[CONVERT_MAX_PROGRAMS];
    int np = d.nup ? 0 : pkg_programs(d.base, d.update, progs, CONVERT_MAX_PROGRAMS), pi = d.nup ? 0 : -1;
    for (int i = 0; i < np; i++)
        if (progs[i].index == c->index) pi = i;
    const NupTitle *nt = d.nup ? nup_newest(d.nup) : NULL;
    bool direct_romfs = skip_romfs || (direct_home && stream && tee_write && d.nup && nup_addon_count(d.nup) == 0);
    char id[24], gdir[160], folder[160], path[300], part_romfs[300], part_exefs[300];
    snprintf(id, sizeof(id), "%016llx", (unsigned long long)c->program_id);
    const bool to_usb = g_dst == VFS_USB;
    if (to_usb) snprintf(gdir, sizeof(gdir), "/games/%s", id);
    else snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, id);
    int lib = library_index(L, c->program_id);
    /* A copy already on the drive lives below /games and is known only by its
     * own game.ini, so the card library says nothing about it. */
    Game *old = !to_usb && lib >= 0 ? &L->games[lib] : NULL;
    snprintf(folder, sizeof(folder), "%s", old && old->active ? lib_host(L)->dir : gdir);
    snprintf(part_romfs, sizeof(part_romfs), "%s/romfs.bin.part", gdir);
    snprintf(part_exefs, sizeof(part_exefs), "%s/exefs.nsp.part", gdir);
    bool new_dir = false, ok = false;
    Nca base = {0}, patch = {0};
    bool have_patch = nt && nt->update, patch_open = false;
    StageExefs x = {0};
    FixModule mods[STAGE_MAX_FILES];
    NsoImage nsos[STAGE_MAX_FILES], main_look = {0};
    int nmods = 0;
    uint8_t *host = NULL, *npdm = NULL, *image = NULL, *main_copy = NULL;
    size_t host_n = 0, unpadded = 0;
    PkgControl ctl = {0};
    bool have_ctl = false;
    uint8_t *nacp_save = NULL;
    char *old_ini = NULL, *old_dlc = NULL;
    FixRecord fixes[12];
    int nfix = 0;
    RomfsResult rr = {0};
    bool romfs_done = false;
    StreamDlc stream_dlc = {0};
    if (pi < 0) {
        snprintf(err, errn, "The program is no longer in the dump.");
        goto done;
    }
    bool have_base = !d.nup && progs[pi].base_entry >= 0;
    if (have_base && !nca_open(d.base, progs[pi].base_entry, &base, err, errn)) goto done;
    if (!d.nup && progs[pi].patch_entry >= 0) {
        if (!nca_open(d.update, progs[pi].patch_entry, &patch, err, errn)) goto done;
        have_patch = patch_open = true;
    }
    if (!d.nup && !have_base && !patch_open) {
        snprintf(err, errn, "The program is no longer in the dump.");
        goto done;
    }
    if (d.nup && stream) {
        if (!mkdirs(VFS_SD, gdir)) {
            snprintf(err, errn, "%s could not be created (%s).", gdir, vfs_last_error());
            goto done;
        }
        phase(cb, 0.02f, 0.80f);
        if (nup_addon_count(d.nup) > 0) {
            if (!stream_dlc_prepare(d.nup, nt, c->program_id, &stream_dlc, err, errn)) goto done;
            if (!stream_combined_romfs(d.nup, nt, &stream_dlc, part_romfs, scaled, &rr, err, errn)) goto done;
            app_log("convert %s: streamed romfs.bin base %llu bytes plus %d bundled add-on(s) in one input pass", id,
                    (unsigned long long)rr.size, stream_dlc.count);
        } else if (direct_romfs) {
            uint64_t t0 = plat_ms();
            DirectCopyProgress cp = {scaled};
            bool wrote = nup_romfs_write(d.nup, nt, tee_write, tee_user, 0, rr.sha256, direct_copy_progress, &cp,
                                         err, errn);
            if (!wrote) goto done;
            rr.size = c->romfs_size;
            rr.patched = nt->update;
            rr.sha_known = true;
            rr.ms = plat_ms() - t0;
            rr.from_patch = nt->update ? rr.size : 0;
            rr.from_base = nt->update ? 0 : rr.size;
            app_log("convert %s: streamed the %llu-byte RomFS image straight into HOME; no library copy written", id,
                    (unsigned long long)rr.size);
        } else {
            bool wrote = tee_write ? nup_romfs_extra(VFS_SD, d.nup, nt, part_romfs, tee_write, tee_user, scaled, &rr, err, errn)
                                   : nup_romfs(VFS_SD, d.nup, nt, part_romfs, scaled, &rr, err, errn);
            if (!wrote) goto done;
            app_log("convert %s: streamed romfs.bin %llu bytes from the NUP without staging the source archive%s", id,
                    (unsigned long long)rr.size, tee_write ? "; HOME data was written in parallel" : "");
        }
        romfs_done = true;
    }
    if (cb && !cb(romfs_done ? 0.82f : 0.0f, "Reading the game's code")) {
        snprintf(err, errn, "已停止。");
        goto done;
    }

    if (d.nup ? !nup_exefs(d.nup, nt, nt->title_id & ~0x800ull, &x, err, errn)
              : !stage_exefs(have_patch ? &patch : &base, c->program_id, &x, err, errn))
        goto done;
    stage_exefs_strip_injected(&x);
    char main_why[160] = "";
    size_t main_bytes = 0;
    for (int i = 0; i < x.count; i++) {
        char e2[160];
        if (nso_load(x.files[i].data, x.files[i].size, &nsos[nmods], e2, sizeof(e2)) != 0) {
            if (!strcmp(x.files[i].name, "main")) {
                snprintf(main_why, sizeof(main_why), "%s", e2);
                main_bytes = x.files[i].size;
                if (strstr(e2, "too large") && x.files[i].size >= 0x100 && (main_copy = malloc(x.files[i].size))) {
                    memcpy(main_copy, x.files[i].data, x.files[i].size);
                    memset(main_copy + 0x3c, 0, 4);
                    if (nso_load(main_copy, x.files[i].size, &main_look, e2, sizeof(e2)) == 0)
                        app_log("convert %s: main's memory is over 2 GiB; it is kept as dumped, with no fixes", id);
                }
            }
            continue;
        }
        snprintf(mods[nmods].name, sizeof(mods[nmods].name), "%s", x.files[i].name);
        mods[nmods].nso = &nsos[nmods];
        nmods++;
    }
    const NsoImage *main_nso = main_look.image ? &main_look : NULL;
    for (int i = 0; i < nmods; i++)
        if (!strcmp(mods[i].name, "main")) main_nso = mods[i].nso;
    if (!main_nso) {
        snprintf(err, errn, "The game's main program can't be read: %s.", main_why[0] ? main_why : "not found");
        app_log("convert %s: main (%zu bytes): %s", id, main_bytes, main_why[0] ? main_why : "not found");
        goto done;
    }
    int bits = nso_is32(main_nso) ? 32 : 64;
    unsigned changed = 0;
    uint32_t text_before[STAGE_MAX_FILES];
    for (int i = 0; i < nmods; i++) text_before[i] = nsos[i].size[0];
    uint64_t owners[16], others[16];
    int nowners = npdm_save_owners(x.game_npdm, x.game_npdm_size, owners, 16), nothers = 0;
    for (int i = 0; i < nowners && i < 16; i++)
        if ((owners[i] & ~0xFFFull) != (c->program_id & ~0xFFFull)) others[nothers++] = owners[i];
    if (nothers) {
        char ids[16 * 18 + 1] = "";
        for (int i = 0; i < nothers; i++)
            snprintf(ids + strlen(ids), sizeof(ids) - strlen(ids), "%s%016llx", i ? "," : "", (unsigned long long)others[i]);
        app_log("convert %s: its NPDM lets it open other games' saves: %s", id, ids);
    }
    have_ctl = d.nup ? nup_read_control(d.nup, &ctl) : pkg_control(d.base, have_patch ? d.update : NULL, c->index, &ctl);
    /* The game's own control data, copied while the package is still being read:
     * a streamed .nup is gone by the end, and HOME needs this to make an entry. */
    if (d.nup && have_ctl && ctl.has_nacp) {
        nacp_save = malloc(NACP_SIZE);
        if (nacp_save && !nup_nacp(d.nup, nacp_save)) {
            free(nacp_save);
            nacp_save = NULL;
        }
    }
    if (d.nup && !nacp_save)
        app_log("convert %s: no control data to keep (have_ctl=%d has_nacp=%d)", id, (int)have_ctl,
                have_ctl ? (int)ctl.has_nacp : -1);
    bool auto_logo = true;
    if (have_ctl && ctl.has_nacp) {
        auto_logo = !ctl.logo_manual;
    } else {
        auto_logo = !fixes_imports(main_nso, "_ZN2nn2oe17FinishStartupLogoEv");
        for (int i = 0; auto_logo && i < nmods; i++)
            if (strcmp(mods[i].name, "sdk") != 0 && fixes_imports(mods[i].nso, "_ZN2nn2oe17FinishStartupLogoEv"))
                auto_logo = false;
    }
    CompatWords words;
    char words_why[200] = "";
    int words_state = cw_for_game(c->program_id, plan->app_id,
                                  have_patch ? (uint64_t)plan->update_version : (uint64_t)plan->base_version, &words,
                                  words_why, sizeof(words_why));
    if (words_state == CW_FOUND && nfix < 12) cw_apply(mods, nmods, &words, &fixes[nfix++], &changed);
    else if (words_state == CW_UNREADABLE) {
        char line[260];
        app_log("convert %s: Nintendo's settings not read: %s", id, words_why);
        snprintf(line, sizeof(line), "Nintendo's settings for this game couldn't be read (%s).", words_why);
        append(res->warnings, sizeof(res->warnings), " ", line);
    } else if (words_state == CW_NONE) app_log("convert %s: Nintendo's settings: %s", id, words_why);
    bool checks = nothers && fixes_checks_other_saves(main_nso);
    unsigned fx_changed = 0;
    bool merged_romfs = nt && nt->merged_romfs;
    if (merged_romfs) app_log("convert %s: merged Switch 2 Edition data, keeping native RomFS selection", id);
    nfix += fixes_apply(c->program_id, others, nothers, auto_logo, merged_romfs, mods, nmods, fixes + nfix,
                        12 - nfix, &fx_changed);
    changed |= fx_changed;
    if (nothers && !checks) {
        char line[200];
        snprintf(line, sizeof(line), "The game may read another game's save (a demo's). A host can't open it, so if "
                 "that save is on the console the game may close.");
        append(res->warnings, sizeof(res->warnings), " ", line);
    }
    uint32_t languages = have_ctl ? ctl.languages : 0;
    FixRecord lang_fix;
    if (fixes_language(mods, nmods, languages, &lang_fix, &changed))
        app_log("convert %s: the game follows the console's language (%s)", id, lang_fix.note);
    else
        app_log("convert %s: language left to the host: %s", id, lang_fix.reason);
    FixRecord abort_fix;
    if (fixes_abort_log(mods, nmods, &abort_fix, &changed))
        app_log("convert %s: aborts noted in the save (%s)", id, abort_fix.note);
    else
        app_log("convert %s: aborts not noted: %s", id, abort_fix.reason);
    unsigned own = 0;
    for (int i = 0; i < nfix; i++) {
        if (fixes[i].status != FIX_APPLIED) continue;
        if (!strcmp(fixes[i].id, "md2-cache-storage")) own |= FIX_HOST_CACHE1 | FIX_HOST_CACHE2;
        if (!strcmp(fixes[i].id, "auto-startup-logo")) own |= FIX_HOST_LOGO;
    }
    FixRecord host_fix[3];
    int nhost = fixes_host_sdk(c->program_id, mods, nmods, own, host_fix, 3, &changed);
    for (int i = 0; i < nhost; i++)
        if (host_fix[i].status == FIX_APPLIED)
            app_log("convert %s: %s (%d changes%s%s)", id, host_fix[i].title, host_fix[i].count,
                    host_fix[i].note[0] ? ", " : "", host_fix[i].note);
        else
            app_log("convert %s: not done: %s: %s", id, host_fix[i].title, host_fix[i].reason);
    for (int i = 0; i < nmods; i++) {
        if (!(changed >> i & 1)) continue;
        unsigned segments = nsos[i].size[0] != text_before[i] ? 1u : 0u;
        for (int k = 0; k < nfix; k++)
            for (int j = 0; fixes[k].status == FIX_APPLIED && j < fixes[k].count; j++) {
                const FixChange *fc = &fixes[k].changes[j];
                if (strcmp(fc->module, mods[i].name)) continue;
                segments |= fc->addr < nsos[i].mem[1] ? 1u : fc->addr < nsos[i].mem[2] ? 2u : 4u;
            }
        uint8_t *built = NULL;
        size_t built_n = 0;
        if (nso_build(&nsos[i], segments, &built, &built_n) != 0) {
            snprintf(err, errn, "The fixed %s could not be packed again.", mods[i].name);
            goto done;
        }
        if (nsos[i].size[0] != text_before[i]) {
            for (int b = 0; b < 4; b++) built[0x18 + b] = (uint8_t)(nsos[i].size[0] >> (8 * b));
        }
        StageFile *sf = stage_file(&x, mods[i].name);
        free(sf->data);
        sf->data = built;
        sf->size = built_n;
    }
    bool device_fix = false;
    for (int i = 0; i < nfix; i++) {
        char line[200];
        if (fixes[i].status == FIX_APPLIED) {
            res->fixes_applied++;
            device_fix |= !strcmp(fixes[i].id, "mk8dx-device-save") || !strcmp(fixes[i].id, "device-save");
            snprintf(line, sizeof(line), "%s (%d changes%s)", fixes[i].title, fixes[i].count,
                     fixes[i].build_note[0] || fixes[i].any_game ? "" : "; this build is new to the fix");
            app_log("convert %s: fix %s applied, %d changes, build %s%s", id, fixes[i].id, fixes[i].count, fixes[i].build,
                    fixes[i].cave_size ? ", code added" : "");
            for (int k = 0; k < fixes[i].count; k++)
                app_log("  %s+%#x: %08x -> %08x %s", fixes[i].changes[k].module, fixes[i].changes[k].addr,
                        fixes[i].changes[k].old_word, fixes[i].changes[k].new_word, fixes[i].changes[k].what);
            if (fixes[i].note[0]) app_log("  %s", fixes[i].note);
        } else {
            res->fixes_failed++;
            snprintf(line, sizeof(line), "NOT placed: %s (%s)", fixes[i].title, fixes[i].reason);
            app_log("convert %s: fix %s not placed: %s", id, fixes[i].id, fixes[i].reason);
        }
        append(res->fixes, sizeof(res->fixes), "; ", line);
    }
    if (!host) {
        host_n = x.game_npdm_size;
        if (!host_n || !(host = malloc(host_n))) {
            snprintf(err, errn, "The game's main.npdm can't be read.");
            goto done;
        }
        memcpy(host, x.game_npdm, host_n);
        if (npdm_acid_key_bits(host, host_n) == 2048 && !npdm_acid_signed(host, host_n))
            app_log("convert %s: the game's main.npdm isn't signed by Nintendo (a rebuilt dump); only its process fields "
                    "are used", id);
    }
    if (!stage_npdm(host, host_n, x.game_npdm, x.game_npdm_size, &npdm, err, errn)) goto done;
    if (!stage_image(&x, npdm, host_n, 0, &image, &unpadded, err, errn)) goto done;
    PolicyLine pol[12];
    const Host *ph = old && old->host >= 0 ? lib_game_host(L, old) : lib_host(L);
    int npol = stage_policy(x.game_npdm, x.game_npdm_size, host, host_n,
                            device_fix ? 2 : fixes_imports(main_nso, DEVICE_SAVE) ? 1 : 0, ph->name, pol, 12);
    for (int i = 0; i < npol; i++) {
        app_log("convert %s: %s%s", id, pol[i].level == POLICY_BLOCKER ? "PROBLEM: " : pol[i].level == POLICY_WARNING ? "WARNING: " : "",
                pol[i].text);
        if (pol[i].level >= POLICY_WARNING) append(res->warnings, sizeof(res->warnings), " ", pol[i].text);
    }
    for (int i = 0; i < nfix; i++)
        if (fixes[i].status != FIX_APPLIED) {
            char line[300];
            snprintf(line, sizeof(line), "Fix not applied: %s (%s).", fixes[i].title, fixes[i].reason);
            append(res->warnings, sizeof(res->warnings), " ", line);
        }
    uint64_t save_data = 0, save_journal = 0;
    if (have_ctl) {
        save_data = ctl.save_user_max > ctl.save_user ? ctl.save_user_max : ctl.save_user;
        save_journal = ctl.save_user_journal_max > ctl.save_user_journal ? ctl.save_user_journal_max : ctl.save_user_journal;
        if (device_fix) {
            save_data += ctl.save_device_max > ctl.save_device ? ctl.save_device_max : ctl.save_device;
            save_journal += ctl.save_device_journal_max > ctl.save_device_journal ? ctl.save_device_journal_max
                                                                                   : ctl.save_device_journal;
        }
        app_log("convert %s: save %llu + %llu MiB", id, (unsigned long long)(save_data >> 20),
                (unsigned long long)(save_journal >> 20));
        bool cache_fix = false;
        for (int i = 0; i < nfix; i++) cache_fix |= fixes[i].status == FIX_APPLIED && !strcmp(fixes[i].id, "md2-cache-storage");
        for (int i = 0; i < nhost; i++) cache_fix |= host_fix[i].status == FIX_APPLIED && !strcmp(host_fix[i].id, FIX_CACHE_RAMDISK);
        if (ctl.cache_storage) {
            app_log("convert %s: cache storage %llu + %llu MiB%s", id, (unsigned long long)(ctl.cache_storage >> 20),
                    (unsigned long long)(ctl.cache_storage_journal >> 20), cache_fix ? " (the fix does without it)" : "");
            if (!cache_fix) {
                char line[220];
                snprintf(line, sizeof(line), "The game uses cache storage (%llu MiB), which a host usually doesn't "
                         "have. If it can't do without, it closes at start.", (unsigned long long)((ctl.cache_storage + 0xFFFFF) >> 20));
                append(res->warnings, sizeof(res->warnings), " ", line);
            }
        }
    }
    if (fixes_mounts_temp_storage(main_nso)) {
        app_log("convert %s: it mounts temporary storage (nn::fs::MountTemporaryStorage)", id);
        append(res->warnings, sizeof(res->warnings), " ", "The game uses temporary storage, which a host doesn't have, "
               "so in a host it closes at start. On HOME it has its own.");
    }

    if (to_usb) {
        /* An older copy on the drive is dropped first: keeping it while the new
         * one is written would need room for both, which is what this mode is
         * meant to avoid. The package stays on the drive, so it can be redone. */
        bool dir = false;
        if (vfs_stat(g_dst, gdir, &dir, NULL) == 0 && dir) {
            app_log("convert %s: the copy already on the drive is deleted first", id);
            vfs_rmtree(g_dst, gdir);
        }
        new_dir = true;
    } else if (!exists(gdir, NULL)) {
        bool dir = false;
        new_dir = vfs_stat(g_dst, gdir, &dir, NULL) != 0;
    }
    if (!mkdirs(g_dst, gdir)) {
        snprintf(err, errn, "%s could not be created (%s).", gdir, vfs_last_error());
        goto done;
    }
    phase(cb, romfs_done ? 0.82f : 0.02f, 0.97f);
    if (skip_romfs) {
        rr.size = c->romfs_size;
        rr.patched = nt && nt->update;
    } else if (d.nup && !romfs_done) {
        if (!nup_romfs(g_dst, d.nup, nt, part_romfs, scaled, &rr, err, errn)) goto done;
        app_log("convert %s: romfs.bin %llu bytes from the .nup's %s tree, every file checked", id,
                (unsigned long long)rr.size, nt->update ? "update" : "本体");
        if (nup_repaired(d.nup))
            app_log("convert %s: %u folder(s) in the .nup's table had a file count of 0, put right", id,
                    nup_repaired(d.nup));
    } else if (!d.nup) {
        if (!stage_romfs(g_dst, have_base ? &base : &patch, have_base && have_patch ? &patch : NULL, part_romfs, scaled, &rr,
                         err, errn))
            goto done;
        app_log("convert %s: romfs.bin %llu bytes, %d levels checked, %s, %llu restarts of compressed reads", id,
                (unsigned long long)rr.size, rr.levels, rr.patched ? "base + update" : "base", (unsigned long long)rr.restarts);
    }
    if (!skip_romfs) {
        if (rr.packed)
            app_log("convert %s: game data stored packed (%llu bytes), unpacked", id, (unsigned long long)rr.packed_size);
        if (direct_romfs)
            app_log("convert %s: game data copied straight into HOME in %.1f s (%.0f MB/s)", id,
                    (double)rr.ms / 1000, rr.ms ? (double)rr.size / 1e3 / (double)rr.ms : 0.0);
        else
            app_log("convert %s: game data copied in %.1f s (%.0f MB/s), %s, waited %.1f s for the card, %.1f MB read back to check "
                    "the card", id, (double)rr.ms / 1000, rr.ms ? (double)rr.size / 1e3 / (double)rr.ms : 0.0,
                    rr.threaded ? "written behind" : "written in one thread", (double)rr.wait_ms / 1000,
                    (double)rr.card_checked / 1e6);
    }
    if (cb) cb(0.97f, "Writing the code image");
    if (!write_checked(part_exefs, image, stage_image_size(unpadded), err, errn)) {
        vfs_delete(g_dst, part_romfs);
        goto done;
    }

    if (old && old->active) {
        char what[96];
        if (!saves_backup_now(L, "before its update", NULL, err, errn)) {
            snprintf(what, sizeof(what), "%s", err);
            snprintf(err, errn, "The save could not be backed up before the update, so nothing was changed: %s", what);
            vfs_delete(g_dst, part_romfs);
            vfs_delete(g_dst, part_exefs);
            goto done;
        }
    }
    snprintf(path, sizeof(path), "%s/game.ini", gdir);
    old_ini = read_text(g_dst, path, GAME_INI_MAX);
    if (old_ini) old_dlc = ini_dup(old_ini, "dlc");
    if (!direct_romfs) {
        snprintf(path, sizeof(path), "%s/romfs.bin", folder);
        if (!replace_file(part_romfs, path, err, errn)) goto done;
    }
    snprintf(path, sizeof(path), "%s/exefs.nsp", folder);
    if (!replace_file(part_exefs, path, err, errn)) goto done;
    for (size_t k = 0; k < sizeof(OLD_RECORDS) / sizeof(OLD_RECORDS[0]); k++) {
        snprintf(path, sizeof(path), "%s/%s", gdir, OLD_RECORDS[k]);
        vfs_delete(g_dst, path);
    }
    if (!to_usb) mods_forget(gdir);
    /* Keep the game's own control data beside the converted copy: a streamed
     * .nup is gone by now, and HOME needs it if this game is installed too. */
    if (nacp_save) {
        snprintf(path, sizeof(path), "%s/control.nacp", gdir);
        vfs_delete(g_dst, path);
        VfsFile *cf;
        if (vfs_create(g_dst, path, NACP_SIZE) == 0 && (cf = vfs_open(g_dst, path, true))) {
            vfs_write(cf, 0, nacp_save, NACP_SIZE);
            vfs_flush(cf);
            vfs_close(cf);
            app_log("convert %s: control data kept at %s", id, path);
        } else {
            app_log("convert %s: control data could not be kept (%s)", id, vfs_last_error());
        }
    }
    if (have_ctl && ctl.icon) {
        snprintf(path, sizeof(path), "%s/icon.jpg", gdir);
        vfs_delete(g_dst, path);
        VfsFile *f;
        if (vfs_create(g_dst, path, (int64_t)ctl.icon_size) == 0 && (f = vfs_open(g_dst, path, true))) {
            vfs_write(f, 0, ctl.icon, ctl.icon_size);
            vfs_close(f);
        }
    }

    int64_t version_code = have_patch ? (int64_t)plan->update_version : (int64_t)plan->base_version;
    char version[40], when[32], num[32], name[128], sha_r[65], sha_e[65], notes[320], source[200], fixes_ids[120] = "";
    char words_ini[96] = "", words_record[20] = "";
    const char *display = have_ctl ? ctl.display_version : "";
    if (display[0]) snprintf(version, sizeof(version), "%s%s", display[0] == 'v' ? "" : "v", display);
    else snprintf(version, sizeof(version), "v%lld", (long long)version_code);
    snprintf(name, sizeof(name), "%s", c->name);
    plat_now(when, sizeof(when), false);
    uint8_t ed[32];
    fsha256(image, stage_image_size(unpadded), ed);
    if (rr.sha_known) hexs(rr.sha256, 32, sha_r);
    else sha_r[0] = 0;
    hexs(ed, 32, sha_e);
    for (int i = 0; i < nfix; i++)
        if (fixes[i].status == FIX_APPLIED) append(fixes_ids, sizeof(fixes_ids), ",", fixes[i].id);
    for (int i = 0; i < nfix; i++)
        if (fixes[i].status == FIX_APPLIED && !strcmp(fixes[i].id, CW_ID)) {
            cw_ini_value(words.words, words_ini, sizeof(words_ini));
            snprintf(words_record, sizeof(words_record), "%016llx", (unsigned long long)words.record_id);
        }
    snprintf(notes, sizeof(notes), "%s%s%s", c->note, c->note[0] && res->warnings[0] ? " " : "", res->warnings);
    snprintf(source, sizeof(source), "SeedSwap %s on the console: %s%s", SEEDSWAP_VERSION, plan->base_file,
             have_patch ? " + update" : "");
    if (have_patch) snprintf(source + strlen(source), sizeof(source) - strlen(source), " v%u", plan->update_version);
    IniField f[32];
    int nf = 0;
    char tid[20], status[24] = "", prev[40] = "", prev_code[24] = "", old_version[32] = "";
    snprintf(tid, sizeof(tid), "%016llX", (unsigned long long)c->program_id);
    int64_t old_code = -1;
    if (old_ini) {
        ini_get(old_ini, "version", old_version, sizeof(old_version));
        old_code = ini_get_i64(old_ini, "version_code", version_code_from_text(old_version));
        if (old_code == version_code) {
            char old_notes[320] = "";
            ini_get(old_ini, "status", status, sizeof(status));
            ini_get(old_ini, "previous_version", prev, sizeof(prev));
            ini_get(old_ini, "previous_version_code", prev_code, sizeof(prev_code));
            if (ini_get(old_ini, "notes", old_notes, sizeof(old_notes)) && old_notes[0])
                snprintf(notes, sizeof(notes), "%s", old_notes);
        } else if (old_version[0]) {
            snprintf(prev, sizeof(prev), "%s", old_version);
            if (old_code >= 0) snprintf(prev_code, sizeof(prev_code), "%lld", (long long)old_code);
            res->replaced = true;
            snprintf(res->replaced_version, sizeof(res->replaced_version), "%s", old_version);
        }
    }
    ini_add(f, &nf, "id", id);
    ini_add(f, &nf, "name", name);
    ini_add(f, &nf, "publisher", have_ctl && ctl.publisher[0] ? ctl.publisher : c->publisher);
    ini_add(f, &nf, "version", version);
    snprintf(num, sizeof(num), "%lld", (long long)version_code);
    ini_add(f, &nf, "version_code", num);
    snprintf(num, sizeof(num), "%u", plan->base_version);
    ini_add(f, &nf, "base_version_code", num);
    ini_add(f, &nf, "title_id", tid);
    snprintf(num, sizeof(num), "%zu", stage_image_size(unpadded));
    ini_add(f, &nf, "exefs_size", num);
    snprintf(num, sizeof(num), "%llu", (unsigned long long)rr.size);
    ini_add(f, &nf, "romfs_size", num);
    snprintf(num, sizeof(num), "%d", bits);
    ini_add(f, &nf, "bits", num);
    if (save_data) {
        snprintf(num, sizeof(num), "%llu", (unsigned long long)save_data);
        ini_add(f, &nf, "save_size", num);
        snprintf(num, sizeof(num), "%llu", (unsigned long long)save_journal);
        ini_add(f, &nf, "save_journal", num);
    }
    ini_add(f, &nf, "source", source);
    ini_add(f, &nf, "added", when);
    ini_add(f, &nf, "fixes", fixes_ids);
    ini_add(f, &nf, "compat_words", words_ini);
    ini_add(f, &nf, "compat_record", words_record);
    ini_add(f, &nf, "status", status);
    ini_add(f, &nf, "notes", notes);
    ini_add(f, &nf, "romfs_sha256", sha_r);
    ini_add(f, &nf, "exefs_sha256", sha_e);
    ini_add(f, &nf, "previous_version", prev);
    ini_add(f, &nf, "previous_version_code", prev_code);
    char ini_path[300];
    snprintf(ini_path, sizeof(ini_path), "%s/game.ini", gdir);
    if (!ini_write(ini_path, f, nf)) {
        snprintf(err, errn, "game.ini could not be written (%s); the game's files are in place.", vfs_last_error());
        goto done;
    }

    snprintf(path, sizeof(path), "%s/exefs.nsp", folder);
    if (to_usb) {
        /* A game on the drive runs inside a host: the host does its own patch
         * work, and SeedSwap has nowhere on the drive to keep add-ons. */
        snprintf(res->compat, sizeof(res->compat), "not applied: it plays on the drive, where the host patches it");
    } else if (compat_patcher_present()) {
        CompatInfo info;
        char e2[300];
        phase(cb, 0.97f, 0.99f);
        if (compat_run(path, gdir, c->program_id, true, &info, scaled, e2, sizeof(e2))) {
            if (info.state == COMPAT_ST_APPLIED)
                snprintf(res->compat, sizeof(res->compat), "%d applied", info.changes);
            else snprintf(res->compat, sizeof(res->compat), "none needed");
            int64_t n = 0;
            if (info.state == COMPAT_ST_APPLIED && file_sha(path, ed, &n)) {
                for (int i = 0; i < nf; i++)
                    if (!strcmp(f[i].key, "exefs_sha256")) hexs(ed, 32, f[i].value);
                if (!ini_write(ini_path, f, nf)) app_log("convert %s: game.ini could not be written again", id);
            }
        } else snprintf(res->compat, sizeof(res->compat), "not applied: %s", e2);
    } else snprintf(res->compat, sizeof(res->compat), "not applied, the patcher file isn't on the SD card");
    if (!to_usb && !skip_romfs && d.nup && nup_addon_count(d.nup) > 0) {
        DlcResult dr;
        char de[400];
        const char *one = plan->base_path;
        phase(cb, 0.99f, 1.0f);
        CombinedDlcWrite combined = {d.nup, nt, &stream_dlc};
        bool added = stream ? dlc_add_many_stream(&one, 1, keys_path, folder, gdir, c->program_id, version_code, NULL, 0,
                                                  scaled, d.nup, combined_dlc_write, &combined, &dr, de, sizeof(de))
                            : dlc_add_many(&one, 1, keys_path, folder, gdir, c->program_id, version_code, NULL, 0, scaled,
                                           &dr, de, sizeof(de));
        if (added) {
            char line[200];
            snprintf(line, sizeof(line), "%s (in the .nup)", dr.name);
            append(res->dlc, sizeof(res->dlc), "; ", line);
            if (dr.skipped[0]) {
                app_log("convert %s: some bundled .nup add-ons skipped: %s", id, dr.skipped);
                append(res->warnings, sizeof(res->warnings), " ", dr.skipped);
            }
        } else {
            app_log("convert %s: bundled .nup add-on skipped: %s", id, de);
            char line[260];
            snprintf(line, sizeof(line), "An add-on in the .nup wasn't added: %s", de);
            append(res->warnings, sizeof(res->warnings), " ", line);
        }
    }
    if (!to_usb && !skip_romfs) {
        dlc_again(old_dlc ? old_dlc : "", d.nup, keys_path, folder, gdir, c->program_id, version_code, res);
        bool no_dlc = false;
        char e3[300];
        if (!dlc_none(folder, gdir, &no_dlc, e3, sizeof(e3))) app_log("convert %s: %s", id, e3);
    }

    snprintf(res->id, sizeof(res->id), "%s", id);
    snprintf(res->name, sizeof(res->name), "%s", name);
    snprintf(res->version, sizeof(res->version), "%s", version);
    res->version_code = version_code;
    res->romfs_size = rr.size;
    res->seconds = (int)((plat_ms() - started) / 1000);
    app_log("convert %s: done in %d s: %s %s (version number %lld)%s", id, res->seconds, name, version,
            (long long)version_code, res->replaced ? " (replaced the earlier version)" : "");
    ok = true;
done:
    stream_dlc_free(&stream_dlc);
    if (!ok && new_dir) vfs_rmtree(g_dst, gdir);
    g_dst = saved_dst;
    free(nacp_save);
    free(old_ini);
    free(old_dlc);
    if (have_ctl) pkg_control_free(&ctl);
    free(image);
    free(npdm);
    free(host);
    for (int i = 0; i < nmods; i++) nso_free(&nsos[i]);
    if (main_look.image) nso_free(&main_look);
    free(main_copy);
    stage_exefs_free(&x);
    if (patch_open) nca_close(&patch);
    if (base.pkg) nca_close(&base);
    dumps_close(&d);
    phase(NULL, 0, 1);
    return ok;
}

bool convert_run(Library *L, const ConvertPlan *plan, int program, bool allow_older, const char *keys_path, ProgressFn cb,
                 ConvertResult *res, char *err, size_t errn) {
    return convert_run_impl(L, plan, program, allow_older, keys_path, NULL, NULL, NULL, false, false, cb, res, err, errn);
}

bool convert_run_stream(Library *L, const ConvertPlan *plan, int program, bool allow_older, const char *keys_path,
                        NupStream *stream, NupWriteFn tee_write, void *tee_user, bool direct_home, ProgressFn cb,
                        ConvertResult *res, char *err, size_t errn) {
    return convert_run_impl(L, plan, program, allow_older, keys_path, stream, tee_write, tee_user, direct_home, false, cb,
                            res, err, errn);
}

bool convert_run_exefs_only(Library *L, const ConvertPlan *plan, int program, bool allow_older, const char *keys_path,
                            ProgressFn cb, ConvertResult *res, char *err, size_t errn) {
    return convert_run_impl(L, plan, program, allow_older, keys_path, NULL, NULL, NULL, false, true, cb, res, err, errn);
}
