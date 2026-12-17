// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ncz.h"

typedef int (*PkgReadFn)(void *user, uint64_t off, void *buf, size_t n);


enum { PKG_NSP, PKG_NSZ, PKG_XCI, PKG_XCZ };
enum { META_APPLICATION = 0x80, META_PATCH = 0x81, META_AOC = 0x82 };
enum { CONTENT_META = 0, CONTENT_PROGRAM = 1, CONTENT_DATA = 2, CONTENT_CONTROL = 3 };
enum { NCA_PROGRAM = 0, NCA_META = 1, NCA_CONTROL = 2, NCA_MANUAL = 3, NCA_DATA = 4, NCA_PUBLIC_DATA = 5 };

typedef struct {
    char name[64];
    uint64_t offset, size;
    bool ncz;
    bool nca;
    bool plain;
    uint8_t content_type;
    uint64_t program_id;
    uint8_t rights_id[16];
    int key_generation;
} PkgEntry;

typedef struct {
    uint8_t id[16];
    uint8_t type;
    uint8_t index;
    uint64_t size;
} PkgContent;

typedef struct {
    uint64_t title_id;
    uint32_t version;
    uint8_t type;
    uint64_t other_id;
    uint32_t required;
    PkgContent *contents;
    int count;
} PkgMeta;

typedef struct {
    uint8_t rights_id[16], title_key[16];
    bool common, bad;
    uint64_t device_id;
} PkgTicket;

typedef struct Pkg {
    PkgReadFn read;
    void *user;
    uint64_t size;
    int kind;
    PkgEntry *entries;
    int count, entry_cap;
    PkgTicket *tickets;
    int ticket_count, ticket_cap;
    PkgMeta *metas;
    int meta_count, meta_cap;
    char *keys;
    uint8_t header_key[32];
    bool have_header_key;
} Pkg;

Pkg *pkg_open(PkgReadFn read, void *user, uint64_t size, const char *keys_text, char *err, size_t errn);
Pkg *pkg_open_loose(PkgReadFn read, void *user, uint64_t size, const char *keys_text, char *err, size_t errn);
void pkg_close(Pkg *p);
const char *pkg_kind_name(int kind);
void pkg_describe(const Pkg *p, char *out, size_t n);
const PkgMeta *pkg_meta(const Pkg *p, int type, int nth);
int pkg_content_entry(const Pkg *p, const PkgContent *c);
const PkgContent *pkg_meta_content(const PkgMeta *m, int type, int index);

typedef struct {
    int index;
    uint64_t start, end;
    const uint8_t *fs;
    uint8_t fs_type, hash_type, encryption;
    uint64_t upper;
    bool sparse;
} NcaSection;

typedef struct Nca {
    Pkg *pkg;
    const PkgEntry *e;
    uint8_t header[0xc00];
    uint64_t size;
    Ncz *ncz;
    uint8_t key[16];
    bool keyed;
    char err[240];
} Nca;

bool nca_open(Pkg *p, int entry, Nca *n, char *err, size_t errn);
void nca_close(Nca *n);
bool nca_section(Nca *n, int fs_type, int encryption, NcaSection *s);
bool nca_section_at(Nca *n, int index, NcaSection *s);
bool nca_read_raw(Nca *n, uint64_t off, void *buf, size_t len);
bool nca_read_ctr(Nca *n, uint64_t off, void *buf, size_t len, uint64_t upper);
bool nca_read_ctr_at(Nca *n, uint64_t pos, uint64_t ctr_off, void *buf, size_t len, uint64_t upper);
bool nca_section_read(Nca *n, const NcaSection *s, uint64_t off, void *buf, size_t len);

const uint8_t *pkg_romfs_file(const uint8_t *img, size_t size, const char *name, size_t *len);
int64_t pkg_romfs_dir(const uint8_t *img, size_t size, const char *dir_name);
const uint8_t *pkg_romfs_file_in(const uint8_t *img, size_t size, const char *dir, const char *name, size_t *len);
#define NACP_SIZE 0x4000
#define NACP_TITLES_FORMAT 0x3215
#define NACP_LANGUAGE_COUNT 18
#define NACP_PLAIN_TITLES 16
#define NACP_PACKED_TITLES 32
typedef struct { char name[0x200], publisher[0x100]; } PkgNacpTitle;
typedef struct { const char *icon, *tag, *alias; } PkgNacpLanguage;
extern const PkgNacpLanguage pkg_nacp_languages[NACP_LANGUAGE_COUNT];
void pkg_copy_text(char *out, size_t outn, const char *in, size_t len);
// Whether the bytes up to the first NUL (at most len) are UTF-8 text: no control characters but tab and line
// breaks, no malformed sequences. A sequence cut short at the end passes: a copy into a short buffer does that.
bool pkg_text_ok(const char *in, size_t len);
const PkgNacpTitle *pkg_nacp_titles(const uint8_t *nacp, size_t len, PkgNacpTitle **unpacked, int *count);
int pkg_nacp_names(const uint8_t *nacp, size_t len, char *name, size_t namen, char *publisher, size_t pubn);
bool pkg_name_made_up(const uint8_t *nacp);
void pkg_name_words(const char *in, size_t len, char *out, size_t cap);

typedef struct {
    int index;
    uint64_t program_id;
    int base_entry, patch_entry;
} PkgProgram;

int pkg_programs(Pkg *base, Pkg *update, PkgProgram *out, int max);

typedef struct {
    char name[128], publisher[96], display_version[32];
    uint8_t *icon;
    size_t icon_size;
    uint64_t add_on_base_id;
    uint64_t save_user, save_user_journal, save_device, save_device_journal;
    uint64_t save_user_max, save_user_journal_max, save_device_max, save_device_journal_max;
    uint64_t cache_storage, cache_storage_journal;
    uint32_t languages;
    bool has_nacp;
    bool logo_manual;
} PkgControl;

bool pkg_control(Pkg *base, Pkg *update, int index, PkgControl *out);
bool pkg_control_from_nacp(const uint8_t *nacp, size_t nacp_len, PkgControl *out);
void pkg_control_free(PkgControl *c);
