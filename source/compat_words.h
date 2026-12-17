// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fixes.h"

#define CW_FIELDS 4
#define CW_ID "compat-words"
#define CW_DATA_ID 0x0400000000000848ull

typedef struct {
    uint64_t id;
    bool id_ok;
    uint64_t limit;
    bool limit_ok;
    uint64_t words[CW_FIELDS];
} CwRecord;

typedef struct {
    CwRecord *records;
    int count;
} CwInfo;

typedef struct {
    uint64_t record_id;
    uint64_t words[CW_FIELDS];
} CompatWords;

enum { CW_UNAVAILABLE = 0, CW_UNREADABLE = -1, CW_NONE = 1, CW_FOUND = 2 };

bool cw_parse(const uint8_t *data, size_t size, CwInfo *out, char *err, size_t errn);
void cw_free(CwInfo *info);
bool cw_lookup(const CwInfo *info, uint64_t program_id, uint64_t app_id, uint64_t version, CompatWords *out);
int cw_for_game(uint64_t program_id, uint64_t app_id, uint64_t version, CompatWords *out, char *why, size_t whyn);
bool cw_apply(FixModule *mods, int count, const CompatWords *w, FixRecord *r, unsigned *changed);
void cw_describe(const uint64_t words[CW_FIELDS], char *out, size_t n);
void cw_ini_value(const uint64_t words[CW_FIELDS], char *out, size_t n);
bool cw_ini_parse(const char *text, uint64_t words[CW_FIELDS]);
