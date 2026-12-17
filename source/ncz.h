// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*NczReadFn)(void *user, uint64_t off, void *buf, size_t n);

typedef struct {
    uint64_t offset, size;
    uint32_t crypto;
    uint8_t key[16], counter[16];
} NczSection;

typedef struct Ncz Ncz;

Ncz *ncz_open(NczReadFn read, void *user, uint64_t start, uint64_t size, char *err, size_t errn);
void ncz_close(Ncz *z);
uint64_t ncz_nca_size(const Ncz *z);
bool ncz_is_block(const Ncz *z);
bool ncz_read(Ncz *z, uint64_t off, void *buf, size_t n);
const NczSection *ncz_section(const Ncz *z, uint64_t off);
uint64_t ncz_restarts(const Ncz *z);
const char *ncz_error(const Ncz *z);
