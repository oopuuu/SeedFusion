// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "util.h"
#include "aoc.h"
#include "nup.h"

#define DLC_KEPT_IMAGE "exefs-nodlc.nsp"
#define GAME_INI_MAX (1 << 20)
#define DLC_NAMES_TEXT 2048

typedef struct {
    char title_id[17];
    char name[96];
    int index;
    uint32_t version, required_version;
    int64_t tail_bytes;
    int changed;
    char mount_name[32];
    bool first;
    char warning[420];
    int added;
    char skipped[700];
} DlcResult;

typedef bool (*DlcStreamFn)(const RomfsPlan *plan, const RomfsNewFile *files, int count, VfsFile *romfs, void *user,
                            char *err, size_t errn);

const char *dlc_known_name(uint64_t title_id);
bool dlc_for_game(uint64_t dlc_app_id, uint64_t game_id);
bool dlc_same_id(uint64_t a, uint64_t b, uint64_t game_id);
bool dlc_add(const char *nsp_path, const char *keys_path, const char *folder, const char *game_dir, uint64_t program_id,
             int64_t version_code, const char *const *siblings, int nsiblings, ProgressFn cb, DlcResult *out, char *err,
             size_t errn);
bool dlc_add_many(const char *const *nsp_paths, int npaths, const char *keys_path, const char *folder,
                  const char *game_dir, uint64_t program_id, int64_t version_code, const char *const *siblings,
                  int nsiblings, ProgressFn cb, DlcResult *out, char *err, size_t errn);
bool dlc_add_many_stream(const char *const *nsp_paths, int npaths, const char *keys_path, const char *folder,
                         const char *game_dir, uint64_t program_id, int64_t version_code, const char *const *siblings,
                         int nsiblings, ProgressFn cb, Nup *stream_nup, DlcStreamFn stream_fn, void *stream_user,
                         DlcResult *out, char *err, size_t errn);
bool dlc_patch_exefs_only(const char *exefs_path, const int *indices, int count,
                          ProgressFn cb, char *err, size_t errn);
bool dlc_remove(const char *folder, const char *game_dir, char *err, size_t errn);
bool dlc_none(const char *folder, const char *game_dir, bool *done, char *err, size_t errn);
