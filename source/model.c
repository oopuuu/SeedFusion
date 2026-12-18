// SPDX-License-Identifier: GPL-2.0-only
#include "model.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "compat/nsofile.h"
#include "compat_words.h"
#include "home.h"
#include "klfs.h"
#include "nsp.h"
#include "pkg.h"
#include "region.h"
#include "sigcmd.h"
#include "stage.h"
#include "stand.h"
#include "usbmsc.h"
#include "users.h"

static bool compat_paths(const Library *L, const Game *g, char *exefs, size_t en, char *gdir, size_t gn);
static bool same_s2_app(uint64_t game_id, uint64_t host_id);

bool uid_protected(const Uid *u) { return users_protected(u); }

static void load_icon(Game *g, const char *dir) {
    char path[256];
    snprintf(path, sizeof(path), "%s/icon.jpg", dir);
    void *blob;
    size_t len;
    if (!read_blob(VFS_SD, path, 512 * 1024, &blob, &len)) return;
    Image full;
    if (img_decode_jpeg(blob, (int)len, &full)) {
        img_scale(&full, 72, 72, &g->icon_small);
        img_scale(&full, 176, 176, &g->icon_big);
        img_free(&full);
    }
    free(blob);
}

static void slot_path(const Library *L, const char *id, char *out, size_t n) {
    snprintf(out, n, "%s/%s/%s", SAVES_DIR, id, L->play_user_hex);
}

static void load_slot(Library *L, Game *g) {
    if (!L->play_user_set) return;
    char p[256];
    slot_path(L, g->id, p, sizeof(p));
    bool dir = false;
    if (vfs_stat(VFS_SD, p, &dir, NULL) == 0 && dir) {
        g->slot = true;
        tree_stats(VFS_SD, p, &g->slot_stats);
    }
}

static int cmp_games(const void *a, const void *b) {
    const Game *x = a, *y = b;
    if (x->builtin != y->builtin) return x->builtin ? 1 : -1;
    return strcmp(x->name, y->name);
}

int64_t version_code_from_text(const char *text) {
    const char *last = strrchr(text, ' ');
    if (last) text = last + 1;
    if (*text == 'v' || *text == 'V') text++;
    if (!*text) return -1;
    int64_t value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9' || value > INT64_MAX / 16) return -1;
        value = value * 10 + (*p - '0');
    }
    return value;
}

VersionRelation lib_version_relation(const Game *g, int64_t candidate) {
    if (g->version_code < 0 || candidate < 0) return VER_UNKNOWN;
    return candidate > g->version_code ? VER_NEWER : candidate == g->version_code ? VER_SAME : VER_OLDER;
}

static int cmp_backups(const void *a, const void *b) { return strcmp(((const Backup *)b)->dir, ((const Backup *)a)->dir); }

void lib_free(Library *L) {
    for (int i = 0; i < L->count; i++) {
        img_free(&L->games[i].icon_small);
        img_free(&L->games[i].icon_big);
        free(L->games[i].dlc);
    }
    free(L->games);
    free(L->backups);
    free(L->hs.list);
    memset(L, 0, sizeof(*L));
}

static Game *add_game(Library *L) {
    if (!grow(&L->games, &L->cap, L->count + 1, sizeof(Game))) return NULL;
    Game *g = &L->games[L->count++];
    memset(g, 0, sizeof(*g));
    return g;
}

int lib_active(const Library *L) {
    for (int i = 0; i < L->count; i++)
        if (L->games[i].active) return i;
    return -1;
}

static void load_backups(Library *L) {
    L->backup_count = 0;
    VfsEntry *e;
    int n;
    if (vfs_list(VFS_SD, BACKUPS_DIR, &e, &n) != 0) return;
    for (int i = 0; i < n; i++) {
        if (!e[i].is_dir) continue;
        if (!grow(&L->backups, &L->backup_cap, L->backup_count + 1, sizeof(Backup))) break;
        Backup *b = &L->backups[L->backup_count++];
        memset(b, 0, sizeof(*b));
        snprintf(b->dir, sizeof(b->dir), "%s", e[i].name);
        char stamp[24] = {0};
        sscanf(e[i].name, "%15[^-]-%23[^-]", stamp, b->game);
        if (strlen(stamp) == 15 && stamp[8] == 'T')
            snprintf(b->when, sizeof(b->when), "%.4s-%.2s-%.2s %.2s:%.2s", stamp, stamp + 4, stamp + 6, stamp + 9, stamp + 11);
        else snprintf(b->when, sizeof(b->when), "%s", stamp);
        char p[256];
        snprintf(p, sizeof(p), "%s/%s", BACKUPS_DIR, e[i].name);
        tree_stats(VFS_SD, p, &b->st);
    }
    free(e);
    if (L->backup_count > 1) qsort(L->backups, (size_t)L->backup_count, sizeof(Backup), cmp_backups);
}

static void builtin_id(const Host *h, char *out, size_t n) {
    if (h->id == SEEDSOW_TITLE) snprintf(out, n, SEEDSOW_ID);
    else snprintf(out, n, HOST_ID_PREFIX "%s", h->hex);
}

static void read_state(Library *L) {
    char *state = read_text(VFS_SD, STATE_INI, 8192);
    char v[24], key[32];
    L->host = 0;
    L->host_chosen = false;
    if (state && ini_get(state, "host", v, sizeof(v)) && strlen(v) == 16) {
        int i = hosts_find(&L->hs, strtoull(v, NULL, 16));
        if (i >= 0) { L->host = i; L->host_chosen = true; }
    }
    for (int i = 0; state && i < L->hs.count; i++) {
        Host *h = &L->hs.list[i];
        if (h->id == SEEDSOW_TITLE) snprintf(key, sizeof(key), "active");
        else snprintf(key, sizeof(key), "active.%s", h->hex);
        ini_get(state, key, h->active_id, sizeof(h->active_id));
    }
    free(state);
    for (int i = 0; !L->host_chosen && i < L->hs.count; i++)
        if (L->hs.list[i].active_id[0]) { L->host = i; L->host_chosen = true; }
    if (!L->hs.ini && (!L->hs.klfs_on || L->hs.klfs_s1)) L->host_chosen = true;
}

static void host_follow(const Host *h) {
    char other[64], id[24];
    if (!h->klfs || !h->active_id[0]) return;
    builtin_id(h, id, sizeof(id));
    if (!strcmp(h->active_id, id)) return;
    snprintf(other, sizeof(other), LEGACY_HOST_DIRS "/%s", h->hex);
    static const char *FILES[] = {"exefs.nsp", "romfs.bin"};
    bool d = false;
    for (int i = 0; i < 2; i++) {
        char a[128], b[128];
        snprintf(a, sizeof(a), "%s/%s", other, FILES[i]);
        snprintf(b, sizeof(b), "%s/%s", h->dir, FILES[i]);
        if (vfs_stat(VFS_SD, a, &d, NULL) != 0 || vfs_stat(VFS_SD, b, &d, NULL) == 0) continue;
        mkdirs(VFS_SD, h->dir);
        if (vfs_rename(VFS_SD, a, b) != 0) {
            app_log("ERROR host %s: %s could not be moved to %s: %s", h->hex, a, h->dir, vfs_last_error());
            continue;
        }
        app_log("host %s: %s moved to %s", h->hex, a, h->dir);
    }
}

static void host_dress(const Host *h, bool self) {
    char exefs[128], err[200];
    uint8_t *host = NULL, *game = NULL, *made = NULL;
    size_t hn = 0, gn = 0;
    if (!klfs_set_replace(h->dir, true)) app_log("ERROR host %s: romfs.replace could not be made", h->hex);
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", h->dir);
    bool loaded = h->npdm && hosts_npdm(h, &host, &hn, err, sizeof(err)) && exefs_read_npdm(exefs, &game, &gn);
    bool own = loaded && (self || same_s2_app(npdm_program(game, gn), npdm_program(host, hn)));
    bool have = loaded && npdm_for_game(host, hn, game, gn, own, &made);
    if (!klfs_set_npdm(h->dir, have ? made : NULL, have ? hn : 0))
        app_log("ERROR host %s: exefs/main.npdm could not be %s", h->hex, have ? "written" : "removed");
    if (loaded)
        stand_apply(h->dir, game, gn, have ? made : host, hn, exefs_module_slots(exefs), "host",
                    lib_language(h->active_id));
    else stand_clear(h->dir, "host");
    free(host);
    free(game);
    free(made);
}

static void host_undress(const Host *h) {
    char err[200];
    klfs_set_replace(h->dir, false);
    stand_clear(h->dir, "host");
    klfs_set_npdm(h->dir, NULL, 0);
    klfs_park_own(h->dir, false, err, sizeof(err));
}

static bool write_state(const Library *L, uint64_t forget) {
    char st[1600], when[32], v[24] = "";
    char *old = read_text(VFS_SD, STATE_INI, 8192);
    plat_now(when, sizeof(when), false);
    int si = hosts_find(&L->hs, SEEDSOW_TITLE);
    if (si < 0 && old) ini_get(old, "active", v, sizeof(v));
    size_t k = (size_t)snprintf(st, sizeof(st), "active=%s\n", si >= 0 ? L->hs.list[si].active_id : v);
    for (int i = 0; i < L->hs.count && k < sizeof(st); i++)
        if (L->hs.list[i].id != SEEDSOW_TITLE && L->hs.list[i].active_id[0])
            k += (size_t)snprintf(st + k, sizeof(st) - k, "active.%s=%s\n", L->hs.list[i].hex, L->hs.list[i].active_id);
    for (const char *p = old; p && *p && k < sizeof(st);) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;
        char hex[17] = "";
        if (len > 24 && len < 64 && !strncmp(p, "active.", 7) && p[23] == '=') memcpy(hex, p + 7, 16);
        char *end = NULL;
        uint64_t id = hex[0] ? strtoull(hex, &end, 16) : 0;
        if (id && end == hex + 16 && id != forget && hosts_find(&L->hs, id) < 0)
            k += (size_t)snprintf(st + k, sizeof(st) - k, "%.*s\n", (int)len, p);
        p = eol ? eol + 1 : NULL;
    }
    free(old);
    if (k < sizeof(st) && L->host_chosen) k += (size_t)snprintf(st + k, sizeof(st) - k, "host=%s\n", L->hs.list[L->host].hex);
    if (k < sizeof(st)) snprintf(st + k, sizeof(st) - k, "changed=%s\nby=SeedSwap\n", when);
    return write_text(VFS_SD, STATE_INI, st);
}

static char g_clean_deleted[700], g_clean_kept[700];

static void clean_note(char *buf, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void clean_note(char *buf, size_t n, const char *fmt, ...) {
    size_t k = strlen(buf);
    if (k + 8 >= n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + k, n - k, fmt, ap);
    va_end(ap);
}

static void kaihen_text_update(void);

static bool rmtree_logged(const char *path) {
    bool d = false;
    if (vfs_stat(VFS_SD, path, &d, NULL) != 0) return true;
    if ((d ? vfs_rmtree(VFS_SD, path) : vfs_delete(VFS_SD, path)) != 0) {
        app_log("ERROR old loader: %s could not be deleted: %s", path, vfs_last_error());
        clean_note(g_clean_kept, sizeof(g_clean_kept), "SD:%s (could not be deleted)\n", path);
        return false;
    }
    app_log("old loader: %s deleted", path);
    clean_note(g_clean_deleted, sizeof(g_clean_deleted), "SD:%s\n", path);
    return true;
}

const char *lib_cleanup_note(void) {
    static char note[1400];
    note[0] = 0;
    if (!g_clean_deleted[0]) return note;
    snprintf(note, sizeof(note), "Deleted:\n%s%s%s", g_clean_deleted, g_clean_kept[0] ? "\nKept:\n" : "", g_clean_kept);
    size_t k = strlen(note);
    while (k && note[k - 1] == '\n') note[--k] = 0;
    return note;
}

void lib_cleanup_note_clear(void) { g_clean_deleted[0] = g_clean_kept[0] = 0; }

static void rmdir_if_empty(const char *path) {
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, path, &e, &n) != 0) return;
    free(e);
    if (!n) rmtree_logged(path);
}

static bool legacy_hosts_kept(void) {
    char *ini = read_text(VFS_SD, LEGACY_HOSTS_INI, 16384);
    bool ok = true;
    for (const char *p = ini; p && *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;
        if (len == 21 && !strncmp(p, "host=", 5)) {
            char hex[17];
            memcpy(hex, p + 5, 16);
            hex[16] = 0;
            char *end = NULL;
            uint64_t id = strtoull(hex, &end, 16);
            if (end == hex + 16 && id && !klfs_hosts_add(id)) {
                app_log("old loader: host %s from hosts.ini could not be kept; SD:/kaihen/ml stays", hex);
                if (ok) clean_note(g_clean_kept, sizeof(g_clean_kept), "SD:/kaihen/ml (host %s isn't in SeedSwap's "
                                   "list yet)\n", hex);
                ok = false;
            }
        }
        p = eol ? eol + 1 : NULL;
    }
    free(ini);
    return ok;
}

static void old_loader_cleanup(Library *L) {
    static bool removed;
    if (L->old_loader && rmtree_logged(OLD_LOADER)) removed = true;
    if (removed) L->old_loader = L->old_loader_gone = true;
    if (L->old_loader || klfs_level() < 2) {
        bool d = false;
        if (vfs_stat(VFS_SD, "/ns2jb-modloader", &d, NULL) == 0 || vfs_stat(VFS_SD, "/kaihen/ml", &d, NULL) == 0)
            clean_note(g_clean_kept, sizeof(g_clean_kept), "The loader's other files, until kaiHEN's LayeredFS "
                       "is on (kaiHEN 20261128.1 or newer)\n");
        return;
    }
    rmtree_logged(OLD_LOADER ".off");
    bool d = false;
    if (vfs_stat(VFS_SD, "/kaihen/ml", &d, NULL) == 0 && legacy_hosts_kept()) rmtree_logged("/kaihen/ml");
    for (int i = 0; i < L->hs.count; i++) {
        char p[64];
        snprintf(p, sizeof(p), LEGACY_HOST_DIRS "/%s", L->hs.list[i].hex);
        rmdir_if_empty(p);
    }
    for (int s = 1; s <= 9; s++) {
        char p[64];
        snprintf(p, sizeof(p), LEGACY_HOST_DIRS "/01ffffffffff%d000", s);
        rmdir_if_empty(p);
    }
    rmtree_logged("/ns2jb-modloader/hosts");
    rmtree_logged("/ns2jb-modloader/logs");
    if (!home_old_codeinfo_needed()) rmtree_logged(HOME_OLD_CODEINFO_DIR);
    else if (vfs_stat(VFS_SD, HOME_OLD_CODEINFO_DIR, &d, NULL) == 0)
        clean_note(g_clean_kept, sizeof(g_clean_kept), "SD:" HOME_OLD_CODEINFO_DIR " (games on HOME still use it)\n");
    rmdir_if_empty(LEGACY_HOST_DIRS);
    rmdir_if_empty("/ns2jb-modloader");
    if (vfs_stat(VFS_SD, "/ns2jb-modloader", &d, NULL) == 0)
        clean_note(g_clean_kept, sizeof(g_clean_kept), "SD:/ns2jb-modloader (other files are in it: games not "
                   "moved yet, or another modloader's mods)\n");
    char old_backups[SS_PATH_MAX + 20];
    snprintf(old_backups, sizeof(old_backups), "%s/install-backups", SS_ROOT);
    rmtree_logged(old_backups);
}

static char g_kaihen_text[96];

static void kaihen_text_update(void) {
    static const struct { int64_t size; const char *name; } HENS[] = {
        {213444, "20261128"}, {213395, "20261128.1"}, {227537, "20261128.1 with PR 34"}, {224304, "20261201"},
        {224355, "20261201.1"},
    };
    int level = klfs_level();
    const char *name = NULL;
    int64_t size = -1;
    if (level >= 0 && vfs_stat(VFS_SD, "/kaihen/bin/hen/main", NULL, &size) == 0)
        for (size_t i = 0; i < sizeof(HENS) / sizeof(*HENS); i++)
            if (HENS[i].size == size) name = HENS[i].name;
    char kai[48];
    if (level < 0) snprintf(kai, sizeof(kai), "kaiHEN isn't running");
    else if (name) snprintf(kai, sizeof(kai), "kaiHEN %s", name);
    else snprintf(kai, sizeof(kai), "kaiHEN%s", level >= 3 ? " 20261201 or newer" : "");
    const char *sig = "";
    static bool plugin_checked;
    if (level >= 0 && !plugin_checked && vfs_stat(VFS_SD, SIGCMD_PLUGIN_FILE, NULL, NULL) == 0) {
        plugin_checked = true;
        int put = plat_signature_plugin_install();
        if (put > 0) app_log("signature plugin: SD:" SIGCMD_PLUGIN_FILE " replaced with this build");
        else if (put < 0) app_log("ERROR signature plugin: SD:" SIGCMD_PLUGIN_FILE " not replaced: %s", vfs_last_error());
    }
    if (level >= 0) {
        SigSource src = plat_signature_source();
        int on = src == SIGSRC_HEN || src == SIGSRC_PLUGIN ? plat_signature_patches() : -1;
        sig = src == SIGSRC_HEN ? (on == 1 ? ", signature patches on" : ", signature patches off")
            : src == SIGSRC_PLUGIN ? (on == 1 ? ", signature patches on (plugin)" : ", signature patches off (plugin)")
            : src == SIGSRC_PLUGIN_OLD_HEN ? ", plugin needs kaiHEN 20261201.1"
            : src == SIGSRC_PLUGIN_NO_FS ? ", plugin not working"
            : src == SIGSRC_PLUGIN_OUTDATED ? ", old plugin running" : "";
    }
    snprintf(g_kaihen_text, sizeof(g_kaihen_text), "%s%s%s", kai, level == 0 ? ", LayeredFS off" : "", sig);
    static char logged[96];
    if (strcmp(logged, g_kaihen_text)) {
        app_log("%s", g_kaihen_text);
        snprintf(logged, sizeof(logged), "%s", g_kaihen_text);
    }
}

const char *lib_kaihen_text(void) { return g_kaihen_text; }

const char *lib_klfs_off(const Library *L) {
    if (L->old_loader_gone)
        return "SeedSwap removed its old loader (SD:" OLD_LOADER "). Restart the console to turn kaiHEN's "
               "LayeredFS on.";
    if (L->old_loader)
        return "SeedSwap's old loader is still on the SD card and keeps kaiHEN's LayeredFS off. Delete "
               "SD:" OLD_LOADER " and restart.";
    return "kaiHEN's LayeredFS isn't on. SeedSwap needs kaiHEN 20261128.1 or newer; "
           "SD:/kaihen/layeredfs/status.txt says why it's off.";
}

const Host *lib_host(const Library *L) { return &L->hs.list[L->host]; }

const Host *lib_game_host(const Library *L, const Game *g) {
    return g->host >= 0 && g->host < L->hs.count ? &L->hs.list[g->host] : NULL;
}

static uint64_t folder_program(const char *dir) {
    char exefs[128];
    uint8_t *npdm = NULL;
    size_t n = 0;
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", dir);
    uint64_t id = exefs_read_npdm(exefs, &npdm, &n) ? npdm_program(npdm, n) : 0;
    free(npdm);
    return id;
}

static void record_sizes(Game *g, int64_t romfs, int64_t exefs) {
    if (romfs < 0 || exefs < 0 || (g->romfs_size == romfs && g->exefs_size == exefs)) return;
    char p[200], v[32];
    snprintf(p, sizeof(p), "%s/%s/game.ini", GAMES_DIR, g->id);
    char *ini = read_text(VFS_SD, p, GAME_INI_MAX);
    if (!ini) {
        char head[100];
        snprintf(head, sizeof(head), "id=%s\n", g->id);
        if (g->title_id) snprintf(head + strlen(head), sizeof(head) - strlen(head), "title_id=%016llx\n",
                                  (unsigned long long)g->title_id);
        ini = strdup(head);
        app_log("%s: game.ini was missing, a new one written", g->id);
    }
    if (ini) {
        snprintf(v, sizeof(v), "%lld", (long long)romfs);
        ini_text_set(&ini, "romfs_size", v);
        snprintf(v, sizeof(v), "%lld", (long long)exefs);
        ini_text_set(&ini, "exefs_size", v);
        if (!ini || !write_text(VFS_SD, p, ini)) app_log("ERROR %s: game.ini could not be written", g->id);
        free(ini);
    }
    g->romfs_size = romfs;
    g->exefs_size = exefs;
}

static void record_folder_sizes(Game *g, const char *dir) {
    char p[160];
    int64_t rs = -1, es = -1;
    snprintf(p, sizeof(p), "%s/romfs.bin", dir);
    vfs_stat(VFS_SD, p, NULL, &rs);
    snprintf(p, sizeof(p), "%s/exefs.nsp", dir);
    vfs_stat(VFS_SD, p, NULL, &es);
    record_sizes(g, rs, es);
}

static bool named_elsewhere(const Library *L, int hi, const char *id) {
    for (int k = 0; k < L->hs.count; k++)
        if (k != hi && !strcmp(L->hs.list[k].active_id, id)) return true;
    return false;
}

static void host_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void host_note(const char *fmt, ...) {
    static char last[400];
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (strcmp(line, last)) app_log("%s", line);
    snprintf(last, sizeof(last), "%s", line);
}

static void log_abort_record(const Library *L, const Host *h, const void *rec, size_t n) {
    uint64_t tick = 0;
    char what[600];
    if (!fixes_abort_text(rec, n, &tick, what, sizeof(what))) return;
    char path[SS_PATH_MAX + 32], key[48];
    snprintf(path, sizeof(path), "%s/abort-seen.txt", SS_CONFIG);
    snprintf(key, sizeof(key), "%s %llx", h->hex, (unsigned long long)tick);
    char *seen = read_text(VFS_SD, path, 4096);
    bool old = seen && strstr(seen, key);
    if (!old) {
        const char *name = h->active_id;
        for (int i = 0; i < L->count; i++)
            if (!strcmp(L->games[i].id, h->active_id) && L->games[i].name[0]) name = L->games[i].name;
        app_log("%s closed in %s with %s", name[0] ? name : "A game", h->name, what);
        size_t keep = seen ? strlen(seen) : 0;
        char *text = malloc(keep + sizeof(key) + 2);
        if (text) {
            snprintf(text, keep + sizeof(key) + 2, "%s%s\n", keep < 3000 && seen ? seen : "", key);
            write_text(VFS_SD, path, text);
            free(text);
        }
    }
    free(seen);
}

void lib_load(Library *L) {
    lib_free(L);
    mkdirs(VFS_SD, GAMES_DIR);
    region_cleanup_legacy_all();
    bool od = false;
    L->old_loader = vfs_stat(VFS_SD, OLD_LOADER, &od, NULL) == 0;
    hosts_load(&L->hs);
    hosts_import(&L->hs);
    for (int i = 0; i < L->hs.count; i++) hosts_request(&L->hs.list[i]);
    read_state(L);
    for (int i = 0; i < L->hs.count; i++) host_follow(&L->hs.list[i]);
    save_set_title(L->hs.list[L->host].id);
    users_load(L);
    home_adopt();
    old_loader_cleanup(L);
    kaihen_text_update();

    VfsEntry *e;
    int n;
    if (vfs_list(VFS_SD, GAMES_DIR, &e, &n) == 0) {
        for (int i = 0; i < n; i++) {
            if (!e[i].is_dir) continue;
            Game *g = add_game(L);
            if (!g) break;
            g->host = -1;
            char dir[256], p[300];
            snprintf(dir, sizeof(dir), "%s/%s", GAMES_DIR, e[i].name);
            snprintf(g->id, sizeof(g->id), "%s", e[i].name);
            snprintf(p, sizeof(p), "%s/game.ini", dir);
            char *ini = read_text(VFS_SD, p, GAME_INI_MAX);
            if (ini) {
                ini_get(ini, "name", g->name, sizeof(g->name));
                ini_get(ini, "publisher", g->publisher, sizeof(g->publisher));
                ini_get(ini, "version", g->version, sizeof(g->version));
                // Builds before this took a .nup's binary fields for text and saved them.
                if (!pkg_text_ok(g->name, sizeof(g->name))) g->name[0] = 0;
                if (!pkg_text_ok(g->publisher, sizeof(g->publisher))) g->publisher[0] = 0;
                if (!pkg_text_ok(g->version, sizeof(g->version))) g->version[0] = 0;
                ini_get(ini, "status", g->status, sizeof(g->status));
                ini_get(ini, "notes", g->notes, sizeof(g->notes));
                ini_get(ini, "source", g->source, sizeof(g->source));
                ini_get(ini, "added", g->added, sizeof(g->added));
                char tid[24];
                if (ini_get(ini, "title_id", tid, sizeof(tid)) && tid[0]) g->title_id = strtoull(tid, NULL, 16);
                g->romfs_size = ini_get_i64(ini, "romfs_size", -1);
                g->exefs_size = ini_get_i64(ini, "exefs_size", -1);
                g->version_code = ini_get_i64(ini, "version_code", version_code_from_text(g->version));
                ini_get(ini, "previous_version", g->prev_version, sizeof(g->prev_version));
                g->dlc = ini_dup(ini, "dlc");
                ini_get(ini, "dlc_names", g->dlc_names, sizeof(g->dlc_names));
                char words[96] = "";
                ini_get(ini, "compat_words", words, sizeof(words));
                g->has_compat_words = cw_ini_parse(words, g->compat_words);
                g->save_need = ini_get_i64(ini, "save_size", 0);
                g->journal_need = ini_get_i64(ini, "save_journal", 0);
                free(ini);
            } else {
                g->version_code = -1;
                g->romfs_size = g->exefs_size = -1;
            }
            if (!g->title_id && strlen(g->id) == 16) g->title_id = strtoull(g->id, NULL, 16);
            if (!lib_name_ok(g->name)) {
                const char *console = g->title_id ? lib_console_name(g->title_id) : "";
                snprintf(g->name, sizeof(g->name), "%s", console[0] ? console : g->id);
            }
            int64_t rs = -1, es = -1;
            bool d = false;
            snprintf(p, sizeof(p), "%s/romfs.bin", dir);
            bool has_r = vfs_stat(VFS_SD, p, &d, &rs) == 0;
            snprintf(p, sizeof(p), "%s/exefs.nsp", dir);
            bool has_e = vfs_stat(VFS_SD, p, &d, &es) == 0;
            g->parked = has_r && has_e;
            if (g->parked) { g->romfs_size = rs; g->exefs_size = es; }
            snprintf(p, sizeof(p), "%s/" DLC_KEPT_IMAGE, dir);
            g->dlc_removable = g->dlc && g->dlc[0] && vfs_stat(VFS_SD, p, &d, NULL) == 0;
            load_icon(g, dir);
            load_slot(L, g);
        }
        free(e);
    }

    bool d = false, found = false;
    for (int hi = 0; hi < L->hs.count; hi++) {
        Host *h = &L->hs.list[hi];
        char pr[96], pe[96];
        snprintf(pr, sizeof(pr), "%s/romfs.bin", h->dir);
        snprintf(pe, sizeof(pe), "%s/exefs.nsp", h->dir);
        h->overlay_present = vfs_stat(VFS_SD, pr, &d, &h->overlay_romfs) == 0 && vfs_stat(VFS_SD, pe, &d, &h->overlay_exefs) == 0;
        if (!h->overlay_present) {
            char e2[200];
            stand_clear(h->dir, "host");
            klfs_set_npdm(h->dir, NULL, 0);
            klfs_park_own(h->dir, false, e2, sizeof(e2));
            continue;
        }
        Game *act = NULL;
        for (int i = 0; i < L->count; i++)
            if (!strcmp(L->games[i].id, h->active_id) && !L->games[i].parked && L->games[i].host < 0 && !L->games[i].unknown)
                act = &L->games[i];
        uint64_t program = 0;
        if (act && act->romfs_size >= 0 && act->romfs_size != h->overlay_romfs) {
            program = folder_program(h->dir);
            if (program && (program == act->title_id || program == h->id)) {
                host_note("host %s: %s's romfs.bin is %lld bytes, game.ini said %lld; exefs.nsp is program %016llx, "
                          "so it is that game", h->hex, act->id, (long long)h->overlay_romfs, (long long)act->romfs_size,
                          (unsigned long long)program);
            } else {
                host_note("host %s: state.ini names %s, but romfs.bin in %s is %lld bytes (game.ini says %lld) and "
                          "exefs.nsp is program %016llx", h->hex, act->id, h->dir, (long long)h->overlay_romfs,
                          (long long)act->romfs_size, (unsigned long long)program);
                act = NULL;
            }
        }
        for (int pass = 0; pass < 2 && !act; pass++) {
            if (pass == 1 && !program) program = folder_program(h->dir);
            Game *only = NULL;
            int matches = 0;
            for (int i = 0; i < L->count; i++) {
                Game *g = &L->games[i];
                if (g->builtin || g->unknown || g->parked || g->host >= 0 || named_elsewhere(L, hi, g->id)) continue;
                bool same = pass == 0 ? g->romfs_size > 0 && g->romfs_size == h->overlay_romfs &&
                                            (g->exefs_size < 0 || g->exefs_size == h->overlay_exefs)
                                      : program && g->title_id == program;
                if (!same) continue;
                only = g;
                matches++;
            }
            if (matches != 1) continue;
            app_log("host %s: state.ini %s; %s (%s) has the %s of the files in %s, so it is that game", h->hex,
                    h->active_id[0] ? "names a game that isn't there" : "doesn't say which game is in it", only->id,
                    only->name, pass == 0 ? "sizes" : "program", h->dir);
            snprintf(h->active_id, sizeof(h->active_id), "%s", only->id);
            act = only;
            found = true;
        }
        if (act) {
            act->host = hi;
            record_sizes(act, h->overlay_romfs, h->overlay_exefs);
            host_dress(h, same_s2_app(act->title_id, h->id));
        } else {
            if (!program) program = folder_program(h->dir);
            host_note("host %s: SeedSwap doesn't know the game in %s (state.ini says \"%s\", romfs.bin %lld bytes, "
                      "program %016llx)", h->hex, h->dir, h->active_id, (long long)h->overlay_romfs,
                      (unsigned long long)program);
            Game *g = add_game(L);
            if (!g) continue;
            snprintf(g->id, sizeof(g->id), "未知");
            g->version_code = -1;
            snprintf(g->name, sizeof(g->name), "未识别的游戏");
            snprintf(g->notes, sizeof(g->notes), "SeedSwap 不认识 %s 文件夹中的游戏。", h->name);
            g->romfs_size = h->overlay_romfs;
            g->exefs_size = h->overlay_exefs;
            g->unknown = true;
            g->host = hi;
        }
    }
    if (found) write_state(L, 0);
    Host *H = &L->hs.list[L->host];
    L->overlay_present = H->overlay_present;
    L->overlay_romfs = H->overlay_romfs;
    L->overlay_exefs = H->overlay_exefs;
    snprintf(L->active_id, sizeof(L->active_id), "%s", H->active_id);
    for (int i = 0; i < L->count; i++) L->games[i].active = L->games[i].host == L->host;

    L->patcher_present = compat_patcher_present();
    for (int i = 0; i < L->count; i++) {
        Game *g = &L->games[i];
        char exefs[256], gdir[160];
        if (compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) compat_load(exefs, gdir, &g->compat);
    }

    Game *s = L->host_chosen ? add_game(L) : NULL;
    if (s) {
        Host self = *H;
        builtin_id(&self, s->id, sizeof(s->id));
        s->version_code = -1;
        snprintf(s->name, sizeof(s->name), "%s", self.name);
        snprintf(s->publisher, sizeof(s->publisher), "the host game");
        snprintf(s->notes, sizeof(s->notes), "宿主游戏。切换到它即可直接游玩 %s。",
                 self.id == SEEDSOW_TITLE ? "Seedsow" : self.name);
        s->builtin = true;
        s->host = L->host;
        s->active = !L->overlay_present;
        load_slot(L, s);
    }

    if (L->count > 1) qsort(L->games, (size_t)L->count, sizeof(Game), cmp_games);

    L->journal_pending = vfs_stat(VFS_SD, JOURNAL_INI, &d, NULL) == 0;
    L->sd_free = vfs_free_space(VFS_SD);

    Uid users[16];
    for (int hi = 0; hi < L->hs.count; hi++) {
        save_set_title(L->hs.list[hi].id);
        int nu = save_list_users(users, 16);
        for (int i = 0; L->play_user_set && i < nu; i++)
            if (!memcmp(users[i].b, L->play_user.b, 16)) L->hs.list[hi].user_save = true;
    }
    for (int hi = 0; L->play_user_set && hi < L->hs.count; hi++) {
        if (!L->hs.list[hi].user_save) continue;
        save_set_title(L->hs.list[hi].id);
        if (save_mount(&L->play_user, false) != 0) continue;
        void *rec = NULL;
        size_t n = 0;
        bool have = read_blob(VFS_SAVE, "/" FIX_ABORT_FILE, 4096, &rec, &n);
        save_unmount();
        if (have) log_abort_record(L, &L->hs.list[hi], rec, n);
        free(rec);
    }
    save_set_title(H->id);
    L->play_user_has_save = H->user_save;
    if (L->play_user_has_save && save_mount(&L->play_user, false) == 0) {
        L->current_save_ok = tree_stats(VFS_SAVE, "/", &L->current_save);
        save_unmount();
    }
    load_backups(L);
}

static bool compat_paths(const Library *L, const Game *g, char *exefs, size_t en, char *gdir, size_t gn) {
    const Host *h = lib_game_host(L, g);
    if (g->builtin || g->unknown || !g->title_id || !(h || g->parked)) return false;
    snprintf(gdir, gn, "%s/%s", GAMES_DIR, g->id);
    if (h) snprintf(exefs, en, "%s/exefs.nsp", h->dir);
    else snprintf(exefs, en, "%s/exefs.nsp", gdir);
    return true;
}

bool lib_game_files(const Library *L, int idx, char *exefs, size_t en, char *romfs, size_t rn) {
    const Game *g = &L->games[idx];
    const Host *h = lib_game_host(L, g);
    if (g->builtin || g->unknown || !(h || g->parked)) return false;
    char dir[SS_PATH_MAX + 64];
    if (h) snprintf(dir, sizeof(dir), "%s", h->dir);
    else snprintf(dir, sizeof(dir), "%s/%s", GAMES_DIR, g->id);
    snprintf(exefs, en, "%s/exefs.nsp", dir);
    snprintf(romfs, rn, "%s/romfs.bin", dir);
    char kept[SS_PATH_MAX + 64];
    snprintf(kept, sizeof(kept), "%s/%s/" DLC_KEPT_IMAGE, GAMES_DIR, g->id);
    bool d = false;
    if (!(g->dlc && g->dlc[0]) && vfs_stat(VFS_SD, kept, &d, NULL) == 0 && !d) snprintf(exefs, en, "%s", kept);
    return true;
}

bool lib_region_target(const Library *L, int idx, RegionTarget *out) {
    if (idx < 0 || idx >= L->count) return false;
    const Game *g = &L->games[idx];
    const Host *h = lib_game_host(L, g);
    if (g->builtin || g->unknown || !g->title_id || !(h || g->parked)) return false;
    memset(out, 0, sizeof(*out));
    out->title_id = g->title_id;
    out->name = g->name;
    out->root = VFS_SD;
    if (h) snprintf(out->exefs, sizeof(out->exefs), "%s/exefs.nsp", h->dir);
    else snprintf(out->exefs, sizeof(out->exefs), "%s/%s/exefs.nsp", GAMES_DIR, g->id);
    snprintf(out->game_ini, sizeof(out->game_ini), "%s/%s/game.ini", GAMES_DIR, g->id);
    snprintf(out->exefs_bak, sizeof(out->exefs_bak), "%s/%s/" REGION_EXEFS_BAK, GAMES_DIR, g->id);
    snprintf(out->game_ini_bak, sizeof(out->game_ini_bak), "%s/%s/" REGION_GAME_INI_BAK, GAMES_DIR, g->id);
    return true;
}

bool lib_region_available(const Library *L, int idx) {
    return idx >= 0 && idx < L->count && region_recipe_exists(L->games[idx].title_id);
}

bool lib_region_on(const Library *L, int idx) {
    RegionTarget t;
    return lib_region_target(L, idx, &t) && region_backup_exists(&t);
}

const char *lib_region_blocker(const Library *L, int idx) {
    if (idx < 0 || idx >= L->count) return "找不到这个游戏。";
    const Game *g = &L->games[idx];
    if (g->builtin) return "宿主游戏装在主机上，不能这样打补丁。";
    if (g->unknown) return "先在库页按 A 让软件认识这个游戏，再来打补丁。";
    if (L->journal_pending) return "上次切换未完成，请先查看 runlog。";
    char exefs[256], romfs[256];
    if (!lib_game_files(L, idx, exefs, sizeof(exefs), romfs, sizeof(romfs)))
        return "它的文件不在 SD 卡上，先按 A 把它准备好。";
    if (g->compat.state == COMPAT_ST_APPLIED || g->compat.state == COMPAT_ST_PENDING)
        return "任天堂补丁正在改它的代码，先在库页按 X 移除任天堂补丁，再用区域补丁。";
    ModSet set;
    bool code_active = false, partial = false;
    if (lib_mods_scan(L, idx, &set) >= 0) {
        partial = set.partial;
        for (int i = 0; i < set.count; i++) {
            const ModInfo *m = &set.mods[i];
            if (m->applied && !m->problem[0] && (m->modules > 0 || m->patches > 0)) code_active = true;
        }
        mods_set_free(&set);
    }
    if (partial) return "它的模组上次只改到一半，先去模组页按 X 内置或移除。";
    if (code_active) return "它有已内置的代码类模组，同样会改这段代码：先去模组页按 A 关掉、按 X 拆掉。";
    return NULL;
}

void lib_region_changed(Library *L, int idx) {
    if (idx < 0 || idx >= L->count) return;
    Game *g = &L->games[idx];
    const Host *h = lib_game_host(L, g);
    char dir[220], exefs[280], gdir[180];
    if (h) snprintf(dir, sizeof(dir), "%s", h->dir);
    else snprintf(dir, sizeof(dir), "%s/%s", GAMES_DIR, g->id);
    record_folder_sizes(g, dir);
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", dir);
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, g->id);
    compat_load(exefs, gdir, &g->compat);
}

/* A game from the drive that has already been staged into a host keeps a copy
 * of exefs.nsp on the card; keep that copy in step after patching the drive. */
void lib_usbplay_sync_staged(Library *L, const char *id, const char *src_path, VfsRoot src_root) {
    size_t idn = strlen(id);
    for (int hi = 0; hi < L->hs.count; hi++) {
        char mp[240];
        snprintf(mp, sizeof(mp), "%s/usbplay.txt", L->hs.list[hi].dir);
        char *t = read_text(VFS_SD, mp, 64);
        if (!t) continue;
        bool match = !strncmp(t, id, idn) && (t[idn] == 0 || t[idn] == '\n' || t[idn] == '\r');
        free(t);
        if (!match) continue;
        void *d = NULL;
        size_t dn = 0;
        if (!read_blob(src_root, src_path, STAGE_EXEFS_MAX, &d, &dn)) continue;
        char dst[240], e2[220] = "";
        snprintf(dst, sizeof(dst), "%s/exefs.nsp", L->hs.list[hi].dir);
        bool ok = region_write_file(VFS_SD, dst, d, dn, e2, sizeof(e2));
        free(d);
        if (ok) app_log("region patch: refreshed staged USB copy in %s", L->hs.list[hi].dir);
        else app_log("ERROR region patch: staged USB copy in %s not refreshed: %s", L->hs.list[hi].dir, e2);
    }
}

bool lib_compat_wanted(const Library *L, int idx) {
    const Game *g = &L->games[idx];
    char exefs[256], gdir[160];
    return L->patcher_present && compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir)) &&
           (g->compat.state == COMPAT_ST_UNKNOWN || g->compat.state == COMPAT_ST_PENDING);
}

bool lib_compat(Library *L, int idx, bool apply, ProgressFn cb, char *err, size_t errn) {
    Game *g = &L->games[idx];
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "该条目在 SD 卡上没有自己的游戏文件。");
        return false;
    }
    if (!apply) return compat_run(exefs, gdir, g->title_id, false, &g->compat, cb, err, errn);
    {
        RegionTarget rt;
        if (lib_region_target(L, idx, &rt) && region_backup_exists(&rt)) {
            snprintf(err, errn, "它的区域补丁正开着，先到 ZL 最后一项按 A 关掉区域补丁，再加任天堂补丁。");
            return false;
        }
    }
    char folder[200];
    snprintf(folder, sizeof(folder), "%.*s", (int)(strlen(exefs) - strlen("/exefs.nsp")), exefs);
    bool code_was_on = false;
    if (!mods_code_off(folder, gdir, &code_was_on, err, errn)) return false;
    bool ok = compat_run(exefs, gdir, g->title_id, true, &g->compat, cb, err, errn);
    char e2[300] = "";
    if (!mods_code_on(folder, gdir, g->title_id, e2, sizeof(e2))) {
        app_log("ERROR mods: the code mods could not be put back after Nintendo's patches: %s", e2);
        if (ok) snprintf(err, errn, "代码模组无法恢复：%s", e2);
        ok = false;
    }
    return ok;
}

bool lib_compat_revert(Library *L, int idx, char *err, size_t errn) {
    Game *g = &L->games[idx];
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "该条目在 SD 卡上没有自己的游戏文件。");
        return false;
    }
    char folder[200];
    snprintf(folder, sizeof(folder), "%.*s", (int)(strlen(exefs) - strlen("/exefs.nsp")), exefs);
    bool code_was_on = false;
    if (!mods_code_off(folder, gdir, &code_was_on, err, errn)) return false;
    bool ok = compat_revert(exefs, gdir, &g->compat, err, errn);
    char e2[300] = "";
    if (!mods_code_on(folder, gdir, g->title_id, e2, sizeof(e2))) {
        app_log("ERROR mods: the code mods could not be put back: %s", e2);
        if (ok) snprintf(err, errn, "代码模组无法恢复：%s", e2);
        ok = false;
    }
    return ok;
}

const char *lib_dlc_blocker(const Library *L, int idx) {
    const Game *g = &L->games[idx];
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) return "该条目在 SD 卡上没有自己的游戏文件。";
    if (L->journal_pending) return "上次切换未完成，请先查看 runlog。";
    return NULL;
}

static void mods_back(const char *folder, const char *gdir, uint64_t title_id, char *names, ProgressFn cb) {
    char e2[300] = "";
    if (names && names[0] && !mods_resume(folder, gdir, title_id, names, cb, e2, sizeof(e2)))
        app_log("ERROR mods: not put back after the add-on content: %s", e2);
    free(names);
}

static bool dlc_list_has(const char *list, uint64_t id) {
    char want[20];
    snprintf(want, sizeof(want), "%016llx", (unsigned long long)id);
    for (const char *p = list; p && (p = strstr(p, want)); p += 16)
        if ((p == list || p[-1] == ',') && (p[16] == 0 || p[16] == ',')) return true;
    return false;
}

bool lib_dlc_built_in(const Game *g, uint64_t dlc_title_id) {
    if (dlc_list_has(g->dlc, dlc_title_id)) return true;
    if ((g->title_id >> 56) == 0x04) {
        uint8_t hi = (uint8_t)(dlc_title_id >> 56);
        if (hi == 0x01 || hi == 0x04)
            return dlc_list_has(g->dlc, ((uint64_t)(hi == 0x01 ? 0x04 : 0x01) << 56) |
                                            (dlc_title_id & 0x00FFFFFFFFFFFFFFull));
    }
    return false;
}

bool lib_dlc_add(Library *L, int idx, const char *nsp_path, const char *keys_path, const char *const *siblings,
                 int nsiblings, ProgressFn cb, DlcResult *res, char *err, size_t errn) {
    Game *g = &L->games[idx];
    const char *why = lib_dlc_blocker(L, idx);
    if (why) {
        snprintf(err, errn, "%s", why);
        return false;
    }
    char gdir[160], folder[160], *names;
    const Host *h = lib_game_host(L, g);
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, g->id);
    snprintf(folder, sizeof(folder), "%s", h ? h->dir : gdir);
    if (!mods_suspend(folder, gdir, &names, err, errn)) return false;
    bool ok = dlc_add(nsp_path, keys_path, folder, gdir, g->title_id, g->version_code, siblings, nsiblings, cb, res, err,
                      errn);
    mods_back(folder, gdir, g->title_id, names, cb);
    return ok;
}

bool lib_dlc_add_many(Library *L, int idx, const char *const *nsp_paths, int npaths, const char *keys_path,
                      const char *const *siblings, int nsiblings, ProgressFn cb, DlcResult *res, char *err, size_t errn) {
    Game *g = &L->games[idx];
    const char *why = lib_dlc_blocker(L, idx);
    if (why) {
        snprintf(err, errn, "%s", why);
        return false;
    }
    char gdir[160], folder[160], *names;
    const Host *h = lib_game_host(L, g);
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, g->id);
    snprintf(folder, sizeof(folder), "%s", h ? h->dir : gdir);
    if (!mods_suspend(folder, gdir, &names, err, errn)) return false;
    bool ok = dlc_add_many(nsp_paths, npaths, keys_path, folder, gdir, g->title_id, g->version_code, siblings,
                           nsiblings, cb, res, err, errn);
    mods_back(folder, gdir, g->title_id, names, cb);
    return ok;
}

bool lib_dlc_remove(Library *L, int idx, char *err, size_t errn) {
    Game *g = &L->games[idx];
    char exefs[256], gdir[160];
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) {
        snprintf(err, errn, "该条目在 SD 卡上没有自己的游戏文件。");
        return false;
    }
    const Host *h = lib_game_host(L, g);
    char *names;
    if (!mods_suspend(h ? h->dir : gdir, gdir, &names, err, errn)) return false;
    bool ok = dlc_remove(h ? h->dir : gdir, gdir, err, errn);
    mods_back(h ? h->dir : gdir, gdir, g->title_id, names, NULL);
    return ok;
}

static const Host *holding_host(const Library *L, const Game *g) {
    const Host *h = lib_game_host(L, g);
    for (int i = 0; !h && i < L->hs.count; i++)
        if (L->hs.list[i].overlay_present && !strcmp(L->hs.list[i].active_id, g->id)) h = &L->hs.list[i];
    return h;
}

static bool plain_id(const char *id) {
    return id[0] && id[0] != '.' && !strchr(id, '/') && !strchr(id, '\\');
}

static bool same_s2_app(uint64_t game_id, uint64_t host_id) {
    return game_id && (game_id == host_id || ((game_id >> 56) == 0x04 && (game_id & ~0xFFFull) == host_id));
}

const char *lib_delete_blocker(const Library *L, int idx) {
    static char why[320];
    const Game *g = &L->games[idx];
    if (g->builtin) return "这是宿主游戏本身，不在 SeedSwap 游戏库中。";
    if (g->unknown) return "SeedSwap 无法识别该游戏，因此不会删除它。";
    if (!plain_id(g->id)) return "该条目的文件夹名异常，请手动删除。";
    if (L->journal_pending) return "上次切换未完成，请先查看 runlog。";
    const Host *h = holding_host(L, g);
    if (h && same_s2_app(g->title_id, h->id))
        snprintf(why, sizeof(why), "%s 已在主页上，请先从主页移除。", g->name);
    else if (h)
        snprintf(why, sizeof(why), "%s 现在位于 %s。请先在 %s 中放入其他游戏，或将 %s 切回它自身。",
                 g->name, h->name, h->name, h->name);
    else
        return NULL;
    return why;
}

void lib_delete_sizes(const Library *L, int idx, int64_t *game_bytes, int64_t *save_bytes) {
    const Game *g = &L->games[idx];
    char p[160];
    TreeStats st = {0};
    bool d = false;
    snprintf(p, sizeof(p), "%s/%s", GAMES_DIR, g->id);
    *game_bytes = tree_stats(VFS_SD, p, &st) ? st.bytes : 0;
    snprintf(p, sizeof(p), "%s/%s", SAVES_DIR, g->id);
    memset(&st, 0, sizeof(st));
    *save_bytes = vfs_stat(VFS_SD, p, &d, NULL) == 0 && d && tree_stats(VFS_SD, p, &st) ? st.bytes : -1;
}

bool lib_delete(Library *L, int idx, bool saves, char *err, size_t errn) {
    const Game *g = &L->games[idx];
    err[0] = 0;
    const char *why = lib_delete_blocker(L, idx);
    if (why) {
        snprintf(err, errn, "%s", why);
        return false;
    }
    char gdir[160], sdir[160];
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, g->id);
    snprintf(sdir, sizeof(sdir), "%s/%s", SAVES_DIR, g->id);
    TreeStats st = {0};
    tree_stats(VFS_SD, gdir, &st);
    bool d = false;
    if (vfs_stat(VFS_SD, gdir, &d, NULL) == 0 && vfs_rmtree(VFS_SD, gdir) != 0) {
        snprintf(err, errn, "SD:%s 无法删除：%s", gdir, vfs_last_error());
        app_log("ERROR delete %s: %s", g->id, err);
        return false;
    }
    app_log("deleted %s (%s) from the library: SD:%s, %d files, %lld bytes", g->name, g->id, gdir, st.files,
            (long long)st.bytes);
    bool stale = false;
    for (int i = 0; i < L->hs.count; i++) {
        Host *h = &L->hs.list[i];
        if (h->overlay_present || strcmp(h->active_id, g->id)) continue;
        app_log("host %s: state.ini named %s, which wasn't in it; now it names the host itself", h->hex, g->id);
        builtin_id(h, h->active_id, sizeof(h->active_id));
        stale = true;
    }
    if (stale && !write_state(L, 0)) app_log("ERROR state.ini could not be written: %s", vfs_last_error());
    if (!saves || vfs_stat(VFS_SD, sdir, &d, NULL) != 0) return true;
    if (vfs_rmtree(VFS_SD, sdir) != 0) {
        snprintf(err, errn, "其在 SD:%s 的存档无法删除：%s", sdir, vfs_last_error());
        app_log("ERROR delete %s: %s", g->id, err);
    } else {
        app_log("deleted %s's saves: SD:%s", g->id, sdir);
    }
    return true;
}

int lib_mods_scan(const Library *L, int idx, ModSet *out) {
    const Game *g = &L->games[idx];
    char exefs[256], gdir[160];
    memset(out, 0, sizeof(*out));
    if (!compat_paths(L, g, exefs, sizeof(exefs), gdir, sizeof(gdir))) return -1;
    return mods_scan(g->title_id, gdir, out);
}

const char *lib_mods_blocker(const Library *L, int idx) { return lib_dlc_blocker(L, idx); }

bool lib_mods_set_on(Library *L, int idx, const char *name, bool on) {
    char gdir[160];
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, L->games[idx].id);
    return mods_set_on(gdir, name, on);
}

bool lib_mods_cheat_save(Library *L, int idx, const char *name, const bool *sel, int n) {
    char gdir[160];
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, L->games[idx].id);
    return mods_cheat_save(gdir, name, sel, n);
}

bool lib_mods_apply(Library *L, int idx, const ModSet *set, ProgressFn cb, ModResult *res, char *err, size_t errn) {
    Game *g = &L->games[idx];
    memset(res, 0, sizeof(*res));
    const char *why = lib_mods_blocker(L, idx);
    if (why) {
        snprintf(err, errn, "%s", why);
        return false;
    }
    char gdir[160], folder[160];
    const Host *h = lib_game_host(L, g);
    snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, g->id);
    snprintf(folder, sizeof(folder), "%s", h ? h->dir : gdir);
    bool ok = mods_apply(folder, gdir, g->title_id, set, cb, res, err, errn);
    record_folder_sizes(g, folder);
    return ok;
}

static const AppEntry *console_apps(int *n) {
    static AppEntry *apps;
    static int napps = -1;
    if (napps < 0) {
        napps = apps_list(&apps);
        if (napps < 0) napps = 0;
    }
    *n = napps;
    return apps;
}

const char *lib_console_name(uint64_t id) {
    int napps;
    const AppEntry *apps = console_apps(&napps);
    if ((id & 0xfff) > 0x800) return "";
    for (int i = 0; i < napps; i++)
        if (apps[i].id == (id & ~0xfffull) && apps[i].name[0]) return apps[i].name;
    return "";
}

void lib_log_error_reports(void) {
    ErrorReport r[8];
    int n = plat_error_reports(r, 8);
    if (n <= 0) return;
    char path[SS_PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s/error-reports.txt", SS_CONFIG);
    char *text = read_text(VFS_SD, path, 256);
    int64_t seen = text ? strtoll(text, NULL, 10) : 0;
    free(text);
    for (int i = n - 1; i >= 0; i--) {
        if (r[i].time <= seen || (!seen && i >= 3)) continue;
        char when[32] = "?";
        time_t t = (time_t)r[i].time;
        struct tm tm;
        if (t > 0 && localtime_r(&t, &tm)) strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
        uint64_t id = strtoull(r[i].program, NULL, 16);
        const char *name = id ? lib_console_name(id) : "";
        app_log("error report: %s from %s%s%s%s at %s", r[i].code, r[i].program[0] ? r[i].program : "?",
                name[0] ? " (" : "", name, name[0] ? ")" : "", when);
    }
    if (r[0].time > seen) {
        char line[32];
        snprintf(line, sizeof(line), "%lld\n", (long long)r[0].time);
        write_text(VFS_SD, path, line);
    }
}

static bool edition_in(const AppEntry *apps, int n, uint64_t id) {
    unsigned ns = (unsigned)(id >> 56);
    if (ns != 0x01 && ns != 0x04) return false;
    uint64_t other = (id & 0x00FFFFFFFFFFFFFFull) | (uint64_t)(ns == 0x01 ? 0x04 : 0x01) << 56;
    for (int i = 0; i < n; i++)
        if (apps[i].id == other || (apps[i].id == id && apps[i].edition)) return true;
    return false;
}

bool lib_is_edition(uint64_t id) {
    int n;
    const AppEntry *apps = console_apps(&n);
    return edition_in(apps, n, id);
}

bool lib_name_ok(const char *s) {
    if (!s[0] || nsp_name_is_id(s)) return false;
    for (const uint8_t *p = (const uint8_t *)s; *p;) {
        int more = *p < 0x80 ? 0 : (*p & 0xe0) == 0xc0 ? 1 : (*p & 0xf0) == 0xe0 ? 2 : (*p & 0xf8) == 0xf0 ? 3 : -1;
        if (more < 0 || *p < 0x20 || *p == 0x7f) return false;
        p++;
        for (int k = 0; k < more; k++, p++)
            if ((*p & 0xc0) != 0x80) return false;
    }
    return true;
}

int lib_kaihen_titles(const Library *L, KaihenTitle **out) {
    int count = 0, cap = 0;
    *out = NULL;
    AppEntry *apps = NULL;
    int napps = apps_list(&apps);
    const char *dirs[2] = {MODS_DIR, CHEATS_DIR};
    for (int d = 0; d < 2; d++) {
        VfsEntry *e = NULL;
        int n = 0;
        if (vfs_list(VFS_SD, dirs[d], &e, &n) != 0) continue;
        for (int i = 0; i < n; i++) {
            char *end = NULL;
            uint64_t id = strtoull(e[i].name, &end, 16);
            if (!e[i].is_dir || strlen(e[i].name) != 16 || (end && *end) || !klfs_covers(id)) continue;
            if (L->hs.klfs_on && !klfs_serves(id)) continue;
            bool seen = false;
            for (int k = 0; k < count; k++)
                if ((*out)[k].id == id) seen = true;
            if (seen) continue;
            bool library = false;
            for (int k = 0; k < L->count; k++) {
                const Game *g = &L->games[k];
                library |= !g->builtin && !g->unknown && same_s2_app(g->title_id, id) && (g->host >= 0 || g->parked);
            }
            if (library || !grow(out, &cap, count + 1, sizeof(KaihenTitle))) continue;
            KaihenTitle *t = &(*out)[count++];
            memset(t, 0, sizeof(*t));
            t->id = id;
            klfs_dir(id, t->dir, sizeof(t->dir));
            snprintf(t->rec, sizeof(t->rec), "%s/kaihen-mods/%016llx", SS_ROOT, (unsigned long long)id);
            snprintf(t->name, sizeof(t->name), "已安装游戏 %016llX", (unsigned long long)id);
            for (int a = 0; a < napps; a++)
                if ((apps[a].id & ~0xfffull) == (id & ~0xfffull) && apps[a].name[0])
                    snprintf(t->name, sizeof(t->name), "%s", apps[a].name);
        }
        free(e);
    }
    free(apps);
    return count;
}

const char *lib_kaihen_blocker(const Library *L, const KaihenTitle *t) {
    static char why[200];
    if (!L->hs.klfs_on) return lib_klfs_off(L);
    for (int i = 0; i < L->hs.count; i++) {
        const Host *h = &L->hs.list[i];
        if ((h->id & ~0xfffull) != (t->id & ~0xfffull) || !h->overlay_present) continue;
        snprintf(why, sizeof(why), "%s 中装有游戏，请先将该宿主切回它自身。", h->name);
        return why;
    }
    return NULL;
}

bool lib_self_hosted(const Library *L, const Game *g) {
    const Host *H = lib_host(L);
    return H && !g->builtin && same_s2_app(g->title_id, H->id);
}

static bool switch_own(const Library *L, int idx) {
    int ai = lib_active(L);
    const Game *to = &L->games[idx], *from = ai >= 0 ? &L->games[ai] : NULL;
    return (to->builtin || lib_self_hosted(L, to)) && (!from || from->builtin || lib_self_hosted(L, from));
}

static const char *switch_blocker(const Library *L, int idx, bool moving) {
    static char why[320];
    const Game *g = &L->games[idx];
    const Host *H = lib_host(L);
    if (!L->host_chosen) return "请先选择宿主：按 -。";
    if (g->active) return "该游戏已是当前运行游戏。";
    if (!moving && !g->builtin && g->host >= 0) {
        snprintf(why, sizeof(why), "它当前在 %s 中。请先选择该宿主（-）并切换到其他游戏。",
                 L->hs.list[g->host].name);
        return why;
    }
    if (!g->builtin) {
        unsigned hns = (unsigned)(H->id >> 56), gns = (unsigned)(g->title_id >> 56);
        if (!g->title_id && hns != 0x01)
            return "SeedSwap 不知道该游戏的标题 ID，无法放入 Switch 2 宿主。";
        if (g->title_id && gns != hns) {
            snprintf(why, sizeof(why), "%s 是 Switch %s 游戏，只能运行 Switch %s 游戏。", H->name,
                     hns == 0x01 ? "1" : "2", hns == 0x01 ? "1" : "2");
            return why;
        }
        if (hns == 0x01 && lib_is_edition(H->id)) {
            snprintf(why, sizeof(why), "%s has its Switch 2 Edition installed, which starts instead, so it can't run "
                     "another game. Choose another host (-).", H->name);
            return why;
        }
    }
    if (L->journal_pending) return "上次切换未完成，请先查看 runlog。";
    if (!g->builtin && !H->klfs)
        return L->hs.klfs_on ? "kaiHEN 20261128 不支持 Switch 1 游戏，此宿主需要 kaiHEN 20261128.1 或更新版本。"
                             : lib_klfs_off(L);
    if (!g->builtin && g->parked && !moving && klfs_level() < 3) {
        char romfs[96];
        snprintf(romfs, sizeof(romfs), "%s/%s/romfs.bin", GAMES_DIR, g->id);
        if (klfs_split(romfs))
            return "On this card the game is stored in parts, which this kaiHEN can't read. It needs a newer kaiHEN "
                   "or an exFAT card.";
    }
    bool saveless = !moving && !L->play_user_has_save && switch_own(L, idx);
    if (!L->play_user_set && !saveless) return "先选择游玩用户：存档页按 Y。";
    if (lib_active(L) >= 0 && L->games[lib_active(L)].unknown)
        return "SeedSwap 不认识当前运行的游戏，请在库中选中它并按 A 指定是哪款游戏。";
    if (!g->builtin && !g->parked && !moving) return "该游戏的文件在 SD 卡上缺失。";
    if (uid_protected(&L->play_user) && !saveless)
        return "无法使用该游玩用户，请在存档页（Y）另选一个。";
    if (!L->play_user_has_save && !saveless) {
        snprintf(why, sizeof(why), "请先在游玩用户上启动一次 %s。", H->name);
        return why;
    }
    return NULL;
}

const char *lib_switch_blocker(const Library *L, int idx) { return switch_blocker(L, idx, false); }

bool lib_host_unguarded(const Library *L) {
    const Host *h = lib_host(L);
    return h->id == SEEDSOW_TITLE || h->id == SEEDSOW_DEMO_TITLE ||
           ((h->id == SMILEBASIC_TITLE || h->id == SMILEBASIC_DEMO_TITLE) && users_ns2jb_route());
}

bool lib_host_served(const Library *L, const Host *h) {
    (void)L;
    return h->klfs;
}

const char *lib_move_blocker(const Library *L, int idx) {
    static char why[320];
    const Game *g = &L->games[idx];
    if (g->builtin || g->unknown || g->host < 0 || g->host == L->host || g->host >= L->hs.count)
        return "该游戏无法移动。";
    const Host *from = &L->hs.list[g->host];
    if (!from->user_save) {
        snprintf(why, sizeof(why), "游玩用户没有 %s 的存档，无法取出其存档。", from->name);
        return why;
    }
    return switch_blocker(L, idx, true);
}

static int builtin_index(const Library *L) {
    for (int i = 0; i < L->count; i++)
        if (L->games[i].builtin) return i;
    return -1;
}

static int game_index(const Library *L, const char *id) {
    for (int i = 0; i < L->count; i++)
        if (!L->games[i].builtin && !strcmp(L->games[i].id, id)) return i;
    return -1;
}

bool lib_move(Library *L, int idx, ProgressFn cb, char *err, size_t errn) {
    const char *why = lib_move_blocker(L, idx);
    if (why) { snprintf(err, errn, "%s", why); return false; }
    char id[24], name[128], from_name[64], to_name[64];
    snprintf(id, sizeof(id), "%s", L->games[idx].id);
    snprintf(name, sizeof(name), "%s", L->games[idx].name);
    int from = L->games[idx].host, to = L->host;
    snprintf(from_name, sizeof(from_name), "%s", L->hs.list[from].name);
    snprintf(to_name, sizeof(to_name), "%s", L->hs.list[to].name);
    app_log("move %s from %s to %s", id, L->hs.list[from].hex, L->hs.list[to].hex);
    char extra[120];
    if (lib_host_adds_settings(&L->games[idx], &L->hs.list[to], extra, sizeof(extra)))
        app_log("%s adds Nintendo's settings %s", L->hs.list[to].hex, extra);
    lib_set_host(L, from);
    int b = builtin_index(L);
    char e1[300] = "";
    bool ok = b >= 0 && lib_switch(L, b, cb, e1, sizeof(e1));
    if (!ok) {
        lib_set_host(L, to);
        snprintf(err, errn, "%s 无法离开 %s：%s", name, from_name, e1[0] ? e1 : "其宿主没有独立条目。");
        app_log("ERROR %s", err);
        return false;
    }
    lib_set_host(L, to);
    int k = game_index(L, id);
    char e2[300] = "";
    ok = k >= 0 && lib_switch(L, k, cb, e2, sizeof(e2));
    if (!ok) {
        snprintf(err, errn, "%s left %s but didn't go into %s: %s\n\nIts files and save are kept; switch to it again "
                 "when that is sorted.", name, from_name, to_name, e2[0] ? e2 : "it's no longer in the library.");
        app_log("ERROR %s", err);
        return false;
    }
    app_log("moved %s to %s", id, L->hs.list[L->host].hex);
    return true;
}

static void fail(char *err, size_t n, const char *what) {
    snprintf(err, n, "%s: %s", what, vfs_last_error());
    app_log("ERROR %s", err);
}

static bool backup_save(Library *L, char *out_dir, size_t on, ProgressFn cb, char *err, size_t errn) {
    if (!L->play_user_set) { snprintf(err, errn, "尚未选择游玩用户（存档页按 Y）。"); return false; }
    if (uid_protected(&L->play_user)) { snprintf(err, errn, "已拒绝：受保护的用户"); return false; }
    char stamp[24];
    plat_now(stamp, sizeof(stamp), true);
    int a = lib_active(L);
    snprintf(out_dir, on, "%s/%s-%s-%.8s", BACKUPS_DIR, stamp, a >= 0 ? L->games[a].id : "未知", L->play_user_hex);
    if (save_mount(&L->play_user, false) != 0) { fail(err, errn, "打开存档"); return false; }
    TreeStats st = {0};
    tree_stats(VFS_SAVE, "/", &st);
    int64_t done = 0;
    bool ok = mkdirs(VFS_SD, out_dir) && copy_tree(VFS_SAVE, "/", VFS_SD, out_dir, st.bytes, &done, cb);
    save_unmount();
    TreeStats chk = {0};
    if (ok) ok = tree_stats(VFS_SD, out_dir, &chk) && chk.files == st.files && chk.bytes == st.bytes;
    if (!ok) { fail(err, errn, "备份存档"); return false; }
    app_log("backup %s: %d files, %lld bytes", out_dir, st.files, (long long)st.bytes);
    return true;
}

static int64_t mib_up(int64_t n) { return (n + 0xFFFFF) & ~(int64_t)0xFFFFF; }

static bool ensure_save_room(Library *L, const Game *g, const char *src, int64_t *journal, char *err, size_t errn) {
    *journal = 0;
    int64_t blocks = 0, largest = 0, data = 0, jour = 0;
    if (src && !tree_save_room(VFS_SD, src, &blocks, &largest)) { fail(err, errn, "读取存档槽"); return false; }
    int64_t need_d = mib_up(blocks + (1 << 20)), need_j = mib_up(largest + (1 << 20));
    if (g && g->save_need > need_d) need_d = mib_up(g->save_need);
    if (g && g->journal_need > need_j) need_j = mib_up(g->journal_need);
    if (save_get_size(&L->play_user, &data, &jour) != 0) {
        app_log("the save's size can't be read (%s); writing it as before", vfs_last_error());
        return true;
    }
    if (need_d <= data && need_j <= jour) {
        *journal = jour;
        return true;
    }
    int64_t to_d = need_d > data ? need_d : data, to_j = need_j > jour ? need_j : jour;
    if (save_extend(&L->play_user, to_d, to_j) != 0 || save_get_size(&L->play_user, &data, &jour) != 0 ||
        data < to_d || jour < to_j) {
        snprintf(err, errn, "此游戏需要更大的存档（%lld + %lld MiB），但游玩用户的 %s 存档无法扩容：%s。若主机存储空间已满，请先释放空间后重试。",
                 (long long)(to_d >> 20), (long long)(to_j >> 20), lib_host(L)->name, vfs_last_error());
        app_log("ERROR %s", err);
        return false;
    }
    app_log("save of %.8s made bigger for %s: now %lld + %lld MiB", L->play_user_hex, g ? g->id : "a backup",
            (long long)(data >> 20), (long long)(jour >> 20));
    *journal = jour;
    return true;
}

static bool restore_save(Library *L, const Game *g, const char *src, ProgressFn cb, char *err, size_t errn) {
    if (!L->play_user_set) { snprintf(err, errn, "尚未选择游玩用户（存档页按 Y）。"); return false; }
    if (uid_protected(&L->play_user)) { snprintf(err, errn, "已拒绝：受保护的用户"); return false; }
    TreeStats want = {0};
    if (src && !tree_stats(VFS_SD, src, &want)) { fail(err, errn, "读取存档槽"); return false; }
    int64_t journal = 0;
    if (!ensure_save_room(L, g, src, &journal, err, errn)) return false;
    if (save_mount(&L->play_user, true) != 0) { fail(err, errn, "以写入方式打开存档"); return false; }
    int64_t done = 0, budget = journal > (2 << 20) ? journal - (1 << 20) : 0;
    bool ok = clear_dir(VFS_SAVE, "/") && (budget <= 0 || save_commit() == 0) &&
              (!src || copy_tree_commit(VFS_SD, src, VFS_SAVE, "/", want.bytes, &done, cb, budget, save_commit)) &&
              save_commit() == 0;
    save_unmount();
    if (!ok) { fail(err, errn, "写入存档"); return false; }
    TreeStats got = {0};
    if (save_mount(&L->play_user, false) == 0) {
        tree_stats(VFS_SAVE, "/", &got);
        save_unmount();
    }
    if (got.files != want.files || got.bytes != want.bytes) {
        snprintf(err, errn, "存档校验失败：%d 个文件/%lld 字节，应为 %d/%lld", got.files, (long long)got.bytes,
                 want.files, (long long)want.bytes);
        app_log("ERROR %s", err);
        return false;
    }
    return true;
}

static void prune_backups(Library *L, int keep) {
    load_backups(L);
    for (int i = keep; i < L->backup_count; i++) {
        char p[256];
        snprintf(p, sizeof(p), "%s/%s", BACKUPS_DIR, L->backups[i].dir);
        vfs_rmtree(VFS_SD, p);
    }
    load_backups(L);
}

bool saves_backup_now(Library *L, const char *why, ProgressFn cb, char *err, size_t errn) {
    char dir[256];
    if (!L->play_user_set) { snprintf(err, errn, "尚未选择游玩用户（存档页按 Y）。"); return false; }
    if (uid_protected(&L->play_user)) { snprintf(err, errn, "已拒绝：受保护的用户"); return false; }
    if (!L->play_user_has_save) { snprintf(err, errn, "游玩用户尚无 %s 的存档。", lib_host(L)->name); return false; }
    bool ok = backup_save(L, dir, sizeof(dir), cb, err, errn);
    if (ok) app_log("backup (%s) done", why);
    prune_backups(L, 30);
    return ok;
}

bool saves_restore(Library *L, int bi, ProgressFn cb, char *err, size_t errn) {
    if (bi < 0 || bi >= L->backup_count) return false;
    char src[256], safety[256];
    snprintf(src, sizeof(src), "%s/%s", BACKUPS_DIR, L->backups[bi].dir);
    app_log("restore %s into the save of %s", src, L->play_user_hex);
    if (!backup_save(L, safety, sizeof(safety), cb, err, errn)) return false;
    int a = lib_active(L);
    const Game *g = a >= 0 ? &L->games[a] : NULL;
    if (!restore_save(L, g, src, cb, err, errn)) {
        char e2[160];
        restore_save(L, g, safety, cb, e2, sizeof(e2));
        app_log("restore failed; put back %s", safety);
        return false;
    }
    app_log("restore done (safety backup %s)", safety);
    return true;
}

bool lib_host_adds_settings(const Game *g, const Host *H, char *desc, size_t n) {
    CompatWords host, own;
    char why[200];
    desc[0] = 0;
    if (g->builtin || !g->title_id || cw_for_game(H->id, H->id, 0, &host, why, sizeof(why)) != CW_FOUND) return false;
    uint64_t game[CW_FIELDS] = {0}, extra[CW_FIELDS];
    if (g->has_compat_words) memcpy(game, g->compat_words, sizeof(game));
    else if (cw_for_game(g->title_id, g->title_id, g->version_code > 0 ? (uint64_t)g->version_code : 0, &own, why,
                         sizeof(why)) == CW_FOUND)
        memcpy(game, own.words, sizeof(game));
    bool any = false;
    for (int i = 0; i < CW_FIELDS; i++) {
        extra[i] = host.words[i] & ~game[i];
        any = any || extra[i];
    }
    if (any) cw_describe(extra, desc, n);
    return any;
}

static const char *save_id(const Library *L, const Game *g, const Host *H) {
    static char id[2][32];
    static int turn;
    if (!lib_self_hosted(L, g)) return g->id;
    char *out = id[turn++ & 1];
    builtin_id(H, out, sizeof(id[0]));
    return out;
}

/* ---- a game running straight off the drive --------------------------------
 * kaiHEN's nx2 fork reads a title's RomFS from usb:/ when that title's folder
 * holds an nx2.ini that says so, so only the code (exefs.nsp, tens of MB) has
 * to sit on the card. The drive is only read. The copy left in the host folder
 * is marked with usbplay.txt, which is how the next switch knows to take it
 * away again instead of stacking another game on top of it. */
#define NX2_INI "nx2.ini"
#define USBPLAY_MARK "usbplay.txt"
/* The fork's HEN reads a game's RomFS off the drive in READ(10) commands of
 * usb_urb x usb_urbs bytes: 4 KiB x 4 unless nx2.ini says otherwise, which is
 * what made a 60 GB game crawl at a few MiB/s. 64 KiB is the driver's largest
 * transfer and 4 the most it carries in one command. */
#define USB_PLAY_URB 65536
#define USB_PLAY_URBS 4

bool lib_usb_playing(const char *dir) {
    char p[200];
    bool d = false;
    snprintf(p, sizeof(p), "%s/" USBPLAY_MARK, dir);
    return vfs_stat(VFS_SD, p, &d, NULL) == 0;
}

/* e.g. "usb:/games/<id> / 第 3 次从盘上跑" — for the status line. */
static char g_usb_play_note[220];
const char *lib_usb_play_note(void) { return g_usb_play_note; }

static bool usbplay_clear(const char *dir) {
    char p[200];
    if (!lib_usb_playing(dir)) return false;
    snprintf(p, sizeof(p), "%s/" USBPLAY_MARK, dir);
    vfs_delete(VFS_SD, p);
    snprintf(p, sizeof(p), "%s/" NX2_INI, dir);
    vfs_delete(VFS_SD, p);
    snprintf(p, sizeof(p), "%s/exefs.nsp", dir);
    vfs_delete(VFS_SD, p);
    app_log("usb play: the copy kept in %s taken away", dir);
    return true;
}

static void usbplay_prev(const char *dir, char *out, size_t n) {
    char p[200];
    out[0] = 0;
    snprintf(p, sizeof(p), "%s/" USBPLAY_MARK, dir);
    char *t = read_text(VFS_SD, p, 64);
    if (!t) return;
    size_t k = 0;
    while (t[k] && t[k] != '\n' && t[k] != '\r' && k + 1 < n) {
        out[k] = t[k];
        k++;
    }
    out[k] = 0;
    free(t);
}

/* ---- nx2.ini files left behind by older versions --------------------------
 * Up to 1.16.8 the ini we wrote had no usb_urb / usb_urbs, so the fork's HEN
 * read a game off the drive 4 KiB x 4 = 16 KiB a command and a title that
 * streams its RomFS crawled (a few MiB/s). A title started straight from the
 * home screen never passes through this app again, so its folder keeps that old
 * ini for ever: this walks every host folder once at startup and puts the fast
 * keys into any ini that sends a title to usb:/ without them. Only inis of ours
 * are touched: the "image = usb:/games/" line is what marks them. */
int usbplay_repair_inis(void) {
    VfsEntry *ents = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, KLFS_CONTENTS, &ents, &n) != 0 || !ents) return 0;
    static const char IMG[] = "image = usb:/games/";
    int fixed = 0, seen = 0;
    for (int i = 0; i < n; i++) {
        if (!ents[i].is_dir) continue;
        char p[220];
        snprintf(p, sizeof(p), KLFS_CONTENTS "/%s/" NX2_INI, ents[i].name);
        char *t = read_text(VFS_SD, p, 1024);
        if (!t) continue;
        seen++;
        char *img = strstr(t, IMG);
        if (img) {
            /* A title id is 16 hex digits and nothing else: reading up to the
             * first space would swallow "/romfs.bin" and, on an ini this code
             * already got wrong once, produce ".../romfs.bin/romfs.bin". */
            char id[24] = "";
            const char *s = img + (sizeof(IMG) - 1);
            size_t k = 0;
            while (k < 16 && ((s[k] >= '0' && s[k] <= '9') || (s[k] >= 'a' && s[k] <= 'f') ||
                              (s[k] >= 'A' && s[k] <= 'F'))) {
                id[k] = s[k];
                k++;
            }
            id[k] = 0;
            /* The image line has to end at "/romfs.bin": anything else means
             * this ini was written wrong (the first cut of this repair could
             * turn it into ".../romfs.bin/romfs.bin") and it is rebuilt. */
            const char *tail = s + k;
            bool path_ok = id[0] && strncmp(tail, "/romfs.bin", 10) == 0 &&
                           (tail[10] == '\n' || tail[10] == '\r' || tail[10] == 0);
            bool keys_ok = strstr(t, "usb_urb = 65536") && strstr(t, "usb_urbs = 4");
            if (id[0] && (!path_ok || !keys_ok)) {
                char ini[420];
                snprintf(ini, sizeof(ini),
                         "[romfs]\nimage = usb:/games/%s/romfs.bin\nreplace = 1\n"
                         "usb_urb = %d\nusb_urbs = %d\n", id, USB_PLAY_URB, USB_PLAY_URBS);
                if (write_text(VFS_SD, p, ini)) {
                    fixed++;
                    app_log("usb play: %s rewritten for %s, reads of 4 x 64 KiB", p, id);
                    seedmtp_note("旧 nx2.ini 修好：%s → usb:/games/%s（4 x 64 KiB）", ents[i].name, id);
                }
            }
        }
        free(t);
    }
    free(ents);
    if (!fixed) app_log("usb play: %d nx2.ini checked, none needed the fast reads", seen);
    return fixed;
}

static bool copy_usb_file(const char *usbpath, const char *sdpath, int64_t total, ProgressFn cb, char *err,
                          size_t errn) {
    static unsigned char *buf;
    const size_t chunk = 1u << 20;
    if (!buf) buf = malloc(chunk);
    if (!buf) {
        snprintf(err, errn, "内存不足");
        return false;
    }
    void *h = usbmsc_open(usbpath);
    if (!h) {
        snprintf(err, errn, "打不开 U 盘上的 %s（%s）", usbpath, usbmsc_error());
        return false;
    }
    if (vfs_create(VFS_SD, sdpath, total) != 0) {
        usbmsc_close(h);
        snprintf(err, errn, "卡上建不了 %s：%s", sdpath, vfs_last_error());
        return false;
    }
    VfsFile *f = vfs_open(VFS_SD, sdpath, true);
    if (!f) {
        usbmsc_close(h);
        snprintf(err, errn, "卡上写不了 %s：%s", sdpath, vfs_last_error());
        return false;
    }
    bool ok = true;
    for (int64_t at = 0; ok && at < total;) {
        size_t want = (size_t)((total - at) < (int64_t)chunk ? (total - at) : (int64_t)chunk), got = 0;
        if (usbmsc_read(h, at, buf, want, &got) != 0 || !got) {
            snprintf(err, errn, "读 U 盘上的 %s 失败（%s）", usbpath, usbmsc_error());
            ok = false;
            break;
        }
        if (vfs_write(f, at, buf, got) != 0) {
            snprintf(err, errn, "写 %s 失败：%s", sdpath, vfs_last_error());
            ok = false;
            break;
        }
        at += (int64_t)got;
        if (cb && !cb(total > 0 ? (float)((double)at / (double)total) : 1.f, "exefs.nsp")) {
            snprintf(err, errn, "已取消");
            ok = false;
        }
    }
    vfs_flush(f);
    vfs_close(f);
    usbmsc_close(h);
    if (!ok) vfs_delete(VFS_SD, sdpath);
    return ok;
}

bool lib_switch_usb(Library *L, const char *id, ProgressFn cb, char *err, size_t errn) {
    if (usbmsc_ready() && usbmsc_free() < 0) usbmsc_umount();
    if (!usbmsc_ready() && !usbmsc_mount()) {
        snprintf(err, errn, "U 盘没有挂上：%s", usbmsc_error());
        return false;
    }
    char ex[420], rf[420];
    bool d = false;
    int64_t exsz = -1, rfsz = -1;
    snprintf(ex, sizeof(ex), "/games/%s/exefs.nsp", id);
    if (usbmsc_stat(ex, &d, &exsz) != 0 || d || exsz <= 0) {
        snprintf(err, errn, "U 盘上这份 games/%s 没有 exefs.nsp，跑不起来。", id);
        return false;
    }
    snprintf(rf, sizeof(rf), "/games/%s/romfs.bin", id);
    if (usbmsc_stat(rf, &d, &rfsz) != 0 || d || rfsz <= 0) {
        snprintf(err, errn, "U 盘上这份 games/%s 没有 romfs.bin，跑不起来。", id);
        return false;
    }
    Host *H = &L->hs.list[L->host];
    if (!H->dir[0]) {
        snprintf(err, errn, "这个宿主没有说话的位置（没有目录），换一个宿主再试。");
        return false;
    }
    int ai = lib_active(L);
    Game *from = ai >= 0 ? &L->games[ai] : NULL;
    /* A game that is running in this host goes back to the card first, exactly
     * as it would for any other switch: its save into its slot, its files into
     * its own folder. Then this folder is free for the drive's copy. */
    int64_t room = vfs_free_space(VFS_SD);
    if (room > 0 && room < exsz + (64ll << 20)) {
        char s[32];
        fmt_bytes(exsz, s, sizeof(s));
        snprintf(err, errn, "卡上空间不够：要拷 %s 进宿主目录，还得留点余量。", s);
        return false;
    }
    /* Keep whatever the host was running safe before its folder is reused. */
    char backup[256] = "";
    if (ai >= 0) {
        if (L->play_user_has_save && !backup_save(L, backup, sizeof(backup), cb, err, errn)) return false;
        if (backup[0]) {
            char slot[260], tmp[300];
            slot_path(L, save_id(L, &L->games[ai], H), slot, sizeof(slot));
            snprintf(tmp, sizeof(tmp), "%s.new", slot);
            vfs_rmtree(VFS_SD, tmp);
            TreeStats st = {0};
            int64_t done = 0;
            tree_stats(VFS_SD, backup, &st);
            if (copy_tree(VFS_SD, backup, VFS_SD, tmp, st.bytes, &done, cb)) {
                vfs_rmtree(VFS_SD, slot);
                if (vfs_rename(VFS_SD, tmp, slot) != 0) app_log("ERROR usb play: %s left as %s", slot, tmp);
            } else app_log("ERROR usb play: %s could not be kept", backup);
        }
    }

    usbplay_clear(H->dir);
    if (!klfs_park_own(H->dir, true, err, errn)) return false;
    if (from && !from->builtin) {
        char gdir[170];
        snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, from->id);
        mkdirs(VFS_SD, gdir);
        static const char *FILES[] = {"exefs.nsp", "romfs.bin"};
        for (int i = 0; i < 2; i++) {
            char a[256], b[256];
            snprintf(a, sizeof(a), "%s/%s", H->dir, FILES[i]);
            snprintf(b, sizeof(b), "%s/%s", gdir, FILES[i]);
            if (vfs_rename(VFS_SD, a, b) != 0) {
                fail(err, errn, "把正在跑的这个游戏收回卡上");
                return false;
            }
        }
        app_log("usb play: %s is back on the card in %s", from->id, gdir);
    }
    mkdirs(VFS_SD, H->dir);
    char dst[220], p[240];
    snprintf(dst, sizeof(dst), "%s/exefs.nsp", H->dir);
    if (!copy_usb_file(ex, dst, exsz, cb, err, errn)) return false;

    char ini[420];
    /* usb_urb / usb_urbs: how much the fork's HEN asks the drive for in one
     * READ(10). Left out, it takes 4 KiB x 4 = 16 KiB a command, and a game
     * that streams its RomFS then runs at a few MiB/s. The driver takes any
     * of 4/8/16/32/64 KiB and 1 to 4 of them, so 64 KiB x 4 = 256 KiB is the
     * most one command can carry (and the window a read is served in). */
    snprintf(ini, sizeof(ini),
             "[romfs]\nimage = usb:/games/%s/romfs.bin\nreplace = 1\n"
             "usb_urb = %d\nusb_urbs = %d\n", id, USB_PLAY_URB, USB_PLAY_URBS);
    snprintf(p, sizeof(p), "%s/" NX2_INI, H->dir);
    if (!write_text(VFS_SD, p, ini)) {
        vfs_delete(VFS_SD, dst);
        snprintf(err, errn, "写不了 %s", p);
        return false;
    }
    snprintf(p, sizeof(p), "%s/" USBPLAY_MARK, H->dir);
    if (!write_text(VFS_SD, p, id)) {
        vfs_delete(VFS_SD, dst);
        snprintf(err, errn, "写不了 %s", p);
        return false;
    }

    char j[240];
    snprintf(j, sizeof(j), "from=%s\nto=%s\nusb=1\n", from ? from->id : "", id);
    write_text(VFS_SD, JOURNAL_INI, j);
    snprintf(H->active_id, sizeof(H->active_id), "%s", id);
    write_state(L, 0);
    vfs_delete(VFS_SD, JOURNAL_INI);
    host_dress(H, false);
    /* nx2.ini's replace = 1 does what romfs.replace would, and there is no
     * romfs.bin on the card for it to point at. */
    klfs_set_replace(H->dir, false);
    prune_backups(L, 30);
    app_log("usb play: %s prepared in %s, romfs stays on the drive (%lld B)", id, H->hex, (long long)rfsz);
    seedmtp_note("从U盘跑 %s：exefs %lld B 拷进 %s，nx2.ini 指向 usb:/games/%s/romfs.bin（%lld B）", id,
                 (long long)exsz, H->hex, id, (long long)rfsz);
    snprintf(g_usb_play_note, sizeof(g_usb_play_note), "上次准备：%s → %s", id, H->name);
    return true;
}

bool lib_switch(Library *L, int idx, ProgressFn cb, char *err, size_t errn) {
    const char *why = lib_switch_blocker(L, idx);
    if (why) { snprintf(err, errn, "%s", why); return false; }
    int ai = lib_active(L);
    Game *from = ai >= 0 ? &L->games[ai] : NULL, *to = &L->games[idx];
    Host *H = &L->hs.list[L->host];
    /* A game prepared to run off the drive left its code in this folder; it has
     * to go before another game's files are moved in, and its save has to be
     * put in its slot like any other game's. */
    char usb_prev[24];
    usbplay_prev(H->dir, usb_prev, sizeof(usb_prev));
    if (usb_prev[0]) usbplay_clear(H->dir);
    app_log("switch %s -> %s in %s (user %s)", from ? from->id : "-", to->id, H->hex, L->play_user_hex);
    char extra[120];
    if (lib_host_adds_settings(to, H, extra, sizeof(extra))) app_log("%s adds Nintendo's settings %s", H->hex, extra);
    L->switch_note[0] = 0;
    L->switch_backed_up = false;

    bool self = switch_own(L, idx);
    if (self && !to->builtin && to->compat.state == COMPAT_ST_APPLIED) {
        char e2[300];
        if (!lib_compat_revert(L, idx, e2, sizeof(e2))) {
            snprintf(err, errn, "SeedSwap 自带的任天堂补丁副本无法从该游戏移除：%s", e2);
            app_log("ERROR %s", err);
            return false;
        }
        app_log("%s: SeedSwap's copy of Nintendo's patches taken off (its own host patches it at launch)", to->id);
    }

    if (!to->builtin && !self) {
        char gdir[160], exefs[200];
        snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, to->id);
        snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", gdir);
        int changes = 0;
        char e2[300] = "";
        if (H->id >> 56 == 0x04) {
        } else if (!hosts_patch_check(exefs, gdir, H->id, &changes, cb, e2, sizeof(e2))) {
            app_log("host patch check: %s", e2);
            snprintf(L->switch_note, sizeof(L->switch_note), "%s", e2);
        } else if (changes) {
            snprintf(err, errn, "%s has Nintendo patches of its own that would change this game's code. Use another host "
                     "for it.", H->name);
            app_log("ERROR %s", err);
            return false;
        }
    }
    if (!to->builtin && !klfs_park_own(H->dir, true, err, errn)) return false;

    char backup[256] = "", slot_from[256], slot_to[256], tmp[300];
    if (self && !L->play_user_has_save) {
        app_log("%s has no save for the play user yet: nothing to back up", H->hex);
    } else {
        if (!backup_save(L, backup, sizeof(backup), cb, err, errn)) return false;
        L->switch_backed_up = true;
    }
    if (self) {
        app_log("switch within %s's own host: its save stays", H->hex);
    } else if (from || usb_prev[0]) {
        const char *sid = from ? save_id(L, from, H) : usb_prev;
        slot_path(L, sid, slot_from, sizeof(slot_from));
        snprintf(tmp, sizeof(tmp), "%s.new", slot_from);
        vfs_rmtree(VFS_SD, tmp);
        int64_t done = 0;
        TreeStats st = {0};
        tree_stats(VFS_SD, backup, &st);
        if (!copy_tree(VFS_SD, backup, VFS_SD, tmp, st.bytes, &done, cb)) { fail(err, errn, "保留退出游戏的存档"); return false; }
        vfs_rmtree(VFS_SD, slot_from);
        if (vfs_rename(VFS_SD, tmp, slot_from) != 0) { fail(err, errn, "保存退出游戏的存档"); return false; }
    }
    slot_path(L, save_id(L, to, H), slot_to, sizeof(slot_to));
    bool dir = false;
    bool has_slot = vfs_stat(VFS_SD, slot_to, &dir, NULL) == 0 && dir;
    if (!self && !restore_save(L, to, has_slot ? slot_to : NULL, cb, err, errn)) {
        char e2[160];
        restore_save(L, from, backup, cb, e2, sizeof(e2));
        return false;
    }

    char j[512];
    snprintf(j, sizeof(j), "from=%s\nto=%s\nbackup=%s\n", from ? from->id : "", to->id, backup);
    write_text(VFS_SD, JOURNAL_INI, j);
    static const char *FILES[] = {"exefs.nsp", "romfs.bin"};
    bool ok = true;
    if (from && !from->builtin) {
        char gdir[160];
        snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, from->id);
        mkdirs(VFS_SD, gdir);
        for (int i = 0; i < 2 && ok; i++) {
            char a[256], b[256];
            snprintf(a, sizeof(a), "%s/%s", H->dir, FILES[i]);
            snprintf(b, sizeof(b), "%s/%s", gdir, FILES[i]);
            ok = vfs_rename(VFS_SD, a, b) == 0;
        }
    }
    if (ok && !to->builtin) {
        mkdirs(VFS_SD, H->dir);
        for (int i = 0; i < 2 && ok; i++) {
            char a[256], b[256];
            snprintf(a, sizeof(a), "%s/%s/%s", GAMES_DIR, to->id, FILES[i]);
            snprintf(b, sizeof(b), "%s/%s", H->dir, FILES[i]);
            ok = vfs_rename(VFS_SD, a, b) == 0;
        }
    }
    if (!ok) { fail(err, errn, "移动游戏文件（已保留日志）"); return false; }
    snprintf(H->active_id, sizeof(H->active_id), "%s", to->id);
    write_state(L, 0);
    vfs_delete(VFS_SD, JOURNAL_INI);
    char klfs_note[200] = "";
    if (to->builtin) {
        host_undress(H);
    } else {
        char romfs[96];
        host_dress(H, self);
        snprintf(romfs, sizeof(romfs), "%s/romfs.bin", H->dir);
        int files = klfs_level() < 3 ? klfs_romfs_files(romfs) : 0;
        if (files > KLFS_FILES_WARN) {
            snprintf(klfs_note, sizeof(klfs_note), "此游戏有 %d 个文件，超出当前 kaiHEN 可承载上限。若它在缺少数据的情况下启动，需要更新的 kaiHEN。", files);
            app_log("%s: %d files in romfs.bin (this kaiHEN's LayeredFS may not hold them)", to->id, files);
        }
    }
    prune_backups(L, 30);
    app_log("switch done: %s is active in %s", to->id, H->hex);

    RegionTarget rtarget;
    bool region_on = lib_region_target(L, idx, &rtarget) && region_backup_exists(&rtarget);
    if (!to->builtin && !self && to->title_id && compat_patcher_present() && !region_on) {
        char gdir[160], e2[300] = "", exefs[96];
        CompatInfo info;
        snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, to->id);
        snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", H->dir);
        compat_load(exefs, gdir, &info);
        bool code_was_on = false;
        if ((info.state == COMPAT_ST_UNKNOWN || info.state == COMPAT_ST_PENDING) &&
            !mods_code_off(H->dir, gdir, &code_was_on, e2, sizeof(e2))) {
            snprintf(L->switch_note, sizeof(L->switch_note), "任天堂兼容补丁未应用：%s", e2);
        } else if (info.state == COMPAT_ST_UNKNOWN || info.state == COMPAT_ST_PENDING) {
            bool ran = compat_run(exefs, gdir, to->title_id, true, &info, cb, e2, sizeof(e2));
            char e3[300] = "";
            if (!mods_code_on(H->dir, gdir, to->title_id, e3, sizeof(e3)))
                app_log("ERROR mods: the code mods could not be put back after Nintendo's patches: %s", e3);
            if (ran) {
                if (info.state == COMPAT_ST_APPLIED)
                    snprintf(L->switch_note, sizeof(L->switch_note),
                             "已为其应用任天堂兼容补丁（%d 处指令%s）。", info.changes,
                             info.changes == 1 ? "" : "s");
            } else {
                snprintf(L->switch_note, sizeof(L->switch_note), "任天堂兼容补丁无法应用：%s", e2);
            }
        }
    }
    if (!to->builtin) record_folder_sizes(to, H->dir);
    if (klfs_note[0] && strlen(L->switch_note) + strlen(klfs_note) + 2 < sizeof(L->switch_note))
        snprintf(L->switch_note + strlen(L->switch_note), sizeof(L->switch_note) - strlen(L->switch_note), "%s%s",
                 L->switch_note[0] ? " " : "", klfs_note);
    return true;
}

bool lib_adopt_unknown(Library *L, int idx, char *err, size_t errn) {
    Game *g = &L->games[idx];
    if (!g->unknown || g->host < 0 || g->host >= L->hs.count) {
        snprintf(err, errn, "SeedSwap 已认识该游戏。");
        return false;
    }
    Host *h = &L->hs.list[g->host];
    uint64_t program = folder_program(h->dir);
    bool copy = false;
    for (int i = 0; i < L->count; i++)
        copy |= !L->games[i].unknown && !L->games[i].builtin && L->games[i].title_id == program;
    if (program == h->id && !copy) program = 0;
    char id[24] = "", gdir[160] = "", when[32];
    for (int n = 1; n < 100 && !id[0]; n++) {
        if (!program) snprintf(id, sizeof(id), "kept-%d", n);
        else if (n == 1) snprintf(id, sizeof(id), "%016llx", (unsigned long long)program);
        else snprintf(id, sizeof(id), "%016llx-%d", (unsigned long long)program, n);
        snprintf(gdir, sizeof(gdir), "%s/%s", GAMES_DIR, id);
        if (vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) id[0] = 0;
    }
    if (!id[0]) {
        snprintf(err, errn, "游戏库中已无可用名称。");
        return false;
    }
    plat_now(when, sizeof(when), false);
    const char *name = program ? lib_console_name(program) : "";
    for (int i = 0; i < L->count && program && !name[0]; i++)
        if (L->games[i].title_id == program && !L->games[i].unknown && lib_name_ok(L->games[i].name))
            name = L->games[i].name;
    char ini[800], tid[40] = "", p[200];
    if (program) snprintf(tid, sizeof(tid), "title_id=%016llx\n", (unsigned long long)program);
    snprintf(ini, sizeof(ini),
             "id=%s\nname=%s\n%sromfs_size=%lld\nexefs_size=%lld\nsource=%s's folder\nadded=%s\n"
             "notes=SeedSwap didn't know this game in %s's folder, so it was added as it was.\n",
             id, name, tid, (long long)g->romfs_size, (long long)g->exefs_size,
             h->name, when, h->name);
    snprintf(p, sizeof(p), "%s/game.ini", gdir);
    if (!mkdirs(VFS_SD, gdir) || !write_text(VFS_SD, p, ini)) {
        snprintf(err, errn, "%s 无法写入：%s", p, vfs_last_error());
        return false;
    }
    char was[24];
    snprintf(was, sizeof(was), "%s", h->active_id);
    snprintf(h->active_id, sizeof(h->active_id), "%s", id);
    if (!write_state(L, 0)) {
        snprintf(h->active_id, sizeof(h->active_id), "%s", was);
        snprintf(err, errn, "state.ini 无法写入：%s", vfs_last_error());
        return false;
    }
    app_log("host %s: the game in %s added to the library as %s (program %016llx)", h->hex, h->dir, id,
            (unsigned long long)program);
    return true;
}

uint64_t lib_unknown_program(const Library *L, int idx) {
    const Game *g = &L->games[idx];
    if (!g->unknown || g->host < 0 || g->host >= L->hs.count) return 0;
    return folder_program(L->hs.list[g->host].dir);
}

bool lib_link_unknown(Library *L, int idx, int gi, char *err, size_t errn) {
    Game *g = &L->games[idx];
    if (!g->unknown || g->host < 0 || g->host >= L->hs.count) {
        snprintf(err, errn, "SeedSwap 已认识该游戏。");
        return false;
    }
    if (gi < 0 || gi >= L->count || gi == idx || L->games[gi].builtin || L->games[gi].unknown) {
        snprintf(err, errn, "请在游戏库中选择一款游戏。");
        return false;
    }
    Game *x = &L->games[gi];
    Host *h = &L->hs.list[g->host];
    if (x->host >= 0) {
        snprintf(err, errn, "%s 当前是 %s 中的游戏。", x->name,
                 x->host < L->hs.count ? L->hs.list[x->host].name : "another host");
        return false;
    }
    char p[300], bdir[256], stamp[24];
    bool dir = false;
    slot_path(L, save_id(L, x, h), p, sizeof(p));
    if (L->play_user_set && vfs_stat(VFS_SD, p, &dir, NULL) == 0 && dir) {
        plat_now(stamp, sizeof(stamp), true);
        snprintf(bdir, sizeof(bdir), "%s/%s-%s-%.8s", BACKUPS_DIR, stamp, x->id, L->play_user_hex);
        if (!mkdirs(VFS_SD, BACKUPS_DIR) || vfs_rename(VFS_SD, p, bdir) != 0) {
            snprintf(err, errn, "%s 在库中的存档无法备份：%s", x->name, vfs_last_error());
            return false;
        }
        app_log("%s: its save in the library kept as backup %s", x->id, bdir);
    }
    static const char *const FILES[] = {"exefs.nsp", "romfs.bin"};
    for (int k = 0; x->parked && k < 2; k++) {
        snprintf(p, sizeof(p), "%s/%s/%s", GAMES_DIR, x->id, FILES[k]);
        if (vfs_stat(VFS_SD, p, &dir, NULL) == 0 && (dir ? vfs_rmtree(VFS_SD, p) : vfs_delete(VFS_SD, p)) != 0) {
            snprintf(err, errn, "SD:%s 无法删除：%s", p, vfs_last_error());
            app_log("ERROR link %s: %s", x->id, err);
            return false;
        }
    }
    if (x->parked) app_log("%s: its copy in the library deleted, the one in %s is the game now", x->id, h->dir);
    x->parked = false;
    char was[24], id[sizeof(x->id)];
    snprintf(was, sizeof(was), "%s", h->active_id);
    memcpy(id, x->id, sizeof(id));
    snprintf(h->active_id, sizeof(h->active_id), "%s", id);
    if (!write_state(L, 0)) {
        snprintf(h->active_id, sizeof(h->active_id), "%s", was);
        snprintf(err, errn, "state.ini 无法写入：%s", vfs_last_error());
        return false;
    }
    record_sizes(x, h->overlay_romfs, h->overlay_exefs);
    app_log("host %s: the game in %s linked to %s (%s), program %016llx", h->hex, h->dir, x->id, x->name,
            (unsigned long long)folder_program(h->dir));
    return true;
}

void lib_set_host(Library *L, int host) {
    if (host < 0 || host >= L->hs.count || (host == L->host && L->host_chosen)) return;
    L->host = host;
    L->host_chosen = true;
    write_state(L, 0);
    app_log("showing host %s (%s)", L->hs.list[host].hex, L->hs.list[host].name);
    lib_load(L);
}

int lib_host_candidates(const Library *L, AppEntry **out) {
    AppEntry *all = NULL;
    *out = NULL;
    int n = apps_list(&all), k = 0, cap = 0, mismatch = 0, unknown = 0, editions = 0;
    char left[200] = "", s2[200] = "";
    for (int i = 0; i < n; i++) {
        uint64_t id = all[i].id;
        unsigned ns = (unsigned)(id >> 56);
        if (hosts_find(&L->hs, id) >= 0 || (ns != 0x01 && ns != 0x04) || (id & 0xfff)) continue;
        if (L->hs.klfs_on && !klfs_serves(id)) continue;
        if (edition_in(all, n, id)) {
            editions++;
            continue;
        }
        if (ns == 0x04) {
            snprintf(s2 + strlen(s2), sizeof(s2) - strlen(s2), " %016llx=%d", (unsigned long long)id, all[i].platform);
        } else if (all[i].platform > 0) {
            if (mismatch++ < 8)
                snprintf(left + strlen(left), sizeof(left) - strlen(left), " %016llx", (unsigned long long)id);
            continue;
        } else if (all[i].platform < 0) {
            unknown++;
        }
        if (grow(out, &cap, k + 1, sizeof(AppEntry))) (*out)[k++] = all[i];
    }
    free(all);
    static bool logged;
    if (n >= 0 && !logged && (mismatch || unknown || s2[0] || editions)) {
        logged = true;
        app_log("host list: %d game(s) left out, ID and platform disagree%s%s; %d game(s) whose platform the console "
                "didn't say; %d Switch 2 Edition ID(s) left out; Switch 2 IDs (platform):%s", mismatch,
                mismatch ? ":" : "", left, unknown, editions, s2[0] ? s2 : " none");
    }
    return n < 0 ? -1 : k;
}

bool lib_host_add(Library *L, uint64_t id, const char *name, char *err, size_t errn) {
    char hex[17], path[96];
    if (hosts_find(&L->hs, id) >= 0) {
        snprintf(err, errn, "该游戏已是宿主。");
        return false;
    }
    if (!klfs_covers(id)) {
        snprintf(err, errn, "只有已安装的游戏才能作为宿主。");
        return false;
    }
    if (!L->hs.ini && (L->hs.list[0].user_save || L->hs.list[0].overlay_present)) klfs_hosts_add(SEEDSOW_TITLE);
    if (!klfs_hosts_add(id)) {
        snprintf(err, errn, "无法将宿主添加到 %s。", KLFS_HOSTS_INI);
        return false;
    }
    hosts_hex(id, hex);
    snprintf(path, sizeof(path), "%s/%s", HOSTS_DIR, hex);
    mkdirs(VFS_SD, path);
    if (name && name[0] && strcasecmp(name, hex)) {
        snprintf(path, sizeof(path), "%s/%s/host.ini", HOSTS_DIR, hex);
        char *ini = read_text(VFS_SD, path, 4096);
        ini_text_set(&ini, "name", name);
        if (ini) write_text(VFS_SD, path, ini);
        free(ini);
    }
    app_log("host added: %s (%s)", hex, name ? name : "");
    hosts_forget_asked(id);
    lib_load(L);
    int i = hosts_find(&L->hs, id);
    if (i >= 0) lib_set_host(L, i);
    return true;
}

bool lib_host_remove(Library *L, uint64_t id, char *err, size_t errn) {
    lib_load(L);
    int i = hosts_find(&L->hs, id);
    if (i < 0) return true;
    if (L->hs.list[i].overlay_present) {
        snprintf(err, errn, "A game is in %s. Switch that host back to itself first.", L->hs.list[i].name);
        return false;
    }
    if (!klfs_hosts_remove(id)) {
        snprintf(err, errn, "无法将宿主从 %s 移除。", KLFS_HOSTS_INI);
        return false;
    }
    app_log("host removed: %s (%s)", L->hs.list[i].hex, L->hs.list[i].name);
    hosts_forget_asked(id);
    lib_load(L);
    write_state(L, id);
    return true;
}

/* ---- the language a game is told it runs in --------------------------------
 * Kept outside the library folders, one file per title, so it survives the game
 * being moved to the drive and back and never shows up as a game of its own. */
static void lang_path(const char *id, char *out, size_t n) {
    char base[SS_PATH_MAX];
    snprintf(base, sizeof(base), "%s", GAMES_DIR);
    char *slash = strrchr(base, '/');
    if (slash) *slash = 0;
    snprintf(out, n, "%s/lang/%s.txt", base, id);
}

/* One console language code ("en-US", "zh-Hans"), or "" when the game follows
 * the console, which is what every game did before this existed. */
const char *lib_language(const char *id) {
    static char code[16];
    code[0] = 0;
    if (!id || strlen(id) != 16) return code;
    char p[SS_PATH_MAX + 32];
    lang_path(id, p, sizeof(p));
    char *t = read_text(VFS_SD, p, 64);
    if (!t) return code;
    size_t k = 0;
    while (k < 15 && t[k] && t[k] != '\n' && t[k] != '\r' && t[k] != ' ') {
        code[k] = t[k];
        k++;
    }
    code[k] = 0;
    free(t);
    return code;
}

bool lib_set_language(const char *id, const char *code) {
    if (!id || strlen(id) != 16) return false;
    char p[SS_PATH_MAX + 32], dir[SS_PATH_MAX + 32];
    lang_path(id, p, sizeof(p));
    snprintf(dir, sizeof(dir), "%s", p);
    char *slash = strrchr(dir, '/');
    if (!slash) return false;
    *slash = 0;
    if (!code || !code[0]) {
        bool d = false;
        if (vfs_stat(VFS_SD, p, &d, NULL) == 0) vfs_delete(VFS_SD, p);
        return true;
    }
    if (!mkdirs(VFS_SD, dir)) return false;
    char text[24];
    snprintf(text, sizeof(text), "%s\n", code);
    return write_text(VFS_SD, p, text);
}

/* Re-write the stand-in of the folder the game is running in, so a language
 * picked now is in place before the game is started again. */
bool lib_apply_language(Library *L, const char *id) {
    if (!L || !id || strlen(id) != 16) return false;
    Host *H = &L->hs.list[L->host];
    if (!H->klfs || strcmp(H->active_id, id)) return true; /* not dressed yet */
    host_dress(H, false);
    return true;
}

