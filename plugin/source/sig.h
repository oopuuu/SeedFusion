// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SIG_HDR1 = 1 << 0,
    SIG_HDR2 = 1 << 1,
    SIG_SAVE = 1 << 2,
    SIG_CODEINFO = 1 << 3,
    SIG_READER = 1 << 4,
    SIG_DEVICE_SAVE = 1 << 5,
    SIG_ALL = 0x3f,
    SIG_SITES = 6,
    SIG_MAX_CAVES = 32,
};

#define SIG_RESULT(d) (0x15c | ((d) << 9))
#define SIG_ERR_BAD_INPUT SIG_RESULT(101)
#define SIG_ERR_NOT_FOUND SIG_RESULT(102)
#define SIG_ERR_NO_MEMORY SIG_RESULT(103)
#define SIG_ERR_NO_CAVES SIG_RESULT(104)

typedef struct {
    void *ctx;
    int (*read)(void *ctx, uint64_t address, void *out, size_t size);
    int (*install)(void *ctx, uint64_t address, const void *expected, const void *replacement, size_t size,
                   bool staging, int *id);
    int (*remove)(void *ctx, int id);
} SigOps;

typedef struct {
    uint64_t base, size;
    uint64_t site[SIG_SITES];
    uint32_t original[SIG_SITES];
    uint64_t caves[SIG_MAX_CAVES];
    int ncaves;
    int first_cave[SIG_SITES];
    int cave_count[SIG_SITES];
    uint32_t found;
    uint32_t on;
    uint32_t staged;
    uint32_t adopted;
    int site_id[SIG_SITES];
    int cave_id[SIG_MAX_CAVES];
    int result;
    char why[96];
    char note[96];
} Sig;

int sig_locate(Sig *s, const SigOps *ops, uint64_t base, uint64_t size);
int sig_set(Sig *s, const SigOps *ops, uint32_t want);
uint32_t sig_refresh(Sig *s, const SigOps *ops);
int sig_program(const Sig *s, int f, uint8_t out[][16], int max);
uint32_t sig_replacement(const Sig *s, int feature_index);
