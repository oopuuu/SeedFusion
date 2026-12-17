/* SPDX-License-Identifier: GPL-2.0-only */
#include "region_core.h"
#include "compat/nsofile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REGION_PFS_MAX 64
#define REGION_IMG_PAD (32u * 1024 * 1024)
#define REGION_IMG_ROOM (4u * 1024 * 1024)

/* One 4-byte change. `offset` is relative to the start of main's decompressed
 * text segment (what the NSO calls mem[0] + offset in the image). `old_word`
 * and `new_word` are the little-endian 32-bit instructions. */
typedef struct {
    uint32_t offset;
    uint32_t old_word;
    uint32_t new_word;
} RegionWord;

typedef struct {
    uint64_t title_id;
    const char *name;
    const char *build; /* first 20 bytes of the NSO module ID, 40 hex chars */
    const RegionWord *words;
    int count;
} RegionRecipe;

/* FATAL FRAME II: Crimson Butterfly REMAKE (04005550254b8000), main build
 * 6A93DBF903DF74CF1CA8E1B7ABB576E78C5A9FC7. The 8 changes below are the
 * verified set from the switch-nup-repair case notes: region 0 (Japan) limits
 * languages to mask 0x3E7, which excludes both Chinese entries; returning 2
 * makes every language valid, and the six w21 fallbacks keep an unmatched
 * system language (-1) from indexing g_language[-1]. Region 2 (not 1) keeps
 * the save-directory selection identical to the player's existing saves. */
static const RegionWord FF2_WORDS[] = {
    {0x00FDB4D0u, 0xF004C768u, 0x52800040u}, /* adrp x8,...        -> mov w0, #2 */
    {0x00FDB4D4u, 0xF9425900u, 0xD65F03C0u}, /* ldr x0,[x8,#0x4b0] -> ret */
    {0x005BF224u, 0x12800015u, 0x52800035u}, /* mov w21, #-1       -> mov w21, #1 */
    {0x005BF250u, 0x12800015u, 0x52800035u},
    {0x005BF270u, 0x12800015u, 0x52800035u},
    {0x005BF354u, 0x12800015u, 0x52800035u},
    {0x005BF3D8u, 0x12800015u, 0x52800035u},
    {0x005BF43Cu, 0x12800015u, 0x52800035u},
};

static const RegionRecipe RECIPES[] = {
    {0x04005550254B8000ULL, "零 红蝶", "6A93DBF903DF74CF1CA8E1B7ABB576E78C5A9FC7", FF2_WORDS,
     (int)(sizeof(FF2_WORDS) / sizeof(*FF2_WORDS))},
};

#define RECIPE_COUNT ((int)(sizeof(RECIPES) / sizeof(*RECIPES)))

static const RegionRecipe *recipe_for(uint64_t title_id) {
    for (int i = 0; i < RECIPE_COUNT; i++)
        if (RECIPES[i].title_id == title_id) return &RECIPES[i];
    return NULL;
}

int region_recipe_count(void) { return RECIPE_COUNT; }

uint64_t region_recipe_title(int i) { return i >= 0 && i < RECIPE_COUNT ? RECIPES[i].title_id : 0; }

bool region_recipe_exists(uint64_t title_id) { return recipe_for(title_id) != NULL; }

const char *region_recipe_name(uint64_t title_id) {
    const RegionRecipe *r = recipe_for(title_id);
    return r ? r->name : NULL;
}

const char *region_recipe_build(uint64_t title_id) {
    const RegionRecipe *r = recipe_for(title_id);
    return r ? r->build : NULL;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint64_t align_up(uint64_t v, uint64_t to) { return (v + to - 1) & ~(to - 1); }

/* Same padded size the console's own ExeFS writer gives an image. */
static size_t exefs_image_size(size_t unpadded) {
    if (unpadded <= REGION_IMG_PAD) return REGION_IMG_PAD;
    size_t mib = (size_t)1 << 20;
    return (unpadded + mib - 1) / mib * mib + REGION_IMG_ROOM;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool build_matches(const uint8_t id[32], const char *hex) {
    if (strlen(hex) != 40) return false;
    for (int i = 0; i < 20; i++) {
        int a = hexval(hex[2 * i]), b = hexval(hex[2 * i + 1]);
        if (a < 0 || b < 0 || id[i] != (uint8_t)(a << 4 | b)) return false;
    }
    return true;
}

static void build_text(const uint8_t id[32], char out[41]) {
    for (int i = 0; i < 20; i++) snprintf(out + 2 * i, 3, "%02X", id[i]);
}

typedef struct {
    Pfs0Entry ent[REGION_PFS_MAX];
    int ne, main_i;
    NsoImage nso;
    bool nso_loaded;
} ExefsMain;

static void exefs_main_close(ExefsMain *x) {
    if (x->nso_loaded) nso_free(&x->nso);
    x->nso_loaded = false;
}

/* Parses exefs.nsp, finds "main" and loads its NSO, checking it belongs to
 * this recipe's build. On success the caller still has to call check_words(). */
static bool exefs_main_open(const uint8_t *exefs, size_t n, const RegionRecipe *rp, ExefsMain *out, bool *bad_build,
                            char *why, size_t whyn) {
    memset(out, 0, sizeof(*out));
    if (bad_build) *bad_build = false;
    out->ne = pfs0_list(exefs, n, out->ent, REGION_PFS_MAX);
    if (out->ne <= 0) {
        snprintf(why, whyn, "游戏文件不是可读的 ExeFS（PFS0）镜像");
        return false;
    }
    out->main_i = -1;
    for (int i = 0; i < out->ne; i++)
        if (!strcmp(out->ent[i].name, "main")) out->main_i = i;
    if (out->main_i < 0) {
        snprintf(why, whyn, "ExeFS 里没有 main 模块");
        return false;
    }
    const Pfs0Entry *e = &out->ent[out->main_i];
    if (e->offset > n || e->size > n - e->offset || e->size > (uint64_t)0x7fffffff) {
        snprintf(why, whyn, "main 模块超出游戏文件范围");
        return false;
    }
    char e2[160] = "";
    if (nso_load(exefs + e->offset, (size_t)e->size, &out->nso, e2, sizeof(e2)) != 0) {
        snprintf(why, whyn, "读不了 main 模块：%s", e2[0] ? e2 : "未知原因");
        return false;
    }
    out->nso_loaded = true;
    if (!build_matches(out->nso.build_id, rp->build)) {
        char got[41];
        build_text(out->nso.build_id, got);
        snprintf(why, whyn, "main 的 build ID 是 %s，这份补丁只对应 %s，不是同一版代码", got, rp->build);
        if (bad_build) *bad_build = true;
        return false;
    }
    return true;
}

/* Checks every target word; fills why with the exact offset when anything is
 * off, so a wrong build or another tool's edits are never written over. */
static RegionWords check_words(const ExefsMain *m, const RegionRecipe *rp, char *why, size_t whyn) {
    const NsoImage *nso = &m->nso;
    uint64_t text_end = (uint64_t)nso->mem[0] + nso->size[0];
    int old_n = 0, new_n = 0;
    for (int i = 0; i < rp->count; i++) {
        const RegionWord *w = &rp->words[i];
        uint64_t addr = (uint64_t)nso->mem[0] + w->offset;
        if (addr < nso->mem[0] || addr + 4 > text_end || addr + 4 > nso->image_size) {
            snprintf(why, whyn, "补丁地址 0x%08X 超出 main 的 text 段（%u 字节）", w->offset, nso->size[0]);
            return REGION_WORDS_MIXED;
        }
        uint32_t cur = rd32(nso->image + addr);
        if (cur == w->new_word) new_n++;
        else if (cur == w->old_word) old_n++;
        else {
            snprintf(why, whyn, "0x%08X 处的指令和预期不符（当前 %08X，期望 %08X 或 %08X）", w->offset, cur, w->old_word,
                     w->new_word);
            return REGION_WORDS_MIXED;
        }
    }
    if (old_n == rp->count) return REGION_WORDS_OLD;
    if (new_n == rp->count) return REGION_WORDS_NEW;
    snprintf(why, whyn, "目标指令有一部分已是补丁值、有一部分还是原值，状态不完整");
    return REGION_WORDS_MIXED;
}

RegionWords region_inspect(const uint8_t *exefs, size_t exefs_n, uint64_t title_id, char *why, size_t whyn) {
    if (why && whyn) why[0] = 0;
    const RegionRecipe *rp = recipe_for(title_id);
    if (!rp) {
        if (why && whyn) snprintf(why, whyn, "这个游戏还没有内置的区域补丁");
        return REGION_WORDS_BAD_RECIPE;
    }
    ExefsMain m;
    bool bad_build = false;
    if (!exefs_main_open(exefs, exefs_n, rp, &m, &bad_build, why, whyn)) {
        RegionWords st = bad_build ? REGION_WORDS_BAD_BUILD : REGION_WORDS_BAD_FILE;
        exefs_main_close(&m);
        return st;
    }
    RegionWords st = check_words(&m, rp, why, whyn);
    exefs_main_close(&m);
    return st;
}

typedef struct {
    const char *name;
    const uint8_t *data;
    size_t size;
} PfsOut;

/* Writes a fresh PFS0 image containing `n` files, zero-padded to at least
 * `min_size` on the same alignment stage_image_size() uses. */
static bool pfs0_build(PfsOut *f, int n, size_t min_size, uint8_t **out, size_t *out_n) {
    if (n <= 0 || n > REGION_PFS_MAX) return false;
    size_t strings = 0, data = 0;
    for (int i = 0; i < n; i++) {
        if (!f[i].name || !f[i].data || f[i].size > SIZE_MAX - data) return false;
        strings += strlen(f[i].name) + 1;
        data += f[i].size;
    }
    size_t head = 0x10 + 0x18 * (size_t)n + strings;
    size_t padded_head = (size_t)align_up(head, 0x20);
    size_t names_size = strings + (padded_head - head);
    size_t unpadded = padded_head + data;
    size_t total = exefs_image_size(unpadded);
    if (total < min_size) total = min_size;
    uint8_t *img = calloc(1, total);
    if (!img) return false;
    memcpy(img, "PFS0", 4);
    wr32(img + 4, (uint32_t)n);
    wr32(img + 8, (uint32_t)names_size);
    size_t so = 0, dofs = 0;
    for (int i = 0; i < n; i++) {
        uint8_t *e = img + 0x10 + 0x18 * (size_t)i;
        uint64_t at = dofs;
        uint64_t sz = f[i].size;
        for (int b = 0; b < 8; b++) {
            e[b] = (uint8_t)(at >> (8 * b));
            e[8 + b] = (uint8_t)(sz >> (8 * b));
        }
        wr32(e + 16, (uint32_t)so);
        memcpy(img + 0x10 + 0x18 * (size_t)n + so, f[i].name, strlen(f[i].name) + 1);
        so += strlen(f[i].name) + 1;
        memcpy(img + padded_head + dofs, f[i].data, f[i].size);
        dofs += f[i].size;
    }
    *out = img;
    *out_n = total;
    return true;
}

bool region_build(const uint8_t *exefs, size_t exefs_n, uint64_t title_id, bool to_new, uint8_t **out, size_t *out_n,
                  char *err, size_t errn) {
    *out = NULL;
    *out_n = 0;
    const RegionRecipe *rp = recipe_for(title_id);
    if (!rp) {
        snprintf(err, errn, "这个游戏还没有内置的区域补丁。");
        return false;
    }
    ExefsMain m;
    char why[240] = "";
    if (!exefs_main_open(exefs, exefs_n, rp, &m, NULL, why, sizeof(why))) {
        snprintf(err, errn, "%s", why);
        exefs_main_close(&m);
        return false;
    }
    RegionWords st = check_words(&m, rp, why, sizeof(why));
    RegionWords want = to_new ? REGION_WORDS_OLD : REGION_WORDS_NEW;
    if (st != want) {
        snprintf(err, errn, "%s", why[0] ? why : (to_new ? "目标指令已经不是原样，无法写入补丁。" : "目标指令不是补丁值，无法还原。"));
        exefs_main_close(&m);
        return false;
    }
    for (int i = 0; i < rp->count; i++) {
        const RegionWord *w = &rp->words[i];
        uint64_t addr = (uint64_t)m.nso.mem[0] + w->offset;
        wr32(m.nso.image + addr, to_new ? w->new_word : w->old_word);
    }
    /* Every target lives in text (segment 0); size does not change. */
    uint8_t *built = NULL;
    size_t built_n = 0;
    if (nso_build(&m.nso, 1u << 0, &built, &built_n) != 0 || !built) {
        snprintf(err, errn, "重新打包 main 模块失败。");
        free(built);
        exefs_main_close(&m);
        return false;
    }
    /* Verify the rebuilt module loads again and carries the wanted words. */
    NsoImage chk;
    char e2[160] = "";
    bool ok = nso_load(built, built_n, &chk, e2, sizeof(e2)) == 0;
    if (ok) {
        ok = memcmp(chk.build_id, m.nso.build_id, 32) == 0;
        for (int i = 0; ok && i < rp->count; i++) {
            const RegionWord *w = &rp->words[i];
            uint64_t addr = (uint64_t)chk.mem[0] + w->offset;
            uint32_t expect = to_new ? w->new_word : w->old_word;
            if (addr + 4 > (uint64_t)chk.mem[0] + chk.size[0] || rd32(chk.image + addr) != expect) ok = false;
        }
        nso_free(&chk);
    }
    if (!ok) {
        snprintf(err, errn, "重新打包后的 main 校验没通过，未生成新文件。");
        free(built);
        exefs_main_close(&m);
        return false;
    }
    PfsOut files[REGION_PFS_MAX];
    for (int i = 0; i < m.ne; i++) {
        files[i].name = m.ent[i].name;
        if (i == m.main_i) {
            files[i].data = built;
            files[i].size = built_n;
        } else {
            files[i].data = exefs + m.ent[i].offset;
            files[i].size = (size_t)m.ent[i].size;
        }
    }
    bool packed = pfs0_build(files, m.ne, exefs_n, out, out_n);
    if (!packed) snprintf(err, errn, "内存不足，无法生成新的 ExeFS 镜像。");
    free(built);
    exefs_main_close(&m);
    return packed;
}
