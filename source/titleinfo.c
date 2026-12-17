// SPDX-License-Identifier: GPL-2.0-only
#include "titleinfo.h"

#include <ctype.h>
#include <json-c/json.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "pkg.h"
#include "platform.h"
#include "stb_cfg.h"
#include "util.h"

#define STBI_WRITE_NO_STDIO
#include "vendor/stb_image_write.h"

#define PAGE_MAX (4u * 1024 * 1024)
#define ICON_MAX (2u * 1024 * 1024)

static bool hex_at(const char *p, uint64_t *v) {
    uint64_t x = 0;
    for (int i = 0; i < 16; i++) {
        int c = p[i], d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                        : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        x = x << 4 | (uint64_t)d;
    }
    if (isxdigit((unsigned char)p[16])) return false;
    *v = x;
    return true;
}

static void plain_text(const char *s, size_t len, char *out, size_t outn) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 4 < outn;) {
        if (!strncmp(s + i, "[[", 2)) {
            const char *end = memchr(s + i, ']', len - i);
            const char *bar = memchr(s + i, '|', end ? (size_t)(end - (s + i)) : len - i);
            if (end && end + 1 < s + len && end[1] == ']') {
                const char *from = bar ? bar + 1 : s + i + 2;
                for (const char *p = from; p < end && o + 4 < outn; p++) out[o++] = *p;
                i = (size_t)(end - s) + 2;
                continue;
            }
        }
        if (!strncmp(s + i, "''", 2)) {
            i += 2;
            continue;
        }
        static const struct { const char *from, *to; } ent[] = {
            {"&amp;", "&"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&apos;", "'"}, {"&lt;", "<"}, {"&gt;", ">"},
            {"&nbsp;", " "}, {"\xe2\x84\xa2", ""}, {"\xc2\xae", ""}, {"&trade;", ""}, {"&reg;", ""}};
        bool hit = false;
        for (size_t k = 0; k < sizeof(ent) / sizeof(ent[0]) && !hit; k++) {
            size_t fl = strlen(ent[k].from);
            if (len - i >= fl && !memcmp(s + i, ent[k].from, fl)) {
                for (const char *p = ent[k].to; *p && o + 4 < outn; p++) out[o++] = *p;
                i += fl;
                hit = true;
            }
        }
        if (!hit) out[o++] = s[i++];
    }
    out[o] = 0;
    char *w = out;
    bool space = true;
    for (char *r = out; *r; r++) {
        if (*r == ' ' || *r == '\t') {
            if (!space) *w++ = ' ';
            space = true;
        } else {
            *w++ = *r;
            space = false;
        }
    }
    while (w > out && w[-1] == ' ') w--;
    *w = 0;
}

bool titleinfo_parse_switchbrew(const char *wikitext, uint64_t id, char *out, size_t outn) {
    if (outn) out[0] = 0;
    for (const char *line = wikitext; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *p = line;
        while (p < line + len && (*p == '|' || *p == ' ' || *p == '\t')) p++;
        uint64_t v;
        if (line[0] == '|' && p + 16 <= line + len && hex_at(p, &v) && v == id) {
            const char *cell = strstr(p, "||");
            if (cell && cell < line + len) {
                cell += 2;
                const char *next = strstr(cell, "||");
                size_t cl = next && next < line + len ? (size_t)(next - cell) : (size_t)(line + len - cell);
                plain_text(cell, cl, out, outn);
                if (out[0]) return true;
            }
        }
        line = end ? end + 1 : NULL;
    }
    return false;
}

bool titleinfo_parse_store_icon(const char *html, char *out, size_t outn) {
    static const char key[] = "productImage({\\\"shape\\\":\\\"square\\\"})\":{\"__typename\":\"CloudinaryAsset\",\"url\":\"";
    const char *p = strstr(html, key);
    if (!p) return false;
    p += sizeof(key) - 1;
    const char *q = strchr(p, '"');
    if (!q || q - p < 40 || (size_t)(q - p) >= 1024 || strncmp(p, "https://assets.nintendo.com/image/", 34))
        return false;
    char url[1024];
    memcpy(url, p, (size_t)(q - p));
    url[q - p] = 0;
    const char *tr = strstr(url, "/q_auto/f_auto/");
    if (!tr) return false;
    snprintf(out, outn, "%.*s/c_fill,w_%d,h_%d/f_jpg/q_92/%s", (int)(tr - url), url, TITLEINFO_ICON_SIZE,
             TITLEINFO_ICON_SIZE, tr + strlen("/q_auto/f_auto/"));
    return true;
}

bool titleinfo_parse_store_publisher(const char *html, char *out, size_t outn) {
    out[0] = 0;
    static const char key[] = "\"publisher\":{\"@type\":\"Organization\",\"name\":\"";
    const char *p = strstr(html, key);
    if (!p) return false;
    p += sizeof(key) - 1;
    const char *q = strchr(p, '"');
    if (!q || q == p || (size_t)(q - p) >= outn) return false;
    memcpy(out, p, (size_t)(q - p));
    out[q - p] = 0;
    return true;
}

static uint32_t store_language_mask(json_object *list) {
    if (!json_object_is_type(list, json_type_array)) return 0;
    uint32_t mask = 0;
    for (size_t i = 0; i < json_object_array_length(list); i++) {
        json_object *item = json_object_array_get_idx(list, i);
        if (!json_object_is_type(item, json_type_string)) return 0;
        const char *label = json_object_get_string(item);
        char name[32];
        size_t used = 0;
        for (int j = 0; j < json_object_get_string_len(item); j++) {
            if (label[j] == ' ') continue;
            if (!label[j] || used == sizeof(name) - 1) return 0;
            name[used++] = label[j];
        }
        name[used] = 0;
        int lang = 0;
        while (lang < NACP_LANGUAGE_COUNT && strcasecmp(name, pkg_nacp_languages[lang].icon)) lang++;
        if (lang == NACP_LANGUAGE_COUNT) return 0;
        mask |= 1u << lang;
    }
    return mask;
}

static json_object *store_apollo_state(const char *html, json_object **page_out) {
    *page_out = NULL;
    const char *script = strstr(html, "<script id=\"__NEXT_DATA__\"");
    const char *start = script ? strchr(script, '>') : NULL;
    if (!start) return NULL;
    start++;
    const char *end = strstr(start, "</script>");
    if (!end || end - start > PAGE_MAX) return NULL;

    json_tokener *tok = json_tokener_new();
    if (!tok) return NULL;
    json_object *page = json_tokener_parse_ex(tok, start, (int)(end - start));
    json_tokener_free(tok);

    json_object *state = NULL;
    if (!page || json_pointer_get(page, "/props/pageProps/initialApolloState", &state) != 0 ||
        !json_object_is_type(state, json_type_object)) {
        json_object_put(page);
        return NULL;
    }
    *page_out = page;
    return state;
}

static bool s2e_url_key_ok(const char *s, size_t len) {
    if (!len || len > 256) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

uint32_t titleinfo_parse_store_languages(const char *html, uint64_t id) {
    json_object *page = NULL;
    json_object *state = store_apollo_state(html, &page);
    if (!state) return 0;

    char expected[17];
    snprintf(expected, sizeof(expected), "%016llx", (unsigned long long)id);
    uint32_t mask = 0;
    json_object_object_foreach(state, key, product) {
        if (strncmp(key, "Product:", 8) || !json_object_is_type(product, json_type_object)) continue;
        json_object *app = json_object_object_get(product, "applicationId");
        if (!json_object_is_type(app, json_type_string) || json_object_get_string_len(app) != 16 ||
            strcasecmp(json_object_get_string(app), expected)) continue;
        json_object *list = json_object_object_get(product, "supportedLanguages");
        if (!list) continue;
        uint32_t found = store_language_mask(list);
        if (!found || (mask && mask != found)) {
            mask = 0;
            break;
        }
        mask = found;
    }
    json_object_put(page);
    return mask;
}

bool titleinfo_parse_store_s2e(const char *html, uint64_t id, char *url_key, size_t url_key_n, char *name,
                               size_t name_n) {
    if (url_key && url_key_n) url_key[0] = 0;
    if (name && name_n) name[0] = 0;
    json_object *page = NULL;
    json_object *state = store_apollo_state(html, &page);
    if (!state) return false;

    char expected[17];
    snprintf(expected, sizeof(expected), "%016llx", (unsigned long long)(id & ~0xfffull));
    bool ok = false;
    json_object_object_foreach(state, key, product) {
        if (strncmp(key, "Product:", 8) || !json_object_is_type(product, json_type_object)) continue;
        json_object *app = json_object_object_get(product, "applicationId");
        if (!json_object_is_type(app, json_type_string) || json_object_get_string_len(app) != 16 ||
            strcasecmp(json_object_get_string(app), expected)) continue;
        json_object *main_uk = json_object_object_get(product, "urlKey");
        const char *main_uk_s = json_object_is_type(main_uk, json_type_string) ? json_object_get_string(main_uk) : NULL;
        json_object *vars = json_object_object_get(product, "variations");
        if (!json_object_is_type(vars, json_type_array)) continue;
        for (size_t i = 0; i < json_object_array_length(vars); i++) {
            json_object *var = json_object_array_get_idx(vars, i);
            if (!json_object_is_type(var, json_type_object)) continue;
            json_object *pobj = json_object_object_get(var, "product");
            json_object *ref = json_object_is_type(pobj, json_type_object) ? json_object_object_get(pobj, "__ref") : NULL;
            if (!json_object_is_type(ref, json_type_string)) continue;
            json_object *cand = json_object_object_get(state, json_object_get_string(ref));
            if (!json_object_is_type(cand, json_type_object)) continue;
            json_object *plat = json_object_object_get(cand, "platform");
            json_object *pref = json_object_is_type(plat, json_type_object) ? json_object_object_get(plat, "__ref") : NULL;
            if (json_object_is_type(pref, json_type_string))
                plat = json_object_object_get(state, json_object_get_string(pref));
            json_object *code = json_object_is_type(plat, json_type_object) ? json_object_object_get(plat, "code") : NULL;
            if (!json_object_is_type(code, json_type_string) ||
                strcmp(json_object_get_string(code), "NINTENDO_SWITCH_2")) continue;
            json_object *nsuid = json_object_object_get(cand, "nsuid");
            if (!json_object_is_type(nsuid, json_type_string) ||
                strncmp(json_object_get_string(nsuid), "7001", 4)) continue;
            json_object *uk = json_object_object_get(cand, "urlKey");
            if (!json_object_is_type(uk, json_type_string)) continue;
            const char *uk_s = json_object_get_string(uk);
            size_t uk_l = (size_t)json_object_get_string_len(uk);
            if (!s2e_url_key_ok(uk_s, uk_l)) continue;
            if (main_uk_s && !strcmp(uk_s, main_uk_s)) continue;
            if (url_key && url_key_n) {
                if (uk_l >= url_key_n) continue;
                memcpy(url_key, uk_s, uk_l + 1);
            }
            if (name && name_n) {
                json_object *nm = json_object_object_get(cand, "name");
                if (json_object_is_type(nm, json_type_string))
                    plain_text(json_object_get_string(nm), (size_t)json_object_get_string_len(nm), name, name_n);
            }
            ok = true;
            break;
        }
        if (ok) break;
    }
    json_object_put(page);
    return ok;
}

static bool nintendo_host(const char *host) {
    for (const char *p = host; *p; p++)
        if (!strncasecmp(p, "nintendo", 8)) return true;
    return false;
}

int titleinfo_host_policy(const char *host, const char *path) {
    if (!nintendo_host(host)) return TITLEINFO_HOST_OTHER;
    if (!strcasecmp(host, "ec.nintendo.com") && !strncmp(path, "/apps/", 6)) return TITLEINFO_HOST_STORE;
    if (!strcasecmp(host, "www.nintendo.com") &&
        (!strncmp(path, "/pos-redirect/", 14) || !strncmp(path, "/us/pos-redirect/", 17) ||
         !strncmp(path, "/us/store/products/", 19)))
        return TITLEINFO_HOST_STORE;
    if (!strcasecmp(host, "assets.nintendo.com") &&
        (!strncmp(path, "/image/upload/", 14) || !strncmp(path, "/image/fetch/", 13)))
        return TITLEINFO_HOST_STORE;
    return TITLEINFO_HOST_REFUSED;
}

typedef struct {
    uint8_t *p;
    size_t n, cap;
    bool fail;
} Buf;

static void buf_put(void *ctx, void *data, int size) {
    Buf *b = ctx;
    if (b->fail || size <= 0) return;
    if (b->n + (size_t)size > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 65536;
        while (nc < b->n + (size_t)size) nc *= 2;
        uint8_t *np = realloc(b->p, nc);
        if (!np) {
            b->fail = true;
            return;
        }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->n, data, (size_t)size);
    b->n += (size_t)size;
}

static double icon_lanczos3(double x) {
    if (x < 0.0) x = -x;
    if (x < 1e-9) return 1.0;
    if (x >= 3.0) return 0.0;
    const double pi = 3.14159265358979323846;
    double px = pi * x;
    return (sin(px) / px) * (sin(px / 3.0) / (px / 3.0));
}

typedef struct {
    int first, n;
    double *w;
} IconTap;

static bool icon_taps(int src, int dst, IconTap *t, double **block) {
    double scale = (double)src / (double)dst;
    double k = scale > 1.0 ? scale : 1.0;
    double support = 3.0 * k;
    int maxn = (int)(2.0 * support) + 3;
    double *w = malloc((size_t)dst * (size_t)maxn * sizeof(double));
    if (!w) return false;
    for (int o = 0; o < dst; o++) {
        double center = (o + 0.5) * scale - 0.5;
        int first = (int)ceil(center - support);
        int last = (int)floor(center + support);
        if (first < 0) first = 0;
        if (last >= src) last = src - 1;
        if (last < first) {
            free(w);
            return false;
        }
        int taps = last - first + 1;
        if (taps > maxn) {
            free(w);
            return false;
        }
        t[o].first = first;
        t[o].n = taps;
        t[o].w = w + (size_t)o * (size_t)maxn;
        double sum = 0.0;
        for (int i = 0; i < taps; i++) {
            double weight = icon_lanczos3(((double)(first + i) - center) / k);
            t[o].w[i] = weight;
            sum += weight;
        }
        if (sum == 0.0) {
            free(w);
            return false;
        }
        for (int i = 0; i < taps; i++) t[o].w[i] /= sum;
    }
    *block = w;
    return true;
}

static unsigned char icon_u8(double v) {
    if (v <= 0.0) return 0;
    if (v >= 255.0) return 255;
    return (unsigned char)(v + 0.5);
}

bool titleinfo_icon_from_image(const uint8_t *data, size_t n, uint8_t **jpeg, size_t *jn) {
    *jpeg = NULL;
    *jn = 0;
    if (!data || !n || n > 64u * 1024 * 1024) return false;
    int w = 0, h = 0, c = 0;
    unsigned char *px = stbi_load_from_memory(data, (int)n, &w, &h, &c, 3);
    if (!px || w <= 0 || h <= 0) {
        stbi_image_free(px);
        return false;
    }
    int side = w < h ? w : h, x0 = (w - side) / 2, y0 = (h - side) / 2;
    const int S = TITLEINFO_ICON_SIZE;
    unsigned char *out = malloc((size_t)S * S * 3);
    unsigned char *tmp = malloc((size_t)side * (size_t)S * 3);
    IconTap *t = malloc((size_t)S * sizeof(*t));
    double *wt = NULL;
    if (!out || !tmp || !t || !icon_taps(side, S, t, &wt)) {
        free(wt);
        free(t);
        free(tmp);
        free(out);
        stbi_image_free(px);
        return false;
    }
    for (int y = 0; y < side; y++) {
        const unsigned char *row = px + ((size_t)(y0 + y) * (size_t)w + (size_t)x0) * 3;
        unsigned char *dst = tmp + (size_t)y * (size_t)S * 3;
        for (int x = 0; x < S; x++) {
            double r = 0.0, g = 0.0, b = 0.0;
            for (int i = 0; i < t[x].n; i++) {
                const unsigned char *s = row + (size_t)(t[x].first + i) * 3;
                double k = t[x].w[i];
                r += s[0] * k;
                g += s[1] * k;
                b += s[2] * k;
            }
            dst[x * 3 + 0] = icon_u8(r);
            dst[x * 3 + 1] = icon_u8(g);
            dst[x * 3 + 2] = icon_u8(b);
        }
    }
    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            double r = 0.0, g = 0.0, b = 0.0;
            for (int i = 0; i < t[y].n; i++) {
                const unsigned char *s = tmp + ((size_t)(t[y].first + i) * (size_t)S + (size_t)x) * 3;
                double k = t[y].w[i];
                r += s[0] * k;
                g += s[1] * k;
                b += s[2] * k;
            }
            unsigned char *d = out + ((size_t)y * (size_t)S + (size_t)x) * 3;
            d[0] = icon_u8(r);
            d[1] = icon_u8(g);
            d[2] = icon_u8(b);
        }
    }
    free(wt);
    free(t);
    free(tmp);
    stbi_image_free(px);
    Buf b = {0};
    int ok = stbi_write_jpg_to_func(buf_put, &b, S, S, 3, out, 90);
    free(out);
    if (!ok || b.fail || !b.n) {
        free(b.p);
        return false;
    }
    *jpeg = b.p;
    *jn = b.n;
    return true;
}

bool titleinfo_icon_fit(uint8_t **jpeg, size_t *jn, size_t max) {
    if (*jn <= max) return true;
    int w = 0, h = 0, c = 0;
    unsigned char *px = *jn <= 64u * 1024 * 1024 ? stbi_load_from_memory(*jpeg, (int)*jn, &w, &h, &c, 3) : NULL;
    if (!px) return false;
    for (int q = 85; q >= 40; q -= 5) {
        Buf b = {0};
        int ok = stbi_write_jpg_to_func(buf_put, &b, w, h, 3, px, q);
        if (ok && !b.fail && b.n && b.n <= max) {
            stbi_image_free(px);
            free(*jpeg);
            *jpeg = b.p;
            *jn = b.n;
            return true;
        }
        free(b.p);
    }
    stbi_image_free(px);
    return false;
}

bool titleinfo_baseline_jpeg(const uint8_t *d, size_t n, int size) {
    if (n < 4 || d[0] != 0xff || d[1] != 0xd8) return false;
    for (size_t i = 2; i + 9 < n;) {
        if (d[i] != 0xff) return false;
        uint8_t m = d[i + 1];
        if (m == 0xff) {
            i++;
            continue;
        }
        size_t len = (size_t)d[i + 2] << 8 | d[i + 3];
        if (m == 0xc0) {
            int h = d[i + 5] << 8 | d[i + 6], w = d[i + 7] << 8 | d[i + 8];
            return w == size && h == size && (d[i + 9] == 3 || d[i + 9] == 1);
        }
        if ((m >= 0xc1 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) || m == 0xda || len < 2) return false;
        i += 2 + len;
    }
    return false;
}

static uint64_t s1_counterpart(uint64_t id) {
    return (id >> 56) == 0x04 ? (id & 0x00fffffffffff000ull) | 0x0100000000000000ull : 0;
}

static bool fetch_text(const char *url, char **out, HttpsProgressFn progress, void *user, char *err, size_t errn) {
    *out = NULL;
    uint8_t *page = NULL;
    size_t n = 0;
    if (!plat_https_get(url, &page, &n, PAGE_MAX, progress, user, err, errn)) return false;
    char *text = realloc(page, n + 1);
    if (!text) {
        free(page);
        snprintf(err, errn, "Not enough memory.");
        return false;
    }
    text[n] = 0;
    *out = text;
    return true;
}

static void page_url(uint64_t id, char *out, size_t n) {
    snprintf(out, n, "https://switchbrew.org/w/index.php?title=%s&action=raw",
             (id >> 56) == 0x04 ? "Switch_2:_Title_list/Games" : "Title_list/Games");
}

bool titleinfo_fetch_name(uint64_t id, char *out, size_t outn, HttpsProgressFn progress, void *user, char *err,
                          size_t errn) {
    char url[160];
    page_url(id, url, sizeof(url));
    char *text = NULL;
    if (!fetch_text(url, &text, progress, user, err, errn)) return false;
    bool ok = titleinfo_parse_switchbrew(text, id, out, outn);
    if (!ok) {
        uint64_t s1 = s1_counterpart(id);
        if (s1) ok = titleinfo_parse_switchbrew(text, s1, out, outn);
    }
    free(text);
    if (!ok) snprintf(err, errn, "switchbrew's title list has no name for %016llX.", (unsigned long long)id);
    return ok;
}

bool titleinfo_fetch_icon(uint64_t id, uint8_t **jpeg, size_t *jn, char *name, size_t name_n, char *publisher,
                          size_t publisher_n, uint32_t *languages, HttpsProgressFn progress, void *user, char *err,
                          size_t errn) {
    *jpeg = NULL;
    *jn = 0;
    if (name && name_n) name[0] = 0;
    if (publisher && publisher_n) publisher[0] = 0;
    if (languages) *languages = 0;
    char url[1100], image[1100];
    uint64_t base = id & ~0xfffull, s1 = s1_counterpart(id);
    snprintf(url, sizeof(url), "https://ec.nintendo.com/apps/%016llx/US", (unsigned long long)base);
    char *text = NULL;
    bool used_s1 = false;
    if (!fetch_text(url, &text, progress, user, err, errn)) {
        if (!s1 || !strcmp(err, "已停止。")) return false;
        snprintf(url, sizeof(url), "https://ec.nintendo.com/apps/%016llx/US", (unsigned long long)s1);
        if (!fetch_text(url, &text, progress, user, err, errn)) return false;
        used_s1 = true;
    }
    bool found = titleinfo_parse_store_icon(text, image, sizeof(image));
    if (publisher && publisher_n) titleinfo_parse_store_publisher(text, publisher, publisher_n);
    if (languages) *languages = titleinfo_parse_store_languages(text, used_s1 ? s1 : base);
    if (used_s1) {
        char url_key[257] = "", s2_name[128] = "";
        if (titleinfo_parse_store_s2e(text, s1, url_key, sizeof(url_key), s2_name, sizeof(s2_name))) {
            if (name && name_n && s2_name[0]) snprintf(name, name_n, "%s", s2_name);
            snprintf(url, sizeof(url), "https://www.nintendo.com/us/store/products/%s/", url_key);
            char *s2_text = NULL, s2_err[200] = "";
            if (fetch_text(url, &s2_text, progress, user, s2_err, sizeof(s2_err))) {
                char s2_image[1100];
                if (titleinfo_parse_store_icon(s2_text, s2_image, sizeof(s2_image))) {
                    snprintf(image, sizeof(image), "%s", s2_image);
                    found = true;
                }
                if (publisher && publisher_n) {
                    char s2_pub[256];
                    if (titleinfo_parse_store_publisher(s2_text, s2_pub, sizeof(s2_pub)))
                        snprintf(publisher, publisher_n, "%s", s2_pub);
                }
                if (languages) {
                    uint32_t s2_lang = titleinfo_parse_store_languages(s2_text, s1);
                    if (s2_lang) *languages = s2_lang;
                }
                free(s2_text);
            } else if (!strcmp(s2_err, "已停止。")) {
                free(text);
                snprintf(err, errn, "%s", s2_err);
                return false;
            }
        }
    }
    free(text);
    if (!found) {
        snprintf(err, errn, "Nintendo's US store has no icon for %016llX.", (unsigned long long)id);
        return false;
    }
    uint8_t *img = NULL;
    size_t n = 0;
    if (!plat_https_get(image, &img, &n, ICON_MAX, progress, user, err, errn)) return false;
    if (titleinfo_baseline_jpeg(img, n, TITLEINFO_ICON_SIZE)) {
        *jpeg = img;
        *jn = n;
        return true;
    }
    bool ok = titleinfo_icon_from_image(img, n, jpeg, jn);
    free(img);
    if (!ok) snprintf(err, errn, "The store's icon could not be read.");
    return ok;
}
