// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "util.h"

#define STAND_MARK "standin.seedswap"

int stand_missing(const uint8_t *game, size_t gn, const uint8_t *run, size_t rn, char *names, size_t namesn);
/* lang: a console language code ("en-US", "zh-Hans") the game is to be told it
 * runs in, or NULL/"" to leave the console's own answer alone. */
bool stand_apply(const char *dir, const uint8_t *game, size_t gn, const uint8_t *run, size_t rn, unsigned used_slots,
                 const char *owner, const char *lang);
void stand_clear(const char *dir, const char *owner);
bool stand_marked(const char *dir);
