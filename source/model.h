// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "compat_game.h"
#include "dlc_game.h"
#include "gfx.h"
#include "hosts.h"
#include "mods.h"
#include "region.h"
#include "util.h"

#define SEEDSOW_ID "seedsow"
#define HOST_ID_PREFIX "host-"

typedef struct {
    char id[24], name[128], publisher[96], version[32], status[24], notes[320], source[200], added[32];
    char prev_version[32];
    int64_t version_code;
    uint64_t title_id;
    int64_t romfs_size, exefs_size;
    bool active, parked, builtin, unknown;
    int host;
    Image icon_small, icon_big;
    bool slot;
    TreeStats slot_stats;
    CompatInfo compat;
    char *dlc;
    char dlc_names[DLC_NAMES_TEXT];
    uint64_t compat_words[4];
    bool has_compat_words;
    bool dlc_removable;
    int64_t save_need, journal_need;
} Game;

typedef struct { char dir[128], when[32], game[24]; TreeStats st; } Backup;

typedef struct {
    Game *games;
    int count, cap;
    Backup *backups;
    int backup_count, backup_cap;
    HostSet hs;
    int host;
    bool host_chosen;
    char active_id[24];
    bool overlay_present;
    int64_t overlay_romfs, overlay_exefs;
    bool old_loader;
    bool old_loader_gone;
    bool journal_pending;
    int64_t sd_free;
    Uid play_user;
    char play_user_hex[33], play_user_name[64];
    bool play_user_set;
    bool play_user_has_save, current_save_ok;
    TreeStats current_save;
    bool patcher_present;
    char switch_note[240];
    bool switch_backed_up;
} Library;

typedef enum {
    VER_UNKNOWN,
    VER_NEWER,
    VER_SAME,
    VER_OLDER,
} VersionRelation;
int64_t version_code_from_text(const char *text);
VersionRelation lib_version_relation(const Game *g, int64_t candidate);

void lib_load(Library *L);
const char *lib_klfs_off(const Library *L);
const char *lib_cleanup_note(void);
void lib_cleanup_note_clear(void);
const char *lib_kaihen_text(void);
const Host *lib_host(const Library *L);
void lib_set_host(Library *L, int host);
bool lib_host_served(const Library *L, const Host *h);
const Host *lib_game_host(const Library *L, const Game *g);
bool lib_game_files(const Library *L, int idx, char *exefs, size_t en, char *romfs, size_t rn);
int lib_host_candidates(const Library *L, AppEntry **out);
bool lib_host_add(Library *L, uint64_t id, const char *name, char *err, size_t errn);
bool lib_host_remove(Library *L, uint64_t id, char *err, size_t errn);
const char *lib_move_blocker(const Library *L, int idx);
bool lib_host_adds_settings(const Game *g, const Host *H, char *desc, size_t n);
bool lib_move(Library *L, int idx, ProgressFn cb, char *err, size_t errn);
void lib_free(Library *L);
int lib_active(const Library *L);
const char *lib_switch_blocker(const Library *L, int idx);
bool lib_host_unguarded(const Library *L);
bool lib_switch(Library *L, int idx, ProgressFn cb, char *err, size_t errn);
/* Prepare a game that lives on the drive so it runs from there: only its code
 * is copied to the card, its RomFS is read off the drive by kaiHEN's nx2 fork
 * (the drive is never written to). */
bool lib_switch_usb(Library *L, const char *id, ProgressFn cb, char *err, size_t errn);
/* True when the host's folder holds a game prepared by lib_switch_usb. */
bool lib_usb_playing(const char *dir);
const char *lib_usb_play_note(void);
/* Puts the fast USB read keys into nx2.ini files written by versions up to
 * 1.16.8 (a title started from the home screen never comes back through this
 * app, so its folder would keep the 16 KiB reads for ever). Returns how many
 * were rewritten. */
int usbplay_repair_inis(void);
/* The console language a game is to run in ("en-US", "zh-Hans"), kept beside it
 * in the library; "" when it follows the console, which is the default. */
const char *lib_language(const char *id);
bool lib_set_language(const char *id, const char *code);
bool lib_apply_language(Library *L, const char *id);
bool lib_adopt_unknown(Library *L, int idx, char *err, size_t errn);
uint64_t lib_unknown_program(const Library *L, int idx);
bool lib_link_unknown(Library *L, int idx, int gi, char *err, size_t errn);
bool saves_backup_now(Library *L, const char *why, ProgressFn cb, char *err, size_t errn);
bool saves_restore(Library *L, int backup, ProgressFn cb, char *err, size_t errn);
bool uid_protected(const Uid *u);
bool lib_compat_wanted(const Library *L, int idx);
bool lib_compat(Library *L, int idx, bool apply, ProgressFn cb, char *err, size_t errn);
bool lib_compat_revert(Library *L, int idx, char *err, size_t errn);
const char *lib_dlc_blocker(const Library *L, int idx);
bool lib_dlc_built_in(const Game *g, uint64_t dlc_title_id);
bool lib_dlc_add(Library *L, int idx, const char *nsp_path, const char *keys_path, const char *const *siblings,
                 int nsiblings, ProgressFn cb, DlcResult *res, char *err, size_t errn);
bool lib_dlc_add_many(Library *L, int idx, const char *const *nsp_paths, int npaths, const char *keys_path,
                      const char *const *siblings, int nsiblings, ProgressFn cb, DlcResult *res, char *err, size_t errn);
bool lib_dlc_remove(Library *L, int idx, char *err, size_t errn);
const char *lib_delete_blocker(const Library *L, int idx);
void lib_delete_sizes(const Library *L, int idx, int64_t *game_bytes, int64_t *save_bytes);
bool lib_delete(Library *L, int idx, bool saves, char *err, size_t errn);
int lib_mods_scan(const Library *L, int idx, ModSet *out);
const char *lib_mods_blocker(const Library *L, int idx);
bool lib_mods_set_on(Library *L, int idx, const char *name, bool on);
bool lib_mods_cheat_save(Library *L, int idx, const char *name, const bool *sel, int n);
bool lib_mods_apply(Library *L, int idx, const ModSet *set, ProgressFn cb, ModResult *res, char *err, size_t errn);
bool lib_region_available(const Library *L, int idx);
bool lib_region_on(const Library *L, int idx);
bool lib_region_target(const Library *L, int idx, RegionTarget *out);
const char *lib_region_blocker(const Library *L, int idx);
void lib_region_changed(Library *L, int idx);
void lib_usbplay_sync_staged(Library *L, const char *id, const char *src_path, VfsRoot src_root);
typedef struct {
    uint64_t id;
    char name[64], dir[64], rec[64];
} KaihenTitle;
int lib_kaihen_titles(const Library *L, KaihenTitle **out);
const char *lib_console_name(uint64_t id);
bool lib_is_edition(uint64_t id);
void lib_log_error_reports(void);
bool lib_name_ok(const char *name);
const char *lib_kaihen_blocker(const Library *L, const KaihenTitle *t);
bool lib_self_hosted(const Library *L, const Game *g);
