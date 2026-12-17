// SPDX-License-Identifier: GPL-2.0-only
#include "users.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stb_cfg.h"

#define CONFIG CONFIG_INI

static char g_exploit[400];
static char g_ns2jb[400];
static char g_kept[400];

static const char *const CHAIN_FILES[] = {"exploita2.lua", "exploitb2.lua", "s2_kh_ro.lua", "s2_kaihen.lua", "s2_main.lua",
                                          "inject.iet", "inject.lua"};

static bool config_set(const char *key, const char *value);

static bool listed(const char *list, const char *hex) {
    for (const char *p = list; (p = strstr(p, hex)); p += 32)
        if ((p == list || p[-1] == ',' || p[-1] == ' ') && (p[32] == 0 || p[32] == ',' || p[32] == ' ')) return true;
    return false;
}

static void lower(char *s) {
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32);
}

static const char *refusal(const char *hex) {
    if (listed(g_exploit, hex)) return "it has the exploit save (config.ini exploit_user)";
    if (listed(g_kept, hex)) return "it is kept out (config.ini protected_users)";
    return NULL;
}

static bool contains_ci(const char *s, size_t n, const char *needle) {
    size_t k = strlen(needle);
    for (size_t i = 0; i + k <= n; i++) {
        size_t j = 0;
        while (j < k && tolower((unsigned char)s[i + j]) == needle[j]) j++;
        if (j == k) return true;
    }
    return false;
}

bool users_is_ns2jb_bootstrap(const char *path, const uint8_t *d, size_t n, void *ctx) {
    (void)ctx;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (base[0] != 'T' || n < 0x70 + 20) return false;
    uint32_t len = (uint32_t)d[8] | (uint32_t)d[9] << 8 | (uint32_t)d[10] << 16 | (uint32_t)d[11] << 24;
    if (!len || len > n - 0x70) return false;
    char *text;
    int tn = 0;
    if (d[4] | d[5]) text = stbi_zlib_decode_malloc((const char *)d + 0x70, (int)len, &tn);
    else if ((text = malloc(len))) { memcpy(text, d + 0x70, len); tn = (int)len; }
    if (!text) return false;
    bool hit = tn > 0 && (contains_ci(text, (size_t)tn, "dist boot ready") ||
                          contains_ci(text, (size_t)tn, "smilebasic 4.4.9 bootstrap"));
    free(text);
    return hit;
}

static bool starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static bool exploit_like(const char *path, const uint8_t *d, size_t n, void *ctx) {
    (void)d, (void)n, (void)ctx;
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    size_t k = strlen(b);
    return (k > 4 && !strcmp(b + k - 4, ".iet")) || starts(b, "exploit") || starts(b, "inject") || starts(b, "s2_") ||
           starts(b, "b_s2_") || starts(b, "n_s2_") || starts(b, "ax_") || !strcmp(b, "core.lua") ||
           !strcmp(b, "http.lua") || !strcmp(b, "proggy.ttf");
}

static void add_user(char *list, size_t n, const char *h) {
    if (!listed(list, h) && strlen(list) + 34 < n) snprintf(list + strlen(list), n - strlen(list), "%s%s", list[0] ? "," : "", h);
}

static void find_exploit(void) {
    static bool done;
    if (done) return;
    done = true;
    static const struct {
        uint64_t id;
        const char *name;
        bool ns2jb;
    } TITLES[] = {{SEEDSOW_TITLE, "Seedsow", false}, {SEEDSOW_DEMO_TITLE, "Seedsow demo", false},
                  {SMILEBASIC_TITLE, "SmileBASIC 4", true}, {SMILEBASIC_DEMO_TITLE, "SmileBASIC 4 demo", true}};
    char found[400] = "", unsure[400] = "";
    int checked = 0, unreadable = 0, sb4 = 0;
    bool listing_failed = false;
    for (size_t t = 0; t < sizeof(TITLES) / sizeof(*TITLES); t++) {
        Uid users[USERS_MAX];
        int n = save_list_users_of(TITLES[t].id, users, USERS_MAX);
        if (n < 0) listing_failed = true;
        for (int i = 0; i < n; i++) {
            char h[33], file[160];
            uid_hex(&users[i], h);
            checked++;
            if (TITLES[t].ns2jb) sb4++;
            int r = TITLES[t].ns2jb
                        ? save_check_files(TITLES[t].id, &users[i], "/f", 1, 64 * 1024, users_is_ns2jb_bootstrap, NULL, file,
                                           sizeof(file))
                        : save_find_files(TITLES[t].id, &users[i], CHAIN_FILES,
                                          (int)(sizeof(CHAIN_FILES) / sizeof(*CHAIN_FILES)), file, sizeof(file));
            if (r < 0) {
                unreadable++;
                add_user(unsure, sizeof(unsure), h);
                app_log("exploit check: %s's %s save couldn't be opened: %s", h, TITLES[t].name, vfs_last_error());
            } else if (r == 1) {
                if (TITLES[t].ns2jb) add_user(g_ns2jb, sizeof(g_ns2jb), h);
                if (!listed(g_exploit, h))
                    app_log("exploit check: %s's %s save has %s, so it is never the play user", h, TITLES[t].name, file);
                add_user(found, sizeof(found), h);
            } else if (!TITLES[t].ns2jb && listed(g_exploit, h)) {
                int b = save_check_files(TITLES[t].id, &users[i], "/", 2, 1u << 20, exploit_like, NULL, file, sizeof(file));
                if (b) add_user(unsure, sizeof(unsure), h);
                if (b > 0) app_log("exploit check: %s's %s save has %s, so it stays in exploit_user", h, TITLES[t].name, file);
                else if (b < 0) app_log("exploit check: %s's %s save couldn't be opened: %s", h, TITLES[t].name, vfs_last_error());
            }
        }
    }
    char list[400] = "", copy[400];
    snprintf(copy, sizeof(copy), "%s", g_exploit);
    for (char *tok = strtok(copy, ", "); tok; tok = strtok(NULL, ", ")) {
        if (listing_failed || listed(found, tok) || listed(unsure, tok)) add_user(list, sizeof(list), tok);
        else app_log("exploit check: %s's saves no longer have the exploit's files, so it can play again", tok);
    }
    for (char *tok = strtok(found, ","); tok; tok = strtok(NULL, ",")) add_user(list, sizeof(list), tok);
    if (!strcmp(list, g_exploit)) {
        if (!list[0])
            app_log("exploit check: no Seedsow %s has the exploit's files (%d checked, %d couldn't be opened)",
                    sb4 ? "or SmileBASIC 4 save" : "save", checked, unreadable);
        return;
    }
    snprintf(g_exploit, sizeof(g_exploit), "%s", list);
    if (config_set("exploit_user", list[0] ? list : NULL)) app_log("config.ini: exploit_user=%s", list);
    else app_log("ERROR config.ini exploit_user not written: %s", vfs_last_error());
}

bool users_ns2jb_route(void) {
    if (!g_ns2jb[0]) return false;
    char copy[400];
    snprintf(copy, sizeof(copy), "%s", g_exploit);
    for (char *tok = strtok(copy, ", "); tok; tok = strtok(NULL, ", "))
        if (!listed(g_ns2jb, tok)) return false;
    return true;
}

bool users_protected(const Uid *u) {
    char h[33];
    uid_hex(u, h);
    return refusal(h) != NULL;
}

bool users_exploit_unknown(void) { return !g_exploit[0]; }

static bool user_label(const Uid *u, const char *hex, char *out, size_t n) {
    if (user_name(u, out, n)) return true;
    snprintf(out, n, "User %.8s", hex);
    return false;
}

void users_load(Library *L) {
    char *cfg = read_text(VFS_SD, CONFIG, 4096);
    char user[48] = {0};
    g_kept[0] = g_exploit[0] = 0;
    if (cfg) {
        ini_get(cfg, "protected_users", g_kept, sizeof(g_kept));
        lower(g_kept);
        if (ini_get(cfg, "exploit_user", g_exploit, sizeof(g_exploit)) && strlen(g_exploit) < 32) g_exploit[0] = 0;
        lower(g_exploit);
    }
    find_exploit();

    L->play_user_set = false;
    Uid u;
    if (cfg && ini_get(cfg, "play_user", user, sizeof(user)) && user[0] && uid_parse(user, &u)) {
        char h[33];
        uid_hex(&u, h);
        const char *why = refusal(h);
        if (why) {
            app_log("play user %s (config.ini) not used: %s", h, why);
        } else {
            L->play_user = u;
            L->play_user_set = true;
        }
    }
    free(cfg);
    if (L->play_user_set) {
        uid_hex(&L->play_user, L->play_user_hex);
        user_label(&L->play_user, L->play_user_hex, L->play_user_name, sizeof(L->play_user_name));
        save_allow_only(&L->play_user);
    } else {
        memset(&L->play_user, 0, sizeof(L->play_user));
        L->play_user_hex[0] = 0;
        snprintf(L->play_user_name, sizeof(L->play_user_name), "the play user (not chosen yet)");
        save_allow_only(NULL);
    }
}

int users_rows(const Library *L, UserRow *out, int max) {
    Uid users[USERS_MAX], all[USERS_MAX];
    int n = save_list_users(users, USERS_MAX), k = 0, with_save = n < 0 ? 0 : n;
    if (n < 0) n = 0;
    int na = user_list_all(all, USERS_MAX);
    for (int a = 0; a < na && n < USERS_MAX; a++) {
        bool seen = false;
        for (int i = 0; i < n && !seen; i++) seen = !memcmp(users[i].b, all[a].b, 16);
        if (!seen) users[n++] = all[a];
    }
    for (int i = 0; i < n && k < max; i++) {
        UserRow *r = &out[k++];
        memset(r, 0, sizeof(*r));
        r->no_save = i >= with_save;
        r->uid = users[i];
        uid_hex(&r->uid, r->hex);
        user_label(&r->uid, r->hex, r->name, sizeof(r->name));
        r->exploit = listed(g_exploit, r->hex);
        r->kept_out = listed(g_kept, r->hex);
        r->play = L->play_user_set && !memcmp(L->play_user.b, r->uid.b, 16);
    }
    return k;
}

const char *users_change_blocker(const Library *L, const UserRow *row) {
    static char why[400];
    if (row->play) return "已是当前游玩用户。";
    if (row->exploit && listed(g_ns2jb, row->hex))
        return "该用户在 SmileBASIC 4 中带有 ns2jb 引导，不能作为游玩用户。";
    if (row->exploit) return "该用户持有漏洞存档，无法使用其存档。";
    if (row->kept_out) return "该用户已被排除。按 Y 允许。";
    if (L->journal_pending) return "上次切换未完成，请先查看 runlog。";
    for (int i = 0; L->play_user_set && i < L->count; i++) {
        const Game *g = &L->games[i];
        const Host *h = lib_game_host(L, g);
        if (g->builtin || !h) continue;
        snprintf(why, sizeof(why), "%s 在 %s 中，其存档位于 %s。请先把 %s 切回自身。", g->name, h->name,
                 L->play_user_name, h->name);
        return why;
    }
    return NULL;
}

static bool config_set(const char *key, const char *value) {
    char *t = read_text(VFS_SD, CONFIG, 4096);
    const char *src = t ? t : "";
    size_t kl = strlen(key), cap = strlen(src) + (value ? strlen(value) : 0) + kl + 8;
    char *out = malloc(cap), *o = out;
    if (!out) { free(t); return false; }
    bool done = false;
    for (const char *line = src; *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        const char *k = line;
        while (k < line + len && (*k == ' ' || *k == '\t')) k++;
        bool match = (size_t)(line + len - k) > kl && !strncmp(k, key, kl) && (k[kl] == '=' || k[kl] == ' ');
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
    mkdirs(VFS_SD, SS_CONFIG);
    bool ok = write_text(VFS_SD, CONFIG, out);
    free(out);
    free(t);
    return ok;
}

bool users_set_play(Library *L, const UserRow *row, char *err, size_t errn) {
    const char *why = users_change_blocker(L, row);
    if (why) {
        snprintf(err, errn, "%s", why);
        return false;
    }
    if (!config_set("play_user", row->hex)) {
        snprintf(err, errn, "SD:%s 写入失败：%s", CONFIG, vfs_last_error());
        return false;
    }
    app_log("play user: %s (%s), was %s", row->hex, row->name, L->play_user_set ? L->play_user_hex : "none");
    return true;
}

bool users_toggle_kept_out(Library *L, const UserRow *row, char *err, size_t errn) {
    (void)L;
    if (row->exploit) {
        snprintf(err, errn, "该用户始终被排除。");
        return false;
    }
    if (row->play) {
        snprintf(err, errn, "这是游玩用户，请先选择其他用户。");
        return false;
    }
    char list[400] = "";
    if (row->kept_out) {
        char copy[400];
        snprintf(copy, sizeof(copy), "%s", g_kept);
        for (char *tok = strtok(copy, ", "); tok; tok = strtok(NULL, ", "))
            if (strcmp(tok, row->hex))
                snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", list[0] ? "," : "", tok);
    } else {
        if (strlen(g_kept) + 34 >= sizeof(list)) {
            snprintf(err, errn, "已被排除的用户过多。");
            return false;
        }
        snprintf(list, sizeof(list), "%s%s%s", g_kept, g_kept[0] ? "," : "", row->hex);
    }
    if (!config_set("protected_users", list[0] ? list : NULL)) {
        snprintf(err, errn, "SD:%s 写入失败：%s", CONFIG, vfs_last_error());
        return false;
    }
    app_log("%s %s (%s)", row->kept_out ? "let in again:" : "kept out:", row->hex, row->name);
    return true;
}
