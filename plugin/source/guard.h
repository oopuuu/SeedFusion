// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    AG_SITES = 3,
    AG_KEEP_MAX = 16,
    AG_MAX_CHECK_CAVES = 20,
    AG_MAX_CAVES = AG_SITES + AG_MAX_CHECK_CAVES,
    AG_MAX_CODE = 3 * AG_MAX_CHECK_CAVES + 1,
};

typedef enum {
    AG_OK,
    AG_UNKNOWN_FS,
    AG_NOT_HOOKED,
    AG_CHANGED,
    AG_NO_ROOM,
    AG_READ_FAILED,
    AG_INSTALL_FAILED,
    AG_REMOVE_FAILED,
} AgStatus;

typedef struct {
    int (*read)(uint64_t address, void *out, size_t size);
    int (*install)(uint64_t address, const void *expected, const void *replacement, size_t size, bool staging,
                   int *id);
    int (*remove)(int id);
    const uint64_t *avoid;
    int navoid;
} AgOps;

typedef struct {
    bool located, caves_in;
    uint64_t base;
    uint64_t site[AG_SITES];
    uint32_t original[AG_SITES], detour[AG_SITES];
    uint64_t keep[AG_KEEP_MAX];
    int nkeep;
    int ncaves;
    uint64_t cave[AG_MAX_CAVES];
    uint32_t code[AG_MAX_CAVES][4];
    int id[AG_SITES];
    int result;
} Ag;

void ag_init(Ag *ag);
bool ag_keepable(uint64_t program_id);
int ag_keep(Ag *ag, const uint64_t *ids, int n);
AgStatus ag_on(Ag *ag, const AgOps *ops, uint64_t base, uint64_t size);
AgStatus ag_off(Ag *ag, const AgOps *ops);
int ag_installed(const Ag *ag);
const char *ag_name(AgStatus status);
