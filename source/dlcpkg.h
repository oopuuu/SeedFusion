// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*DlcReadFn)(void *user, uint64_t off, void *buf, size_t n);

#ifndef DLCPKG_MAX_IMAGE
#define DLCPKG_MAX_IMAGE (64u * 1024 * 1024)
#endif
#define DLCPKG_MAX_STREAM (32ull << 30)
#define DLCPKG_MAX_HASHES (64u * 1024 * 1024)

typedef struct DlcStream DlcStream;

typedef struct {
    uint64_t title_id;
    uint64_t application_id;
    uint32_t version;
    uint32_t required_version;
    int key_generation;
    uint8_t *image;
    size_t image_size;
    DlcStream *stream;
    char data_nca[40];
    bool is_signed;
    bool from_nup;
} DlcPackage;

bool dlcpkg_read(DlcReadFn read, void *user, uint64_t size, const char *keys_text, DlcPackage *out, char *err,
                 size_t errn);
void dlcpkg_free(DlcPackage *p);

typedef int (*DlcWriteFn)(void *user, uint64_t off, const void *buf, size_t n);
typedef bool (*DlcProgressFn)(void *user, uint64_t done, uint64_t total);
bool dlcpkg_copy(const DlcPackage *p, DlcReadFn read, void *user, DlcWriteFn write, void *wuser, uint64_t to,
                 uint8_t sha_out[32], DlcProgressFn progress, void *puser, char *err, size_t errn);
