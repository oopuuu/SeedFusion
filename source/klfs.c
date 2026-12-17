// SPDX-License-Identifier: GPL-2.0-only
#include "klfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stand.h"
#include "vfs_raw.h"

static int g_level;

bool klfs_covers(uint64_t program) {
    uint64_t space = program >> 56;
    return (space == 0x01 || space == 0x04) && (program & 0x00ffffffffffffffull) >= 0x10000;
}

void klfs_set_level(int level) { g_level = level; }

int klfs_level(void) { return g_level; }

bool klfs_serves(uint64_t program) {
    return g_level >= 1 && klfs_covers(program) && (program >> 56 == 0x04 || g_level >= 2);
}

void klfs_dir(uint64_t program, char *out, size_t n) {
    snprintf(out, n, KLFS_CONTENTS "/%016llx", (unsigned long long)(program & ~0xfffull));
}

bool klfs_split(const char *path) {
    char part[320];
    bool dir = false;
    snprintf(part, sizeof(part), "%s.00", path);
    if (pvfs_stat(VFS_SD, part, &dir, NULL) == 0) return true;
    return pvfs_stat(VFS_SD, path, &dir, NULL) == 0 && dir;
}

bool klfs_set_replace(const char *dir, bool on) {
    char p[160];
    bool d = false;
    snprintf(p, sizeof(p), "%s/romfs.replace", dir);
    bool have = pvfs_stat(VFS_SD, p, &d, NULL) == 0;
    if (have == on) return true;
    return on ? pvfs_create(VFS_SD, p, 0) == 0 : pvfs_delete(VFS_SD, p) == 0;
}

bool klfs_set_npdm(const char *dir, const uint8_t *npdm, size_t n) {
    char folder[160], p[176], mark[176];
    bool d = false;
    snprintf(folder, sizeof(folder), "%s/exefs", dir);
    snprintf(p, sizeof(p), "%s/main.npdm", folder);
    snprintf(mark, sizeof(mark), "%s/" KLFS_NPDM_MARK, dir);
    bool ours = pvfs_stat(VFS_SD, mark, &d, NULL) == 0;
    if (!n) {
        if (!ours) return true;
        if (pvfs_stat(VFS_SD, p, &d, NULL) == 0) pvfs_delete(VFS_SD, p);
        VfsEntry *e = NULL;
        int count = 0;
        if (pvfs_list(VFS_SD, folder, &e, &count) == 0 && !count) pvfs_rmtree(VFS_SD, folder);
        free(e);
        return pvfs_delete(VFS_SD, mark) == 0;
    }
    void *have = NULL;
    size_t hn = 0;
    bool same = ours && read_blob(VFS_SD, p, 0x10000, &have, &hn) && hn == n && !memcmp(have, npdm, n);
    free(have);
    if (same) return true;
    if (!ours && pvfs_stat(VFS_SD, p, &d, NULL) == 0) return false;
    if (!mkdirs(VFS_SD, folder)) return false;
    if (pvfs_stat(VFS_SD, p, &d, NULL) == 0) pvfs_delete(VFS_SD, p);
    PVfsFile *f = pvfs_create(VFS_SD, p, (int64_t)n) == 0 ? pvfs_open(VFS_SD, p, true) : NULL;
    bool ok = f && pvfs_write(f, 0, npdm, n) == 0 && pvfs_flush(f) == 0;
    if (f) pvfs_close(f);
    if (!ok) return false;
    return ours || pvfs_create(VFS_SD, mark, 0) == 0;
}

void klfs_signature_data_path(uint64_t program, char *out, size_t n) {
    snprintf(out, n, KLFS_CONTENTS "/%016llx/signature_data.%016llx.bin", (unsigned long long)(program & ~0xfffull),
             (unsigned long long)program);
}

void klfs_code_verification_path(uint64_t program, char *out, size_t n) {
    snprintf(out, n, KLFS_CONTENTS "/%016llx/code_verification.bin", (unsigned long long)(program & ~0xfffull));
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

int klfs_romfs_files(const char *romfs_path) {
    VfsFile *f = vfs_open(VFS_SD, romfs_path, false);
    uint8_t h[0x50], *fm = NULL;
    size_t got = 0;
    int count = -1;
    if (!f) return -1;
    if (vfs_read(f, 0, h, sizeof(h), &got) == 0 && got == sizeof(h) && rd64(h) == 0x50) {
        uint64_t at = rd64(h + 0x38), size = rd64(h + 0x40);
        if (size <= 64u * 1024 * 1024 && (fm = malloc((size_t)(size ? size : 1))) &&
            (!size || (vfs_read(f, (int64_t)at, fm, (size_t)size, &got) == 0 && got == size))) {
            count = 0;
            for (uint64_t p = 0; p + 0x20 <= size; count++) {
                uint64_t step = (0x20 + (uint64_t)rd32(fm + p + 0x1c) + 3) & ~3ull;
                if (step > size - p) break;
                p += step;
            }
        }
    }
    free(fm);
    vfs_close(f);
    return count;
}

static bool parse_id(const char *s, size_t len, uint64_t *id) {
    if (len != 16) return false;
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        char c = s[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        v = v << 4 | (uint64_t)d;
    }
    *id = v;
    return true;
}

int klfs_hosts_read(uint64_t **ids) {
    char *ini = read_text(VFS_SD, KLFS_HOSTS_INI, 1 << 20);
    int n = 0, cap = 0;
    *ids = NULL;
    for (const char *p = ini; p && *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;
        uint64_t id;
        if (len > 5 && !strncmp(p, "host=", 5) && parse_id(p + 5, len - 5, &id) && klfs_covers(id)) {
            bool have = false;
            for (int i = 0; i < n; i++) have |= (*ids)[i] == id;
            if (!have && grow(ids, &cap, n + 1, sizeof(**ids))) (*ids)[n++] = id;
        }
        p = eol ? eol + 1 : NULL;
    }
    free(ini);
    return n;
}

static bool hosts_write(const uint64_t *ids, int n) {
    if (!n) return vfs_delete(VFS_SD, KLFS_HOSTS_INI) == 0;
    char *text = malloc((size_t)n * 24 + 1);
    if (!text) return false;
    size_t k = 0;
    for (int i = 0; i < n; i++) k += (size_t)snprintf(text + k, 25, "host=%016llx\n", (unsigned long long)ids[i]);
    bool ok = write_text(VFS_SD, KLFS_HOSTS_INI, text);
    free(text);
    return ok;
}

bool klfs_hosts_add(uint64_t id) {
    uint64_t *ids = NULL;
    int n = klfs_hosts_read(&ids), cap = n;
    bool have = false, ok = false;
    for (int i = 0; i < n; i++) have |= ids[i] == id;
    if (have) ok = true;
    else if (klfs_covers(id) && grow(&ids, &cap, n + 1, sizeof(*ids))) {
        ids[n++] = id;
        ok = hosts_write(ids, n);
    }
    free(ids);
    return ok;
}

bool klfs_hosts_remove(uint64_t id) {
    uint64_t *ids = NULL;
    int n = klfs_hosts_read(&ids), kept = 0;
    for (int i = 0; i < n; i++)
        if (ids[i] != id) ids[kept++] = ids[i];
    bool ok = kept == n || hosts_write(ids, kept);
    free(ids);
    return ok;
}

bool klfs_park_own(const char *dir, bool park, char *err, size_t errn) {
    static const char *const NAMES[] = {"romfs", "exefs"};
    for (int i = 0; i < 2; i++) {
        char own[160], aside[176];
        bool d = false;
        snprintf(own, sizeof(own), "%s/%s", dir, NAMES[i]);
        snprintf(aside, sizeof(aside), "%s" KLFS_OWN_SUFFIX, own);
        const char *from = park ? own : aside, *to = park ? aside : own;
        if (park && i == 1) {
            char mark[176];
            snprintf(mark, sizeof(mark), "%s/" KLFS_NPDM_MARK, dir);
            if (vfs_stat(VFS_SD, mark, &d, NULL) == 0 || stand_marked(dir)) continue;
        }
        if (vfs_stat(VFS_SD, from, &d, NULL) != 0 || !d) continue;
        if (vfs_stat(VFS_SD, to, &d, NULL) == 0) {
            snprintf(err, errn, "%s and %s are both on the SD card. Remove one of them.", own, aside);
            return false;
        }
        if (vfs_rename(VFS_SD, from, to) != 0) {
            snprintf(err, errn, "%s could not be renamed (%s).", from, vfs_last_error());
            return false;
        }
        app_log("kaiHEN folder: %s -> %s", from, to);
    }
    return true;
}
