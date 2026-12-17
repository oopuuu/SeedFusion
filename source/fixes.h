// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compat/nsofile.h"

#define FIX_MAX_CHANGES 16

typedef struct {
    char module[16];
    uint32_t addr, old_word, new_word;
    char what[120];
} FixChange;

enum { FIX_APPLIED, FIX_NOT_PLACED };

typedef struct {
    char id[32], title[120];
    int status;
    char reason[220];
    FixChange changes[FIX_MAX_CHANGES];
    int count;
    uint32_t cave_start, cave_size;
    char build[33];
    char build_note[160];
    char note[200];
    bool any_game;
} FixRecord;

typedef struct {
    char name[32];
    NsoImage *nso;
} FixModule;

int fixes_apply(uint64_t program_id, const uint64_t *other_saves, int nother, bool auto_logo, bool keep_romfs_probe,
                FixModule *modules, int count, FixRecord *out, int max, unsigned *changed);
#define FIX_SAVE_EXISTING "_ZN2nn2fs18IsSaveDataExistingE"
bool fixes_checks_other_saves(const NsoImage *main);
#define FIX_PLAY_STATS "_ZN2nn3pdm30QueryApplicationPlayStatisticsE"
bool fixes_asks_play_statistics(const NsoImage *main);
#define FIX_TEMP_MOUNT "_ZN2nn2fs21MountTemporaryStorageEPKc"
bool fixes_mounts_temp_storage(const NsoImage *main);
long long fixes_defined(const NsoImage *nso, const char *name);
bool fixes_imports(const NsoImage *nso, const char *name);
#define FIX_ABORT_LOG "abort-log"
#define FIX_ABORT_FILE "seedswap-abort.bin"
bool fixes_abort_log(FixModule *mods, int count, FixRecord *r, unsigned *changed);
bool fixes_abort_text(const uint8_t *rec, size_t n, uint64_t *tick, char *out, size_t outn);
#define FIX_CACHE_RAMDISK "cache-storage"
#define FIX_PROFANITY "profanity-filter"
#define FIX_STARTUP_LOGO "startup-logo"
enum { FIX_HOST_CACHE1 = 1, FIX_HOST_CACHE2 = 2, FIX_HOST_NGC = 4, FIX_HOST_LOGO = 8 };
int fixes_host_sdk(uint64_t program_id, FixModule *mods, int count, unsigned skip, FixRecord *out, int max,
                   unsigned *changed);
int fixes_host_sdk_with(uint64_t program_id, FixModule *mods, int count, unsigned want, const char *const *hooks,
                        int nhooks, FixRecord *out, int max, unsigned *changed);
#define FIX_LANGUAGE "language"
bool fixes_language(FixModule *mods, int count, uint32_t languages, FixRecord *r, unsigned *changed);
int fixes_language_pick(int console, uint32_t languages);
uint64_t fixes_language_answer(const char *console_code, uint32_t languages);
