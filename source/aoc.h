// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compat/nsofile.h"

#define AOC_DIRECTORY "__aoc"
#define AOC_MAX_INDEX 9999
#define AOC_NOT_FOUND 0x7D402u

enum { AOC_COUNT, AOC_LIST, AOC_QUERY, AOC_MOUNT, AOC_TARGETS };
enum { AOC_OPEN, AOC_CLOSE, AOC_MOUNT_FILE, AOC_QUERY_FILE, AOC_CALLEES };

typedef struct {
    uint32_t target[AOC_TARGETS], room[AOC_TARGETS];
    uint32_t callee[AOC_CALLEES];
    char mount_name[32];
} AocSites;

bool aoc_main_uses(const NsoImage *main);
bool aoc_module_mounts(const NsoImage *nso);
bool aoc_module_loads(const NsoImage *nso);
bool aoc_locate(const NsoImage *sdk, const NsoImage *main, AocSites *out, char *err, size_t errn);
int aoc_apply(NsoImage *sdk, const AocSites *s, const int *indices, int count, char *err, size_t errn);
bool aoc_check(const NsoImage *sdk, const AocSites *s, const int *indices, int count, char *err, size_t errn);
void aoc_image_name(int index, char out[16]);

typedef int (*RomfsReadFn)(void *user, uint64_t off, void *buf, size_t n);

typedef struct {
    const char *name;
    const uint8_t *data;
    size_t size;
    uint64_t at;
} RomfsNewFile;

typedef struct {
    uint8_t old_header[0x50], new_header[0x50];
    uint64_t base_size;
    uint64_t append_at;
    uint64_t tables_at, new_size;
    uint64_t tail_at;
    uint64_t streamed;
    uint8_t *tail;
    size_t tail_size;
    uint64_t *file_offset;
} RomfsPlan;

bool romfs_plan(RomfsReadFn read, void *user, const uint8_t header[0x50], uint64_t append_at, const char *directory,
                const RomfsNewFile *files, int count, RomfsPlan *out, char *err, size_t errn);
void romfs_plan_free(RomfsPlan *p);
bool romfs_find(RomfsReadFn read, void *user, const uint8_t header[0x50], const char *path, uint64_t *offset,
                uint64_t *size);
long romfs_count_files(RomfsReadFn read, void *user, const uint8_t header[0x50]);
