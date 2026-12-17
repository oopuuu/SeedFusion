// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pkg.h"
#include "util.h"

#define STAGE_EXEFS_PAD (32u * 1024 * 1024)
#define STAGE_EXEFS_ROOM (4u * 1024 * 1024)
#define STAGE_EXEFS_MAX (512u * 1024 * 1024)
#define STAGE_NPDM_PAD (0x1000u)
#define STAGE_MAX_FILES 16

typedef struct {
    char name[32];
    uint8_t *data;
    size_t size;
} StageFile;

typedef struct {
    StageFile files[STAGE_MAX_FILES];
    int count;
    uint8_t *game_npdm;
    size_t game_npdm_size;
} StageExefs;

bool stage_exefs(Nca *program, uint64_t program_id, StageExefs *out, char *err, size_t errn);
void stage_missing_code(const bool have[4], const char *what, char *err, size_t errn);
void stage_exefs_free(StageExefs *x);
StageFile *stage_file(StageExefs *x, const char *name);

bool host_npdm_valid(const uint8_t *npdm, size_t n);
bool stage_npdm(const uint8_t *host, size_t host_size, const uint8_t *game, size_t game_size, uint8_t **out, char *err,
                size_t errn);
typedef struct {
    const char *name;
    const uint8_t *data;
    size_t size;
} StagePfsFile;
size_t stage_pfs0_header(StagePfsFile *f, int n, uint8_t *out);

#define STAGE_MAX_SUBSDK_HASHES 64
typedef struct {
    uint64_t size;
    uint8_t sha256[32];
} StageSubsdkHash;
int stage_exefs_strip_injected(StageExefs *x);
int stage_pfs_strip_injected(StagePfsFile *files, int count, char renamed[][16]);

size_t stage_image_size(size_t unpadded);
bool stage_image(const StageExefs *x, const uint8_t *npdm, size_t npdm_size, size_t npdm_pad, uint8_t **image,
                 size_t *unpadded, char *err, size_t errn);

enum { POLICY_OK, POLICY_NOTE, POLICY_WARNING, POLICY_BLOCKER };
typedef struct {
    int level;
    char text[320];
} PolicyLine;
#define NPDM_GFX_RAISABLE(v) ((v) <= 0x1FE00000u && !((v) & 0x1FFFFFu))
bool npdm_wants_device_save(const uint8_t *npdm, size_t n);
int stage_policy(const uint8_t *game, size_t game_size, const uint8_t *host, size_t host_size, int device_save,
                 const char *host_name, PolicyLine *out, int max);
int npdm_fit_acid(uint8_t *npdm, size_t n, char *note, size_t noten);
int npdm_save_owners(const uint8_t *npdm, size_t n, uint64_t *out, int max);

typedef struct {
    uint64_t size;
    uint8_t sha256[32];
    int levels;
    bool patched;
    uint64_t from_base, from_patch;
    uint64_t restarts;
    bool packed;
    uint64_t packed_size;
    bool sha_known;
    uint64_t ms;
    uint64_t card_checked;
    uint64_t wait_ms;
    bool threaded;
} RomfsResult;

/* root picks where the game data goes: VFS_SD onto the card, VFS_USB straight
 * onto the drive (streamed, nothing staged on the card first). */
bool stage_romfs(VfsRoot root, Nca *base, Nca *patch, const char *path, ProgressFn cb, RomfsResult *out, char *err,
                 size_t errn);
bool stage_romfs_size(Nca *base, Nca *patch, uint64_t *size, char *err, size_t errn);
bool stage_romfs_packed(Nca *base, Nca *patch);
bool stage_lz4_block(const uint8_t *src, size_t src_n, uint8_t *dst, size_t dst_n);
