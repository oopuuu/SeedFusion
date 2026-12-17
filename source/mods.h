// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

typedef struct {
    char name[64];
    char root[256];
    int romfs_files;
    int64_t romfs_bytes;
    int modules;
    int patches;
    uint32_t fingerprint;
    bool on;
    bool applied;
    char problem[160];
} ModInfo;

typedef struct {
    ModInfo *mods;
    int count, cap;
    int applied;
    bool pending;
    bool partial;
} ModSet;

typedef struct {
    int replaced, added;
    int64_t bytes;
    int modules;
    int patches, unmatched;
    char note[300];
} ModResult;

int mods_scan(uint64_t title_id, const char *game_dir, ModSet *out);
void mods_set_free(ModSet *set);
bool mods_set_copy(ModSet *dst, const ModSet *src);
bool mods_set_on(const char *game_dir, const char *name, bool on);
void mods_update_pending(ModSet *set);
bool mods_apply(const char *folder, const char *game_dir, uint64_t title_id, const ModSet *set, ProgressFn cb,
                ModResult *res, char *err, size_t errn);
bool mods_remove(const char *folder, const char *game_dir, char *err, size_t errn);
bool mods_built_in(const char *game_dir);
bool mods_code_off(const char *folder, const char *game_dir, bool *was_on, char *err, size_t errn);
bool mods_code_on(const char *folder, const char *game_dir, uint64_t title_id, char *err, size_t errn);
bool mods_suspend(const char *folder, const char *game_dir, char **names, char *err, size_t errn);
bool mods_resume(const char *folder, const char *game_dir, uint64_t title_id, const char *names, ProgressFn cb,
                 char *err, size_t errn);
void mods_forget(const char *game_dir);

bool mods_kaihen_apply(const char *dir, const char *rec_dir, uint64_t title_id, const ModSet *set, ProgressFn cb,
                       ModResult *res, char *err, size_t errn);
bool mods_kaihen_remove(const char *rec_dir, uint64_t title_id, char *err, size_t errn);

typedef struct {
    uint32_t offset;
    uint32_t size;
    const uint8_t *data;
    uint8_t fill;
} IpsRecord;

typedef struct {
    IpsRecord *rec;
    int count, cap;
    uint8_t *store;
    uint8_t build_id[32];
    bool have_id;
} IpsPatch;

bool ips_parse(const uint8_t *d, size_t n, IpsPatch *out, char *err, size_t errn);
bool pchtxt_parse(const char *text, size_t n, IpsPatch *out, char *err, size_t errn);
void ips_free(IpsPatch *p);
