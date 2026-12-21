// SPDX-License-Identifier: GPL-2.0-only
#include "platform.h"
#include "pkg.h"
#include "usbmsc.h"
#include "vfs_raw.h"
#include "sigcmd.h"
#include "titleinfo.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <switch.h>
#include <kaihen.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <unistd.h>


static Framebuffer g_fb;
static Canvas g_canvas;
static PadState g_pad;
static FsFileSystem g_sd, g_save;
static bool g_save_open, g_acc_ok;
static bool g_awake_hold;
static uint64_t g_awake_beat_at;
static char g_err[160];
static uint64_t g_down, g_held, g_repeat_at;
/* Touch gesture state, sampled once per frame like Sphaira's TouchInfo. A
 * gesture is either a tap (lifts without passing the slop -> click) or a drag
 * (scroll). Once it is a drag it can never become a click. */
#define TOUCH_SLOP 18
static bool g_touch_on, g_touch_tap, g_touch_scroll;
static bool g_touch_ev_down, g_touch_ev_up, g_touch_ev_click, g_touch_ev_scroll;
static int g_touch_x, g_touch_y, g_touch_x0, g_touch_y0;

struct PVfsFile { FsFile f; };

static void set_err(const char *what, Result rc) { snprintf(g_err, sizeof(g_err), "%s failed (0x%x)", what, rc); }
const char *pvfs_last_error(void) { return g_err; }

bool plat_init(void) {
    if (R_FAILED(framebufferCreate(&g_fb, nwindowGetDefault(), SCREEN_W, SCREEN_H, PIXEL_FORMAT_RGBA_8888, 2)))
        return false;
    framebufferMakeLinear(&g_fb);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    hidInitializeTouchScreen();
    Result rc = fsOpenSdCardFileSystem(&g_sd);
    if (R_FAILED(rc)) { set_err("open SD card", rc); return false; }
    g_acc_ok = R_SUCCEEDED(accountInitialize(AccountServiceType_Application));
    timeInitialize();
    /* Keep the screen awake for the whole session: MTP transfers, package
     * conversion and USB copies can go on for a long time with no HID input,
     * and the system would otherwise dim/sleep and interrupt them. */
    g_awake_hold = true;
    plat_keep_awake(true);
    return true;
}

static void net_down(void);

void plat_exit(void) {
    g_awake_hold = false;
    plat_keep_awake(false);
    net_down();
    save_unmount();
    fsFsClose(&g_sd);
    if (g_acc_ok) accountExit();
    timeExit();
    framebufferClose(&g_fb);
}

static uint64_t map_buttons(uint64_t b) {
    uint64_t o = 0;
    if (b & HidNpadButton_A) o |= BTN_A;
    if (b & HidNpadButton_B) o |= BTN_B;
    if (b & HidNpadButton_X) o |= BTN_X;
    if (b & HidNpadButton_Y) o |= BTN_Y;
    if (b & HidNpadButton_L) o |= BTN_L;
    if (b & HidNpadButton_R) o |= BTN_R;
    if (b & HidNpadButton_ZL) o |= BTN_ZL;
    if (b & HidNpadButton_ZR) o |= BTN_ZR;
    if (b & HidNpadButton_Plus) o |= BTN_PLUS;
    if (b & HidNpadButton_Minus) o |= BTN_MINUS;
    if (b & HidNpadButton_AnyUp) o |= BTN_UP;
    if (b & HidNpadButton_AnyDown) o |= BTN_DOWN;
    if (b & HidNpadButton_AnyLeft) o |= BTN_LEFT;
    if (b & HidNpadButton_AnyRight) o |= BTN_RIGHT;
    if (b & HidNpadButton_StickR) o |= BTN_RS;
    return o;
}

static bool g_exit;

bool plat_loop(void) {
    if (g_exit || !appletMainLoop()) return false;
    padUpdate(&g_pad);
    g_down = map_buttons(padGetButtonsDown(&g_pad));
    g_held = map_buttons(padGetButtons(&g_pad));
    uint64_t now = plat_ms();
    if (g_awake_hold && now - g_awake_beat_at >= 1000) {
        g_awake_beat_at = now;
        plat_awake_beat();
    }
    {
        HidTouchScreenState touch = {0};
        const bool on = hidGetTouchScreenStates(&touch, 1) && touch.count > 0;
        g_touch_ev_down = g_touch_ev_up = g_touch_ev_click = g_touch_ev_scroll = false;
        if (on) {
            const int tx = (int)touch.touches[0].x, ty = (int)touch.touches[0].y;
            if (!g_touch_on) {
                g_touch_on = true;
                g_touch_tap = true;
                g_touch_scroll = false;
                g_touch_x0 = tx;
                g_touch_y0 = ty;
                g_touch_ev_down = true;
            } else if (g_touch_tap && (abs(tx - g_touch_x0) > TOUCH_SLOP || abs(ty - g_touch_y0) > TOUCH_SLOP)) {
                g_touch_tap = false;
                g_touch_scroll = true;
            }
            g_touch_x = tx;
            g_touch_y = ty;
        } else if (g_touch_on) {
            g_touch_on = false;
            g_touch_ev_up = true;
            if (g_touch_tap) { g_touch_ev_click = true; g_touch_tap = false; }
            else { g_touch_ev_scroll = true; g_touch_scroll = false; }
        }
    }
    const uint64_t dirs = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT;
    if (g_down & dirs) g_repeat_at = now + 380;
    else if ((g_held & dirs) && now >= g_repeat_at) { g_down |= g_held & dirs; g_repeat_at = now + 70; }
    return true;
}

uint64_t plat_buttons_down(void) { return g_down; }
uint64_t plat_buttons_held(void) { return g_held; }
bool plat_touch_get(PlatTouch *out) {
    if (!out) return false;
    out->touching = g_touch_on;
    out->down = g_touch_ev_down;
    out->up = g_touch_ev_up;
    out->click = g_touch_ev_click;
    out->scroll = g_touch_ev_scroll || g_touch_scroll;
    out->x = g_touch_x;
    out->y = g_touch_y;
    out->x0 = g_touch_x0;
    out->y0 = g_touch_y0;
    return true;
}
uint64_t plat_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }
void plat_sleep_ms(int ms) { svcSleepThread((s64)ms * 1000000LL); }

struct PlatThread {
    Thread t;
    void (*fn)(void *);
    void *arg;
};
struct PlatSem { Semaphore s; };

static void thread_entry(void *p) {
    PlatThread *t = p;
    t->fn(t->arg);
}

PlatThread *plat_thread_start(void (*fn)(void *), void *arg) {
    PlatThread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    s32 prio = 0x2c;
    if (R_FAILED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE))) prio = 0x2c;
    u64 mask = 0;
    int here = svcGetCurrentProcessorNumber(), core = -2;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)))
        for (int c = 0; c < 4 && core == -2; c++)
            if (c != here && (mask >> c & 1)) core = c;
    if (R_FAILED(threadCreate(&t->t, thread_entry, t, NULL, 0x20000, prio, core)) &&
        (core == -2 || R_FAILED(threadCreate(&t->t, thread_entry, t, NULL, 0x20000, prio, -2)))) {
        free(t);
        return NULL;
    }
    if (R_FAILED(threadStart(&t->t))) {
        threadClose(&t->t);
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(PlatThread *t) {
    if (!t) return;
    threadWaitForExit(&t->t);
    threadClose(&t->t);
    free(t);
}

PlatSem *plat_sem_new(int count) {
    PlatSem *s = malloc(sizeof(*s));
    if (s) semaphoreInit(&s->s, (u64)count);
    return s;
}
void plat_sem_wait(PlatSem *s) { semaphoreWait(&s->s); }
void plat_sem_post(PlatSem *s) { semaphoreSignal(&s->s); }
void plat_sem_free(PlatSem *s) { free(s); }
/* The screen must not dim or sleep while a package is being received: a copy
 * produces no HID traffic, so the console's idle detection sees an idle user.
 * AutoSleepDisabled alone is not enough in applet mode, so the dimming timers are
 * switched off as well and the idle detector is told a user is active. */
void plat_keep_awake(bool on) {
    if (g_awake_hold) on = true;
    appletSetAutoSleepDisabled(on);
    appletSetAutoSleepTimeAndDimmingTimeEnabled(!on);
    if (on) appletReportUserIsActive();
}

void plat_awake_beat(void) {
    appletSetAutoSleepDisabled(true);
    appletSetAutoSleepTimeAndDimmingTimeEnabled(false);
    appletReportUserIsActive();
}

bool plat_poll_stop(void) {
    if (g_exit || !appletMainLoop()) {
        g_exit = true;
        return true;
    }
    padUpdate(&g_pad);
    return (padGetButtonsDown(&g_pad) & HidNpadButton_B) != 0;
}

bool plat_now(char *out, size_t n, bool compact) {
    time_t t = time(NULL);
    if (t < 1600000000) { snprintf(out, n, compact ? "boot%llu" : "time unknown", (unsigned long long)plat_ms()); return false; }
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, compact ? "%Y%m%dT%H%M%S" : "%Y-%m-%d %H:%M", &tm);
    return true;
}

Canvas *plat_frame_begin(void) {
    u32 stride = 0;
    g_canvas.px = framebufferBegin(&g_fb, &stride);
    g_canvas.w = SCREEN_W;
    g_canvas.h = SCREEN_H;
    g_canvas.stride = (int)(stride / 4);
    return &g_canvas;
}
void plat_frame_end(void) { framebufferEnd(&g_fb); }

static FsFileSystem *fsys(VfsRoot r) { return r == VFS_SAVE ? (g_save_open ? &g_save : NULL) : &g_sd; }

int pvfs_stat(VfsRoot r, const char *path, bool *is_dir, int64_t *size) {
    FsFileSystem *fs = fsys(r);
    if (!fs) return -1;
    FsDirEntryType type;
    if (R_FAILED(fsFsGetEntryType(fs, path, &type))) return -1;
    if (is_dir) *is_dir = type == FsDirEntryType_Dir;
    if (size) {
        *size = 0;
        if (type == FsDirEntryType_File) {
            FsFile f;
            if (R_SUCCEEDED(fsFsOpenFile(fs, path, FsOpenMode_Read, &f))) {
                s64 s = 0;
                fsFileGetSize(&f, &s);
                *size = s;
                fsFileClose(&f);
            }
        }
    }
    return 0;
}

int pvfs_list(VfsRoot r, const char *dir, VfsEntry **out, int *count) {
    *out = NULL;
    *count = 0;
    FsFileSystem *fs = fsys(r);
    if (!fs) return -1;
    FsDir d;
    Result rc = fsFsOpenDirectory(fs, dir, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &d);
    if (R_FAILED(rc)) { set_err("open directory", rc); return -1; }
    s64 n = 0;
    fsDirGetEntryCount(&d, &n);
    if (n <= 0) { fsDirClose(&d); return 0; }
    FsDirectoryEntry *raw = calloc((size_t)n, sizeof(*raw));
    VfsEntry *e = calloc((size_t)n, sizeof(*e));
    s64 got = 0;
    rc = raw && e ? fsDirRead(&d, &got, (size_t)n, raw) : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    fsDirClose(&d);
    if (R_FAILED(rc)) { free(raw); free(e); set_err("read directory", rc); return -1; }
    for (s64 i = 0; i < got; i++) {
        snprintf(e[i].name, sizeof(e[i].name), "%s", raw[i].name);
        e[i].is_dir = raw[i].type == FsDirEntryType_Dir;
        e[i].size = raw[i].file_size;
    }
    free(raw);
    *out = e;
    *count = (int)got;
    return 0;
}

/* Files this big are not made at their final size; pvfs_write grows them. */
#define LAZY_FROM (256ll << 20)

int pvfs_create(VfsRoot r, const char *path, int64_t size) {
    FsFileSystem *fs = fsys(r);
    if (!fs) { set_err("create file", MAKERESULT(Module_Libnx, LibnxError_NotInitialized)); return -1; }
    /* Past 4 GB the console refuses the file unless it is made as a big file. */
    const u32 flags = size >= 0x100000000ll ? FsCreateOption_BigFile : 0;
    /* A file made at its full size has every cluster reserved right away. For a
     * game image that is about to be written while the package it comes from is
     * still on the card, that reservation is what runs the card out of room.
     * So anything this big starts empty and is grown by pvfs_write as the bytes
     * actually arrive. */
    const s64 start = size >= LAZY_FROM ? (64ll << 20) : size;
    Result rc = fsFsCreateFile(fs, path, start, flags);
    if (R_FAILED(rc)) { set_err("create file", rc); return -1; }
    return 0;
}

PVfsFile *pvfs_open(VfsRoot r, const char *path, bool write) {
    FsFileSystem *fs = fsys(r);
    if (!fs) return NULL;
    PVfsFile *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    Result rc = fsFsOpenFile(fs, path, write ? (FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append) : FsOpenMode_Read, &f->f);
    if (R_FAILED(rc)) { set_err("open file", rc); free(f); return NULL; }
    return f;
}

int pvfs_read(PVfsFile *f, int64_t off, void *buf, size_t n, size_t *got) {
    u64 g = 0;
    Result rc = fsFileRead(&f->f, off, buf, n, FsReadOption_None, &g);
    if (got) *got = g;
    if (R_FAILED(rc)) { set_err("read", rc); return -1; }
    return 0;
}

int pvfs_write(PVfsFile *f, int64_t off, const void *buf, size_t n) {
    /* Files made by pvfs_create() start empty, so the file has to be extended to
     * cover every byte that is written. Telling the console the new size first
     * keeps the write inside the file instead of past its end. */
    s64 have = 0;
    Result rc = fsFileGetSize(&f->f, &have);
    if (R_FAILED(rc)) { set_err("size", rc); return -1; }
    if (off + (int64_t)n > have) {
        Result rg = fsFileSetSize(&f->f, off + (int64_t)n);
        if (R_FAILED(rg)) { set_err("grow file", rg); return -1; }
    }
    rc = fsFileWrite(&f->f, off, buf, n, FsWriteOption_None);
    if (R_FAILED(rc)) { set_err("write", rc); return -1; }
    return 0;
}

int pvfs_flush(PVfsFile *f) { return R_SUCCEEDED(fsFileFlush(&f->f)) ? 0 : -1; }
int64_t pvfs_size(PVfsFile *f) { s64 s = -1; fsFileGetSize(&f->f, &s); return s; }
void pvfs_close(PVfsFile *f) { if (f) { fsFileClose(&f->f); free(f); } }

int vfs_mkdir(VfsRoot r, const char *path) {
    if (r == VFS_USB) return usbmsc_mkdir(path);
    bool dir = false;
    if (pvfs_stat(r, path, &dir, NULL) == 0) return dir ? 0 : -1;
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsCreateDirectory(fs, path) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("create directory", rc); return -1; }
    return 0;
}

int pvfs_delete(VfsRoot r, const char *path) {
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsDeleteFile(fs, path) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("delete file", rc); return -1; }
    return 0;
}

int pvfs_rmtree(VfsRoot r, const char *path) {
    FsFileSystem *fs = fsys(r);
    Result rc = fs ? fsFsDeleteDirectoryRecursively(fs, path) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_FAILED(rc)) { set_err("delete directory", rc); return -1; }
    return 0;
}

int pvfs_rename(VfsRoot r, const char *from, const char *to) {
    FsFileSystem *fs = fsys(r);
    bool dir = false;
    if (!fs || pvfs_stat(r, from, &dir, NULL) != 0) { snprintf(g_err, sizeof(g_err), "rename: %s missing", from); return -1; }
    Result rc = dir ? fsFsRenameDirectory(fs, from, to) : fsFsRenameFile(fs, from, to);
    if (R_FAILED(rc)) { set_err("rename", rc); return -1; }
    return 0;
}

/* An incoming package that is being converted lives on the card as chunks that
 * are deleted as soon as they have been read, so that room is about to come
 * back. Reported on top of the real free space, otherwise the converter's
 * before-start check refuses a game that would in fact fit. */
static int64_t g_free_bonus = 0;

void plat_set_free_bonus(int64_t bytes) { g_free_bonus = bytes > 0 ? bytes : 0; }

int64_t vfs_free_space(VfsRoot r) {
    if (r == VFS_USB) return usbmsc_free();
    FsFileSystem *fs = fsys(r);
    s64 s = -1;
    if (fs) fsFsGetFreeSpace(fs, "/", &s);
    if (r == VFS_SD && s >= 0) return s + g_free_bonus;
    return s;
}

int64_t plat_real_free_space(void) {
    FsFileSystem *fs = fsys(VFS_SD);
    s64 s = -1;
    if (fs) fsFsGetFreeSpace(fs, "/", &s);
    return s;
}

static uint64_t g_title = SEEDSOW_TITLE;

void save_set_title(uint64_t title) {
    if (title != g_title) save_unmount();
    g_title = title ? title : SEEDSOW_TITLE;
}

uint64_t save_title(void) { return g_title; }

int save_list_users(Uid *out, int max) { return save_list_users_of(g_title, out, max); }

int save_list_users_of(uint64_t title, Uid *out, int max) {
    FsSaveDataInfoReader reader;
    if (R_FAILED(fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User))) return -1;
    int n = 0;
    FsSaveDataInfo infos[16];
    s64 total = 0;
    while (R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, infos, 16, &total)) && total > 0) {
        for (s64 i = 0; i < total && n < max; i++) {
            if (infos[i].application_id != title || infos[i].save_data_type != FsSaveDataType_Account) continue;
            memcpy(out[n++].b, &infos[i].uid, 16);
        }
    }
    fsSaveDataInfoReaderClose(&reader);
    return n;
}

static Uid g_allowed;
static bool g_allowed_set;

void save_allow_only(const Uid *uid) {
    g_allowed_set = uid != NULL;
    if (uid) g_allowed = *uid;
}

static bool never_open(const Uid *uid) {
    return !g_allowed_set || memcmp(g_allowed.b, uid->b, 16) != 0;
}

int save_find_files(uint64_t title, const Uid *uid, const char *const *names, int n, char *found, size_t fn) {
    FsSaveDataAttribute attr = {0};
    attr.application_id = title;
    memcpy(&attr.uid, uid->b, 16);
    attr.save_data_type = FsSaveDataType_Account;
    FsFileSystem fs;
    Result rc = fsOpenReadOnlySaveDataFileSystem(&fs, FsSaveDataSpaceId_User, &attr);
    if (R_FAILED(rc)) { set_err("open save (read-only check)", rc); return -1; }
    int hit = 0;
    for (int i = 0; i < n && !hit; i++) {
        char path[96];
        FsDirEntryType type;
        snprintf(path, sizeof(path), "/%s", names[i]);
        if (R_SUCCEEDED(fsFsGetEntryType(&fs, path, &type)) && type == FsDirEntryType_File) {
            hit = 1;
            if (found) snprintf(found, fn, "%s", names[i]);
        }
    }
    fsFsClose(&fs);
    return hit;
}

typedef struct {
    FsFileSystem *fs;
    size_t max;
    SaveFileCheck check;
    void *ctx;
    char *found;
    size_t fn;
    int files;
} SaveWalk;

static int walk_save(SaveWalk *w, const char *dir, int depth) {
    FsDir d;
    if (R_FAILED(fsFsOpenDirectory(w->fs, dir, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &d))) return 0;
    FsDirectoryEntry e[8];
    s64 n = 0;
    int hit = 0;
    while (!hit && w->files < 256 && R_SUCCEEDED(fsDirRead(&d, &n, 8, e)) && n > 0) {
        for (s64 i = 0; i < n && !hit && w->files < 256; i++) {
            char path[FS_MAX_PATH];
            snprintf(path, sizeof(path), "%s%s%s", dir, dir[0] && dir[strlen(dir) - 1] == '/' ? "" : "/", e[i].name);
            if (e[i].type == FsDirEntryType_Dir) {
                if (depth > 0) hit = walk_save(w, path, depth - 1);
                continue;
            }
            w->files++;
            if (e[i].file_size <= 0 || (size_t)e[i].file_size > w->max) continue;
            FsFile f;
            if (R_FAILED(fsFsOpenFile(w->fs, path, FsOpenMode_Read, &f))) continue;
            uint8_t *buf = malloc((size_t)e[i].file_size);
            u64 got = 0;
            if (buf && R_SUCCEEDED(fsFileRead(&f, 0, buf, (u64)e[i].file_size, FsReadOption_None, &got)) &&
                got == (u64)e[i].file_size && w->check(path, buf, (size_t)got, w->ctx)) {
                hit = 1;
                if (w->found) snprintf(w->found, w->fn, "%s", path);
            }
            free(buf);
            fsFileClose(&f);
        }
    }
    fsDirClose(&d);
    return hit;
}

int save_check_files(uint64_t title, const Uid *uid, const char *dir, int depth, size_t max_bytes, SaveFileCheck check,
                     void *ctx, char *found, size_t fn) {
    FsSaveDataAttribute attr = {0};
    attr.application_id = title;
    memcpy(&attr.uid, uid->b, 16);
    attr.save_data_type = FsSaveDataType_Account;
    FsFileSystem fs;
    Result rc = fsOpenReadOnlySaveDataFileSystem(&fs, FsSaveDataSpaceId_User, &attr);
    if (R_FAILED(rc)) { set_err("open save (read-only check)", rc); return -1; }
    SaveWalk w = {&fs, max_bytes, check, ctx, found, fn, 0};
    int hit = walk_save(&w, dir, depth);
    fsFsClose(&fs);
    return hit;
}

int save_mount(const Uid *uid, bool write) {
    save_unmount();
    if (never_open(uid)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    FsSaveDataAttribute attr = {0};
    attr.application_id = g_title;
    memcpy(&attr.uid, uid->b, 16);
    attr.save_data_type = FsSaveDataType_Account;
    Result rc = write ? fsOpenSaveDataFileSystem(&g_save, FsSaveDataSpaceId_User, &attr)
                      : fsOpenReadOnlySaveDataFileSystem(&g_save, FsSaveDataSpaceId_User, &attr);
    if (R_FAILED(rc)) { set_err(write ? "open save (write)" : "open save", rc); return -1; }
    g_save_open = true;
    return 0;
}

int save_commit(void) {
    if (!g_save_open) return -1;
    Result rc = fsFsCommit(&g_save);
    if (R_FAILED(rc)) { set_err("commit save", rc); return -1; }
    return 0;
}

void save_unmount(void) {
    if (g_save_open) fsFsClose(&g_save);
    g_save_open = false;
}

static u64 save_id_of(const Uid *uid) {
    FsSaveDataInfoReader reader;
    if (R_FAILED(fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User))) return 0;
    u64 id = 0;
    FsSaveDataInfo infos[16];
    s64 total = 0;
    while (!id && R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, infos, 16, &total)) && total > 0) {
        for (s64 i = 0; i < total; i++)
            if (infos[i].application_id == g_title && infos[i].save_data_type == FsSaveDataType_Account &&
                !memcmp(&infos[i].uid, uid->b, 16)) {
                id = infos[i].save_data_id;
                break;
            }
    }
    fsSaveDataInfoReaderClose(&reader);
    return id;
}

int save_get_size(const Uid *uid, int64_t *data, int64_t *journal) {
    if (never_open(uid)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    u64 id = save_id_of(uid);
    if (!id) { snprintf(g_err, sizeof(g_err), "the play user has no save for this host"); return -1; }
    FsSaveDataExtraData extra;
    memset(&extra, 0, sizeof(extra));
    Result rc = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&extra, sizeof(extra), FsSaveDataSpaceId_User, id);
    if (R_FAILED(rc)) { set_err("read the save's size", rc); return -1; }
    *data = extra.data_size;
    *journal = extra.journal_size;
    return 0;
}

int save_create_device(uint64_t title, int64_t size, int64_t journal) {
    FsSaveDataAttribute attr = {0};
    attr.application_id = title;
    attr.save_data_type = FsSaveDataType_Device;
    FsSaveDataCreationInfo create = {0};
    create.save_data_size = size > 0 ? size : 4 * 1024 * 1024;
    create.journal_size = journal > 0 ? journal : 4 * 1024 * 1024;
    create.available_size = 0x4000;
    create.owner_id = title;
    create.save_data_space_id = FsSaveDataSpaceId_User;
    FsSaveDataMetaInfo meta = {0};
    Result rc = fsCreateSaveDataFileSystem(&attr, &create, &meta);
    if (rc == MAKERESULT(2, 2)) return 0;
    if (R_FAILED(rc)) {
        set_err("create the device save", rc);
        return -1;
    }
    return 1;
}

int save_extend(const Uid *uid, int64_t data, int64_t journal) {
    if (never_open(uid)) { snprintf(g_err, sizeof(g_err), "refused: not the play user's save"); return -1; }
    if (g_save_open) { snprintf(g_err, sizeof(g_err), "the save is open"); return -1; }
    int64_t now_d = 0, now_j = 0;
    if (save_get_size(uid, &now_d, &now_j) != 0) return -1;
    if (data < now_d || journal < now_j || (data | journal) & 0xFFFFF) {
        snprintf(g_err, sizeof(g_err), "refused: %lld + %lld is not a growth of %lld + %lld", (long long)data,
                 (long long)journal, (long long)now_d, (long long)now_j);
        return -1;
    }
    u64 id = save_id_of(uid);
    Result rc = fsExtendSaveDataFileSystem(FsSaveDataSpaceId_User, id, data, journal);
    if (R_FAILED(rc)) { set_err("ExtendSaveData", rc); return -1; }
    return 0;
}

int user_list_all(Uid *out, int max) {
    if (!g_acc_ok || max <= 0) return -1;
    AccountUid *au = calloc((size_t)max, sizeof(*au));
    s32 total = 0;
    if (!au || R_FAILED(accountListAllUsers(au, max, &total))) { free(au); return -1; }
    for (s32 i = 0; i < total && i < max; i++) memcpy(out[i].b, &au[i], 16);
    free(au);
    return total < max ? total : max;
}

bool user_name(const Uid *uid, char *out, size_t n) {
    if (!g_acc_ok) return false;
    AccountUid au;
    memcpy(&au, uid->b, 16);
    AccountProfile prof;
    if (R_FAILED(accountGetProfile(&prof, au))) return false;
    AccountProfileBase base;
    bool ok = R_SUCCEEDED(accountProfileGet(&prof, NULL, &base));
    accountProfileClose(&prof);
    if (ok) snprintf(out, n, "%s", base.nickname);
    return ok && out[0];
}

static void apps_titles(AppEntry *out, int n) {
    static bool broken;
    int idx[256], k = 0;
    u64 ids[256];
    for (int i = 0; i < n && k < 256; i++)
        if (!out[i].name[0]) {
            idx[k] = i;
            ids[k++] = out[i].id;
        }
    if (!k || broken || hosversionBefore(20, 0, 0)) return;
    size_t entries = (size_t)k * sizeof(NacpLanguageEntry);
    size_t size = (entries + (size_t)k * sizeof(u64) + sizeof(NsApplicationControlData) + 0xfff) & ~(size_t)0xfff;
    void *buf = aligned_alloc(0x1000, size);
    if (!buf) return;
    memset(buf, 0, size);
    AsyncValue v;
    memset(&v, 0, sizeof(v));
    Result rc = nsListApplicationTitle2(&v, NsApplicationControlSource_Storage, ids, k, buf, size);
    if (R_FAILED(rc)) {
        app_log("apps: no title list (0x%x)", (unsigned)rc);
        broken = true;
        free(buf);
        return;
    }
    rc = asyncValueWait(&v, 10000000000ull);
    if (R_FAILED(rc)) {
        app_log("apps: the title list did not come (0x%x)", (unsigned)rc);
        broken = true;
        asyncValueClose(&v);
        return;
    }
    u64 got = 0;
    s32 at = -1;
    if (R_SUCCEEDED(asyncValueGetSize(&v, &got)) && got >= entries && R_SUCCEEDED(asyncValueGet(&v, &at, sizeof(at))) &&
        at >= 0 && (size_t)at <= size && entries <= size - (size_t)at) {
        const NacpLanguageEntry *e = (const NacpLanguageEntry *)((const u8 *)buf + at);
        int named = 0;
        for (int i = 0; i < k; i++) {
            AppEntry *a = &out[idx[i]];
            snprintf(a->name, sizeof(a->name), "%.*s", (int)sizeof(e[i].name), e[i].name);
            for (char *c = a->name; *c; c++)
                if ((unsigned char)*c < 0x20) *c = ' ';
            named += a->name[0] != 0;
        }
        app_log("apps: %d of %d names from the title list", named, k);
    }
    if (serviceIsActive(&v.s)) asyncValueClose(&v);
    free(buf);
}

#define APPS_CONTROL_SIZE (sizeof(NacpStruct) + 0x100000)

static Result apps_control(u64 id, void *buf, u64 *size) {
    static const NsApplicationControlSource sources[] = {NsApplicationControlSource_Storage,
                                                         NsApplicationControlSource_CacheOnly,
                                                         NsApplicationControlSource_StorageOnly};
    Result first = 0;
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        u32 unk = 0;
        *size = 0;
        Result rc = nsGetApplicationControlData2(sources[i], id, buf, APPS_CONTROL_SIZE, 0, 0, size, &unk);
        if (R_SUCCEEDED(rc) && *size >= sizeof(NacpStruct)) return 0;
        if (!first) first = R_FAILED(rc) ? rc : 1;
        rc = nsGetApplicationControlData(sources[i], id, buf, APPS_CONTROL_SIZE, size);
        if (R_SUCCEEDED(rc) && *size >= sizeof(NacpStruct)) return 0;
    }
    return first;
}

#define ERPT_LIST_BYTES 0x15e8u
#define ERPT_INFO_BYTES 0x70u
#define ERPT_BODY_BYTES 0x100000u
#define ERPT_ROWS 50u

typedef struct { uint8_t b[0x14]; } ErptReportId;

static uint32_t erpt_rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static bool erpt_field(const uint8_t *b, size_t n, const char *key, char *out, size_t cap) {
    size_t k = strlen(key);
    for (size_t i = 0; i + 1 + k + 2 < n; i++) {
        if (b[i] != (0xa0 | k) || memcmp(b + i + 1, key, k)) continue;
        size_t at = i + 1 + k, len;
        if ((b[at] & 0xe0) == 0xa0) len = b[at++] & 0x1f;
        else if (b[at] == 0xd9 && at + 1 < n) { len = b[at + 1]; at += 2; }
        else continue;
        if (at + len > n) return false;
        if (len >= cap) len = cap - 1;
        memcpy(out, b + at, len);
        out[len] = 0;
        return true;
    }
    return false;
}

int plat_error_reports(ErrorReport *out, int max) {
    Service reader, mgr;
    if (R_FAILED(smGetService(&reader, "erpt:r"))) return -1;
    uint8_t *list = calloc(1, ERPT_LIST_BYTES), *body = malloc(ERPT_BODY_BYTES);
    int n = -1;
    if (list && body && R_SUCCEEDED(serviceDispatch(&reader, 1, .out_num_objects = 1, .out_objects = &mgr))) {
        u32 any = 2;
        Result rc = serviceDispatchIn(&mgr, 0, any, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                      .buffers = {{list, ERPT_LIST_BYTES}});
        serviceClose(&mgr);
        u32 count = R_SUCCEEDED(rc) ? erpt_rd32(list) : 0;
        if (count > ERPT_ROWS) count = ERPT_ROWS;
        if (R_SUCCEEDED(rc)) n = 0;
        bool used[ERPT_ROWS] = {0};
        while (R_SUCCEEDED(rc) && n < max) {
            int pick = -1;
            int64_t best = 0;
            for (u32 i = 0; i < count; i++) {
                int64_t t = (int64_t)((uint64_t)erpt_rd32(list + 8 + i * ERPT_INFO_BYTES + 0x40) |
                                      (uint64_t)erpt_rd32(list + 8 + i * ERPT_INFO_BYTES + 0x44) << 32);
                if (!used[i] && (pick < 0 || t > best)) { pick = (int)i; best = t; }
            }
            if (pick < 0) break;
            used[pick] = true;
            ErptReportId id;
            memcpy(id.b, list + 8 + (u32)pick * ERPT_INFO_BYTES + 4, sizeof(id.b));
            Service rep;
            if (R_FAILED(serviceDispatch(&reader, 0, .out_num_objects = 1, .out_objects = &rep))) continue;
            u32 got = 0;
            Result r2 = serviceDispatchIn(&rep, 0, id);
            if (R_SUCCEEDED(r2))
                r2 = serviceDispatchOut(&rep, 1, got, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                        .buffers = {{body, ERPT_BODY_BYTES}});
            serviceDispatch(&rep, 4);
            serviceClose(&rep);
            if (R_FAILED(r2) || got > ERPT_BODY_BYTES) continue;
            ErrorReport *e = &out[n];
            memset(e, 0, sizeof(*e));
            e->time = best;
            if (!erpt_field(body, got, "ErrorCode", e->code, sizeof(e->code))) snprintf(e->code, sizeof(e->code), "?");
            if (!erpt_field(body, got, "ApplicationID", e->program, sizeof(e->program)))
                erpt_field(body, got, "ProgramId", e->program, sizeof(e->program));
            n++;
        }
    }
    free(list);
    free(body);
    serviceClose(&reader);
    return n;
}

static Result apps_open_control_storage(FsStorage *out, const char *path, u8 attributes) {
    const struct { u8 attr; u8 pad[3]; u32 type; } in = {attributes, {0}, 3};
    char send[FS_MAX_PATH] = {0};
    size_t len = strnlen(path, sizeof(send));
    if (len >= sizeof(send)) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memcpy(send, path, len + 1);
    Service *fsp = fsGetServiceSession();
    serviceAssumeDomain(fsp);
    return serviceDispatchIn(fsp, 206, in,
        .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
        .buffers = {{send, sizeof(send)}},
        .out_num_objects = 1,
        .out_objects = &out->s);
}

static void apps_ncm_probe(u64 app_id, char *name, size_t cap, bool *is_edition) {
    NsApplicationContentMetaStatus st[32] = {0};
    s32 count = 0;
    if (R_FAILED(nsListApplicationContentMetaStatus(app_id, 0, st, 16, &count))) return;
    if (count > 16) count = 16;
    const s32 ns_count = count;
    static const u8 probe_st[] = {NcmStorageId_GameCard, NcmStorageId_SdCard, NcmStorageId_BuiltInUser};
    for (s32 i = 0; i < ns_count; i++) {
        if (st[i].storageID != NcmStorageId_None) continue;
        if (st[i].meta_type != NcmContentMetaType_Patch && st[i].meta_type != NcmContentMetaType_Application)
            continue;
        for (size_t s = 0; s < sizeof(probe_st) && count < 32; s++) {
            bool dup = false;
            for (s32 j = 0; j < count; j++)
                dup |= st[j].application_id == st[i].application_id &&
                       st[j].meta_type == st[i].meta_type && st[j].storageID == probe_st[s];
            if (dup) continue;
            st[count] = st[i];
            st[count].storageID = probe_st[s];
            count++;
        }
    }
    if (R_FAILED(ncmInitialize())) return;
    static const u8 wanted_types[] = {NcmContentMetaType_Patch, NcmContentMetaType_Application};
    bool need_name = name && cap && !name[0];
    bool need_edition = is_edition && !*is_edition && (app_id >> 56) == 0x01;
    for (size_t w = 0; w < sizeof(wanted_types) && (need_name || need_edition); w++) {
        for (s32 i = 0; i < count && (need_name || need_edition); i++) {
            if (st[i].meta_type != wanted_types[w] || st[i].storageID == NcmStorageId_None) continue;
            NcmContentMetaDatabase db = {0};
            if (R_FAILED(ncmOpenContentMetaDatabase(&db, st[i].storageID))) continue;
            NcmContentMetaKey key = {0};
            Result rc = ncmContentMetaDatabaseGetLatestContentMetaKey(&db, &key, st[i].application_id);
            NcmContentInfo infos[32] = {0};
            s32 written = 0;
            if (R_SUCCEEDED(rc))
                rc = ncmContentMetaDatabaseListContentInfo(&db, &written, infos, 32, &key, 0);
            ncmContentMetaDatabaseClose(&db);
            if (R_FAILED(rc)) continue;
            bool have_ctl = false;
            u8 ctl_offset = 0;
            NcmContentId ctl_id = {0};
            u8 ctl_attr = 0;
            for (s32 j = 0; j < written; j++) {
                if (need_edition && infos[j].content_type == NcmContentType_Program &&
                    infos[j].id_offset > 0 && (infos[j].attr & 0x0f) != 0) {
                    *is_edition = true;
                    need_edition = false;
                }
                if (need_name && infos[j].content_type == NcmContentType_Control) {
                    u8 a = infos[j].attr & 0x0f;
                    bool better = !have_ctl || (a != 0 && ctl_attr == 0) ||
                                  (a != 0 && ctl_attr != 0 && infos[j].id_offset > ctl_offset) ||
                                  (a == 0 && ctl_attr == 0 && infos[j].id_offset < ctl_offset);
                    if (better) {
                        ctl_id = infos[j].content_id;
                        ctl_attr = a;
                        ctl_offset = infos[j].id_offset;
                        have_ctl = true;
                    }
                }
            }
            if (need_name && have_ctl) {
                NcmContentStorage cs = {0};
                char path[FS_MAX_PATH] = {0};
                if (R_SUCCEEDED(ncmOpenContentStorage(&cs, st[i].storageID))) {
                    rc = ncmContentStorageGetPath(&cs, path, sizeof(path), &ctl_id);
                    ncmContentStorageClose(&cs);
                    FsStorage storage = {0};
                    if (R_SUCCEEDED(rc) && R_SUCCEEDED(apps_open_control_storage(&storage, path, ctl_attr))) {
                        if (R_SUCCEEDED(romfsMountFromStorage(storage, 0, "ssctl"))) {
                            FILE *f = fopen("ssctl:/Acd_1/control.nacp", "rb");
                            if (!f) f = fopen("ssctl:/control.nacp", "rb");
                            uint8_t *nacp = f ? malloc(0x4000) : NULL;
                            if (f && nacp && fread(nacp, 1, 0x4000, f) == 0x4000) {
                                pkg_nacp_names(nacp, 0x4000, name, cap, NULL, 0);
                                if (name[0]) need_name = false;
                            }
                            free(nacp);
                            if (f) fclose(f);
                            romfsUnmount("ssctl");
                        }
                    }
                }
            }
        }
    }
    ncmExit();
}

int apps_list(AppEntry **out) {
    *out = NULL;
    if (R_FAILED(nsInitialize())) return -1;
    NsApplicationControlData *cd = malloc(APPS_CONTROL_SIZE);
    NsApplicationRecord recs[32];
    int n = 0, cap = 0, named = 0;
    bool full = false;
    Result last_rc = 0;
    for (s32 offset = 0; cd && !full;) {
        s32 got = 0;
        if (R_FAILED(nsListApplicationRecord(recs, 32, offset, &got)) || got <= 0) break;
        for (s32 i = 0; i < got && !(full = !grow(out, &cap, n + 1, sizeof(AppEntry))); i++) {
            AppEntry *e = &(*out)[n++];
            memset(e, 0, sizeof(*e));
            e->id = recs[i].application_id;
            e->platform = -1;
            NsApplicationDeliveryInfo di;
            s32 total = 0;
            memset(&di, 0, sizeof(di));
            if (R_SUCCEEDED(nsGetApplicationDeliveryInfo(&di, 1, e->id, 0, &total)) && total >= 1)
                e->platform = di.data.platform;
            u64 size = 0;
            Result rc = apps_control(e->id, cd, &size);
            if (R_SUCCEEDED(rc))
                pkg_nacp_names((const uint8_t *)&cd->nacp, size < sizeof(cd->nacp) ? (size_t)size : sizeof(cd->nacp),
                               e->name, sizeof(e->name), NULL, 0);
            else
                last_rc = rc;
            if (!e->name[0] || (e->id >> 56) == 0x01)
                apps_ncm_probe(e->id, e->name, sizeof(e->name), &e->edition);
            named += e->name[0] != 0;
        }
        offset += got;
        if (got < 32) break;
    }
    free(cd);
    app_log("apps: %d of %d names from control data", named, n);
    if (named < n && last_rc)
        app_log("apps: control data failed for %d game(s), last 0x%x", n - named, (unsigned)last_rc);
    apps_titles(*out, n);
    nsExit();
    return n;
}

#define CMPTLDR_PROGRAM 0x0400000000000052ULL
#define HEN_GET_LOADER_ROOT 23
#define PATCHER_MAX (16u << 20)

static Result open_loader_root(Service *out, bool *owned) {
    *owned = false;
    Handle h = smGetServiceOverride(smEncodeName("fsp-ldr"));
    if (h != INVALID_HANDLE) {
        serviceCreate(out, h);
        out->own_handle = 0;
        return 0;
    }
    Service ro, hen;
    Result rc = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, &hen);
    if (R_FAILED(rc)) return rc;
    h = INVALID_HANDLE;
    rc = serviceDispatch(&hen, HEN_GET_LOADER_ROOT,
        .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
        .out_handles = &h);
    serviceClose(&hen);
    if (R_FAILED(rc)) return rc;
    serviceCreate(out, h);
    *owned = true;
    return 0;
}

#define HEN_GET_STATUS 0
#define HEN_OPEN_PLUGIN 22
#define HEN_GET_LAYEREDFS_STATUS 24
#define HEN_SET_SIGNATURE_PATCHES 27
#define HEN_GET_FILESYSTEM_PROCESS 27
#define HEN_GET_SIGNATURE_PATCHES 28
#define HEN_UNKNOWN_COMMAND 0x1ba0a

static Result hen_open(Service *hen) {
    Service ro;
    Result rc = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, hen);
    return rc;
}

static int g_level = -2;
static bool g_hen_patches;

int plat_layeredfs(void) {
    if (g_level != -2) return g_level;
    Service hen;
    struct { u32 phase; Result result; u64 detail; } st = {0};
    u32 on = 0;
    if (R_FAILED(hen_open(&hen))) return -1;
    Result rc = serviceDispatchOut(&hen, HEN_GET_LAYEREDFS_STATUS, st);
    Result sig = serviceDispatchOut(&hen, HEN_GET_SIGNATURE_PATCHES, on);
    serviceClose(&hen);
    if (R_FAILED(rc)) return g_level = -1;
    g_hen_patches = R_SUCCEEDED(sig);
    if (st.phase != 10) return g_level = 0;
    if (g_hen_patches || sig == HEN_UNKNOWN_COMMAND) return g_level = 3;
    bool dir = false;
    int64_t size = -1;
    return g_level = vfs_stat(VFS_SD, "/kaihen/bin/hen/main", &dir, &size) == 0 && size == 213444 ? 1 : 2;
}

static bool plugin_open(Service *out) {
    Service hen;
    if (R_FAILED(hen_open(&hen))) return false;
    struct { char name[64]; } in = {{0}};
    snprintf(in.name, sizeof(in.name), "%s", SIGCMD_PLUGIN_NAME);
    Handle h = INVALID_HANDLE;
    Result rc = serviceDispatchIn(&hen, HEN_OPEN_PLUGIN, in,
        .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
        .out_handles = &h);
    serviceClose(&hen);
    if (R_FAILED(rc)) return false;
    serviceCreate(out, h);
    return true;
}

static bool plugin_status(SigCmdStatus *st) {
    Service p;
    if (!plugin_open(&p)) return false;
    Result rc = serviceDispatchOut(&p, SIGCMD_GET_STATUS, *st);
    serviceClose(&p);
    return R_SUCCEEDED(rc) && st->version >= 1;
}

static void plugin_give_fs(void) {
    static bool tried;
    if (tried || plat_hen_protocol() < 14) return;
    tried = true;
    Service hen, p;
    Handle fs = INVALID_HANDLE;
    Result rc = hen_open(&hen);
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatch(&hen, HEN_GET_FILESYSTEM_PROCESS,
            .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
            .out_handles = &fs);
        serviceClose(&hen);
    }
    if (R_SUCCEEDED(rc) && !plugin_open(&p)) rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatch(&p, SIGCMD_GIVE_FS_PROCESS, .in_num_handles = 1, .in_handles = {fs});
        serviceClose(&p);
    }
    if (fs != INVALID_HANDLE) svcCloseHandle(fs);
    if (R_FAILED(rc)) app_log("ERROR signature plugin: FS's process not handed over: 0x%x", rc);
    else app_log("signature plugin: FS's process handed over");
}

SigSource plat_signature_source(void) {
    plat_layeredfs();
    if (g_hen_patches) return SIGSRC_HEN;
    SigCmdStatus st = {0};
    if (!plugin_status(&st)) return SIGSRC_NONE;
    if (st.version < SIGCMD_VERSION) return SIGSRC_PLUGIN_OUTDATED;
    if (!(st.flags & SIGCMD_HAS_FS)) {
        plugin_give_fs();
        if (!plugin_status(&st)) return SIGSRC_NONE;
    }
    if (st.flags & SIGCMD_HAS_FS) return SIGSRC_PLUGIN;
    return plat_hen_protocol() < 14 ? SIGSRC_PLUGIN_OLD_HEN : SIGSRC_PLUGIN_NO_FS;
}

int plat_hen_protocol(void) {
    static int protocol = -2;
    if (protocol != -2) return protocol;
    Service hen;
    struct { u64 process_id; u32 protocol_version; Result initialization_result; } st = {0};
    if (R_FAILED(hen_open(&hen))) return protocol = -1;
    Result rc = serviceDispatchOut(&hen, HEN_GET_STATUS, st);
    serviceClose(&hen);
    return protocol = R_FAILED(rc) ? -1 : (int)st.protocol_version;
}

int plat_signature_patches(void) {
    plat_layeredfs();
    if (g_hen_patches) {
        Service hen;
        u32 on = 0;
        if (R_FAILED(hen_open(&hen))) return -1;
        Result rc = serviceDispatchOut(&hen, HEN_GET_SIGNATURE_PATCHES, on);
        serviceClose(&hen);
        return R_FAILED(rc) ? -1 : on != 0;
    }
    SigCmdStatus st = {0};
    if (!plugin_status(&st) || !(st.flags & SIGCMD_HAS_FS)) return -1;
    return (st.on & SIGCMD_NEEDED) == SIGCMD_NEEDED;
}

int plat_signature_patches_set(bool on) {
    plat_layeredfs();
    const u32 value = on ? 1 : 0;
    Service s;
    Result rc;
    if (g_hen_patches) {
        rc = hen_open(&s);
        if (R_FAILED(rc)) return (int)rc;
        rc = serviceDispatchIn(&s, HEN_SET_SIGNATURE_PATCHES, value);
    } else {
        if (!plugin_open(&s)) return 0xf601;
        rc = serviceDispatchIn(&s, SIGCMD_SET, value);
    }
    serviceClose(&s);
    return (int)rc;
}

extern const uint8_t seedswap_sig_nso[];
extern const uint8_t seedswap_sig_nso_end[];

int plat_signature_plugin_install(void) {
    size_t n = (size_t)(seedswap_sig_nso_end - seedswap_sig_nso);
    VfsFile *f = vfs_open(VFS_SD, SIGCMD_PLUGIN_FILE, false);
    if (f) {
        bool same = vfs_size(f) == (int64_t)n;
        uint8_t *have = same ? malloc(n) : NULL;
        size_t got = 0;
        same = have && vfs_read(f, 0, have, n, &got) == 0 && got == n && !memcmp(have, seedswap_sig_nso, n);
        free(have);
        vfs_close(f);
        if (same) return 0;
    }
    mkdirs(VFS_SD, "/kaihen/plugins");
    if (vfs_stat(VFS_SD, SIGCMD_PLUGIN_FILE, NULL, NULL) == 0) vfs_delete(VFS_SD, SIGCMD_PLUGIN_FILE);
    f = vfs_create(VFS_SD, SIGCMD_PLUGIN_FILE, (int64_t)n) == 0 ? vfs_open(VFS_SD, SIGCMD_PLUGIN_FILE, true) : NULL;
    bool ok = f && vfs_write(f, 0, seedswap_sig_nso, n) == 0 && vfs_flush(f) == 0;
    if (f) vfs_close(f);
    return ok ? 1 : -1;
}

int plat_read_program_policy(uint64_t program, uint8_t **npdm, size_t *n, uint8_t info[0x1a4]) {
    static const u8 STORAGES[] = {NcmStorageId_SdCard, NcmStorageId_BuiltInUser, NcmStorageId_GameCard};
    *npdm = NULL;
    *n = 0;
    Service ldr;
    bool owned = false;
    Result last_rc = open_loader_root(&ldr, &owned);
    if (R_FAILED(last_rc)) {
        app_log("host %016llx: cannot open fsp-ldr root (0x%x)", (unsigned long long)program, (unsigned)last_rc);
        return -1;
    }
    int found = -1;
    for (int a = program >> 56 == 0x04 ? 1 : 0; a >= 0 && found; a--)
        for (size_t s = 0; s < sizeof(STORAGES) && found; s++) {
            const struct {
                u8 attributes;
                u8 storage_id;
                u8 pad[6];
                u64 program_id;
            } in = {(u8)a, STORAGES[s], {0}, program};
            static u8 code_info[0x1a4];
            FsFileSystem code;
            FsFile f;
            s64 size = 0;
            u64 got = 0;
            memset(&code, 0, sizeof(code));
            memset(code_info, 0, sizeof(code_info));
            Result rc = serviceDispatchIn(&ldr, 0, in,
                    .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                    .buffers = {{code_info, sizeof(code_info)}},
                    .out_num_objects = 1,
                    .out_objects = &code.s);
            if (R_FAILED(rc)) {
                last_rc = rc;
                continue;
            }
            if (code_info[0x1a0] == 1 && R_SUCCEEDED(fsFsOpenFile(&code, "/main.npdm", FsOpenMode_Read, &f))) {
                uint8_t *d = NULL;
                if (R_SUCCEEDED(fsFileGetSize(&f, &size)) && size >= 0x80 && size <= 0x10000 &&
                    (d = malloc((size_t)size)) && R_SUCCEEDED(fsFileRead(&f, 0, d, (u64)size, 0, &got)) &&
                    got == (u64)size) {
                    *npdm = d;
                    *n = (size_t)size;
                    memcpy(info, code_info, sizeof(code_info));
                    found = 0;
                } else {
                    free(d);
                }
                fsFileClose(&f);
            }
            fsFsClose(&code);
        }
    if (owned) serviceClose(&ldr);
    if (found != 0)
        app_log("host %016llx: console policy read failed (last 0x%x)", (unsigned long long)program, (unsigned)last_rc);
    return found;
}

int plat_read_system_patcher(uint8_t **out, size_t *size, char *err, size_t errn) {
    *out = NULL;
    *size = 0;
    Service ldr;
    bool owned = false;
    Result rc = open_loader_root(&ldr, &owned);
    if (R_FAILED(rc)) {
        snprintf(err, errn, "kaiHEN didn't give SeedSwap access to the system files (0x%x).", rc);
        return -1;
    }
    const struct {
        u8 attributes;
        u8 storage_id;
        u64 program_id;
    } in = {1, NcmStorageId_BuiltInSystem, CMPTLDR_PROGRAM};
    static u8 code_info[0x1a4];
    FsFileSystem code;
    memset(&code, 0, sizeof(code));
    rc = serviceDispatchIn(&ldr, 0, in,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{code_info, sizeof(code_info)}},
        .out_num_objects = 1,
        .out_objects = &code.s);
    if (owned) serviceClose(&ldr);
    if (R_FAILED(rc)) {
        snprintf(err, errn, "The system's patcher couldn't be opened (0x%x).", rc);
        return -1;
    }
    FsFile f;
    rc = fsFsOpenFile(&code, "/main", FsOpenMode_Read, &f);
    if (R_FAILED(rc)) {
        fsFsClose(&code);
        snprintf(err, errn, "The system's patcher has no readable main (0x%x).", rc);
        return -1;
    }
    s64 fsize = 0;
    rc = fsFileGetSize(&f, &fsize);
    uint8_t *buf = NULL;
    if (R_SUCCEEDED(rc) && fsize > 0x100 && fsize <= (s64)PATCHER_MAX) buf = malloc((size_t)fsize);
    size_t done = 0;
    while (buf && R_SUCCEEDED(rc) && done < (size_t)fsize) {
        u64 got = 0;
        rc = fsFileRead(&f, done, buf + done, (size_t)fsize - done, FsReadOption_None, &got);
        if (R_SUCCEEDED(rc) && got == 0) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
        done += got;
    }
    fsFileClose(&f);
    fsFsClose(&code);
    if (!buf || R_FAILED(rc) || done != (size_t)fsize) {
        free(buf);
        snprintf(err, errn, "The system's patcher couldn't be read (0x%x, %lld bytes).", rc, (long long)fsize);
        return -1;
    }
    *out = buf;
    *size = done;
    return 0;
}

static NcmContentStorage g_home_cs;
static NcmContentMetaDatabase g_home_db;
static Service g_home_am;
static bool g_home_open;
static char g_home_err[160];
static int home_fail(const char *what, Result rc) {
    snprintf(g_home_err, sizeof(g_home_err), "%s failed (0x%x)", what, rc);
    return rc ? (int)rc : -1;
}
const char *home_last_error(void) { return g_home_err; }

static NcmStorageId g_home_storage;
static const char *home_place(void) { return g_home_storage == NcmStorageId_BuiltInUser ? "机身内存" : "SD 卡"; }

int home_open(HomeWhere where) {
    NcmStorageId s = where == HOME_NAND ? NcmStorageId_BuiltInUser : NcmStorageId_SdCard;
    if (g_home_open && g_home_storage == s) return 0;
    home_close();
    g_home_storage = s;
    char what[80];
    Result rc = ncmInitialize();
    if (R_FAILED(rc)) return home_fail("ncm", rc);
    rc = ncmOpenContentStorage(&g_home_cs, s);
    if (R_FAILED(rc)) {
        ncmExit();
        snprintf(what, sizeof(what), "open %s's content storage", home_place());
        return home_fail(what, rc);
    }
    rc = ncmOpenContentMetaDatabase(&g_home_db, s);
    if (R_FAILED(rc)) {
        ncmContentStorageClose(&g_home_cs);
        ncmExit();
        snprintf(what, sizeof(what), "open %s's content database", home_place());
        return home_fail(what, rc);
    }
    rc = nsInitialize();
    if (R_FAILED(rc)) {
        ncmContentMetaDatabaseClose(&g_home_db); ncmContentStorageClose(&g_home_cs); ncmExit();
        return home_fail("ns", rc);
    }
    rc = nsGetApplicationManagerInterface(&g_home_am);
    if (R_FAILED(rc)) {
        nsExit();
        ncmContentMetaDatabaseClose(&g_home_db); ncmContentStorageClose(&g_home_cs); ncmExit();
        return home_fail("ns", rc);
    }
    g_home_open = true;
    return 0;
}

void home_close(void) {
    if (!g_home_open) return;
    serviceClose(&g_home_am);
    nsExit();
    ncmContentMetaDatabaseClose(&g_home_db);
    ncmContentStorageClose(&g_home_cs);
    ncmExit();
    g_home_open = false;
}

int64_t home_free_space(void) {
    s64 n = 0;
    if (!g_home_open || R_FAILED(ncmContentStorageGetFreeSpaceSize(&g_home_cs, &n))) return -1;
    return n;
}

int home_record_exists(uint64_t app) {
    if (!g_home_open) { home_fail("content storage not open", 0); return -1; }
    NsApplicationRecord recs[32];
    for (s32 offset = 0;;) {
        s32 got = 0;
        Result rc = nsListApplicationRecord(recs, 32, offset, &got);
        if (R_FAILED(rc)) { home_fail("list the installed games", rc); return -1; }
        for (s32 i = 0; i < got; i++) if (recs[i].application_id == app) return 1;
        if (got < 32) return 0;
        offset += got;
    }
}

int home_placeholder_create(const uint8_t content[16], uint8_t placeholder_out[16], int64_t size) {
    NcmPlaceHolderId ph;
    Result rc = ncmContentStorageGeneratePlaceHolderId(&g_home_cs, &ph);
    if (R_FAILED(rc)) return home_fail("make a placeholder ID", rc);
    NcmContentId id;
    memcpy(&id, content, 16);
    rc = ncmContentStorageCreatePlaceHolder(&g_home_cs, &id, &ph, size);
    if (R_FAILED(rc)) return home_fail("create a placeholder", rc);
    memcpy(placeholder_out, &ph, 16);
    return 0;
}

int home_placeholder_has(const uint8_t placeholder[16]) {
    NcmPlaceHolderId ph;
    memcpy(&ph, placeholder, 16);
    bool has = false;
    Result rc = ncmContentStorageHasPlaceHolder(&g_home_cs, &has, &ph);
    if (R_FAILED(rc)) { home_fail("check a placeholder", rc); return -1; }
    return has ? 1 : 0;
}

int home_placeholder_write(const uint8_t placeholder[16], int64_t off, const void *buf, size_t n) {
    NcmPlaceHolderId ph;
    memcpy(&ph, placeholder, 16);
    Result rc = ncmContentStorageWritePlaceHolder(&g_home_cs, &ph, (u64)off, buf, n);
    if (R_SUCCEEDED(rc)) return 0;
    char what[80];
    snprintf(what, sizeof(what), "write to %s's content storage", home_place());
    return home_fail(what, rc);
}

int home_placeholder_delete(const uint8_t placeholder[16]) {
    NcmPlaceHolderId ph;
    memcpy(&ph, placeholder, 16);
    Result rc = ncmContentStorageDeletePlaceHolder(&g_home_cs, &ph);
    return R_FAILED(rc) ? home_fail("delete a placeholder", rc) : 0;
}

int home_content_register(const uint8_t content[16], const uint8_t placeholder[16]) {
    NcmContentId id;
    NcmPlaceHolderId ph;
    memcpy(&id, content, 16);
    memcpy(&ph, placeholder, 16);
    bool has = false;
    if (R_SUCCEEDED(ncmContentStorageHas(&g_home_cs, &has, &id)) && has) ncmContentStorageDelete(&g_home_cs, &id);
    Result rc = ncmContentStorageRegister(&g_home_cs, &id, &ph);
    return R_FAILED(rc) ? home_fail("register the content", rc) : 0;
}

bool home_content_has(const uint8_t content[16]) {
    NcmContentId id;
    memcpy(&id, content, 16);
    bool has = false;
    return R_SUCCEEDED(ncmContentStorageHas(&g_home_cs, &has, &id)) && has;
}

int home_content_size(const uint8_t content[16], int64_t *size) {
    NcmContentId id;
    memcpy(&id, content, 16);
    s64 s = 0;
    Result rc = ncmContentStorageGetSizeFromContentId(&g_home_cs, &s, &id);
    if (R_FAILED(rc)) return home_fail("get the size of the content", rc);
    *size = s;
    return 0;
}

int home_content_read(const uint8_t content[16], int64_t off, void *buf, size_t n) {
    NcmContentId id;
    memcpy(&id, content, 16);
    Result rc = ncmContentStorageReadContentIdFile(&g_home_cs, buf, n, &id, off);
    return R_FAILED(rc) ? home_fail("read the content", rc) : 0;
}

int home_content_delete(const uint8_t content[16]) {
    if (!home_content_has(content)) return 0;
    NcmContentId id;
    memcpy(&id, content, 16);
    Result rc = ncmContentStorageDelete(&g_home_cs, &id);
    return R_FAILED(rc) ? home_fail("delete the content", rc) : 0;
}

int home_meta_set(const uint8_t key[16], const void *meta, size_t n) {
    NcmContentMetaKey k;
    memcpy(&k, key, 16);
    Result rc = ncmContentMetaDatabaseSet(&g_home_db, &k, meta, n);
    if (R_SUCCEEDED(rc)) rc = ncmContentMetaDatabaseCommit(&g_home_db);
    return R_FAILED(rc) ? home_fail("write the content list", rc) : 0;
}

int home_meta_get(const uint8_t key[16], void *out, size_t max, size_t *n) {
    NcmContentMetaKey k;
    memcpy(&k, key, 16);
    u64 size = 0;
    Result rc = ncmContentMetaDatabaseGet(&g_home_db, &k, &size, out, max);
    if (R_FAILED(rc)) return home_fail("read the content list", rc);
    *n = (size_t)size;
    return 0;
}

int home_meta_remove(const uint8_t key[16]) {
    NcmContentMetaKey k;
    memcpy(&k, key, 16);
    bool has = false;
    if (R_FAILED(ncmContentMetaDatabaseHas(&g_home_db, &has, &k)) || !has) return 0;
    Result rc = ncmContentMetaDatabaseRemove(&g_home_db, &k);
    if (R_SUCCEEDED(rc)) rc = ncmContentMetaDatabaseCommit(&g_home_db);
    return R_FAILED(rc) ? home_fail("remove the content list", rc) : 0;
}

static int record_push_with(Service *am, uint8_t storage, uint64_t app, const uint8_t (*keys)[16], int n,
                            const uint8_t (*more)[24], int nm) {
    if (n < 0 || nm < 0 || n + nm <= 0 || n + nm > 4096) return home_fail("push the HOME record (bad count)", 0);
    struct Rec { uint8_t key[16]; uint8_t storage; uint8_t pad[7]; } *recs = calloc((size_t)(n + nm), sizeof(struct Rec));
    if (!recs) return home_fail("push the HOME record (no memory)", 0);
    for (int i = 0; i < n; i++) { memcpy(recs[i].key, keys[i], 16); recs[i].storage = storage; }
    for (int i = 0; i < nm; i++) memcpy(&recs[n + i], more[i], 24);
    const struct { u8 event; u8 pad[7]; u64 app; } in = {3, {0}, app};
    Result rc = serviceDispatchIn(am, 16, in,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{recs, sizeof(struct Rec) * (size_t)(n + nm)}});
    free(recs);
    return R_FAILED(rc) ? home_fail("push the HOME record", rc) : 0;
}

static int record_push(Service *am, uint8_t storage, uint64_t app, const uint8_t (*keys)[16], int n) {
    return record_push_with(am, storage, app, keys, n, NULL, 0);
}

int home_record_push(uint64_t app, const uint8_t (*keys)[16], int n) {
    return record_push(&g_home_am, (uint8_t)g_home_storage, app, keys, n);
}

int home_record_push_with(uint64_t app, const uint8_t (*keys)[16], int n, const uint8_t (*more)[24], int nm) {
    return record_push_with(&g_home_am, (uint8_t)g_home_storage, app, keys, n, more, nm);
}

int home_record_list(uint64_t app, uint8_t (*out)[24], int max, int *n) {
    *n = 0;
    if (!g_home_open) return home_fail("content storage not open", 0);
    const struct { s64 offset; u64 app; } in = {0, app};
    s32 got = 0;
    Result rc = serviceDispatchInOut(&g_home_am, 17, in, got,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{out, 24 * (size_t)max}});
    if (R_FAILED(rc)) return home_fail("list the game's HOME entry", rc);
    if (got < 0 || got > max) return home_fail("list the game's HOME entry", 0);
    *n = got;
    return 0;
}

static int record_delete(Service *am, uint64_t app) {
    Result rc = serviceDispatchIn(am, 27, app);
    return R_FAILED(rc) ? home_fail("delete the HOME record", rc) : 0;
}

int home_record_delete(uint64_t app) {
    return record_delete(&g_home_am, app);
}

static NcmContentStorage g_move_src_cs, g_move_dst_cs;
static NcmContentMetaDatabase g_move_src_db, g_move_dst_db;
static bool g_move_open;

static int move_fail(const char *what, Result rc) {
    snprintf(g_home_err, sizeof(g_home_err), "%s failed (0x%x)", what, rc);
    return rc ? (int)rc : -1;
}

static int move_open(HomeWhere from, HomeWhere to) {
    home_close();
    NcmStorageId src = from == HOME_NAND ? NcmStorageId_BuiltInUser : NcmStorageId_SdCard;
    NcmStorageId dst = to == HOME_NAND ? NcmStorageId_BuiltInUser : NcmStorageId_SdCard;
    Result rc = ncmInitialize();
    if (R_FAILED(rc)) return move_fail("ncm", rc);
    rc = ncmOpenContentStorage(&g_move_src_cs, src);
    if (R_FAILED(rc)) { ncmExit(); return move_fail("open the source content storage", rc); }
    rc = ncmOpenContentMetaDatabase(&g_move_src_db, src);
    if (R_FAILED(rc)) {
        ncmContentStorageClose(&g_move_src_cs); ncmExit();
        return move_fail("open the source content database", rc);
    }
    rc = ncmOpenContentStorage(&g_move_dst_cs, dst);
    if (R_FAILED(rc)) {
        ncmContentMetaDatabaseClose(&g_move_src_db); ncmContentStorageClose(&g_move_src_cs); ncmExit();
        return move_fail("open the target content storage", rc);
    }
    rc = ncmOpenContentMetaDatabase(&g_move_dst_db, dst);
    if (R_FAILED(rc)) {
        ncmContentStorageClose(&g_move_dst_cs); ncmContentMetaDatabaseClose(&g_move_src_db);
        ncmContentStorageClose(&g_move_src_cs); ncmExit();
        return move_fail("open the target content database", rc);
    }
    g_move_open = true;
    return 0;
}

static void move_close(void) {
    if (!g_move_open) return;
    ncmContentMetaDatabaseClose(&g_move_dst_db);
    ncmContentMetaDatabaseClose(&g_move_src_db);
    ncmContentStorageClose(&g_move_dst_cs);
    ncmContentStorageClose(&g_move_src_cs);
    ncmExit();
    g_move_open = false;
}

#define MOVE_CHUNK (4u << 20)

int home_move_install(HomeWhere from, HomeWhere to, uint64_t app,
                      const uint8_t (*keys)[16], int nkeys,
                      const uint8_t (*contents)[16], int ncontents,
                      bool (*cb)(float, const char *), bool *stopped) {
    *stopped = false;
    if (from == to) return move_fail("move the game (the same storage)", 0);
    if (nkeys <= 0 || ncontents <= 0) return move_fail("move the game (nothing to move)", 0);
    bool *made = calloc((size_t)ncontents, sizeof(bool));
    bool *meta_set = calloc((size_t)nkeys, sizeof(bool));
    bool *meta_had = calloc((size_t)nkeys, sizeof(bool));
    uint8_t *buf = malloc(MOVE_CHUNK);
    int r = 0;
    int64_t total = 0, done = 0;
    NcmPlaceHolderId cur_ph;
    bool cur_placed = false;
    if (!made || !meta_set || !meta_had || !buf) { r = move_fail("move the game (no memory)", 0); goto done; }
    if (move_open(from, to)) { r = -1; goto done; }
    for (int i = 0; i < ncontents; i++) {
        NcmContentId id;
        memcpy(&id, contents[i], 16);
        bool has = false;
        Result rc = ncmContentStorageHas(&g_move_dst_cs, &has, &id);
        if (R_FAILED(rc)) { r = move_fail("look for the game's data in the target storage", rc); goto rollback; }
        if (has) continue;
        s64 size = 0;
        rc = ncmContentStorageGetSizeFromContentId(&g_move_src_cs, &size, &id);
        if (R_FAILED(rc) || size < 0) { r = move_fail("read the size of the game's data", rc); goto rollback; }
        total += size;
    }
    for (int i = 0; i < ncontents; i++) {
        NcmContentId id;
        memcpy(&id, contents[i], 16);
        bool has = false;
        Result rc = ncmContentStorageHas(&g_move_dst_cs, &has, &id);
        if (R_FAILED(rc)) { r = move_fail("look for the game's data in the target storage", rc); goto rollback; }
        if (has) continue;
        s64 size = 0;
        rc = ncmContentStorageGetSizeFromContentId(&g_move_src_cs, &size, &id);
        if (R_FAILED(rc) || size < 0) { r = move_fail("read the size of the game's data", rc); goto rollback; }
        rc = ncmContentStorageGeneratePlaceHolderId(&g_move_dst_cs, &cur_ph);
        if (R_FAILED(rc)) { r = move_fail("make a placeholder in the target storage", rc); goto rollback; }
        rc = ncmContentStorageCreatePlaceHolder(&g_move_dst_cs, &id, &cur_ph, size);
        if (R_FAILED(rc)) { r = move_fail("make room in the target storage", rc); goto rollback; }
        cur_placed = true;
        for (s64 off = 0; off < size;) {
            size_t k = size - off < (s64)MOVE_CHUNK ? (size_t)(size - off) : MOVE_CHUNK;
            rc = ncmContentStorageReadContentIdFile(&g_move_src_cs, buf, k, &id, off);
            if (R_FAILED(rc)) { r = move_fail("read the game's data", rc); goto rollback; }
            rc = ncmContentStorageWritePlaceHolder(&g_move_dst_cs, &cur_ph, (u64)off, buf, k);
            if (R_FAILED(rc)) { r = move_fail("write the game's data", rc); goto rollback; }
            off += (s64)k;
            done += (int64_t)k;
            if (cb && !cb(total > 0 ? (float)done / (float)total : 1.0f, "正在移动游戏")) {
                *stopped = true;
                r = move_fail("move the game (stopped)", 0);
                goto rollback;
            }
        }
        rc = ncmContentStorageRegister(&g_move_dst_cs, &id, &cur_ph);
        if (R_FAILED(rc)) { r = move_fail("register the game's data in the target storage", rc); goto rollback; }
        cur_placed = false;
        made[i] = true;
    }
    for (int i = 0; i < nkeys; i++) {
        NcmContentMetaKey k;
        memcpy(&k, keys[i], 16);
        u64 mn = 0;
        Result rc = ncmContentMetaDatabaseGetSize(&g_move_src_db, &mn, &k);
        if (R_FAILED(rc) || mn == 0) { r = move_fail("read the size of a content list", rc); goto rollback; }
        uint8_t *meta = malloc((size_t)mn);
        if (!meta) { r = move_fail("move the game (no memory)", 0); goto rollback; }
        u64 got = 0;
        rc = ncmContentMetaDatabaseGet(&g_move_src_db, &k, &got, meta, mn);
        if (R_FAILED(rc)) { free(meta); r = move_fail("read a content list", rc); goto rollback; }
        bool had = false;
        ncmContentMetaDatabaseHas(&g_move_dst_db, &had, &k);
        rc = ncmContentMetaDatabaseSet(&g_move_dst_db, &k, meta, got);
        free(meta);
        if (R_FAILED(rc)) { r = move_fail("write a content list", rc); goto rollback; }
        meta_set[i] = true;
        meta_had[i] = had;
    }
    {
        Result rc = ncmContentMetaDatabaseCommit(&g_move_dst_db);
        if (R_FAILED(rc)) { r = move_fail("save the content lists", rc); goto rollback; }
    }
    {
        Service am;
        Result rc = nsInitialize();
        if (R_FAILED(rc)) { r = move_fail("ns", rc); goto rollback; }
        rc = nsGetApplicationManagerInterface(&am);
        if (R_FAILED(rc)) {
            nsExit();
            r = move_fail("ns", rc);
            goto rollback;
        }
        NcmStorageId src = from == HOME_NAND ? NcmStorageId_BuiltInUser : NcmStorageId_SdCard;
        NcmStorageId dst = to == HOME_NAND ? NcmStorageId_BuiltInUser : NcmStorageId_SdCard;
        r = record_delete(&am, app);
        bool deleted = r == 0;
        if (!r) r = record_push(&am, (uint8_t)dst, app, keys, nkeys);
        if (r && deleted && record_push(&am, (uint8_t)src, app, keys, nkeys))
            app_log("ERROR HOME: %016llx: its HOME entry could not be put back (%s)",
                    (unsigned long long)app, home_last_error());
        serviceClose(&am);
        nsExit();
        if (r) goto rollback;
    }
    for (int i = 0; i < ncontents; i++) {
        NcmContentId id;
        memcpy(&id, contents[i], 16);
        Result rc = ncmContentStorageDelete(&g_move_src_cs, &id);
        if (R_FAILED(rc)) app_log("ERROR HOME: %016llx: source data %d not removed: 0x%x",
                                  (unsigned long long)app, i, rc);
    }
    for (int i = 0; i < nkeys; i++) {
        NcmContentMetaKey k;
        memcpy(&k, keys[i], 16);
        ncmContentMetaDatabaseRemove(&g_move_src_db, &k);
    }
    ncmContentMetaDatabaseCommit(&g_move_src_db);
    r = 0;
    goto done;
rollback:
    if (cur_placed) ncmContentStorageDeletePlaceHolder(&g_move_dst_cs, &cur_ph);
    for (int i = 0; i < ncontents; i++) {
        if (!made[i]) continue;
        NcmContentId id;
        memcpy(&id, contents[i], 16);
        ncmContentStorageDelete(&g_move_dst_cs, &id);
    }
    for (int i = 0; i < nkeys; i++) {
        if (!meta_set[i] || meta_had[i]) continue;
        NcmContentMetaKey k;
        memcpy(&k, keys[i], 16);
        ncmContentMetaDatabaseRemove(&g_move_dst_db, &k);
    }
    ncmContentMetaDatabaseCommit(&g_move_dst_db);
done:
    free(made);
    free(meta_set);
    free(meta_had);
    free(buf);
    move_close();
    return r;
}

int home_launch_version(uint64_t app, uint32_t version) {
    Result rc = avmInitialize();
    if (R_SUCCEEDED(rc)) {
        rc = avmPushLaunchVersion(app, version);
        avmExit();
    }
    return R_FAILED(rc) ? home_fail("set the launch version", rc) : 0;
}

int home_control_invalidate(uint64_t app) {
    Result rc = serviceDispatchIn(&g_home_am, 404, app);
    return R_FAILED(rc) ? home_fail("clear the cached name and icon", rc) : 0;
}

_Static_assert(sizeof(VersionEntry) == sizeof(AvmVersionListEntry), "VersionEntry is avm's entry");

int home_version_list_read(VersionEntry *out, uint32_t max, uint32_t *count) {
    u32 n = 0;
    Result rc = avmInitialize();
    if (R_SUCCEEDED(rc)) {
        rc = avmListVersionList((AvmVersionListEntry *)out, max, &n);
        avmExit();
    }
    *count = n;
    return R_FAILED(rc) ? home_fail("read the version list", rc) : 0;
}

int home_version_list_write(const VersionEntry *e, uint32_t count) {
    Result rc = avmInitialize();
    if (R_FAILED(rc)) return home_fail("open avm", rc);
    AvmVersionListImporter imp;
    rc = avmGetVersionListImporter(&imp);
    if (R_SUCCEEDED(rc)) {
        rc = avmVersionListImporterSetTimestamp(&imp, (u64)time(NULL));
        if (R_SUCCEEDED(rc)) rc = avmVersionListImporterSetData(&imp, (const AvmVersionListEntry *)e, count);
        if (R_SUCCEEDED(rc)) rc = avmVersionListImporterFlush(&imp);
        avmVersionListImporterClose(&imp);
    }
    avmExit();
    return R_FAILED(rc) ? home_fail("write the version list", rc) : 0;
}

static bool g_net_up;

static void net_down(void) {
    if (!g_net_up) return;
    sslExit();
    socketExit();
    g_net_up = false;
}

static bool net_up(char *err, size_t errn) {
    if (g_net_up) return true;
    Result rc = socketInitializeDefault();
    if (R_FAILED(rc)) {
        snprintf(err, errn, "The network could not be started (0x%x).", (unsigned)rc);
        return false;
    }
    rc = sslInitialize(3);
    if (R_FAILED(rc)) {
        socketExit();
        snprintf(err, errn, "TLS could not be started (0x%x).", (unsigned)rc);
        return false;
    }
    g_net_up = true;
    return true;
}

typedef struct {
    uint8_t *p;
    size_t n, cap;
} NetBuf;

static bool netbuf_put(NetBuf *b, const void *d, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256 * 1024;
        while (nc < b->n + n + 1) nc *= 2;
        uint8_t *np = realloc(b->p, nc);
        if (!np) return false;
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    b->p[b->n] = 0;
    return true;
}

static bool split_url(const char *url, char *host, size_t hn, char *path, size_t pn) {
    if (strncmp(url, "https://", 8)) return false;
    const char *h = url + 8, *slash = strchr(h, '/');
    size_t len = slash ? (size_t)(slash - h) : strlen(h);
    if (!len || len >= hn) return false;
    memcpy(host, h, len);
    host[len] = 0;
    snprintf(path, pn, "%s", slash ? slash : "/");
    return true;
}

static bool dns_public(const char *host, struct in_addr *out, char *err, size_t errn) {
    uint8_t q[300], a[1500];
    size_t qn = 12;
    memset(q, 0, 12);
    q[0] = 0x5e;
    q[1] = 0x17;
    q[2] = 0x01;
    q[5] = 1;
    for (const char *label = host; *label;) {
        const char *dot = strchr(label, '.');
        size_t len = dot ? (size_t)(dot - label) : strlen(label);
        if (!len || len > 63 || qn + len + 6 > sizeof(q)) return false;
        q[qn++] = (uint8_t)len;
        memcpy(q + qn, label, len);
        qn += len;
        label = dot ? dot + 1 : label + len;
    }
    q[qn++] = 0;
    q[qn++] = 0;
    q[qn++] = 1;
    q[qn++] = 0;
    q[qn++] = 1;
    static const char *const servers[] = {"1.1.1.1", "8.8.8.8"};
    for (size_t s = 0; s < sizeof(servers) / sizeof(servers[0]); s++) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) continue;
        struct timeval tv = {3, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        inet_pton(AF_INET, servers[s], &sa.sin_addr);
        ssize_t got = -1;
        if (sendto(fd, q, qn, 0, (struct sockaddr *)&sa, sizeof(sa)) == (ssize_t)qn)
            got = recv(fd, a, sizeof(a), 0);
        close(fd);
        if (got < 12 || a[0] != q[0] || a[1] != q[1] || (a[3] & 0x0f)) continue;
        size_t at = qn, an = (size_t)(a[6] << 8 | a[7]);
        if ((size_t)got < qn) continue;
        for (size_t i = 0; i < an && at < (size_t)got; i++) {
            while (at < (size_t)got && a[at] && (a[at] & 0xc0) != 0xc0) at += (size_t)a[at] + 1;
            at += at < (size_t)got && a[at] ? 2 : 1;
            if (at + 10 > (size_t)got) break;
            unsigned type = (unsigned)(a[at] << 8 | a[at + 1]), cls = (unsigned)(a[at + 2] << 8 | a[at + 3]);
            size_t len = (size_t)(a[at + 8] << 8 | a[at + 9]);
            at += 10;
            if (at + len > (size_t)got) break;
            if (type == 1 && cls == 1 && len == 4) {
                memcpy(&out->s_addr, a + at, 4);
                return true;
            }
            at += len;
        }
    }
    snprintf(err, errn, "%s could not be looked up (public DNS). Is the console online?", host);
    return false;
}

static bool https_report(const NetBuf *b, size_t max, HttpsProgressFn progress, void *user) {
    if (!progress) return true;
    size_t total = 0;
    const char *hend = strstr((const char *)b->p, "\r\n\r\n");
    if (hend) {
        size_t hlen = (size_t)(hend - (const char *)b->p) + 4;
        const char *cl = strstr((const char *)b->p, "\r\nContent-Length:");
        if (cl && cl < hend) {
            unsigned long long len = strtoull(cl + 17, NULL, 10);
            if (len && len <= max) total = hlen + (size_t)len;
        }
    }
    return progress(b->n, total, user);
}

static bool connect_timed(int fd, const struct sockaddr_in *sa) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return false;
    int r = connect(fd, (const struct sockaddr *)sa, sizeof(*sa));
    if (r < 0 && errno == EINPROGRESS) {
        struct pollfd p = {fd, POLLOUT, 0};
        int e = 0;
        socklen_t el = sizeof(e);
        r = poll(&p, 1, 10000) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && !e ? 0 : -1;
    }
    return fcntl(fd, F_SETFL, fl) == 0 && r == 0;
}

static bool https_once(const char *host, const char *path, bool public_dns, NetBuf *raw, bool *cut, size_t max,
                       HttpsProgressFn progress, void *user, char *err, size_t errn) {
    *cut = false;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(443);
    if (public_dns) {
        if (!dns_public(host, &sa.sin_addr, err, errn)) return false;
    } else {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host, "443", &hints, &res) || !res) {
            snprintf(err, errn, "%s could not be found. Is the console online?", host);
            return false;
        }
        sa.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = {15, 0};
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    if (fd < 0 || !connect_timed(fd, &sa)) {
        if (fd >= 0) close(fd);
        snprintf(err, errn, "%s could not be reached.", host);
        return false;
    }
    SslContext ctx;
    SslConnection c;
    bool ok = false, have_ctx = false, have_conn = false;
    int sslfd = -1;
    Result rc = sslCreateContext(&ctx, SslVersion_Auto);
    if (R_SUCCEEDED(rc)) {
        have_ctx = true;
        rc = sslContextCreateConnection(&ctx, &c);
    }
    if (R_SUCCEEDED(rc)) {
        have_conn = true;
        sslfd = socketSslConnectionSetSocketDescriptor(&c, fd);
        if (sslfd < 0 && errno != ENOENT) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
        else fd = -1;
    }
    if (R_SUCCEEDED(rc)) rc = sslConnectionSetHostName(&c, host, (u32)strlen(host));
    if (R_SUCCEEDED(rc)) rc = sslConnectionDoHandshake(&c, NULL, NULL, NULL, 0);
    if (R_FAILED(rc)) {
        snprintf(err, errn, "A secure connection to %s failed (0x%x).", host, (unsigned)rc);
    } else {
        char req[2048];
        int rl = snprintf(req, sizeof(req),
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: " TITLEINFO_USER_AGENT "\r\nAccept: "
                          TITLEINFO_ACCEPT "\r\nAccept-Language: " TITLEINFO_ACCEPT_LANGUAGE
                          "\r\nConnection: close\r\n\r\n", path, host);
        if (rl < 0 || rl >= (int)sizeof(req)) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        u32 done = 0;
        for (int at = 0; R_SUCCEEDED(rc) && at < rl; at += (int)done) {
            rc = sslConnectionWrite(&c, req + at, (u32)(rl - at), &done);
            if (R_SUCCEEDED(rc) && !done) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
        }
        static uint8_t chunk[64 * 1024];
        while (R_SUCCEEDED(rc)) {
            u32 got = 0;
            rc = sslConnectionRead(&c, chunk, sizeof(chunk), &got);
            if (R_FAILED(rc)) {
                *cut = true;
                break;
            }
            if (!got) break;
            if (raw->n + got > max + 65536) {
                snprintf(err, errn, "The answer from %s is too large.", host);
                raw->n = 0;
                break;
            }
            if (!netbuf_put(raw, chunk, got)) {
                snprintf(err, errn, "Not enough memory for the answer from %s.", host);
                raw->n = 0;
                break;
            }
            if (!https_report(raw, max, progress, user)) {
                snprintf(err, errn, "已停止。");
                raw->n = 0;
                break;
            }
        }
        ok = raw->n > 0;
        if (!ok && !err[0]) snprintf(err, errn, "%s sent nothing back.", host);
    }
    if (have_conn) {
        if (sslfd >= 0) close(sslfd);
        sslConnectionClose(&c);
    }
    if (have_ctx) sslContextClose(&ctx);
    if (fd >= 0) close(fd);
    return ok;
}

static const char *header_value(const char *headers, const char *name, char *out, size_t outn) {
    size_t nl = strlen(name);
    for (const char *line = headers; line && *line;) {
        const char *end = strstr(line, "\r\n");
        if (end == line) break;
        if (!strncasecmp(line, name, nl) && line[nl] == ':') {
            const char *v = line + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t len = end ? (size_t)(end - v) : strlen(v);
            if (len >= outn) len = outn - 1;
            memcpy(out, v, len);
            out[len] = 0;
            return out;
        }
        line = end ? end + 2 : NULL;
    }
    return NULL;
}

bool plat_https_get(const char *url, uint8_t **out, size_t *n, size_t max, HttpsProgressFn progress, void *user,
                    char *err, size_t errn) {
    *out = NULL;
    *n = 0;
    if (errn) err[0] = 0;
    if (!net_up(err, errn)) return false;
    char cur[1100], host[256], path[1100];
    snprintf(cur, sizeof(cur), "%s", url);
    for (int hop = 0; hop < 8; hop++) {
        if (!split_url(cur, host, sizeof(host), path, sizeof(path))) {
            snprintf(err, errn, "Not an https:// address: %.80s", cur);
            return false;
        }
        int policy = titleinfo_host_policy(host, path);
        if (policy == TITLEINFO_HOST_REFUSED) {
            snprintf(err, errn, "Refused: %s%.60s is not the store page or its image.", host, path);
            return false;
        }
        NetBuf raw = {0};
        bool cut = false;
        if (!https_once(host, path, policy == TITLEINFO_HOST_STORE, &raw, &cut, max, progress, user, err, errn)) {
            free(raw.p);
            return false;
        }
        char *hend = strstr((char *)raw.p, "\r\n\r\n");
        int status = 0;
        if (!hend || sscanf((char *)raw.p, "HTTP/%*d.%*d %d", &status) != 1) {
            free(raw.p);
            snprintf(err, errn, "%s gave an answer that is not HTTP.", host);
            return false;
        }
        hend[2] = 0;
        const char *headers = strstr((char *)raw.p, "\r\n") + 2;
        uint8_t *body = (uint8_t *)hend + 4;
        size_t blen = raw.n - (size_t)(body - raw.p);
        char val[1100];
        if (status >= 300 && status < 400 && header_value(headers, "Location", val, sizeof(val))) {
            if (val[0] == '/' && val[1] == '/') snprintf(cur, sizeof(cur), "https:%s", val);
            else if (val[0] == '/') snprintf(cur, sizeof(cur), "https://%s%s", host, val);
            else snprintf(cur, sizeof(cur), "%s", val);
            free(raw.p);
            continue;
        }
        if (status != 200) {
            free(raw.p);
            snprintf(err, errn, "%s answered %d.", host, status);
            return false;
        }
        NetBuf res = {0};
        bool ok = true;
        if (header_value(headers, "Transfer-Encoding", val, sizeof(val)) && strstr(val, "chunked")) {
            size_t at = 0;
            while (ok) {
                char *line_end = (char *)memchr(body + at, '\n', blen - at);
                if (!line_end) {
                    ok = false;
                    break;
                }
                unsigned long size = strtoul((char *)body + at, NULL, 16);
                at = (size_t)((uint8_t *)line_end - body) + 1;
                if (!size) break;
                if (size > blen - at || res.n + size > max) {
                    ok = false;
                    break;
                }
                ok = netbuf_put(&res, body + at, size);
                at += size + 2;
                if (at > blen) ok = false;
            }
        } else {
            bool sized = header_value(headers, "Content-Length", val, sizeof(val));
            unsigned long long len = sized ? strtoull(val, NULL, 10) : blen;
            if (len > blen || len > max || (cut && !sized)) ok = false;
            else ok = netbuf_put(&res, body, (size_t)len);
        }
        free(raw.p);
        if (!ok || !res.n) {
            free(res.p);
            snprintf(err, errn, "The answer from %s is cut short or too large.", host);
            return false;
        }
        *out = res.p;
        *n = res.n;
        return true;
    }
    snprintf(err, errn, "Too many redirects from %s.", url);
    return false;
}

bool plat_keyboard(const char *guide, const char *initial, char *out, size_t outn) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
    swkbdConfigMakePresetDefault(&kbd);
    if (guide) swkbdConfigSetGuideText(&kbd, guide);
    if (initial) swkbdConfigSetInitialText(&kbd, initial);
    swkbdConfigSetStringLenMax(&kbd, outn > 128 ? 127 : (u32)outn - 1);
    Result rc = swkbdShow(&kbd, out, outn);
    swkbdClose(&kbd);
    return R_SUCCEEDED(rc) && out[0];
}
