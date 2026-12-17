// SPDX-License-Identifier: GPL-2.0-only
#include "i18n.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "util.h"

static bool g_en;
static bool g_ready;

#define HBITS 12
#define HSIZE (1 << HBITS)
static unsigned short g_bucket[HSIZE]; /* index into i18n_exact + 1 */

static unsigned int fnv(const char *s) {
    unsigned int h = 2166136261u;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

static void build_table(void) {
    if (g_ready) return;
    g_ready = true;
    for (int i = 0; i < i18n_exact_count; i++) {
        unsigned int h = fnv(i18n_exact[i].zh) & (HSIZE - 1);
        while (g_bucket[h]) h = (h + 1) & (HSIZE - 1);
        g_bucket[h] = (unsigned short)(i + 1);
    }
}

static const char *lookup_exact(const char *s) {
    build_table();
    unsigned int h = fnv(s) & (HSIZE - 1);
    while (g_bucket[h]) {
        const I18nPair *p = &i18n_exact[g_bucket[h] - 1];
        if (!strcmp(p->zh, s)) return p->en;
        h = (h + 1) & (HSIZE - 1);
    }
    return NULL;
}

/* ---- templates: Chinese literal segments anchor the captured values ---- */
#define OUTN 8
#define OUTSZ 2048
static char g_out[OUTN][OUTSZ];
static int g_out_next;

#define CACHE_N 24
static char g_cache_in[CACHE_N][512];
static char g_cache_out[CACHE_N][OUTSZ];
static unsigned char g_cache_used[CACHE_N];
static int g_cache_next;

/* Fill @en (@en has \x1f + 'A'+n markers) from captures. */
static const char *fill_template(const I18nTemplate *t, const char *const *cap, const size_t *caplen) {
    char *slot = g_out[g_out_next];
    g_out_next = (g_out_next + 1) % OUTN;
    size_t n = 0;
    for (const unsigned char *e = (const unsigned char *)t->en; *e; e++) {
        if (*e == 0x1f && e[1] >= 'A') {
            int k = e[1] - 'A';
            if (k >= t->nseg - 1) continue;
            if (n + caplen[k] + 1 >= OUTSZ) return NULL;
            memcpy(slot + n, cap[k], caplen[k]);
            n += caplen[k];
            e++;
        } else {
            if (n + 2 >= OUTSZ) return NULL;
            slot[n++] = (char)*e;
        }
    }
    slot[n] = 0;
    return slot;
}

static bool match_template(const I18nTemplate *t, const char *s, const char **out) {
    int ncap = t->nseg - 1;
    if (ncap <= 0 || ncap > 24) return false;
    const char *p = s;
    size_t l0 = strlen(t->seg[0]);
    if (strncmp(p, t->seg[0], l0) != 0) return false;
    p += l0;
    const char *cap[24] = {0};
    size_t caplen[24] = {0};
    for (int k = 1; k < t->nseg; k++) {
        const char *needle = t->seg[k];
        size_t nl = strlen(needle);
        if (k == t->nseg - 1) {
            size_t rem = strlen(p);
            if (rem < nl || strcmp(p + rem - nl, needle) != 0) return false;
            cap[k - 1] = p;
            caplen[k - 1] = rem - nl;
            p += rem;
        } else if (nl == 0) {
            cap[k - 1] = p;
            caplen[k - 1] = 0;
        } else {
            const char *q = strstr(p, needle);
            if (!q) return false;
            cap[k - 1] = p;
            caplen[k - 1] = (size_t)(q - p);
            p = q + nl;
        }
    }
    const char *r = fill_template(t, cap, caplen);
    if (!r) return false;
    *out = r;
    return true;
}

static const char *lookup_template(const char *s) {
    for (int c = 0; c < CACHE_N; c++)
        if (g_cache_used[c] && !strcmp(g_cache_in[c], s)) return g_cache_out[c];
    for (int i = 0; i < i18n_template_count; i++) {
        const char *out = NULL;
        if (match_template(&i18n_templates[i], s, &out)) {
            size_t len = strlen(s);
            if (len < sizeof(g_cache_in[0])) {
                int c = g_cache_next;
                g_cache_next = (g_cache_next + 1) % CACHE_N;
                memcpy(g_cache_in[c], s, len + 1);
                strncpy(g_cache_out[c], out, OUTSZ - 1);
                g_cache_out[c][OUTSZ - 1] = 0;
                g_cache_used[c] = 1;
                return g_cache_out[c];
            }
            return out;
        }
    }
    return NULL;
}

void i18n_init(void) {
    build_table();
    char *txt = read_text(VFS_SD, CONFIG_INI, 64 * 1024);
    char v[16];
    g_en = txt && ini_get(txt, "lang", v, sizeof(v)) && !strcasecmp(v, "en");
    free(txt);
    app_log("i18n: language %s", g_en ? "en" : "zh");
}

bool i18n_english(void) { return g_en; }

void i18n_set_english(bool on) {
    g_en = on;
    char *txt = read_text(VFS_SD, CONFIG_INI, 64 * 1024);
    ini_text_set(&txt, "lang", on ? "en" : "zh");
    if (txt) {
        if (!write_text(VFS_SD, CONFIG_INI, txt)) app_log("ERROR i18n: config.ini not written: %s", vfs_last_error());
        free(txt);
    }
    app_log("i18n: switched to %s", on ? "en" : "zh");
}

const char *i18n_str(const char *s) {
    if (!g_en || !s || !*s) return s;
    /* ASCII-only strings are the same in both languages. */
    const unsigned char *p = (const unsigned char *)s;
    while (*p && *p < 0x80) p++;
    if (!*p) return s;
    const char *e = lookup_exact(s);
    if (e) return e;
    e = lookup_template(s);
    return e ? e : s;
}