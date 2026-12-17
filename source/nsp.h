// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "util.h"

enum { NSP_BASE, NSP_UPDATE, NSP_DLC, NSP_UNKNOWN };

typedef struct {
    char path[320], file[256];
    char name[128], version[16];
    int64_t size;
    uint64_t title_id;
    int kind;
    int ncas, files, cnmts;
    bool ticket, cnmt, inspected, ok;
    bool with_update;
    char err[96];
    char container[8];
} NspInfo;

int nsp_scan(NspInfo **out, int *cap);
void nsp_sort(NspInfo *out, int count);
bool nsp_is_dump(const char *file_name);
bool nsp_inspect(NspInfo *n);
const char *nsp_kind_name(int kind);
void nsp_name_from_file(const char *file, char *out, size_t outn);
bool nsp_name_is_id(const char *s);
uint64_t nsp_base_id(uint64_t title_id);
