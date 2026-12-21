// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "stage.h"
#include "util.h"
#include "nup.h"

typedef struct {
    const char *name, *publisher;
    bool name_typed;
    const uint8_t *icon;
    size_t icon_size;
    uint64_t lookup_id;
    uint32_t store_languages;
    const uint8_t *program_content_id;
} NupHomeStyle;

bool nupkg_build(const char *nup_path, const NupHomeStyle *style, char *out_path, size_t outn,
                 ProgressFn cb, char *err, size_t errn);
bool nupkg_build_reader(NupReadFn read, void *user, uint64_t size, const char *nup_name, const NupHomeStyle *style,
                        char *out_path, size_t outn, ProgressFn cb, char *err, size_t errn);
bool nupkg_control_nca(const StagePfsFile *f, int n, uint64_t id, uint8_t **out, size_t *size);
bool nupkg_build_library(const char *exefs_path, const char *nacp_path, const char *icon_path, uint64_t app_id,
                         uint32_t version, char *out_path, size_t outn, ProgressFn cb, char *err, size_t errn);
bool nupkg_nacp_make(uint8_t *nacp, uint64_t app_id, uint32_t version, const char *name,
                     const char *publisher);
bool nupkg_stub_program(const uint8_t *code, size_t code_n, uint64_t program_id, uint8_t **out, size_t *out_n,
                        char *err, size_t errn);

#define NUPKG_IVFC_BLOCK 0x4000u
#define NUPKG_IVFC_LEVELS 6
uint8_t *nupkg_small_romfs(const StagePfsFile *f, int n, size_t *size);
bool nupkg_pfs_section_size(size_t size, uint64_t *section_size);
bool nupkg_pfs_head(const uint8_t *pfs, size_t size, uint8_t fs[0x200], uint8_t **head, size_t *head_size,
                    uint64_t *section_size);
typedef struct {
    uint64_t off[NUPKG_IVFC_LEVELS], size[NUPKG_IVFC_LEVELS], total;
} NupkgTree;
void nupkg_tree(uint64_t size, NupkgTree *t);
void nupkg_tree_fs(const NupkgTree *t, const uint8_t master[32], uint8_t fs[0x200]);
