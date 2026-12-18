// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "platform.h"

#define OVERLAY_DIR "/ns2jb-modloader/contents/0100ee5021c9e000"

#define SS_ROOT_OLD "/seedswap"
#define SS_ROOT_NEW "/switch/seedswap"
#define SS_CONFIG_NEW "/config/seedswap"
#define SS_PATH_MAX 64
extern char SS_ROOT[SS_PATH_MAX], SS_CONFIG[SS_PATH_MAX];
extern char NSP_DIR[SS_PATH_MAX], HOME_DIR[SS_PATH_MAX], HOSTS_DIR[SS_PATH_MAX], MODS_DIR[SS_PATH_MAX], CHEATS_DIR[SS_PATH_MAX],
    NUPKG_DIR[SS_PATH_MAX], KLFS_HOSTS_INI[SS_PATH_MAX], COMPAT_PATCHER[SS_PATH_MAX], COMPAT_PATCHER_TRY[SS_PATH_MAX],
    LEGACY_HOST_NPDM[SS_PATH_MAX], CONFIG_INI[SS_PATH_MAX], LOG_PATH[SS_PATH_MAX], GAMES_DIR[SS_PATH_MAX],
    SAVES_DIR[SS_PATH_MAX], BACKUPS_DIR[SS_PATH_MAX], SYSTEM_DIR[SS_PATH_MAX], STATE_INI[SS_PATH_MAX],
    JOURNAL_INI[SS_PATH_MAX];
void ss_paths_init(void);
void ss_paths_set(const char *root, const char *config);

typedef bool (*ProgressFn)(float frac, const char *text);

bool ini_get(const char *text, const char *key, char *out, size_t n);
char *ini_dup(const char *text, const char *key);
void ini_text_set(char **text, const char *key, const char *value);
int64_t ini_get_i64(const char *text, const char *key, int64_t def);

char *read_text(VfsRoot r, const char *path, size_t max);
bool write_text(VfsRoot r, const char *path, const char *text);
bool read_blob(VfsRoot r, const char *path, size_t max, void **out, size_t *len);

char *keys_read(const char *keys_path);
const char *title_keys_path(void);

void app_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *app_log_tail(void);
/* Also lands in the run log (the file that survives on the card as
 * switch/seedswap runlog.txt), which is what gets sent along with a bug report. */
void seedmtp_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void uid_hex(const Uid *u, char out[33]);
bool uid_parse(const char *hex, Uid *u);
void fmt_bytes(int64_t n, char *out, size_t sz);
bool mkdirs(VfsRoot r, const char *path);
bool grow(void *list, int *cap, int need, size_t size);

typedef struct { int files, dirs; int64_t bytes; } TreeStats;
bool tree_stats(VfsRoot r, const char *path, TreeStats *st);
bool copy_tree(VfsRoot sr, const char *src, VfsRoot dr, const char *dst, int64_t total, int64_t *done, ProgressFn cb);
bool clear_dir(VfsRoot r, const char *path);
bool copy_tree_commit(VfsRoot sr, const char *src, VfsRoot dr, const char *dst, int64_t total, int64_t *done,
                      ProgressFn cb, int64_t budget, int (*commit)(void));
bool tree_save_room(VfsRoot r, const char *path, int64_t *blocks, int64_t *largest);
