// SPDX-License-Identifier: GPL-2.0-only
#include "guard.h"

#include <string.h>

#define PAGE 0x1000u
#define WINDOW 0x40000u

static const struct {
    uint32_t size;
    uint32_t site[AG_SITES];
    uint32_t vtable;
} PLANS[] = {
    {0x24e000, {0xedb88, 0xedc08, 0xede68}, 0x2b0ce0},
    {0x23e000, {0xddc78, 0xddcf8, 0xddf58}, 0x29ece0},
};

static uint32_t b(uint64_t from, uint64_t to) {
    return 0x14000000u | ((uint32_t)((int64_t)(to - from) >> 2) & 0x3ffffffu);
}
static uint32_t bl(uint64_t from, uint64_t to) { return b(from, to) | 0x80000000u; }
static uint32_t imm19(uint32_t op, uint64_t from, uint64_t to) {
    return op | (((uint32_t)((int64_t)(to - from) >> 2) & 0x7ffffu) << 5);
}
static uint64_t target26(uint32_t w, uint64_t at) {
    return at + (uint64_t)((int64_t)((uint64_t)(w & 0x3ffffffu) << 38) >> 36);
}
static uint32_t adrp(uint32_t reg, uint64_t from, uint64_t to) {
    const uint32_t pages = (uint32_t)((int64_t)((to & ~0xfffull) - (from & ~0xfffull)) >> 12);
    return 0x90000000u | reg | (pages & 3) << 29 | (pages >> 2 & 0x7ffffu) << 5;
}

static bool ends_code(uint32_t w) {
    return w == 0xd65f03c0u || w == 0xd65f0fffu || w == 0xd65f0bffu ||
           (w & 0xfc000000u) == 0x14000000u;
}

void ag_init(Ag *ag) {
    memset(ag, 0, sizeof(*ag));
    for (int i = 0; i < AG_SITES; i++) ag->id[i] = -1;
}

bool ag_keepable(uint64_t program_id) {
    const uint64_t space = program_id >> 56;
    return (space == 0x01 || space == 0x04) && !(program_id & 0x00ffffffffff0000ull) &&
           (program_id & 0xf000) == 0x1000;
}

int ag_keep(Ag *ag, const uint64_t *ids, int n) {
    if (ag->caves_in) return ag->nkeep;
    ag->nkeep = 0;
    for (int i = 0; i < n && ag->nkeep < AG_KEEP_MAX; i++) {
        bool dup = !ag_keepable(ids[i]);
        for (int k = 0; k < ag->nkeep && !dup; k++) dup = ag->keep[k] == ids[i];
        if (!dup) ag->keep[ag->nkeep++] = ids[i];
    }
    return ag->nkeep;
}

static AgStatus find_caves(Ag *ag, const AgOps *ops, uint64_t size, int count) {
    static uint32_t page[PAGE / 4];
    const uint64_t end = ag->base + size - PAGE, mid = ag->site[0] & ~(uint64_t)(PAGE - 1);
    int got = 0;
    for (uint64_t step = 0; step <= 2 * (WINDOW / PAGE) && got < count; step++) {
        const uint64_t away = (step + 1) / 2 * PAGE;
        if (!(step & 1) && mid < ag->base + away) continue;
        const uint64_t at = step & 1 ? mid + away : mid - away;
        if (at >= end) continue;
        if ((ag->result = ops->read(at, page, sizeof(page)))) return AG_READ_FAILED;
        for (size_t i = 1; i + 4 <= PAGE / 4 && got < count; i++) {
            if (page[i] | page[i + 1] | page[i + 2] | page[i + 3]) continue;
            if (!ends_code(page[i - 1])) continue;
            bool taken = false;
            for (int k = 0; k < ops->navoid && !taken; k++)
                taken = ops->avoid[k] + 16 > at + i * 4 && ops->avoid[k] < at + i * 4 + 16;
            if (taken) continue;
            ag->cave[got++] = at + i * 4;
            i += 3;
        }
    }
    return got == count ? AG_OK : AG_NO_ROOM;
}

enum { K_PLAIN, K_IMM19, K_ADRP, K_ADDLO };

typedef struct {
    uint32_t w;
    int kind, to;
} Ins;

static int put(Ins *ins, int *n, uint32_t w, int kind) {
    ins[*n] = (Ins){w, kind, -1};
    return (*n)++;
}

static int check_code(const Ag *ag, Ins *ins) {
    int n = 0, to_ret[5], nret = 0, to_match[AG_KEEP_MAX], nmatch = 0;
    put(ins, &n, 0x2a0003e8u, K_PLAIN);
    to_ret[nret++] = put(ins, &n, 0x35000000u, K_IMM19);
    put(ins, &n, 0xf9400269u, K_PLAIN);
    to_ret[nret++] = put(ins, &n, 0xb4000009u, K_IMM19);
    put(ins, &n, 0xf940012au, K_PLAIN);
    put(ins, &n, 0, K_ADRP);
    put(ins, &n, 0x9100016bu, K_ADDLO);
    put(ins, &n, 0xeb0b015fu, K_PLAIN);
    to_ret[nret++] = put(ins, &n, 0x54000001u, K_IMM19);
    put(ins, &n, 0xf9400929u, K_PLAIN);
    to_ret[nret++] = put(ins, &n, 0xb4000009u, K_IMM19);
    put(ins, &n, 0xf9402929u, K_PLAIN);
    to_ret[nret++] = put(ins, &n, 0xb4000009u, K_IMM19);
    put(ins, &n, 0xf9401529u, K_PLAIN);
    put(ins, &n, 0xf2709d3fu, K_PLAIN);
    int ret = -1;
    if (ag->nkeep) {
        int to_ret_ne = put(ins, &n, 0x54000001u, K_IMM19);
        put(ins, &n, 0xd378fd2au, K_PLAIN);
        put(ins, &n, 0x12003d2bu, K_PLAIN);
        put(ins, &n, 0x5140056bu, K_PLAIN);
        static const uint32_t SPACES[] = {0x01, 0x04};
        for (int s = 0; s < 2; s++) {
            int skip = -1;
            for (int k = 0; k < ag->nkeep; k++) {
                if (ag->keep[k] >> 56 != SPACES[s]) continue;
                if (skip < 0) {
                    put(ins, &n, 0x7100015fu | SPACES[s] << 10, K_PLAIN);
                    skip = put(ins, &n, 0x54000001u, K_IMM19);
                }
                put(ins, &n, 0x7100017fu | (uint32_t)((ag->keep[k] & 0xfff) << 10), K_PLAIN);
                to_match[nmatch++] = put(ins, &n, 0x54000000u, K_IMM19);
            }
            if (skip >= 0) ins[skip].to = n;
        }
        put(ins, &n, 0xeb09013fu, K_PLAIN);
        put(ins, &n, 0xd65f03c0u, K_PLAIN);
        const int match = put(ins, &n, 0xea09013fu, K_PLAIN);
        for (int i = 0; i < nmatch; i++) ins[to_match[i]].to = match;
        ins[to_ret_ne].to = n;
    }
    ret = put(ins, &n, 0xd65f03c0u, K_PLAIN);
    for (int i = 0; i < nret; i++) ins[to_ret[i]].to = ret;
    return n;
}

static int check_caves(int ninstr) { return (ninstr - 1 + 2) / 3; }

static void slot(int i, int ncheck, int *cave, int *word) {
    const int split = 3 * (ncheck - 1);
    *cave = i < split ? i / 3 : ncheck - 1;
    *word = i < split ? i % 3 : i - split;
}

static void assemble(Ag *ag, uint64_t vtable) {
    Ins ins[AG_MAX_CODE];
    const int n = check_code(ag, ins), ncheck = ag->ncaves - AG_SITES;
    const uint64_t *caves = ag->cave + AG_SITES;
    uint64_t at[AG_MAX_CODE];
    for (int i = 0; i < n; i++) {
        int c, w;
        slot(i, ncheck, &c, &w);
        at[i] = caves[c] + (uint64_t)w * 4;
    }
    for (int i = 0; i < n; i++) {
        uint32_t w = ins[i].w;
        if (ins[i].kind == K_IMM19) w = imm19(w, at[i], at[ins[i].to]);
        else if (ins[i].kind == K_ADRP) w = adrp(11, at[i], vtable);
        else if (ins[i].kind == K_ADDLO) w |= (uint32_t)(vtable & 0xfff) << 10;
        int c, k;
        slot(i, ncheck, &c, &k);
        ag->code[AG_SITES + c][k] = w;
    }
    for (int i = 0; i < ncheck - 1; i++) ag->code[AG_SITES + i][3] = b(caves[i] + 12, caves[i + 1]);
    for (int i = 0; i < AG_SITES; i++) {
        const uint64_t c = ag->cave[i], s = ag->site[i];
        ag->code[i][0] = bl(c, target26(ag->original[i], s));
        ag->code[i][1] = bl(c + 4, caves[0]);
        ag->code[i][2] = imm19(0x54000001u, c + 8, s + 4);
        ag->code[i][3] = b(c + 12, s + 8);
        ag->detour[i] = b(s, c);
    }
}

static AgStatus locate(Ag *ag, const AgOps *ops, uint64_t base, uint64_t size) {
    size_t p = 0;
    while (p < sizeof(PLANS) / sizeof(*PLANS) && PLANS[p].size != size) p++;
    if (p == sizeof(PLANS) / sizeof(*PLANS) || (base & (PAGE - 1))) return AG_UNKNOWN_FS;
    ag->base = base;
    for (int i = 0; i < AG_SITES; i++) {
        const uint64_t s = base + PLANS[p].site[i];
        uint32_t w[8], gate[3];
        if ((ag->result = ops->read(s - 0x14, w, sizeof(w)))) return AG_READ_FAILED;
        if (w[0] != 0xf9400033u || w[1] != 0xf9400800u || (w[2] & 0xff00001fu) != 0xb4000000u ||
            (w[5] & 0xfc000000u) != 0x94000000u || w[7] != 0xa9424ff4u)
            return AG_CHANGED;
        const uint64_t gateway = target26(w[6], s + 4);
        if ((w[6] & 0xfc000000u) != 0x14000000u || gateway < base + size - PAGE ||
            gateway > base + size - sizeof(gate))
            return AG_NOT_HOOKED;
        if ((ag->result = ops->read(gateway, gate, sizeof(gate)))) return AG_READ_FAILED;
        if (gate[0] != 0xd50324dfu || gate[1] != 0x58000070u || gate[2] != 0xd61f0200u) return AG_NOT_HOOKED;
        ag->site[i] = s;
        ag->original[i] = w[5];
    }
    Ins ins[AG_MAX_CODE];
    ag->ncaves = AG_SITES + check_caves(check_code(ag, ins));
    memset(ag->code, 0, sizeof(ag->code));
    const AgStatus st = find_caves(ag, ops, size, ag->ncaves);
    if (st == AG_OK) assemble(ag, base + PLANS[p].vtable);
    return st;
}

AgStatus ag_off(Ag *ag, const AgOps *ops) {
    AgStatus st = AG_OK;
    for (int i = AG_SITES - 1; i >= 0; i--) {
        if (ag->id[i] < 0) continue;
        const int rc = ops->remove(ag->id[i]);
        if (rc) {
            ag->result = rc;
            st = AG_REMOVE_FAILED;
        } else ag->id[i] = -1;
    }
    return st;
}

AgStatus ag_on(Ag *ag, const AgOps *ops, uint64_t base, uint64_t size) {
    static const uint32_t zero[4];
    if (ag_installed(ag) == AG_SITES) return AG_OK;
    ag->result = 0;
    if (!ag->caves_in) {
        AgStatus st = locate(ag, ops, base, size);
        if (st != AG_OK) return st;
        int ids[AG_MAX_CAVES], done = 0;
        for (; done < ag->ncaves && st == AG_OK; done++) {
            uint32_t now[4];
            ids[done] = -1;
            if ((ag->result = ops->install(ag->cave[done], zero, ag->code[done], 16, true, &ids[done])))
                st = AG_INSTALL_FAILED;
            else if ((ag->result = ops->read(ag->cave[done], now, sizeof(now)))) st = AG_READ_FAILED;
            else if (memcmp(now, ag->code[done], sizeof(now))) st = AG_INSTALL_FAILED;
        }
        if (st != AG_OK) {
            for (int i = done - 1; i >= 0; i--)
                if (ids[i] >= 0) ops->remove(ids[i]);
            return st;
        }
        ag->caves_in = true;
    }
    for (int i = 0; i < AG_SITES; i++) {
        if (ag->id[i] >= 0) continue;
        const int rc = ops->install(ag->site[i], &ag->original[i], &ag->detour[i], 4, false, &ag->id[i]);
        if (rc) {
            ag_off(ag, ops);
            ag->result = rc;
            return AG_INSTALL_FAILED;
        }
    }
    return AG_OK;
}

int ag_installed(const Ag *ag) {
    int n = 0;
    for (int i = 0; i < AG_SITES; i++) n += ag->id[i] >= 0;
    return n;
}

const char *ag_name(AgStatus status) {
    static const char *const names[] = {"ok", "unknown FS version", "kaiHEN's hooks not found", "FS's code differs",
                                        "no room", "reading FS failed", "patching FS failed", "unpatching FS failed"};
    return (unsigned)status < sizeof(names) / sizeof(*names) ? names[status] : "?";
}
