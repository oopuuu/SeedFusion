// SPDX-License-Identifier: GPL-2.0-only
#include "home_prebuild.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto.h"
#include "util.h"
#include "wb.h"

#define DATA_BLOCK NUPKG_IVFC_BLOCK
#ifndef OUT_CHUNK
#define OUT_CHUNK (4u << 20)
#endif

typedef struct {
    uint8_t buf[DATA_BLOCK];
    size_t fill;
    uint64_t blocks;
} LevelAcc;

struct HomePrebuild {
    uint8_t content_id[16];
    uint8_t placeholder[16];
    HomeWhere where;
    uint64_t program_id;
    uint64_t romfs_size;
    uint64_t code_image_size;
    uint64_t code_sec;
    NupkgTree tree;
    uint64_t romfs_at;
    uint64_t data_at;
    uint64_t next;
    uint8_t block[DATA_BLOCK];
    size_t block_fill;
    uint64_t block_index;
    uint8_t out[OUT_CHUNK];
    size_t out_fill;
    uint64_t out_pos;
    LevelAcc lv[NUPKG_IVFC_LEVELS - 1];
    uint8_t master[32];
    Wb *wb;
    uint64_t start_ms;
    uint64_t flush_count;
    bool failed;
    bool finished;
    bool created;
    char err[200];
};

static void hex16(const uint8_t *b, char out[33]) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[2 * i] = digits[b[i] >> 4];
        out[2 * i + 1] = digits[b[i] & 15];
    }
    out[32] = 0;
}

static bool unhex16(const char *s, uint8_t out[16]) {
    int v;
    for (int i = 0; i < 16; i++) {
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return false;
        out[i] = (uint8_t)v;
    }
    return true;
}

static void recovery_dir(char out[SS_PATH_MAX + 32]) {
    snprintf(out, SS_PATH_MAX + 32, "%s/placeholders", NUPKG_DIR);
}

static void recovery_path(const uint8_t content[16], char *out, size_t outn) {
    char h[33], dir[SS_PATH_MAX + 32];
    hex16(content, h);
    recovery_dir(dir);
    snprintf(out, outn, "%s/%s.ini", dir, h);
}

static bool recovery_write(const HomePrebuild *pb, char *err, size_t errn) {
    char content[33], placeholder[33], path[SS_PATH_MAX + 80], dir[SS_PATH_MAX + 32], text[256];
    hex16(pb->content_id, content);
    hex16(pb->placeholder, placeholder);
    recovery_dir(dir);
    recovery_path(pb->content_id, path, sizeof(path));
    snprintf(text, sizeof(text), "content=%s\nplaceholder=%s\nwhere=%s\nprogram=%016llx\n",
             content, placeholder, pb->where == HOME_NAND ? "nand" : "sd", (unsigned long long)pb->program_id);
    if (!mkdirs(VFS_SD, dir) || !write_text(VFS_SD, path, text)) {
        snprintf(err, errn, "The HOME prebuild recovery note could not be written (%s).", vfs_last_error());
        return false;
    }
    return true;
}

static void set_error(HomePrebuild *pb, const char *text) {
    if (!pb->err[0]) snprintf(pb->err, sizeof(pb->err), "%s", text ? text : "write failed");
    pb->failed = true;
}

static int ph_write(void *user, uint64_t off, const void *buf, size_t n) {
    return home_placeholder_write((const uint8_t *)user, (int64_t)off, buf, n);
}

static bool level_feed(HomePrebuild *pb, int level, const uint8_t digest[32]);

static bool level_emit(HomePrebuild *pb, int level) {
    LevelAcc *lv = &pb->lv[level];
    uint64_t off = pb->romfs_at + pb->tree.off[level] + lv->blocks * DATA_BLOCK;
    if (!wb_write(pb->wb, off, lv->buf, DATA_BLOCK)) {
        char text[240];
        snprintf(text, sizeof(text), "Writing an IVFC hash block failed (%s).", wb_error(pb->wb));
        set_error(pb, text);
        return false;
    }
    lv->blocks++;
    lv->fill = 0;
    uint8_t digest[32];
    fsha256(lv->buf, DATA_BLOCK, digest);
    if (!level) {
        memcpy(pb->master, digest, 32);
        return true;
    }
    return level_feed(pb, level - 1, digest);
}

static bool level_feed(HomePrebuild *pb, int level, const uint8_t digest[32]) {
    LevelAcc *lv = &pb->lv[level];
    if (lv->fill + 32 > DATA_BLOCK) {
        set_error(pb, "Internal error: an IVFC hash level overran its block.");
        return false;
    }
    memcpy(lv->buf + lv->fill, digest, 32);
    lv->fill += 32;
    return lv->fill < DATA_BLOCK || level_emit(pb, level);
}

static bool flush_out(HomePrebuild *pb) {
    if (!pb->out_fill) return true;
    if (!wb_write(pb->wb, pb->data_at + pb->out_pos, pb->out, pb->out_fill)) {
        char text[240];
        snprintf(text, sizeof(text), "Writing the game data into HOME failed (%s).", wb_error(pb->wb));
        set_error(pb, text);
        return false;
    }
    pb->out_pos += pb->out_fill;
    pb->out_fill = 0;
    pb->flush_count++;
    return true;
}

static bool emit_data_block(HomePrebuild *pb) {
    if (pb->out_fill + DATA_BLOCK > sizeof(pb->out) && !flush_out(pb)) return false;
    memcpy(pb->out + pb->out_fill, pb->block, DATA_BLOCK);
    pb->out_fill += DATA_BLOCK;
    uint8_t digest[32];
    fsha256(pb->block, DATA_BLOCK, digest);
    pb->block_index++;
    pb->block_fill = 0;
    return level_feed(pb, NUPKG_IVFC_LEVELS - 2, digest);
}

static bool consume_data(HomePrebuild *pb, const uint8_t *p, size_t n) {
    while (n) {
        size_t k = DATA_BLOCK - pb->block_fill;
        if (k > n) k = n;
        memcpy(pb->block + pb->block_fill, p, k);
        pb->block_fill += k;
        pb->next += k;
        p += k;
        n -= k;
        if (pb->block_fill == DATA_BLOCK && !emit_data_block(pb)) return false;
    }
    return !pb->failed;
}

HomePrebuild *home_prebuild_start(HomeWhere where, uint64_t program_id, uint64_t romfs_size, uint64_t code_image_size,
                                  char *err, size_t errn) {
    if (!romfs_size) {
        snprintf(err, errn, "The game has no files to prebuild.");
        return NULL;
    }
    if (!code_image_size || code_image_size > STAGE_EXEFS_MAX) {
        snprintf(err, errn, "The game's code size for the HOME prebuild is invalid.");
        return NULL;
    }
    home_prebuild_cleanup_orphans();
    if (home_open(where)) {
        snprintf(err, errn, "The HOME content storage could not be opened (%s).", home_last_error());
        return NULL;
    }
    HomePrebuild *pb = calloc(1, sizeof(*pb));
    if (!pb) {
        snprintf(err, errn, "Not enough memory for the HOME prebuild state.");
        home_close();
        return NULL;
    }
    pb->where = where;
    pb->program_id = program_id;
    pb->romfs_size = romfs_size;
    pb->code_image_size = code_image_size;
    if (!nupkg_pfs_section_size((size_t)code_image_size, &pb->code_sec)) {
        snprintf(err, errn, "The game's code section size for the HOME prebuild is invalid.");
        free(pb);
        home_close();
        return NULL;
    }
    nupkg_tree(romfs_size, &pb->tree);
    pb->romfs_at = 0xc00 + pb->code_sec;
    pb->data_at = pb->romfs_at + pb->tree.off[NUPKG_IVFC_LEVELS - 1];
    char seed[96];
    snprintf(seed, sizeof(seed), "SeedSwap HOME prebuild:%016llx:%llu:%llu", (unsigned long long)program_id,
             (unsigned long long)romfs_size, (unsigned long long)code_image_size);
    uint8_t digest[32];
    fsha256((const uint8_t *)seed, strlen(seed), digest);
    memcpy(pb->content_id, digest, 16);
    uint64_t initial = pb->romfs_at + pb->tree.total;
    if (home_placeholder_create(pb->content_id, pb->placeholder, (int64_t)initial)) {
        snprintf(err, errn, "No room for the game data could be made (%s).", home_last_error());
        free(pb);
        home_close();
        return NULL;
    }
    pb->created = true;
    if (!recovery_write(pb, err, errn)) {
        home_prebuild_destroy(pb, true);
        return NULL;
    }
    pb->wb = wb_start(ph_write, pb->placeholder, home_last_error, OUT_CHUNK);
    if (!pb->wb) {
        snprintf(err, errn, "Not enough memory for the HOME data writer.");
        home_prebuild_destroy(pb, true);
        return NULL;
    }
    pb->start_ms = plat_ms();
    app_log("HOME: prebuild started (%s) for %016llx: files=%llu B, IVFC=%llu B, romfs_at=%llu, data_at=%llu, initial=%llu B, code_cap=%llu B, out_chunk=%u MiB, content=%02x%02x%02x%02x",
            where == HOME_NAND ? "nand" : "sd", (unsigned long long)program_id, (unsigned long long)romfs_size,
            (unsigned long long)pb->tree.total, (unsigned long long)pb->romfs_at, (unsigned long long)pb->data_at,
            (unsigned long long)initial, (unsigned long long)pb->code_sec, (unsigned)(OUT_CHUNK >> 20),
            pb->content_id[0], pb->content_id[1], pb->content_id[2], pb->content_id[3]);
    return pb;
}

int home_prebuild_write(void *user, uint64_t off, const void *buf, size_t n) {
    HomePrebuild *pb = user;
    static const uint8_t zero[DATA_BLOCK];
    if (!pb || pb->failed || pb->finished) return -1;
    if (off < pb->next || off + n < off || off + n > pb->romfs_size) {
        char text[160];
        snprintf(text, sizeof(text), "Internal error: HOME prebuild received invalid offsets %llu+%zu at %llu.",
                 (unsigned long long)off, n, (unsigned long long)pb->next);
        set_error(pb, text);
        return -1;
    }
    while (off > pb->next) {
        uint64_t left = off - pb->next;
        size_t fill = left < DATA_BLOCK ? (size_t)left : DATA_BLOCK;
        if (!consume_data(pb, zero, fill)) return -1;
    }
    if (!consume_data(pb, buf, n)) return -1;
    return pb->failed ? -1 : 0;
}

bool home_prebuild_finish_data(HomePrebuild *pb, char *err, size_t errn) {
    if (!pb || pb->failed) {
        snprintf(err, errn, "%s", pb && pb->err[0] ? pb->err : "The HOME prebuild failed.");
        return false;
    }
    if (pb->finished) return true;
    if (pb->next != pb->romfs_size) {
        snprintf(err, errn, "Internal error: HOME prebuild received %llu of %llu bytes.",
                 (unsigned long long)pb->next, (unsigned long long)pb->romfs_size);
        return false;
    }
    if (pb->block_fill) {
        memset(pb->block + pb->block_fill, 0, DATA_BLOCK - pb->block_fill);
        if (!emit_data_block(pb)) goto failed;
    }
    if (!flush_out(pb)) goto failed;
    for (int level = NUPKG_IVFC_LEVELS - 2; level >= 0; level--) {
        LevelAcc *lv = &pb->lv[level];
        uint64_t logical = lv->blocks * DATA_BLOCK + lv->fill;
        if (logical != pb->tree.size[level]) {
            snprintf(err, errn, "Internal error: IVFC level %d has %llu of %llu bytes.", level,
                     (unsigned long long)logical, (unsigned long long)pb->tree.size[level]);
            return false;
        }
        if (lv->fill) {
            memset(lv->buf + lv->fill, 0, DATA_BLOCK - lv->fill);
            if (!level_emit(pb, level)) goto failed;
        }
    }
    if (!wb_finish(pb->wb)) {
        snprintf(err, errn, "Writing the game data into HOME failed (%s).", wb_error(pb->wb));
        return false;
    }
    pb->finished = true;
    uint64_t total_bytes = pb->romfs_at + pb->tree.total;
    uint64_t elapsed_ms = pb->start_ms ? plat_ms() - pb->start_ms : 0;
    double mbps = elapsed_ms ? (double)total_bytes / 1048576.0 * 1000.0 / (double)elapsed_ms : 0.0;
    app_log("HOME: prebuild data finished: %llu bytes in %.1f s (%.1f MB/s), flushes=%llu, waited %.1f s for content storage",
            (unsigned long long)total_bytes, (double)elapsed_ms / 1000.0, mbps,
            (unsigned long long)pb->flush_count, (double)wb_wait_ms(pb->wb) / 1000.0);
    return true;
failed:
    snprintf(err, errn, "%s", pb->err[0] ? pb->err : "The HOME prebuild failed.");
    return false;
}

void home_prebuild_destroy(HomePrebuild *pb, bool delete_placeholder) {
    if (!pb) return;
    app_log("HOME: prebuild destroy: del_ph=%d created=%d finished=%d failed=%d err=%s",
            (int)delete_placeholder, (int)pb->created, (int)pb->finished, (int)pb->failed,
            pb->err[0] ? pb->err : "<none>");
    wb_free(pb->wb);
    if (delete_placeholder && pb->created && !home_open(pb->where)) {
        home_placeholder_delete(pb->placeholder);
        home_close();
    }
    if (delete_placeholder) {
        char path[SS_PATH_MAX + 80];
        recovery_path(pb->content_id, path, sizeof(path));
        vfs_delete(VFS_SD, path);
    }
    free(pb);
}

int home_prebuild_cleanup_orphans(void) {
    char dir[SS_PATH_MAX + 32];
    recovery_dir(dir);
    VfsEntry *ents = NULL;
    int count = 0, cleaned = 0, resolved = 0, failed = 0;
    if (vfs_list(VFS_SD, dir, &ents, &count)) return 0;
    for (int i = 0; i < count; i++) {
        if (ents[i].is_dir || strlen(ents[i].name) != 36 || strcmp(ents[i].name + 32, ".ini")) continue;
        char path[SS_PATH_MAX + 320];
        snprintf(path, sizeof(path), "%s/%s", dir, ents[i].name);
        char *t = read_text(VFS_SD, path, 4096);
        char hc[48] = "", hp[48] = "", where_text[32] = "";
        uint8_t content[16], placeholder[16];
        bool valid = t && ini_get(t, "content", hc, sizeof(hc)) && ini_get(t, "placeholder", hp, sizeof(hp)) &&
                     unhex16(hc, content) && unhex16(hp, placeholder);
        HomeWhere where = t && ini_get(t, "where", where_text, sizeof(where_text)) && !strcmp(where_text, "nand") ? HOME_NAND : HOME_SD;
        if (!valid) {
            vfs_delete(VFS_SD, path);
            free(t);
            continue;
        }
        if (home_open(where)) {
            failed++;
            app_log("HOME: prebuild recovery %s could not open content storage (%s)", hc, home_last_error());
        } else {
            int has = home_placeholder_has(placeholder);
            bool registered = home_content_has(content);
            if (registered || has == 0) {
                vfs_delete(VFS_SD, path);
                resolved++;
            } else if (has == 1 && !home_placeholder_delete(placeholder)) {
                vfs_delete(VFS_SD, path);
                cleaned++;
                app_log("HOME: prebuild recovery deleted orphan placeholder %.8s for content %.8s", hp, hc);
            } else {
                failed++;
                app_log("HOME: prebuild recovery could not delete placeholder %.8s (%s)", hp, home_last_error());
            }
            home_close();
        }
        free(t);
    }
    free(ents);
    if (count || cleaned || resolved || failed)
        app_log("HOME: prebuild recovery scan: %d note(s), %d cleaned, %d already resolved, %d failed",
                count, cleaned, resolved, failed);
    return cleaned;
}

bool home_prebuild_ready(const HomePrebuild *pb) { return pb && pb->finished && !pb->failed; }
const char *home_prebuild_error(const HomePrebuild *pb) { return pb ? pb->err : ""; }
uint64_t home_prebuild_romfs_size(const HomePrebuild *pb) { return pb ? pb->romfs_size : 0; }
uint64_t home_prebuild_allocated_size(const HomePrebuild *pb) { return pb ? pb->romfs_at + pb->tree.total : 0; }
uint64_t home_prebuild_code_image_size(const HomePrebuild *pb) { return pb ? pb->code_image_size : 0; }
uint64_t home_prebuild_code_sec(const HomePrebuild *pb) { return pb ? pb->code_sec : 0; }
const uint8_t *home_prebuild_content_id(const HomePrebuild *pb) { return pb ? pb->content_id : NULL; }
const uint8_t *home_prebuild_placeholder(const HomePrebuild *pb) { return pb ? pb->placeholder : NULL; }
const uint8_t *home_prebuild_master(const HomePrebuild *pb) { return pb ? pb->master : NULL; }
const NupkgTree *home_prebuild_tree(const HomePrebuild *pb) { return pb ? &pb->tree : NULL; }
uint64_t home_prebuild_romfs_at(const HomePrebuild *pb) { return pb ? pb->romfs_at : 0; }
