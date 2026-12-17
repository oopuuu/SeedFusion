// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "platform.h"

#define TITLEINFO_ICON_SIZE 384
#define TITLEINFO_ICON_DIR_NAME "icons"

bool titleinfo_parse_switchbrew(const char *wikitext, uint64_t id, char *out, size_t outn);
bool titleinfo_parse_store_icon(const char *html, char *out, size_t outn);
bool titleinfo_parse_store_publisher(const char *html, char *out, size_t outn);

uint32_t titleinfo_parse_store_languages(const char *html, uint64_t id);
bool titleinfo_parse_store_s2e(const char *html, uint64_t id, char *url_key, size_t url_key_n, char *name,
                               size_t name_n);

enum { TITLEINFO_HOST_REFUSED = -1, TITLEINFO_HOST_OTHER = 0, TITLEINFO_HOST_STORE = 1 };
int titleinfo_host_policy(const char *host, const char *path);
#ifndef SEEDSWAP_VERSION
#define SEEDSWAP_VERSION "dev"
#endif
#define TITLEINFO_USER_AGENT "SeedSwap/" SEEDSWAP_VERSION
#define TITLEINFO_ACCEPT "text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8"
#define TITLEINFO_ACCEPT_LANGUAGE "en-US,en;q=0.9"
bool titleinfo_baseline_jpeg(const uint8_t *data, size_t n, int size);
bool titleinfo_icon_from_image(const uint8_t *data, size_t n, uint8_t **jpeg, size_t *jn);
bool titleinfo_icon_fit(uint8_t **jpeg, size_t *jn, size_t max);

bool titleinfo_fetch_name(uint64_t id, char *out, size_t outn, HttpsProgressFn progress, void *user, char *err,
                          size_t errn);
bool titleinfo_fetch_icon(uint64_t id, uint8_t **jpeg, size_t *jn, char *name, size_t name_n, char *publisher,
                          size_t publisher_n, uint32_t *languages, HttpsProgressFn progress, void *user, char *err,
                          size_t errn);
