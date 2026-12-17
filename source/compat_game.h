// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "util.h"

#define COMPAT_ORIGINAL "exefs-nocompat.nsp"

typedef enum {
    COMPAT_ST_UNKNOWN,
    COMPAT_ST_NO_PATCHER,
    COMPAT_ST_NONE,
    COMPAT_ST_PENDING,
    COMPAT_ST_APPLIED,
    COMPAT_ST_FAILED,
} CompatState;

typedef struct {
    CompatState state;
    int changes;
    int width;
    char version[16];
    char note[200];
    bool have_original;
} CompatInfo;

bool compat_patcher_present(void);
bool compat_ensure_patcher(bool at_start, char *err, size_t errn);
void compat_watch_begin(ProgressFn cb, float from, float to);
void compat_watch_end(void);
void compat_load(const char *exefs_path, const char *game_dir, CompatInfo *out);
bool compat_run(const char *exefs_path, const char *game_dir, uint64_t program_id, bool apply, CompatInfo *out,
                ProgressFn cb, char *err, size_t errn);
bool compat_image_key(const char *exefs_path, char out[17]);
bool compat_rekey(const char *game_dir, const char *old_key, const char *new_key);
bool compat_revert(const char *exefs_path, const char *game_dir, CompatInfo *out, char *err, size_t errn);
