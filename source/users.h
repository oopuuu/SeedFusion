// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "model.h"

#define USERS_MAX 12

typedef struct {
    Uid uid;
    char hex[33], name[64];
    bool exploit;
    bool kept_out;
    bool play;
    bool no_save;
} UserRow;

void users_load(Library *L);
bool users_protected(const Uid *u);
bool users_exploit_unknown(void);
bool users_ns2jb_route(void);
bool users_is_ns2jb_bootstrap(const char *path, const uint8_t *data, size_t n, void *ctx);
int users_rows(const Library *L, UserRow *out, int max);
const char *users_change_blocker(const Library *L, const UserRow *row);
bool users_set_play(Library *L, const UserRow *row, char *err, size_t errn);
bool users_toggle_kept_out(Library *L, const UserRow *row, char *err, size_t errn);
