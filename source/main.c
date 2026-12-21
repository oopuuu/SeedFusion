// SPDX-License-Identifier: GPL-2.0-only
/*
 * SeedMTP - MTP server with a built-in SeedSwap converter.
 *
 * Copy a game into one of the two delivery storages in Explorer:
 *   1 转换至SD      -> converted into the SeedSwap library
 *   2 安装到SD      -> converted, then installed to the SD card home menu
 *   3 安装至机身    -> converted, then installed to the console home menu
 * The work starts on its own once the copy has gone quiet; the source file is
 * removed afterwards, so SeedSwap finds a ready game and nothing else to do.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <switch.h>

#include "aoc.h"
#include "compat_game.h"
#include "convert.h"
#include "dlc_game.h"
#include "gfx.h"
#include "home.h"
#include "home_prebuild.h"
#include "hosts.h"
#include "model.h"
#include "mtpbridge.h"
#include "nup.h"
#include "nupkg.h"
#include "platform.h"
#include "stage.h"
#include "streamsrc.h"
#include "usbmsc.h"
#include "util.h"
#include "ui.h"

#define INBOX_CONVERT      "/switch/seedswap/inbox/convert"
#define INBOX_INSTALL_SD   "/switch/seedswap/inbox/install-sd"
#define INBOX_INSTALL_NAND "/switch/seedswap/inbox/install-nand"

#define C_BG_TOP HEX(0x171a23)
#define C_BG HEX(0x101218)
#define C_PANEL RGBA(255, 255, 255, 10)
#define C_PANEL2 RGBA(255, 255, 255, 18)
#define C_LINE HEX(0x3a3e40)
#define C_ACCENT HEX(0x3ddc97)
#define C_ACCENT_DK HEX(0x0b2a1d)
#define C_GOOD HEX(0x3ddc97)
#define C_BAD HEX(0xff7a7a)
#define C_WARN HEX(0xffc857)
#define C_TEXT HEX(0xe8ecef)
#define C_DIM HEX(0x9aa3a8)

typedef enum { ACT_CONVERT, ACT_INSTALL_SD, ACT_INSTALL_NAND } Action;

/* One delivery storage: it converts into the SeedSwap library. The old
 * "install to SD" storage is gone with the whole install route. */
#define DRIVES 1

static const char *DIRS[DRIVES] = {INBOX_CONVERT};
static const char *DIR_NAMES[DRIVES] = {"转换至SD"};
static const Action ACTS[DRIVES] = {ACT_CONVERT};

static Library L;
static char KEYS[SS_PATH_MAX + 24];
static char LOGS[9][240];
static int LOG_N;
static float PROG = -1;
static char PROG_TEXT[160] = "";
static char HEAD[200] = "";
static int PENDING[DRIVES];
static bool WORKING;
/* Set when the B button (or the applet closing) breaks a conversion, so the
 * inbox pass knows this was a stop and not a broken file. */
static volatile bool STOP_REQ;
/* Bytes the PC has already written into a plain delivery storage. Without this
 * a copy into "2 安装到SD" showed nothing at all: that storage is a normal
 * folder, so no stream progress was ever published for it. */
static char CP_NAME[200];
static unsigned long long CP_DONE, CP_TOTAL;
static bool CP_LIVE;

static int pending_total(void);

static void logline(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logline(const char *fmt, ...) {
    if (LOG_N == (int)(sizeof(LOGS) / sizeof(*LOGS))) {
        memmove(LOGS[0], LOGS[1], sizeof(LOGS) - sizeof(LOGS[0]));
        LOG_N--;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(LOGS[LOG_N], sizeof(LOGS[0]), fmt, ap);
    va_end(ap);
    app_log("%s", LOGS[LOG_N]);
    LOG_N++;
}

/* ---- run log: /switch/seedmtp-log.txt --------------------------------
 * Written by a thread of its own, with a flush and close on every line, so a
 * lock-up still leaves the last thing that happened on the card. */

#define RUNLOG "/switch/seedmtp-log.txt"

static Mutex g_runlog_mutex;
static volatile int MARK_ID;
static const char *volatile MARK_TEXT = "boot";

/* Called from the MTP thread too: this only touches two words of memory. */
void seedmtp_mark(const char *what) {
    MARK_TEXT = what;
    MARK_ID = MARK_ID + 1;
}

static void runlog(const char *s) {
    bool dir = false;
    int64_t size = 0;
    if (vfs_stat(VFS_SD, RUNLOG, &dir, &size) != 0) {
        if (vfs_create(VFS_SD, RUNLOG, 0) != 0) return;
        size = 0;
    }
    VfsFile *f = vfs_open(VFS_SD, RUNLOG, true);
    if (!f) return;
    vfs_write(f, size, s, strlen(s));
    vfs_flush(f);
    vfs_close(f);
}

/* Same message, but also kept in the run log: failure reasons must survive on
 * the card, not only on the screen. */
static void logfile(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logfile(const char *fmt, ...) {
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    char line[460];
    snprintf(line, sizeof(line), "NOTE %s\n", buf);
    mutexLock(&g_runlog_mutex);
    runlog(line);
    mutexUnlock(&g_runlog_mutex);
}

/* Public face of the run log: features outside this file (the USB move) put
 * their failure reasons here, because the card log the user never copies is not
 * enough to work out what went wrong. */
void seedmtp_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void seedmtp_note(const char *fmt, ...) {
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    logfile("%s", buf);
}

/* HEN's own account of the drive (/kaihen/layeredfs/usb-status.txt): how many
 * MiB a game got off it and how fast. HEN rewrites that file to "USB: not used"
 * as soon as another program takes usb:hs, which mounting MTP or opening the
 * drive page does, so it is copied into the run log at start, before either. */
static void snapshot_hen_usb_status(void) {
    static const char FROM[] = "/kaihen/layeredfs/usb-status.txt";
    bool dir = false;
    int64_t size = 0;
    if (vfs_stat(VFS_SD, FROM, &dir, &size) != 0 || dir || size <= 0 || size > 4096) return;
    static char text[4097];
    VfsFile *f = vfs_open(VFS_SD, FROM, false);
    if (!f) return;
    size_t got = 0;
    const int rd = vfs_read(f, 0, text, (size_t)size, &got);
    vfs_close(f);
    if (rd != 0 || !got || got > 4096) return;
    text[got] = 0;
    for (size_t i = 0; i < got; i++)
        if (text[i] == '\n' || text[i] == '\r') text[i] = ' ';
    seedmtp_note("HEN 上次从U盘读盘：%s", text);
}

static void runlog_thread(void *arg) {
    (void)arg;
    char line[300];
    snprintf(line, sizeof(line), "== SeedFusion %s ==\n", APP_VERSION);
    runlog(line);

    int last = -1;
    int tick = 0;
    char last_text[200] = "";
    for (;;) {
        const int id = MARK_ID;
        if (id != last) {
            last = id;
            const char *t = MARK_TEXT ? MARK_TEXT : "?";
            /* Repeats of the same step (the per-frame redraw mark) are dropped so
             * the log stays readable and the interesting lines survive longer. */
            if (strcmp(t, last_text) != 0) {
                snprintf(last_text, sizeof(last_text), "%s", t);
                mutexLock(&g_runlog_mutex);
                snprintf(line, sizeof(line), "MARK %s\n", t);
                runlog(line);
                mutexUnlock(&g_runlog_mutex);
            }
        }
        if (++tick % 8 == 0) {
            mutexLock(&g_runlog_mutex);
            StreamSrc *st = seedmtp_stream_active();
            if (st) {
                snprintf(line, sizeof(line),
                         "ALIVE %llu s  writes=%u  pend=%d  %s=%llu MB  收=%llu/%llu MB  读到=%llu MB  卡剩=%lld MB\n",
                         (unsigned long long)(plat_ms() / 1000), seedmtp_writes(), pending_total(),
                         stream_is_spill(st) ? "分块" : "buf",
                         (unsigned long long)((stream_is_spill(st) ? 256ull << 20 : stream_pool_size()) >> 20),
                         (unsigned long long)(stream_written(st) >> 20),
                         (unsigned long long)(stream_size(st) >> 20),
                         (unsigned long long)(stream_read_pos(st) >> 20),
                         (long long)(vfs_free_space(VFS_SD) >> 20));
            } else {
                snprintf(line, sizeof(line), "ALIVE %llu s  writes=%u  pend=%d  mtp=%d  buf=%llu MB\n",
                         (unsigned long long)(plat_ms() / 1000), seedmtp_writes(),
                         pending_total(), seedmtp_ready(),
                         (unsigned long long)(stream_pool_size() >> 20));
            }
            runlog(line);
            mutexUnlock(&g_runlog_mutex);
        }
        svcSleepThread(250000000ull);
    }
}

/* The MTP side cannot print, so it reports through here. No file I/O: this runs
 * on the USB thread while the screen thread may be using the card. */
void seedmtp_ui_note(const char *fmt, ...) {
    if (LOG_N == (int)(sizeof(LOGS) / sizeof(*LOGS))) {
        memmove(LOGS[0], LOGS[1], sizeof(LOGS) - sizeof(LOGS[0]));
        LOG_N--;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(LOGS[LOG_N], sizeof(LOGS[0]), fmt, ap);
    va_end(ap);
    LOG_N++;
}

static void find_keys(void) {
    char own[SS_PATH_MAX + 24];
    snprintf(own, sizeof(own), "%s/prod.keys", SS_ROOT);
    const char *cands[2] = {"/switch/prod.keys", own};
    KEYS[0] = 0;
    for (int i = 0; i < 2; i++) {
        bool dir;
        if (vfs_stat(VFS_SD, cands[i], &dir, NULL) == 0 && !dir) {
            snprintf(KEYS, sizeof(KEYS), "%s", cands[i]);
            return;
        }
    }
}

static int game_by_title(uint64_t id) {
    for (int i = 0; i < L.count; i++)
        if (!L.games[i].builtin && L.games[i].title_id == id) return i;
    if ((id >> 56) == 0x04) {
        const uint64_t base = id & ~0xFFFull;
        for (int i = 0; i < L.count; i++)
            if (!L.games[i].builtin && L.games[i].title_id && (L.games[i].title_id & ~0xFFFull) == base) return i;
    }
    return -1;
}

static bool is_skipped(const char *name);
static char SKIP_NAMES[32][96];
static int SKIP_COUNT;
static int SCAN_DIRS;

static int count_inbox(int which) {
    VfsEntry *e = NULL;
    int n = 0;
    int count = 0;
    if (vfs_list(VFS_SD, DIRS[which], &e, &n) == 0 && e) {
        for (int i = 0; i < n; i++)
            if (e[i].name[0] != '.' && strcmp(e[i].name, "System Volume Information") != 0 &&
                !e[i].is_dir && e[i].size > 0 && !is_skipped(e[i].name))
                count++;
    }
    free(e);
    return count;
}

/* An empty file in the inbox is never a dump: it is what an interrupted MTP
 * copy leaves behind. Left alone it would be retried forever, so drop it. */
static void __attribute__((unused)) drop_empty_stubs(void) {
    for (int d = 0; d < DRIVES; d++) {
        VfsEntry *e = NULL;
        int n = 0;
        if (vfs_list(VFS_SD, DIRS[d], &e, &n) != 0 || !e) {
            free(e);
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (e[i].is_dir || e[i].size != 0) continue;
            if (e[i].name[0] == '.') continue;
            char path[SS_PATH_MAX * 2];
            snprintf(path, sizeof(path), "%s/%s", DIRS[d], e[i].name);
            if (vfs_delete(VFS_SD, path) == 0) logline("清掉上次没收完的空文件：%s", e[i].name);
        }
        free(e);
    }
}

static void count_all(void) {
    for (int i = 0; i < DRIVES; i++) PENDING[i] = count_inbox(i);
}

static int pending_total(void) {
    int n = 0;
    for (int i = 0; i < DRIVES; i++) n += PENDING[i];
    return n;
}

static void bytes_text(unsigned long long v, char *out, size_t n) {
    const double gb = (double)(1ull << 30), mb = (double)(1ull << 20);
    if ((double)v >= gb) snprintf(out, n, "%.2f GB", (double)v / gb);
    else if ((double)v >= mb) snprintf(out, n, "%.0f MB", (double)v / mb);
    else snprintf(out, n, "%.0f KB", (double)v / 1024.0);
}

/* Biggest package waiting in either inbox, plus which inbox it sits in. Listed
 * at most once a second: the screen asks for it every frame and the card is not
 * free to be scanned that often. */
static unsigned long long PACK_SIZE;
static bool PACK_STREAM;
static uint64_t PACK_AT;

static void refresh_pack(void) {
    const uint64_t now = plat_ms();
    if (PACK_AT && now >= PACK_AT && now - PACK_AT < 1000) return;
    PACK_AT = now ? now : 1;
    unsigned long long best = 0;
    int pick = -1;
    for (int d = 0; d < DRIVES; d++) {
        VfsEntry *e = NULL;
        int n = 0;
        if (vfs_list(VFS_SD, DIRS[d], &e, &n) == 0 && e) {
            for (int i = 0; i < n; i++) {
                if (e[i].is_dir || e[i].size <= 0) continue;
                if (e[i].name[0] == '.' || strcmp(e[i].name, "System Volume Information") == 0) continue;
                if (is_skipped(e[i].name)) continue;
                if ((unsigned long long)e[i].size > best) {
                    best = (unsigned long long)e[i].size;
                    pick = d;
                    PACK_STREAM = nup_is_name(e[i].name);
                }
            }
        }
        free(e);
    }
    if (pick < 0) PACK_STREAM = false;
    PACK_SIZE = best;
}

static void draw_frame(void) {
    gfx_clear_gradient(C_BG_TOP, C_BG);

    gfx_text(FONT_TITLE, 48, 34, C_TEXT, "SeedFusion " APP_VERSION);
    gfx_text(FONT_SMALL, 48, 34 + gfx_line_height(FONT_TITLE) + 4, C_DIM,
             "边拷边转 · 源包不占卡的空间");

    /* MTP state */
    Rect card = {48, 118, SCREEN_W - 96, 74};
    gfx_round(card, 14, C_PANEL);
    const int connected = seedmtp_connected();
    const int ready = seedmtp_ready();
    gfx_circle(72, 118 + 37, 7, !ready ? C_BAD : connected ? C_GOOD : C_WARN);
    char line[220];
    struct StreamSrc *live = seedmtp_stream_active();
    if (!ready) snprintf(line, sizeof(line), "MTP 未挂载：到「MTP」页按 A 挂载");
    else if (live) {
        const unsigned long long got = (unsigned long long)stream_written(live);
        const unsigned long long tot = (unsigned long long)stream_size(live);
        if (tot)
            snprintf(line, sizeof(line), "已连接 · 接收 %s  %llu MB / %llu MB",
                     seedmtp_stream_name(), got >> 20, tot >> 20);
        else
            snprintf(line, sizeof(line), "已连接 · 接收 %s  %llu MB",
                     seedmtp_stream_name(), got >> 20);
    } else if (connected)
        snprintf(line, sizeof(line), "已连接电脑 · 等文件：拖进“转换至SD”盘");
    else snprintf(line, sizeof(line), "MTP 已就绪 · 插上 USB 线，会看到 microSD 卡和投递盘");
    gfx_text(FONT_BODY, 92, 118 + 14, ready ? C_TEXT : C_BAD, line);
    gfx_text(FONT_SMALL, 92, 118 + 14 + gfx_line_height(FONT_BODY) + 6, C_DIM,
             "转换至SD：收完自动转进库，源包不占卡上空间");

    /* Room line: how big the waiting package is, what the card really has left
     * and what the job will actually consume. Without it a refused run only
     * reported "not enough space" after the fact, with no numbers to check. */
    refresh_pack();
    {
        char pkg[32], need[32], fr[32];
        const int64_t freeb = plat_real_free_space();
        const char *enough = "";
        if (freeb > 0) { bytes_text((unsigned long long)freeb, fr, sizeof(fr)); }
        else fr[0] = 0;
        if (PACK_SIZE) {
            /* A .nup is consumed as it is converted (the package grows while the
             * source shrinks), so it only ever needs its own size plus the small
             * HOME package. .nsp/.xci are staged first and go through twice.
             * The streaming slack used to be 512 MB, which flagged "不够" for a
             * 8.65 GB package on 8.99 GB free even though the run fitted. */
            const unsigned long long needb =
                PACK_STREAM ? PACK_SIZE + (128ull << 20) : PACK_SIZE * 2 + (512ull << 20);
            bytes_text(PACK_SIZE, pkg, sizeof(pkg));
            bytes_text(needb, need, sizeof(need));
            if (fr[0]) {
                enough = freeb >= (int64_t)needb ? "（够）" : "（不够）";
                snprintf(line, sizeof(line), "包 %s · 卡上剩 %s · 要 %s%s", pkg, fr, need, enough);
            } else snprintf(line, sizeof(line), "包 %s · 要 %s", pkg, need);
            gfx_text(FONT_SMALL, 92, 198, fr[0] && freeb < (int64_t)needb ? C_BAD : C_DIM, line);
        } else if (fr[0]) {
            snprintf(line, sizeof(line), "卡上剩 %s", fr);
            gfx_text(FONT_SMALL, 92, 198, C_DIM, line);
        }
    }

    /* progress */
    const int py = 236;
    /* Explorer does not always announce the size up front, so a transfer with
     * bytes but no total still counts as copying while it is busy. */
    const bool copying = CP_LIVE && (CP_DONE > 0 || CP_TOTAL > 0);
    if (WORKING) {
        Rect bar = {48, py, SCREEN_W - 96, 12};
        gfx_round(bar, 6, C_PANEL2);
        float f = PROG < 0 ? 0.02f : PROG;
        if (f > 1.f) f = 1.f;
        if (f > 0.005f) {
            Rect fill = {48, py, (int)((SCREEN_W - 96) * f), 12};
            gfx_round(fill, 6, C_ACCENT);
        }
        gfx_text(FONT_BODY, 48, py + 24, C_TEXT, HEAD[0] ? HEAD : "正在处理…");
        gfx_text(FONT_SMALL, 48, py + 24 + gfx_line_height(FONT_BODY) + 4, C_DIM, PROG_TEXT);
        /* Right end of the title row: on the bar itself the hint sat on top of
         * the green fill and was hard to read. */
        gfx_text(FONT_SMALL, SCREEN_W - 48 - gfx_text_width(FONT_SMALL, "按 B 停止"),
                 py + 24 + (gfx_line_height(FONT_BODY) - gfx_line_height(FONT_SMALL)) / 2,
                 C_WARN, "按 B 停止");
    } else if (copying) {
        /* A plain storage gets no stream progress, so the bytes the PC has
         * written are shown instead: without this a copy into "2 安装到SD" sat
         * on a still screen for however long the game took to arrive. */
        char got[32], tot[32];
        bytes_text(CP_DONE, got, sizeof(got));
        bytes_text(CP_TOTAL, tot, sizeof(tot));
        Rect bar = {48, py, SCREEN_W - 96, 12};
        gfx_round(bar, 6, C_PANEL2);
        if (CP_TOTAL > 0) {
            float f = (float)((double)CP_DONE / (double)CP_TOTAL);
            if (f > 1.f) f = 1.f;
            if (f > 0.005f) {
                Rect fill = {48, py, (int)((SCREEN_W - 96) * f), 12};
                gfx_round(fill, 6, C_ACCENT);
            }
        }
        snprintf(line, sizeof(line), "正在接收 %s（拷贝中）", CP_NAME[0] ? CP_NAME : "文件");
        gfx_text(FONT_BODY, 48, py + 24, C_TEXT, line);
        if (CP_TOTAL > 0) snprintf(line, sizeof(line), "已收 %s / %s   收完自动开始", got, tot);
        else snprintf(line, sizeof(line), "已收 %s   收完自动开始", got);
        gfx_text(FONT_SMALL, 48, py + 24 + gfx_line_height(FONT_BODY) + 4, C_DIM, line);
    } else if (pending_total() == 0) {
        if (SKIP_COUNT > 0) {
            snprintf(line, sizeof(line), "已改名 %d 个：%s", SKIP_COUNT, SKIP_NAMES[0]);
            gfx_text(FONT_BODY, 48, py + 8, C_GOOD, line);
            gfx_text(FONT_SMALL, 48, py + 8 + gfx_line_height(FONT_BODY) + 4, C_DIM,
                     "电脑上能看到它们了；本次不自动转，退出后用 SeedSwap 安装或自己删");
        } else {
            gfx_text(FONT_BODY, 48, py + 8, C_DIM, "收件箱是空的。把游戏拖进“转换至SD”盘即可。");
        }
    } else {
        gfx_text(FONT_BODY, 48, py + 8, C_ACCENT, "发现待处理文件，拷完后会自动开始");
    }

    /* log */
    int ly = py + 96;
    gfx_text(FONT_SMALL, 48, ly, C_DIM, "日志");
    /* The same mark the log file gets, next to the log heading: a photo of a
     * frozen screen still says exactly which step the app was on. */
    if (MARK_TEXT) {
        snprintf(line, sizeof(line), "最后一步：%s", MARK_TEXT);
        gfx_text_ellipsis(FONT_SMALL, 100, ly, SCREEN_W - 148, C_DIM, line);
    }
    ly += gfx_line_height(FONT_SMALL) + 4;
    const int shown = LOG_N < 8 ? LOG_N : 8;
    for (int i = 0; i < shown; i++) {
        const char *s = LOGS[LOG_N - shown + i];
        Color c = (strstr(s, "失败") || strstr(s, "未能")) ? C_BAD : C_TEXT;
        gfx_text_ellipsis(FONT_SMALL, 48, ly, SCREEN_W - 96, c, s);
        ly += gfx_line_height(FONT_SMALL) + 2;
    }

    gfx_text(FONT_SMALL, 48, SCREEN_H - 46, C_DIM,
             "减号键 卡上文件管理（浏览/复制/移动/删除）    + 退出");
    if (!KEYS[0]) gfx_text(FONT_SMALL, 560, SCREEN_H - 46, C_WARN, "未找到 prod.keys，转换和安装都会失败");
}

static void redraw(void) {
    Canvas *c = plat_frame_begin();
    gfx_begin(c);
    draw_frame();
    plat_frame_end();
}

static bool ui_progress(float frac, const char *text) {
    PROG = frac;
    snprintf(PROG_TEXT, sizeof(PROG_TEXT), "%s", text ? text : "");
    if (text && text[0]) {
        /* Also feeds the run log, so a lock-up inside the conversion still says
         * which file and how far it had got. */
        static char cmark[160];
        snprintf(cmark, sizeof(cmark), "转换中：%s", text);
        seedmtp_mark(cmark);
    }
    redraw();
    plat_keep_awake(true);
    if (plat_poll_stop()) {
        /* Remembered: the inbox pass has to treat this as "the user stopped
         * me", not as a broken file it should hand straight back to the
         * converter. */
        STOP_REQ = true;
        return false;
    }
    return true;
}

/* Converts every program of one dump into the SeedSwap library. */
static bool convert_dump(const char *path, uint64_t *app_id_out, int64_t *version_out, char *err, size_t errn) {
    ConvertPlan plan;
    memset(&plan, 0, sizeof(plan));
    seedmtp_mark("转换：读包里的计划");
    if (!convert_plan(&L, path, NULL, KEYS, &plan, err, errn)) return false;
    { static char cm[96]; snprintf(cm, sizeof(cm), "转换：计划有 %d 项", plan.count); seedmtp_mark(cm); }

    int done = 0;
    int64_t code = 0;
    for (int i = 0; i < plan.count; i++) {
        const char *why = convert_blocker(&L, &plan, i, false);
        if (why) {
            logline("跳过 %s：%s", plan.programs[i].name, why);
            logfile("跳过 %s：%s", plan.programs[i].name, why);
            continue;
        }
        ConvertResult res;
        memset(&res, 0, sizeof(res));
        snprintf(HEAD, sizeof(HEAD), "正在转换 %s", plan.programs[i].name);
        { static char cm[128]; snprintf(cm, sizeof(cm), "转换：第 %d/%d 项", i + 1, plan.count); seedmtp_mark(cm); }
        if (!convert_run(&L, &plan, i, false, KEYS, ui_progress, &res, err, errn)) return false;
        logline("已转换 %s %s", res.name[0] ? res.name : plan.programs[i].name, res.version);
        code = res.version_code;
        done++;
    }
    lib_load(&L);
    if (app_id_out) *app_id_out = plan.app_id;
    if (version_out) *version_out = code;
    if (!done) snprintf(err, errn, "没有可转换的内容");
    return done > 0;
}

/* Converts a package into the library for an install run, but skips what the
 * library already holds at the same version: a game already converted does not
 * need its gigabytes copied again just to get a home menu entry. */
static bool install_convert_library(const char *path, const char *brief, char *err, size_t errn) {
    ConvertPlan plan;
    memset(&plan, 0, sizeof(plan));
    if (!convert_plan(&L, path, NULL, KEYS, &plan, err, errn)) return false;

    int done = 0, same = 0;
    snprintf(HEAD, sizeof(HEAD), "正在转换 %s", plan.count > 0 ? plan.programs[0].name : brief);
    for (int i = 0; i < plan.count; i++) {
        const ConvertProgram *cp = &plan.programs[i];
        const char *why = convert_blocker(&L, &plan, i, false);
        if (why) {
            logline("跳过 %s：%s", cp->name, why);
            logfile("跳过 %s：%s", cp->name, why);
            continue;
        }
        if (cp->library >= 0 && cp->relation == VER_SAME) {
            logline("库里已是同一版本，跳过转换：%s", cp->name);
            same++;
            continue;
        }
        ConvertResult res;
        memset(&res, 0, sizeof(res));
        { static char cm[128]; snprintf(cm, sizeof(cm), "转换：第 %d/%d 项", i + 1, plan.count); seedmtp_mark(cm); }
        if (!convert_run(&L, &plan, i, false, KEYS, ui_progress, &res, err, errn)) return false;
        logline("已转换 %s %s", res.name[0] ? res.name : cp->name, res.version);
        done++;
    }
    lib_load(&L);
    if (!done && !same) {
        snprintf(err, errn, "没有可转换的内容");
        return false;
    }
    return true;
}

/* Puts the game on the home menu.
 *
 * A .nup holds the game's files, not a package HOME could install, so SeedSwap
 * builds a small package out of it first (code, control data, a placeholder
 * romfs) and lets the real files stay in the library copy. That step was
 * missing here, so "2 安装到SD" converted the whole game and then failed with
 * "A .nup holds the game's files…", and because the file stayed in the inbox the
 * whole thing started over by itself.
 *
 * An .nsp that goes to the console storage is installed straight from the dump,
 * so the SD card never holds a second copy of the game. */
/* The converter names its two destinations in English; our own lines are read
 * next to Chinese ones, so say it in Chinese. */
static const char *where_cn(HomeWhere w) { return w == HOME_NAND ? "机身" : "SD 主页"; }

static void home_facts(const HomeInstall *out, const HomeTarget *t) {
    const char *files = t->files == HOME_FILES_LIBRARY ? "library"
                        : t->files == HOME_FILES_STUB ? "stub" : "dump";
    HostSet hs;
    memset(&hs, 0, sizeof(hs));
    hosts_load(&hs);
    const int hi = hosts_find(&hs, out->app_id & ~0xfffull);
    const char *host = hi >= 0 ? hs.list[hi].name : "none";
    if (hi >= 0) {
        const Host *h = &hs.list[hi];
        logline("HOME：%016llx v%u 装在%s 宿主=%s", (unsigned long long)out->app_id, out->version, where_cn(out->where),
                host);
        logfile("HOME facts: %016llx v%u (%s) where=%s files=%s%s files_sd=%d complete=%d host=%s(%016llx) npdm=%d "
                "overlay=%d klfs=%d note=%s",
                (unsigned long long)out->app_id, out->version, out->display_version, where_cn(out->where), files,
                t->stub_package ? "+stub" : "", out->files_sd ? 1 : 0, out->complete ? 1 : 0, h->name,
                (unsigned long long)h->id, h->npdm ? 1 : 0, h->overlay_present ? 1 : 0, h->klfs ? 1 : 0, hs.note);
    } else {
        logline("HOME：%016llx v%u 装在%s 宿主=无", (unsigned long long)out->app_id, out->version, where_cn(out->where));
        logfile("HOME facts: %016llx v%u (%s) where=%s files=%s%s files_sd=%d complete=%d host=none klfs=%d note=%s",
                (unsigned long long)out->app_id, out->version, out->display_version, where_cn(out->where), files,
                t->stub_package ? "+stub" : "", out->files_sd ? 1 : 0, out->complete ? 1 : 0, hs.klfs_on ? 1 : 0, hs.note);
    }
}

/* A game that was updated in the past keeps a "newest version" record on the
 * console, and HOME then asks for that update even when the install is fine.
 * Bringing the record down to the version just installed is what SeedSwap's
 * "hide updates" switch does; doing it here means the two entry points behave
 * the same. */
static void settle_update_prompt(const HomeInstall *out) {
    char e[300] = "";
    if (home_hide_update(out->app_id, out->version, e, sizeof(e))) {
        logline("更新记录已按 v%u 收敛", out->version);
        logfile("HOME facts: update record at v%u", out->version);
    } else {
        logline("更新记录没能收敛：%s", e);
        logfile("HOME facts: update record failed: %s", e);
    }
}

static int main_nup_read(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) != 0 || got != n;
}

typedef struct {
    const uint8_t *hdr;
    uint64_t tail_at;
    const uint8_t *tail;
    size_t tail_size;
    uint64_t total;
} MainMemRomfsCtx;

static int main_mem_romfs_read(void *user, uint64_t off, void *buf, size_t n) {
    const MainMemRomfsCtx *c = (const MainMemRomfsCtx *)user;
    if (!c || off + n > c->total) return -1;
    if (off + n <= 0x50) {
        memcpy(buf, c->hdr + off, n);
        return 0;
    }
    if (off >= c->tail_at && off + n <= c->tail_at + c->tail_size) {
        memcpy(buf, c->tail + (off - c->tail_at), n);
        return 0;
    }
    return -1;
}

typedef struct {
    HomePrebuild *pb;
    const uint8_t *new_hdr;
} MainHeaderReplaceCtx;

static int main_header_replace_sink(void *user, uint64_t off, const void *buf, size_t n) {
    MainHeaderReplaceCtx *c = (MainHeaderReplaceCtx *)user;
    if (off < 0x50) {
        size_t h = (size_t)(0x50 - off);
        if (h > n) h = n;
        if (home_prebuild_write(c->pb, off, c->new_hdr + off, h)) return -1;
        if (n > h && home_prebuild_write(c->pb, off + h, (const uint8_t *)buf + h, n - h)) return -1;
        return 0;
    }
    return home_prebuild_write(c->pb, off, buf, n);
}

static int main_prebuild_romfs_sink(void *user, uint64_t off, const void *buf, size_t n) {
    return home_prebuild_write(user, off, buf, n);
}

static bool main_nand_copy_cb(void *user, uint64_t done, uint64_t total) {
    (void)user;
    char txt[128];
    snprintf(txt, sizeof(txt), "直装至机身内存 (%.2f / %.2f GB)", (double)done / 1e9, (double)total / 1e9);
    return ui_progress(total ? (float)((double)done / (double)total) * 0.85f : -1.0f, txt);
}

static bool install_nup_direct_nand(const char *path, HomeInstall *out, char *err, size_t errn) {
    int64_t nand_free = -1;
    if (!home_where_ready(HOME_NAND, &nand_free, err, errn)) return false;

    convert_set_dst(VFS_SD);
    ConvertPlan plan;
    memset(&plan, 0, sizeof(plan));
    if (!convert_plan(&L, path, NULL, KEYS, &plan, err, errn)) return false;

    int64_t sd_free = vfs_free_space(VFS_SD);
    uint64_t sd_need = STAGE_EXEFS_PAD + (64ull << 20);
    if (sd_free >= 0 && (uint64_t)sd_free < sd_need) {
        snprintf(err, errn, "SD 卡需要约 %.0f MB 临时空间，当前仅剩 %.0f MB。",
                 (double)sd_need / 1e6, (double)sd_free / 1e6);
        return false;
    }

    char gdir[SS_PATH_MAX + 32], exefs[SS_PATH_MAX + 64], romfs_unused[SS_PATH_MAX + 64];
    snprintf(gdir, sizeof(gdir), "%s/%016llx", GAMES_DIR, (unsigned long long)plan.programs[0].program_id);
    bool gdir_existed = vfs_stat(VFS_SD, gdir, NULL, NULL) == 0;
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", gdir);
    snprintf(romfs_unused, sizeof(romfs_unused), "%s/romfs.bin", gdir);

    ConvertResult cres;
    memset(&cres, 0, sizeof(cres));
    if (!convert_run_exefs_only(&L, &plan, 0, false, KEYS, ui_progress, &cres, err, errn)) {
        if (!gdir_existed && vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, gdir);
        return false;
    }

    VfsFile *nf = vfs_open(VFS_SD, path, false);
    Nup *nup = nf ? nup_open(main_nup_read, nf, (uint64_t)vfs_size(nf), err, errn) : NULL;
    if (!nup) {
        if (nf) vfs_close(nf);
        if (!err[0]) snprintf(err, errn, "Could not open .nup file.");
        if (!gdir_existed && vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, gdir);
        return false;
    }

    const NupTitle *nt = nup_newest(nup);
    int addon_count = nup_addon_count(nup);
    uint64_t final_romfs_size = plan.programs[0].romfs_size;

    const NupTitle **addon_t = NULL;
    int *addon_idx = NULL;
    RomfsNewFile *aoc_files = NULL;
    uint8_t base_hdr[0x50] = {0};
    uint64_t base_tail_at = 0, base_total = 0;
    uint8_t *base_tail = NULL;
    size_t base_tail_size = 0;
    RomfsPlan rplan;
    memset(&rplan, 0, sizeof(rplan));
    HomePrebuild *prebuild = NULL;
    char stub[SS_PATH_MAX + 100] = "";
    bool ok = false;

    if (addon_count > 0) {
        addon_t = calloc((size_t)addon_count, sizeof(*addon_t));
        addon_idx = calloc((size_t)addon_count, sizeof(*addon_idx));
        aoc_files = calloc((size_t)addon_count, sizeof(*aoc_files));
        char (*aoc_names)[16] = calloc((size_t)addon_count, 16);
        if (!addon_t || !addon_idx || !aoc_files || !aoc_names) {
            free(aoc_names);
            snprintf(err, errn, "Not enough memory for bundled add-on plan.");
            goto cleanup;
        }
        for (int i = 0; i < addon_count; i++) {
            const NupTitle *at = nup_addon(nup, i);
            uint64_t application = at ? (at->title_id & ~0xFFFull) - 0x1000 : 0;
            int idx = at ? (int)((int64_t)at->title_id - (int64_t)(application + 0x1000)) : -1;
            uint64_t asz = 0;
            if (!at || !dlc_for_game(application, plan.programs[0].program_id) || idx < 0 || idx > AOC_MAX_INDEX ||
                !nup_romfs_size(nup, at, &asz, err, errn)) {
                free(aoc_names);
                if (!err[0]) snprintf(err, errn, "Bundled add-on in .nup is invalid.");
                goto cleanup;
            }
            addon_t[i] = at;
            addon_idx[i] = idx;
            aoc_files[i].size = (size_t)asz;
        }
        for (int i = 1; i < addon_count; i++) {
            for (int j = i; j > 0 && addon_idx[j] < addon_idx[j - 1]; j--) {
                int ti = addon_idx[j]; addon_idx[j] = addon_idx[j - 1]; addon_idx[j - 1] = ti;
                const NupTitle *tt = addon_t[j]; addon_t[j] = addon_t[j - 1]; addon_t[j - 1] = tt;
                size_t ts = aoc_files[j].size; aoc_files[j].size = aoc_files[j - 1].size; aoc_files[j - 1].size = ts;
            }
        }
        for (int i = 0; i < addon_count; i++) {
            aoc_image_name(addon_idx[i], aoc_names[i]);
            aoc_files[i].name = aoc_names[i];
        }
        if (!dlc_patch_exefs_only(exefs, addon_idx, addon_count, ui_progress, err, errn) ||
            !nup_romfs_meta(nup, nt, base_hdr, &base_tail_at, &base_tail, &base_tail_size, &base_total, err, errn)) {
            free(aoc_names);
            goto cleanup;
        }
        MainMemRomfsCtx mctx = {base_hdr, base_tail_at, base_tail, base_tail_size, base_total};
        uint64_t append_at = (base_total + 15) & ~15ull;
        if (!romfs_plan(main_mem_romfs_read, &mctx, base_hdr, append_at, AOC_DIRECTORY, aoc_files, addon_count,
                        &rplan, err, errn)) {
            free(aoc_names);
            goto cleanup;
        }
        free(aoc_names);
        final_romfs_size = rplan.new_size;
    }

    int64_t exefs_sz = 0;
    if (vfs_stat(VFS_SD, exefs, NULL, &exefs_sz) != 0 || exefs_sz <= 0) {
        snprintf(err, errn, "Temporary exefs.nsp could not be read.");
        goto cleanup;
    }

    if (nand_free >= 0 && (uint64_t)nand_free < final_romfs_size + (uint64_t)exefs_sz + (128ull << 20)) {
        snprintf(err, errn, "机身内存空间不足：需要约 %.2f GB，剩余 %.2f GB。",
                 (double)(final_romfs_size + (uint64_t)exefs_sz) / 1e9, (double)nand_free / 1e9);
        goto cleanup;
    }

    prebuild = home_prebuild_start(HOME_NAND, plan.programs[0].program_id, final_romfs_size, (uint64_t)exefs_sz, err, errn);
    if (!prebuild) goto cleanup;

    uint8_t sha[32];
    bool wrote = false;
    if (addon_count == 0) {
        wrote = nup_romfs_write(nup, nt, main_prebuild_romfs_sink, prebuild, 0, sha, main_nand_copy_cb, NULL, err, errn);
    } else {
        MainHeaderReplaceCtx hctx = {prebuild, rplan.new_header};
        wrote = nup_romfs_write(nup, nt, main_header_replace_sink, &hctx, 0, sha, main_nand_copy_cb, NULL, err, errn);
        for (int i = 0; wrote && i < addon_count; i++) {
            wrote = nup_romfs_write(nup, addon_t[i], main_prebuild_romfs_sink, prebuild, rplan.file_offset[i],
                                    sha, main_nand_copy_cb, NULL, err, errn);
        }
        if (wrote && home_prebuild_write(prebuild, rplan.tail_at, rplan.tail, rplan.tail_size)) {
            snprintf(err, errn, "%s", home_prebuild_error(prebuild));
            wrote = false;
        }
    }
    if (!wrote || !home_prebuild_finish_data(prebuild, err, errn)) goto cleanup;

    nup_close(nup); nup = NULL;
    vfs_close(nf); nf = NULL;

    NupHomeStyle style;
    memset(&style, 0, sizeof(style));
    style.lookup_id = plan.programs[0].program_id & ~0xFFFull;
    style.program_content_id = home_prebuild_content_id(prebuild);
    if (!nupkg_build(path, &style, stub, sizeof(stub), ui_progress, err, errn)) goto cleanup;

    HomeTarget t;
    memset(&t, 0, sizeof(t));
    t.where = HOME_NAND;
    t.files = HOME_FILES_LIBRARY;
    t.exefs = exefs;
    t.romfs = romfs_unused;
    t.prebuild = prebuild;
    ok = home_install(stub, NULL, KEYS, &t, NULL, 0, ui_progress, out, err, errn);

cleanup:
    romfs_plan_free(&rplan);
    free(base_tail);
    free(aoc_files);
    free(addon_idx);
    free(addon_t);
    if (nup) nup_close(nup);
    if (nf) vfs_close(nf);
    if (prebuild) home_prebuild_destroy(prebuild, !ok);
    if (stub[0]) vfs_delete(VFS_SD, stub);
    if (!gdir_existed && vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, gdir);
    return ok;
}

static bool install_dump(const char *path, Action act, char *err, size_t errn) {
    HomeTarget t;
    memset(&t, 0, sizeof(t));
    t.where = act == ACT_INSTALL_NAND ? HOME_NAND : HOME_SD;

    HomeInstall out;
    memset(&out, 0, sizeof(out));

    const char *slash = strrchr(path, '/');
    const char *brief = slash ? slash + 1 : path;

    if (nup_is_name(path)) {
        if (t.where == HOME_NAND) {
            if (!install_nup_direct_nand(path, &out, err, errn)) return false;
            home_facts(&out, &t);
            settle_update_prompt(&out);
            logline("已直装 %s → 机身（不占 SD 双倍空间）", out.name[0] ? out.name : "游戏");
            lib_load(&L);
            return true;
        }
        if (t.where == HOME_SD) {
            /* The library copy is the game itself here, so it has to be able to
             * live on the SD card; the menu entry is only a few hundred MB. */
            int64_t free_bytes = -1;
            char why[300] = "";
            if (!home_where_ready(HOME_SD, &free_bytes, why, sizeof(why))) {
                logline("SD 主页不可用：%s（改装到机身）", why);
                t.where = HOME_NAND;
            }
        }

        if (!install_convert_library(path, brief, err, errn)) return false;

        snprintf(HEAD, sizeof(HEAD), "正在打包 %s", brief);
        NupHomeStyle style;
        memset(&style, 0, sizeof(style));
        char stub[SS_PATH_MAX + 100] = "";
        if (!nupkg_build(path, &style, stub, sizeof(stub), ui_progress, err, errn)) return false;

        t.files = HOME_FILES_DUMP;
        t.stub_package = true;
        snprintf(HEAD, sizeof(HEAD), "正在安装到%s", where_cn(t.where));
        const bool ok = home_install(stub, NULL, KEYS, &t, NULL, 0, ui_progress, &out, err, errn);
        if (stub[0]) vfs_delete(VFS_SD, stub);
        if (!ok) return false;
        home_facts(&out, &t);
        settle_update_prompt(&out);
        logline("已安装 %s → %s（文件留在库里）", out.name[0] ? out.name : "游戏", where_cn(out.where));
        lib_load(&L);
        return true;
    }

    ConvertPlan plan;
    memset(&plan, 0, sizeof(plan));
    char exefs[SS_PATH_MAX + 100], romfs[SS_PATH_MAX + 100];

    /* An .nsp for the console storage goes in from the dump itself. */
    if (act == ACT_INSTALL_NAND) {
        t.files = HOME_FILES_DUMP;
        logline("直装：备份直接装到机身，SD 上不留库副本");
    } else {
        if (!convert_plan(&L, path, NULL, KEYS, &plan, err, errn)) return false;

        snprintf(HEAD, sizeof(HEAD), "正在转换 %s", plan.count > 0 ? plan.programs[0].name : brief);
        for (int i = 0; i < plan.count; i++) {
            if (convert_blocker(&L, &plan, i, false)) continue;
            ConvertResult res;
            memset(&res, 0, sizeof(res));
            if (!convert_run(&L, &plan, i, false, KEYS, ui_progress, &res, err, errn)) return false;
        }
        lib_load(&L);

        const int gi = game_by_title(plan.app_id);
        if (gi < 0 || !lib_game_files(&L, gi, exefs, sizeof(exefs), romfs, sizeof(romfs))) {
            snprintf(err, errn, "游戏没有进入库中");
            return false;
        }
        t.files = HOME_FILES_LIBRARY;
        t.exefs = exefs;
        t.romfs = romfs;
    }

    snprintf(HEAD, sizeof(HEAD), "正在安装到%s", where_cn(t.where));
    if (!home_install(path, NULL, KEYS, &t, NULL, 0, ui_progress, &out, err, errn)) return false;
    home_facts(&out, &t);
    settle_update_prompt(&out);
    logline("已安装 %s → %s", out.name[0] ? out.name : "游戏", where_cn(out.where));
    lib_load(&L);
    return true;
}


/* A file is arriving through the convert storage: convert it while it lands, so
 * the dump itself never has to fit on the card. */
static void run_stream_job(void) {
    StreamSrc *ss = seedmtp_stream_active();
    if (!ss) return;
    /* Wait until the computer has told us how big the file is; before that the
     * converter would only see a 0-byte file and refuse it. */
    if (stream_size(ss) == 0) return;

    WORKING = true;
    PROG = -1;
    plat_keep_awake(true);

    /* A file name is not a path: pack names run well past 64 characters, and a
     * short buffer here silently shortened the name that the converter then
     * tried to open ("…[4.1.0].nu cannot be opened" for a real .nup). */
    char name[512];
    snprintf(name, sizeof(name), "%s", seedmtp_stream_name());
    char path[768];
    /* The stream is bound to the path the computer wrote to, so the converter
     * has to look there: a package dropped on the install storage lives in that
     * inbox, not in the convert one. */
    snprintf(path, sizeof(path), "%s/%s", INBOX_CONVERT, name);

    const bool spill = stream_is_spill(ss);
    logline(spill ? "分包转：%s" : "边拷边转：%s", name);
    snprintf(HEAD, sizeof(HEAD), spill ? "分包转 %s" : "边拷边转 %s", name);
    redraw();

    char err[400] = "";
    uint64_t app_id = 0;
    int64_t version_code = 0;
    const bool ok = convert_dump(path, &app_id, &version_code, err, sizeof(err));
    if (ok) {
        logline(spill ? "完成：%s（分块已清掉）" : "完成：%s（源包没有占过卡的空间）", name);
        logfile("完成：%s", name);
        {char gd[200]; char ip[260];
         if (convert_dst() == VFS_USB) snprintf(gd, sizeof(gd), "/games/%016llx", (unsigned long long)app_id);
         else snprintf(gd, sizeof(gd), "%s/%016llx", GAMES_DIR, (unsigned long long)app_id);
         snprintf(ip, sizeof(ip), "%s/game.ini", gd);
         int64_t ini_sz = 0; bool ini_dir = false;
         logfile("入库路径：%s（game.ini %s，%lld 字节）", gd, vfs_stat(convert_dst(), ip, &ini_dir, &ini_sz) == 0 ? "在" : "不在", (long long)ini_sz);
}
        /* 转完立刻重扫库列表，省得用户去按刷新（库内 Y 是删除）。 */
        ui_refresh_library();
    } else if (stream_failed(ss)) {
        logline("失败 %s：%s", name, stream_error(ss));
        logfile("失败 %s：%s", name, stream_error(ss));
    } else {
        logline("失败 %s：%s", name, err[0] ? err : stream_error(ss));
        logfile("失败 %s：%s", name, err[0] ? err : stream_error(ss));
    }

    seedmtp_stream_done();

    PROG = -1;
    PROG_TEXT[0] = 0;
    HEAD[0] = 0;
    count_all();
    WORKING = false;
    plat_keep_awake(false);
}

/* The U 盘 page hands over "usb:/name": the converter reads the package
 * straight off the drive through the VFS hook, so nothing is staged on the
 * card first and the drive only has to be mounted for the duration. */
static void run_usb_job(void) {
    const char *path = ui_usb_job();
    if (!path) return;
    char src[768];
    snprintf(src, sizeof(src), "%s", path);
    ui_usb_job_clear();

    const int dst = ui_usb_job_dst();
    const bool to_nand = dst == 2;
    const bool to_usb = dst == 1;
    convert_set_dst(to_usb ? VFS_USB : VFS_SD);

    WORKING = true;
    PROG = -1;
    plat_keep_awake(true);
    logline(to_nand ? "U盘直装：%s → 机身内存" : to_usb ? "U盘转：%s → 写回 U 盘" : "U盘转：%s → 写进卡", src);
    snprintf(HEAD, sizeof(HEAD),
             to_nand ? "正在从 U 盘直装至机身内存"
                     : to_usb ? "正在转换 U 盘上的包（直接写到 U 盘）" : "正在转换 U 盘上的包");
    redraw();

    char err[400] = "";
    uint64_t app_id = 0;
    int64_t version_code = 0;
    const bool ok = to_nand ? install_dump(src, ACT_INSTALL_NAND, err, sizeof(err))
                            : convert_dump(src, &app_id, &version_code, err, sizeof(err));
    convert_set_dst(VFS_SD);
    if (ok) {
        logline(to_nand ? "U盘直装完成：%s" : to_usb ? "U盘转完成：%s（游戏已写在盘上，库页 U 盘项可直接跑）" : "U盘转完成：%s", src);
        logfile("完成：%s", src);
        ui_refresh_library();
    } else {
        logline("%s %s：%s", to_nand ? "U盘直装失败" : "U盘转失败", src, err[0] ? err : usbmsc_error());
        logfile("失败 %s：%s", src, err[0] ? err : usbmsc_error());
    }

    PROG = -1;
    PROG_TEXT[0] = 0;
    HEAD[0] = 0;
    count_all();
    WORKING = false;
    plat_keep_awake(false);
}
/* The card-side tools cannot open a package whose name holds Chinese or
 * Japanese characters: it simply is not there for them. Such a file is given a
 * plain ASCII name (the 16-digit title id when the name carries one) as soon as
 * it shows up in an inbox, so it becomes visible and convertible again. */
static bool ascii_only(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p >= 0x80) return false;
    return true;
}

static void safe_name(const char *in, char *out, size_t n) {
    char ext[8] = "";
    const char *dot = strrchr(in, '.');
    if (dot && dot[1] && strlen(dot + 1) <= 5) {
        bool ascii = true;
        for (const char *p = dot + 1; *p; p++)
            if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e) ascii = false;
        if (ascii) snprintf(ext, sizeof(ext), "%s", dot);
    }

    char id[17] = "";
    for (const char *p = in; *p && !id[0]; p++) {
        int k = 0;
        while (k < 16) {
            const char c = p[k];
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) break;
            k++;
        }
        if (k == 16) {
            memcpy(id, p, 16);
            id[16] = 0;
        }
    }
    if (id[0]) {
        snprintf(out, n, "%s%s", id, ext);
        return;
    }

    const size_t stop = ext[0] ? (size_t)(dot - in) : strlen(in);
    char tmp[96];
    size_t k = 0;
    for (size_t i = 0; i < stop && k + 1 < sizeof(tmp); i++) {
        const unsigned char c = (unsigned char)in[i];
        if (c < 0x80 && (isalnum(c) || c == '-' || c == '_' || c == '.')) tmp[k++] = (char)c;
        else if (k && tmp[k - 1] != '-') tmp[k++] = '-';
    }
    while (k && (tmp[k - 1] == '-' || tmp[k - 1] == '.')) tmp[--k] = 0;
    tmp[k] = 0;
    if (!k) snprintf(out, n, "package%s", ext);
    else snprintf(out, n, "%s%s", tmp, ext);
}

/* Renames one entry in place. Returns true when the name on the card changed. */
static bool fix_odd_name(const char *dir, VfsEntry *e) {
    if (ascii_only(e->name)) return false;

    char safe[96];
    safe_name(e->name, safe, sizeof(safe));

    char from[SS_PATH_MAX * 2], to[SS_PATH_MAX * 2];
    snprintf(from, sizeof(from), "%s/%s", dir, e->name);
    snprintf(to, sizeof(to), "%s/%s", dir, safe);
    for (int k = 2; k < 20; k++) {
        bool is_dir = false;
        int64_t size = 0;
        if (vfs_stat(VFS_SD, to, &is_dir, &size) != 0) break;
        const char *dot2 = strrchr(safe, '.');
        if (dot2) snprintf(to, sizeof(to), "%s/%.*s-%d%s", dir, (int)(dot2 - safe), safe, k, dot2);
        else snprintf(to, sizeof(to), "%s/%s-%d", dir, safe, k);
    }
    if (vfs_rename(VFS_SD, from, to) != 0) return false;
    snprintf(e->name, sizeof(e->name), "%s", safe);
    return true;
}

/* A package whose name holds Japanese or Chinese characters is on the card but
 * cannot be shown or opened by the card-side tools - and often not even by the
 * PC over MTP. Renaming it to plain ASCII brings it back into view. The names
 * fixed this way are remembered so the same packages are not converted behind
 * the user's back in this run: seeing them again is the whole point. */
static bool is_skipped(const char *name) {
    for (int i = 0; i < SKIP_COUNT; i++)
        if (strcmp(SKIP_NAMES[i], name) == 0) return true;
    return false;
}

static bool pkg_ext(const char *name) {
    static const char *exts[5] = {".xci", ".nsp", ".nsz", ".xcz", ".nup"};
    const size_t l = strlen(name);
    for (int i = 0; i < 5; i++) {
        const size_t e = strlen(exts[i]);
        if (l <= e) continue;
        bool same = true;
        for (size_t j = 0; j < e && same; j++) {
            char a = name[l - e + j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (a != exts[i][j]) same = false;
        }
        if (same) return true;
    }
    return false;
}

static int rescue_dir(const char *dir, bool only_pkg) {
    VfsEntry *e = NULL;
    int n = 0;
    int fixed = 0;
    if (vfs_list(VFS_SD, dir, &e, &n) != 0 || !e) {
        free(e);
        return 0;
    }
    SCAN_DIRS++;
    for (int i = 0; i < n; i++) {
        if (e[i].is_dir || e[i].size <= 0 || ascii_only(e[i].name)) continue;
        if (only_pkg && !pkg_ext(e[i].name)) continue;

        char old[256];
        snprintf(old, sizeof(old), "%s", e[i].name);
        const long long mb = (long long)(e[i].size >> 20);
        if (!fix_odd_name(dir, &e[i])) {
            logline("名字带日文/中文，但改不动：%s", old);
            continue;
        }
        if (SKIP_COUNT < 32) snprintf(SKIP_NAMES[SKIP_COUNT++], 96, "%s", e[i].name);
        logline("已改名：%s → %s（%lld MB，本次不自动转）", old, e[i].name, mb);
        logfile("已改名：%s → %s（%lld MB，本次不自动转）", old, e[i].name, mb);
        fixed++;
    }
    free(e);
    return fixed;
}

/* The same rescue, one folder deeper at a time: a package dropped anywhere on
 * the card is found again. Only package files are renamed down there, so the
 * rest of the card keeps the names it had. */
static int rescue_tree(const char *dir, int depth) {
    int fixed = rescue_dir(dir, true);
    if (depth <= 0) return fixed;

    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(VFS_SD, dir, &e, &n) != 0 || !e) {
        free(e);
        return fixed;
    }
    for (int i = 0; i < n; i++) {
        if (!e[i].is_dir || e[i].name[0] == '.') continue;
        if (strcmp(e[i].name, "System Volume Information") == 0) continue;
        /* Installed titles and homebrew live here; their names are fine and
         * renaming anything of theirs would be destructive. */
        if (strcmp(dir, "/") == 0 &&
            (strcmp(e[i].name, "Nintendo") == 0 || strcmp(e[i].name, "switch") == 0))
            continue;
        char sub[SS_PATH_MAX * 2];
        snprintf(sub, sizeof(sub), "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, e[i].name);
        fixed += rescue_tree(sub, depth - 1);
    }
    free(e);
    return fixed;
}

static void rescue_pass(void) {
    int fixed = 0;
    SCAN_DIRS = 0;
    for (int d = 0; d < DRIVES; d++) fixed += rescue_dir(DIRS[d], false);
    fixed += rescue_tree("/", 5);
    if (fixed) logfile("本次改名 %d 个：现在电脑能看到它们了", fixed);
    else logfile("扫了 %d 个文件夹：卡上没有名字带中文/日文的包", SCAN_DIRS);
}

/* ---- card file manager (minus button) -------------------------------- */
/* A package whose name holds Chinese or Japanese characters sits on the card
 * but is invisible in the PC's MTP view, and the card-side tools cannot open
 * it either. This screen lists the card itself, so such a file can at least be
 * found, renamed to plain ASCII or deleted without pulling the card out. */
static bool FM_ON;
static VfsRoot FM_ROOT = VFS_SD;
static VfsRoot FM_CLIP_ROOT = VFS_SD;
static char FM_PATH[512];
static VfsEntry *FM_E;
static int FM_N, FM_SEL, FM_TOP;
static bool FM_TOUCH_READY;
static char FM_NOTE[160];

#define FM_ROWS 9
#define FM_MAX 512
#define FM_TOP_N 16

/* Every row remembers its full path, so a row from the big-file scan can be
 * renamed or deleted just like one found by walking the folders. */
static char FM_FULL[FM_MAX][256];
static bool FM_SCAN;
static long long FM_TOP_SIZE[FM_TOP_N];
static char FM_TOP_PATH[FM_TOP_N][256];
static int FM_TOP_NUM;

static void fm_load(void);
static void fm_scan_big(void);
static void fm_redraw(void);

static void fm_free(void) {
    free(FM_E);
    FM_E = NULL;
    FM_N = FM_SEL = FM_TOP = 0;
    FM_TOUCH_READY = false;
}

static void fm_load(void) {
    fm_free();
    FM_SCAN = false;
    if (!FM_PATH[0]) snprintf(FM_PATH, sizeof(FM_PATH), "/");
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(FM_ROOT, FM_PATH, &e, &n) != 0 || !e) {
        free(e);
        return;
    }
    FM_E = (VfsEntry *)calloc((size_t)n + 1, sizeof(VfsEntry));
    if (!FM_E) {
        free(e);
        return;
    }
    /* folders first so the tree is easy to walk */
    int k = 0;
    for (int i = 0; i < n; i++)
        if (e[i].is_dir) FM_E[k++] = e[i];
    for (int i = 0; i < n; i++)
        if (!e[i].is_dir) FM_E[k++] = e[i];
    FM_N = k;
    free(e);

    for (int i = 0; i < FM_N && i < FM_MAX; i++)
        snprintf(FM_FULL[i], sizeof(FM_FULL[i]), "%s%s%s", FM_PATH,
                 strcmp(FM_PATH, "/") == 0 ? "" : "/", FM_E[i].name);
}

static void top_add(long long size, const char *path) {
    if (size <= 0) return;
    int pos;
    if (FM_TOP_NUM < FM_TOP_N) pos = FM_TOP_NUM++;
    else if (size <= FM_TOP_SIZE[FM_TOP_N - 1]) return;
    else pos = FM_TOP_N - 1;
    while (pos > 0 && FM_TOP_SIZE[pos - 1] < size) {
        FM_TOP_SIZE[pos] = FM_TOP_SIZE[pos - 1];
        snprintf(FM_TOP_PATH[pos], 256, "%s", FM_TOP_PATH[pos - 1]);
        pos--;
    }
    FM_TOP_SIZE[pos] = size;
    snprintf(FM_TOP_PATH[pos], 256, "%s", path);
}

static void top_walk(const char *dir, int depth) {
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(FM_ROOT, dir, &e, &n) != 0 || !e) {
        free(e);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (e[i].name[0] == '.' || strcmp(e[i].name, "System Volume Information") == 0) continue;
        char sub[256];
        snprintf(sub, sizeof(sub), "%s%s%s", dir, strcmp(dir, "/") == 0 ? "" : "/", e[i].name);
        if (e[i].is_dir) {
            if (depth > 0) top_walk(sub, depth - 1);
        } else {
            top_add((long long)e[i].size, sub);
        }
    }
    free(e);
}

/* A straight answer to "the card lost 8 GB, where did it go": the biggest
 * files on the whole card, largest first, ready to rename or delete. */
static void fm_scan_big(void) {
    logline("正在查找当前位置最大的文件，稍等");
    logfile("正在查找当前位置最大的文件，稍等");
    FM_TOP_NUM = 0;
    top_walk("/", 12);

    fm_free();
    FM_SCAN = true;
    FM_E = (VfsEntry *)calloc(FM_TOP_N + 1, sizeof(VfsEntry));
    if (!FM_E) {
        FM_SCAN = false;
        return;
    }
    for (int i = 0; i < FM_TOP_NUM && i < FM_MAX; i++) {
        FM_E[i].is_dir = false;
        FM_E[i].size = FM_TOP_SIZE[i];
        snprintf(FM_E[i].name, sizeof(FM_E[i].name), "%s", FM_TOP_PATH[i]);
        snprintf(FM_FULL[i], sizeof(FM_FULL[i]), "%s", FM_TOP_PATH[i]);
    }
    FM_N = FM_TOP_NUM;
    FM_SEL = FM_TOP = 0;
    if (FM_N) {
        logline("当前位置最大：%s（%lld MB）", FM_TOP_PATH[0], FM_TOP_SIZE[0] >> 20);
        logfile("当前位置最大：%s（%lld MB）", FM_TOP_PATH[0], FM_TOP_SIZE[0] >> 20);
    }
}

/* ---- file operations behind the Y menu ------------------------------- */
/* Copy, move, delete and make folders on the card itself, the way the shell
 * tools do it, so a stray package can be tidied up without pulling the card. */
static char FM_CLIP[512];   /* what 复制/移动 marked */
static bool FM_CLIP_MOVE;
static bool FM_MENU;
static int FM_MENU_SEL;
static bool FM_PICK_ROOT;
static int FM_ROOT_SEL;
static bool FM_DEL_CONFIRM;
static int FM_DEL_BTN;

#define FM_MENU_N 6
#define FM_FOOT_N 6

static const char *FM_MENU_ITEMS[FM_MENU_N] = {"新建文件夹", "复制", "移动", "粘贴", "删除", "找大文件"};
static Rect fm_foot_rect[FM_FOOT_N];
static uint64_t fm_foot_btn[FM_FOOT_N];

static const char *fm_base(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static void fm_join(const char *dir, const char *name, char *out, size_t n) {
    if (n == 0) return;
    snprintf(out, n, "%s%s%s", dir, strcmp(dir, "/") == 0 ? "" : "/", name);
}

static bool fm_copy_file(VfsRoot src_root, VfsRoot dst_root, const char *src, const char *dst, char *msg, size_t mn) {
    VfsFile *in = vfs_open(src_root, src, false);
    if (!in) {
        snprintf(msg, mn, "打不开：%s", fm_base(src));
        return false;
    }
    const int64_t total = vfs_size(in);
    vfs_delete(dst_root, dst); /* a leftover with the same name would only get in the way */
    if (vfs_create(dst_root, dst, total) != 0) {
        vfs_close(in);
        snprintf(msg, mn, "建不了：%s（%s）", fm_base(dst), vfs_last_error());
        return false;
    }
    VfsFile *out = vfs_open(dst_root, dst, true);
    if (!out) {
        vfs_close(in);
        snprintf(msg, mn, "写不进：%s（%s）", fm_base(dst), vfs_last_error());
        return false;
    }
    static char *buf;
    if (!buf) buf = (char *)malloc(4u << 20);
    const int64_t step = 4ll << 20;
    int64_t off = 0;
    bool ok = buf != NULL;
    while (ok && off < total) {
        size_t got = 0;
        const size_t want = (size_t)(total - off > step ? step : total - off);
        if (vfs_read(in, off, buf, want, &got) != 0 || got == 0) {
            ok = false;
            break;
        }
        if (vfs_write(out, off, buf, got) != 0) {
            ok = false;
            break;
        }
        off += (int64_t)got;
        snprintf(FM_NOTE, sizeof(FM_NOTE), "复制中：%s  %lld/%lld MB", fm_base(src),
                 (long long)(off >> 20), (long long)(total >> 20));
        fm_redraw();
    }
    vfs_flush(out);
    vfs_close(out);
    vfs_close(in);
    if (!ok || off != total) {
        snprintf(msg, mn, "复制中断：%s", fm_base(src));
        return false;
    }
    return true;
}

static bool fm_copy_tree(VfsRoot src_root, VfsRoot dst_root, const char *src, const char *dst, int depth, char *msg, size_t mn) {
    bool is_dir = false;
    int64_t size = 0;
    if (vfs_stat(src_root, src, &is_dir, &size) != 0) {
        snprintf(msg, mn, "找不到：%s", fm_base(src));
        return false;
    }
    if (!is_dir) return fm_copy_file(src_root, dst_root, src, dst, msg, mn);
    if (depth <= 0) {
        snprintf(msg, mn, "目录太深：%s", fm_base(src));
        return false;
    }
    vfs_mkdir(dst_root, dst); /* already there is fine */
    VfsEntry *e = NULL;
    int n = 0;
    if (vfs_list(src_root, src, &e, &n) != 0 || !e) {
        free(e);
        snprintf(msg, mn, "列不出：%s", fm_base(src));
        return false;
    }
    bool ok = true;
    for (int i = 0; ok && i < n; i++) {
        char s[512], d[512];
        fm_join(src, e[i].name, s, sizeof(s));
        fm_join(dst, e[i].name, d, sizeof(d));
        ok = fm_copy_tree(src_root, dst_root, s, d, depth - 1, msg, mn);
    }
    free(e);
    return ok;
}

static void fm_mark(bool move) {
    if (FM_N == 0) return;
    snprintf(FM_CLIP, sizeof(FM_CLIP), "%s", FM_FULL[FM_SEL]);
    FM_CLIP_ROOT = FM_ROOT;
    FM_CLIP_MOVE = move;
    snprintf(FM_NOTE, sizeof(FM_NOTE), "已标记%s：%s  到目标目录按 Y→粘贴",
             move ? "移动" : "复制", fm_base(FM_CLIP));
}

static void fm_paste(void) {
    if (!FM_CLIP[0]) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "先用 Y→复制 或 Y→移动 标记一个");
        return;
    }
    const char *dir = FM_SCAN ? "/" : FM_PATH;
    char dst[512];
    fm_join(dir, fm_base(FM_CLIP), dst, sizeof(dst));
    if (strcmp(dst, FM_CLIP) == 0) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "就在原处，不用粘");
        return;
    }
    char msg[200] = "";
    bool ok;
    if (FM_CLIP_ROOT == FM_ROOT && FM_CLIP_MOVE) {
        ok = vfs_rename(FM_ROOT, FM_CLIP, dst) == 0;
        if (!ok) snprintf(msg, sizeof(msg), "存储不让改：%s", vfs_last_error());
    } else {
        ok = fm_copy_tree(FM_CLIP_ROOT, FM_ROOT, FM_CLIP, dst, 8, msg, sizeof(msg));
        if (ok && FM_CLIP_MOVE) {
            bool dir = false;
            vfs_stat(FM_CLIP_ROOT, FM_CLIP, &dir, NULL);
            int del = dir ? vfs_rmtree(FM_CLIP_ROOT, FM_CLIP) : vfs_delete(FM_CLIP_ROOT, FM_CLIP);
            if (del != 0) snprintf(msg, sizeof(msg), "复制成功，源文件删除失败：%s", vfs_last_error());
        }
    }
    if (!ok) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "%s", msg[0] ? msg : "失败");
        return;
    }
    snprintf(FM_NOTE, sizeof(FM_NOTE), "%s → %s", FM_CLIP_MOVE ? "已移动" : "已复制", dst);
    logline("%s：%s → %s", FM_CLIP_MOVE ? "移动" : "复制", FM_CLIP, dst);
    logfile("%s：%s → %s", FM_CLIP_MOVE ? "移动" : "复制", FM_CLIP, dst);
    FM_CLIP[0] = 0;
    if (FM_SCAN) fm_scan_big();
    else fm_load();
}

static void fm_mkdir(void) {
    char name[128] = "";
    if (!plat_keyboard("新文件夹名（英文、数字）", "", name, sizeof(name))) return;
    if (!name[0]) return;
    if (!ascii_only(name) || strchr(name, '/') != NULL) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "只能用英文、数字和 _ - . 这些字符");
        return;
    }
    const char *dir = FM_SCAN ? "/" : FM_PATH;
    char path[512];
    fm_join(dir, name, path, sizeof(path));
    if (vfs_mkdir(FM_ROOT, path) != 0) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "建不了：%s", vfs_last_error());
        return;
    }
    snprintf(FM_NOTE, sizeof(FM_NOTE), "已新建：%s", path);
    logline("新建文件夹：%s", path);
    logfile("新建文件夹：%s", path);
    if (FM_SCAN) fm_scan_big();
    else fm_load();
}

static void fm_confirm_delete(void) {
    if (FM_N == 0) return;
    FM_DEL_CONFIRM = true;
    FM_DEL_BTN = 0;
}

static void fm_execute_delete(void) {
    if (FM_N == 0) return;
    VfsEntry *cur = &FM_E[FM_SEL];
    const char *full = FM_FULL[FM_SEL];
    char name[300];
    snprintf(name, sizeof(name), "%s", fm_base(full));
    const int rc = cur->is_dir ? vfs_rmtree(FM_ROOT, full) : vfs_delete(FM_ROOT, full);
    if (rc != 0) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "删不掉：%s（%s）", name, vfs_last_error());
        return;
    }
    snprintf(FM_NOTE, sizeof(FM_NOTE), "已删除：%s", name);
    logline("已删除：%s", full);
    logfile("已删除：%s", full);
    if (FM_SEL >= FM_N - 1 && FM_SEL > 0) FM_SEL--;
    if (FM_SCAN) fm_scan_big();
    else fm_load();
    count_all();
}

static void fm_delete_cur(void) { fm_confirm_delete(); }

/* The menu slides in on the right, the way the other card shells do it. */
static void fm_menu_draw(void) {
    const int w = 320, x = SCREEN_W - w - 24, y0 = 150, ih = 54;
    Rect panel = {x - 12, y0 - 30, w + 24, ih * FM_MENU_N + 44};
    gfx_round(panel, 14, C_PANEL);
    for (int i = 0; i < FM_MENU_N; i++) {
        const int y = y0 + i * ih;
        const bool dim = (i == 3 && !FM_CLIP[0]);
        if (i == FM_MENU_SEL) {
            Rect hl = {x, y - 8, w, ih - 10};
            gfx_round(hl, 8, C_PANEL2);
        }
        gfx_text(FONT_BODY, x + 20, y, dim && i != FM_MENU_SEL ? C_DIM : C_TEXT, FM_MENU_ITEMS[i]);
    }
    if (FM_CLIP[0])
        gfx_text_ellipsis(FONT_SMALL, x + 4, y0 + ih * FM_MENU_N + 4, w - 8, C_ACCENT, fm_base(FM_CLIP));
}

static Rect fm_pick_rect[2];
static Rect fm_del_rect[2];

static void fm_pick_draw(void) {
    Rect dim = {0, 0, SCREEN_W, SCREEN_H};
    gfx_fill(dim, RGBA(5, 7, 10, 210));
    Rect panel = {(SCREEN_W - 560) / 2, (SCREEN_H - 280) / 2, 560, 280};
    gfx_round(panel, 18, C_PANEL);
    gfx_text(FONT_TITLE, panel.x + 32, panel.y + 34, C_TEXT, "选择存储位置");
    const char *labels[2] = {"SD 卡", "USB 设备"};
    for (int i = 0; i < 2; i++) {
        Rect row = {panel.x + 32, panel.y + 104 + i * 70, panel.w - 64, 58};
        fm_pick_rect[i] = row;
        if (FM_ROOT_SEL == i) gfx_round(row, 12, C_PANEL2);
        gfx_text(FONT_BODY, row.x + 22, row.y + 18, FM_ROOT_SEL == i ? C_TEXT : C_DIM, labels[i]);
    }
}

static void fm_del_draw(void) {
    Rect dim = {0, 0, SCREEN_W, SCREEN_H};
    gfx_fill(dim, RGBA(5, 7, 10, 210));
    Rect panel = {(SCREEN_W - 680) / 2, (SCREEN_H - 270) / 2, 680, 270};
    gfx_round(panel, 18, C_PANEL);
    gfx_text(FONT_TITLE, panel.x + 36, panel.y + 36, C_BAD, "删除确认");
    gfx_text_ellipsis(FONT_BODY, panel.x + 36, panel.y + 102, panel.w - 72, C_TEXT, FM_N ? fm_base(FM_FULL[FM_SEL]) : "");
    const int bw = 250, bh = 64, gap = 34;
    (void)gap;
    fm_del_rect[0] = (Rect){panel.x + 54, panel.y + 174, bw, bh};
    fm_del_rect[1] = (Rect){panel.x + panel.w - 54 - bw, panel.y + 174, bw, bh};
    for (int i = 0; i < 2; i++) {
        Rect r = fm_del_rect[i];
        if (FM_DEL_BTN == i) gfx_round(r, 14, i == 1 ? RGBA(255, 122, 122, 38) : C_PANEL2);
        gfx_text(FONT_BODY, r.x + 24, r.y + 22, i == 1 ? C_BAD : C_TEXT, i == 0 ? "取消" : "删除");
    }
}

static void fm_open(bool on, VfsRoot root) {
    FM_ON = on;
    FM_NOTE[0] = 0;
    FM_SEL = FM_TOP = 0;
    FM_MENU = false;
    FM_MENU_SEL = 0;
    FM_PICK_ROOT = false;
    FM_DEL_CONFIRM = false;
    FM_DEL_BTN = 0;
    FM_ROOT = root;
    if (on) {
        FM_PATH[0] = 0;
        fm_load();
    } else {
        fm_free();
    }
}

static void fm_open_root_picker(void) {
    FM_ON = true;
    FM_PICK_ROOT = true;
    FM_ROOT_SEL = 0;
    FM_NOTE[0] = 0;
    FM_SEL = FM_TOP = 0;
    FM_MENU = false;
    FM_MENU_SEL = 0;
    FM_DEL_CONFIRM = false;
    FM_CLIP[0] = 0;
    FM_PATH[0] = 0;
    fm_free();
}

static void fm_commit_root_picker(void) {
    if (FM_ROOT_SEL == 1 && !usbmsc_ready()) {
        snprintf(FM_NOTE, sizeof(FM_NOTE), "USB 设备未挂载，请先在 USB 设备页刷新");
        return;
    }
    FM_PICK_ROOT = false;
    FM_ROOT = FM_ROOT_SEL == 1 ? VFS_USB : VFS_SD;
    FM_PATH[0] = 0;
    fm_load();
}

static int fm_glyph_w(const char *btn) {
    if (strlen(btn) == 1) return 30;
    int w = 18 + gfx_text_width(FONT_BODY, btn);
    return w < 54 ? 54 : w;
}

static int fm_hint_w(const char *btn, const char *label) {
    return fm_glyph_w(btn) + 10 + gfx_text_width(FONT_BODY, label);
}

static void fm_hint(int x, int cy, const char *btn, const char *label, Rect *hit) {
    int gw = fm_glyph_w(btn);
    Rect badge = {x, cy - 15, gw, 30};
    gfx_round(badge, 8, C_PANEL2);
    gfx_text(FONT_BODY, x + (gw - gfx_text_width(FONT_BODY, btn)) / 2,
             cy - 8, C_TEXT, btn);
    int lw = gfx_text_width(FONT_BODY, label);
    gfx_text(FONT_BODY, x + gw + 10, cy - 8, C_TEXT, label);
    if (hit) {
        hit->x = x;
        hit->y = cy - 18;
        hit->w = gw + 10 + lw;
        hit->h = 36;
    }
}

static void fm_draw(void) {
    gfx_clear_gradient(C_BG_TOP, C_BG);
    const char *root_name = FM_ROOT == VFS_USB ? "USB 设备文件管理" : "SD 卡文件管理";
    gfx_text(FONT_TITLE, 40, 24, C_TEXT, FM_SCAN ? "最大的文件（当前位置）" : root_name);
    gfx_text_ellipsis(FONT_SMALL, 40, 24 + gfx_line_height(FONT_TITLE) + 4, SCREEN_W - 380, C_DIM,
                      FM_SCAN ? "从大到小排列，B 键回到文件夹浏览" : FM_PATH);
    {
        char free_note[64];
        int64_t free_space = vfs_free_space(FM_ROOT);
        snprintf(free_note, sizeof(free_note), "%s %lld MB", FM_ROOT == VFS_USB ? "盘剩" : "卡剩",
                 (long long)(free_space >> 20));
        gfx_text(FONT_SMALL, SCREEN_W - 250, 24 + gfx_line_height(FONT_TITLE) + 4, C_ACCENT, free_note);
    }

    const int row_h = 44;
    const int top = 104;
    for (int i = 0; i < FM_ROWS && FM_TOP + i < FM_N; i++) {
        const int idx = FM_TOP + i;
        const int y = top + i * row_h;
        if (idx == FM_SEL) {
            Rect hl = {32, y - 4, SCREEN_W - 64, row_h - 6};
            gfx_round(hl, 10, C_PANEL2);
        }
        char size[32];
        if (FM_E[idx].is_dir) snprintf(size, sizeof(size), "%s", "<目录>");
        else snprintf(size, sizeof(size), "%lld MB", (long long)(FM_E[idx].size >> 20));
        gfx_text_ellipsis(FONT_BODY, 48, y + 4, SCREEN_W - 340, idx == FM_SEL ? C_TEXT : C_DIM,
                          FM_E[idx].name);
        gfx_text(FONT_SMALL, SCREEN_W - 230, y + 10, C_DIM, size);
    }
    if (FM_N == 0) gfx_text(FONT_BODY, 48, top + 8, C_DIM, "这个文件夹是空的");

    if (FM_MENU) fm_menu_draw();
    if (FM_PICK_ROOT) fm_pick_draw();
    if (FM_DEL_CONFIRM) fm_del_draw();

    if (FM_NOTE[0]) gfx_text_ellipsis(FONT_SMALL, 40, SCREEN_H - 100, SCREEN_W - 80, C_GOOD, FM_NOTE);
    gfx_fill((Rect){30, 648, 1220, 1}, C_LINE);
    const struct { const char *btn, *label; uint64_t act; } fh[FM_FOOT_N] = {
        {"上下", "选择", BTN_DOWN},
        {"A", "进入", BTN_A},
        {"B", "上一级", BTN_B},
        {"Y", "菜单", BTN_Y},
        {"-", "关页", BTN_MINUS},
        {"+", "退出", BTN_PLUS}
    };
    int fx = 30 + 1220;
    const int cy = 648 + (SCREEN_H - 648) / 2;
    for (int k = FM_FOOT_N - 1; k >= 0; k--) {
        fx -= fm_hint_w(fh[k].btn, fh[k].label);
        fm_foot_btn[k] = fh[k].act;
        fm_hint(fx, cy, fh[k].btn, fh[k].label, &fm_foot_rect[k]);
        fx -= 28;
    }
}

static void fm_redraw(void) {
    Canvas *c = plat_frame_begin();
    gfx_begin(c);
    fm_draw();
    plat_frame_end();
}

static void fm_key(uint64_t down) {
    if (FM_PICK_ROOT) {
        if (down & (BTN_UP | BTN_DOWN)) FM_ROOT_SEL ^= 1;
        if (down & BTN_B) {
            FM_PICK_ROOT = false;
            FM_ON = false;
            fm_free();
            return;
        }
        if (down & BTN_A) fm_commit_root_picker();
        return;
    }
    if (FM_DEL_CONFIRM) {
        if (down & (BTN_LEFT | BTN_RIGHT)) FM_DEL_BTN ^= 1;
        if (down & BTN_B) FM_DEL_CONFIRM = false;
        if (down & BTN_A) fm_execute_delete();
        return;
    }
    if (FM_MENU) {
        if (down & BTN_UP) FM_MENU_SEL = (FM_MENU_SEL + FM_MENU_N - 1) % FM_MENU_N;
        if (down & BTN_DOWN) FM_MENU_SEL = (FM_MENU_SEL + 1) % FM_MENU_N;
        if (down & (BTN_B | BTN_Y | BTN_MINUS)) {
            FM_MENU = false;
            return;
        }
        if (down & BTN_A) {
            const int pick = FM_MENU_SEL;
            FM_MENU = false;
            switch (pick) {
                case 0: fm_mkdir(); break;
                case 1: fm_mark(false); break;
                case 2: fm_mark(true); break;
                case 3: fm_paste(); break;
                case 4: fm_delete_cur(); break;
                default: break;
            }
        }
        return;
    }

    if ((down & BTN_DOWN) && FM_SEL + 1 < FM_N) FM_SEL++;
    if ((down & BTN_UP) && FM_SEL > 0) FM_SEL--;
    FM_TOUCH_READY = false;
    if (FM_SEL < FM_TOP) FM_TOP = FM_SEL;
    if (FM_SEL >= FM_TOP + FM_ROWS) FM_TOP = FM_SEL - FM_ROWS + 1;
    if (FM_TOP < 0) FM_TOP = 0;

    if (down & BTN_Y) {
        FM_MENU = true;
        FM_MENU_SEL = 0;
        return;
    }
    if (FM_N == 0) return;
    VfsEntry *cur = &FM_E[FM_SEL];
    const char *full = FM_FULL[FM_SEL];

    if (down & BTN_A) {
        if (FM_SCAN || !cur->is_dir) {
            snprintf(FM_NOTE, sizeof(FM_NOTE), "这是文件，不是文件夹");
            return;
        }
        snprintf(FM_PATH, sizeof(FM_PATH), "%s", full);
        FM_SEL = FM_TOP = 0;
        fm_load();
        return;
    }
    if (down & BTN_B) {
        if (FM_SCAN) {
            snprintf(FM_PATH, sizeof(FM_PATH), "/");
            FM_SEL = FM_TOP = 0;
            fm_load();
            return;
        }
        if (strcmp(FM_PATH, "/") == 0) return;
        char *slash = strrchr(FM_PATH, '/');
        if (slash == FM_PATH) FM_PATH[1] = 0;
        else if (slash) *slash = 0;
        FM_SEL = FM_TOP = 0;
        fm_load();
        return;
    }
}

static bool fm_rect_hit(const Rect *r, int x, int y) {
    return x >= r->x && x <= r->x + r->w && y >= r->y && y <= r->y + r->h;
}

static void fm_handle_touch(int x, int y) {
    if (FM_PICK_ROOT) {
        for (int i = 0; i < 2; i++) {
            if (fm_rect_hit(&fm_pick_rect[i], x, y)) {
                if (FM_ROOT_SEL != i) FM_ROOT_SEL = i;
                else fm_commit_root_picker();
                return;
            }
        }
        return;
    }
    if (FM_DEL_CONFIRM) {
        for (int i = 0; i < 2; i++) {
            if (fm_rect_hit(&fm_del_rect[i], x, y)) {
                if (FM_DEL_BTN != i) {
                    FM_DEL_BTN = i;
                } else if (i == 1) {
                    fm_execute_delete();
                } else {
                    FM_DEL_CONFIRM = false;
                }
                return;
            }
        }
        return;
    }
    for (int i = 0; i < FM_FOOT_N; i++) {
        if (fm_rect_hit(&fm_foot_rect[i], x, y)) {
            uint64_t act = fm_foot_btn[i];
            if (!act) return;
            if (act & BTN_Y) {
                FM_MENU = true;
                FM_MENU_SEL = 0;
            } else if (act & (BTN_MINUS | BTN_PLUS)) {
                fm_open(false, FM_ROOT);
            } else {
                fm_key(act);
            }
            return;
        }
    }
    if (FM_MENU) {
        const int w = 320, mx = SCREEN_W - w - 24, y0 = 150, ih = 54;
        for (int i = 0; i < FM_MENU_N; i++) {
            if (x >= mx && x <= mx + w && y >= y0 + i * ih && y <= y0 + i * ih + ih - 10) {
                if (FM_MENU_SEL != i) FM_MENU_SEL = i;
                else fm_key(BTN_A);
                return;
            }
        }
        return;
    }
    const int top = 104, rh = 44;
    int idx = FM_TOP + (y - top) / rh;
    if (idx < 0 || idx >= FM_N) return;
    VfsEntry *cur = &FM_E[idx];
    if (cur->is_dir) {
        FM_SEL = idx;
        FM_TOP = FM_SEL;
        FM_TOUCH_READY = false;
        fm_key(BTN_A);
        return;
    }
    if (!FM_TOUCH_READY || FM_SEL != idx) {
        FM_SEL = idx;
        FM_TOP = FM_SEL;
        FM_TOUCH_READY = true;
    } else {
        FM_TOUCH_READY = false;
        FM_MENU = true;
        FM_MENU_SEL = 0;
    }
}

/* A file the converter could not finish is moved into _failed inside its own
 * storage instead of being left where it was: left behind, the main loop found
 * it again on the next pass and converted the same game over and over, which is
 * what "转换完失败了，又转换了第二次" was. */
static bool park_failed(const char *dir, const char *name) {
    char keep[SS_PATH_MAX], from[SS_PATH_MAX * 2], to[SS_PATH_MAX * 3];
    snprintf(keep, sizeof(keep), "%s/_failed", dir);
    snprintf(from, sizeof(from), "%s/%s", dir, name);
    snprintf(to, sizeof(to), "%s/%s", keep, name);
    if (vfs_mkdir(VFS_SD, keep) != 0 && vfs_stat(VFS_SD, keep, NULL, NULL) != 0) return false;
    if (vfs_rename(VFS_SD, from, to) != 0) {
        /* Rename can refuse across a mount or with a name the card cannot fix;
         * deleting is worse than retrying, so say so and leave it. */
        return false;
    }
    return true;
}

static void process_all(void) {
    if (WORKING) return;
    WORKING = true;
    PROG = -1;
    STOP_REQ = false;
    plat_keep_awake(true);

    for (int d = 0; d < DRIVES; d++) {
        VfsEntry *entries = NULL;
        int n = 0;
        if (vfs_list(VFS_SD, DIRS[d], &entries, &n) != 0 || !entries) {
            free(entries);
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (entries[i].name[0] == '.' || entries[i].name[0] == '_' ||
                strcmp(entries[i].name, "System Volume Information") == 0)
                continue;
            if (is_skipped(entries[i].name)) continue;
            if (entries[i].is_dir) continue;
            if (fix_odd_name(DIRS[d], &entries[i]))
                logline("名字里有日文/中文，改成：%s", entries[i].name);
            if (entries[i].size <= 0) {
                /* not a dump: an interrupted copy left an empty object behind */
                char junk[SS_PATH_MAX * 2];
                snprintf(junk, sizeof(junk), "%s/%s", DIRS[d], entries[i].name);
                if (vfs_delete(VFS_SD, junk) == 0)
                    logline("忽略空文件：%s", entries[i].name);
                continue;
            }

            char path[SS_PATH_MAX * 2];
            snprintf(path, sizeof(path), "%s/%s", DIRS[d], entries[i].name);
            char err[400] = "";
            PROG = -1;
            PROG_TEXT[0] = 0;
            snprintf(HEAD, sizeof(HEAD), "%s：%s", DIR_NAMES[d], entries[i].name);
            redraw();

            const bool ok = ACTS[d] == ACT_CONVERT ? convert_dump(path, NULL, NULL, err, sizeof(err))
                                                   : install_dump(path, ACTS[d], err, sizeof(err));
            if (ok) {
                if (vfs_rmtree(VFS_SD, path) != 0) vfs_delete(VFS_SD, path);
                logline("完成并清空：%s", entries[i].name);
            } else if (STOP_REQ) {
                STOP_REQ = false;
                logline("已按 B 停止：%s", entries[i].name);
                if (park_failed(DIRS[d], entries[i].name))
                    logline("文件已移到 _failed，不会自动重来");
                count_all();
                free(entries);
                goto done;
            } else {
                logline("失败 %s：%s", entries[i].name, err[0] ? err : "未知原因");
                if (park_failed(DIRS[d], entries[i].name))
                    logline("文件已移到 _failed，不会自动重试");
            }
            count_all();
        }
        free(entries);
    }

done:

    PROG = -1;
    PROG_TEXT[0] = 0;
    HEAD[0] = 0;
    count_all();
    WORKING = false;
    plat_keep_awake(false);
}

int main(void) {
    if (!plat_init()) return 1;
    ss_paths_init();
    app_log("SeedFusion %s started, keys=%s", APP_VERSION, "(detecting)");
    find_keys();
    app_log("SeedFusion: keys at %s", KEYS[0] ? KEYS : "<missing>");

    memset(&L, 0, sizeof(L));
    lib_load(&L);

    /* SeedSwap keeps its LayeredFS patcher in place; conversions may rely on it. */
    {
        char err[200] = "";
        if (!compat_ensure_patcher(true, err, sizeof(err))) app_log("SeedFusion: patcher: %s", err);
    }

    /* Both log files are started fresh, then kept up to date one line at a time. */
    mutexInit(&g_runlog_mutex);
    vfs_delete(VFS_SD, RUNLOG);
    plat_thread_start(runlog_thread, NULL);
    snapshot_hen_usb_status();
    /* Inis written before 1.16.9 leave the HEN reading 16 KiB a command; a title
     * started from the home screen keeps its old ini, so they are all refreshed
     * here, once, before the menu is up. */
    usbplay_repair_inis();
    seedmtp_mark("启动：预留内存缓冲");

    /* Reserve the copy buffer before the MTP server exists: taking this much
     * from the heap while a transfer is being set up is what used to lock the
     * whole app up. */
    {
        /* 不再在启动时预留 96 MB：.nup 走的是分块落盘（spill），并不吃这块池，
         * 而 .nsp / .xci 是普通文件写入，预留反而把它们的内存压没了 —— 传到一个
         * 缓冲的量就停住。池留给真正需要它的地方按需申请。 */
        const size_t got = stream_pool_size();
        static char pool_note[64];
        snprintf(pool_note, sizeof(pool_note), "内存缓冲 %llu MB（按需）", (unsigned long long)(got >> 20));
        seedmtp_mark(pool_note);
    }

    /* MTP 不再开机自动挂：挂载会抢住 USB，而 U 盘库要用同一个 usb:hs。
     * 到「MTP」页按 A 现挂，用完按 B 断开。 */
    seedmtp_mark("启动：MTP 待挂载");
    logline("MTP 未挂载（到 MTP 页按 A 挂载）");
    seedmtp_mark("启动：清理占位");

    drop_empty_stubs();
    seedmtp_mark("启动：找日文/中文名");
    rescue_pass();
    count_all();
    seedmtp_mark("启动：进入主循环");
    ui_init();

    uint64_t last_write = plat_ms();
    unsigned seen_writes = seedmtp_writes();
    unsigned frame = 0;
    redraw();
    /* The first frame is up before the USB volume is touched: the drive scan
     * runs behind the UI and the USB page shows a reading state until it ends. */
    ui_usb_scan_async(false);

    while (plat_loop()) {
        seedmtp_mark("界面：循环开始");
        const uint64_t down = plat_buttons_down();
        if (down & BTN_PLUS) {
            /* Leave at once: waiting for a wedged USB thread would make the app
             * look dead instead of quitting. */
            plat_exit();
            exit(0);
        }

        /* A package arriving takes over the screen: the card manager gets out
         * of the way instead of blocking the copy. */
        if (FM_ON && seedmtp_stream_active()) fm_open(false, FM_ROOT);

        /* Everything that is not a running job belongs to the SeedSwap screens
         * now: the library, the hosts, the saves, the log. The MTP server keeps
         * running behind them, and a package dropped on the convert storage
         * takes the screen back until it is done. */
        if (!FM_ON && !WORKING) {
            if (seedmtp_stream_active()) {
                StreamSrc *ss = seedmtp_stream_active();
                /* 分块落盘的包必须等电脑把数据发完（EOF）才能开始转换：
                 * 一收到文件名就转，第一块读不出来，传输直接被掐断。 */
                /* 内存流（小包）同样要等整包到齐：只要已收字节数还小于包大小，
                 * 就说明电脑还在发，这时候开转必然「卡在 N MB 等数据」。 */
                const bool all_here = stream_eof(ss) ||
                                      (stream_size(ss) > 0 && stream_written(ss) >= stream_size(ss));
                if (all_here) {
                    run_stream_job();
                    continue;
                }
            }
            /* 安装盘现在整包落盘，收完由这里接手：转换入库 + 装主页 + 删包 */
            if (pending_total() > 0) {
                /* 用电脑报的「已收/总量」判断，占位文件一创建就是满尺寸，
                 * 靠目录大小看不出还在长。总量还没报上来（0）时一律不转。 */
                /* 电脑没报总大小时，copy_total 会等于已写量，光比这两个数会立刻放行；
                 * 所以再拿收件目录里那个文件的真实大小当门槛：必须收到这个尺寸。 */
                unsigned long long cd = seedmtp_copy_done(), ct = seedmtp_copy_total();
                unsigned long long fs = (unsigned long long)pending_total();
                if (ct > 0 && cd >= ct && fs > 0 && cd >= fs && !seedmtp_busy()) {
                    process_all();
                    continue;
                }
            }
            if (!ui_input(down)) {
                plat_exit();
                exit(0);
            }
            /* Touch: one gesture snapshot per frame (platform layer decides
             * tap vs drag; a drag never becomes a click). Drag first, then a
             * completed tap is dispatched at the point where the finger landed. */
            PlatTouch touch;
            plat_touch_get(&touch);
            if (touch.down || touch.touching || touch.up) ui_handle_drag();
            if (touch.click) {
                if (!ui_handle_touch(touch.x0, touch.y0)) {
                    plat_exit();
                    exit(0);
                }
            }
            /* 「U盘」页按 A 只是把任务排进队列：这个分支自己 continue，任务必须
             * 在这里起，否则永远轮不到它。 */
            if (ui_usb_job()) {
                seedmtp_mark("界面：U盘转换");
                run_usb_job();
            }
            /* ui_draw only issues draw calls: the frame has to be opened and
             * presented around it, the same way redraw() does it. */
            {
                Canvas *uc = plat_frame_begin();
                gfx_begin(uc);
                ui_draw();
                plat_frame_end();
            }
            plat_sleep_ms(16);
            continue;
        }

        if (!FM_ON && (down & BTN_MINUS)) {
            seedmtp_mark("界面：打开文件管理");
            fm_open_root_picker();
            fm_redraw();
            plat_sleep_ms(16);
            continue;
        }
        if (FM_ON) {
            PlatTouch touch;
            plat_touch_get(&touch);
            if (touch.click) {
                fm_handle_touch(touch.x0, touch.y0);
                fm_redraw();
                plat_sleep_ms(16);
                continue;
            }
            if (down & BTN_MINUS) {
                seedmtp_mark("界面：关文件管理");
                fm_open(false, FM_ROOT);
            } else {
                fm_key(down);
                fm_redraw();
                plat_sleep_ms(16);
                continue;
            }
        }

        const unsigned writes = seedmtp_writes();
        if (writes != seen_writes) {
            seen_writes = writes;
            last_write = plat_ms();
        }

        /* What the PC has managed to write into a plain storage so far. */
        CP_DONE = seedmtp_copy_done();
        CP_TOTAL = seedmtp_copy_total();
        CP_LIVE = seedmtp_busy() != 0;
        {
            const char *cp = seedmtp_copy_name();
            snprintf(CP_NAME, sizeof(CP_NAME), "%s", cp ? cp : "");
        }

        if (++frame % 30 == 0) {
            seedmtp_mark("界面：数收件箱");
            count_all();
            seedmtp_mark("界面：数完收件箱");
        }

        const bool idle = plat_ms() - last_write > 3500;

        /* A copy that created the object but never sent a byte or a size is a
         * dead end; drop it so the screens are not blocked forever. */
        StreamSrc *live = seedmtp_stream_active();
        static StreamSrc *watch = NULL;
        static uint64_t watch_t0 = 0;
        if (live != watch) {
            watch = live;
            watch_t0 = plat_ms();
        } else if (live && !WORKING && stream_written(live) == 0 && plat_ms() - watch_t0 > 20000) {
            logline("等不到文件内容，已放弃这次拷贝");
            seedmtp_stream_done();
            watch = NULL;
        }

        /* The screen must stay on while a package is being copied or converted:
         * a transfer makes no HID traffic, so the console would dim halfway
         * through a large package. Re-asserted every two seconds because the
         * applet can drop the request when the display state changes. */
        static uint64_t awake_at = 0;
        static bool awake_held = false;
        if (plat_ms() - awake_at > 2000) {
            const bool busy = WORKING || live || seedmtp_busy() || seedmtp_nand_busy() ||
                              seedmtp_nand_prompt_active() || pending_total() > 0;
            awake_at = plat_ms();
            if (busy) {
                plat_keep_awake(true);
                plat_awake_beat();
                awake_held = true;
            } else if (awake_held) {
                plat_keep_awake(false);
                awake_held = false;
            }
        }

        if (!WORKING && seedmtp_stream_active()) {
            StreamSrc *ss = seedmtp_stream_active();
            /* A package coming in as chunks on the card is only converted once
             * the computer has finished sending it: the screen stays free to
             * draw the receiving progress meanwhile. */
            if (stream_is_spill(ss) && !stream_eof(ss)) {
                /* still receiving */
            } else {
                seedmtp_mark("界面：开始流式转换");
                run_stream_job();
                seedmtp_mark("界面：流式转换返回");
            }
        } else if (!WORKING && idle && !seedmtp_busy() && pending_total() > 0) {
            seedmtp_mark("界面：处理收件箱");
            process_all();
            seedmtp_mark("界面：收件箱处理完");
        }

        if (!seedmtp_nand_busy() && seedmtp_nand_take_changed()) {
            lib_load(&L);
            ui_refresh_library();
        }

        seedmtp_mark("界面：绘制");
        redraw();
        plat_sleep_ms(16);
    }

    ui_usb_shutdown();
    seedmtp_stop();
    lib_free(&L);
    app_log("SeedFusion closed");
    plat_exit();
    return 0;
}

/* ---------------- SeedMTP 的传输面板（并进 SeedSwap 界面后的 MTP 页） ---------------- */

void mtp_open_fm(void) { fm_open_root_picker(); }
void usb_open_fm(void) { if (usbmsc_ready()) fm_open(true, VFS_USB); }

const char *seedmtp_keys_path(void) { return KEYS; }

void ui_mtp_stop(void) {
    /* 正在收/转的时候按 B 只是把这一单停掉；服务器留在那儿，免得电脑那头
     * 半路掉线。空着的时候按 B 才真的断开、把 USB 交还出来。 */
    if (seedmtp_nand_busy()) {
        seedmtp_nand_cancel();
        logline("已停止当前内置直装任务");
        redraw();
        return;
    }
    if (seedmtp_busy() || seedmtp_stream_active()) { STOP_REQ = true; return; }
    STOP_REQ = false;
    if (!seedmtp_ready()) return;
    seedmtp_stop();
    logline("MTP 已断开（USB 已交还）");
    redraw();
}

bool ui_mtp_ready(void) { return seedmtp_ready() != 0; }

/* MTP is mounted on demand: the server takes the USB stack, and the U 盘 page
 * wants the same controller, so nothing starts until the user asks for it. */
void ui_mtp_start(void) {
    if (seedmtp_ready()) return;
    /* 自己的 U 盘会话占着同一个 usb:hs，先放掉再交给 MTP。 */
    ui_usb_detach();
    STOP_REQ = false;
    snprintf(HEAD, sizeof(HEAD), "正在挂载 MTP");
    redraw();
    const bool ok = seedmtp_start();
    HEAD[0] = 0;
    if (ok) logline("MTP 已挂载");
    else logline("MTP 挂载失败");
    redraw();
}

void ui_mtp_draw(void) {
    /* 逻辑分辨率 1280x720 */
    const int x = 30, y = 166, w = 1220, h = 466;
    gfx_fill((Rect){x, y, w, h}, C_PANEL);
    const bool mtp_on = seedmtp_ready() != 0;
    const bool mtp_pc = seedmtp_connected() != 0;
    gfx_text(FONT_TITLE, x + 26, y + 20, C_TEXT, "MTP 传输");
    gfx_text_wrap(FONT_SMALL, x + 26, y + 62, w - 52, 2, C_DIM,
                  mtp_on ? "电脑上打开 Switch 的 MTP 盘：拖进「转换至SD」转入游戏库；拖进「安装至内置」直接将 .nup 安装到机身内存。"
                         : "MTP 现在是断开的。按 A 挂载后，电脑上才会出现 Switch 的 MTP 盘。");
    int yy = y + 108;
    char a[48], b2[48], buf[400];

    StreamSrc *ss = seedmtp_stream_active();
    uint64_t got = ss ? stream_written(ss) : 0;
    uint64_t tot = ss ? stream_size(ss) : 0;

    char nand_name[160] = "", nand_detail[400] = "";
    uint64_t nand_got = 0, nand_tot = 0;
    float nand_frac = -1.0f;
    double nand_bps = 0.0;
    int nand_state = 0;
    if (!ss) seedmtp_nand_status(nand_name, sizeof(nand_name), nand_detail, sizeof(nand_detail),
                                 &nand_got, &nand_tot, &nand_frac, &nand_bps, &nand_state);

    if (!ss && nand_state != 0) {
        const char *st_text = nand_state == 1 ? "正在接收 .nup（直装至内置）"
                            : nand_state == 2 ? "正在转换 .nup（直装至内置）"
                            : nand_state == 3 ? "正在直装至机身内存"
                            : nand_state == 4 ? "直装至机身内存完成"
                                              : "直装至机身内存失败";
        const uint32_t st_col = nand_state == 5 ? C_BAD : nand_state == 4 ? C_GOOD : C_ACCENT;
        gfx_text(FONT_BODY, x + 26, yy, st_col, st_text);
        yy += 34;

        if (nand_name[0]) {
            gfx_text_wrap(FONT_SMALL, x + 26, yy, w - 52, 1, C_TEXT, nand_name);
            yy += 26;
        }
        fmt_bytes(nand_got, a, sizeof(a));
        fmt_bytes(nand_tot, b2, sizeof(b2));
        if (nand_state >= 1 && nand_state <= 3 && nand_bps > 0.0) {
            snprintf(buf, sizeof(buf), "已接收 %s / %s（%.1f MB/s）", a, b2, nand_bps / 1048576.0);
        } else {
            snprintf(buf, sizeof(buf), "已接收 %s / %s", a, b2);
        }
        gfx_text(FONT_SMALL, x + 26, yy, C_TEXT, buf);
        yy += 30;

        float show_pc = nand_state == 1 ? (nand_tot ? (float)((double)nand_got / (double)nand_tot) : 0.0f)
                      : nand_state == 4 ? 1.0f
                                        : nand_frac;
        if (show_pc >= 0.0f) {
            double pc = (double)show_pc;
            if (pc < 0) pc = 0;
            if (pc > 1) pc = 1;
            Rect bar = {x + 26, yy, w - 52, 18};
            gfx_round(bar, 9, C_PANEL2);
            if (pc > 0.001) gfx_round((Rect){bar.x, bar.y, (int)(bar.w * pc), bar.h}, 9, st_col);
            snprintf(buf, sizeof(buf), "%.1f%%", pc * 100.0);
            gfx_text(FONT_SMALL, bar.x + bar.w - gfx_text_width(FONT_SMALL, buf), bar.y + 24, st_col, buf);
            yy += 52;
        } else yy += 6;

        int64_t nf = seedmtp_nand_free();
        fmt_bytes((uint64_t)vfs_free_space(VFS_SD), a, sizeof(a));
        if (nf >= 0) {
            fmt_bytes((uint64_t)nf, b2, sizeof(b2));
            snprintf(buf, sizeof(buf), "SD 剩余 %s      机身内存剩余 %s", a, b2);
        } else {
            snprintf(buf, sizeof(buf), "SD 剩余 %s", a);
        }
        gfx_text(FONT_SMALL, x + 26, yy, C_WARN, buf);
        yy += 30;

        if (nand_detail[0]) {
            gfx_text_wrap(FONT_SMALL, x + 26, yy, w - 52, 2, nand_state == 5 ? C_BAD : C_DIM, nand_detail);
        }
        return;
    }

    gfx_text(FONT_BODY, x + 26, yy,
             ss ? C_ACCENT : mtp_on ? C_TEXT : C_BAD,
             ss ? (stream_eof(ss) ? "接收完成" : "正在接收文件")
                : !mtp_on ? "MTP 未挂载"
                : mtp_pc ? "电脑已连接，空闲" : "已挂载，等电脑连上来");
    yy += 34;

    fmt_bytes(got, a, sizeof(a));
    if (tot) {
        fmt_bytes(tot, b2, sizeof(b2));
        snprintf(buf, sizeof(buf), "已接收 %s / %s", a, b2);
    } else {
        snprintf(buf, sizeof(buf), "已接收 %s（包大小还没报到）", a);
    }
    gfx_text(FONT_SMALL, x + 26, yy, C_TEXT, buf);
    yy += 30;

    if (tot) {
        double pc = (double)got / (double)tot;
        if (pc < 0) pc = 0; if (pc > 1) pc = 1;
        Rect bar = {x + 26, yy, w - 52, 18};
        gfx_round(bar, 9, C_PANEL2);
        if (pc > 0.001) gfx_round((Rect){bar.x, bar.y, (int)(bar.w * pc), bar.h}, 9, C_ACCENT);
        snprintf(buf, sizeof(buf), "%.1f%%", pc * 100.0);
        gfx_text(FONT_SMALL, bar.x + bar.w - gfx_text_width(FONT_SMALL, buf), bar.y + 24, C_ACCENT, buf);
        yy += 58;
    } else yy += 6;

    fmt_bytes((uint64_t)vfs_free_space(VFS_SD), b2, sizeof(b2));
    if (tot) {
        char c3[48];
        fmt_bytes(tot, c3, sizeof(c3));
        snprintf(buf, sizeof(buf), "SD 剩余 %s      实际需要 %s", b2, c3);
    } else {
        int64_t nf = seedmtp_nand_free();
        if (nf >= 0) {
            char c3[48];
            fmt_bytes((uint64_t)nf, c3, sizeof(c3));
            snprintf(buf, sizeof(buf), "SD 剩余 %s      机身内存剩余 %s", b2, c3);
        } else {
            snprintf(buf, sizeof(buf), "SD 剩余 %s      实际需要：等电脑把包大小报过来", b2);
        }
    }
    gfx_text(FONT_SMALL, x + 26, yy, C_WARN, buf);
    yy += 30;
    gfx_text(FONT_SMALL, x + 26, yy, C_DIM, "目标盘 转换至SD [convert] / 安装至内置 [install-nand]");
    yy += 34;

    if (PROG >= 0) {
        double pc = (double)PROG; if (pc < 0) pc = 0; if (pc > 1) pc = 1;
        Rect bar = {x + 26, yy, w - 52, 20};
        gfx_round(bar, 10, C_PANEL2);
        if (pc > 0.001) gfx_round((Rect){bar.x, bar.y, (int)(bar.w * pc), bar.h}, 10, C_ACCENT);
        snprintf(buf, sizeof(buf), "转换 %.1f%%", pc * 100.0);
        gfx_text(FONT_SMALL, bar.x + bar.w - gfx_text_width(FONT_SMALL, buf), bar.y + 24, C_ACCENT, buf);
        yy += 54;
        gfx_text_wrap(FONT_SMALL, x + 26, yy, w - 52, 2, C_TEXT, PROG_TEXT[0] ? PROG_TEXT : "转换中……");
    }
}


