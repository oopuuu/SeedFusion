// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "stage.h"

typedef int (*NupReadFn)(void *user, uint64_t off, void *buf, size_t n);

typedef struct {
    uint64_t title_id;
    uint32_t version;
    bool update;
    bool addon;
    bool merged_romfs;
    uint32_t root, exefs, romfs;
    uint64_t record_offset;
    uint32_t record_size;
} NupTitle;

typedef struct Nup Nup;

uint32_t nup_exefs_span_count(const Nup *n, const NupTitle *t);
bool nup_exefs_span(const Nup *n, const NupTitle *t, uint32_t index, uint64_t *off, uint64_t *stored);

#define NUP_NONE 0xFFFFFFFFu

bool nup_is_name(const char *path);
bool nup_is_header(const uint8_t *h, size_t n);
Nup *nup_open(NupReadFn read, void *user, uint64_t size, char *err, size_t errn);
void nup_close(Nup *n);
void nup_set_reader(Nup *n, NupReadFn read, void *user);
const NupTitle *nup_base(const Nup *n);
const NupTitle *nup_newest(const Nup *n);
const NupTitle *nup_under(const Nup *n);
uint32_t nup_repaired(const Nup *n);
int nup_addon_count(const Nup *n);
const NupTitle *nup_addon(const Nup *n, int i);
void nup_name(const Nup *n, char *out, size_t outn);
void nup_record_name(const uint8_t *rec, uint64_t size, char *out, size_t outn);
typedef struct {
    const uint8_t *data;
    uint32_t size;
} NupField;

typedef struct {
    uint8_t *record;
    NupField nacp, version, name, publisher, icon, names, icons;
} NupControl;

bool nup_control(const Nup *n, const NupTitle *t, NupControl *out);
void nup_display_version(const Nup *n, char *out, size_t outn);
void nup_publisher(const Nup *n, char *out, size_t outn);
bool nup_icon(const Nup *n, uint8_t **out, size_t *size);
bool nup_nacp(const Nup *n, uint8_t out[0x4000]);
void nup_field_text(NupField field, char *out, size_t outn);
NupField nup_preferred_name(NupField list);
NupField nup_localized(NupField list, const char *tag, size_t len, const char *alias);
bool nup_exefs(Nup *n, const NupTitle *t, uint64_t program_id, StageExefs *out, char *err, size_t errn);
bool nup_exefs_image_capacity(const Nup *n, const NupTitle *t, uint64_t *size, char *err, size_t errn);
uint32_t nup_name_hash(uint32_t parent, const uint8_t *name, size_t len);
uint32_t nup_hash_count(uint32_t entries);
bool nup_romfs_size(Nup *n, const NupTitle *t, uint64_t *size, char *err, size_t errn);
bool nup_romfs_meta(Nup *n, const NupTitle *t, uint8_t header_out[0x50], uint64_t *tail_at,
                    uint8_t **tail_out, size_t *tail_size, uint64_t *total_out, char *err, size_t errn);
typedef int (*NupWriteFn)(void *user, uint64_t off, const void *buf, size_t n);
typedef bool (*NupCopyFn)(void *user, uint64_t done, uint64_t total);

typedef struct {
    const NupTitle *title;
    NupWriteFn write;
    void *user;
    uint64_t to;
    uint8_t *sha256;
} NupRomfsOutput;

bool nup_romfs(VfsRoot root, Nup *n, const NupTitle *t, const char *path, ProgressFn cb, RomfsResult *out, char *err,
               size_t errn);
bool nup_romfs_extra(VfsRoot root, Nup *n, const NupTitle *t, const char *path, NupWriteFn extra, void *extra_user,
                     ProgressFn cb, RomfsResult *out, char *err, size_t errn);
bool nup_romfs_write_multi(Nup *n, const NupRomfsOutput *outputs, size_t output_count, NupCopyFn copy, void *user,
                           char *err, size_t errn);
bool nup_romfs_write(Nup *n, const NupTitle *t, NupWriteFn write, void *wuser, uint64_t to, uint8_t sha_out[32],
                     NupCopyFn progress, void *puser, char *err, size_t errn);
