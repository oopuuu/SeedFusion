/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Direct region/language unlock: recipes per game build and the in-memory
 * ExeFS/NSO transform. Plain C with no platform calls, so the console build
 * and host tests run the very same code. */

typedef enum {
    REGION_WORDS_BAD_FILE = 0, /* exefs/main could not be parsed */
    REGION_WORDS_BAD_BUILD,    /* main build ID is not the recipe's */
    REGION_WORDS_BAD_RECIPE,   /* no recipe for this title */
    REGION_WORDS_OLD,          /* every target still holds its original word */
    REGION_WORDS_NEW,          /* every target holds the patched word */
    REGION_WORDS_MIXED,        /* some other state: partial patch, other mod, conflict */
} RegionWords;

int region_recipe_count(void);
uint64_t region_recipe_title(int i);
bool region_recipe_exists(uint64_t title_id);
const char *region_recipe_name(uint64_t title_id);
const char *region_recipe_build(uint64_t title_id);

/* Reads exefs.nsp in memory and says which state its main module is in. */
RegionWords region_inspect(const uint8_t *exefs, size_t exefs_n, uint64_t title_id, char *why, size_t whyn);

/* Builds a new exefs.nsp whose main module has every target word set to the
 * patched value (to_new) or the original value (!to_new). Requires all target
 * words to be in the opposite expected state, verifies the rebuilt module by
 * loading it again, and allocates *out. */
bool region_build(const uint8_t *exefs, size_t exefs_n, uint64_t title_id, bool to_new, uint8_t **out, size_t *out_n,
                  char *err, size_t errn);
