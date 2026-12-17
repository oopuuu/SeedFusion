// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "klfs.h"
#include "util.h"

#define LEGACY_HOSTS_INI "/kaihen/ml/install/hosts.ini"
#define LEGACY_HOST_DIRS "/ns2jb-modloader/contents"
#define OLD_LOADER "/kaihen/s2_ml.lua"

typedef struct {
    uint64_t id;
    char hex[17];
    char name[64];
    char dir[64];
    bool npdm;
    char active_id[24];
    bool overlay_present;
    int64_t overlay_romfs, overlay_exefs;
    bool user_save;
    bool klfs;
} Host;

typedef struct {
    Host *list;
    int count, cap;
    bool ini;
    bool klfs_on;
    bool klfs_s1;
    char note[160];
} HostSet;

void hosts_load(HostSet *s);
int hosts_find(const HostSet *s, uint64_t id);
void hosts_hex(uint64_t id, char out[17]);

uint64_t npdm_program(const uint8_t *npdm, size_t n);
unsigned npdm_acid_key_bits(const uint8_t *npdm, size_t n);
bool npdm_acid_signed(const uint8_t *npdm, size_t n);
bool npdm_code_info_ok(const uint8_t *npdm, size_t n, const uint8_t *info, size_t in);
bool npdm_signs_header(const uint8_t *npdm, size_t n, const uint8_t *header);
bool npdm_host_ok(const uint8_t *npdm, size_t n, uint64_t id, const uint8_t *info, size_t in, char *why, size_t whyn);
bool npdm_acid_covers(const uint8_t *npdm, size_t n, uint64_t id);
bool npdm_for_game(const uint8_t *host, size_t hn, const uint8_t *game, size_t gn, bool game_aci, uint8_t **out);

bool hosts_npdm(const Host *h, uint8_t **out, size_t *n, char *err, size_t errn);
int hosts_import(HostSet *s);
void hosts_forget_asked(uint64_t id);
void hosts_mark_stale(uint64_t id);
bool hosts_request(const Host *h);

bool exefs_read_npdm(const char *path, uint8_t **npdm, size_t *n);
unsigned exefs_module_slots(const char *path);

bool hosts_patch_check(const char *exefs_path, const char *game_dir, uint64_t host, int *changes, ProgressFn cb,
                       char *err, size_t errn);
