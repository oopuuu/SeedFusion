// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "util.h"

#define HOME_OLD_CODEINFO_DIR "/ns2jb-modloader/codeinfo"
#define HOME_ICON_MAX 0x20000

typedef struct {
    uint64_t app_id;
    uint32_t version;
    char name[128];
    char display_version[32];
    int contents;
    int64_t bytes;
    int converted;
    int code_infos;
    bool complete;
    char signer[64];
    int icon;
    HomeWhere where;
    bool files_sd;
    int dlc;
} HomeInstall;

typedef enum {
    HOME_FILES_DUMP,
    HOME_FILES_STUB,
    HOME_FILES_LIBRARY,
} HomeFiles;

struct HomePrebuild;

typedef struct {
    HomeWhere where;
    HomeFiles files;
    bool stub_package;
    const char *exefs, *romfs;
    uint32_t store_languages;
    struct HomePrebuild *prebuild;
} HomeTarget;

#define HOME_SPARE (64 << 20)

bool home_where_ready(HomeWhere where, int64_t *free_bytes, char *err, size_t errn);
const char *home_where_name(HomeWhere where);
bool home_check(const char *base_path, const char *update_path, const char *keys_path, const HomeTarget *t,
                HomeInstall *out, char *err, size_t errn);
bool home_install(const char *base_path, const char *update_path, const char *keys_path, const HomeTarget *t,
                  const uint8_t *icon, size_t icon_n, ProgressFn cb, HomeInstall *out, char *err, size_t errn);
int home_set_icon(uint64_t app, const char *keys_path, const uint8_t *icon, size_t icon_n, char *err, size_t errn);
typedef struct {
    int64_t bytes;
    int left_out;
    uint32_t needs;
} HomeDlcInfo;
int home_dlc_add(uint64_t app, const char *const *paths, int npaths, const char *keys_path, bool check_only,
                 ProgressFn cb, HomeDlcInfo *info, char *err, size_t errn);
bool home_dlc_has(uint64_t app, uint64_t dlc);
int home_list(HomeInstall **out, int *cap);
void home_adopt(void);
bool home_old_codeinfo_needed(void);
bool home_is_ours(uint64_t app);
bool home_remove(uint64_t app, char *err, size_t errn);
bool home_move(uint64_t app, HomeWhere to, ProgressFn cb, HomeInstall *out, char *err, size_t errn);
bool home_move_full(uint64_t app, HomeWhere to, const char *exefs, const char *romfs, const char *keys_path,
                    bool force, ProgressFn cb, HomeInstall *out, char *err, size_t errn);
bool home_repair_record(uint64_t app, char *err, size_t errn);
bool home_hide_update(uint64_t app, uint32_t version, char *err, size_t errn);
int home_show_updates(char *err, size_t errn);
bool home_updates_hidden(void);
