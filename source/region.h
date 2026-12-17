/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "region_core.h"
#include "util.h"

/* The patched ExeFS is first built as REGION_TEMP_NAME beside the game file,
 * then renamed over exefs.nsp. The untouched originals are kept beside the
 * game as exefs.nsp.bak and game.ini.bak while the patch is on. */
#define REGION_TEMP_NAME "region-base.nsp"
#define REGION_EXEFS_BAK "exefs.nsp.bak"
#define REGION_GAME_INI_BAK "game.ini.bak"

/* Where the region patch goes. Everything lives on one VFS root:
 *  - SD-library game:  root VFS_SD. exefs.nsp is the game's active file (it can
 *    be inside a host folder while the game is switched in); game.ini and the
 *    two .bak backups stay in the game's library folder GAMES_DIR/<id>/.
 *  - external-drive game: root VFS_USB, all four paths under /games/<id>/. */
typedef struct {
    uint64_t title_id;
    const char *name;
    VfsRoot root;
    char exefs[600];        /* active exefs.nsp (or the one staged on the drive) */
    char game_ini[600];     /* game.ini read by the library / loader */
    char exefs_bak[600];    /* original exefs.nsp kept while the patch is on */
    char game_ini_bak[600]; /* original game.ini kept while the patch is on */
} RegionTarget;

typedef enum {
    REGION_RES_FAILED = 0,
    REGION_RES_APPLIED,      /* original -> exefs.nsp.bak/game.ini.bak, patched exefs.nsp + updated game.ini in place */
    REGION_RES_RESTORED,     /* exefs.nsp.bak / game.ini.bak put back, backups removed */
    REGION_RES_ADOPTED,      /* file already carried the patch: original reconstructed as .bak, game.ini updated */
    REGION_RES_REVERTED,     /* file carried the patch without backup: words reverted in place, game.ini updated */
    REGION_RES_NOTHING,      /* already in the requested state */
    REGION_RES_STALE_BACKUP, /* backup belonged to another build and was dropped */
} RegionOutcome;

bool region_backup_exists(const RegionTarget *t);

/* Applies the recipe when want_on, or restores the originals otherwise.
 * Validates every instruction before writing; a failure leaves the game files
 * untouched whenever possible. */
RegionOutcome region_toggle(const RegionTarget *t, bool want_on, ProgressFn cb, char *err, size_t errn);

/* Atomic replace of `path` with `data` on any VFS root (temp file, read-back
 * check, rename). Also exported so model.c can refresh a staged USB copy. */
bool region_write_file(VfsRoot root, const char *path, const uint8_t *data, size_t n, char *err, size_t errn);

/* Removes the old runtime IPS folder our 1.18.0 build wrote, so the same fix
 * can never be applied twice. */
void region_cleanup_legacy(uint64_t title_id);
void region_cleanup_legacy_all(void);
