// SPDX-License-Identifier: GPL-2.0-only
#include "home.h"
#include "home_prebuild.h"
#include "wb.h"
#include "sigcmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat/nsofile.h"
#include "crypto.h"
#include "hosts.h"
#include "nsp.h"
#include "nup.h"
#include "nupkg.h"
#include "pkg.h"
#include "stage.h"
#include "model.h"
#include "stand.h"

#define MAX_METAS 2
#define STORAGE_NAND 4
#define STORAGE_SD 5
#define CHUNK (4u << 20)
#define CODEINFO_ENTRY (0x20 + 0x1a4)
#define CONTROL_MAX (64u << 20)
#define META_MAX (256u << 10)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> 8 * i); }

static void hex(const uint8_t *b, size_t n, char *out) {
    static const char D[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = D[b[i] >> 4]; out[2 * i + 1] = D[b[i] & 15]; }
    out[2 * n] = 0;
}

static int nib(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool unhex(const char *s, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int a = nib(s[2 * i]), b = a < 0 ? -1 : nib(s[2 * i + 1]);
        if (b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

static int generation(const uint8_t *h) {
    int g = h[0x206] > h[0x220] ? h[0x206] : h[0x220];
    return g > 0 ? g - 1 : 0;
}

typedef struct {
    Pkg *pkg;
    int entry;
    uint8_t id[16];
    uint64_t size;
    bool convert;
    bool cartridge;
    bool plain;
    bool program;
    bool donor_sig;
    uint64_t program_id;
} Item;

typedef struct {
    uint8_t key[16];
    uint32_t version;
    uint8_t *cnmt;
    size_t cnmt_size;
    int item;
} Meta;

typedef struct {
    uint64_t program;
    uint8_t entry[CODEINFO_ENTRY];
} CodeInfo;

typedef struct {
    uint64_t id;
    char name[64];
    uint8_t *npdm;
    size_t n;
    uint8_t info[0x1a4];
} Donor;

typedef struct {
    VfsFile *f[2];
    Pkg *pkg[2];
    Meta metas[MAX_METAS];
    int meta_count;
    Item *items;
    int item_count, item_cap;
    uint64_t *programs;
    int program_count, program_cap;
    CodeInfo *infos;
    int info_count, info_cap;
    HomeInstall info;
    Donor donor;
    uint8_t *fitted_npdm;
    size_t fitted_npdm_n;
    bool device_save;
    int64_t device_size, device_journal;
    uint8_t *stand_game;
    size_t stand_game_n;
    unsigned stand_slots;
    const uint8_t *icon;
    size_t icon_n;
    bool icon_used, icon_kept;
    HomeTarget t;
    uint8_t (*console)[24];
    int console_n, console_cap;
    bool *keep;
} Job;

static bool console_room(Job *j, int need) {
    int cap = j->console_cap;
    return grow(&j->keep, &cap, need, sizeof(bool)) && grow(&j->console, &j->console_cap, need, 24);
}

static CodeInfo *info_add(Job *j) {
    return grow(&j->infos, &j->info_cap, j->info_count + 1, sizeof(CodeInfo)) ? &j->infos[j->info_count++] : NULL;
}

static bool exefs_npdm(Nca *n, uint8_t **out, size_t *size, uint64_t *room);
static bool find_donor(const uint8_t *game, size_t gn, uint64_t room, bool s1, Donor *d, char *why, size_t whyn);
static bool job_target(Job *j, const HomeTarget *t, char *err, size_t errn);

static bool patches_ready(char *err, size_t errn) {
    if (klfs_level() < 1) {
        snprintf(err, errn, "主页上的游戏需要 kaiHEN 的 LayeredFS，当前未开启。");
        return false;
    }
    SigSource src = plat_signature_source();
    if (src == SIGSRC_HEN) return true;
    if (src == SIGSRC_PLUGIN) {
        int put = plat_signature_plugin_install();
        if (put > 0) app_log("HOME: a new build of the signature patch plugin is on SD:" SIGCMD_PLUGIN_FILE
                             " for the next start");
        else if (put < 0) app_log("ERROR HOME: SD:" SIGCMD_PLUGIN_FILE " could not be written: %s", vfs_last_error());
        return true;
    }
    if (klfs_level() < 3) {
        snprintf(err, errn, "主页上的游戏需要 kaiHEN 20261201.1 或更新版本。");
        return false;
    }
    int put = plat_signature_plugin_install();
    if (put >= 0) app_log("HOME: signature patch plugin %s SD:" SIGCMD_PLUGIN_FILE, put ? "put on" : "already on");
    else app_log("ERROR HOME: SD:" SIGCMD_PLUGIN_FILE " could not be written: %s", vfs_last_error());
    bool old_hen = src == SIGSRC_PLUGIN_OLD_HEN || plat_hen_protocol() < 14;
    if (put < 0)
        snprintf(err, errn, "主页上的游戏需要 SeedSwap 的签名补丁插件，但它没能写入 SD 卡（SD:" SIGCMD_PLUGIN_FILE "）。");
    else if (old_hen)
        snprintf(err, errn, "主页上的游戏需要 kaiHEN 20261201.1 或更新版本。请更新 kaiHEN 后重启主机。");
    else if (src == SIGSRC_PLUGIN_OUTDATED)
        snprintf(err, errn, "SD 卡上已有更新版本的 SeedSwap 签名补丁插件。重启主机后生效。");
    else if (src == SIGSRC_PLUGIN_NO_FS && !put)
        snprintf(err, errn, "SeedSwap 无法把 FS 进程交给它的签名补丁插件。请重启主机；若再次出现，请查看 SD:" SIGCMD_STATUS_FILE "。");
    else
        snprintf(err, errn, "主页上的游戏需要 SeedSwap 的签名补丁插件，现在已经在 SD 卡上：重启主机即可。");
    return false;
}

static int vfs_cb(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) == 0 && got == n ? 0 : -1;
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static void job_close(Job *j) {
    free(j->donor.npdm);
    free(j->fitted_npdm);
    free(j->stand_game);
    for (int i = 0; i < j->meta_count; i++) free(j->metas[i].cnmt);
    free(j->items);
    free(j->programs);
    free(j->infos);
    free(j->console);
    free(j->keep);
    if (j->pkg[1] && j->pkg[1] != j->pkg[0]) pkg_close(j->pkg[1]);
    pkg_close(j->pkg[0]);
    for (int i = 0; i < 2; i++)
        if (j->f[i]) vfs_close(j->f[i]);
    memset(j, 0, sizeof(*j));
}

static uint8_t *cnmt_read(Pkg *p, int entry, size_t *size) {
    Nca n;
    char err[240];
    if (!nca_open(p, entry, &n, err, sizeof(err))) return NULL;
    NcaSection s;
    uint8_t *pfs = NULL, *out = NULL;
    uint64_t pfs_off = 0, pfs_size = 0;
    if (nca_section(&n, 1, 0, &s)) {
        pfs_off = rd64(s.fs + 0x40);
        pfs_size = rd64(s.fs + 0x48);
    }
    if (pfs_size >= 0x10 && pfs_size <= 1024 * 1024 && (pfs = malloc((size_t)pfs_size)) &&
        nca_section_read(&n, &s, pfs_off, pfs, (size_t)pfs_size) && !memcmp(pfs, "PFS0", 4)) {
        Pfs0Entry inner[8];
        int count = pfs0_list(pfs, (size_t)pfs_size, inner, 8);
        for (int k = 0; k < count && !out; k++)
            if (ends_with(inner[k].name, ".cnmt") && inner[k].size >= 0x20 && inner[k].offset + inner[k].size <= pfs_size &&
                (out = malloc((size_t)inner[k].size))) {
                memcpy(out, pfs + inner[k].offset, (size_t)inner[k].size);
                *size = (size_t)inner[k].size;
            }
    }
    free(pfs);
    nca_close(&n);
    return out;
}

static int add_item(Job *j, Pkg *p, int entry, const uint8_t id[16], char *err, size_t errn) {
    for (int i = 0; i < j->item_count; i++)
        if (!memcmp(j->items[i].id, id, 16)) return i;
    if (!grow(&j->items, &j->item_cap, j->item_count + 1, sizeof(Item))) {
        snprintf(err, errn, "Not enough memory.");
        return -1;
    }
    Nca n;
    char e2[240];
    if (!nca_open(p, entry, &n, e2, sizeof(e2))) {
        snprintf(err, errn, "%s", e2);
        return -1;
    }
    Item *it = &j->items[j->item_count];
    memset(it, 0, sizeof(*it));
    it->pkg = p;
    it->entry = entry;
    memcpy(it->id, id, 16);
    it->size = n.size;
    static const uint8_t zero[16];
    it->convert = memcmp(n.header + 0x230, zero, 16) != 0;
    it->cartridge = n.header[0x204] == 1;
    it->plain = n.e->plain;
    it->program = n.header[0x205] == NCA_PROGRAM;
    it->program_id = rd64(n.header + 0x210);
    nca_close(&n);
    return j->item_count++;
}

static bool add_meta(Job *j, Pkg *p, const PkgMeta *want, char *err, size_t errn) {
    for (int e = 0; e < p->count; e++) {
        const PkgEntry *pe = &p->entries[e];
        if (!pe->nca || pe->content_type != NCA_META) continue;
        size_t size = 0;
        uint8_t *c = cnmt_read(p, e, &size);
        if (!c) continue;
        if (rd64(c) != want->title_id || c[0xc] != want->type || rd32(c + 8) != want->version) {
            free(c);
            continue;
        }
        uint8_t id[16];
        if (strlen(pe->name) < 32 || !unhex(pe->name, id, 16)) {
            free(c);
            snprintf(err, errn, "The content list file %s is not named by its ID.", pe->name);
            return false;
        }
        Meta *m = &j->metas[j->meta_count++];
        m->cnmt = c;
        m->cnmt_size = size;
        m->version = want->version;
        memset(m->key, 0, 16);
        wr64(m->key, want->title_id);
        wr32(m->key + 8, want->version);
        m->key[12] = want->type;
        uint16_t ext = rd16(c + 0xe), records = rd16(c + 0x10);
        if (0x20u + ext + 0x38u * records > size) {
            snprintf(err, errn, "The content list in %s is cut short.", pe->name);
            return false;
        }
        if ((m->item = add_item(j, p, e, id, err, errn)) < 0) return false;
        for (unsigned r = 0; r < records; r++) {
            const uint8_t *rec = c + 0x20 + ext + 0x38 * r;
            if (rec[0x36] == 6) continue;
            PkgContent pc = {0};
            memcpy(pc.id, rec + 0x20, 16);
            int entry = pkg_content_entry(p, &pc);
            if (entry < 0) {
                char name[33];
                hex(pc.id, 16, name);
                snprintf(err, errn, "The dump lacks %s.nca, which its content list names; the dump is incomplete.", name);
                return false;
            }
            if (add_item(j, p, entry, pc.id, err, errn) < 0) return false;
        }
        return true;
    }
    snprintf(err, errn, "The content list of %016llx cannot be read from the dump.", (unsigned long long)want->title_id);
    return false;
}

static bool job_open(const char *base_path, const char *update_path, const char *keys_path, Job *j, char *err,
                     size_t errn) {
    memset(j, 0, sizeof(*j));
    if (nup_is_name(base_path) || (update_path && nup_is_name(update_path))) {
        snprintf(err, errn, "A .nup holds the game's files, not the packages HOME needs. Add it to the library instead.");
        return false;
    }
    char *keys = keys_read(keys_path);
    const char *paths[2] = {base_path, update_path && update_path[0] && strcmp(update_path, base_path) ? update_path : NULL};
    char e2[300];
    bool ok = true;
    for (int i = 0; ok && i < 2; i++) {
        if (!paths[i]) continue;
        j->f[i] = vfs_open(VFS_SD, paths[i], false);
        if (!j->f[i]) {
            snprintf(err, errn, "%s cannot be opened (%s).", base_name(paths[i]), vfs_last_error());
            ok = false;
        } else if (!(j->pkg[i] = pkg_open(vfs_cb, j->f[i], (uint64_t)vfs_size(j->f[i]), keys, e2, sizeof(e2)))) {
            snprintf(err, errn, "%s: %s", base_name(paths[i]), e2);
            ok = false;
        }
    }
    if (keys) memset(keys, 0, strlen(keys));
    free(keys);
    if (!ok) {
        job_close(j);
        return false;
    }
    Pkg *base = j->pkg[0], *upd = j->pkg[1] ? j->pkg[1] : base;
    const PkgMeta *app = pkg_meta(base, META_APPLICATION, 0), *patch = NULL;
    if (!app) {
        snprintf(err, errn, "%s holds no base game.", base_name(base_path));
        job_close(j);
        return false;
    }
    for (int k = 0; pkg_meta(upd, META_PATCH, k); k++)
        if (pkg_meta(upd, META_PATCH, k)->other_id == app->title_id) patch = pkg_meta(upd, META_PATCH, k);
    if (j->pkg[1] && !patch) {
        snprintf(err, errn, "%s is not an update for %016llx.", base_name(update_path), (unsigned long long)app->title_id);
        job_close(j);
        return false;
    }
    if (!add_meta(j, base, app, err, errn) || (patch && !add_meta(j, upd, patch, err, errn))) {
        job_close(j);
        return false;
    }
    HomeInstall *in = &j->info;
    in->app_id = app->title_id;
    in->version = patch ? patch->version : app->version;
    bool s2_edition = false;
    for (int i = 0; i < j->item_count; i++)
        if (j->items[i].program && (j->items[i].program_id >> 56) == 0x04 && (j->items[i].program_id & 0xfff) > 0)
            s2_edition = true;
    PkgControl ctl;
    if (pkg_control(base, patch ? upd : NULL, s2_edition ? 1 : 0, &ctl)) {
        snprintf(in->name, sizeof(in->name), "%s", ctl.name);
        snprintf(in->display_version, sizeof(in->display_version), "%s", ctl.display_version);
        j->device_size = (int64_t)ctl.save_device;
        j->device_journal = (int64_t)ctl.save_device_journal;
        pkg_control_free(&ctl);
    }
    if (!in->name[0]) nsp_name_from_file(base_path, in->name, sizeof(in->name));
    if (!in->name[0]) snprintf(in->name, sizeof(in->name), "%016llx", (unsigned long long)app->title_id);
    for (int i = 0; i < j->item_count; i++) {
        Item *it = &j->items[i];
        in->contents++;
        in->bytes += (int64_t)it->size;
        in->converted += it->convert;
        if (it->plain && !it->pkg->have_header_key) {
            snprintf(err, errn, "This game's files are not encrypted. prod.keys is needed to put them on HOME "
                                "(SD:/switch/prod.keys).");
            job_close(j);
            return false;
        }
        if (!it->program || !(it->convert || it->cartridge || it->plain)) continue;
        if (it->plain) {
            Nca n;
            memset(&n, 0, sizeof(n));
            uint8_t *npdm = NULL;
            size_t nn = 0;
            uint64_t room = 0;
            char why[300];
            bool opened = nca_open(it->pkg, it->entry, &n, e2, sizeof(e2));
            bool read = opened && exefs_npdm(&n, &npdm, &nn, &room);
            bool own_sig = read && npdm_signs_header(npdm, nn, n.header);
            if (opened) nca_close(&n);
            bool s2 = (it->program_id >> 56) == 0x04;
            if (read && npdm_acid_key_bits(npdm, nn) == 3072) s2 = true;
            if (!read && s2) {
                free(npdm);
                snprintf(err, errn, "The game's main.npdm can't be read.");
                job_close(j);
                return false;
            }
            if (s2 || (read && !own_sig)) {
                it->donor_sig = true;
                if (!j->donor.npdm) {
                    if (!s2) app_log("HOME: %016llx: the dump's signature does not hold", (unsigned long long)it->program_id);
                    bool found = find_donor(npdm, nn, room, !s2, &j->donor, why, sizeof(why));
                    if (!found) {
                        free(npdm);
                        snprintf(err, errn, "%s", why);
                        job_close(j);
                        return false;
                    }
                    snprintf(in->signer, sizeof(in->signer), "%s", j->donor.name);
                    app_log("HOME: %016llx starts with the signature of host %016llx (%s)",
                            (unsigned long long)it->program_id, (unsigned long long)j->donor.id, j->donor.name);
                }
            }
            if (!j->device_save && read) j->device_save = npdm_wants_device_save(npdm, nn);
            free(npdm);
        }
        in->code_infos++;
        bool known = false;
        for (int k = 0; k < j->program_count; k++) known |= j->programs[k] == it->program_id;
        if (!known && grow(&j->programs, &j->program_cap, j->program_count + 1, sizeof(uint64_t)))
            j->programs[j->program_count++] = it->program_id;
    }
    return true;
}

static void ini_path(uint64_t app, char *out, size_t n) {
    snprintf(out, n, "%s/%016llx.ini", HOME_DIR, (unsigned long long)app);
}

static void old_codeinfo_path(uint64_t program, char *out, size_t n) {
    snprintf(out, n, HOME_OLD_CODEINFO_DIR "/%016llx.bin", (unsigned long long)program);
}

static void kept_dir(uint64_t app, char *out, size_t n) {
    snprintf(out, n, "%s/%016llx", HOME_DIR, (unsigned long long)app);
}

static void kept_path(uint64_t app, const uint8_t id[16], char *out, size_t n) {
    char h[33];
    hex(id, 16, h);
    snprintf(out, n, "%s/%016llx/%s.nca", HOME_DIR, (unsigned long long)app, h);
}

static bool write_whole(const char *path, const void *data, size_t n) {
    if (vfs_stat(VFS_SD, path, NULL, NULL) == 0) vfs_delete(VFS_SD, path);
    VfsFile *f = vfs_create(VFS_SD, path, (int64_t)n) == 0 ? vfs_open(VFS_SD, path, true) : NULL;
    bool ok = f && vfs_write(f, 0, data, n) == 0 && vfs_flush(f) == 0;
    if (f) vfs_close(f);
    return ok;
}

static bool write_ini(const Job *j, bool complete) {
    size_t cap = 1024 + (size_t)(j->item_count + j->meta_count + j->program_count) * 48 + (size_t)j->console_n * 128;
    char *t = malloc(cap), line[64];
    if (!t) return false;
    const HomeInstall *in = &j->info;
    snprintf(t, cap,
             "app=%016llx\nversion=%u\ndisplay_version=%s\nname=%s\nsigner=%s\ncomplete=%d\ncontents=%d\nbytes=%lld\n"
             "converted=%d\ncode_infos=%d\nwhere=%s\nfiles=%s\n",
             (unsigned long long)in->app_id, in->version, in->display_version, in->name, in->signer, complete ? 1 : 0,
             in->contents, (long long)in->bytes, in->converted, in->code_infos, in->where == HOME_NAND ? "nand" : "sd",
             in->files_sd ? "sd" : "installed");
    for (int i = 0; i < j->meta_count; i++) {
        char h[33];
        hex(j->metas[i].key, 16, h);
        snprintf(line, sizeof(line), "key=%s\n", h);
        strcat(t, line);
    }
    for (int i = 0; i < j->item_count; i++) {
        char h[33];
        hex(j->items[i].id, 16, h);
        snprintf(line, sizeof(line), "content=%s\n", h);
        strcat(t, line);
    }
    for (int i = 0; i < j->program_count; i++) {
        snprintf(line, sizeof(line), "codeinfo=%016llx\n", (unsigned long long)j->programs[i]);
        strcat(t, line);
    }
    for (int i = 0; i < j->console_n; i++) {
        char h[49];
        hex(j->console[i], 24, h);
        snprintf(line, sizeof(line), "console=%s\n", h);
        strcat(t, line);
        if (!j->keep[i]) continue;
        snprintf(line, sizeof(line), "beside=%s\n", h);
        strcat(t, line);
    }
    char path[96];
    ini_path(in->app_id, path, sizeof(path));
    bool ok = mkdirs(VFS_SD, HOME_DIR) && write_text(VFS_SD, path, t);
    free(t);
    return ok;
}

static uint8_t *ini_records(const char *t, const char *name, int *n) {
    size_t nl = strlen(name);
    int cap = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) cap += !strncmp(l, name, nl);
    uint8_t *r = malloc(24 * (size_t)(cap + 1));
    *n = 0;
    for (const char *l = t; r && l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (!strncmp(l, name, nl) && unhex(l + nl, r + 24 * *n, 24)) (*n)++;
    return r;
}

static int push_entry(uint64_t app, const uint8_t *keys, int n, const char *ini) {
    int nb = 0;
    uint8_t *b = ini ? ini_records(ini, "beside=", &nb) : NULL;
    int r = home_record_push_with(app, (const uint8_t (*)[16])keys, n, (const uint8_t (*)[24])b, nb);
    free(b);
    return r;
}

static bool parse_install(const char *text, HomeInstall *out) {
    memset(out, 0, sizeof(*out));
    char v[160];
    if (!ini_get(text, "app", v, sizeof(v))) return false;
    out->app_id = strtoull(v, NULL, 16);
    out->version = (uint32_t)ini_get_i64(text, "version", 0);
    if (ini_get(text, "display_version", v, sizeof(v)))
        snprintf(out->display_version, sizeof(out->display_version), "%s", v);
    if (ini_get(text, "name", v, sizeof(v))) snprintf(out->name, sizeof(out->name), "%s", v);
    if (ini_get(text, "signer", v, sizeof(v))) snprintf(out->signer, sizeof(out->signer), "%s", v);
    out->complete = ini_get_i64(text, "complete", 0) == 1;
    out->contents = (int)ini_get_i64(text, "contents", 0);
    out->bytes = ini_get_i64(text, "bytes", 0);
    out->converted = (int)ini_get_i64(text, "converted", 0);
    out->code_infos = (int)ini_get_i64(text, "code_infos", 0);
    out->where = ini_get(text, "where", v, sizeof(v)) && !strcmp(v, "nand") ? HOME_NAND : HOME_SD;
    out->files_sd = ini_get(text, "files", v, sizeof(v)) && !strcmp(v, "sd");
    for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        uint8_t k[16];
        if (!strncmp(l, "key=", 4) && unhex(l + 4, k, 16) && k[12] == META_AOC) out->dlc++;
    }
    return out->app_id != 0;
}

bool home_is_ours(uint64_t app) {
    char path[96];
    ini_path(app & ~0xFFFull, path, sizeof(path));
    return vfs_stat(VFS_SD, path, NULL, NULL) == 0;
}

int home_list(HomeInstall **out, int *cap) {
    VfsEntry *e = NULL;
    int count = 0, n = 0;
    if (vfs_list(VFS_SD, HOME_DIR, &e, &count)) return 0;
    for (int i = 0; i < count; i++) {
        if (e[i].is_dir || !ends_with(e[i].name, ".ini")) continue;
        if (!grow(out, cap, n + 1, sizeof(HomeInstall))) break;
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", HOME_DIR, e[i].name);
        char *t = read_text(VFS_SD, path, 64 * 1024);
        if (t && parse_install(t, &(*out)[n])) n++;
        free(t);
    }
    free(e);
    return n;
}

bool home_move(uint64_t app, HomeWhere to, ProgressFn cb, HomeInstall *out, char *err, size_t errn) {
    app &= ~0xfffull;
    char path[96];
    ini_path(app, path, sizeof(path));
    char *t = read_text(VFS_SD, path, 64 * 1024);
    HomeInstall in;
    if (!t || !parse_install(t, &in)) {
        snprintf(err, errn, "SeedSwap did not install %016llx, so it does not move it.", (unsigned long long)app);
        free(t);
        return false;
    }
    if (!in.complete) {
        snprintf(err, errn, "Its install didn't finish. Remove it from HOME first.");
        free(t);
        return false;
    }
    if (in.where == to) {
        if (out) *out = in;
        free(t);
        return true;
    }
    int nk = 0, nc = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        if (!strncmp(l, "key=", 4)) nk++;
        else if (!strncmp(l, "content=", 8)) nc++;
    }
    uint8_t (*keys)[16] = calloc((size_t)nk, 16), (*contents)[16] = calloc((size_t)nc, 16);
    bool ok = keys && contents, moved = false, stopped = false;
    int r = 0;
    char *orig = NULL;
    if (ok) {
        int ki = 0, ci = 0;
        for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
            if (!strncmp(l, "key=", 4) && ki < nk) {
                if (!unhex(l + 4, keys[ki], 16)) ok = false;
                else ki++;
            } else if (!strncmp(l, "content=", 8) && ci < nc) {
                if (!unhex(l + 8, contents[ci], 16)) ok = false;
                else ci++;
            }
        }
        ok = ok && ki == nk && ci == nc;
    }
    if (!ok) {
        snprintf(err, errn, "Its install list cannot be read.");
        goto done;
    }
    int64_t free_bytes = -1;
    if (!home_where_ready(to, &free_bytes, err, errn)) goto done;
    if (free_bytes >= 0 && free_bytes < in.bytes + HOME_SPARE) {
        char need[32], have[32];
        fmt_bytes(in.bytes + HOME_SPARE, need, sizeof(need));
        fmt_bytes(free_bytes, have, sizeof(have));
        snprintf(err, errn, "It needs %s %s; %s is free.", need, home_where_name(to), have);
        goto done;
    }
    if (!(orig = malloc(strlen(t) + 1))) {
        snprintf(err, errn, "Not enough memory.");
        goto done;
    }
    strcpy(orig, t);
    ini_text_set(&t, "where", to == HOME_NAND ? "nand" : "sd");
    if (!write_text(VFS_SD, path, t)) {
        snprintf(err, errn, "Its install list could not be written (%s).", vfs_last_error());
        write_text(VFS_SD, path, orig);
        goto done;
    }
    app_log("HOME: moving %016llx from %s to %s", (unsigned long long)app, home_where_name(in.where),
            home_where_name(to));
    r = home_move_install(in.where, to, app, (const uint8_t (*)[16])keys, nk,
                          (const uint8_t (*)[16])contents, nc, cb, &stopped);
    if (r || stopped) {
        if (!write_text(VFS_SD, path, orig))
            app_log("ERROR HOME: %016llx: its install list could not be put back (%s)",
                    (unsigned long long)app, vfs_last_error());
        snprintf(err, errn, "%s", r ? home_last_error() : "已停止。");
        goto done;
    }
    if (out && !parse_install(t, out)) memset(out, 0, sizeof(*out));
    if (home_open(to) == 0) {
        int nb = 0;
        free(ini_records(t, "beside=", &nb));
        if (nb && (home_record_delete(app) || push_entry(app, (const uint8_t *)keys, nk, t)))
            app_log("ERROR HOME: %016llx: the console's own update or DLC is off its HOME entry (%s)",
                    (unsigned long long)app, home_last_error());
        home_control_invalidate(app);
    }
    app_log("HOME: moved %016llx to %s", (unsigned long long)app, home_where_name(to));
    moved = true;
done:
    home_close();
    free(orig);
    free(keys);
    free(contents);
    free(t);
    return moved;
}

static bool move_package(uint64_t app, const uint8_t (*contents)[16], int ncontents, const uint8_t *code,
                         size_t code_n, char *out, size_t outn, const char *keys_path, ProgressFn cb,
                         char *err, size_t errn) {
    uint64_t *sizes = calloc((size_t)ncontents, sizeof(uint64_t));
    uint8_t **stubs = calloc((size_t)ncontents, sizeof(uint8_t *));
    uint8_t *buf = malloc(CHUNK);
    char *keys = NULL;
    uint8_t header_key[32];
    bool have_header = false;
    bool ok = sizes && stubs && buf;
    uint64_t total = 0;
    if (!ok) {
        snprintf(err, errn, "Not enough memory.");
        goto done;
    }
    keys = keys_read(keys_path);
    have_header = keys && keys_get(keys, "header_key", header_key, 32);
    uint8_t head[0xc00], dec[0xc00];
    for (int i = 0; i < ncontents && ok; i++) {
        int64_t s = 0;
        if (home_content_size(contents[i], &s) || s <= 0) {
            snprintf(err, errn, "The game's installed data can't be read (%s).", home_last_error());
            ok = false;
            break;
        }
        size_t head_n = (uint64_t)s < sizeof(head) ? (size_t)s : sizeof(head);
        if (home_content_read(contents[i], 0, head, head_n)) {
            snprintf(err, errn, "The game's installed data can't be read (%s).", home_last_error());
            ok = false;
            break;
        }
        const uint8_t *h = head;
        if (head_n == sizeof(head) && memcmp(head + 0x200, "NCA3", 4)) {
            if (!have_header) {
                snprintf(err, errn, "prod.keys is needed for the game's data.");
                ok = false;
                break;
            }
            aes128_xts_decrypt(header_key, 0, head, dec, sizeof(dec));
            h = dec;
        }
        if (head_n == sizeof(head) && !memcmp(h + 0x200, "NCA3", 4) && h[0x205] == NCA_PROGRAM) {
            if (!nupkg_stub_program(code, code_n, rd64(h + 0x210), &stubs[i], &sizes[i], err, errn)) {
                ok = false;
                break;
            }
        } else {
            sizes[i] = (uint64_t)s;
        }
        total += sizes[i];
    }
    if (!ok) goto done;
    size_t names = (size_t)ncontents * 37;
    size_t header = 16 + 0x18 * (size_t)ncontents + names;
    snprintf(out, outn, "%s/%016llx.move.nsp", NUPKG_DIR, (unsigned long long)app);
    if (vfs_stat(VFS_SD, out, NULL, NULL) == 0) vfs_delete(VFS_SD, out);
    if (!mkdirs(VFS_SD, NUPKG_DIR) || vfs_create(VFS_SD, out, (int64_t)(header + total)) != 0) {
        snprintf(err, errn, "%s can't be written (%s).", out, vfs_last_error());
        vfs_delete(VFS_SD, out);
        ok = false;
        goto done;
    }
    VfsFile *f = vfs_open(VFS_SD, out, true);
    uint8_t *hdr = calloc(1, header);
    if (!f || !hdr) {
        snprintf(err, errn, "Not enough memory.");
        if (f) vfs_close(f);
        free(hdr);
        vfs_delete(VFS_SD, out);
        ok = false;
        goto done;
    }
    memcpy(hdr, "PFS0", 4);
    wr32(hdr + 4, (uint32_t)ncontents);
    wr32(hdr + 8, (uint32_t)names);
    size_t name_at = 0;
    uint64_t at = 0;
    for (int i = 0; i < ncontents; i++) {
        char nm[40];
        hex(contents[i], 16, nm);
        strcat(nm, ".nca");
        uint8_t *r = hdr + 16 + 0x18 * (size_t)i;
        wr64(r, at);
        wr64(r + 8, sizes[i]);
        wr32(r + 16, (uint32_t)name_at);
        memcpy(hdr + 16 + 0x18 * (size_t)ncontents + name_at, nm, strlen(nm) + 1);
        name_at += strlen(nm) + 1;
        at += sizes[i];
    }
    ok = vfs_write(f, 0, hdr, header) == 0;
    free(hdr);
    uint64_t data_at = header;
    for (int i = 0; i < ncontents && ok; i++) {
        if (stubs[i]) {
            if (vfs_write(f, (int64_t)data_at, stubs[i], (size_t)sizes[i]) != 0) {
                snprintf(err, errn, "The package can't be written (%s).", vfs_last_error());
                ok = false;
                break;
            }
        } else {
            for (uint64_t off = 0; off < sizes[i];) {
                size_t k = sizes[i] - off < CHUNK ? (size_t)(sizes[i] - off) : CHUNK;
                if (home_content_read(contents[i], (int64_t)off, buf, k)) {
                    snprintf(err, errn, "The game's installed data can't be read (%s).", home_last_error());
                    ok = false;
                    break;
                }
                if (vfs_write(f, (int64_t)(data_at + off), buf, k) != 0) {
                    snprintf(err, errn, "The package can't be written (%s).", vfs_last_error());
                    ok = false;
                    break;
                }
                off += k;
            }
        }
        data_at += sizes[i];
        if (ok && cb && !cb(total ? (float)(data_at - header) / (float)total : 1.0f, "Preparing the move")) {
            snprintf(err, errn, "已停止。");
            ok = false;
        }
    }
    if (ok && vfs_flush(f) != 0) {
        snprintf(err, errn, "The package can't be written (%s).", vfs_last_error());
        ok = false;
    }
    vfs_close(f);
    if (!ok) vfs_delete(VFS_SD, out);
done:
    for (int i = 0; i < ncontents; i++) free(stubs ? stubs[i] : NULL);
    free(stubs);
    if (keys) {
        memset(keys, 0, strlen(keys));
        free(keys);
    }
    memset(header_key, 0, sizeof(header_key));
    free(sizes);
    free(buf);
    return ok;
}

static bool exefs_with_room(uint64_t app, const uint8_t *pfs, size_t n, uint8_t **out, size_t *out_n, char *err,
                            size_t errn) {
    Pfs0Entry e[STAGE_MAX_FILES + 2];
    size_t needed = 0;
    int count = pfs0_parse(pfs, n, n, e, STAGE_MAX_FILES + 2, &needed);
    if (count <= 0) {
        snprintf(err, errn, "The game's code section can't be read.");
        return false;
    }
    StageExefs x;
    memset(&x, 0, sizeof(x));
    const uint8_t *npdm = NULL;
    size_t npdm_n = 0;
    for (int i = 0; i < count; i++) {
        if (!strcmp(e[i].name, "main.npdm")) {
            npdm = pfs + e[i].offset;
            npdm_n = e[i].size;
            continue;
        }
        if (x.count >= STAGE_MAX_FILES) {
            snprintf(err, errn, "The game's code section has too many files.");
            return false;
        }
        snprintf(x.files[x.count].name, sizeof(x.files[x.count].name), "%s", e[i].name);
        x.files[x.count].data = (uint8_t *)(pfs + e[i].offset);
        x.files[x.count].size = e[i].size;
        x.count++;
    }
    if (!npdm || !npdm_n) {
        snprintf(err, errn, "The game's code section has no main.npdm.");
        return false;
    }
    uint8_t *npdm_copy = NULL;
    if (npdm_n >= 0x80 && memcmp(npdm, "META", 4) == 0) {
        uint32_t aci = rd32(npdm + 0x70), aci_sz = rd32(npdm + 0x74);
        if ((uint64_t)aci + 0x18 <= npdm_n && aci_sz >= 0x18 && memcmp(npdm + aci, "ACI0", 4) == 0) {
            uint64_t prog = rd64(npdm + aci + 0x10), app_base = app & ~0xfffull;
            if ((prog >> 56) == 0x04 && prog != app_base && (prog & ~0xfffull) == app_base) {
                if (!(npdm_copy = malloc(npdm_n))) {
                    snprintf(err, errn, "Not enough memory.");
                    return false;
                }
                memcpy(npdm_copy, npdm, npdm_n);
                wr64(npdm_copy + aci + 0x10, app_base);
                npdm = npdm_copy;
            }
        }
    }
    size_t unpadded = 0;
    bool ok = stage_image(&x, npdm, npdm_n, STAGE_NPDM_PAD, out, &unpadded, err, errn);
    free(npdm_copy);
    if (ok) *out_n = unpadded;
    return ok;
}

static ProgressFn g_move_progress;
static bool move_progress_part(float f, const char *text) {
    return !g_move_progress || g_move_progress(f * 0.3f, text);
}
static bool move_progress_rest(float f, const char *text) {
    return !g_move_progress || g_move_progress(0.3f + f * 0.7f, text);
}

bool home_move_full(uint64_t app, HomeWhere to, const char *exefs, const char *romfs, const char *keys_path,
                    bool force, ProgressFn cb, HomeInstall *out, char *err, size_t errn) {
    app &= ~0xfffull;
    char path[96];
    ini_path(app, path, sizeof(path));
    char *t = read_text(VFS_SD, path, 64 * 1024);
    HomeInstall in;
    if (!t || !parse_install(t, &in)) {
        snprintf(err, errn, "SeedSwap did not install %016llx, so it does not move it.", (unsigned long long)app);
        free(t);
        return false;
    }
    if (!in.complete) {
        snprintf(err, errn, "Its install didn't finish. Remove it from HOME first.");
        free(t);
        return false;
    }
    if (in.where == to && !force) {
        if (out) *out = in;
        free(t);
        return true;
    }
    int64_t rs = -1;
    if (!exefs || !romfs || vfs_stat(VFS_SD, exefs, NULL, NULL) || vfs_stat(VFS_SD, romfs, NULL, &rs) || rs <= 0) {
        snprintf(err, errn, "Its game files aren't in SeedSwap's library copy. Add it to HOME again from its dump.");
        free(t);
        return false;
    }
    int nc = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (!strncmp(l, "content=", 8)) nc++;
    if (nc <= 0 || nc > 64) {
        snprintf(err, errn, "Its install list can't be read.");
        free(t);
        return false;
    }
    uint8_t (*contents)[16] = calloc((size_t)nc, 16);
    bool ok = contents != NULL;
    if (ok) {
        int ci = 0;
        for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
            if (!strncmp(l, "content=", 8) && ci < nc) {
                if (!unhex(l + 8, contents[ci], 16)) ok = false;
                else ci++;
            }
        }
        ok = ok && ci == nc;
    }
    if (!ok) {
        snprintf(err, errn, "Its install list cannot be read.");
        free(contents);
        free(t);
        return false;
    }
    void *code = NULL;
    size_t code_n = 0;
    if (!read_blob(VFS_SD, exefs, STAGE_EXEFS_MAX, &code, &code_n)) {
        snprintf(err, errn, "The game's library code can't be read (%s).", vfs_last_error());
        free(contents);
        free(t);
        return false;
    }
    uint8_t *padded = NULL;
    size_t padded_n = 0;
    if (!exefs_with_room(app, code, code_n, &padded, &padded_n, err, errn)) {
        free(code);
        free(contents);
        free(t);
        return false;
    }
    free(code);
    code = padded;
    code_n = padded_n;
    char pkg[SS_PATH_MAX + 64];
    pkg[0] = 0;
    if (home_open(in.where)) {
        snprintf(err, errn, "The game's installed data can't be opened (%s).", home_last_error());
        free(code);
        free(contents);
        free(t);
        return false;
    }
    g_move_progress = cb;
    ok = move_package(app, (const uint8_t (*)[16])contents, nc, code, code_n, pkg, sizeof(pkg), keys_path,
                      move_progress_part, err, errn);
    free(code);
    home_close();
    free(contents);
    free(t);
    if (!ok) {
        g_move_progress = NULL;
        return false;
    }
    HomeTarget target;
    memset(&target, 0, sizeof(target));
    target.where = to;
    target.files = HOME_FILES_LIBRARY;
    target.exefs = exefs;
    target.romfs = romfs;
    HomeInstall res;
    ok = home_install(pkg, NULL, keys_path, &target, NULL, 0, move_progress_rest, &res, err, errn);
    g_move_progress = NULL;
    vfs_delete(VFS_SD, pkg);
    if (ok && out) *out = res;
    return ok;
}

static bool undo(uint64_t app, const char *text, bool record, char *err, size_t errn) {
    bool ok = true;
    err[0] = 0;
#define FAIL(...) do { if (ok) snprintf(err, errn, __VA_ARGS__); ok = false; } while (0)
    if (record && home_record_exists(app) == 1 && home_record_delete(app))
        FAIL("The HOME entry could not be removed (%s).", home_last_error());
    int nc = 0;
    uint8_t *c = record ? ini_records(text, "console=", &nc) : NULL;
    if (nc && home_record_push_with(app, NULL, 0, (const uint8_t (*)[24])c, nc))
        FAIL("The game's own HOME entry could not be put back (%s).", home_last_error());
    else if (nc)
        app_log("HOME: %016llx: the console's own HOME entry put back (%d part%s)", (unsigned long long)app, nc,
                nc == 1 ? "" : "s");
    free(c);
    for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        uint8_t id[16];
        if (!strncmp(l, "key=", 4) && unhex(l + 4, id, 16)) {
            if (home_meta_remove(id)) app_log("HOME: content list %.32s not removed (%s)", l + 4, home_last_error());
        } else if (!strncmp(l, "content=", 8) && unhex(l + 8, id, 16)) {
            if (home_content_has(id) && home_content_delete(id)) FAIL("Game data could not be removed (%s).", home_last_error());
        } else if (!strncmp(l, "codeinfo=", 9)) {
            char path[128];
            uint64_t program = strtoull(l + 9, NULL, 16);
            klfs_code_verification_path(program, path, sizeof(path));
            if (vfs_stat(VFS_SD, path, NULL, NULL) == 0 && vfs_delete(VFS_SD, path))
                FAIL("%s could not be deleted (%s).", path, vfs_last_error());
            old_codeinfo_path(program, path, sizeof(path));
            if (vfs_stat(VFS_SD, path, NULL, NULL) == 0) vfs_delete(VFS_SD, path);
            klfs_dir(program, path, sizeof(path));
            stand_clear(path, "home");
        }
    }
    char sdir[64];
    klfs_dir(app, sdir, sizeof(sdir));
    stand_clear(sdir, "home");
    char dir[SS_PATH_MAX + 32];
    kept_dir(app, dir, sizeof(dir));
    if (vfs_stat(VFS_SD, dir, NULL, NULL) == 0 && vfs_rmtree(VFS_SD, dir))
        app_log("HOME: %s not deleted (%s)", dir, vfs_last_error());
#undef FAIL
    return ok;
}

const char *home_where_name(HomeWhere where) { return where == HOME_NAND ? "机身内存" : "SD 卡"; }

static HomeWhere where_of(const char *ini) {
    HomeInstall h;
    return parse_install(ini, &h) ? h.where : HOME_SD;
}

static bool open_where(HomeWhere where, char *err, size_t errn) {
    if (!home_open(where)) return true;
    snprintf(err, errn, "The console's title storage %s cannot be opened (%s).", home_where_name(where),
             home_last_error());
    return false;
}

bool home_where_ready(HomeWhere where, int64_t *free_bytes, char *err, size_t errn) {
    *free_bytes = -1;
    if (home_open(where)) {
        app_log("HOME: no installs %s (%s)", home_where_name(where), home_last_error());
        if (where == HOME_SD) snprintf(err, errn, "Games can't be installed on this SD card. On Switch 2 only a microSD "
                                       "Express card can hold them.");
        else snprintf(err, errn, "System memory can't be opened for installing (%s).", home_last_error());
        return false;
    }
    *free_bytes = home_free_space();
    home_close();
    return true;
}

bool home_remove(uint64_t app, char *err, size_t errn) {
    app &= ~0xfffull;
    char path[96];
    ini_path(app, path, sizeof(path));
    char *t = read_text(VFS_SD, path, 64 * 1024);
    if (!t) {
        snprintf(err, errn, "SeedSwap did not install %016llx, so it does not remove it.", (unsigned long long)app);
        return false;
    }
    if (!open_where(where_of(t), err, errn)) {
        free(t);
        return false;
    }
    bool ok = undo(app, t, true, err, errn);
    if (ok && home_control_invalidate(app)) {}
    home_close();
    free(t);
    if (ok && vfs_delete(VFS_SD, path)) {
        snprintf(err, errn, "%s could not be deleted (%s).", path, vfs_last_error());
        return false;
    }
    if (ok) {
        hosts_forget_asked(app);
        app_log("HOME: removed %016llx", (unsigned long long)app);
    }
    return ok;
}

static int fix_header(const Nca *n, uint8_t h[0xc00], char *err, size_t errn) {
    int changed = 0;
    static const uint8_t zero[16];
    if (memcmp(h + 0x230, zero, 16)) {
        char name[48];
        snprintf(name, sizeof(name), "key_area_key_application_%02x", generation(h));
        uint8_t kak[16], area[0x40] = {0};
        if (!keys_get(n->pkg->keys, name, kak, 16)) {
            snprintf(err, errn, "prod.keys has no %s, which this game needs.", name);
            return -1;
        }
        memcpy(area + 0x20, n->key, 16);
        aes128_ecb_encrypt(kak, area, h + 0x300, sizeof(area));
        memset(kak, 0, sizeof(kak));
        memset(area, 0, sizeof(area));
        h[0x207] = 0;
        memset(h + 0x230, 0, 16);
        changed = 1;
    }
    if (h[0x204] == 1) {
        h[0x204] = 0;
        changed = 1;
    }
    return changed;
}

#define MAX_DELTAS 16
#define NACP_VIDEO_CAPTURE 0x3035
#define NACP_SAVE_USER 0x3080
#define NACP_SAVE_DEVICE 0x3090
#define NACP_BCAT_SIZE 0x30a0
#define NACP_BCAT_PASS 0x3100
#define NACP_BCAT_PASS_LEN 0x41
#define NACP_SAVE_USER_MAX 0x3148
#define NACP_TEMP_SIZE 0x3168
#define NACP_CACHE_SIZE 0x3170
#define MADE_UP_SAVE (256ull << 20)
#define MADE_UP_JOURNAL (128ull << 20)
#define MADE_UP_TEMP (128ull << 20)
#define MADE_UP_CACHE (64ull << 20)
#define MADE_UP_CACHE_JOURNAL (16ull << 20)
#define CONTROL_NO_BCAT 1
#define CONTROL_SAVE 2
#define CONTROL_NAME 4
#define CONTROL_CLIPS 8
#define CONTROL_LANGS 16
#define CONTROL_ACD 32
#define CONTROL_CACHE 64
#define NACP_LANGS 0x302c

typedef struct {
    uint64_t off;
    size_t len;
    uint8_t *x;
} Delta;

typedef struct {
    Delta d[MAX_DELTAS];
    int count;
} Deltas;

static void deltas_free(Deltas *ds) {
    for (int i = 0; i < ds->count; i++) free(ds->d[i].x);
    ds->count = 0;
}

static bool delta_add(Deltas *ds, uint64_t off, const uint8_t *old, const uint8_t *new_, size_t len) {
    if (ds->count >= MAX_DELTAS) return false;
    uint8_t *x = malloc(len);
    if (!x) return false;
    for (size_t i = 0; i < len; i++) x[i] = old[i] ^ new_[i];
    ds->d[ds->count].off = off;
    ds->d[ds->count].len = len;
    ds->d[ds->count].x = x;
    ds->count++;
    return true;
}

static void deltas_apply(const Deltas *ds, uint64_t off, uint8_t *buf, size_t len) {
    for (int i = 0; i < ds->count; i++) {
        const Delta *d = &ds->d[i];
        uint64_t a = d->off > off ? d->off : off;
        uint64_t b = d->off + d->len < off + len ? d->off + d->len : off + len;
        for (uint64_t p = a; p < b; p++) buf[p - off] ^= d->x[p - d->off];
    }
}

static int block_mode(const uint8_t *piece, size_t len, size_t bs, const uint8_t want[32]) {
    uint8_t got[32];
    fsha256(piece, len, got);
    if (!memcmp(got, want, 32)) return 0;
    if (len == bs) return -1;
    FastSha256 c;
    static const uint8_t zero[256];
    fsha256_init(&c);
    fsha256_update(&c, piece, len);
    for (size_t left = bs - len; left;) {
        size_t k = left < sizeof(zero) ? left : sizeof(zero);
        fsha256_update(&c, zero, k);
        left -= k;
    }
    fsha256_final(&c, got);
    return memcmp(got, want, 32) ? -1 : 1;
}

static void block_hash(const uint8_t *piece, size_t len, size_t bs, int mode, uint8_t out[32]) {
    if (!mode) {
        fsha256(piece, len, out);
        return;
    }
    FastSha256 c;
    static const uint8_t zero[256];
    fsha256_init(&c);
    fsha256_update(&c, piece, len);
    for (size_t left = bs - len; left;) {
        size_t k = left < sizeof(zero) ? left : sizeof(zero);
        fsha256_update(&c, zero, k);
        left -= k;
    }
    fsha256_final(&c, out);
}

typedef struct {
    NcaSection s;
    int levels;
    uint64_t off[6], size[6], bs[6];
} Tree;

static bool tree_open(Nca *n, Tree *t) {
    NcaSection *s = &t->s;
    if (!nca_section(n, 0, 0, s) || s->sparse || (s->encryption != 1 && s->encryption != 3) || memcmp(s->fs + 8, "IVFC", 4))
        return false;
    uint32_t layers = rd32(s->fs + 0x14);
    if (rd32(s->fs + 0x10) != 0x20 || layers < 2 || layers > 7) return false;
    t->levels = (int)layers - 1;
    for (int i = 0; i < t->levels; i++) {
        const uint8_t *l = s->fs + 0x18 + 0x18 * i;
        uint32_t log2 = rd32(l + 0x10);
        t->off[i] = rd64(l);
        t->size[i] = rd64(l + 8);
        if (log2 < 9 || log2 > 24 || !t->size[i] || t->off[i] + t->size[i] > s->end - s->start) return false;
        t->bs[i] = (uint64_t)1 << log2;
    }
    return t->size[t->levels - 1] <= 64u * 1024 * 1024;
}

static uint8_t *tree_data(Nca *n, const Tree *t) {
    int d = t->levels - 1;
    uint8_t *img = malloc((size_t)t->size[d]);
    if (img && !nca_section_read(n, &t->s, t->off[d], img, (size_t)t->size[d])) {
        free(img);
        return NULL;
    }
    return img;
}

static uint32_t g_store_languages, g_languages;

static int nacp_what(const uint8_t *nacp, char *name) {
    static const uint8_t zero[NACP_BCAT_PASS_LEN];
    int what = 0;
    const uint32_t known = (1u << NACP_LANGUAGE_COUNT) - 1, plain = (1u << NACP_PLAIN_TITLES) - 1;
    uint32_t have = rd32(nacp + NACP_LANGS);
    g_languages = (g_store_languages & known) && (!(have & known) || pkg_name_made_up(nacp)) ? g_store_languages & known
                  : !(have & known) ? plain : have;
    if (g_languages != have) what |= CONTROL_LANGS;
    if (rd64(nacp + NACP_BCAT_SIZE) || memcmp(nacp + NACP_BCAT_PASS, zero, NACP_BCAT_PASS_LEN)) what |= CONTROL_NO_BCAT;
    if (!rd64(nacp + NACP_SAVE_USER) && !rd64(nacp + NACP_SAVE_USER + 8) && !rd64(nacp + NACP_SAVE_DEVICE) &&
        !rd64(nacp + NACP_SAVE_USER_MAX) && !rd64(nacp + NACP_CACHE_SIZE))
        what |= CONTROL_SAVE | CONTROL_CACHE;
    else if (rd64(nacp + NACP_SAVE_USER) == MADE_UP_SAVE && rd64(nacp + NACP_SAVE_USER + 8) == MADE_UP_JOURNAL &&
             !rd64(nacp + NACP_CACHE_SIZE))
        what |= CONTROL_CACHE;
    bool named = nacp[0x3215] == 0 && pkg_name_made_up(nacp);
    if ((what & CONTROL_SAVE || named) && !nacp[NACP_VIDEO_CAPTURE]) what |= CONTROL_CLIPS;
    if (named) {
        for (int i = 0; i < 16; i++) {
            char words[0x200];
            const char *e = (const char *)nacp + i * 0x300;
            pkg_name_words(e, 0x200, words, sizeof(words));
            if (words[0] && strncmp(words, e, 0x200)) {
                what |= CONTROL_NAME;
                if (!name[0]) memcpy(name, words, sizeof(words));
            }
        }
    }
    return what;
}

static void nacp_apply(uint8_t *c, int what) {
    if (what & CONTROL_NO_BCAT) {
        wr64(c + NACP_BCAT_SIZE, 0);
        memset(c + NACP_BCAT_PASS, 0, NACP_BCAT_PASS_LEN);
    }
    if (what & CONTROL_SAVE) {
        wr64(c + NACP_SAVE_USER, MADE_UP_SAVE);
        wr64(c + NACP_SAVE_USER + 8, MADE_UP_JOURNAL);
        if (!rd64(c + NACP_TEMP_SIZE)) wr64(c + NACP_TEMP_SIZE, MADE_UP_TEMP);
    }
    if (what & CONTROL_CACHE) {
        wr64(c + NACP_CACHE_SIZE, MADE_UP_CACHE);
        wr64(c + NACP_CACHE_SIZE + 8, MADE_UP_CACHE_JOURNAL);
        wr64(c + NACP_CACHE_SIZE + 16, MADE_UP_CACHE + MADE_UP_CACHE_JOURNAL);
        c[NACP_CACHE_SIZE + 24] = 16;
        c[NACP_CACHE_SIZE + 25] = 0;
    }
    if (what & CONTROL_CLIPS) c[NACP_VIDEO_CAPTURE] = 2;
    if (what & CONTROL_LANGS) wr32(c + NACP_LANGS, g_languages);
    if (what & CONTROL_NAME) {
        for (int i = 0; i < 16; i++) {
            char words[0x200];
            pkg_name_words((const char *)c + i * 0x300, 0x200, words, sizeof(words));
            if (!words[0]) continue;
            memset(c + i * 0x300, 0, 0x200);
            memcpy(c + i * 0x300, words, strlen(words));
        }
    }
}

static bool nacp_needs_root_acd_fix(const uint8_t *nacp, uint64_t tid) {
    static const uint8_t zero88[0x88];
    if (nacp[0x3216] || nacp[0x34d0] || memcmp(nacp + 0x3448, zero88, sizeof(zero88))) return true;
    if ((tid >> 56) == 0x04) {
        if (nacp[0x3212] || nacp[0x34d1] || rd32(nacp + 0x34d4) || (nacp[0x318a] & 3u) || nacp[0x3217] != 1)
            return true;
        uint64_t ref = rd64(nacp + 0x34e8);
        if ((ref >> 56) == 0x01 && (ref & 0x00FFFFFFFFFFF000ull) == (tid & 0x00FFFFFFFFFFF000ull)) return true;
    }
    return false;
}

static void nacp_apply_root_acd_fix(uint8_t *nacp, uint64_t tid, bool promote_acd1) {
    nacp[0x3216] = 0;
    nacp[0x34d0] = 0;
    memset(nacp + 0x3448, 0, 0x88);
    nacp[0x318a] &= (uint8_t)~3u;
    if ((tid >> 56) == 0x04) {
        nacp[0x3212] = 0;
        nacp[0x34d1] = 0;
        wr32(nacp + 0x34d4, 0);
        nacp[0x3217] = 1;
        uint64_t ref = rd64(nacp + 0x34e8);
        if ((ref >> 56) == 0x01 && (ref & 0x00FFFFFFFFFFF000ull) == (tid & 0x00FFFFFFFFFFF000ull)) {
            wr16(nacp + 0x34e0, 0x0401);
            wr64(nacp + 0x34e8, tid & ~0xfffull);
        }
    } else if (promote_acd1) {
        nacp[0x34d1] = 1;
        nacp[0x3217] = 1;
    }
}

static int control_fix(Nca *n, uint8_t h[0xc00], Deltas *ds, char *name) {
    Tree t;
    if (!tree_open(n, &t)) return 0;
    NcaSection s = t.s;
    int data = t.levels - 1;
    const uint64_t *off = t.off, *size = t.size, *bs = t.bs;
    uint8_t *img = tree_data(n, &t);
    if (!img) return 0;
    uint64_t tid = rd64(n->header + 0x210);
    size_t root_len = 0, acd1_len = 0;
    const uint8_t *root_nacp = pkg_romfs_file(img, (size_t)size[data], "control.nacp", &root_len);
    const uint8_t *acd1_nacp = pkg_romfs_file_in(img, (size_t)size[data], "Acd_1", "control.nacp", &acd1_len);
    bool have_root = root_nacp && root_len >= 0x4000;
    bool have_acd1 = acd1_nacp && acd1_len >= 0x4000;
    int w_root = have_root ? nacp_what(root_nacp, name) : 0;
    uint32_t root_langs = g_languages;
    if (have_root && !have_acd1 && nacp_needs_root_acd_fix(root_nacp, tid)) w_root |= CONTROL_ACD;
    int w_acd1 = have_acd1 ? nacp_what(acd1_nacp, name) : 0;
    uint32_t acd1_langs = g_languages;
    int what = w_root | w_acd1;
    if (!what) {
        free(img);
        return 0;
    }
    uint64_t lo = UINT64_MAX, hi = 0;
    if (w_root) {
        uint64_t at = (uint64_t)(root_nacp - img);
        uint64_t rhi = at + (w_root & CONTROL_ACD ? 0x34f0u
                             : w_root & (CONTROL_SAVE | CONTROL_CACHE) ? NACP_CACHE_SIZE + 0x1a
                             : NACP_BCAT_PASS + NACP_BCAT_PASS_LEN);
        if (at < lo) lo = at;
        if (rhi > hi) hi = rhi;
    }
    if (w_acd1) {
        uint64_t at = (uint64_t)(acd1_nacp - img);
        uint64_t ahi = at + (w_acd1 & (CONTROL_SAVE | CONTROL_CACHE) ? NACP_CACHE_SIZE + 0x1a
                             : NACP_BCAT_PASS + NACP_BCAT_PASS_LEN);
        if (at < lo) lo = at;
        if (ahi > hi) hi = ahi;
    }
    uint64_t b0 = lo / bs[data], b1 = (hi - 1) / bs[data];
    uint64_t start = b0 * bs[data], end = (b1 + 1) * bs[data] < size[data] ? (b1 + 1) * bs[data] : size[data];
    uint8_t *old = malloc((size_t)(end - start)), *cur = malloc((size_t)(end - start));
    bool ok = old && cur;
    if (ok) {
        memcpy(old, img + start, (size_t)(end - start));
        memcpy(cur, old, (size_t)(end - start));
        if (w_root) {
            uint64_t at = (uint64_t)(root_nacp - img);
            g_languages = root_langs;
            nacp_apply(cur + (at - start), w_root);
            if (w_root & CONTROL_ACD) nacp_apply_root_acd_fix(cur + (at - start), tid, false);
        }
        if (w_acd1) {
            uint64_t at = (uint64_t)(acd1_nacp - img);
            g_languages = acd1_langs;
            nacp_apply(cur + (at - start), w_acd1);
        }
    }
    free(img);
    uint8_t *fs = h + 0x400 + 0x200 * s.index;
    for (int i = data; ok; i--) {
        ok = delta_add(ds, s.start + off[i] + start, old, cur, (size_t)(end - start));
        if (!ok) break;
        uint64_t hs = b0 * 32, he = (b1 + 1) * 32;
        uint8_t *pold = NULL, *pcur = NULL;
        uint64_t pstart = 0, pend = 0;
        if (i == 0) {
            if (b0 != 0 || b1 != 0) { ok = false; break; }
            pold = malloc(32);
            pcur = malloc(32);
            ok = pold && pcur;
            if (ok) memcpy(pold, fs + 0xc8, 32);
        } else {
            uint64_t pb0 = hs / bs[i - 1], pb1 = (he - 1) / bs[i - 1];
            pstart = pb0 * bs[i - 1];
            pend = (pb1 + 1) * bs[i - 1] < size[i - 1] ? (pb1 + 1) * bs[i - 1] : size[i - 1];
            ok = he <= size[i - 1] && (pold = malloc((size_t)(pend - pstart))) && (pcur = malloc((size_t)(pend - pstart))) &&
                 nca_section_read(n, &s, off[i - 1] + pstart, pold, (size_t)(pend - pstart));
        }
        if (ok) memcpy(pcur, pold, i == 0 ? 32 : (size_t)(pend - pstart));
        for (uint64_t b = b0; ok && b <= b1; b++) {
            uint64_t ps = b * bs[i] - start, pl = (b + 1) * bs[i] < size[i] ? bs[i] : size[i] - b * bs[i];
            uint8_t *slot_old = pold + (i == 0 ? 0 : b * 32 - pstart), *slot_new = pcur + (i == 0 ? 0 : b * 32 - pstart);
            int mode = block_mode(old + ps, (size_t)pl, (size_t)bs[i], slot_old);
            ok = mode >= 0;
            if (ok) block_hash(cur + ps, (size_t)pl, (size_t)bs[i], mode, slot_new);
        }
        free(old);
        free(cur);
        old = pold;
        cur = pcur;
        if (!ok) break;
        if (i == 0) {
            memcpy(fs + 0xc8, cur, 32);
            fsha256(fs, 0x200, h + 0x280 + 0x20 * s.index);
            break;
        }
        b0 = hs / bs[i - 1];
        b1 = (he - 1) / bs[i - 1];
        start = pstart;
        end = pend;
    }
    free(old);
    free(cur);
    if (!ok) {
        deltas_free(ds);
        app_log("HOME: %s: control data left as dumped (its hash tree is not as expected)", n->e->name);
        return 0;
    }
    return what;
}

#define CONTROL_FILES 32

static uint8_t *control_icon(Nca *n, const uint8_t *icon, size_t icon_n, size_t *size, int *what, char *name, char *why,
                             size_t whyn) {
    *what = 0;
    Tree t;
    if (!tree_open(n, &t)) {
        snprintf(why, whyn, "its control data is laid out in a way SeedSwap doesn't rebuild");
        return NULL;
    }
    size_t img_n = (size_t)t.size[t.levels - 1];
    uint8_t *img = tree_data(n, &t), *nacp = NULL, *out = NULL;
    StagePfsFile f[CONTROL_FILES];
    char names[CONTROL_FILES][64];
    int count = 0, icons = 0;
    uint64_t fmo = 0, fms = 0, fdo = 0;
    snprintf(why, whyn, "its control data can't be read");
    if (!img || img_n < 0x50 || rd64(img) != 0x50) goto done;
    fmo = rd64(img + 0x38);
    fms = rd64(img + 0x40);
    fdo = rd64(img + 0x48);
    if (fmo > img_n || fms > img_n - fmo || fdo > img_n) goto done;
    int64_t acd1_dir = pkg_romfs_dir(img, img_n, "Acd_1");
    size_t acd1_nacp_len = 0;
    bool promote_acd1 = acd1_dir > 0 && pkg_romfs_file_in(img, img_n, "Acd_1", "control.nacp", &acd1_nacp_len) != NULL;
    uint32_t want_parent = promote_acd1 ? (uint32_t)acd1_dir : 0;
    for (uint64_t pos = 0; pos + 0x20 <= fms;) {
        const uint8_t *m = img + fmo + pos;
        uint32_t parent = rd32(m);
        uint64_t at = rd64(m + 8), sz = rd64(m + 16);
        uint32_t nlen = rd32(m + 0x1c);
        if (nlen > fms - pos - 0x20 || at > img_n - fdo || sz > img_n - fdo - at) goto done;
        if (promote_acd1 && parent != want_parent) {
            pos += 0x20 + ((nlen + 3) & ~3u);
            continue;
        }
        if (parent != want_parent || nlen >= sizeof(names[0]) || count == CONTROL_FILES) {
            snprintf(why, whyn, "its control data holds files SeedSwap doesn't rebuild");
            goto done;
        }
        memcpy(names[count], m + 0x20, nlen);
        names[count][nlen] = 0;
        const char *fn = names[count];
        const uint8_t *data = img + fdo + at;
        size_t len = (size_t)sz;
        if (!strcmp(fn, "control.nacp") && !nacp) {
            if (len < 0x4000 || !(nacp = malloc(len))) goto done;
            memcpy(nacp, data, len);
            *what = nacp_what(nacp, name);
            nacp_apply(nacp, *what);
            nacp_apply_root_acd_fix(nacp, rd64(n->header + 0x210), promote_acd1);
            data = nacp;
        } else if (nlen > 9 && !strncmp(fn, "icon_", 5) && !strcmp(fn + nlen - 4, ".dat")) {
            data = icon;
            len = icon_n;
            icons++;
        }
        f[count++] = (StagePfsFile){fn, data, len};
        pos += 0x20 + ((nlen + 3) & ~3u);
    }
    if (promote_acd1 && nacp && !icons) {
        for (uint64_t pos = 0; pos + 0x20 <= fms;) {
            const uint8_t *m = img + fmo + pos;
            uint32_t parent = rd32(m), nlen = rd32(m + 0x1c);
            if (nlen > fms - pos - 0x20) goto done;
            if (parent == 0 && nlen > 9 && nlen < sizeof(names[0]) && count < CONTROL_FILES &&
                !memcmp(m + 0x20, "icon_", 5) && !memcmp(m + 0x20 + nlen - 4, ".dat", 4)) {
                memcpy(names[count], m + 0x20, nlen);
                names[count][nlen] = 0;
                const char *fn = names[count];
                f[count++] = (StagePfsFile){fn, icon, icon_n};
                icons++;
            }
            pos += 0x20 + ((nlen + 3) & ~3u);
        }
    }
    if (!nacp || !icons) {
        snprintf(why, whyn, "其控制数据缺少 %s", nacp ? "icon" : "control.nacp");
        goto done;
    }
    if (!nupkg_control_nca(f, count, rd64(n->header + 0x210), &out, size)) snprintf(why, whyn, "not enough memory");
done:
    free(nacp);
    free(img);
    if (!out) *what = 0;
    return out;
}

static void control_keep(Nca *n, const uint8_t h[0xc00], const uint8_t header_key[32], uint64_t app,
                         const uint8_t id[16]) {
    char dir[SS_PATH_MAX + 32], path[SS_PATH_MAX + 80];
    kept_dir(app, dir, sizeof(dir));
    kept_path(app, id, path, sizeof(path));
    uint8_t *b = n->size <= CONTROL_MAX ? malloc((size_t)n->size) : NULL;
    bool ok = b && nca_read_raw(n, 0, b, (size_t)n->size);
    if (ok) {
        uint8_t hh[0xc00];
        Deltas ds = {0};
        char name[0x200] = "";
        memcpy(hh, h, sizeof(hh));
        control_fix(n, hh, &ds, name);
        deltas_apply(&ds, 0, b, (size_t)n->size);
        deltas_free(&ds);
        aes128_xts_encrypt(header_key, 0, hh, b, sizeof(hh));
        ok = mkdirs(VFS_SD, dir) && write_whole(path, b, (size_t)n->size);
    }
    free(b);
    if (!ok)
        app_log("ERROR HOME: %s: the dump's control data not kept in %s, so its icon can't be put back", n->e->name,
                path);
}

static bool hex_id(const char *s, uint64_t *id) {
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        int d = nib(s[i]);
        if (d < 0) return false;
        v = v << 4 | (uint64_t)d;
    }
    if (s[16]) return false;
    *id = v;
    return true;
}

static bool exefs_file(Nca *n, NcaSection *s, const char *name, uint64_t *at, uint64_t *size,
                       uint64_t *room, uint64_t *size_at) {
    if (!nca_section(n, 1, 0, s) || s->sparse || (s->encryption != 1 && s->encryption != 3) || s->hash_type != 2)
        return false;
    uint64_t pfs_off = rd64(s->fs + 0x40), pfs_size = rd64(s->fs + 0x48);
    uint8_t h[16];
    if (pfs_size < 16 || pfs_off + pfs_size > s->end - s->start || !nca_section_read(n, s, pfs_off, h, 16) ||
        memcmp(h, "PFS0", 4))
        return false;
    uint32_t count = rd32(h + 4), strs = rd32(h + 8);
    size_t tab = 24 * (size_t)count + strs;
    if (!count || count > 64 || tab > 0x10000 || 16 + tab > pfs_size) return false;
    uint8_t *t = malloc(tab);
    bool ok = t && nca_section_read(n, s, pfs_off + 16, t, tab), found = false;
    uint32_t target = 0;
    uint64_t data_off = pfs_off + 16 + tab, data_end = pfs_off + pfs_size;
    for (uint32_t i = 0; ok && i < count; i++) {
        const uint8_t *e = t + 24 * i;
        uint32_t no = rd32(e + 16);
        const char *nm = (const char *)t + 24 * (size_t)count + no;
        uint64_t off = rd64(e), sz = rd64(e + 8);
        if (no >= strs || !memchr(nm, 0, strs - no) || off > pfs_size - 16 - tab ||
            sz > pfs_size - 16 - tab - off) {
            ok = false;
            break;
        }
        if (strcmp(nm, name)) continue;
        *at = data_off + off;
        *size = sz;
        target = i;
        found = true;
    }
    if (ok && found && room) {
        uint64_t next = data_end;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t abs = data_off + rd64(t + 24 * i);
            if (abs > *at && abs < next) next = abs;
        }
        *room = next > *at ? next - *at : 0;
    }
    if (ok && found && size_at) *size_at = pfs_off + 16 + 24 * (uint64_t)target + 8;
    free(t);
    return ok && found;
}

static bool exefs_npdm(Nca *n, uint8_t **out, size_t *size, uint64_t *room) {
    NcaSection s;
    uint64_t at, sz;
    if (!exefs_file(n, &s, "main.npdm", &at, &sz, room, NULL) || sz < 0x80 || sz > 0x4000) return false;
    uint8_t *b = malloc((size_t)sz);
    if (!b || !nca_section_read(n, &s, at, b, (size_t)sz) || memcmp(b, "META", 4)) {
        free(b);
        return false;
    }
    *out = b;
    *size = (size_t)sz;
    return true;
}

static unsigned nca_module_slots(Nca *n) {
    unsigned used = 0;
    for (int k = 0; k < 10; k++) {
        NcaSection s;
        uint64_t at, sz;
        char name[16];
        snprintf(name, sizeof(name), "subsdk%d", k);
        if (exefs_file(n, &s, name, &at, &sz, NULL, NULL)) used |= 1u << k;
    }
    return used;
}

static bool acid_range(const uint8_t *npdm, size_t n, uint32_t *off, uint32_t *size) {
    if (n < 0x80) return false;
    *off = rd32(npdm + 0x78);
    *size = rd32(npdm + 0x7c);
    return *off >= 0x80 && *size && (uint64_t)*off + *size <= n;
}

static uint32_t aci_pack(const uint8_t *aci, uint32_t n, uint8_t *out, uint32_t outn) {
    if (n < 0x40 || outn < 0x40 || memcmp(aci, "ACI0", 4)) return 0;
    uint32_t fo = rd32(aci + 0x20), fs = rd32(aci + 0x24);
    uint32_t so = rd32(aci + 0x28), ss = rd32(aci + 0x2c);
    uint32_t ko = rd32(aci + 0x30), ks = rd32(aci + 0x34);
    if ((uint64_t)fo + fs > n || (uint64_t)so + ss > n || (uint64_t)ko + ks > n) return 0;
    uint32_t o = 0x40;
    uint32_t nf = o;
    o = (o + fs + 3) & ~3u;
    uint32_t ns = o;
    o = (o + ss + 3) & ~3u;
    uint32_t nk = o;
    o = (o + ks + 3) & ~3u;
    if (o > outn) return 0;
    memset(out, 0, o);
    memcpy(out, aci, 0x40);
    if (fs) memcpy(out + nf, aci + fo, fs);
    if (ss) memcpy(out + ns, aci + so, ss);
    if (ks) memcpy(out + nk, aci + ko, ks);
    wr32(out + 0x20, nf);
    wr32(out + 0x24, fs);
    wr32(out + 0x28, ns);
    wr32(out + 0x2c, ss);
    wr32(out + 0x30, nk);
    wr32(out + 0x34, ks);
    return o;
}

static bool host_is_home_install(uint64_t id, const char *hex_dir) {
    if (home_is_ours(id)) return true;
    char p[160], from[64] = "";
    snprintf(p, sizeof(p), "%s/%s/host.ini", HOSTS_DIR, hex_dir);
    char *ini = read_text(VFS_SD, p, 4096);
    bool ours = ini && ini_get(ini, "npdm_from", from, sizeof(from)) && !strcmp(from, "HOME install");
    free(ini);
    return ours;
}

static bool find_donor(const uint8_t *game, size_t gn, uint64_t room, bool s1, Donor *d, char *why, size_t whyn) {
    memset(d, 0, sizeof(*d));
    VfsEntry *ents = NULL;
    int count = 0, seen = 0;
    uint32_t goff, gsize;
    if (!acid_range(game, gn, &goff, &gsize)) {
        snprintf(why, whyn, "The game's main.npdm is damaged.");
        return false;
    }
    if (vfs_list(VFS_SD, HOSTS_DIR, &ents, &count) != 0) count = 0;
    uint64_t aci_size = rd32(game + 0x74);
    for (int allow_warn = 0; allow_warn < 2 && !d->npdm; allow_warn++) {
        for (int pass = 0; pass < 4 && !d->npdm; pass++) {
            bool want_ours = (pass / 2) != 0;
            bool same = (pass % 2) == 0;
            for (int i = 0; i < count && !d->npdm; i++) {
                uint64_t id;
                if (!ents[i].is_dir || !hex_id(ents[i].name, &id) || (id >> 56) != (s1 ? 0x01 : 0x04)) continue;
                if (host_is_home_install(id, ents[i].name) != want_ours) continue;
                char p[160], w[200] = "", ry[240] = "";
                uint8_t *npdm = NULL, *info = NULL;
                size_t n = 0, in = 0;
                uint32_t off = 0, size = 0;
                snprintf(p, sizeof(p), "%s/%s/main.npdm", HOSTS_DIR, ents[i].name);
                bool ok = read_blob(VFS_SD, p, 0x10000, (void **)&npdm, &n);
                snprintf(p, sizeof(p), "%s/%s/codeinfo.bin", HOSTS_DIR, ents[i].name);
                ok = ok && read_blob(VFS_SD, p, 0x1000, (void **)&info, &in) && in == 0x1a4;
                if (ok && allow_warn == 0 && same) seen++;
                if (!ok) snprintf(ry, sizeof(ry), "its main.npdm or codeinfo.bin could not be read");
                else if (npdm_acid_key_bits(npdm, n) != (s1 ? 2048u : 3072u))
                    snprintf(ry, sizeof(ry), "its ACID key is not RSA-%u (%u bits)", s1 ? 2048u : 3072u, npdm_acid_key_bits(npdm, n));
                else if (!npdm_host_ok(npdm, n, id, info, in, w, sizeof(w))) snprintf(ry, sizeof(ry), "%s", w);
                else if (!acid_range(npdm, n, &off, &size) || off != goff)
                    snprintf(ry, sizeof(ry), "its ACID sits at 0x%x (size %u), the game's at 0x%x (size %u)", off, size, goff, gsize);
                else if (same ? size != gsize
                              : !(size < gsize ||
                                  ((((uint64_t)off + size + 3) & ~3ull) + aci_size <= room &&
                                   (((uint64_t)off + size + 3) & ~3ull) + aci_size <= 0x4000u + STAGE_NPDM_PAD)))
                    snprintf(ry, sizeof(ry), "its ACID is %u bytes against the game's %u, in %llu bytes of room", size, gsize,
                             (unsigned long long)room);
                else {
                    PolicyLine pol[12];
                    int np = stage_policy(game, gn, npdm, n, 0, ents[i].name, pol, 12);
                    bool warn = false;
                    for (int j2 = 0; j2 < np; j2++) {
                        if (pol[j2].level == POLICY_BLOCKER || strstr(pol[j2].text, "could not be read"))
                            snprintf(ry, sizeof(ry), "policy: %s", pol[j2].text);
                        else if (pol[j2].level == POLICY_WARNING)
                            warn = true;
                    }
                    if (!ry[0] && !allow_warn && warn)
                        snprintf(ry, sizeof(ry), "policy warning (deferred)");
                    else if (!ry[0] && !same && size < gsize && warn) {
                        uint64_t need = (((uint64_t)off + size + 3) & ~3ull) + rd32(npdm + 0x74);
                        if (need > room || need > 0x4000u + STAGE_NPDM_PAD)
                            snprintf(ry, sizeof(ry), "its ACID+ACI0 needs %llu bytes in %llu bytes of room",
                                     (unsigned long long)need, (unsigned long long)room);
                    }
                }
                if (ry[0] && allow_warn == 1 && !same) app_log("HOME: host %s not used: %s", ents[i].name, ry);
                ok = ry[0] == 0;
                if (ok) {
                    d->id = id;
                    d->npdm = npdm;
                    d->n = n;
                    memcpy(d->info, info, sizeof(d->info));
                    npdm = NULL;
                    snprintf(d->name, sizeof(d->name), "%s", ents[i].name);
                    snprintf(p, sizeof(p), "%s/%s/host.ini", HOSTS_DIR, ents[i].name);
                    char *ini = read_text(VFS_SD, p, 4096), *nm = ini ? strstr(ini, "name=") : NULL;
                    if (nm && (nm == ini || nm[-1] == '\n')) {
                        nm += 5;
                        size_t k = strcspn(nm, "\r\n");
                        if (k >= sizeof(d->name)) k = sizeof(d->name) - 1;
                        if (k) snprintf(d->name, sizeof(d->name), "%.*s", (int)k, nm);
                    }
                    free(ini);
                }
                free(npdm);
                free(info);
            }
        }
    }
    free(ents);
    if (d->npdm) {
        uint64_t gid = npdm_program(game, gn);
        bool covers = npdm_acid_covers(d->npdm, d->n, gid);
        app_log("HOME: donor %s (%016llx): its ACID %s %016llx%s", d->name, (unsigned long long)d->id,
                covers ? "allows" : "does not allow", (unsigned long long)gid,
                covers ? "" : " -- Loader will refuse the launch");
        return true;
    }
    if (s1) {
        snprintf(why, whyn, seen ? "此提取包的游戏代码没有任天堂签名，且 SeedSwap 已知的 Switch 1 宿主都无法为它签名。"
                                 : "此提取包的游戏代码没有任天堂签名（.nup 从来都没有），需要一个已安装在本机上的 Switch 1 游戏为它签名。请在宿主（-）中添加一个，启动一次后再试。");
        return false;
    }
    snprintf(why, whyn,
             seen ? "SeedSwap 已知的 Switch 2 宿主都无法为该游戏签名。"
                  : plat_signature_source() == SIGSRC_HEN
                        ? "从文件提取的 Switch 2 游戏需要一个 Switch 2 宿主才能从主页启动，请在宿主（-）中添加一个。若仍无法读取，可先把一个 Switch 1 游戏添加到主页以开启签名补丁，再启动一次宿主后重试。"
                        : "从文件提取的 Switch 2 游戏需要一个 Switch 2 宿主才能从主页启动。请在宿主（-）中添加一个已安装的 Switch 2 游戏后重试。游戏卡需插在主机上，已归档的游戏需重新下载。");
    return false;
}

static int donor_npdm(Nca *n, uint8_t h[0xc00], Deltas *ds, const Donor *d, uint8_t **fitted_out, size_t *fitted_n,
                      char *err, size_t errn) {
    NcaSection s;
    uint64_t at, size, room = 0, size_at = 0;
    uint32_t off, len, doff, dlen;
    const char *layout = "The game's code section is laid out in a way SeedSwap can't change.";
    if (!exefs_file(n, &s, "main.npdm", &at, &size, &room, &size_at) || size < 0x80 || size > 0x4000) {
        snprintf(err, errn, "%s", layout);
        return -1;
    }
    uint8_t *old = malloc((size_t)size), *cur = NULL, *old_slot = NULL, *ht = NULL, *nt = NULL, *piece = NULL;
    int r = -1;
    if (!old || !nca_section_read(n, &s, at, old, (size_t)size) || memcmp(old, "META", 4) ||
        !acid_range(old, (size_t)size, &off, &len) || !acid_range(d->npdm, d->n, &doff, &dlen) ||
        off != doff) {
        snprintf(err, errn, "%s", layout);
        goto done;
    }
    uint32_t new_size = (uint32_t)size;
    if (dlen == len) {
        cur = malloc((size_t)size);
        if (!cur) {
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        memcpy(cur, old, (size_t)size);
        memcpy(cur + off, d->npdm + off, len);
        uint8_t *meta = NULL;
        if (!npdm_for_game(d->npdm, d->n, old, (size_t)size, true, &meta)) {
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        memcpy(cur, meta, 0x70);
        free(meta);
        char fit[200];
        int fitted = npdm_fit_acid(cur, (size_t)size, fit, sizeof(fit));
        if (fitted < 0) {
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        if (fitted) app_log("HOME: main.npdm made to fit %s's signature: %s", d->name, fit);
        if (!memcmp(cur, old, (size_t)size)) {
            if (fitted_out && !*fitted_out) {
                *fitted_out = cur;
                if (fitted_n) *fitted_n = (size_t)new_size;
                cur = NULL;
            }
            r = 0;
            goto done;
        }
        old_slot = old;
    } else if (dlen > len) {
        uint32_t aci = rd32(old + 0x70), aci_size = rd32(old + 0x74);
        if (aci < 0x40 || (uint64_t)aci + aci_size > size || memcmp(old + aci, "ACI0", 4)) {
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        uint8_t *aci_packed = malloc(aci_size ? (size_t)aci_size : 1);
        if (!aci_packed) {
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        uint32_t aci_new = aci_pack(old + aci, aci_size, aci_packed, aci_size);
        if (!aci_new) {
            free(aci_packed);
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        uint32_t aci_off = (off + dlen + 0xfu) & ~0xfu;
        new_size = aci_off + aci_new;
        uint64_t avail = room;
        if ((uint64_t)new_size > avail) {
            aci_off = (off + dlen + 3u) & ~3u;
            new_size = aci_off + aci_new;
        }
        if ((uint64_t)new_size > avail || new_size > 0x4000u + STAGE_NPDM_PAD) {
            free(aci_packed);
            snprintf(err, errn, "The game's main.npdm has no room for %s's larger signature (%u bytes needed, %llu "
                     "available).", d->name, (unsigned)new_size, (unsigned long long)avail);
            goto done;
        }
        cur = calloc(1, new_size);
        if (!cur) {
            free(aci_packed);
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        uint8_t *meta = NULL;
        if (!npdm_for_game(d->npdm, d->n, old, (size_t)size, true, &meta)) {
            free(aci_packed);
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        memcpy(cur, meta, 0x70);
        free(meta);
        wr32(cur + 0x70, aci_off);
        wr32(cur + 0x74, aci_new);
        wr32(cur + 0x78, off);
        wr32(cur + 0x7c, dlen);
        memcpy(cur + off, d->npdm + doff, dlen);
        memcpy(cur + aci_off, aci_packed, aci_new);
        free(aci_packed);
        char fit[200];
        int fitted = npdm_fit_acid(cur, (size_t)new_size, fit, sizeof(fit));
        if (fitted < 0) {
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        if (fitted) app_log("HOME: main.npdm made to fit %s's signature: %s", d->name, fit);
        old_slot = malloc((size_t)new_size);
        if (!old_slot || !nca_section_read(n, &s, at, old_slot, (size_t)new_size)) {
            snprintf(err, errn, "The game's code section can't be read.");
            goto done;
        }
    } else {
        uint32_t aci = rd32(old + 0x70), aci_size = rd32(old + 0x74);
        uint32_t daci = rd32(d->npdm + 0x70), daci_size = rd32(d->npdm + 0x74);
        if (aci < 0x40 || (uint64_t)aci + aci_size > size || memcmp(old + aci, "ACI0", 4) || daci < 0x40 ||
            (uint64_t)daci + daci_size > d->n || memcmp(d->npdm + daci, "ACI0", 4)) {
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        PolicyLine pol[12];
        int np = stage_policy(old, (size_t)size, d->npdm, d->n, 0, d->name, pol, 12);
        bool keep_own = true;
        for (int k = 0; k < np; k++)
            if (pol[k].level == POLICY_BLOCKER || pol[k].level == POLICY_WARNING) keep_own = false;
        const uint8_t *src_aci = keep_own ? old + aci : d->npdm + daci;
        uint32_t src_aci_size = keep_own ? aci_size : daci_size;
        uint8_t *aci_buf = malloc(src_aci_size ? (size_t)src_aci_size : 1);
        uint8_t *aci_packed = malloc(src_aci_size ? (size_t)src_aci_size : 1);
        if (!aci_buf || !aci_packed) {
            free(aci_buf);
            free(aci_packed);
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        memcpy(aci_buf, src_aci, src_aci_size);
        if (!keep_own) wr64(aci_buf + 0x10, rd64(h + 0x210) ? rd64(h + 0x210) : rd64(old + aci + 0x10));
        uint32_t aci_new = aci_pack(aci_buf, src_aci_size, aci_packed, src_aci_size);
        free(aci_buf);
        if (!aci_new) {
            free(aci_packed);
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        uint32_t aci_off = (off + dlen + 0xfu) & ~0xfu;
        new_size = aci_off + aci_new;
        uint64_t avail = room;
        if (new_size > size && (uint64_t)new_size > avail) {
            aci_off = (off + dlen + 3u) & ~3u;
            new_size = aci_off + aci_new;
        }
        if ((new_size > size && (uint64_t)new_size > avail) || new_size > 0x4000u + STAGE_NPDM_PAD) {
            free(aci_packed);
            snprintf(err, errn, "The game's main.npdm has no room for %s's signature (%u bytes needed, %llu available).",
                     d->name, (unsigned)new_size, (unsigned long long)avail);
            goto done;
        }
        cur = calloc(1, new_size);
        if (!cur) {
            free(aci_packed);
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        uint8_t *meta = NULL;
        if (!npdm_for_game(d->npdm, d->n, old, (size_t)size, true, &meta)) {
            free(aci_packed);
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        memcpy(cur, meta, 0x70);
        free(meta);
        wr32(cur + 0x70, aci_off);
        wr32(cur + 0x74, aci_new);
        wr32(cur + 0x78, off);
        wr32(cur + 0x7c, dlen);
        memcpy(cur + off, d->npdm + doff, dlen);
        memcpy(cur + aci_off, aci_packed, aci_new);
        free(aci_packed);
        char fit[200];
        int fitted = npdm_fit_acid(cur, (size_t)new_size, fit, sizeof(fit));
        if (fitted < 0) {
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        if (fitted) app_log("HOME: main.npdm made to fit %s's signature: %s", d->name, fit);
        old_slot = malloc((size_t)new_size);
        if (!old_slot || !nca_section_read(n, &s, at, old_slot, (size_t)new_size)) {
            snprintf(err, errn, "The game's code section can't be read.");
            goto done;
        }
    }
    uint8_t *fs = h + 0x400 + 0x200 * s.index;
    uint32_t bs = rd32(fs + 0x28), layers = rd32(fs + 0x2c);
    uint64_t ht_off = rd64(fs + 0x30), ht_size = rd64(fs + 0x38), pfs_off = rd64(fs + 0x40), pfs_size = rd64(fs + 0x48);
    uint64_t blocks = bs ? (pfs_size + bs - 1) / bs : 0;
    if (layers != 2 || bs < 0x200 || bs > (1u << 24) || (bs & (bs - 1)) || ht_size > (1u << 20) || ht_size < blocks * 32 ||
        ht_off + ht_size > s.end - s.start || at < pfs_off || at + new_size > pfs_off + pfs_size ||
        size_at < pfs_off || size_at + 8 > pfs_off + pfs_size) {
        snprintf(err, errn, "%s", layout);
        goto done;
    }
    ht = malloc((size_t)ht_size);
    nt = malloc((size_t)ht_size);
    piece = malloc(bs);
    uint8_t digest[32];
    if (!ht || !nt || !piece || !nca_section_read(n, &s, ht_off, ht, (size_t)ht_size)) {
        snprintf(err, errn, "The game's code section can't be read.");
        goto done;
    }
    fsha256(ht, (size_t)ht_size, digest);
    if (memcmp(digest, fs + 0x08, 32)) {
        snprintf(err, errn, "%s", layout);
        goto done;
    }
    memcpy(nt, ht, (size_t)ht_size);
    uint64_t b0 = (at - pfs_off) / bs, b1 = (at + new_size - 1 - pfs_off) / bs;
    bool size_changed = new_size != size;
    uint64_t pb = size_changed ? (size_at - pfs_off) / bs : 0;
    bool pb_in = size_changed && pb >= b0 && pb <= b1;
    for (uint64_t b = b0; b <= b1; b++) {
        size_t pl = (b + 1) * bs <= pfs_size ? bs : (size_t)(pfs_size - b * bs);
        if (!nca_section_read(n, &s, pfs_off + b * bs, piece, pl)) {
            snprintf(err, errn, "The game's code section can't be read.");
            goto done;
        }
        int mode = block_mode(piece, pl, bs, ht + 32 * b);
        if (mode < 0) {
            snprintf(err, errn, "The game's code section fails its own checksums.");
            goto done;
        }
        uint64_t bstart = pfs_off + b * bs, lo = at > bstart ? at : bstart;
        uint64_t hi = at + new_size < bstart + pl ? at + new_size : bstart + pl;
        if (lo < hi) memcpy(piece + (lo - bstart), cur + (lo - at), (size_t)(hi - lo));
        if (pb_in && b == pb) {
            if (size_at + 8 > bstart + pl) {
                snprintf(err, errn, "%s", layout);
                goto done;
            }
            wr64(piece + (size_at - bstart), new_size);
        }
        block_hash(piece, pl, bs, mode, nt + 32 * b);
    }
    if (size_changed && !pb_in) {
        size_t pl = (pb + 1) * bs <= pfs_size ? bs : (size_t)(pfs_size - pb * bs);
        if (!nca_section_read(n, &s, pfs_off + pb * bs, piece, pl)) {
            snprintf(err, errn, "The game's code section can't be read.");
            goto done;
        }
        int mode = block_mode(piece, pl, bs, ht + 32 * pb);
        if (mode < 0) {
            snprintf(err, errn, "The game's code section fails its own checksums.");
            goto done;
        }
        if (size_at + 8 > pfs_off + pb * bs + pl) {
            snprintf(err, errn, "%s", layout);
            goto done;
        }
        wr64(piece + (size_at - (pfs_off + pb * bs)), new_size);
        block_hash(piece, pl, bs, mode, nt + 32 * pb);
    }
    if (!delta_add(ds, s.start + at, old_slot, cur, (size_t)new_size) ||
        !delta_add(ds, s.start + ht_off + 32 * b0, ht + 32 * b0, nt + 32 * b0, (size_t)(32 * (b1 - b0 + 1))) ||
        (size_changed && !pb_in &&
         !delta_add(ds, s.start + ht_off + 32 * pb, ht + 32 * pb, nt + 32 * pb, 32))) {
        snprintf(err, errn, "Not enough memory.");
        goto done;
    }
    if (size_changed) {
        uint8_t o8[8], n8[8];
        wr64(o8, size);
        wr64(n8, new_size);
        if (!delta_add(ds, s.start + size_at, o8, n8, 8)) {
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
    }
    fsha256(nt, (size_t)ht_size, fs + 0x08);
    fsha256(fs, 0x200, h + 0x280 + 0x20 * s.index);
    if (fitted_out && !*fitted_out) {
        *fitted_out = cur;
        if (fitted_n) *fitted_n = (size_t)new_size;
        cur = NULL;
    }
    r = 1;
done:
    if (old_slot && old_slot != old) free(old_slot);
    free(old);
    free(cur);
    free(ht);
    free(nt);
    free(piece);
    return r;
}

static void mark_header(uint8_t h[0xc00], const uint8_t *sig, uint32_t size, const uint8_t hash[32]) {
    uint32_t at = 0x200 - size;
    memmove(h + at, sig, size);
    memset(h, 0, at);
    memcpy(h, SIGCMD_CV_MAGIC, 8);
    wr32(h + SIGCMD_CV_PLACE, at);
    wr32(h + SIGCMD_CV_PLACE + 4, size);
    fsha256(h + 0x200, 0x200, h + SIGCMD_CV_BOUND);
    memcpy(h + SIGCMD_CV_HASH, hash, 32);
}

static int ph_write(void *placeholder, uint64_t off, const void *buf, size_t n) {
    return home_placeholder_write(placeholder, (int64_t)off, buf, n);
}

static bool header_finish(Job *j, const Item *it, const Nca *n, uint8_t h[0xc00], bool changed, bool signed_by_donor,
                          uint8_t enc[0xc00]) {
    CodeInfo *ci = it->plain && h[0x205] == NCA_PROGRAM ? info_add(j) : NULL;
    if (ci) {
        ci->program = rd64(h + 0x210);
        memset(ci->entry, 0, sizeof(ci->entry));
        fsha256(h + 0x200, 0x200, ci->entry);
        if (signed_by_donor)
            memcpy(ci->entry + 0x20, j->donor.info, 0x1a4);
        else
            fsha256(h + 0x200, 0x200, ci->entry + 0x20 + 0x180);
    }
    if (h[0x205] == NCA_PROGRAM && (signed_by_donor || it->plain || changed)) {
        const uint8_t *sig = n->header + 0x100;
        uint32_t size = 0x100;
        uint8_t hash[32], now[32];
        if (signed_by_donor) {
            sig = j->donor.info;
            for (int k = 0x100; k < 0x180; k++)
                if (j->donor.info[k]) size = 0x180;
            memcpy(hash, j->donor.info + 0x180, 32);
        } else {
            fsha256(n->header + 0x200, 0x200, hash);
        }
        fsha256(h + 0x200, 0x200, now);
        if (size != 0x100 || memcmp(hash, now, 32) || memcmp(sig, h + 0x100, 0x100)) {
            mark_header(h, sig, size, hash);
            app_log("HOME: %s: header marked for the plugin (%s signature, 0x%x bytes)", n->e->name,
                    signed_by_donor ? j->donor.name : "the dump's", size);
        }
    }
    if (it->plain) {
        changed = true;
        aes128_xts_encrypt(it->pkg->header_key, 0, h, enc, 0xc00);
    } else if (changed) {
        aes128_xts_encrypt(it->pkg->header_key, 0, h, enc, 0xc00);
        CodeInfo *ci = h[0x205] == NCA_PROGRAM ? info_add(j) : NULL;
        if (ci) {
            ci->program = rd64(h + 0x210);
            uint8_t *e = ci->entry;
            memset(e, 0, sizeof(ci->entry));
            fsha256(h + 0x200, 0x200, e);
            memcpy(e + 0x20, n->header + 0x100, 0x100);
            fsha256(n->header + 0x200, 0x200, e + 0x20 + 0x180);
            e[0x20 + 0x1a0] = 1;
        }
    }
    return changed;
}

static int pfs_files(const uint8_t *p, size_t n, StagePfsFile *out, int max) {
    if (n < 16 || memcmp(p, "PFS0", 4)) return -1;
    uint32_t count = rd32(p + 4), strs = rd32(p + 8);
    size_t tab = 16 + 24 * (size_t)count + strs;
    if (!count || count > (uint32_t)max || tab > n) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = p + 16 + 24 * i;
        uint64_t off = rd64(e), sz = rd64(e + 8);
        uint32_t no = rd32(e + 16);
        const char *name = (const char *)p + 16 + 24 * (size_t)count + no;
        if (no >= strs || !memchr(name, 0, strs - no) || off > n - tab || sz > n - tab - off) return -1;
        out[i] = (StagePfsFile){name, p + tab + off, (size_t)sz};
    }
    return (int)count;
}

static uint8_t *code_pfs(Nca *n, const Deltas *ds, size_t *size, char *err, size_t errn) {
    NcaSection s = {0};
    uint64_t at = 0, len = 0;
    uint8_t *p = NULL;
    if (nca_section(n, 1, 0, &s) && !s.sparse && s.hash_type == 2) {
        at = rd64(s.fs + 0x40);
        len = rd64(s.fs + 0x48);
    }
    if (len < 16 || len > STAGE_EXEFS_MAX || at + len > s.end - s.start) {
        snprintf(err, errn, "The game's code section is laid out in a way SeedSwap can't change.");
        return NULL;
    }
    if (!(p = malloc((size_t)len))) {
        snprintf(err, errn, "Not enough memory.");
        return NULL;
    }
    if (!nca_section_read(n, &s, at, p, (size_t)len)) {
        free(p);
        snprintf(err, errn, "The dump could not be read (%s).", n->err[0] ? n->err : vfs_last_error());
        return NULL;
    }
    deltas_apply(ds, s.start + at, p, (size_t)len);
    *size = (size_t)len;
    return p;
}

static uint8_t *read_all(const char *path, size_t max, size_t *size) {
    int64_t n = -1;
    if (vfs_stat(VFS_SD, path, NULL, &n) || n <= 0 || (uint64_t)n > max) return NULL;
    VfsFile *f = vfs_open(VFS_SD, path, false);
    uint8_t *b = f ? malloc((size_t)n) : NULL;
    size_t got = 0;
    bool ok = b && vfs_read(f, 0, b, (size_t)n, &got) == 0 && got == (size_t)n;
    if (f) vfs_close(f);
    if (!ok) {
        free(b);
        return NULL;
    }
    *size = (size_t)n;
    return b;
}

static uint8_t *new_code(const Job *j, const uint8_t *dump, size_t dump_n, size_t *size, char *err, size_t errn) {
    StagePfsFile d[STAGE_MAX_FILES + 2], l[STAGE_MAX_FILES + 2], f[STAGE_MAX_FILES + 2];
    char renamed[STAGE_MAX_FILES + 2][16];
    int dn = pfs_files(dump, dump_n, d, STAGE_MAX_FILES + 2), fn = 0;
    uint8_t *lib = NULL, *out = NULL;
    size_t lib_n = 0;
    if (dn < 0) {
        snprintf(err, errn, "The game's code section can't be read.");
        return NULL;
    }
    if (j->t.files == HOME_FILES_LIBRARY) {
        int ln = (lib = read_all(j->t.exefs, STAGE_EXEFS_MAX, &lib_n)) ? pfs_files(lib, lib_n, l, STAGE_MAX_FILES + 2) : -1;
        bool npdm = false;
        for (int i = 0; i < dn; i++)
            if (!strcmp(d[i].name, "main.npdm")) {
                f[fn++] = d[i];
                npdm = true;
            }
        for (int i = 0; i < ln; i++)
            if (strcmp(l[i].name, "main.npdm") && fn < STAGE_MAX_FILES + 2) f[fn++] = l[i];
        if (ln < 0 || !npdm || fn < 2) {
            snprintf(err, errn, "The game's code in the library (%s) can't be read.", j->t.exefs);
            free(lib);
            return NULL;
        }
    } else {
        for (int i = 0; i < dn; i++) f[fn++] = d[i];
    }
    fn = stage_pfs_strip_injected(f, fn, renamed);
    size_t head = stage_pfs0_header(f, fn, NULL), total = head;
    for (int i = 0; i < fn; i++) total += f[i].size;
    if ((out = malloc(total))) {
        stage_pfs0_header(f, fn, out);
        size_t at = head;
        for (int i = 0; i < fn; i++) {
            memcpy(out + at, f[i].data, f[i].size);
            at += f[i].size;
        }
        *size = total;
    } else {
        snprintf(err, errn, "Not enough memory.");
    }
    free(lib);
    return out;
}

typedef struct {
    const uint8_t *mem;
    VfsFile *f;
} RomfsSource;

static bool program_rebuild(Job *j, int index, Nca *n, uint8_t h[0xc00], const Deltas *ds, bool signed_by_donor,
                            ProgressFn cb, int64_t *done, bool *stopped, char *err, size_t errn) {
    Item *it = &j->items[index];
    static const char NOTE[] = "The game's files are in SeedSwap's library copy.\n";
    StagePfsFile note = {"seedswap.txt", (const uint8_t *)NOTE, sizeof(NOTE) - 1};
    uint8_t *dump = NULL, *code = NULL, *head = NULL, *tiny = NULL, *lv[NUPKG_IVFC_LEVELS] = {0}, fs[0x200], master[32],
            enc[0xc00], ph[16];
    size_t dump_n = 0, code_n = 0, head_n = 0, tiny_n = 0;
    uint64_t code_sec = 0;
    bool ok = false, placed = false;
    Wb *w = NULL;
    RomfsSource src = {0};
    uint64_t romfs = 0;
    err[0] = 0;
    if (!(dump = code_pfs(n, ds, &dump_n, err, errn)) || !(code = new_code(j, dump, dump_n, &code_n, err, errn)))
        goto out;
    free(dump);
    dump = NULL;
    HomePrebuild *pb = j->t.files == HOME_FILES_LIBRARY ? j->t.prebuild : NULL;
    bool pb_candidate = pb && home_prebuild_ready(pb) && home_prebuild_content_id(pb) &&
                        !memcmp(home_prebuild_content_id(pb), it->id, 16);
    if (j->t.files == HOME_FILES_LIBRARY) {
        if (pb_candidate) {
            romfs = home_prebuild_romfs_size(pb);
        } else {
            if (!(src.f = vfs_open(VFS_SD, j->t.romfs, false))) {
                snprintf(err, errn, "The game's files in the library (%s) can't be opened (%s).", j->t.romfs,
                         vfs_last_error());
                goto out;
            }
            romfs = (uint64_t)vfs_size(src.f);
        }
    } else {
        if (!(tiny = nupkg_small_romfs(&note, 1, &tiny_n))) {
            snprintf(err, errn, "Not enough memory.");
            goto out;
        }
        src.mem = tiny;
        romfs = tiny_n;
    }
    bool use_pb = pb_candidate && home_prebuild_romfs_size(pb) == romfs;
    if (pb && !use_pb)
        app_log("HOME: %s: the prewritten data is not usable (ready=%d size=%llu/%llu)",
                n->e->name, home_prebuild_ready(pb), (unsigned long long)home_prebuild_romfs_size(pb),
                (unsigned long long)romfs);
    if (use_pb) {
        uint64_t capacity = home_prebuild_code_image_size(pb);
        if (!capacity || code_n > capacity) {
            app_log("HOME: %s: the prewritten data is not usable (code %zu/%llu bytes)",
                    n->e->name, code_n, (unsigned long long)capacity);
            use_pb = false;
        } else if (code_n < capacity) {
            uint8_t *grown = realloc(code, (size_t)capacity);
            if (!grown) {
                app_log("HOME: %s: the prewritten data is not usable (not enough memory to pad the code image)",
                        n->e->name);
                use_pb = false;
            } else {
                memset(grown + code_n, 0, (size_t)capacity - code_n);
                code = grown;
                code_n = (size_t)capacity;
            }
        }
    }
    if (!nupkg_pfs_head(code, code_n, fs, &head, &head_n, &code_sec)) {
        snprintf(err, errn, "Not enough memory.");
        goto out;
    }
    NupkgTree tr;
    nupkg_tree(romfs, &tr);
    const uint64_t code_at = 0xc00, romfs_at = code_at + code_sec, total = romfs_at + tr.total;
    if (use_pb && (home_prebuild_romfs_at(pb) != romfs_at || home_prebuild_allocated_size(pb) != total)) {
        app_log("HOME: %s: the prewritten data is not usable (layout %llu/%llu, size %llu/%llu)",
                n->e->name, (unsigned long long)home_prebuild_romfs_at(pb), (unsigned long long)romfs_at,
                (unsigned long long)home_prebuild_allocated_size(pb), (unsigned long long)total);
        use_pb = false;
    }
    if (pb && !use_pb) {
        snprintf(err, errn, "The prewritten HOME data is not usable; the install was stopped rather than using more storage.");
        goto out;
    }
    if (!use_pb && j->t.files == HOME_FILES_LIBRARY && !src.f) {
        if (!(src.f = vfs_open(VFS_SD, j->t.romfs, false))) {
            snprintf(err, errn, "The prewritten HOME data is not usable, and the game's files in the library (%s) can't "
                     "be opened (%s).", j->t.romfs, vfs_last_error());
            goto out;
        }
        if ((uint64_t)vfs_size(src.f) != romfs) {
            snprintf(err, errn, "The prewritten HOME data is not usable, and the game's library copy has a different size.");
            goto out;
        }
    }
    memcpy(h + 0x200, "NCA3", 4);
    memset(h + 0x230, 0, 16);
    memset(h + 0x240, 0, 0xc0);
    memset(h + 0x400, 0, 0x800);
    wr64(h + 0x208, total);
    wr32(h + 0x240, (uint32_t)(code_at / 0x200));
    wr32(h + 0x244, (uint32_t)(romfs_at / 0x200));
    wr32(h + 0x250, (uint32_t)(romfs_at / 0x200));
    wr32(h + 0x254, (uint32_t)(total / 0x200));
    memcpy(h + 0x400, fs, 0x200);
    if (!use_pb) {
        for (int i = 0; i < NUPKG_IVFC_LEVELS - 1; i++) {
            size_t padded = (size_t)((tr.size[i] + NUPKG_IVFC_BLOCK - 1) / NUPKG_IVFC_BLOCK * NUPKG_IVFC_BLOCK);
            if (!(lv[i] = calloc(1, padded))) {
                snprintf(err, errn, "Not enough memory for the game's hash table.");
                goto out;
            }
        }
    }
    if (use_pb) {
        memcpy(ph, home_prebuild_placeholder(pb), 16);
        placed = true;
    } else {
        if (home_placeholder_create(it->id, ph, (int64_t)total)) {
            snprintf(err, errn, "No room for the game data could be made (%s).", home_last_error());
            goto out;
        }
        placed = true;
    }
    if (!(w = wb_start(ph_write, ph, home_last_error, CHUNK))) {
        snprintf(err, errn, "Not enough memory.");
        goto out;
    }
    char text[80];
    snprintf(text, sizeof(text), "Copying game data (%d of %d)", index + 1, j->item_count);
    uint64_t t0 = plat_ms();
    static const uint8_t zero[0x200];
    size_t pad = (size_t)(code_sec - head_n - code_n);
    ok = wb_write(w, code_at, head, head_n) && wb_write(w, code_at + head_n, code, code_n) &&
         (!pad || wb_write(w, code_at + head_n + code_n, zero, pad));
    free(code);
    code = NULL;
    free(head);
    head = NULL;
    if (use_pb) {
        *done += (int64_t)romfs;
        memcpy(master, home_prebuild_master(pb), 32);
        if (cb) cb(j->info.bytes ? (float)((double)*done / (double)j->info.bytes) : -1.0f,
                   "Finishing the prewritten HOME data");
    } else {
        for (uint64_t pos = 0; ok && pos < romfs;) {
            size_t k = romfs - pos < CHUNK ? (size_t)(romfs - pos) : CHUNK, got = 0;
            size_t kp = (k + NUPKG_IVFC_BLOCK - 1) / NUPKG_IVFC_BLOCK * NUPKG_IVFC_BLOCK;
            uint8_t *buf = wb_buf(w);
            if (src.mem) memcpy(buf, src.mem + pos, k);
            else if (vfs_read(src.f, (int64_t)pos, buf, k, &got) || got != k) {
                snprintf(err, errn, "The game's files in the library could not be read (%s).", vfs_last_error());
                ok = false;
                break;
            }
            memset(buf + k, 0, kp - k);
            for (size_t b = 0; b < kp; b += NUPKG_IVFC_BLOCK)
                fsha256(buf + b, NUPKG_IVFC_BLOCK, lv[NUPKG_IVFC_LEVELS - 2] + (pos + b) / NUPKG_IVFC_BLOCK * 32);
            if (!wb_put(w, romfs_at + tr.off[NUPKG_IVFC_LEVELS - 1] + pos, kp)) {
                snprintf(err, errn, "Writing the game data failed (%s).", wb_error(w));
                ok = false;
                break;
            }
            pos += k;
            *done += (int64_t)k;
            if (cb && !cb(j->info.bytes ? (float)((double)*done / (double)j->info.bytes) : -1.0f, text)) {
                *stopped = true;
                snprintf(err, errn, "已停止。");
                ok = false;
            }
        }
        for (int i = NUPKG_IVFC_LEVELS - 2; ok && i > 0; i--)
            for (uint64_t o = 0; o < tr.size[i]; o += NUPKG_IVFC_BLOCK)
                fsha256(lv[i] + o, NUPKG_IVFC_BLOCK, lv[i - 1] + o / NUPKG_IVFC_BLOCK * 32);
        for (int i = 0; ok && i < NUPKG_IVFC_LEVELS - 1; i++)
            ok = wb_write(w, romfs_at + tr.off[i], lv[i], (size_t)((tr.size[i] + NUPKG_IVFC_BLOCK - 1) /
                                                                   NUPKG_IVFC_BLOCK * NUPKG_IVFC_BLOCK));
        if (ok) fsha256(lv[0], NUPKG_IVFC_BLOCK, master);
    }
    if (ok) {
        nupkg_tree_fs(&tr, master, h + 0x600);
        fsha256(h + 0x400, 0x200, h + 0x280);
        fsha256(h + 0x600, 0x200, h + 0x2a0);
        header_finish(j, it, n, h, true, signed_by_donor, enc);
        ok = wb_write(w, 0, enc, sizeof(enc));
    }
    if (!ok && !err[0]) snprintf(err, errn, "Writing the game data failed (%s).", wb_error(w));
    if (ok && !wb_finish(w)) {
        snprintf(err, errn, "Writing the game data failed (%s).", wb_error(w));
        ok = false;
    }
    if (ok) {
        uint64_t ms = plat_ms() - t0;
        app_log("HOME: %s made again %s%s: code %zu bytes, files %llu bytes, %llu bytes in %.1f s", n->e->name,
                j->t.files == HOME_FILES_LIBRARY ? "from the library copy" : "with its code only",
                use_pb ? " with prewritten data" : "", code_n, (unsigned long long)romfs, (unsigned long long)total,
                (double)ms / 1000);
        it->size = total;
    }
out:
    wb_free(w);
    if (ok && home_content_register(it->id, ph)) {
        snprintf(err, errn, "The game data could not be registered (%s).", home_last_error());
        ok = false;
    }
    if (!ok && placed) home_placeholder_delete(ph);
    if (src.f) vfs_close(src.f);
    for (int i = 0; i < NUPKG_IVFC_LEVELS - 1; i++) free(lv[i]);
    free(dump);
    free(code);
    free(head);
    free(tiny);
    return ok;
}

static bool install_item(Job *j, int index, ProgressFn cb, int64_t *done, bool *stopped, char *err, size_t errn) {
    Item *it = &j->items[index];
    Nca n;
    if (!nca_open(it->pkg, it->entry, &n, err, errn)) return false;
    uint8_t h[0xc00], enc[0xc00];
    memcpy(h, n.header, sizeof(h));
    int changed = fix_header(&n, h, err, errn);
    if (changed < 0) { nca_close(&n); return false; }
    Deltas ds = {0};
    char made_up_name[0x200] = "";
    int control = 0;
    uint8_t *built = NULL;
    size_t built_n = 0;
    if (h[0x205] == NCA_CONTROL && j->icon) {
        char why[160];
        if (!it->pkg->have_header_key) snprintf(why, sizeof(why), "prod.keys is needed for a new icon");
        else built = control_icon(&n, j->icon, j->icon_n, &built_n, &control, made_up_name, why, sizeof(why));
        if (built) {
            app_log("HOME: %s: control data made again with the chosen icon (%zu bytes)", n.e->name, j->icon_n);
            control_keep(&n, h, it->pkg->header_key, j->info.app_id, it->id);
            memcpy(h, built, sizeof(h));
            j->icon_used = true;
        } else {
            app_log("HOME: %s: the dump's icon kept: %s", n.e->name, why);
            j->icon_kept = true;
        }
    }
    if (h[0x205] == NCA_CONTROL && !built) control = control_fix(&n, h, &ds, made_up_name);
    if (control || built) changed = 1;
    if (control & CONTROL_NO_BCAT) app_log("HOME: %s: control data says the game has no BCAT", n.e->name);
    if (control & CONTROL_LANGS) app_log("HOME: %s: control data lists the languages %#x", n.e->name, g_languages);
    if (control & CONTROL_SAVE)
        app_log("HOME: %s: control data had no save sizes; account save 256 MiB, journal 128 MiB, temporary storage "
                "128 MiB", n.e->name);
    if (control & CONTROL_NAME) app_log("HOME: %s: made-up game name spaced: \"%s\"", n.e->name, made_up_name);
    if (control & CONTROL_CLIPS) app_log("HOME: %s: control data had video clips off; now on", n.e->name);
    if (control & CONTROL_ACD) app_log("HOME: %s: control data cleared stale ACD/multi-program fields", n.e->name);
    bool signed_by_donor = false;
    if (it->plain && h[0x205] == NCA_PROGRAM && j->donor.npdm && it->donor_sig) {
        if (!j->stand_game && exefs_npdm(&n, &j->stand_game, &j->stand_game_n, NULL)) {
            j->stand_slots = nca_module_slots(&n);
            if (j->t.files == HOME_FILES_LIBRARY) j->stand_slots |= exefs_module_slots(j->t.exefs);
        }
        int r = donor_npdm(&n, h, &ds, &j->donor, &j->fitted_npdm, &j->fitted_npdm_n, err, errn);
        if (r < 0) {
            deltas_free(&ds);
            nca_close(&n);
            return false;
        }
        signed_by_donor = true;
        if (r) app_log("HOME: %s: main.npdm carries %s's signed ACID", n.e->name, j->donor.name);
    }
    if (h[0x205] == NCA_PROGRAM && j->t.files != HOME_FILES_DUMP) {
        bool ok = program_rebuild(j, index, &n, h, &ds, signed_by_donor, cb, done, stopped, err, errn);
        deltas_free(&ds);
        nca_close(&n);
        return ok;
    }
    changed = header_finish(j, it, &n, h, changed, signed_by_donor, enc);
    uint64_t total = built ? built_n : n.size;
    it->size = total;
    uint8_t ph[16];
    if (home_placeholder_create(it->id, ph, (int64_t)total)) {
        snprintf(err, errn, "No room for the game data could be made (%s).", home_last_error());
        free(built);
        deltas_free(&ds);
        nca_close(&n);
        return false;
    }
    Wb *w = wb_start(ph_write, ph, home_last_error, CHUNK);
    bool ok = w != NULL;
    if (!ok) snprintf(err, errn, "Not enough memory.");
    char text[80];
    snprintf(text, sizeof(text), "Copying game data (%d of %d)", index + 1, j->item_count);
    uint64_t t0 = plat_ms();
    for (uint64_t off = 0; ok && off < total;) {
        size_t k = total - off < CHUNK ? (size_t)(total - off) : CHUNK;
        uint8_t *buf = wb_buf(w);
        if (built) {
            memcpy(buf, built + off, k);
        } else if (!nca_read_raw(&n, off, buf, k)) {
            snprintf(err, errn, "The dump could not be read (%s).", vfs_last_error());
            ok = false;
            break;
        }
        deltas_apply(&ds, off, buf, k);
        if (!off && changed) memcpy(buf, enc, k < sizeof(enc) ? k : sizeof(enc));
        if (!wb_put(w, off, k)) {
            snprintf(err, errn, "Writing the game data failed (%s).", wb_error(w));
            ok = false;
            break;
        }
        off += k;
        *done += (int64_t)k;
        if (cb && !cb(j->info.bytes ? (float)((double)*done / (double)j->info.bytes) : -1.0f, text)) {
            *stopped = true;
            snprintf(err, errn, "已停止。");
            ok = false;
        }
    }
    if (ok && !wb_finish(w)) {
        snprintf(err, errn, "Writing the game data failed (%s).", wb_error(w));
        ok = false;
    }
    if (ok) {
        uint64_t ms = plat_ms() - t0;
        app_log("HOME: %s copied in %.1f s (%.0f MB/s), %s, waited %.1f s for the card", n.e->name, (double)ms / 1000,
                ms ? (double)total / 1e3 / (double)ms : 0.0, wb_threaded(w) ? "written behind" : "written in one thread",
                (double)wb_wait_ms(w) / 1000);
    }
    wb_free(w);
    free(built);
    deltas_free(&ds);
    nca_close(&n);
    if (ok && home_content_register(it->id, ph)) {
        snprintf(err, errn, "The game data could not be registered (%s).", home_last_error());
        ok = false;
    }
    if (!ok) home_placeholder_delete(ph);
    return ok;
}

static size_t extended_data_size(const uint8_t *c) {
    uint16_t ext = rd16(c + 0xe);
    return c[0xc] == META_PATCH && ext >= 0x10 ? rd32(c + 0x20 + 0xc) : 0;
}

static uint8_t *meta_blob(const Job *j, const Meta *m, size_t *size) {
    const uint8_t *c = m->cnmt;
    uint16_t ext = rd16(c + 0xe), records = rd16(c + 0x10), metas = rd16(c + 0x12);
    size_t data_at = 0x20 + ext + 0x38 * (size_t)records + 0x10 * (size_t)metas, data = extended_data_size(c);
    if (data_at + data > m->cnmt_size) return NULL;
    int kept = 0;
    for (unsigned r = 0; r < records; r++) kept += c[0x20 + ext + 0x38 * r + 0x36] != 6;
    size_t n = 8 + ext + 0x18 * (size_t)(kept + 1) + 0x10 * (size_t)metas + data;
    uint8_t *b = calloc(1, n);
    if (!b) return NULL;
    wr16(b, ext);
    wr16(b + 2, (uint16_t)(kept + 1));
    wr16(b + 4, metas);
    b[6] = c[0x14];
    bool s2 = (rd64(c) >> 56) == 0x04, s2_container = false;
    for (unsigned r = 0; r < records; r++) s2_container |= c[0x20 + ext + 0x38 * r + 0x20 + 0x15] != 0;
    b[7] = c[0xd] ? c[0xd] : (s2 || s2_container) ? 1 : 0;
    memcpy(b + 8, c + 0x20, ext);
    uint8_t *info = b + 8 + ext;
    const Item *mi = &j->items[m->item];
    memcpy(info, mi->id, 16);
    wr32(info + 0x10, (uint32_t)mi->size);
    info[0x14] = (uint8_t)(mi->size >> 32);
    if (s2_container) info[0x15] = 1;
    info += 0x18;
    for (unsigned r = 0; r < records; r++) {
        const uint8_t *rec = c + 0x20 + ext + 0x38 * r;
        if (rec[0x36] == 6) continue;
        memcpy(info, rec + 0x20, 0x18);
        for (int k = 0; k < j->item_count; k++)
            if (!memcmp(j->items[k].id, rec + 0x20, 16)) {
                wr32(info + 0x10, (uint32_t)j->items[k].size);
                info[0x14] = (uint8_t)(j->items[k].size >> 32);
            }
        info += 0x18;
    }
    memcpy(info, c + 0x20 + ext + 0x38 * (size_t)records, 0x10 * (size_t)metas + data);
    *size = n;
    return b;
}

static bool write_codeinfos(const Job *j, char *err, size_t errn) {
    for (int p = 0; p < j->program_count; p++) {
        const uint64_t folder = j->programs[p] & ~0xfffull;
        bool before = false;
        for (int k = 0; k < p; k++) before |= (j->programs[k] & ~0xfffull) == folder;
        if (before) continue;
        uint8_t data[KLFS_VERIFICATION_MAX * CODEINFO_ENTRY];
        int count = 0;
        for (int i = 0; i < j->info_count; i++)
            if ((j->infos[i].program & ~0xfffull) == folder) {
                if (count == KLFS_VERIFICATION_MAX) {
                    snprintf(err, errn, "该游戏的代码文件超过 %d 个；kaiHEN 最多只检查 %d 个。",
                             KLFS_VERIFICATION_MAX, KLFS_VERIFICATION_MAX);
                    return false;
                }
                memcpy(data + CODEINFO_ENTRY * count++, j->infos[i].entry, CODEINFO_ENTRY);
            }
        if (!count) continue;
        char path[128], dir[64];
        klfs_dir(folder, dir, sizeof(dir));
        klfs_code_verification_path(folder, path, sizeof(path));
        if (!mkdirs(VFS_SD, dir) || !write_whole(path, data, (size_t)count * CODEINFO_ENTRY)) {
            snprintf(err, errn, "%s cannot be written (%s).", path, vfs_last_error());
            return false;
        }
    }
    return true;
}

static bool g_adopted;

bool home_old_codeinfo_needed(void) { return !g_adopted; }

void home_adopt(void) {
    static bool done;
    if (done || klfs_level() < 3) return;
    done = true;
    bool failed = false;
    VfsEntry *e = NULL;
    int count = 0, installs = 0;
    if (vfs_list(VFS_SD, HOME_DIR, &e, &count)) {
        g_adopted = vfs_stat(VFS_SD, HOME_DIR, NULL, NULL) != 0;
        return;
    }
    for (int i = 0; i < count; i++) {
        if (e[i].is_dir || !ends_with(e[i].name, ".ini")) continue;
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", HOME_DIR, e[i].name);
        char *t = read_text(VFS_SD, path, 64 * 1024);
        if (!t) continue;
        installs++;
        uint8_t data[KLFS_VERIFICATION_MAX * CODEINFO_ENTRY];
        int records = 0;
        uint64_t first = 0;
        for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
            if (strncmp(l, "codeinfo=", 9)) continue;
            uint64_t program = strtoull(l + 9, NULL, 16);
            void *old = NULL;
            size_t on = 0;
            old_codeinfo_path(program, path, sizeof(path));
            if (!read_blob(VFS_SD, path, 8 + 4 * CODEINFO_ENTRY, &old, &on)) continue;
            const uint8_t *o = old;
            if (on >= 8 && !memcmp(o, "SSCI", 4) && o[4] == 2 && 8 + (size_t)o[5] * CODEINFO_ENTRY <= on) {
                if (!first) first = program;
                for (int k = 0; k < o[5] && records < KLFS_VERIFICATION_MAX; k++)
                    memcpy(data + CODEINFO_ENTRY * records++, o + 8 + CODEINFO_ENTRY * k, CODEINFO_ENTRY);
            }
            free(old);
        }
        free(t);
        if (!records) continue;
        char dir[64];
        klfs_dir(first, dir, sizeof(dir));
        klfs_code_verification_path(first, path, sizeof(path));
        if (vfs_stat(VFS_SD, path, NULL, NULL) == 0) continue;
        if (mkdirs(VFS_SD, dir) && write_whole(path, data, (size_t)records * CODEINFO_ENTRY))
            app_log("HOME: %s made from the old loader's files (%d record%s)", path, records, records == 1 ? "" : "s");
        else {
            app_log("ERROR HOME: %s could not be written: %s", path, vfs_last_error());
            failed = true;
        }
    }
    free(e);
    g_adopted = !failed;
    if (installs && plat_signature_patches() == 0) {
        int rc = plat_signature_patches_set(true);
        if (rc) app_log("ERROR HOME: signature patches could not be turned on (0x%x)", (unsigned)rc);
        else app_log("HOME: signature patches turned on for the games SeedSwap put on HOME");
    }
}

static bool job_base_only(Job *j, const char *base_path, const char *keys_path, char *err, size_t errn) {
    HomeTarget t = j->t;
    const uint8_t *icon = j->icon;
    size_t icon_n = j->icon_n;
    int n = j->console_n, cap = j->console_cap;
    uint8_t (*c)[24] = j->console;
    bool *keep = j->keep;
    j->console = NULL;
    j->keep = NULL;
    j->console_n = j->console_cap = 0;
    job_close(j);
    bool ok = job_open(base_path, NULL, keys_path, j, err, errn) && job_target(j, &t, err, errn);
    free(j->console);
    free(j->keep);
    j->console = c;
    j->keep = keep;
    j->console_n = n;
    j->console_cap = cap;
    j->icon = icon;
    j->icon_n = icon_n;
    return ok;
}

static bool console_plan(Job *j, const char *base_path, const char *keys_path, char *err, size_t errn) {
    uint64_t app = j->info.app_id;
    bool whole = j->t.files == HOME_FILES_DUMP && !j->t.stub_package, theirs = false;
    uint32_t tv = 0;
    for (int i = 0; i < j->console_n; i++)
        if (j->console[i][12] == META_PATCH) {
            theirs = true;
            if (rd32(j->console[i] + 8) > tv) tv = rd32(j->console[i] + 8);
        }
    const Meta *mine = NULL;
    for (int k = 0; k < j->meta_count; k++)
        if (j->metas[k].key[12] == META_PATCH) mine = &j->metas[k];
    if (theirs && whole && mine && mine->version <= tv) {
        app_log("HOME: %016llx: the console's own update v%u kept, the dump's v%u left out", (unsigned long long)app,
                tv, mine->version);
        if (!job_base_only(j, base_path, keys_path, err, errn)) return false;
        mine = NULL;
    }
    int kept = 0;
    for (int i = 0; i < j->console_n; i++) {
        uint8_t type = j->console[i][12];
        j->keep[i] = type != META_APPLICATION && (type != META_PATCH || (whole && !mine));
        kept += j->keep[i];
    }
    if (theirs && !(whole && !mine))
        app_log("HOME: %016llx: the console's own update v%u stays installed but off the HOME entry while SeedSwap's "
                "install is there", (unsigned long long)app, tv);
    app_log("HOME: %016llx: %d of the console's own %d part%s stay on the HOME entry", (unsigned long long)app, kept,
            j->console_n, j->console_n == 1 ? "" : "s");
    return true;
}

static int check_free(Job *j, const char *base_path, const char *keys_path, char *err, size_t errn) {
    uint64_t app = j->info.app_id;
    int exists = home_record_exists(app);
    if (exists < 0) {
        snprintf(err, errn, "The console's title list cannot be read (%s).", home_last_error());
        return -1;
    }
    bool ours = home_is_ours(app);
    j->console_n = 0;
    if (ours) {
        char path[96];
        ini_path(app, path, sizeof(path));
        char *t = read_text(VFS_SD, path, 64 * 1024);
        int n = 0;
        uint8_t *c = t ? ini_records(t, "console=", &n) : NULL;
        if (c && n && console_room(j, n)) {
            j->console_n = n;
            memcpy(j->console, c, 24 * (size_t)n);
        }
        free(c);
        free(t);
    } else if (exists) {
        int n = 0, r = 0;
        for (int cap = 64; !r; cap *= 2) {
            if (!console_room(j, cap)) {
                snprintf(err, errn, "Not enough memory.");
                return -1;
            }
            r = home_record_list(app, j->console, j->console_cap, &n);
            if (!r && n < j->console_cap) break;
        }
        if (r) {
            snprintf(err, errn, "This game (%016llx) is already on the console, and its HOME entry can't be read (%s).",
                     (unsigned long long)app, home_last_error());
            return -1;
        }
        j->console_n = n;
        for (int i = 0; i < n; i++)
            if (j->console[i][12] == META_APPLICATION &&
                (j->console[i][16] == STORAGE_NAND || j->console[i][16] == STORAGE_SD)) {
                snprintf(err, errn, "This game (%016llx) is already installed on the console. SeedSwap leaves it alone.",
                         (unsigned long long)app);
                return -1;
            }
    }
    if (j->console_n && !console_plan(j, base_path, keys_path, err, errn)) return -1;
    if (!ours)
        for (int i = 0; i < j->item_count; i++)
            if (home_content_has(j->items[i].id)) {
                snprintf(err, errn, "Some of this game's data is already %s from another install. "
                         "SeedSwap leaves it alone.", home_where_name(j->info.where));
                return -1;
            }
    return ours ? 1 : 0;
}

static bool job_target(Job *j, const HomeTarget *t, char *err, size_t errn) {
    j->t = *t;
    j->info.where = t->where;
    j->info.files_sd = t->files == HOME_FILES_STUB || (t->files == HOME_FILES_DUMP && t->stub_package);
    if (t->files == HOME_FILES_DUMP) return true;
    uint64_t files = 0x10000, extra = 0;
    if (t->files == HOME_FILES_LIBRARY) {
        int64_t rs = -1, es = -1;
        bool prebuilt = home_prebuild_ready(t->prebuild);
        if (prebuilt) rs = (int64_t)home_prebuild_romfs_size(t->prebuild);
        bool romfs_ok = prebuilt || (t->romfs && vfs_stat(VFS_SD, t->romfs, NULL, &rs) == 0);
        if (!t->exefs || !t->romfs || !romfs_ok || vfs_stat(VFS_SD, t->exefs, NULL, &es) ||
            rs <= 0) {
            snprintf(err, errn, "The game's library copy can't be read (%s).", t->romfs ? t->romfs : "no files given");
            return false;
        }
        NupkgTree tr;
        nupkg_tree((uint64_t)rs, &tr);
        files = tr.total;
        extra = (uint64_t)es;
    }
    j->info.bytes = 0;
    for (int i = 0; i < j->item_count; i++) {
        Item *it = &j->items[i];
        if (it->program) {
            Nca n;
            NcaSection s;
            char e2[240];
            uint64_t code = 32u << 20;
            if (nca_open(it->pkg, it->entry, &n, e2, sizeof(e2))) {
                if (nca_section(&n, 1, 0, &s)) code = s.end - s.start;
                nca_close(&n);
            }
            it->size = 0xc00 + code + extra + files;
        }
        j->info.bytes += (int64_t)it->size;
    }
    return true;
}

bool home_check(const char *base_path, const char *update_path, const char *keys_path, const HomeTarget *t,
                HomeInstall *out, char *err, size_t errn) {
    if (!patches_ready(err, errn)) return false;
    Job *j = calloc(1, sizeof(Job));
    if (!j) { snprintf(err, errn, "Not enough memory."); return false; }
    HomeWhere where = t->where;
    bool opened = job_open(base_path, update_path, keys_path, j, err, errn), ok = opened && job_target(j, t, err, errn);
    int64_t room = -1;
    if (ok && home_open(where)) {
        int64_t unused;
        home_where_ready(where, &unused, err, errn);
        ok = false;
    } else if (ok) {
        ok = check_free(j, base_path, keys_path, err, errn) >= 0;
        room = home_free_space();
        if (room >= 0 && home_prebuild_ready(t->prebuild)) room += (int64_t)home_prebuild_allocated_size(t->prebuild);
        home_close();
    }
    char path[96];
    ini_path(j->info.app_id, path, sizeof(path));
    char *old = ok ? read_text(VFS_SD, path, 64 * 1024) : NULL;
    HomeInstall was;
    if (old && room >= 0 && parse_install(old, &was) && was.where == where) room += was.bytes;
    free(old);
    if (ok && room >= 0 && room < j->info.bytes + HOME_SPARE) {
        char need[32], have[32];
        fmt_bytes(j->info.bytes, need, sizeof(need));
        fmt_bytes(room, have, sizeof(have));
        snprintf(err, errn, "The game needs %s %s; %s is free.", need, home_where_name(where), have);
        ok = false;
    }
    if (ok && out) *out = j->info;
    if (opened) job_close(j);
    free(j);
    return ok;
}

bool home_install(const char *base_path, const char *update_path, const char *keys_path, const HomeTarget *t,
                  const uint8_t *icon, size_t icon_n, ProgressFn cb, HomeInstall *out, char *err, size_t errn) {
    HomeWhere where = t->where;
    g_store_languages = t->store_languages;
    if (!home_check(base_path, update_path, keys_path, t, NULL, err, errn)) return false;
    if (plat_signature_patches() != 1) {
        int rc = plat_signature_patches_set(true);
        if (plat_signature_patches() != 1) {
            snprintf(err, errn, "Signature patches could not be turned on (0x%x). %s may say why.", (unsigned)rc,
                     plat_signature_source() == SIGSRC_HEN ? "SD:/kaihen/layeredfs/status.txt" : "SD:" SIGCMD_STATUS_FILE);
            return false;
        }
        app_log("HOME: signature patches turned on%s", rc ? ", but the choice could not be kept" : "");
    }
    Job *j = calloc(1, sizeof(Job));
    if (!j) { snprintf(err, errn, "Not enough memory."); return false; }
    if (!job_open(base_path, update_path, keys_path, j, err, errn)) { free(j); return false; }
    if (!job_target(j, t, err, errn)) {
        job_close(j);
        free(j);
        return false;
    }
    j->icon = icon && icon_n && icon_n <= HOME_ICON_MAX ? icon : NULL;
    j->icon_n = j->icon ? icon_n : 0;
    if (icon && !j->icon) app_log("HOME: the dump's icon kept: the chosen one is over %u KB", HOME_ICON_MAX / 1024);
    uint64_t app = j->info.app_id;
    bool ok = false, stopped = false, wrote = false;
    char path[96], e2[300];
    ini_path(app, path, sizeof(path));
    if (!open_where(where, err, errn)) goto done;
    int state = check_free(j, base_path, keys_path, err, errn);
    if (state < 0) goto close;
    if (state == 1) {
        char *old = read_text(VFS_SD, path, 64 * 1024);
        bool had_old = old != NULL;
        HomeWhere at = old ? where_of(old) : where;
        bool gone = old && (at == where || open_where(at, e2, sizeof(e2))) && undo(app, old, true, e2, sizeof(e2));
        free(old);
        if (at != where && !open_where(where, err, errn)) goto close;
        if (!gone) {
            snprintf(err, errn, "The earlier install could not be removed: %s", had_old ? e2 : "its list cannot be read.");
            goto close;
        }
        hosts_forget_asked(app);
        if (at != where) app_log("HOME: the earlier install %s removed", home_where_name(at));
    }
    if (!write_ini(j, false)) {
        snprintf(err, errn, "%s cannot be written (%s).", path, vfs_last_error());
        goto close;
    }
    wrote = true;
    app_log("HOME: installing %016llx v%u %s: %d files, %lld bytes, %d with a title key", (unsigned long long)app,
            j->info.version, home_where_name(where), j->info.contents, (long long)j->info.bytes, j->info.converted);
    int64_t done = 0;
    for (int i = 0; i < j->item_count; i++)
        if (!install_item(j, i, cb, &done, &stopped, err, errn)) goto close;
    if (cb && !cb(1.0f, "Adding the game to HOME")) { stopped = true; snprintf(err, errn, "已停止。"); goto close; }
    if (!write_codeinfos(j, err, errn)) goto close;
    if (j->stand_game && j->fitted_npdm && npdm_program(j->stand_game, j->stand_game_n)) {
        char sdir[64];
        klfs_dir(npdm_program(j->stand_game, j->stand_game_n), sdir, sizeof(sdir));
        if (mkdirs(VFS_SD, sdir)) {
            char lid[24];
            snprintf(lid, sizeof(lid), "%016llx", (unsigned long long)app);
            stand_apply(sdir, j->stand_game, j->stand_game_n, j->fitted_npdm, j->fitted_npdm_n, j->stand_slots,
                        "home", lib_language(lid));
        }
    }
    uint8_t keys[MAX_METAS][16];
    for (int i = 0; i < j->meta_count; i++) {
        size_t n = 0;
        uint8_t *blob = meta_blob(j, &j->metas[i], &n);
        int r = blob ? home_meta_set(j->metas[i].key, blob, n) : -1;
        free(blob);
        if (r) {
            snprintf(err, errn, "The content list could not be saved (%s).", blob ? home_last_error() : "it is cut short in the dump, or no memory");
            goto close;
        }
        memcpy(keys[i], j->metas[i].key, 16);
    }
    int nb = 0;
    uint8_t (*beside)[24] = j->console_n ? malloc(24 * (size_t)j->console_n) : NULL;
    for (int i = 0; beside && i < j->console_n; i++)
        if (j->keep[i]) memcpy(beside[nb++], j->console[i], 24);
    if (j->console_n && (!beside || (home_record_exists(app) == 1 && home_record_delete(app)) ||
                         home_record_push_with(app, (const uint8_t (*)[16])keys, j->meta_count,
                                               (const uint8_t (*)[24])beside, nb))) {
        snprintf(err, errn, "The HOME entry could not be added (%s).", beside ? home_last_error() : "no memory");
        free(beside);
        goto close;
    }
    free(beside);
    if (!j->console_n && home_record_push(app, (const uint8_t (*)[16])keys, j->meta_count)) {
        snprintf(err, errn, "The HOME entry could not be added (%s).", home_last_error());
        goto close;
    }
    if (j->device_save) {
        int made = save_create_device(app, j->device_size, j->device_journal);
        if (made < 0)
            app_log("HOME: %016llx: the device save could not be made (%s)", (unsigned long long)app, vfs_last_error());
        else
            app_log("HOME: %016llx: device save %s", (unsigned long long)app, made ? "made" : "already there");
    }
    if (home_launch_version(app, j->info.version)) app_log("HOME: launch version not set (%s)", home_last_error());
    if (home_control_invalidate(app)) app_log("HOME: name cache not cleared (%s)", home_last_error());
    if (!write_ini(j, true)) app_log("HOME: %s not marked complete (%s)", path, vfs_last_error());
    j->info.complete = true;
    j->info.icon = !icon ? 0 : j->icon_used && !j->icon_kept ? 1 : -1;
    if (out) *out = j->info;
    if (j->fitted_npdm && j->fitted_npdm_n && j->donor.npdm) {
        char why[120] = "", hdir[128], hp[160], ini[200];
        if (npdm_host_ok(j->fitted_npdm, j->fitted_npdm_n, app, j->donor.info, sizeof(j->donor.info), why, sizeof(why))) {
            snprintf(hdir, sizeof(hdir), "%s/%016llx", HOSTS_DIR, (unsigned long long)app);
            bool saved = mkdirs(VFS_SD, hdir);
            snprintf(hp, sizeof(hp), "%s/codeinfo.bin", hdir);
            saved = saved && write_whole(hp, j->donor.info, sizeof(j->donor.info));
            snprintf(hp, sizeof(hp), "%s/main.npdm", hdir);
            saved = saved && write_whole(hp, j->fitted_npdm, j->fitted_npdm_n);
            if (saved) {
                snprintf(hp, sizeof(hp), "%s/host.ini", hdir);
                snprintf(ini, sizeof(ini), "name=%s\nnpdm_from=HOME install\n", j->info.name);
                write_text(VFS_SD, hp, ini);
                app_log("HOME: %016llx: fitted main.npdm and code data stored for own host (%zu bytes)",
                        (unsigned long long)app, j->fitted_npdm_n);
            } else {
                app_log("HOME: %016llx: fitted main.npdm could not be stored for own host (%s)",
                        (unsigned long long)app, vfs_last_error());
            }
        } else {
            app_log("HOME: %016llx: fitted main.npdm skipped for own host (%s)", (unsigned long long)app, why);
        }
    }
    hosts_mark_stale(app);
    app_log("HOME: installed %016llx", (unsigned long long)app);
    ok = true;
close:
    if (!ok && wrote) {
        char *t = read_text(VFS_SD, path, 64 * 1024);
        if (t && undo(app, t, true, e2, sizeof(e2))) vfs_delete(VFS_SD, path);
        else app_log("HOME: undo of %016llx incomplete: %s", (unsigned long long)app, t ? e2 : "list unreadable");
        free(t);
        app_log("HOME: install of %016llx %s: %s", (unsigned long long)app, stopped ? "stopped" : "failed", err);
    }
    home_close();
done:
    job_close(j);
    free(j);
    return ok;
}

typedef struct {
    const uint8_t *p;
    size_t n;
} Mem;

static int mem_read(void *user, uint64_t off, void *buf, size_t n) {
    const Mem *m = user;
    if (off > m->n || n > m->n - off) return -1;
    memcpy(buf, m->p + off, n);
    return 0;
}

static bool content_replace(const uint8_t id[16], const uint8_t *data, size_t n, char *err, size_t errn) {
    uint8_t ph[16];
    if (home_placeholder_create(id, ph, (int64_t)n)) {
        snprintf(err, errn, "No room for the new control data could be made (%s).", home_last_error());
        return false;
    }
    for (size_t at = 0; at < n; at += CHUNK)
        if (home_placeholder_write(ph, (int64_t)at, data + at, n - at < CHUNK ? n - at : CHUNK)) {
            snprintf(err, errn, "Writing the new control data failed (%s).", home_last_error());
            home_placeholder_delete(ph);
            return false;
        }
    if (home_content_register(id, ph)) {
        snprintf(err, errn, "The new control data could not be registered (%s).", home_last_error());
        home_placeholder_delete(ph);
        return false;
    }
    return true;
}

static int control_set(uint64_t app, const uint8_t id[16], const char *keys, const uint8_t *icon, size_t icon_n,
                       uint64_t *size_out, char *err, size_t errn) {
    char path[SS_PATH_MAX + 80], dir[SS_PATH_MAX + 32], name[48], e2[300];
    kept_dir(app, dir, sizeof(dir));
    kept_path(app, id, path, sizeof(path));
    hex(id, 16, name);
    strcat(name, ".nca");
    bool have = vfs_stat(VFS_SD, path, NULL, NULL) == 0;
    int64_t size = 0;
    if (home_content_size(id, &size) || size <= 0 || (uint64_t)size > CONTROL_MAX) {
        snprintf(err, errn, "The game's control data can't be read (%s).", size > 0 ? "too large" : home_last_error());
        return -1;
    }
    StagePfsFile f = {name, NULL, (size_t)size};
    size_t hs = stage_pfs0_header(&f, 1, NULL);
    uint8_t *b = malloc(hs + (size_t)size), *data = NULL;
    void *kept = NULL;
    size_t dn = 0;
    Pkg *p = NULL;
    Nca n;
    memset(&n, 0, sizeof(n));
    int r = -1;
    if (!b) {
        snprintf(err, errn, "Not enough memory.");
        return -1;
    }
    stage_pfs0_header(&f, 1, b);
    const uint8_t *cur = b + hs;
    for (int64_t at = 0; at < size; at += 1 << 20) {
        size_t k = size - at < (1 << 20) ? (size_t)(size - at) : (size_t)1 << 20;
        if (home_content_read(id, at, b + hs + at, k)) {
            snprintf(err, errn, "The game's control data can't be read (%s).", home_last_error());
            goto done;
        }
    }
    Mem m = {b, hs + (size_t)size};
    if (!(p = pkg_open_loose(mem_read, &m, m.n, keys, e2, sizeof(e2))) || !nca_open(p, 0, &n, e2, sizeof(e2))) {
        snprintf(err, errn, "The game's control data can't be read: %s", e2);
        goto done;
    }
    NcaSection s;
    bool clear = nca_section(&n, 0, 0, &s) && s.encryption == 1;
    bool lost = !have && clear && (rd64(n.header + 0x210) >> 56) != 0x04;
    if (!icon) {
        if (!have && !lost) {
            r = 0;
            goto done;
        }
        if (!have) {
            snprintf(err, errn, "The dump's icon wasn't kept for this game. Add it to HOME again to get it back.");
            goto done;
        }
        if (!read_blob(VFS_SD, path, CONTROL_MAX, &kept, &dn)) {
            snprintf(err, errn, "%s can't be read (%s).", path, vfs_last_error());
            goto done;
        }
        data = kept;
        kept = NULL;
    } else {
        int what = 0;
        char made_up[0x200] = "", why[160];
        if (!(data = control_icon(&n, icon, icon_n, &dn, &what, made_up, why, sizeof(why)))) {
            snprintf(err, errn, "The icon can't be put in: %s.", why);
            goto done;
        }
        uint8_t enc[0xc00];
        aes128_xts_encrypt(p->header_key, 0, data, enc, sizeof(enc));
        memcpy(data, enc, sizeof(enc));
        if (!have && !lost && !(mkdirs(VFS_SD, dir) && write_whole(path, cur, (size_t)size))) {
            snprintf(err, errn, "%s can't be written (%s).", path, vfs_last_error());
            goto done;
        }
    }
    if (!content_replace(id, data, dn, err, errn)) {
        if (!home_content_has(id) && !content_replace(id, cur, (size_t)size, e2, sizeof(e2)))
            app_log("ERROR HOME: %016llx: its control data %s is gone: %s", (unsigned long long)app, name, e2);
        else if (icon && !have && !lost) vfs_delete(VFS_SD, path);
        goto done;
    }
    if (!icon) vfs_delete(VFS_SD, path);
    app_log("HOME: %016llx: %s %s", (unsigned long long)app, name,
            icon ? "made again with the chosen icon" : "put back as dumped");
    *size_out = dn;
    r = 1;
done:
    nca_close(&n);
    if (p) pkg_close(p);
    free(kept);
    free(data);
    free(b);
    return r;
}

int home_set_icon(uint64_t app, const char *keys_path, const uint8_t *icon, size_t icon_n, char *err, size_t errn) {
    app &= ~0xfffull;
    g_store_languages = 0;
    char path[96];
    ini_path(app, path, sizeof(path));
    char *t = read_text(VFS_SD, path, 64 * 1024);
    if (!t) {
        snprintf(err, errn, "SeedSwap didn't put %016llx on HOME.", (unsigned long long)app);
        return -1;
    }
    if (icon && icon_n > HOME_ICON_MAX) {
        free(t);
        snprintf(err, errn, "The icon is over %u KB.", HOME_ICON_MAX / 1024);
        return -1;
    }
    uint8_t keys[MAX_METAS][16], (*ids)[16] = NULL;
    uint64_t *sizes = NULL;
    int kc = 0, ic = 0, id_cap = 0, size_cap = 0, changed = 0, r = -1;
    bool failed = false;
    for (const char *l = t; l && *l && kc < MAX_METAS; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (!strncmp(l, "key=", 4) && unhex(l + 4, keys[kc], 16)) kc++;
    HomeWhere where = where_of(t);
    free(t);
    uint8_t *m = malloc(META_MAX);
    char *kt = keys_read(keys_path);
    if (!m || !kt) {
        snprintf(err, errn, !m ? "Not enough memory." : "prod.keys is needed for the game's control data.");
        free(m);
        free(kt);
        return -1;
    }
    if (!open_where(where, err, errn)) goto out;
    for (int k = 0; k < kc && !failed; k++) {
        size_t mn = 0;
        if (home_meta_get(keys[k], m, META_MAX, &mn) || mn < 8) {
            snprintf(err, errn, "The game's content list can't be read (%s).", home_last_error());
            goto close;
        }
        size_t at = 8 + rd16(m);
        for (unsigned i = 0; i < rd16(m + 2) && at + 0x18 * (i + 1) <= mn && !failed; i++) {
            const uint8_t *info = m + at + 0x18 * i;
            bool seen = false;
            for (int c = 0; c < ic; c++) seen |= !memcmp(ids[c], info, 16);
            if (info[0x16] != CONTENT_CONTROL || seen) continue;
            if (!grow(&ids, &id_cap, ic + 1, 16) || !grow(&sizes, &size_cap, ic + 1, sizeof(*sizes))) {
                snprintf(err, errn, "Not enough memory.");
                failed = true;
                break;
            }
            memcpy(ids[ic], info, 16);
            sizes[ic] = 0;
            int got = control_set(app, ids[ic], kt, icon, icon_n, &sizes[ic], err, errn);
            failed = got < 0;
            changed += got > 0;
            ic += !failed;
        }
    }
    for (int k = 0; changed && k < kc; k++) {
        size_t mn = 0;
        if (home_meta_get(keys[k], m, META_MAX, &mn) || mn < 8) {
            if (!failed) snprintf(err, errn, "The game's content list can't be read (%s).", home_last_error());
            failed = true;
            goto close;
        }
        size_t at = 8 + rd16(m);
        bool patched = false;
        for (unsigned i = 0; i < rd16(m + 2) && at + 0x18 * (i + 1) <= mn; i++) {
            uint8_t *info = m + at + 0x18 * i;
            for (int c = 0; c < ic; c++)
                if (sizes[c] && !memcmp(ids[c], info, 16)) {
                    wr32(info + 0x10, (uint32_t)sizes[c]);
                    info[0x14] = (uint8_t)(sizes[c] >> 32);
                    patched = true;
                }
        }
        if (patched && home_meta_set(keys[k], m, mn)) {
            if (!failed) snprintf(err, errn, "The game's content list could not be saved (%s).", home_last_error());
            failed = true;
            goto close;
        }
    }
    if (changed && home_control_invalidate(app)) app_log("HOME: name cache not cleared (%s)", home_last_error());
    if (!ic && !failed) snprintf(err, errn, "The game has no control data on HOME.");
    r = failed || !ic ? -1 : changed > 0;
close:
    home_close();
out:
    memset(kt, 0, strlen(kt));
    free(kt);
    free(m);
    free(ids);
    free(sizes);
    return r;
}

static uint8_t *ini_keys(const char *t, int *n) {
    int cap = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) cap += !strncmp(l, "key=", 4);
    uint8_t *k = malloc(16 * (size_t)(cap + 1));
    *n = 0;
    for (const char *l = t; k && l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (!strncmp(l, "key=", 4) && unhex(l + 4, k + 16 * *n, 16)) (*n)++;
    return k;
}

static bool key_listed(const uint8_t *keys, int n, uint64_t id, uint8_t type) {
    for (int i = 0; i < n; i++)
        if (rd64(keys + 16 * i) == id && keys[16 * i + 12] == type) return true;
    return false;
}

bool home_dlc_has(uint64_t app, uint64_t dlc) {
    app &= ~0xfffull;
    char path[96];
    ini_path(app, path, sizeof(path));
    char *t = read_text(VFS_SD, path, 64 * 1024);
    int n = 0;
    uint8_t *k = t ? ini_keys(t, &n) : NULL;
    bool has = k && key_listed(k, n, dlc, META_AOC);
    free(k);
    int nb = 0;
    uint8_t *b = t ? ini_records(t, "beside=", &nb) : NULL;
    for (int i = 0; b && i < nb && !has; i++) has = rd64(b + 24 * i) == dlc && b[24 * i + 12] == META_AOC;
    free(b);
    free(t);
    return has;
}

typedef struct {
    uint8_t *keys, *ids;
    int nkeys, nids;
    int64_t bytes;
    char *installed;
} DlcPlan;

static bool grow16(uint8_t **a, int n) {
    if (n & 15) return true;
    uint8_t *b = realloc(*a, 16 * (size_t)(n + 16));
    if (b) *a = b;
    return b != NULL;
}

static void job_clear(Job *j) {
    for (int i = 0; i < j->meta_count; i++) free(j->metas[i].cnmt);
    j->meta_count = j->item_count = j->info_count = 0;
}

static bool dlc_plan_add(Job *j, const char *dump, const uint8_t key[16], DlcPlan *p, char *err, size_t errn) {
    for (int i = 0; i < j->item_count; i++) {
        if (home_content_has(j->items[i].id)) {
            snprintf(err, errn, "Some of %s is already on the console from another install. SeedSwap leaves it alone.",
                     base_name(dump));
            return false;
        }
        if (!grow16(&p->ids, p->nids)) {
            snprintf(err, errn, "Not enough memory.");
            return false;
        }
        memcpy(p->ids + 16 * p->nids++, j->items[i].id, 16);
        p->bytes += (int64_t)j->items[i].size;
    }
    if (!grow16(&p->keys, p->nkeys)) {
        snprintf(err, errn, "Not enough memory.");
        return false;
    }
    memcpy(p->keys + 16 * p->nkeys++, key, 16);
    return true;
}

static bool dlc_pass(uint64_t app, uint32_t game, const char *const *paths, int npaths, const char *keys,
                     const uint8_t *listed, int nlisted, bool install, DlcPlan *p, HomeDlcInfo *info, ProgressFn cb,
                     int64_t *done, bool *stopped, char *err, size_t errn) {
    Job *j = calloc(1, sizeof(Job));
    if (!j) {
        snprintf(err, errn, "Not enough memory.");
        return false;
    }
    bool ok = true;
    for (int d = 0; ok && d < npaths; d++) {
        char e2[300];
        if (nup_is_name(paths[d])) {
            snprintf(err, errn, "%s is a .nup: its DLC can only go into the game's library copy.", base_name(paths[d]));
            ok = false;
            break;
        }
        memset(j, 0, sizeof(*j));
        j->info.bytes = p->bytes;
        if (!(j->f[0] = vfs_open(VFS_SD, paths[d], false))) {
            snprintf(err, errn, "%s cannot be opened (%s).", base_name(paths[d]), vfs_last_error());
            ok = false;
        } else if (!(j->pkg[0] = pkg_open(vfs_cb, j->f[0], (uint64_t)vfs_size(j->f[0]), keys, e2, sizeof(e2)))) {
            snprintf(err, errn, "%s: %s", base_name(paths[d]), e2);
            ok = false;
        }
        for (int k = 0; ok && pkg_meta(j->pkg[0], META_AOC, k); k++) {
            const PkgMeta *m = pkg_meta(j->pkg[0], META_AOC, k);
            if (m->other_id != app || key_listed(listed, nlisted, m->title_id, META_AOC)) continue;
            if (m->required > game) {
                if (!install) {
                    info->left_out++;
                    if (m->required > info->needs) info->needs = m->required;
                }
                continue;
            }
            uint8_t key[16] = {0};
            wr64(key, m->title_id);
            wr32(key + 8, m->version);
            key[12] = META_AOC;
            int at = -1;
            for (int i = 0; i < p->nkeys && at < 0; i++)
                if (install ? !memcmp(p->keys + 16 * i, key, 16) && !p->installed[i]
                            : rd64(p->keys + 16 * i) == m->title_id)
                    at = i;
            if (install != (at >= 0)) continue;
            job_clear(j);
            if (!add_meta(j, j->pkg[0], m, err, errn)) {
                ok = false;
                break;
            }
            if (!install) {
                ok = dlc_plan_add(j, paths[d], key, p, err, errn);
                continue;
            }
            for (int i = 0; ok && i < j->item_count; i++) ok = install_item(j, i, cb, done, stopped, err, errn);
            size_t n = 0;
            uint8_t *blob = ok ? meta_blob(j, &j->metas[0], &n) : NULL;
            if (ok && (!blob || home_meta_set(j->metas[0].key, blob, n))) {
                snprintf(err, errn, "The DLC's content list could not be saved (%s).",
                         blob ? home_last_error() : "it is cut short in the dump, or no memory");
                ok = false;
            }
            free(blob);
            if (ok) p->installed[at] = 1;
        }
        job_close(j);
    }
    free(j);
    return ok;
}

int home_dlc_add(uint64_t app, const char *const *paths, int npaths, const char *keys_path, bool check_only,
                 ProgressFn cb, HomeDlcInfo *info, char *err, size_t errn) {
    app &= ~0xfffull;
    char path[96];
    ini_path(app, path, sizeof(path));
    err[0] = 0;
    memset(info, 0, sizeof(*info));
    char *t = read_text(VFS_SD, path, 64 * 1024), *nt = NULL, *keys = NULL;
    HomeInstall in;
    if (!t || !parse_install(t, &in)) {
        snprintf(err, errn, "SeedSwap didn't put %016llx on HOME.", (unsigned long long)app);
        free(t);
        return -1;
    }
    if (!in.complete) snprintf(err, errn, "Its install didn't finish. Add it to HOME again first.");
    else if (in.files_sd) snprintf(err, errn, "It runs from its library copy, so its DLC goes in there.");
    if (err[0] || !patches_ready(err, errn)) {
        free(t);
        return -1;
    }
    keys = keys_read(keys_path);
    int nl = 0, r = -1;
    uint8_t *listed = ini_keys(t, &nl), *all = NULL, *skip = NULL;
    int nb = 0, ns = 0;
    uint8_t *b = ini_records(t, "beside=", &nb);
    if (listed && b && (skip = malloc(16 * (size_t)(nl + nb + 1)))) {
        memcpy(skip, listed, 16 * (size_t)nl);
        for (int i = 0; i < nb; i++) memcpy(skip + 16 * (nl + i), b + 24 * i, 16);
        ns = nl + nb;
    }
    free(b);
    DlcPlan p = {0};
    bool stopped = false, wrote = false, pushed = false;
    int64_t done = 0;
    if (!keys) snprintf(err, errn, "prod.keys is needed for DLC (SD:/switch/prod.keys).");
    else if (!listed || !skip) snprintf(err, errn, "Not enough memory.");
    if (err[0] || !open_where(in.where, err, errn)) goto out;
    if (!dlc_pass(app, in.version, paths, npaths, keys, skip, ns, false, &p, info, NULL, NULL, NULL, err, errn))
        goto close;
    info->bytes = p.bytes;
    int64_t room = home_free_space();
    if (room >= 0 && room < p.bytes + HOME_SPARE) {
        char need[32], have[32];
        fmt_bytes(p.bytes, need, sizeof(need));
        fmt_bytes(room, have, sizeof(have));
        snprintf(err, errn, "The DLC needs %s %s; %s is free.", need, home_where_name(in.where), have);
        goto close;
    }
    if (check_only || !p.nkeys) {
        r = p.nkeys;
        goto close;
    }
    if (plat_signature_patches() != 1) {
        plat_signature_patches_set(true);
        if (plat_signature_patches() != 1) {
            snprintf(err, errn, "Signature patches could not be turned on.");
            goto close;
        }
    }
    if (!(p.installed = calloc(1, (size_t)p.nkeys))) {
        snprintf(err, errn, "Not enough memory.");
        goto close;
    }
    size_t cap = strlen(t) + 48 * (size_t)(p.nkeys + p.nids) + 64;
    if (!(nt = malloc(cap))) {
        snprintf(err, errn, "Not enough memory.");
        goto close;
    }
    strcpy(nt, t);
    if (nt[0] && nt[strlen(nt) - 1] != '\n') strcat(nt, "\n");
    for (int i = 0; i < p.nkeys + p.nids; i++) {
        char h[33], line[48];
        hex(i < p.nkeys ? p.keys + 16 * i : p.ids + 16 * (i - p.nkeys), 16, h);
        snprintf(line, sizeof(line), "%s=%s\n", i < p.nkeys ? "key" : "content", h);
        strcat(nt, line);
    }
    char num[32];
    snprintf(num, sizeof(num), "%d", in.contents + p.nids);
    ini_text_set(&nt, "contents", num);
    snprintf(num, sizeof(num), "%lld", (long long)(in.bytes + p.bytes));
    ini_text_set(&nt, "bytes", num);
    if (!nt || !write_text(VFS_SD, path, nt)) {
        snprintf(err, errn, "%s cannot be written (%s).", path, vfs_last_error());
        goto close;
    }
    wrote = true;
    app_log("HOME: %016llx: adding %d DLC %s, %d files, %lld bytes", (unsigned long long)app, p.nkeys,
            home_where_name(in.where), p.nids, (long long)p.bytes);
    if (!dlc_pass(app, in.version, paths, npaths, keys, skip, ns, true, &p, info, cb, &done, &stopped, err, errn))
        goto close;
    if (cb && !cb(1.0f, "Adding the DLC to HOME")) {
        stopped = true;
        snprintf(err, errn, "已停止。");
        goto close;
    }
    if (!(all = malloc(16 * (size_t)(nl + p.nkeys)))) {
        snprintf(err, errn, "Not enough memory.");
        goto close;
    }
    memcpy(all, listed, 16 * (size_t)nl);
    memcpy(all + 16 * nl, p.keys, 16 * (size_t)p.nkeys);
    if (home_record_exists(app) == 1 && home_record_delete(app)) {
        snprintf(err, errn, "The HOME entry could not be updated (%s).", home_last_error());
        goto close;
    }
    pushed = true;
    if (push_entry(app, all, nl + p.nkeys, t)) {
        snprintf(err, errn, "The HOME entry could not be updated (%s).", home_last_error());
        goto close;
    }
    if (home_control_invalidate(app)) app_log("HOME: name cache not cleared (%s)", home_last_error());
    app_log("HOME: %016llx: %d DLC added", (unsigned long long)app, p.nkeys);
    r = p.nkeys;
close:
    if (r < 0 && wrote) {
        bool gone = true;
        for (int i = 0; i < p.nkeys; i++)
            if (home_meta_remove(p.keys + 16 * i)) app_log("HOME: DLC content list not removed (%s)", home_last_error());
        for (int i = 0; i < p.nids; i++)
            if (home_content_has(p.ids + 16 * i) && home_content_delete(p.ids + 16 * i)) gone = false;
        if (pushed && push_entry(app, listed, nl, t))
            app_log("ERROR HOME: %016llx: its HOME entry could not be put back (%s)", (unsigned long long)app,
                    home_last_error());
        if (gone) write_text(VFS_SD, path, t);
        else app_log("ERROR HOME: %016llx: DLC files left (%s); the list keeps them", (unsigned long long)app,
                     home_last_error());
        app_log("HOME: DLC for %016llx %s: %s", (unsigned long long)app, stopped ? "stopped" : "failed", err);
    }
    home_close();
out:
    if (keys) memset(keys, 0, strlen(keys));
    free(keys);
    free(all);
    free(listed);
    free(skip);
    free(p.keys);
    free(p.ids);
    free(p.installed);
    free(nt);
    free(t);
    return r;
}

#define VL_MAX 0x10000u
#define VL_MAGIC 0x31454c56u

static void vl_path(char *out, size_t n, const char *name) { snprintf(out, n, "%s/version-list/%s", SS_CONFIG, name); }

static bool vl_backup(const char *name, const VersionEntry *e, uint32_t count) {
    char p[SS_PATH_MAX + 64];
    vl_path(p, sizeof(p), "");
    mkdirs(VFS_SD, p);
    vl_path(p, sizeof(p), name);
    size_t n = 8 + (size_t)count * sizeof(*e);
    uint8_t *b = malloc(n);
    if (!b) return false;
    wr32(b, VL_MAGIC);
    wr32(b + 4, count);
    memcpy(b + 8, e, (size_t)count * sizeof(*e));
    bool ok = false;
    if (vfs_stat(VFS_SD, p, NULL, NULL) == 0) vfs_delete(VFS_SD, p);
    VfsFile *f = vfs_create(VFS_SD, p, (int64_t)n) == 0 ? vfs_open(VFS_SD, p, true) : NULL;
    if (f) {
        ok = vfs_write(f, 0, b, n) == 0 && vfs_flush(f) == 0;
        vfs_close(f);
    }
    free(b);
    return ok;
}

static VersionEntry *vl_read(uint32_t *count, char *err, size_t errn) {
    VersionEntry *list = malloc((size_t)VL_MAX * sizeof(*list));
    if (!list) {
        snprintf(err, errn, "Not enough memory.");
        return NULL;
    }
    if (home_version_list_read(list, VL_MAX, count) != 0) {
        snprintf(err, errn, "The console's version list can't be read: %s", home_last_error());
    } else if (*count >= VL_MAX) {
        snprintf(err, errn, "The console's version list is too long to change.");
    } else {
        char stamp[64];
        plat_now(stamp, sizeof(stamp), true);
        strcat(stamp, ".bin");
        char p[SS_PATH_MAX + 64];
        vl_path(p, sizeof(p), "original.bin");
        if ((vfs_stat(VFS_SD, p, NULL, NULL) == 0 || vl_backup("original.bin", list, *count)) &&
            vl_backup(stamp, list, *count))
            return list;
        snprintf(err, errn, "The version list couldn't be backed up. Nothing was changed.");
    }
    free(list);
    return NULL;
}

bool home_hide_update(uint64_t app, uint32_t version, char *err, size_t errn) {
    app &= ~0xfffull;
    uint32_t count = 0;
    VersionEntry *list = vl_read(&count, err, errn);
    if (!list) return false;
    VersionEntry *hit = NULL;
    for (uint32_t i = 0; i < count && !hit; i++)
        if (list[i].app == app || list[i].app == (app | 0x800)) hit = &list[i];
    bool ok = true;
    if (hit && (hit->version > version || hit->required > version)) {
        char p[SS_PATH_MAX + 64], key[17], value[48];
        vl_path(p, sizeof(p), "changes.ini");
        char *rec = read_text(VFS_SD, p, 1 << 20);
        snprintf(key, sizeof(key), "%016llx", (unsigned long long)hit->app);
        snprintf(value, sizeof(value), "%u %u %u", hit->version, hit->required, version);
        ini_text_set(&rec, key, value);
        if (!rec || !write_text(VFS_SD, p, rec)) {
            snprintf(err, errn, "%s couldn't be written. Nothing was changed.", p);
            ok = false;
        } else {
            uint32_t was = hit->version, was_required = hit->required;
            hit->version = version;
            if (hit->required > version) hit->required = version;
            ok = home_version_list_write(list, count) == 0;
            if (!ok) snprintf(err, errn, "The console's version list can't be written: %s", home_last_error());
            else app_log("HOME: version list: %016llx newest %u (was %u, required %u)", (unsigned long long)hit->app,
                         version, was, was_required);
        }
        free(rec);
    }
    free(list);
    return ok;
}

int home_show_updates(char *err, size_t errn) {
    char p[SS_PATH_MAX + 64];
    vl_path(p, sizeof(p), "changes.ini");
    char *rec = read_text(VFS_SD, p, 1 << 20);
    if (!rec) return 0;
    uint32_t count = 0;
    VersionEntry *list = vl_read(&count, err, errn);
    if (!list) {
        free(rec);
        return -1;
    }
    int undone = 0;
    for (uint32_t i = 0; i < count; i++) {
        char key[17], v[48];
        unsigned was, was_required, set;
        snprintf(key, sizeof(key), "%016llx", (unsigned long long)list[i].app);
        if (!ini_get(rec, key, v, sizeof(v)) || sscanf(v, "%u %u %u", &was, &was_required, &set) != 3 ||
            list[i].version != set)
            continue;
        list[i].version = was;
        list[i].required = was_required;
        undone++;
    }
    free(rec);
    if (undone && home_version_list_write(list, count) != 0) {
        snprintf(err, errn, "The console's version list can't be written: %s", home_last_error());
        free(list);
        return -1;
    }
    free(list);
    vfs_delete(VFS_SD, p);
    app_log("HOME: version list: %d change%s undone", undone, undone == 1 ? "" : "s");
    return undone;
}

bool home_updates_hidden(void) {
    char p[SS_PATH_MAX + 64];
    vl_path(p, sizeof(p), "changes.ini");
    return vfs_stat(VFS_SD, p, NULL, NULL) == 0;
}

bool home_repair_record(uint64_t app, char *err, size_t errn) {
    app &= ~0xfffull;
    char path[200];
    snprintf(path, sizeof(path), "%s/%016llx.ini", HOME_DIR, (unsigned long long)app);
    char *t = read_text(VFS_SD, path, 64 * 1024);
    HomeInstall in;
    if (!t || !parse_install(t, &in) || !in.complete) {
        free(t);
        snprintf(err, errn, "No completed SeedSwap HOME install for %016llx.", (unsigned long long)app);
        return false;
    }
    int nl = 0;
    uint8_t *listed = ini_keys(t, &nl);
    if (!listed || !nl) {
        free(listed);
        free(t);
        snprintf(err, errn, "No content list keys recorded for %016llx.", (unsigned long long)app);
        return false;
    }
    bool ok = open_where(in.where, err, errn);
    if (ok) {
        if (home_record_exists(app) == 1 && home_record_delete(app)) {
            snprintf(err, errn, "The old HOME entry could not be removed (%s).", home_last_error());
            ok = false;
        } else if (push_entry(app, listed, nl, t)) {
            snprintf(err, errn, "The HOME entry could not be added again (%s).", home_last_error());
            ok = false;
        } else {
            home_launch_version(app, in.version);
            home_control_invalidate(app);
            app_log("HOME: repaired record for %016llx (%d meta key(s))", (unsigned long long)app, nl);
        }
        home_close();
    }
    free(t);
    free(listed);
    return ok;
}
