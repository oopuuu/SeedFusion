// SPDX-License-Identifier: GPL-2.0-only
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <switch.h>
#include <switch/kernel/svc.h>

#include "aoc.h"
#include "convert.h"
#include "dlc_game.h"
#include "home.h"
#include "home_prebuild.h"
#include "gfx.h"
#include "i18n.h"
#include "model.h"
#include "mtpbridge.h"
#include "nsp.h"
#include "nup.h"
#include "nupkg.h"
#include "stage.h"
#include "titleinfo.h"
#include "users.h"
#include "util.h"
#include "usbmsc.h"
#include "usbmove.h"

#define C_BG_TOP HEX(0x171a23)
#define C_BG HEX(0x101218)
#define C_PANEL RGBA(255, 255, 255, 10)
#define C_PANEL2 RGBA(255, 255, 255, 18)
#define C_LINE HEX(0x2c313d)
#define C_RULE HEX(0x39404e)
#define C_SEL HEX(0x1b2532)
#define C_SEL_DLG HEX(0x253145)
#define C_DLG HEX(0x1f232c)
#define C_ACCENT HEX(0x35d6c8)
#define C_ACCENT_DK HEX(0x0b2a28)
#define C_GOOD HEX(0x35d6a7)
#define C_TEXT HEX(0xf4f6f8)
#define C_DIM HEX(0xa7adba)
#define C_FAINT HEX(0x707784)
#define C_WARN HEX(0xffb84a)
#define C_BAD HEX(0xff6b6b)
#define C_INFO HEX(0x8ea6ff)
#define C_DARK HEX(0x101218)
#define C_SCROLL HEX(0x596170)

static const Color SEL_RING[] = {HEX(0x35d6c8), HEX(0x42c8e8), HEX(0x5b9cff), HEX(0x7c9cff), HEX(0x5b9cff),
                                 HEX(0x42c8e8)};
#define SEL_RING_N ((int)(sizeof(SEL_RING) / sizeof(*SEL_RING)))

enum { TAB_LIBRARY, TAB_CONVERT, TAB_HOME, TAB_SAVES, TAB_MODS, TAB_MTP, TAB_USB, TAB_COUNT };
static const char *TAB_NAMES[TAB_COUNT] = {"游戏库", "转换", "主页", "存档", "模组", "MTP", "USB设备"};
typedef enum { DLG_NONE, DLG_CONFIRM, DLG_MESSAGE, DLG_PROGRESS, DLG_CHOOSE, DLG_USERS, DLG_HOSTS, DLG_HOMESTYLE,
               DLG_ICONS, DLG_HOME_PICK, DLG_HOME_ACTION, DLG_LINK, DLG_USB_TARGET, DLG_LANG, DLG_CHEATS } DlgKind;
typedef enum {
    ACT_NONE, ACT_SWITCH, ACT_BACKUP, ACT_RESTORE, ACT_COMPAT, ACT_COMPAT_REVERT, ACT_DLC_ADD, ACT_DLC_REMOVE, ACT_CONVERT,
    ACT_DELETE_DUMPS, ACT_SET_USER, ACT_ADD_HOST, ACT_MOVE, ACT_HOME_ADD, ACT_HOME_REMOVE, ACT_HOME_MOVE,
    ACT_HOME_CLEAN, ACT_HOME_DLC, ACT_HOME_UPDATE_PROMPT, ACT_HOME_RESTORE_LIST, ACT_HOME_REPAIR, ACT_MODS_APPLY,
    ACT_DELETE_GAME, ACT_ADOPT, ACT_LINK, ACT_USB_OUT, ACT_USB_IN, ACT_USB_PLAY
} Action;


static Rect g_dlg_rect;
static Rect g_tab_rects[TAB_COUNT];
static Rect g_lang_rect;
static Rect g_btn_rects[32];
static uint64_t g_btn_btns[32];
static int g_btn_n;
static Rect g_dlg_row_rects[24];
static int g_dlg_row_idx[24];
static int g_dlg_row_n;
static bool g_scroll_drag, g_list_drag, g_list_ignored, g_list_pinned;
static Rect g_scroll_area;
static int g_scroll_count, g_scroll_per;
static int g_list_base_px, g_list_base_y;
static Mutex g_usb_mutex;
static PlatThread *g_usb_thread;

typedef struct { bool app; int i; } HostRow;
typedef struct { int game, mod; } ModRow;
typedef char PathText[320];

#define HEAD_Y 86
#define FOOT_Y 648
#define EDGE_X 30
#define EDGE_W 1220
#define SIDE_X 44
#define SIDE_W 206
#define LIST_Y 166
#define LIST_H 466
#define LEFT_X 30
#define LEFT_W 650
#define RIGHT_X 710
#define RIGHT_W 540
#define INFO_H 38

static struct {
    Library lib;
    NspInfo *nsps;
    int nsp_count, nsp_cap, nsp_room;
    const char **nsp_paths, **nsp_sibs;
    int tab, sel[TAB_COUNT], scroll[TAB_COUNT], scroll_px[TAB_COUNT];
    DlgKind dlg;
    Action act;
    int act_arg;
    char act_path[320];
    int dlc_all_n;
    bool dlc_all;
    char dlg_title[128], dlg_body[1400];
    Color dlg_color;
    float prog;
    char prog_text[200];
    uint64_t prog_last;
    char keys_path[48];
    const char *title_keys;
    bool auto_compat;
    bool compat_auto_run;
    ConvertPlan plan;
    int plan_prog, choose_sel;
    bool allow_older;
    char home_base[320], home_update[320];
    HomeInstall home;
    bool home_ours;
    char home_stub[96];
    char home_nup[320];
    int hs_nsp, hs_sel;
    bool hs_icon_only;
    uint64_t hs_id;
    uint64_t hs_app;
    char hs_dump_name[128];
    char hs_name[128];
    bool hs_name_typed;
    uint32_t hs_store_languages;
    char hs_publisher[96];
    uint8_t *hs_icon;
    size_t hs_icon_n;
    char hs_icon_from[128];
    Image hs_preview;
    bool hs_has_dump_icon;
    Image hs_dump_preview;
    char hs_status[300];
    HomeInstall *home_installs;
    int home_count, home_cap;
    int *home_pick, home_pick_count, home_pick_sel, home_pick_top;
    int *link, link_cap, link_rows, link_sel, link_top, link_unknown, link_game;
    uint64_t link_program;
    bool *home_pick_added;
    int home_action_sel;
    int usb_tgt_sel;
    /* The language dialog: which title it is for, and what the list is showing. */
    int lang_sel, lang_top;
    bool lang_usb;
    int cheat_dlg_game, cheat_dlg_mod, cheat_dlg_sel, cheat_dlg_top;
    bool cheat_dlg_on[CHEAT_MAX_SECTIONS];
    char lang_id[24];
    char lang_name[80];
    int *home_dlc, home_dlc_n;
    bool home_remove_prompt;
    HomeWhere home_where;
    bool home_where_ok[2];
    int64_t home_where_free[2];
    char home_where_why[2][200];
    bool home_ok[2];
    char home_why[2][400];
    HomeInstall home_info[2];
    bool vl_hidden;
    VfsEntry *icons;
    int icon_count, icon_sel, icon_top;
    PathText *del_paths;
    uint64_t *del_ids;
    int del_n, del_cap, del_ids_cap;
    bool del_dlc;
    int64_t del_bytes;
    bool del_saves_offer;
    bool del_saves;
    bool del_lib;
    int del_lib_game;
    UserRow users[USERS_MAX];
    int user_count, user_sel;
    HostRow *host_rows;
    int host_row_count, host_row_cap, host_sel, host_top;
    AppEntry *apps;
    int app_count;
    ModSet *mod_sets;
    int mod_set_count, mod_set_cap, mod_kbase;
    ModRow *mod_rows;
    int mod_row_count, mod_row_cap;
    ModRow *cheat_rows;
    int cheat_row_count, cheat_row_cap;
    int mod_view;
    bool mods_loaded;
    KaihenTitle *ktitles;
    Game *kgames;
    int ktitle_count, kgame_cap;
    char move_id[24];
    bool move_play;
} U;

static int hs_rows(void) { return U.hs_icon_only ? 3 : 4; }
static int hs_row(int i) { return U.hs_icon_only && i ? i + 1 : i; }

static int text_h(int font, int w, const char *s) {
    gfx_clip((Rect){0, 0, 0, 0});
    int h = gfx_text_wrap(font, 0, 0, w, 0, 0, s);
    gfx_unclip();
    return h;
}

static void text_center(int font, Rect r, Color c, const char *s) {
    gfx_text(font, r.x + (r.w - gfx_text_width(font, s)) / 2, r.y + (r.h - gfx_line_height(font)) / 2, c, s);
}

static Color tint(Color c, unsigned a) { return (c & 0x00ffffffu) | ((Color)a << 24); }

static void hit_add(Rect r, uint64_t btn) {
    if (g_btn_n < 12) { g_btn_rects[g_btn_n] = r; g_btn_btns[g_btn_n] = btn; g_btn_n++; }
}

static bool hit_inside(Rect r, int x, int y) {
    return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

static bool face_button(const char *btn) { return strlen(btn) == 1 && btn[0] != 'L' && btn[0] != 'R'; }

static int glyph_w(const char *btn) {
    if (!strcmp(btn, "LR")) return 2 * glyph_w("L") + 6;
    return face_button(btn) ? 30 : 18 + gfx_text_width(FONT_BODY_BOLD, btn);
}

static int button_glyph(int x, int y, const char *btn, Color bg, Color fg) {
    if (!strcmp(btn, "LR")) {
        int w = button_glyph(x, y, "L", bg, fg);
        return w + 6 + button_glyph(x + w + 6, y, "R", bg, fg);
    }
    int w = glyph_w(btn);
    Rect r = {x, y, w, 30};
    gfx_round(r, 8, bg);
    text_center(FONT_BODY_BOLD, (Rect){r.x, r.y - 1, r.w, r.h}, fg, btn);
    return w;
}

static int hint_w(const char *btn, const char *label) { return glyph_w(btn) + 10 + gfx_text_width(FONT_BODY, label); }

static int hint(int x, int y, const char *btn, const char *label) {
    int w = button_glyph(x, y, btn, C_TEXT, C_DARK);
    gfx_text(FONT_BODY, x + w + 10, y + (30 - gfx_line_height(FONT_BODY)) / 2, C_TEXT, label);
    return hint_w(btn, label);
}

static int pill(int x, int y, const char *text, Color bg, Color fg) {
    int w = gfx_text_width(FONT_SMALL, text) + 22;
    gfx_round((Rect){x, y, w, 28}, 14, bg);
    gfx_text(FONT_SMALL, x + 11, y + 2, fg, text);
    return w;
}

static void action_button(Rect r, const char *btn, const char *label, bool primary, uint64_t action) {
    gfx_round(r, 16, primary ? tint(C_ACCENT, 26) : C_PANEL2);
    if (primary) gfx_round_outline(r, 16, 2, C_ACCENT);
    int gw = glyph_w(btn);
    int gy = r.y + (r.h - 30) / 2;
    button_glyph(r.x + 18, gy, btn, primary ? C_ACCENT : C_TEXT, C_DARK);
    gfx_text(FONT_BODY_BOLD, r.x + 18 + gw + 12, r.y + (r.h - gfx_line_height(FONT_BODY_BOLD)) / 2,
             primary ? C_TEXT : C_DIM, label);
    hit_add(r, action);
}

static void sel_frame(Rect r, Color fill) {
    for (int d = 3; d >= 1; d--) {
        Color glow[SEL_RING_N];
        for (int i = 0; i < SEL_RING_N; i++) glow[i] = tint(SEL_RING[i], (unsigned)(16 * (4 - d)));
        gfx_round_outline_conic((Rect){r.x - d, r.y - d, r.w + 2 * d, r.h + 2 * d}, 14 + d, 1, glow, SEL_RING_N);
    }
    gfx_round(r, 14, fill);
    gfx_round_outline_conic(r, 14, 3, SEL_RING, SEL_RING_N);
}

static void card_row(Rect r, bool sel, bool off) {
    if (!sel) gfx_round(r, 18, C_PANEL2);
    else if (off) {
        gfx_round(r, 18, C_SEL_DLG);
        gfx_round_outline(r, 18, 2, C_FAINT);
    } else sel_frame(r, C_SEL_DLG);
}

static void list_rows(Rect area, int rowh, int first, int count, int per, int sel, int px) {
    int n = count - first;
    int maxn = per + (px < 0 ? 1 : 0);
    if (n > maxn) n = maxn;
    for (int k = 0; k + 1 < n; k++)
        if (first + k != sel && first + k + 1 != sel)
            gfx_fill((Rect){area.x + 14, area.y + (k + 1) * rowh + px - 1, area.w - 28, 1}, C_LINE);
    if (sel >= first && sel < first + n) sel_frame((Rect){area.x, area.y + (sel - first) * rowh + px, area.w, rowh}, C_SEL);
}

static uint32_t hash_str(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static void initials(const char *name, char out[4]) {
    int n = 0;
    bool start = true;
    for (const char *p = name; *p && n < 2; p++) {
        bool alnum = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9');
        if (alnum && start) out[n++] = (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : *p;
        start = !alnum;
    }
    out[n] = 0;
}

static void game_icon(const Game *g, Rect r, bool big) {
    const Image *img = big ? &g->icon_big : &g->icon_small;
    int rad = big ? 16 : 10;
    if (img->px) { gfx_image(img, r, rad, 255); return; }
    static const Color tones[] = {HEX(0x3f6b55), HEX(0x4d5b8a), HEX(0x7a4e6b), HEX(0x80643a), HEX(0x3d6f7a), HEX(0x6a4f8c)};
    Color c = g->builtin ? HEX(0x2f6b45) : tones[hash_str(g->id) % (sizeof(tones) / sizeof(*tones))];
    gfx_round(r, rad, c);
    char ini[4];
    initials(g->name, ini);
    text_center(big ? FONT_HERO : FONT_BODY_BOLD, r, RGBA(255, 255, 255, 230), ini);
}

static void status_style(const Game *g, const char **label, Color *c) {
    if (g->builtin) { *label = "宿主游戏"; *c = C_GOOD; return; }
    if (g->unknown) { *label = "未识别"; *c = C_WARN; return; }
    const char *s = g->status;
    if (!strcmp(s, "plays")) { *label = "可运行"; *c = C_GOOD; }
    else if (!strcmp(s, "partial")) { *label = "部分可用"; *c = C_WARN; }
    else if (!strcmp(s, "crashes") || !strcmp(s, "broken")) { *label = "不可用"; *c = C_BAD; }
    else { *label = "尚未测试"; *c = C_INFO; }
}

static void ensure_visible(int tab, int count, int per_page) {
    int *sel = &U.sel[tab], *top = &U.scroll[tab];
    if (*sel >= count) *sel = count - 1;
    if (*sel < 0) *sel = 0;
    int old = *top;
    if (*sel < *top) *top = *sel;
    if (*sel >= *top + per_page) *top = *sel - per_page + 1;
    if (*top < 0) *top = 0;
    /* Snapped to a whole row: drop any partial-row offset left by a drag. */
    if (*top != old) U.scroll_px[tab] = 0;
}

/* The game library list scrolls in pixels (like Sphaira's List): the position is
 * a single number P in [0, (rows-per)*rowh]; the row index is P/rowh and the
 * remainder P%rowh is how much of that row is hidden above the list top. Row i
 * is drawn at LIST_Y + i*rowh - P. */
#define LIB_ROW_H 88
static int lib_per(void) { return (LIST_H - 8) / LIB_ROW_H; }
static int lib_max_px(int rows) {
    int span = rows - lib_per();
    return span > 0 ? span * LIB_ROW_H : 0;
}
static int lib_px(void) { return U.scroll[TAB_LIBRARY] * LIB_ROW_H + U.scroll_px[TAB_LIBRARY]; }
static void lib_set_px(int px, int rows) {
    int maxp = lib_max_px(rows);
    if (px < 0) px = 0;
    if (px > maxp) px = maxp;
    U.scroll[TAB_LIBRARY] = px / LIB_ROW_H;
    U.scroll_px[TAB_LIBRARY] = px % LIB_ROW_H;
}

static void scrollbar(Rect area, int top, int count, int per_page) {
    if (count <= per_page) return;
    int h = area.h * per_page / count, y = area.y + (area.h - h) * top / (count - per_page);
    gfx_round((Rect){area.x + area.w + 6, y, 4, h}, 2, C_SCROLL);
}

static bool scrollbar_hit(Rect area, int x, int y) {
    return x >= area.x + area.w - 2 && x <= area.x + area.w + 14 && y >= area.y && y <= area.y + area.h;
}

static int scrollbar_target_top(Rect area, int y, int count, int per_page) {
    if (count <= per_page) return 0;
    int span = count - per_page;
    int t = (int)((long long)(y - area.y) * span / area.h);
    if (t < 0) t = 0;
    if (t > span) t = span;
    return t;
}

static void panel(Rect r) { gfx_round(r, 16, C_PANEL); }

static int home_whole(uint64_t app) {
    for (int i = 0; i < U.home_count; i++)
        if (U.home_installs[i].app_id == app && !U.home_installs[i].files_sd) return i;
    return -1;
}

static int dlc_count(const Game *g) {
    int n = g->dlc && g->dlc[0] ? 1 : 0;
    for (const char *p = g->dlc; p && *p; p++) n += *p == ',';
    return n;
}

static void info_row(int x, int y, int w, const char *key, const char *val, Color vc) {
    gfx_text(FONT_SMALL, x, y + (INFO_H - gfx_line_height(FONT_SMALL)) / 2, C_DIM, key);
    int vy = y + (INFO_H - gfx_line_height(FONT_BODY)) / 2, room = w - 140, vw = gfx_text_width(FONT_BODY, val);
    if (vw > room) gfx_text_ellipsis(FONT_BODY, x + 140, vy, room, vc, val);
    else gfx_text(FONT_BODY, x + w - vw, vy, vc, val);
    gfx_fill((Rect){x, y + INFO_H - 1, w, 1}, C_LINE);
}

static void notice(Rect r, Color accent, const char *title, const char *body) {
    gfx_round(r, 12, tint(accent, 30));
    gfx_round((Rect){r.x, r.y + 12, 4, r.h - 24}, 2, accent);
    int y = r.y + 12;
    if (title) {
        gfx_text(FONT_BODY_BOLD, r.x + 20, y, accent, title);
        y += gfx_line_height(FONT_BODY_BOLD) + 2;
    }
    int lines = (r.y + r.h - y - 8) / gfx_line_height(FONT_SMALL);
    gfx_text_wrap(FONT_SMALL, r.x + 20, y, r.w - 36, lines < 1 ? 1 : lines, C_DIM, body);
}

static int notice_height(int w, const char *title, const char *body) {
    return 26 + (title ? gfx_line_height(FONT_BODY_BOLD) + 2 : 0) + text_h(FONT_SMALL, w - 36, body);
}
static void notice_bottom(int x, int bottom, int w, Color accent, const char *title, const char *body) {
    int h = notice_height(w, title, body);
    notice((Rect){x, bottom - h, w, h}, accent, title, body);
}

static int mods_on(const ModSet *s) {
    int n = 0;
    for (int i = 0; i < s->count; i++) n += s->mods[i].on && !s->mods[i].problem[0];
    return n;
}

static const KaihenTitle *row_kaihen(int game) {
    return game >= U.mod_kbase && game - U.mod_kbase < U.ktitle_count ? &U.ktitles[game - U.mod_kbase] : NULL;
}
static const Game *row_game(int game) { return row_kaihen(game) ? &U.kgames[game - U.mod_kbase] : &U.lib.games[game]; }
static const char *row_blocker(int game) {
    return row_kaihen(game) ? lib_kaihen_blocker(&U.lib, row_kaihen(game)) : lib_mods_blocker(&U.lib, game);
}

static void compat_text(const Game *g, char *out, size_t n, Color *c) {
    const CompatInfo *ci = &g->compat;
    switch (ci->state) {
    case COMPAT_ST_APPLIED:
        snprintf(out, n, "已应用 %d 项（系统 %s）", ci->changes, ci->version);
        *c = C_GOOD;
        break;
    case COMPAT_ST_NONE: snprintf(out, n, "无需补丁"); *c = C_TEXT; break;
    case COMPAT_ST_PENDING:
        snprintf(out, n, "尚未应用 %d 项：按 X", ci->changes);
        *c = C_WARN;
        break;
    case COMPAT_ST_NO_PATCHER: snprintf(out, n, "补丁器尚未拷贝：按 X"); *c = C_WARN; break;
    case COMPAT_ST_FAILED:
        if (!strncmp(ci->note, "已停止", 11)) { snprintf(out, n, "已停止：按 X 重新运行"); *c = C_WARN; }
        else { snprintf(out, n, "失败：%s", ci->note); *c = C_BAD; }
        break;
    default: snprintf(out, n, "尚未检查：按 X"); *c = C_DIM; break;
    }
}

static int find_game(const char *id) {
    for (int i = 0; i < U.lib.count; i++)
        if (!strcmp(U.lib.games[i].id, id)) return i;
    return -1;
}

static bool nsp_room(int need) {
    if (need <= U.nsp_room) return true;
    int *pick = realloc(U.home_pick, (size_t)need * sizeof(int));
    if (pick) U.home_pick = pick;
    bool *added = realloc(U.home_pick_added, (size_t)need * sizeof(bool));
    if (added) U.home_pick_added = added;
    int *dlc = realloc(U.home_dlc, (size_t)need * sizeof(int));
    if (dlc) U.home_dlc = dlc;
    const char **paths = realloc(U.nsp_paths, (size_t)need * sizeof(char *));
    if (paths) U.nsp_paths = paths;
    const char **sibs = realloc(U.nsp_sibs, (size_t)need * sizeof(char *));
    if (sibs) U.nsp_sibs = sibs;
    if (!pick || !added || !dlc || !paths || !sibs) return false;
    U.nsp_room = need;
    return true;
}

static bool del_add(const char *path) {
    if (!grow(&U.del_paths, &U.del_cap, U.del_n + 1, sizeof(*U.del_paths))) return false;
    snprintf(U.del_paths[U.del_n++], sizeof(*U.del_paths), "%s", path);
    return true;
}

/* ---- 库页里合并显示的 U 盘库 -------------------------------------------
 * The drive keeps the very same layout as the card: games/<id>/ with the game
 * files inside. When it is mounted those directories are appended to the list,
 * so one page shows both sides and R3 moves a game across. */
#define UG_MAX 96
static char g_ug_id[UG_MAX][24];
static char g_ug_name[UG_MAX][128];
static char g_ug_pub[UG_MAX][64];
static char g_ug_ver[UG_MAX][24];
static Image g_ug_icon[UG_MAX];
static int64_t g_ug_size[UG_MAX];
static int g_ug_n;
/* The big plate for the selected drive game is decoded only when it is picked:
 * one 176px image at a time instead of one per folder on the drive. */
static Image g_ug_big;
static char g_ug_big_id[24];
static bool g_ug_big_tried;

static int lib_rows(void) { return U.lib.count + g_ug_n; }
static bool row_usb(int i) { return i >= U.lib.count && i < U.lib.count + g_ug_n; }

static int64_t usb_game_size(const char *id) {
    char dir[320];
    snprintf(dir, sizeof(dir), "/games/%s", id);
    VfsEntry *e;
    int n;
    if (usbmsc_list(dir, &e, &n) != 0) return -1;
    int64_t t = 0;
    for (int i = 0; i < n; i++)
        if (!e[i].is_dir) t += e[i].size;
    free(e);
    return t;
}

static void ug_icons_clear(void) {
    for (int i = 0; i < UG_MAX; i++) img_free(&g_ug_icon[i]);
    img_free(&g_ug_big);
    g_ug_big_id[0] = 0;
    g_ug_big_tried = false;
}

static void ug_scan(void) {
    ug_icons_clear();
    for (int i = 0; i < UG_MAX; i++) g_ug_size[i] = -1;
    g_ug_n = 0;
    if (!usbmsc_ready()) return;
    g_ug_n = usbmove_ids(g_ug_id, g_ug_name, g_ug_pub, g_ug_ver, UG_MAX);
    for (int i = 0; i < g_ug_n; i++) {
        g_ug_size[i] = usb_game_size(g_ug_id[i]);
        void *jpg;
        size_t jn;
        if (!usbmove_icon(g_ug_id[i], &jpg, &jn)) continue;
        Image full;
        if (img_decode_jpeg(jpg, (int)jn, &full)) {
            img_scale(&full, 72, 72, &g_ug_icon[i]);
            img_free(&full);
        }
        free(jpg);
    }
    if (g_ug_n) app_log("U盘库：%d 个游戏目录", g_ug_n);
}

static void lib_enter(void);
static void reload(void) {
    char keep[24] = {0};
    if (U.lib.count && U.sel[TAB_LIBRARY] >= 0 && U.sel[TAB_LIBRARY] < U.lib.count)
        snprintf(keep, sizeof(keep), "%s", U.lib.games[U.sel[TAB_LIBRARY]].id);
    lib_load(&U.lib);
    U.mods_loaded = false;
    int i = keep[0] ? find_game(keep) : -1;
    U.sel[TAB_LIBRARY] = i >= 0 ? i : (lib_active(&U.lib) >= 0 ? lib_active(&U.lib) : 0);
    U.nsp_count = nsp_scan(&U.nsps, &U.nsp_cap);
    if (!nsp_room(U.nsp_count + 1)) U.nsp_count = U.nsp_room ? U.nsp_room - 1 : 0;
    U.home_count = home_list(&U.home_installs, &U.home_cap);
    U.vl_hidden = home_updates_hidden();
    if (U.sel[TAB_HOME] >= U.home_count + 1) U.sel[TAB_HOME] = U.home_count ? U.home_count - 1 : 0;
    bool named = false;
    for (int i = 0; i < U.nsp_count; i++) {
        NspInfo *n = &U.nsps[i];
        if (n->name[0] || n->kind == NSP_DLC || !n->title_id) continue;
        snprintf(n->name, sizeof(n->name), "%s", lib_console_name(nsp_base_id(n->title_id)));
        named |= n->name[0] != 0;
    }
    if (named) nsp_sort(U.nsps, U.nsp_count);
    char own_keys[SS_PATH_MAX + 12];
    snprintf(own_keys, sizeof(own_keys), "%s/prod.keys", SS_ROOT);
    const char *KEYS[] = {"/switch/prod.keys", own_keys};
    U.keys_path[0] = 0;
    for (size_t k = 0; k < sizeof(KEYS) / sizeof(*KEYS); k++) {
        bool d;
        if (vfs_stat(VFS_SD, KEYS[k], &d, NULL) == 0 && !d) { snprintf(U.keys_path, sizeof(U.keys_path), "%s", KEYS[k]); break; }
    }
    U.title_keys = title_keys_path();
    ug_scan();
    if (U.sel[TAB_LIBRARY] >= lib_rows()) U.sel[TAB_LIBRARY] = lib_rows() ? lib_rows() - 1 : 0;
}

static void open_users(void);
static void open_hosts(void);

void ui_init(void) {
    memset(&U, 0, sizeof(U));
    i18n_init();
    mutexInit(&g_usb_mutex);
    reload();
    /* The library is the first page: pick the drive up now so its games are in
     * the list from the start, not only after paging away and back. */
    lib_enter();
    U.auto_compat = true;
    if (!U.lib.play_user_set) {
        U.tab = TAB_SAVES;
        open_users();
    } else if (!U.lib.host_chosen) open_hosts();
}

void ui_exit(void) {
    if (g_usb_thread) { plat_thread_join(g_usb_thread); g_usb_thread = NULL; }
    lib_free(&U.lib);
    free(U.hs_icon);
    img_free(&U.hs_preview);
    img_free(&U.hs_dump_preview);
    free(U.icons);
}

static void message(Color c, const char *title, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#include <stdarg.h>
static void message(Color c, const char *title, const char *fmt, ...) {
    U.dlg = DLG_MESSAGE;
    U.dlg_color = c;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "%s", title);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(U.dlg_body, sizeof(U.dlg_body), fmt, ap);
    va_end(ap);
}

static int user_pitch(void) { return U.user_count > 5 ? 50 : 58; }

#define HOST_ROWS 6

static void host_line(int i, char *out, size_t n) {
    const Library *L = &U.lib;
    const Host *h = &L->hs.list[i];
    const char *game = "自身";
    for (int k = 0; k < L->count; k++)
        if (!L->games[k].builtin && L->games[k].host == i) game = L->games[k].name;
    snprintf(out, n, "%s%s%s", game,
             !h->klfs ? (L->hs.klfs_on ? "  \\xe2\\x80\\xa2  需要更新的 kaiHEN" : "  \\xe2\\x80\\xa2  需要 kaiHEN 的 LayeredFS") : "",
             L->play_user_set && !h->user_save ? "  \\xe2\\x80\\xa2  游玩用户尚无存档" : "");
}

static bool home_code_only(const HomeInstall *h);
static bool home_broken(const HomeInstall *h);

/* ZL 在库页：给选中的游戏挑一个「它以为自己在跑的语言」。第一项是「跟着主机
 * 走」，也就是以前的做法；其余告诉游戏这就是系统语言。中文那几个正是港版
 * 中文包放行的码，遇到「进得去、一个字都没有」的游戏先试它。 */
static const char *const LIB_LANGS[] = {"", "zh-Hans", "zh-Hant", "zh-CN", "zh-TW", "en-US",
                                        "ja", "ko", "fr", "de", "es", "it", "ru", "pt", "nl", "ar"};
#define LIB_LANG_COUNT ((int)(sizeof(LIB_LANGS) / sizeof(*LIB_LANGS)))

static const char *lib_lang_label(const char *c) {
    if (!c[0]) return "跟着主机";
    if (!strcmp(c, "zh-Hans")) return "简体中文";
    if (!strcmp(c, "zh-Hant")) return "繁体中文";
    if (!strcmp(c, "zh-CN")) return "中文（大陆）";
    if (!strcmp(c, "zh-TW")) return "中文（台湾）";
    if (!strcmp(c, "en-US")) return "英语";
    if (!strcmp(c, "ja")) return "日语";
    if (!strcmp(c, "ko")) return "韩语";
    if (!strcmp(c, "fr")) return "法语";
    if (!strcmp(c, "de")) return "德语";
    if (!strcmp(c, "es")) return "西班牙语";
    if (!strcmp(c, "it")) return "意大利语";
    if (!strcmp(c, "ru")) return "俄语";
    if (!strcmp(c, "pt")) return "葡萄牙语";
    if (!strcmp(c, "nl")) return "荷兰语";
    if (!strcmp(c, "ar")) return "阿拉伯语";
    return c;
}

static ModInfo *cheat_dlg_cur(void) {
    if (U.cheat_dlg_game < 0 || U.cheat_dlg_game >= U.mod_set_count) return NULL;
    ModSet *s = &U.mod_sets[U.cheat_dlg_game];
    if (U.cheat_dlg_mod < 0 || U.cheat_dlg_mod >= s->count) return NULL;
    return &s->mods[U.cheat_dlg_mod];
}

static int cheat_dlg_count(void) {
    ModInfo *m = cheat_dlg_cur();
    return m && m->is_pchtxt ? m->cheat_count : 0;
}

static bool cheat_dlg_save(void) {
    ModInfo *m = cheat_dlg_cur();
    if (!m) return false;
    const KaihenTitle *kt = row_kaihen(U.cheat_dlg_game);
    bool ok = kt ? mods_cheat_save(kt->rec, m->name, U.cheat_dlg_on, m->cheat_count)
                 : lib_mods_cheat_save(&U.lib, U.cheat_dlg_game, m->name, U.cheat_dlg_on, m->cheat_count);
    if (ok) {
        bool any = false;
        for (int i = 0; i < m->cheat_count && i < CHEAT_MAX_SECTIONS; i++) {
            m->cheats[i].on = U.cheat_dlg_on[i];
            any |= U.cheat_dlg_on[i];
        }
        m->on = any;
    }
    return ok;
}

static void draw_dialog(void) {
    if (U.dlg == DLG_NONE) return;
    g_btn_n = 0;
    gfx_fill((Rect){0, 0, SCREEN_W, SCREEN_H}, RGBA(0, 0, 0, 165));
    int w = U.dlg == DLG_CONFIRM && U.act == ACT_HOME_ADD ? 880 : 760, pad = 36;
    int body_h = U.dlg == DLG_PROGRESS ? 96 : U.dlg == DLG_CHOOSE ? 58 * U.plan.count + 40
               : U.dlg == DLG_USERS ? user_pitch() * U.user_count + 40 + 66
               : U.dlg == DLG_HOSTS ? 58 * (U.host_row_count < HOST_ROWS ? U.host_row_count : HOST_ROWS) + 40
               : U.dlg == DLG_HOMESTYLE ? 58 * hs_rows() + 40
               : U.dlg == DLG_ICONS ? 58 * (U.icon_count < HOST_ROWS ? U.icon_count : HOST_ROWS) + 40
               : U.dlg == DLG_HOME_PICK ? 58 * (U.home_pick_count < HOST_ROWS ? U.home_pick_count : HOST_ROWS) + 40
               : U.dlg == DLG_HOME_ACTION ? 58 * 7 + 40
               : U.dlg == DLG_LINK ? 58 * (U.link_rows < HOST_ROWS ? U.link_rows : HOST_ROWS) + 40
               : U.dlg == DLG_USB_TARGET ? 58 * 3 + 40
               : U.dlg == DLG_LANG ? 58 * 4 + 40
               : U.dlg == DLG_CHEATS ? 58 * (cheat_dlg_count() < HOST_ROWS ? cheat_dlg_count() : HOST_ROWS) + 40
               : text_h(FONT_BODY, w - pad * 2, U.dlg_body);
    if (body_h > 400 && U.dlg != DLG_USERS && U.dlg != DLG_HOME_ACTION) body_h = 400;
    int h = pad + 44 + body_h + (U.dlg == DLG_PROGRESS ? 24 : 100);
    Rect r = {(SCREEN_W - w) / 2, (SCREEN_H - h) / 2, w, h};
    g_dlg_rect = r;
    gfx_round((Rect){r.x - 1, r.y - 1, r.w + 2, r.h + 2}, 20, RGBA(255, 255, 255, 28));
    gfx_round(r, 20, C_DLG);
    Color tc = U.dlg_color == C_WARN || U.dlg_color == C_BAD ? U.dlg_color : C_TEXT;
    gfx_text_ellipsis(FONT_TITLE, r.x + pad, r.y + pad + 2, w - pad * 2, tc, U.dlg_title);
    int y = r.y + pad + 52;
    if (U.dlg == DLG_PROGRESS) {
        Rect bar = {r.x + pad, y + 8, w - pad * 2, 14};
        gfx_round(bar, 7, C_PANEL2);
        if (U.prog >= 0) {
            int fw = (int)((float)bar.w * (U.prog > 1 ? 1 : U.prog));
            if (fw > 14) gfx_round((Rect){bar.x, bar.y, fw, bar.h}, 7, U.dlg_color);
            char pct[16];
            snprintf(pct, sizeof(pct), "%d%%", (int)(U.prog * 100 + 0.5f));
            gfx_text(FONT_BODY_BOLD, bar.x + bar.w - gfx_text_width(FONT_BODY_BOLD, pct), y + 34, C_TEXT, pct);
        }
        gfx_text_ellipsis(FONT_SMALL, bar.x, y + 38, bar.w - 90, C_DIM, U.prog_text);
        gfx_text(FONT_SMALL, bar.x, y + 70, C_FAINT, "请勿关机或关闭 SeedFusion。");
        return;
    }
    int by = r.y + h - pad - 30, bx = r.x + w - pad;
    gfx_fill((Rect){r.x + pad, by - 16, w - pad * 2, 1}, C_LINE);
    if (U.dlg == DLG_CHOOSE) {
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM, "此文件包含多个游戏，请选择一个。");
        for (int i = 0; i < U.plan.count; i++) {
            const ConvertProgram *p = &U.plan.programs[i];
            Rect row = {r.x + pad, y + 32 + 58 * i, w - pad * 2, 52};
            card_row(row, i == U.choose_sel, false);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, p->name);
            char sub[200];
            snprintf(sub, sizeof(sub), "%016llX%s%s", (unsigned long long)p->program_id,
                     p->note[0] ? "  \xe2\x80\xa2  " : "", p->note);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, sub);
        }
        bx -= hint_w("B", "取消");
        hint(bx, by, "B", "取消");
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_HOMESTYLE) {
        int rw = w - pad * 2 - 140;
        char title[4][200], sub[4][220];
        bool only = U.hs_icon_only, dump_icon = only || U.hs_has_dump_icon;
        snprintf(title[0], sizeof(title[0]), "%s",
                 only || U.hs_name_typed ? "下载图标" : "下载名称与图标");
        snprintf(sub[0], sizeof(sub[0]), only ? "来自任天堂美区商店页面"
                 : U.hs_name_typed ? "图标与语言，来自任天堂美区商店页面"
                 : "名称来自 switchbrew.org；图标与语言来自任天堂商店");
        snprintf(title[1], sizeof(title[1]), "名称：%s", U.hs_name[0] ? U.hs_name : U.hs_dump_name);
        bool s2e_replace = !U.hs_name_typed && U.hs_name[0] && (U.hs_id >> 56) == 0x04 &&
                           strstr(U.hs_name, "Switch 2") && !strstr(U.hs_dump_name, "Switch 2");
        snprintf(sub[1], sizeof(sub[1]), "%s", U.hs_name_typed ? "手动输入，适用于所有语言"
                 : s2e_replace ? "已下载，替换 Switch 1 名称"
                 : U.hs_name[0] ? "已下载，用于本体无名称的语言"
                 : "取自文件。A：输入名称");
        snprintf(title[2], sizeof(title[2]), "图标：%s", U.hs_icon ? U.hs_icon_from
                 : U.hs_app ? "添加时使用的图标" : dump_icon ? "文件自带" : "文件自带，否则 SeedSwap 自带");
        snprintf(sub[2], sizeof(sub[2]), "A：来自 SD:%s/" TITLEINFO_ICON_DIR_NAME, SS_ROOT);
        snprintf(title[3], sizeof(title[3]), "继续");
        if (U.hs_app)
            snprintf(sub[3], sizeof(sub[3]), "%s",
                     U.hs_icon ? "将此图标用于主页" : "恢复为添加时的图标");
        else snprintf(sub[3], sizeof(sub[3]), "用此%s 将游戏添加到主页", only ? "icon" : "名称与图标");
        for (int i = 0; i < hs_rows(); i++) {
            Rect row = {r.x + pad, y + 32 + 58 * i, rw, 52};
            card_row(row, i == U.hs_sel, false);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, title[hs_row(i)]);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, sub[hs_row(i)]);
        }
        Rect pv = {r.x + w - pad - 120, y + 32, 120, 120};
        const Image *pv_img = U.hs_preview.px ? &U.hs_preview : U.hs_dump_preview.px ? &U.hs_dump_preview : NULL;
        if (pv_img) gfx_image(pv_img, pv, 16, 255);
        else {
            gfx_round(pv, 16, C_PANEL2);
            gfx_text_ellipsis(FONT_SMALL, pv.x + 12, pv.y + 48, pv.w - 24, C_FAINT,
                              U.hs_app ? "添加时" : dump_icon ? "文件自带图标" : "默认图标");
        }
        if (U.hs_status[0])
            gfx_text_wrap(FONT_SMALL, r.x + pad, y + 32 + 58 * hs_rows() + 2, w - pad * 2, 2, C_WARN, U.hs_status);
        bx -= hint_w("B", "取消");
        hint(bx, by, "B", "取消");
        if ((hs_row(U.hs_sel) == 1 && U.hs_name[0]) || (hs_row(U.hs_sel) == 2 && U.hs_icon)) {
            bx -= 28 + hint_w("X", "默认");
            hint(bx, by, "X", "默认");
        }
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_ICONS) {
        char where[160];
        snprintf(where, sizeof(where), "SD:%s/ 中的图片" TITLEINFO_ICON_DIR_NAME "（裁为正方形，384×384）",
                 SS_ROOT);
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM, where);
        for (int k = 0; k < HOST_ROWS && U.icon_top + k < U.icon_count; k++) {
            int i = U.icon_top + k;
            Rect row = {r.x + pad, y + 32 + 58 * k, w - pad * 2, 52};
            card_row(row, i == U.icon_sel, false);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, U.icons[i].name);
            char sz[32];
            fmt_bytes(U.icons[i].size, sz, sizeof(sz));
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, sz);
        }
        bx -= hint_w("B", "返回");
        hint(bx, by, "B", "返回");
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_HOME_PICK) {
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM, "选择要放到主菜单的游戏文件。");
        for (int k = 0; k < HOST_ROWS && U.home_pick_top + k < U.home_pick_count; k++) {
            int i = U.home_pick_top + k;
            const NspInfo *n = &U.nsps[U.home_pick[i]];
            bool added = U.home_pick_added[i];
            Rect row = {r.x + pad, y + 32 + 58 * k, w - pad * 2, 52};
            card_row(row, i == U.home_pick_sel, added);
            if (added && i != U.home_pick_sel) gfx_round(row, 14, RGBA(0, 0, 0, 75));
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, added ? C_FAINT : C_TEXT,
                              n->name[0] ? n->name : n->file);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, added ? C_FAINT : C_DIM, n->path);
        }
        bx -= hint_w("B", "取消");
        hint(bx, by, "B", "取消");
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_LINK) {
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM, "辨认它是哪个游戏，或作为新游戏添加。");
        for (int k = 0; k < HOST_ROWS && U.link_top + k < U.link_rows; k++) {
            int i = U.link_top + k;
            Rect row = {r.x + pad, y + 32 + 58 * k, w - pad * 2, 52};
            card_row(row, i == U.link_sel, false);
            const char *title = "库中没有的游戏", *sub = "原样作为新游戏添加。";
            char st[120];
            if (i > 0) {
                const Game *x = &U.lib.games[U.link[i - 1]];
                bool same = U.link_program && x->title_id == U.link_program;
                snprintf(st, sizeof(st), "%s%s", same ? "同一游戏。" : "",
                         x->parked ? "库中的副本将被删除。" : "文件已缺失。");
                title = x->name, sub = st;
            }
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, title);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, sub);
        }
        bx -= hint_w("B", "取消");
        hint(bx, by, "B", "取消");
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_HOME_ACTION) {
        char dlc[80];
        if (U.home_dlc_n) snprintf(dlc, sizeof(dlc), "SD 卡上有 %d 个新 DLC 文件%s。", U.home_dlc_n,
                                   U.home_dlc_n == 1 ? "" : "s");
        else snprintf(dlc, sizeof(dlc), "SD 卡上没有它的新 DLC。");
        bool to_nand = U.home.where == HOME_SD, code_only = home_code_only(&U.home), broken = home_broken(&U.home);
        char move_sub[200];
        if (broken)
            snprintf(move_sub, sizeof(move_sub), "用宿主签名在机身内存中重新安装。");
        else if (code_only && to_nand)
            snprintf(move_sub, sizeof(move_sub), "从库中副本把整个游戏安装到机身内存。");
        else if (code_only)
            snprintf(move_sub, sizeof(move_sub), "仅主页部分移动；游戏文件留在库中。");
        else
            snprintf(move_sub, sizeof(move_sub), "已安装的文件复制到该处，再从原存储移除。");
        const char *labels[7] = {"从主页移除", "隐藏更新提示", "更换图标", "添加 DLC",
                                 broken ? "修复安装" : to_nand ? "移动到机身内存" : "移动到 SD 卡",
                                 "删除残留文件", "修复主页条目"};
        const char *subs[7] = {"该处的存档会保留。", "主页将不再提示更新。",
                               "下载一个或选择一张图片。", dlc, move_sub,
                               "此安装不再需要的本体文件与库中副本。",
                               "主页提示数据损坏时使用。"};
        for (int i = 0; i < 7; i++) {
            Rect row = {r.x + pad, y + 32 + 58 * i, w - pad * 2, 52};
            card_row(row, i == U.home_action_sel, false);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, labels[i]);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, subs[i]);
        }
        bx -= hint_w("B", "取消");
        hint(bx, by, "B", "取消");
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_USB_TARGET) {
        int64_t free_now = usbmsc_free();
        char free_s[32];
        if (free_now > 0) fmt_bytes((uint64_t)free_now, free_s, sizeof(free_s));
        else snprintf(free_s, sizeof(free_s), "读不到");
        char sub0[240], sub2[240];
        snprintf(sub0, sizeof(sub0), "直接写在盘上（盘剩 %s），卡上不占空间，比卡还大的游戏也能转。", free_s);
        if (U.home_where_ok[HOME_NAND] && U.home_where_free[HOME_NAND] > 0) {
            char nand_s[32];
            fmt_bytes((uint64_t)U.home_where_free[HOME_NAND], nand_s, sizeof(nand_s));
            snprintf(sub2, sizeof(sub2), "直接安装到机身内存（剩 %s），不占 SD 卡双倍空间。", nand_s);
        } else {
            snprintf(sub2, sizeof(sub2), "机身内存暂不可用：%s",
                     U.home_where_why[HOME_NAND][0] ? U.home_where_why[HOME_NAND] : "无法访问");
        }
        gfx_text_ellipsis(FONT_SMALL, r.x + pad, y, w - pad * 2, C_DIM, U.dlg_body);
        const char *labels[3] = {"转换至 U 盘", "转换至 SD 卡", "直装至机身内存"};
        const char *subs[3] = {sub0, "转进 SD 卡的库；盘上这个包原样留着。转完在库页里跑。", sub2};
        for (int i = 0; i < 3; i++) {
            Rect row = {r.x + pad, y + 32 + 58 * i, w - pad * 2, 52};
            card_row(row, i == U.usb_tgt_sel, false);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, labels[i]);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, subs[i]);
        }
        bx -= hint_w("B", "取消");
        hint(bx, by, "B", "取消");
        bx -= 28 + hint_w("A", "确定");
        hint(bx, by, "A", "确定");
        return;
    }
    if (U.dlg == DLG_LANG) {
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM,
                 U.lang_usb ? "下次从盘上启动它时，游戏问到的语言就是这个。"
                            : "下次启动它时，游戏问到的语言就是这个。");
        const char *cur = lib_language(U.lang_id);
        const int lang_cols = 4, lang_gap = 16;
        const int card_w = (w - pad * 2 - (lang_cols - 1) * lang_gap) / lang_cols;
        const int card_h = 52, pitch = 58;
        for (int i = 0; i < LIB_LANG_COUNT; i++) {
            int col = i % lang_cols, row = i / lang_cols;
            Rect card = {r.x + pad + col * (card_w + lang_gap), y + 32 + row * pitch, card_w, card_h};
            if (g_dlg_row_n < 24) {
                g_dlg_row_rects[g_dlg_row_n] = card;
                g_dlg_row_idx[g_dlg_row_n] = i;
                g_dlg_row_n++;
            }
            card_row(card, i == U.lang_sel, false);
            char title[96];
            snprintf(title, sizeof(title), "%s%s", !strcmp(LIB_LANGS[i], cur) ? "当前：" : "",
                     lib_lang_label(LIB_LANGS[i]));
            gfx_text_ellipsis(FONT_BODY_BOLD, card.x + 14, card.y + 4, card.w - 28, C_TEXT, title);
            gfx_text_ellipsis(FONT_SMALL, card.x + 14, card.y + 28, card.w - 28, C_DIM,
                              LIB_LANGS[i][0] ? LIB_LANGS[i] : "不改写回复");
        }
        int bw = hint_w("B", "取消");
        bx -= bw;
        hit_add((Rect){bx - 12, by - 10, bw + 24, 44}, BTN_B);
        hint(bx, by, "B", "取消");
        int aw = hint_w("A", "选择");
        bx -= 28 + aw;
        hit_add((Rect){bx - 12, by - 10, aw + 24, 44}, BTN_A);
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_CHEATS) {
        const ModInfo *m = cheat_dlg_cur();
        int cnt = cheat_dlg_count();
        if (!m || !cnt) {
            U.dlg = DLG_NONE;
            return;
        }
        gfx_text_ellipsis(FONT_SMALL, r.x + pad, y, w - pad * 2, C_DIM, m->name);
        bool all_on = true;
        for (int k = 0; k < HOST_ROWS && U.cheat_dlg_top + k < cnt; k++) {
            int i = U.cheat_dlg_top + k;
            Rect row = {r.x + pad, y + 32 + 58 * k, w - pad * 2, 52};
            if (g_dlg_row_n < 24) {
                g_dlg_row_rects[g_dlg_row_n] = row;
                g_dlg_row_idx[g_dlg_row_n] = i;
                g_dlg_row_n++;
            }
            bool on = U.cheat_dlg_on[i];
            all_on &= on;
            card_row(row, i == U.cheat_dlg_sel, false);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 160, C_TEXT, m->cheats[i].name);
            char sub[64];
            snprintf(sub, sizeof(sub), "%d 处修改", m->cheats[i].records);
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 160, C_DIM, sub);
            Color pc = on ? C_GOOD : C_FAINT;
            const char *pt = on ? "开" : "关";
            int tw = gfx_text_width(FONT_SMALL, pt) + 22;
            pill(row.x + row.w - tw - 12, row.y + 12, pt, tint(pc, 45), pc);
        }
        Rect area = {r.x + pad, y + 32, w - pad * 2, 58 * HOST_ROWS};
        scrollbar(area, U.cheat_dlg_top, cnt, HOST_ROWS);
        int bw = hint_w("B", "完成");
        bx -= bw;
        hit_add((Rect){bx - 12, by - 10, bw + 24, 44}, BTN_B);
        hint(bx, by, "B", "完成");
        const char *yl = all_on ? "全关" : "全开";
        int yw = hint_w("Y", yl);
        bx -= 28 + yw;
        hit_add((Rect){bx - 12, by - 10, yw + 24, 44}, BTN_Y);
        hint(bx, by, "Y", yl);
        int aw = hint_w("A", "切换");
        bx -= 28 + aw;
        hit_add((Rect){bx - 12, by - 10, aw + 24, 44}, BTN_A);
        hint(bx, by, "A", "切换");
        return;
    }
    if (U.dlg == DLG_HOSTS) {
        const Library *L = &U.lib;
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM, "你的游戏以宿主身份运行，请选择一个。");
        for (int k = 0; k < HOST_ROWS && U.host_top + k < U.host_row_count; k++) {
            int i = U.host_top + k;
            Rect row = {r.x + pad, y + 32 + 58 * k, w - pad * 2, 52};
            if (g_dlg_row_n < 10) {
                g_dlg_row_rects[g_dlg_row_n] = row;
                g_dlg_row_idx[g_dlg_row_n] = i;
                g_dlg_row_n++;
            }
            card_row(row, i == U.host_sel, false);
            char sub[200], hex[17];
            if (U.host_rows[i].app) {
                const AppEntry *a = &U.apps[U.host_rows[i].i];
                hosts_hex(a->id, hex);
                gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 32, C_TEXT, a->name[0] ? a->name : hex);
                gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_FAINT, "尚未设置");
                continue;
            }
            int hi = U.host_rows[i].i;
            const Host *h = &L->hs.list[hi];
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 200, C_TEXT, h->name);
            host_line(hi, sub, sizeof(sub));
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + 28, row.w - 32, C_DIM, sub);
            if (hi == L->host && L->host_chosen) {
                int tw = gfx_text_width(FONT_SMALL, "当前显示") + 22;
                pill(row.x + row.w - tw - 12, row.y + 12, "当前显示", tint(C_ACCENT, 40), C_ACCENT);
            }
        }
        Rect host_area = {r.x + pad, y + 32, w - pad * 2, 58 * HOST_ROWS};
        scrollbar(host_area, U.host_top, U.host_row_count, HOST_ROWS);
        bx -= hint_w("B", "关闭");
        hint(bx, by, "B", "关闭");
        bx -= 28 + hint_w("A", "选择");
        hint(bx, by, "A", "选择");
        return;
    }
    if (U.dlg == DLG_USERS) {
        gfx_text(FONT_SMALL, r.x + pad, y, C_DIM, "游戏在此用户下运行，各自拥有独立存档。");
        for (int i = 0; i < U.user_count; i++) {
            const UserRow *u = &U.users[i];
            Rect row = {r.x + pad, y + 32 + user_pitch() * i, w - pad * 2, user_pitch() - 6};
            bool off = u->exploit || u->kept_out;
            card_row(row, i == U.user_sel, off);
            gfx_text_ellipsis(FONT_BODY_BOLD, row.x + 16, row.y + 4, row.w - 200, off ? C_FAINT : C_TEXT, u->name);
            char sub[200];
            snprintf(sub, sizeof(sub), "%.8s\xe2\x80\xa6%s%s%s", u->hex, u->hex + 24,
                     u->exploit ? "  \\xe2\\x80\\xa2  含漏洞存档" : "",
                     u->no_save && !u->exploit ? "  \\xe2\\x80\\xa2  尚无存档" : "");
            gfx_text_ellipsis(FONT_SMALL, row.x + 16, row.y + row.h - 24, row.w - 32, C_DIM, sub);
            const char *tag = u->play ? "游玩用户" : u->exploit ? "拒绝" : u->kept_out ? "已排除" : NULL;
            if (tag) {
                Color tc = u->play ? C_ACCENT : C_FAINT;
                int tw = gfx_text_width(FONT_SMALL, tag) + 22;
                pill(row.x + row.w - tw - 12, row.y + (row.h - 28) / 2, tag, tint(tc, 40), tc);

            }
        }
        const char *why = U.user_count ? users_change_blocker(&U.lib, &U.users[U.user_sel]) : NULL;
        int wy = y + 32 + user_pitch() * U.user_count + 6;
        if (why && !U.users[U.user_sel].play)
            gfx_text_wrap(FONT_SMALL, r.x + pad, wy, w - pad * 2, 3, C_WARN, why);
        else if (users_exploit_unknown())
            gfx_text_wrap(FONT_SMALL, r.x + pad, wy, w - pad * 2, 3, C_WARN,
                          "不要选择持有漏洞存档的用户：SeedSwap 会写入游玩用户的存档。");
        else if (!U.lib.play_user_set)
            gfx_text_wrap(FONT_SMALL, r.x + pad, wy, w - pad * 2, 3, C_DIM, "其他用户不会被改动。");
        bx -= hint_w("B", "关闭");
        hint(bx, by, "B", "关闭");
        const UserRow *cur = U.user_count ? &U.users[U.user_sel] : NULL;
        if (cur && !cur->exploit && !cur->play) {
            const char *yl = cur->kept_out ? "允许" : "排除";
            bx -= 28 + hint_w("Y", yl);
            hint(bx, by, "Y", yl);
        }
        if (cur && !why) {
            bx -= 28 + hint_w("A", "选择");
            hint(bx, by, "A", "选择");
        }
        return;
    }
    gfx_text_wrap(FONT_BODY, r.x + pad, y, w - pad * 2, body_h / gfx_line_height(FONT_BODY), C_DIM, U.dlg_body);
    if (U.dlg == DLG_CONFIRM) {
        const char *ok = U.act == ACT_SWITCH ? "切换" : U.act == ACT_RESTORE ? "恢复" : U.act == ACT_DLC_ADD ? "添加"
                       : U.act == ACT_DLC_REMOVE ? "移除" : U.act == ACT_COMPAT_REVERT ? "移除"
                       : U.act == ACT_CONVERT ? (U.plan.programs[U.plan_prog].library >= 0 ? "更新" : "转换")
                       : U.act == ACT_ADOPT ? "添加" : U.act == ACT_LINK ? "是"
                       : U.act == ACT_HOME_REMOVE ? "移除" : U.act == ACT_HOME_DLC ? "添加"
                       : U.act == ACT_HOME_UPDATE_PROMPT ? "隐藏"
                       : U.act == ACT_HOME_RESTORE_LIST ? "撤销"
                       : U.act == ACT_HOME_REPAIR ? "修复"
                       : U.act == ACT_DELETE_DUMPS || U.act == ACT_DELETE_GAME || U.act == ACT_HOME_CLEAN ? "删除"
                       : U.act == ACT_SET_USER ? "选择"
                       : U.act == ACT_USB_OUT ? "传过去" : U.act == ACT_USB_IN ? "搬回来"
                       : U.act == ACT_USB_PLAY ? "准备"
                       : U.act == ACT_ADD_HOST ? "设置" : U.act == ACT_MOVE ? "移动"
                       : U.act == ACT_MODS_APPLY ? (mods_on(&U.mod_sets[U.act_arg])
                                                        ? (row_kaihen(U.act_arg) ? "拷贝" : "内置") : "移除")
                       : "备份";
        const char *no = U.act == ACT_DELETE_DUMPS || U.act == ACT_HOME_CLEAN ? "保留" : "取消";
        Rect ok_btn = {r.x + r.w - pad - 220, by - 8, 220, 52};
        Rect no_btn = {ok_btn.x - 190 - 16, by - 8, 180, 52};
        action_button(no_btn, "B", no, false, BTN_B);
        action_button(ok_btn, "A", ok, true, BTN_A);
        bx = no_btn.x - 16;
        if (U.act == ACT_HOME_ADD) {
            if (U.home_ok[HOME_NAND]) {
                bx -= 28 + hint_w("A", "机身内存");
                hint(bx, by + 36, "A", "机身内存");
            }
            if (U.home_ok[HOME_SD]) {
                bx -= 28 + hint_w("X", "SD 卡");
                hint(bx, by + 36, "X", "SD 卡");
            }
        }
        if (U.act == ACT_DLC_ADD && U.dlc_all_n > 1) {
            char all[32];
            snprintf(all, sizeof(all), "全部添加（%d）", U.dlc_all_n);
            bx -= 28 + hint_w("X", all);
            hint(bx, by, "X", all);
        }
        if (U.act == ACT_HOME_ADD) {
            const char *lbl = U.home_remove_prompt ? "隐藏提示：开" : "隐藏提示：关";
            bx -= 28 + hint_w("Y", lbl);
            hint(bx, by, "Y", lbl);
        }
        if (U.act == ACT_DELETE_GAME && U.del_saves_offer) {
            bx -= 28 + hint_w("X", "连同存档删除");
            hint(bx, by, "X", "连同存档删除");
        }
    } else {
        bx -= hint_w("A", "确定");
        hint(bx, by, "A", "确定");
    }
}

static void redraw(void);
static const char *when_text(void);
static const char *when_text_for(bool hosted);
static bool progress_cb(float frac, const char *text);

#ifndef ADD_TO_HOME
#define ADD_TO_HOME 1
#endif

static void home_stub_drop(void) {
    if (U.home_stub[0]) vfs_delete(VFS_SD, U.home_stub);
    U.home_stub[0] = 0;
}

static bool home_progress(float frac, const char *text) {
    progress_cb(frac, text);
    return !plat_poll_stop();
}

static bool progress_cb(float frac, const char *text) {
    uint64_t now = plat_ms();
    U.prog = frac;
    snprintf(U.prog_text, sizeof(U.prog_text), "%s", text ? text : "");
    if (now - U.prog_last < 150 && frac < 1.f && U.prog_last) return true;
    U.prog_last = now;
    redraw();
    return true;
}

static void begin_progress(const char *title) {
    U.dlg = DLG_PROGRESS;
    U.dlg_color = C_ACCENT;
    U.prog = -1;
    U.prog_last = 0;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "%s", title);
    snprintf(U.prog_text, sizeof(U.prog_text), "Starting…");
    redraw();
}

static int game_by_title(uint64_t id) {
    for (int i = 0; i < U.lib.count; i++)
        if (!U.lib.games[i].builtin && U.lib.games[i].title_id == id) return i;
    if ((id >> 56) == 0x04) {
        uint64_t base = id & ~0xFFFull;
        for (int i = 0; i < U.lib.count; i++)
            if (!U.lib.games[i].builtin && U.lib.games[i].title_id && (U.lib.games[i].title_id & ~0xFFFull) == base)
                return i;
    }
    return -1;
}

static bool game_has_files(const Game *g) { return g->parked || g->active || g->host >= 0; }

static bool home_code_only(const HomeInstall *h) {
    if (h->files_sd) return true;
    int gi = game_by_title(h->app_id);
    if (gi < 0) return false;
    const Game *g = &U.lib.games[gi];
    return g->romfs_size > 0 && h->bytes > 0 && h->bytes < g->romfs_size / 4;
}

static bool home_broken(const HomeInstall *h) {
    return h->where == HOME_NAND && !h->files_sd && (h->app_id >> 56) == 0x04 && !h->signer[0] && h->code_infos == 0;
}

static const char *home_nup_blocker(uint64_t app) {
    static char why[200];
    const Library *L = &U.lib;
    int gi = game_by_title(app);
    if (L->journal_pending) return "上次切换未完成，请先查看 runlog。";
    if (gi >= 0 && L->games[gi].host >= 0 && L->hs.list[L->games[gi].host].id != app) {
        snprintf(why, sizeof(why), "它当前在 %s 中。请先选择该宿主（-）并切换到其他游戏。",
                 L->hs.list[L->games[gi].host].name);
        return why;
    }
    return NULL;
}

static const char *home_start_note(void) {
    return plat_signature_source() == SIGSRC_HEN ? "仅在 kaiHEN 运行期间启动。"
        : "仅在 kaiHEN 运行期间启动。每次启动 kaiHEN 后，请先打开一次 SeedSwap。";
}

static void hide_notice(const HomeInstall *res, char *out, size_t n) {
    char e2[300];
    out[0] = 0;
    if (!U.home_remove_prompt) return;
    if (home_hide_update(res->app_id, res->version, e2, sizeof(e2))) {
        snprintf(out, n, " 其更新提示已隐藏。");
    } else {
        app_log("ERROR HOME: the update notice of %016llx is not hidden: %s", (unsigned long long)res->app_id, e2);
        snprintf(out, n, "\\n\\n其更新提示未能隐藏：%s", e2);
    }
}

static float g_step_from, g_step_to;
static bool step_progress(float frac, const char *text) {
    return home_progress(frac < 0 ? -1.0f : g_step_from + (g_step_to - g_step_from) * frac, text);
}

static bool home_plan(HomeWhere w, HomeTarget *t) {
    bool nup = U.home_nup[0] != 0;
    memset(t, 0, sizeof(*t));
    t->where = w;
    t->store_languages = U.hs_store_languages;
    if (w == HOME_NAND) {
        t->files = nup ? HOME_FILES_LIBRARY : HOME_FILES_DUMP;
        return false;
    }
    if (nup) {
        t->where = U.home_where_ok[HOME_SD] ? HOME_SD : HOME_NAND;
        t->stub_package = true;
        return true;
    }
    if (U.home_where_ok[HOME_SD]) return false;
    t->where = HOME_NAND;
    t->files = HOME_FILES_STUB;
    return true;
}

static const char *home_update_path(void) { return U.home_nup[0] || !U.home_update[0] ? NULL : U.home_update; }

static bool home_unhost(uint64_t app, char *err, size_t errn) {
    Library *L = &U.lib;
    int hi = hosts_find(&L->hs, app);
    if (hi < 0) return true;
    uint64_t shown = L->host_chosen ? lib_host(L)->id : 0;
    lib_set_host(L, hi);
    int bi = -1;
    for (int i = 0; i < L->count; i++)
        if (L->games[i].builtin) bi = i;
    if (bi >= 0 && !L->games[bi].active && !lib_switch(L, bi, progress_cb, err, errn)) return false;
    char e2[300];
    if (!lib_host_remove(L, app, e2, sizeof(e2))) app_log("ERROR %s", e2);
    int back = shown && shown != app ? hosts_find(&L->hs, shown) : -1;
    if (back >= 0) lib_set_host(L, back);
    return true;
}

static int ui_nup_read(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) != 0 || got != n;
}

static int plan_preferred_program(const ConvertPlan *plan, uint64_t app_id) {
    for (int i = 0; i < plan->count; i++)
        if (plan->programs[i].program_id == app_id) return i;
    if ((app_id >> 56) == 0x04) {
        uint64_t base = app_id & ~0xFFFull;
        for (int i = 0; i < plan->count; i++)
            if ((plan->programs[i].program_id & ~0xFFFull) == base) return i;
    }
    return 0;
}

static bool nup_has_missing_addon(const char *path, const Game *g) {
    if (!path || !path[0] || !nup_is_name(path) || !g) return false;
    VfsFile *f = vfs_open(VFS_SD, path, false);
    if (!f) return false;
    char e2[128];
    Nup *n = nup_open(ui_nup_read, f, (uint64_t)vfs_size(f), e2, sizeof(e2));
    bool missing = false;
    if (n) {
        int na = nup_addon_count(n);
        for (int i = 0; i < na && !missing; i++) {
            const NupTitle *a = nup_addon(n, i);
            if (a && !lib_dlc_built_in(g, a->title_id)) missing = true;
        }
        nup_close(n);
    }
    vfs_close(f);
    return missing;
}

static bool name_is_publisher(const char *name, const char *publisher) {
    size_t n = strlen(name);
    const char *tail = strstr(name, " (program ");
    if (tail && name[n - 1] == ')') n = (size_t)(tail - name);
    while (n && name[n - 1] == ' ') n--;
    return !n || (publisher[0] && strlen(publisher) == n && !strncasecmp(name, publisher, n));
}

static bool home_to_library(bool unhosted, bool *converted, char *warn, size_t warn_n) {
    Library *L = &U.lib;
    char err[400] = "";
    const char *src = U.home_nup[0] ? U.home_nup : U.home_base;
    int gi = game_by_title(U.home.app_id);
    *converted = false;
    if (warn && warn_n) warn[0] = 0;
    const char *tail = unhosted ? "其文件已从其宿主移回库中。主页未添加任何内容。"
                                : "主页未添加任何内容。";
    bool have = gi >= 0 && game_has_files(&L->games[gi]);
    bool planned = convert_plan(L, src, home_update_path(), U.keys_path, &U.plan, err, sizeof(err));
    if (!planned) {
        if (have) return true;
        message(C_BAD, "未能添加", "未能将游戏加入库中：%s\\n\\n%s", err, tail);
        return false;
    }
    int pi = plan_preferred_program(&U.plan, U.home.app_id);
    if (have) {
        const ConvertProgram *cp = &U.plan.programs[pi];
        bool need = cp->relation == VER_NEWER ||
                    (cp->program_id && cp->program_id != L->games[gi].title_id) ||
                    nup_has_missing_addon(U.home_nup, &L->games[gi]);
        if (!need) return true;
    }
    ConvertProgram *cp = &U.plan.programs[pi];
    if (U.hs_id == (U.home.app_id & ~0xfffull)) {
        if (U.hs_name[0] && name_is_publisher(cp->name, U.hs_publisher))
            snprintf(cp->name, sizeof(cp->name), "%s", U.hs_name);
        snprintf(cp->publisher, sizeof(cp->publisher), "%s", U.hs_publisher);
    }
    ConvertResult cres;
    memset(&cres, 0, sizeof(cres));
    const char *why = convert_blocker(L, &U.plan, pi, false);
    bool ok = !why && convert_run(L, &U.plan, pi, false, U.keys_path, step_progress, &cres, err, sizeof(err));
    reload();
    if (!ok)
        message(C_BAD, "未能添加", "未能将游戏加入库中：%s\\n\\n%s", why ? why : err, tail);
    else if (warn && warn_n && cres.warnings[0])
        snprintf(warn, warn_n, "\n\n%s", cres.warnings);
    *converted = ok;
    return ok;
}

static void home_add_ownhost(const HomeTarget *t) {
    Library *L = &U.lib;
    char err[400] = "", title[200], name[128], conv_warn[640] = "";
    uint64_t app = U.home.app_id;
    bool nup = U.home_nup[0] != 0, converted = false, ok;
    snprintf(name, sizeof(name), "%s", U.home.name);
    snprintf(title, sizeof(title), "正在将 %s 添加到主页", name);
    begin_progress(title);
    plat_keep_awake(true);
    const char *why = home_nup_blocker(app);
    if (why) {
        message(C_BAD, "未能添加", "%s\\n\\n未做任何更改。", why);
        goto out;
    }
    bool unhosted = hosts_find(&L->hs, app) >= 0;
    if (!home_unhost(app, err, sizeof(err))) {
        reload();
        message(C_BAD, "未能添加", "无法把它的文件从原宿主移回库中：%s\\n\\n主页上不会放任何东西。", err);
        goto out;
    }
    reload();
    g_step_from = 0;
    g_step_to = 0.9f;
    if (!home_to_library(unhosted, &converted, conv_warn, sizeof(conv_warn))) goto out;
    HomeInstall res;
    g_step_from = converted ? 0.9f : 0;
    g_step_to = 0.97f;
    if (!home_install(U.home_base, home_update_path(), U.keys_path, t, nup ? NULL : U.hs_icon, nup ? 0 : U.hs_icon_n,
                      step_progress, &res, err, sizeof(err))) {
        message(C_BAD, "未能添加", "无法添加到主页：%s%s%s", err,
                converted ? "\\n\\n游戏已在库中。" : "",
                unhosted ? "\\n\\n其文件已从其宿主移回库中。" : "");
        goto out;
    }
    char hidden[400];
    hide_notice(&res, hidden, sizeof(hidden));
    progress_cb(0.98f, "正在切换游戏");
    int hi = hosts_find(&L->hs, app);
    if (hi >= 0) {
        bool same = (hi == L->host && L->host_chosen);
        lib_set_host(L, hi);
        if (same) lib_load(L);
    } else if (!lib_host_add(L, app, name, err, sizeof(err))) {
        reload();
        message(C_WARN, "在主页但未就绪", "%s 已在主页，但无法设为宿主：%s\\n\\n请在宿主（-）中把它设为宿主，再把游戏切进去。", name, err);
        goto out;
    }
    int gi = game_by_title(app);
    if (gi < 0) snprintf(err, sizeof(err), "游戏不在库中。");
    ok = gi >= 0 && (L->games[gi].active || lib_switch(L, gi, progress_cb, err, sizeof(err)));
    reload();
    if (ok) message(conv_warn[0] ? C_WARN : C_ACCENT, "已添加到主页",
                    "%s 已在主菜单。其文件从 SD 卡的库中运行%s。%s%s%s", name,
                    res.where == HOME_NAND ? "，另有一小部分位于机身内存" : "",
                    home_start_note(), hidden, conv_warn);
    else message(C_WARN, "在主页但未就绪", "%s 已在主页，但它的文件切不进去：%s\\n\\n请在宿主（-）中选择它，再把游戏切进去。", name, err);
out:
    plat_keep_awake(false);
    home_stub_drop();
    U.home_nup[0] = 0;
}

typedef struct {
    const uint8_t *hdr;
    uint64_t tail_at;
    const uint8_t *tail;
    size_t tail_size;
    uint64_t total;
} UiMemRomfsCtx;

static int ui_mem_romfs_read(void *user, uint64_t off, void *buf, size_t n) {
    const UiMemRomfsCtx *c = (const UiMemRomfsCtx *)user;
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
} UiHeaderReplaceCtx;

static int ui_header_replace_sink(void *user, uint64_t off, const void *buf, size_t n) {
    UiHeaderReplaceCtx *c = (UiHeaderReplaceCtx *)user;
    if (off < 0x50) {
        size_t h = (size_t)(0x50 - off);
        if (h > n) h = n;
        if (home_prebuild_write(c->pb, off, c->new_hdr + off, h)) return -1;
        if (n > h && home_prebuild_write(c->pb, off + h, (const uint8_t *)buf + h, n - h)) return -1;
        return 0;
    }
    return home_prebuild_write(c->pb, off, buf, n);
}

static int ui_prebuild_romfs_sink(void *user, uint64_t off, const void *buf, size_t n) {
    return home_prebuild_write(user, off, buf, n);
}

static bool ui_nand_copy_cb(void *user, uint64_t done, uint64_t total) {
    (void)user;
    char txt[128];
    snprintf(txt, sizeof(txt), "直装至机身内存 (%.2f / %.2f GB)", (double)done / 1e9, (double)total / 1e9);
    return step_progress(total ? (float)((double)done / (double)total) : -1.0f, txt);
}

static bool ui_nup_uncompressed_romfs(const char *nup_path, uint64_t program_id, uint64_t base_romfs_size,
                                      uint64_t *out_total) {
    VfsFile *f = vfs_open(VFS_SD, nup_path, false);
    if (!f) return false;
    char e[128];
    Nup *n = nup_open(ui_nup_read, f, (uint64_t)vfs_size(f), e, sizeof(e));
    if (!n) {
        vfs_close(f);
        return false;
    }
    uint64_t total = base_romfs_size;
    int na = nup_addon_count(n);
    for (int i = 0; i < na; i++) {
        const NupTitle *at = nup_addon(n, i);
        uint64_t application = at ? (at->title_id & ~0xFFFull) - 0x1000 : 0;
        uint64_t asz = 0;
        if (at && dlc_for_game(application, program_id) && nup_romfs_size(n, at, &asz, e, sizeof(e))) {
            total += asz;
        }
    }
    nup_close(n);
    vfs_close(f);
    *out_total = total;
    return true;
}

static bool home_add_nup_direct_nand(const HomeTarget *t0, uint64_t app, HomeInstall *res, char *conv_warn,
                                     size_t conv_warn_n, char *err, size_t errn) {
    Library *L = &U.lib;
    if (conv_warn && conv_warn_n) conv_warn[0] = 0;
    if (!convert_plan(L, U.home_nup, NULL, U.keys_path, &U.plan, err, errn)) return false;

    int pi = plan_preferred_program(&U.plan, app);
    ConvertProgram *cp = &U.plan.programs[pi];
    if (U.hs_id == (app & ~0xfffull)) {
        if (U.hs_name[0] && name_is_publisher(cp->name, U.hs_publisher))
            snprintf(cp->name, sizeof(cp->name), "%s", U.hs_name);
        snprintf(cp->publisher, sizeof(cp->publisher), "%s", U.hs_publisher);
    }

    char gdir[SS_PATH_MAX + 32], exefs[SS_PATH_MAX + 64], romfs_unused[SS_PATH_MAX + 64];
    snprintf(gdir, sizeof(gdir), "%s/%016llx", GAMES_DIR, (unsigned long long)cp->program_id);
    bool gdir_existed = vfs_stat(VFS_SD, gdir, NULL, NULL) == 0;
    snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", gdir);
    snprintf(romfs_unused, sizeof(romfs_unused), "%s/romfs.bin", gdir);

    ConvertResult cres;
    memset(&cres, 0, sizeof(cres));
    g_step_from = 0.0f;
    g_step_to = 0.10f;
    if (!convert_run_exefs_only(L, &U.plan, pi, false, U.keys_path, step_progress, &cres, err, errn)) {
        if (!gdir_existed && vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, gdir);
        return false;
    }
    if (conv_warn && conv_warn_n && cres.warnings[0]) snprintf(conv_warn, conv_warn_n, "\n\n%s", cres.warnings);

    VfsFile *nf = vfs_open(VFS_SD, U.home_nup, false);
    Nup *nup = nf ? nup_open(ui_nup_read, nf, (uint64_t)vfs_size(nf), err, errn) : NULL;
    if (!nup) {
        if (nf) vfs_close(nf);
        if (!err[0]) snprintf(err, errn, "Could not open .nup file.");
        if (!gdir_existed && vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, gdir);
        return false;
    }

    const NupTitle *nt = nup_newest(nup);
    int addon_count = nup_addon_count(nup);
    uint64_t final_romfs_size = cp->romfs_size;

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
    char stub[96] = "";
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
            if (!at || !dlc_for_game(application, cp->program_id) || idx < 0 || idx > AOC_MAX_INDEX ||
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
        if (!dlc_patch_exefs_only(exefs, addon_idx, addon_count, step_progress, err, errn) ||
            !nup_romfs_meta(nup, nt, base_hdr, &base_tail_at, &base_tail, &base_tail_size, &base_total, err, errn)) {
            free(aoc_names);
            goto cleanup;
        }
        UiMemRomfsCtx mctx = {base_hdr, base_tail_at, base_tail, base_tail_size, base_total};
        uint64_t append_at = (base_total + 15) & ~15ull;
        if (!romfs_plan(ui_mem_romfs_read, &mctx, base_hdr, append_at, AOC_DIRECTORY, aoc_files, addon_count,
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

    prebuild = home_prebuild_start(HOME_NAND, cp->program_id, final_romfs_size, (uint64_t)exefs_sz, err, errn);
    if (!prebuild) goto cleanup;

    g_step_from = 0.10f;
    g_step_to = 0.90f;
    uint8_t sha[32];
    bool wrote = false;
    if (addon_count == 0) {
        wrote = nup_romfs_write(nup, nt, ui_prebuild_romfs_sink, prebuild, 0, sha, ui_nand_copy_cb, NULL, err, errn);
    } else {
        UiHeaderReplaceCtx hctx = {prebuild, rplan.new_header};
        wrote = nup_romfs_write(nup, nt, ui_header_replace_sink, &hctx, 0, sha, ui_nand_copy_cb, NULL, err, errn);
        for (int i = 0; wrote && i < addon_count; i++) {
            wrote = nup_romfs_write(nup, addon_t[i], ui_prebuild_romfs_sink, prebuild, rplan.file_offset[i],
                                    sha, ui_nand_copy_cb, NULL, err, errn);
        }
        if (wrote && home_prebuild_write(prebuild, rplan.tail_at, rplan.tail, rplan.tail_size)) {
            snprintf(err, errn, "%s", home_prebuild_error(prebuild));
            wrote = false;
        }
    }
    if (!wrote || !home_prebuild_finish_data(prebuild, err, errn)) goto cleanup;

    nup_close(nup); nup = NULL;
    vfs_close(nf); nf = NULL;

    NupHomeStyle style = {
        .name = U.hs_name,
        .name_typed = U.hs_name_typed,
        .publisher = U.hs_publisher,
        .icon = U.hs_icon,
        .icon_size = U.hs_icon_n,
        .lookup_id = U.hs_id,
        .store_languages = U.hs_store_languages,
        .program_content_id = home_prebuild_content_id(prebuild),
    };
    g_step_from = 0.90f;
    g_step_to = 0.93f;
    if (!nupkg_build(U.home_nup, &style, stub, sizeof(stub), step_progress, err, errn)) goto cleanup;

    HomeTarget t = *t0;
    t.exefs = exefs;
    t.romfs = romfs_unused;
    t.prebuild = prebuild;
    g_step_from = 0.93f;
    g_step_to = 1.0f;
    ok = home_install(stub, NULL, U.keys_path, &t, NULL, 0, step_progress, res, err, errn);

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

static void home_add_full(const HomeTarget *t0) {
    Library *L = &U.lib;
    HomeTarget t = *t0;
    char err[400] = "", title[200], name[128], exefs[SS_PATH_MAX + 80], romfs[SS_PATH_MAX + 80], conv_warn[640] = "";
    uint64_t app = U.home.app_id;
    bool nup = U.home_nup[0] != 0, converted = false;
    snprintf(name, sizeof(name), "%s", U.home.name);
    snprintf(title, sizeof(title), "正在将 %s 添加到主页", name);
    begin_progress(title);
    plat_keep_awake(true);
    bool unhosted = hosts_find(&L->hs, app) >= 0;
    if (!home_unhost(app, err, sizeof(err))) {
        reload();
        message(C_BAD, "未能添加", "无法把它的文件从原宿主移回库中：%s\\n\\n主页上不会放任何东西。", err);
        goto out;
    }
    reload();
    int gi = game_by_title(app);
    bool direct_nand = t.where == HOME_NAND && nup && (gi < 0 || !game_has_files(&L->games[gi]));
    HomeInstall res;
    bool ok = false;
    if (direct_nand) {
        home_stub_drop();
        ok = home_add_nup_direct_nand(&t, app, &res, conv_warn, sizeof(conv_warn), err, sizeof(err));
    } else {
        g_step_from = 0;
        g_step_to = t.files == HOME_FILES_LIBRARY ? 0.4f : 0;
        if (t.files == HOME_FILES_LIBRARY && !home_to_library(unhosted, &converted, conv_warn, sizeof(conv_warn))) goto out;
        if (t.files == HOME_FILES_LIBRARY) {
            gi = game_by_title(app);
            if (gi < 0 || !lib_game_files(L, gi, exefs, sizeof(exefs), romfs, sizeof(romfs))) {
                message(C_BAD, "未能添加", "游戏不在库中。%s",
                        unhosted ? "\\n\\n其文件已从其宿主移回库中。" : "");
                goto out;
            }
            t.exefs = exefs;
            t.romfs = romfs;
        }
        g_step_from = converted ? 0.4f : 0;
        g_step_to = 1;
        ok = home_install(U.home_base, home_update_path(), U.keys_path, &t, nup ? NULL : U.hs_icon,
                          nup ? 0 : U.hs_icon_n, step_progress, &res, err, sizeof(err));
    }
    char hidden[400] = "";
    if (ok) hide_notice(&res, hidden, sizeof(hidden));
    reload();
    if (!ok) message(C_BAD, "未能添加", "%s%s%s", err, converted ? "\\n\\n游戏已在库中。" : "",
                     unhosted ? "\\n\\n其文件已从其宿主移回库中。" : "");
    else message(conv_warn[0] ? C_WARN : C_ACCENT, "已添加到主页",
                 "%s 已在主菜单，全部内容位于 %s。%s\\n\\n它在该处拥有独立存档，与 SeedSwap 分开。%s%s%s%s", res.name, home_where_name(res.where), home_start_note(), hidden,
                 res.icon < 0 ? "\\n\\n使用文件自带图标：新图标未能写入。" : "",
                 nup && !direct_nand ? "\\n\\n库中的副本对此不再需要（在库中按 Y 删除）。" : "", conv_warn);
out:
    plat_keep_awake(false);
    home_stub_drop();
    U.home_nup[0] = 0;
}

static void home_remove_nup(void) {
    char err[400] = "", name[128];
    uint64_t app = U.home.app_id;
    snprintf(name, sizeof(name), "%s", U.home.name);
    U.home_nup[0] = 0;
    begin_progress("正在从主页移除");
    progress_cb(-1, name);
    if (!home_unhost(app, err, sizeof(err))) {
        reload();
        message(C_BAD, "未能移除", "无法把游戏文件移回库中：%s\\n\\n它仍在主页上。", err);
        return;
    }
    if (!home_remove(app, err, sizeof(err))) {
        reload();
        message(C_BAD, "未能移除", "%s", err);
        return;
    }
    reload();
    message(C_ACCENT, "已从主页移除", "%s 已不在主页上。那里的存档会保留，游戏仍留在库中。", name);
}

static void run_action(void) {
    char err[400] = {0};
    Library *L = &U.lib;
    switch (U.act) {
    case ACT_SWITCH: {
        Game *to = &L->games[U.act_arg];
        char name[128];
        snprintf(name, sizeof(name), "%s", to->name);
        begin_progress("正在切换游戏");
        bool ok = lib_switch(L, U.act_arg, progress_cb, err, sizeof(err));
        char note[260];
        snprintf(note, sizeof(note), "%s%s", L->switch_note[0] ? "\n\n" : "", L->switch_note);
        bool backed_up = L->switch_backed_up;
        reload();
        if (ok)
            message(C_ACCENT, "已切换", "%s 已就绪。%s\\n\\n另一个游戏的存档已保留，切回时可用。%s", name, when_text(), note);
        else
            message(C_BAD, "切换失败", "%s\n\n%s", err,
                    backed_up ? "存档已先备份（存档页）。" : "未做任何更改。");
        break;
    }
    case ACT_LINK: {
        char name[96];
        snprintf(name, sizeof(name), "%s", L->games[U.link_game].name);
        bool ok = lib_link_unknown(L, U.act_arg, U.link_game, err, sizeof(err));
        reload();
        if (ok) message(C_ACCENT, "已关联", "%s 是当前运行的游戏，可以再次切换游戏。", name);
        else message(C_BAD, "未能关联", "%s", err);
        break;
    }
    case ACT_ADOPT: {
        bool ok = lib_adopt_unknown(L, U.act_arg, err, sizeof(err));
        reload();
        int a = lib_active(L);
        if (ok)
            message(C_ACCENT, "已加入库中", "%s 已加入库中，并成为当前游戏。现在可以继续切换游戏了。", a >= 0 ? L->games[a].name : "该游戏");
        else message(C_BAD, "未能添加", "%s", err);
        break;
    }
    case ACT_USB_OUT: {
        char id[24], name[128];
        snprintf(id, sizeof(id), "%s", U.move_id);
        name[0] = 0;
        for (int i = 0; i < L->count; i++)
            if (!strcmp(L->games[i].id, id)) snprintf(name, sizeof(name), "%s", L->games[i].name);
        begin_progress("正在传到 U 盘");
        plat_keep_awake(true);
        seedmtp_note("传U盘开始 %s（盘剩 %lld MB）", id, (long long)(usbmsc_free() >> 20));
        bool ok = true;
        if (!usbmove_write_ok(err, sizeof(err))) {
            ok = false;
            char why[300];
            snprintf(why, sizeof(why), "%s", err);
            snprintf(err, sizeof(err), "写盘自检没通过，一样都没动：%s", why);
        } else ok = usbmove_export(id, progress_cb, err, sizeof(err));
        plat_keep_awake(false);
        reload();
        ug_scan();
        if (ok) {
            seedmtp_note("传U盘完成 %s", id);
            message(C_ACCENT, "已传到 U 盘", "%s 已移到 U 盘的 games/%s。要玩它就在库页选中它按 A，"
                                              "会搬回卡上并直接启动。", name[0] ? name : id, id);
        } else {
            seedmtp_note("传U盘失败 %s：%s", id, err);
            message(C_BAD, "没有传完", "%s", err);
        }
        break;
    }
    case ACT_USB_IN: {
        char id[24], name[128];
        snprintf(id, sizeof(id), "%s", U.move_id);
        name[0] = 0;
        for (int i = 0; i < g_ug_n; i++)
            if (!strcmp(g_ug_id[i], id)) snprintf(name, sizeof(name), "%s", g_ug_name[i]);
        const bool play = U.move_play;
        U.move_play = false;
        begin_progress("正在搬回 SD 卡");
        plat_keep_awake(true);
        const bool moved = usbmove_import(id, progress_cb, err, sizeof(err));
        bool ok = moved;
        reload();
        ug_scan();
        if (ok && play) {
            /* Nothing on the card can be started straight off the drive: the
             * game runs out of the card, so "play it" is "bring it back, then
             * switch to it" in one go. */
            int idx = -1;
            for (int i = 0; i < U.lib.count; i++)
                if (!strcmp(U.lib.games[i].id, id)) idx = i;
            const char *why = idx < 0 ? "搬回后卡上找不到它" : lib_switch_blocker(&U.lib, idx);
            if (why) snprintf(err, sizeof(err), "%s", why);
            else {
                begin_progress("正在切换到它");
                ok = lib_switch(&U.lib, idx, progress_cb, err, sizeof(err));
                reload();
                ug_scan();
            }
        }
        plat_keep_awake(false);
        if (!moved) {
            seedmtp_note("搬回SD失败 %s：%s", id, err);
            message(C_BAD, "没有搬完", "%s", err);
        } else if (!ok) {
            seedmtp_note("搬回SD完成但没启动 %s：%s", id, err);
            message(C_WARN, "搬回来了，但没启动", "%s\n\n它已经在卡上的库里，可以在库页按 A 单独切换它。", err);
        } else if (play) {
            seedmtp_note("搬回SD完成 %s（并启动）", id);
            message(C_ACCENT, "已搬回并启动", "%s 已就绪。%s", name[0] ? name : id, when_text());
        } else {
            seedmtp_note("搬回SD完成 %s", id);
            message(C_ACCENT, "已搬回 SD 卡", "%s 现在在卡上的库里，可以像别的游戏一样切换了。",
                    name[0] ? name : id);
        }
        break;
    }
    case ACT_USB_PLAY: {
        char id[24], name[128];
        snprintf(id, sizeof(id), "%s", U.move_id);
        name[0] = 0;
        for (int i = 0; i < g_ug_n; i++)
            if (!strcmp(g_ug_id[i], id)) snprintf(name, sizeof(name), "%s", g_ug_name[i]);
        begin_progress("正在准备从 U 盘跑");
        plat_keep_awake(true);
        bool ok = lib_switch_usb(L, id, progress_cb, err, sizeof(err));
        plat_keep_awake(false);
        reload();
        ug_scan();
        if (ok) {
            const Host *H = lib_host(L);
            message(C_ACCENT, "准备好了：去主页启动宿主",
                    "%s 已经就位：代码在卡上，RomFS 由 kaiHEN 从 U 盘读。宿主里原来那个游戏已收回卡上，存档也存好了。\n\n"
                    "退出 SeedSwap，在主页启动 %s 就能玩它。运行期间 U 盘一直插着，也别同时用 SeedSwap 读写这块盘。\n\n"
                    "要是弹出「无法启动软件」，把 SD:/kaihen/layeredfs/usb-status.txt 和同目录的 status.txt 拷出来，"
                    "里面有它从盘上读了多少、卡在哪一步。",
                    name[0] ? name : id, H ? H->name : "当前宿主");
        } else {
            seedmtp_note("准备从U盘跑失败 %s：%s", id, err);
            message(C_BAD, "没能准备好", "%s", err);
        }
        break;
    }
    case ACT_BACKUP: {
        begin_progress("正在备份存档");
        bool ok = saves_backup_now(L, "手动", progress_cb, err, sizeof(err));
        reload();
        if (ok) message(C_ACCENT, "已备份", "已保存到 SD:%s。", BACKUPS_DIR);
        else message(C_BAD, "备份失败", "%s", err);
        break;
    }
    case ACT_RESTORE: {
        begin_progress("正在恢复存档");
        bool ok = saves_restore(L, U.act_arg, progress_cb, err, sizeof(err));
        reload();
        if (ok) message(C_ACCENT, "已恢复", "存档已恢复。被替换的存档也已另行备份。");
        else message(C_BAD, "恢复失败", "%s\\n\\n你的存档未被改动。", err);
        break;
    }
    case ACT_COMPAT: {
        char name[128];
        bool automatic = U.compat_auto_run;
        U.compat_auto_run = false;
        snprintf(name, sizeof(name), "%s", L->games[U.act_arg].name);
        begin_progress("正在应用任天堂补丁");
        bool ok = lib_compat(L, U.act_arg, true, progress_cb, err, sizeof(err));
        CompatInfo info = L->games[U.act_arg].compat;
        reload();
        if (!ok)
            message(C_BAD, "补丁未应用", "%s\\n\\n%s 未被改动。", err, name);
        else if (info.state == COMPAT_ST_APPLIED)
            message(C_ACCENT, "补丁已应用", "%d 项补丁%s：%s（系统 %s）%s", info.changes,
                    info.changes == 1 ? "" : "es", name, info.version,
                    automatic ? " 每个新游戏只需操作一次。" : "");
        else if (!automatic)
            message(C_INFO, "无需补丁", "任天堂没有适用于 %s（系统 %s）的补丁。", name, info.version);
        else
            U.dlg = DLG_NONE;
        break;
    }
    case ACT_COMPAT_REVERT: {
        char name[128];
        snprintf(name, sizeof(name), "%s", L->games[U.act_arg].name);
        bool ok = lib_compat_revert(L, U.act_arg, err, sizeof(err));
        reload();
        if (ok) message(C_ACCENT, "补丁已移除", "%s 已恢复为未打补丁的文件。按 X 重新打补丁。", name);
        else message(C_BAD, "未能移除", "%s", err);
        break;
    }
    case ACT_DLC_ADD: {
        char name[128];
        snprintf(name, sizeof(name), "%s", L->games[U.act_arg].name);
        begin_progress("正在添加 DLC");
        DlcResult res;
        const char **siblings = U.nsp_sibs;
        int nsib = 0;
        uint64_t game = 0;
        for (int i = 0; i < U.nsp_count; i++)
            if (!strcmp(U.nsps[i].path, U.act_path)) game = nsp_base_id(U.nsps[i].title_id);
        for (int i = 0; game && i < U.nsp_count; i++)
            if (U.nsps[i].kind == NSP_DLC && nsp_base_id(U.nsps[i].title_id) == game && strcmp(U.nsps[i].path, U.act_path))
                siblings[nsib++] = U.nsps[i].path;
        bool all = U.dlc_all;
        U.dlc_all = false;
        bool ok;
        if (all) {
            const char **paths = U.nsp_paths;
            int np = 0;
            paths[np++] = U.act_path;
            for (int i = 0; game && i < U.nsp_count; i++)
                if (U.nsps[i].kind == NSP_DLC && nsp_base_id(U.nsps[i].title_id) == game &&
                    strcmp(U.nsps[i].path, U.act_path) && !lib_dlc_built_in(&L->games[U.act_arg], U.nsps[i].title_id))
                    paths[np++] = U.nsps[i].path;
            ok = lib_dlc_add_many(L, U.act_arg, paths, np, U.keys_path, siblings, nsib, progress_cb, &res, err,
                                  sizeof(err));
        } else
            ok = lib_dlc_add(L, U.act_arg, U.act_path, U.keys_path, siblings, nsib, progress_cb, &res, err, sizeof(err));
        bool active = L->games[U.act_arg].active;
        int ntried = 0;
        U.del_n = 0;
        for (int i = 0; game && i < U.nsp_count; i++)
            if (U.nsps[i].kind == NSP_DLC && nsp_base_id(U.nsps[i].title_id) == game &&
                (all || !strcmp(U.nsps[i].path, U.act_path)) &&
                grow(&U.del_ids, &U.del_ids_cap, ntried + 1, sizeof(*U.del_ids)) && del_add(U.nsps[i].path))
                U.del_ids[ntried++] = U.nsps[i].title_id;
        U.del_n = 0;
        char gid[24];
        snprintf(gid, sizeof(gid), "%s", L->games[U.act_arg].id);
        reload();
        if (!ok) {
            message(C_BAD, "未能添加", "%s\\n\\n%s 未被更改。", err, name);
            break;
        }
        char body[1100];
        bool warn = res.warning[0] || res.skipped[0];
        if (warn)
            snprintf(body, sizeof(body), "已将 %s 添加到 %s。%s%s%s%s", res.name, name, res.warning[0] ? "\n\n" : "",
                     res.warning, res.skipped[0] ? "\\n\\n未包含：" : "", res.skipped);
        else
            snprintf(body, sizeof(body), "已将 %s 添加到 %s。%s", res.name, name,
                     active ? when_text() : "下次切换到该游戏时生效。");
        int gi = find_game(gid);
        U.del_bytes = 0;
        U.del_n = 0;
        U.del_dlc = true;
        for (int t = 0; gi >= 0 && t < ntried; t++) {
            int64_t sz = 0;
            bool d = false;
            if (lib_dlc_built_in(&L->games[gi], U.del_ids[t]) && vfs_stat(VFS_SD, U.del_paths[t], &d, &sz) == 0 && !d) {
                if (t != U.del_n) memcpy(U.del_paths[U.del_n], U.del_paths[t], sizeof(*U.del_paths));
                U.del_n++;
                U.del_bytes += sz;
            }
        }
        if (!U.del_n) {
            message(warn ? C_WARN : C_ACCENT, warn ? "已添加，请注意检查" : "DLC 已添加", "%s", body);
            break;
        }
        char freed[32];
        fmt_bytes(U.del_bytes, freed, sizeof(freed));
        U.dlg = DLG_CONFIRM;
        U.act = ACT_DELETE_DUMPS;
        U.dlg_color = warn ? C_WARN : C_ACCENT;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "%s", warn ? "已添加，请注意检查" : "DLC 已添加");
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%s\\n\\n删除%s 以释放 %s 吗？若稍后要在此更新游戏，请保留%s：其 DLC 会从 %s 重新添加。", body, U.del_n == 1 ? "文件" : "dumps", freed,
                 U.del_n == 1 ? "它" : "它们", U.del_n == 1 ? "该文件" : "这些文件");
        return;
    }
    case ACT_DELETE_GAME: {
        char name[128];
        snprintf(name, sizeof(name), "%s", L->games[U.act_arg].name);
        bool saves = U.del_saves;
        U.del_saves = false;
        int at = U.act_arg;
        begin_progress("正在删除");
        bool ok = lib_delete(L, at, saves, err, sizeof(err));
        reload();
        if (ok) U.sel[TAB_LIBRARY] = at < L->count ? at : L->count ? L->count - 1 : 0;
        if (!ok) message(C_BAD, "未能删除", "%s", err);
        else if (err[0]) message(C_WARN, "已删除", "%s 已删除。%s", name, err);
        else if (saves) message(C_ACCENT, "已删除", "%s 及其存档已删除。", name);
        else message(C_ACCENT, "已删除", "%s 已删除。", name);
        break;
    }
    case ACT_DLC_REMOVE: {
        char name[128];
        snprintf(name, sizeof(name), "%s", L->games[U.act_arg].name);
        bool ok = lib_dlc_remove(L, U.act_arg, err, sizeof(err));
        reload();
        if (ok) message(C_ACCENT, "DLC 已移除", "%s 已不再包含 DLC。", name);
        else message(C_BAD, "未能移除", "%s", err);
        break;
    }
    case ACT_HOME_ADD: {
        HomeTarget t;
        if (!U.home_ok[U.home_where]) {
            message(C_BAD, "无法添加到主页", "%s", U.home_why[U.home_where]);
            home_stub_drop();
            U.home_nup[0] = 0;
        } else if (home_plan(U.home_where, &t)) {
            home_add_ownhost(&t);
        } else {
            home_add_full(&t);
        }
        break;
    }
    case ACT_HOME_REMOVE: {
        home_stub_drop();
        if (U.home_nup[0] || hosts_find(&U.lib.hs, U.home.app_id) >= 0) {
            home_remove_nup();
            break;
        }
        begin_progress("正在从主页移除");
        progress_cb(-1, U.home.name);
        bool removed = home_remove(U.home.app_id, err, sizeof(err));
        reload();
        if (!removed) message(C_BAD, "未能移除", "%s", err);
        else message(C_ACCENT, "已从主页移除", "%s 已不在主菜单，该处存档已保留。", U.home.name);
        break;
    }
    case ACT_HOME_MOVE: {
        bool broken = home_broken(&U.home);
        HomeWhere to = broken ? HOME_NAND : U.home.where == HOME_NAND ? HOME_SD : HOME_NAND;
        HomeInstall res;
        bool full = broken || (home_code_only(&U.home) && to == HOME_NAND);
        begin_progress(to == HOME_NAND ? "正在将游戏移动到机身内存" : "正在将游戏移动到 SD 卡");
        plat_keep_awake(true);
        progress_cb(-1, U.home.name);
        bool ok;
        if (full) {
            char exefs[SS_PATH_MAX + 80], romfs[SS_PATH_MAX + 80];
            int gi = game_by_title(U.home.app_id);
            int64_t rs = -1;
            if (gi < 0 || !lib_game_files(&U.lib, gi, exefs, sizeof(exefs), romfs, sizeof(romfs)) ||
                vfs_stat(VFS_SD, exefs, NULL, NULL) || vfs_stat(VFS_SD, romfs, NULL, &rs) || rs <= 0) {
                snprintf(err, sizeof(err), "Its game files aren't in SeedSwap's library copy. Add it to HOME again "
                         "from its dump.");
                ok = false;
            } else if (!home_unhost(U.home.app_id, err, sizeof(err))) {
                ok = false;
            } else {
                reload();
                gi = game_by_title(U.home.app_id);
                if (gi < 0 || !lib_game_files(&U.lib, gi, exefs, sizeof(exefs), romfs, sizeof(romfs))) {
                    snprintf(err, sizeof(err), "Its game files aren't in SeedSwap's library copy. Add it to HOME "
                             "again from its dump.");
                    ok = false;
                } else {
                    ok = home_move_full(U.home.app_id, to, exefs, romfs, U.keys_path, broken, home_progress, &res,
                                        err, sizeof(err));
                }
            }
        } else {
            ok = home_move(U.home.app_id, to, home_progress, &res, err, sizeof(err));
        }
        plat_keep_awake(false);
        reload();
        if (!ok) message(C_BAD, broken ? "未能修复" : "未移动", "%s", err);
        else if (broken) message(C_ACCENT, "已修复", "%s 已位于机身内存，并以宿主签名启动。",
                                 res.name);
        else if (full) message(C_ACCENT, "已移动", "%s 现已位于机身内存，存档一并搬入。SD 卡上的库中副本已不再需要。", res.name);
        else message(C_ACCENT, "已移动", "%s 现在位于 %s，存档一并搬入。%s", res.name, home_where_name(res.where),
                     home_start_note());
        break;
    }
    case ACT_HOME_CLEAN: {
        char name[128];
        snprintf(name, sizeof(name), "%s", U.home.name);
        bool had_lib = U.del_lib;
        int done = 0;
        for (int k = 0; k < U.del_n; k++)
            if (U.del_paths[k][0] && vfs_delete(VFS_SD, U.del_paths[k]) == 0) {
                app_log("HOME: deleted the leftover dump %s", U.del_paths[k]);
                done++;
            }
        bool lib_ok = true;
        char e2[300] = "";
        if (had_lib && U.del_lib_game >= 0) {
            lib_ok = lib_delete(L, U.del_lib_game, false, e2, sizeof(e2));
            if (!lib_ok) app_log("ERROR HOME: %016llx: its library copy not deleted: %s",
                                 (unsigned long long)U.home.app_id, e2);
        }
        U.del_lib = false;
        U.del_lib_game = -1;
        reload();
        if (had_lib && !lib_ok)
            message(C_WARN, "文件已删除", "已删除 %d 个本体文件%s。其库中副本未能删除：%s", done,
                    done == 1 ? "" : "s", e2);
        else if (had_lib && done)
            message(C_ACCENT, "残留已清理", "已删除 %d 个本体文件%s及库中副本。%s 仍留在主页。",
                    done, done == 1 ? "" : "s", name);
        else if (had_lib)
            message(C_ACCENT, "残留已清理", "已删除库中副本。%s 仍留在主页。", name);
        else
            message(C_ACCENT, "残留已清理", "已删除 %d 个本体文件%s。库中副本仍需要，故保留。%s 仍留在主页。", done, done == 1 ? "" : "s", name);
        break;
    }
    case ACT_HOME_DLC: {
        char name[128];
        snprintf(name, sizeof(name), "%s", U.home.name);
        const char **paths = U.nsp_paths, **sib = U.nsp_sibs;
        int nsib = 0;
        for (int i = 0; i < U.home_dlc_n; i++) paths[i] = U.nsps[U.home_dlc[i]].path;
        for (int i = 0; i < U.nsp_count; i++)
            if (U.nsps[i].kind == NSP_DLC && dlc_for_game(nsp_base_id(U.nsps[i].title_id), U.home.app_id))
                sib[nsib++] = U.nsps[i].path;
        begin_progress("正在添加 DLC");
        if (home_code_only(&U.home)) {
            int gi = game_by_title(U.home.app_id);
            DlcResult res;
            bool ok = gi >= 0 && lib_dlc_add_many(L, gi, paths, U.home_dlc_n, U.keys_path, sib, nsib, progress_cb, &res,
                                                   err, sizeof(err));
            if (gi < 0) snprintf(err, sizeof(err), "游戏不在库中。");
            reload();
            if (!ok) message(C_BAD, "DLC 未添加", "%s\\n\\n%s 未被更改。", err, name);
            else if (res.warning[0] || res.skipped[0])
                message(C_WARN, "已添加，请注意检查", "已将 %s 添加到 %s。%s%s%s%s", res.name, name,
                        res.warning[0] ? "\n\n" : "", res.warning, res.skipped[0] ? "\\n\\n未包含：" : "", res.skipped);
            else message(C_ACCENT, "DLC 已添加", "已将 %s 添加到 %s。下次启动游戏时生效。", res.name,
                         name);
        } else {
            HomeDlcInfo in;
            int r = home_dlc_add(U.home.app_id, paths, U.home_dlc_n, U.keys_path, false, progress_cb, &in, err,
                                 sizeof(err));
            reload();
            if (r < 0) message(C_BAD, "DLC 未添加", "%s\\n\\n%s 未被更改。", err, name);
            else message(C_ACCENT, "DLC 已添加", "已安装 %d 个 DLC 到 %s。下次启动游戏时生效。", r,
                         name);
        }
        break;
    }
    case ACT_HOME_UPDATE_PROMPT: {
        begin_progress("正在隐藏更新提示");
        bool ok = home_hide_update(U.home.app_id, U.home.version, err, sizeof(err));
        reload();
        if (ok) message(C_ACCENT, "更新提示已隐藏", "%s 现在不再提示更新。", U.home.name);
        else message(C_BAD, "未能隐藏", "%s", err);
        break;
    }
    case ACT_HOME_RESTORE_LIST: {
        begin_progress("正在恢复更新提示");
        int undone = home_show_updates(err, sizeof(err));
        reload();
        if (undone >= 0) message(C_ACCENT, "更新提示已恢复", "主页会重新显示 SeedSwap 此前隐藏的更新提示（共 %d 个）。", undone);
        else message(C_BAD, "未更改", "%s", err);
        break;
    }
    case ACT_HOME_REPAIR: {
        begin_progress("正在修复主页条目");
        bool ok = home_repair_record(U.home.app_id, err, sizeof(err));
        reload();
        if (ok) message(C_GOOD, "主页条目已修复", "%s 的主页记录已刷新，未改动其文件。",
                        U.home.name);
        else message(C_BAD, "未能修复", "%s", err);
        break;
    }
    case ACT_MODS_APPLY: if (row_kaihen(U.act_arg)) {
        const KaihenTitle kt = *row_kaihen(U.act_arg);
        static ModSet set;
        mods_set_free(&set);
        mods_set_copy(&set, &U.mod_sets[U.act_arg]);
        int on = mods_on(&set);
        begin_progress(on ? "正在拷贝模组" : "正在移除模组");
        ModResult res;
        plat_keep_awake(true);
        bool ok = on ? mods_kaihen_apply(kt.dir, kt.rec, kt.id, &set, home_progress, &res, err, sizeof(err))
                     : mods_kaihen_remove(kt.rec, kt.id, err, sizeof(err));
        plat_keep_awake(false);
        reload();
        if (!ok) message(C_BAD, on ? "模组未拷贝" : "模组未移除", "%s\\n\\nSeedSwap 的副本现在都不在 kaiHEN 目录中。", err);
        else if (!on) message(C_ACCENT, "模组已移除", "%s 下次启动起将不带模组运行。", kt.name);
        else {
            char size[32];
            fmt_bytes(res.bytes, size, sizeof(size));
            message(res.note[0] ? C_WARN : C_ACCENT, "模组已拷贝", "%d 个模组%s：%s；%d 个文件%s（%s），%d 个代码模块%s，%d 项补丁%s。游戏启动时加载。%s%s", on, on == 1 ? "" : "s", kt.name, res.added,
                    res.added == 1 ? "" : "s", size, res.modules, res.modules == 1 ? "" : "s", res.patches,
                    res.patches == 1 ? "" : "es", res.note[0] ? "\n\n" : "", res.note);
        }
        break;
    } else {
        int gi = U.act_arg;
        static ModSet set;
        mods_set_free(&set);
        mods_set_copy(&set, &U.mod_sets[gi]);
        char name[128], gid[24];
        snprintf(name, sizeof(name), "%s", L->games[gi].name);
        snprintf(gid, sizeof(gid), "%s", L->games[gi].id);
        int on = mods_on(&set);
        bool active = L->games[gi].active;
        begin_progress(on ? "正在内置模组" : "正在拆除模组");
        ModResult res;
        plat_keep_awake(true);
        bool ok = lib_mods_apply(L, gi, &set, home_progress, &res, err, sizeof(err));
        plat_keep_awake(false);
        reload();
        if (!ok) {
            int now = find_game(gid);
            static ModSet after;
            mods_set_free(&after);
            bool none = now < 0 || lib_mods_scan(L, now, &after) < 0 || !after.applied;
            message(C_BAD, on ? "模组未内置" : "模组未拆除", "%s\n\n%s", err,
                    none ? "当前未内置任何模组。" : "游戏文件已恢复原样。");
            break;
        }
        if (!on) {
            message(C_ACCENT, "模组已拆除", "%s 已恢复为自带文件。", name);
            break;
        }
        char size[32], body[900];
        fmt_bytes(res.bytes, size, sizeof(size));
        snprintf(body, sizeof(body), "%d 个模组%s，位于 %s。", on, on == 1 ? "" : "s", name);
        if (res.replaced || res.added)
            snprintf(body + strlen(body), sizeof(body) - strlen(body), " 游戏文件：替换 %d 个，新增 %d 个（%s）。",
                     res.replaced, res.added, size);
        if (res.modules)
            snprintf(body + strlen(body), sizeof(body) - strlen(body), " 代码：改动 %d 个模块%s。", res.modules,
                     res.modules == 1 ? "" : "s");
        snprintf(body + strlen(body), sizeof(body) - strlen(body), "%s%s\n\n%s", res.note[0] ? "\n\n" : "", res.note,
                 active ? when_text() : "下次切换到该游戏时生效。");
        message(res.note[0] ? C_WARN : C_ACCENT, "内置模组", "%s", body);
        break;
    }
    case ACT_CONVERT: {
        const ConvertProgram *p = &U.plan.programs[U.plan_prog];
        char title[160];
        snprintf(title, sizeof(title), "正在转换 %s", p->name);
        begin_progress(title);
        ConvertResult res;
        plat_keep_awake(true);
        bool ok = convert_run(L, &U.plan, U.plan_prog, U.allow_older, U.keys_path, progress_cb, &res, err, sizeof(err));
        plat_keep_awake(false);
        reload();
        if (!ok) {
            message(C_BAD, "转换失败", "%s\n\n%s", err,
                    p->library >= 0 ? "库中的游戏未被改动。" : "未向库中添加任何内容。");
            break;
        }
        char size[32], extra[1000] = "", place[64] = "";
        fmt_bytes((int64_t)res.romfs_size, size, sizeof(size));
        int gi = find_game(res.id);
        bool active = gi >= 0 && U.lib.games[gi].active;
        snprintf(extra, sizeof(extra), "%s%s%s任天堂补丁：%s。%s%s%s%s", res.fixes[0] ? "修复：" : "", res.fixes,
                 res.fixes[0] ? ".\n" : "", res.compat, res.dlc[0] ? "\\nDLC：" : "", res.dlc,
                 res.warnings[0] ? "\n\n" : "", res.warnings);
        if (res.replaced) snprintf(place, sizeof(place), "，替换 %s（存档已保留）", res.replaced_version);
        U.del_bytes = 0;
        U.del_dlc = false;
        U.del_n = 0;
        const char *paths[2] = {U.plan.base_path, strcmp(U.plan.update_path, U.plan.base_path) ? U.plan.update_path : ""};
        for (int k = 0; k < 2; k++) {
            int64_t sz = 0;
            bool d = false;
            if (paths[k][0] && vfs_stat(VFS_SD, paths[k], &d, &sz) == 0 && del_add(paths[k])) U.del_bytes += sz;
        }
        int ndel = U.del_n;
        char freed[32], head[600];
        fmt_bytes(U.del_bytes, freed, sizeof(freed));
        snprintf(head, sizeof(head), "%s %s 已在库中%s（%s，耗时 %d:%02d）。%s", res.name, res.version, place,
                 size, res.seconds / 60, res.seconds % 60, active ? when_text() : "可在游戏库中切换到它。");
        snprintf(U.dlg_title, sizeof(U.dlg_title), "%s %s", res.replaced ? "已更新：" : "已转换：", res.name);
        if (!ndel) {
            message(C_ACCENT, U.dlg_title, "%s\n\n%s", head, extra);
            break;
        }
        U.dlg = DLG_CONFIRM;
        U.act = ACT_DELETE_DUMPS;
        U.dlg_color = C_ACCENT;
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%s\\n\\n%s\\n\\n删除文件%s 以释放 %s 吗？", head, extra,
                 ndel == 1 ? "" : "s", freed);
        return;
    }
    case ACT_DELETE_DUMPS: {
        int done = 0;
        for (int k = 0; k < U.del_n; k++)
            if (U.del_paths[k][0] && vfs_delete(VFS_SD, U.del_paths[k]) == 0) {
                app_log("deleted the dump %s after %s", U.del_paths[k], U.del_dlc ? "添加后" : "转换后");
                done++;
            }
        reload();
        if (U.sel[TAB_CONVERT] >= U.nsp_count) U.sel[TAB_CONVERT] = U.nsp_count ? U.nsp_count - 1 : 0;
        message(C_ACCENT, "文件已删除", "已删除 %d 个文件%s。%s", done, done == 1 ? "" : "s",
                U.del_dlc ? "DLC 仍保留在游戏中。" : "游戏仍保留在库中。");
        break;
    }
    case ACT_ADD_HOST: {
        AppEntry app = U.apps[U.act_arg];
        char name[64];
        snprintf(name, sizeof(name), "%s", app.name[0] ? app.name : "该游戏");
        bool ok = lib_host_add(L, app.id, app.name, err, sizeof(err));
        reload();
        if (ok) {
            int hi = hosts_find(&L->hs, app.id);
            if (hi >= 0 && !L->hs.list[hi].npdm)
                message(C_WARN, "已添加宿主", "%s 现在已是宿主，但无法从主机读取它的权限。若它在游戏卡上，请插卡；若已被归档，请重新下载。然后在宿主（-）中移除它并重新添加。", name);
            else
                message(C_ACCENT, "已添加宿主", "%s 现在已是宿主。若游玩用户在其中还没有存档，请先启动它一次。", name);
        } else {
            message(C_BAD, "未能设置", "%s", err);
        }
        break;
    }
    case ACT_MOVE: {
        char name[128], host[64];
        snprintf(name, sizeof(name), "%s", L->games[U.act_arg].name);
        snprintf(host, sizeof(host), "%s", lib_host(L)->name);
        begin_progress("正在移动游戏");
        bool ok = lib_move(L, U.act_arg, progress_cb, err, sizeof(err));
        char note[260];
        snprintf(note, sizeof(note), "%s%s", L->switch_note[0] ? "\n\n" : "", L->switch_note);
        reload();
        if (ok) message(C_ACCENT, "已移动", "%s 现在位于 %s，连同存档。%s%s", name, host, when_text(), note);
        else message(C_BAD, "移动失败", "%s", err);
        break;
    }
    case ACT_SET_USER: {
        UserRow row = U.users[U.act_arg];
        bool ok = users_set_play(L, &row, err, sizeof(err));
        reload();
        if (ok)
            message(C_ACCENT, "游玩用户已设定", "游戏现在运行于 %s。%s", row.name,
                    U.lib.play_user_has_save ? "" : "\\n\\n切换游戏前，请先在此用户上启动一次宿主游戏。没有它？在游戏库（-）中选择其他宿主。");
        else message(C_BAD, "未更改", "%s", err);
        break;
    }
    default: U.dlg = DLG_NONE;
    }
    U.act = ACT_NONE;
}

static void open_users_at(const char *keep) {
    U.user_count = users_rows(&U.lib, U.users, USERS_MAX);
    if (!U.user_count) {
        message(C_WARN, "没有可选择的用户", "先在想要游玩的用户上启动一次 %s，再回到这里。",
                lib_host(&U.lib)->name);
        return;
    }
    U.user_sel = -1;
    for (int i = 0; i < U.user_count && U.user_sel < 0; i++)
        if (keep[0] ? !strcmp(U.users[i].hex, keep) : U.users[i].play) U.user_sel = i;
    for (int i = 0; i < U.user_count && U.user_sel < 0; i++)
        if (!users_change_blocker(&U.lib, &U.users[i])) U.user_sel = i;
    if (U.user_sel < 0) U.user_sel = 0;
    U.dlg = DLG_USERS;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "游玩用户");
}

static void open_users(void) { open_users_at(""); }

static void users_choose(void) {
    const UserRow *u = &U.users[U.user_sel];
    if (users_change_blocker(&U.lib, u)) return;
    U.act = ACT_SET_USER;
    U.act_arg = U.user_sel;
    U.dlg = DLG_CONFIRM;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "在 %s 上游玩吗？", u->name);
    snprintf(U.dlg_body, sizeof(U.dlg_body), "游戏将运行于 %s，各自拥有独立存档。每次切换前会备份其存档。", u->name);
}

static void users_keep_out(void) {
    char err[400], keep[33];
    UserRow row = U.users[U.user_sel];
    snprintf(keep, sizeof(keep), "%s", row.hex);
    if (!users_toggle_kept_out(&U.lib, &row, err, sizeof(err))) {
        message(C_WARN, "未更改", "%s", err);
        return;
    }
    reload();
    open_users_at(keep);
}

static void sd_icon(int x, int y);

static void draw_header(void) {
    Library *L = &U.lib;
    int ty = (HEAD_Y - gfx_line_height(FONT_HEAD)) / 2 + 2, cy = HEAD_Y / 2 + 1;
    gfx_circle(66, cy, 14, C_ACCENT);
    gfx_circle(61, cy - 5, 5, RGBA(255, 255, 255, 90));
    int x = 92 + gfx_text(FONT_HEAD, 92, ty, C_TEXT, "SeedFusion");
    gfx_text(FONT_SMALL, x + 12, ty + font_faces[FONT_HEAD].ascent - font_faces[FONT_SMALL].ascent, C_FAINT,
             "v" APP_VERSION);
    /* Top-right language switch: [中 | EN], tap to toggle, saved in config.ini. */
    {
        const int lw = 88, lh = 36;
        Rect lr = {EDGE_X + EDGE_W - lw, cy - lh / 2, lw, lh};
        g_lang_rect = lr;
        bool en = i18n_english();
        gfx_round(lr, 12, C_PANEL2);
        gfx_round_outline(lr, 12, 1, C_LINE);
        Rect hl = {lr.x + 3, lr.y + 3, lw / 2 - 4, lh - 6};
        Rect hr = {lr.x + lw / 2 + 1, lr.y + 3, lw / 2 - 4, lh - 6};
        if (!en) gfx_round(hl, 9, tint(C_ACCENT, 56));
        else gfx_round(hr, 9, tint(C_ACCENT, 56));
        text_center(FONT_BODY_BOLD, hl, en ? C_FAINT : C_TEXT, "中");
        text_center(FONT_BODY_BOLD, hr, en ? C_TEXT : C_FAINT, "EN");
    }

    const char *who = L->play_user_set ? L->play_user_name : "未设定游玩用户";
    int nw = gfx_text_width(FONT_BODY, who), nx = EDGE_X + EDGE_W - 14 - nw - 104;

    char free_s[32], free_line[48];
    fmt_bytes(L->sd_free, free_s, sizeof(free_s));
    snprintf(free_line, sizeof(free_line), "剩余 %s", free_s);
    int free_w = gfx_text_width(FONT_BODY, free_line);
    int free_x = nx - 64 - free_w;
    sd_icon(free_x - 28, cy - 11);
    gfx_text(FONT_BODY, free_x, ty, C_DIM, free_line);

    Rect av = {nx - 48, cy - 18, 36, 36};
    gfx_round(av, 10, C_PANEL2);
    gfx_round_outline(av, 10, 1, C_LINE);
    char ini[4];
    initials(L->play_user_set ? who : "?", ini);
    text_center(FONT_BODY_BOLD, av, L->play_user_set ? C_TEXT : C_FAINT, ini);
    gfx_text(FONT_BODY, nx, ty, L->play_user_set ? C_TEXT : C_WARN, who);
    gfx_fill((Rect){EDGE_X, HEAD_Y, EDGE_W, 1}, C_RULE);
}

static void draw_tabs(const char *status, Color sc) {
    const int chip_w = 160, chip_h = 52, gap = 12, y = 100;
    int x = EDGE_X;
    for (int i = 0; i < TAB_COUNT; i++) {
        Rect r = {x, y, chip_w, chip_h};
        g_tab_rects[i] = r;
        bool on = i == U.tab;
        if (on) {
            gfx_round(r, 18, tint(C_ACCENT, 26));
            gfx_round_outline(r, 18, 2, C_ACCENT);
        } else {
            gfx_round(r, 18, C_PANEL2);
        }
        gfx_text(FONT_BODY_BOLD, r.x + (r.w - gfx_text_width(FONT_BODY_BOLD, TAB_NAMES[i])) / 2,
                 r.y + (r.h - gfx_line_height(FONT_BODY_BOLD)) / 2,
                 on ? C_TEXT : C_DIM, TAB_NAMES[i]);
        x += chip_w + gap;
    }
    if (status) {
        Rect strip = {EDGE_X, 156, EDGE_W, 0};
        (void)strip;
        gfx_text(FONT_SMALL, EDGE_X, 154, sc, status);
    }
}

static void sd_icon(int x, int y) {
    gfx_round((Rect){x, y, 18, 22}, 3, C_TEXT);
    for (int k = 0; k < 6; k++) gfx_fill((Rect){x + 12 + k, y + k, 6 - k, 1}, C_BG);
    for (int k = 0; k < 3; k++) gfx_fill((Rect){x + 3 + k * 3, y + 3, 2, 5}, C_BG);
}

typedef struct { const char *btn, *label; } Hint;

static uint64_t hint_button_bit(const char *btn) {
    if (!strcmp(btn, "A")) return BTN_A;
    if (!strcmp(btn, "B")) return BTN_B;
    if (!strcmp(btn, "X")) return BTN_X;
    if (!strcmp(btn, "Y")) return BTN_Y;
    if (!strcmp(btn, "L")) return BTN_L;
    if (!strcmp(btn, "R")) return BTN_R;
    if (!strcmp(btn, "LR")) return BTN_R;
    if (!strcmp(btn, "ZL")) return BTN_ZL;
    if (!strcmp(btn, "ZR")) return BTN_ZR;
    if (!strcmp(btn, "+")) return BTN_PLUS;
    if (!strcmp(btn, "-")) return BTN_MINUS;
    if (!strcmp(btn, "R3")) return BTN_RS;
    return 0;
}

static void draw_footer(const Hint *h, int n) {
    gfx_fill((Rect){EDGE_X, FOOT_Y, EDGE_W, 1}, C_RULE);
    int cy = FOOT_Y + (SCREEN_H - FOOT_Y) / 2;
    /* A wrong count used to walk off the end of the caller's array and print
     * whatever followed it - a stack smash worth one crash per page. Anything
     * without both key and label is skipped. */
    int live[12], ln = 0;
    for (int i = 0; i < n && ln < 12; i++)
        if (h[i].btn && h[i].label) live[ln++] = i;
    int x = EDGE_X + EDGE_W - 14;
    for (int k = ln - 1; k >= 0; k--) {
        const Hint *e = &h[live[k]];
        int w = hint_w(e->btn, e->label);
        x -= w;
        Rect hit = {x - 10, FOOT_Y + 6, w + 20, SCREEN_H - FOOT_Y - 12};
        hit_add(hit, hint_button_bit(e->btn));
        hint(x, cy - 15, e->btn, e->label);
        x -= 32;
    }
}


static void loader_status(const char **text, Color *c) {
    const Library *L = &U.lib;
    *text = NULL;
    *c = C_DIM;
    if (L->journal_pending) { *text = "The last switch didn't finish. Check the runlog."; *c = C_BAD; }
    else if (!L->hs.klfs_on && L->old_loader_gone) { *text = "旧加载器已移除，请重启主机。"; *c = C_WARN; }
    else if (!L->hs.klfs_on && L->old_loader) { *text = "删除 SD:/kaihen/s2_ml.lua 后重启。"; *c = C_WARN; }
    else if (!L->hs.klfs_on) { *text = "kaiHEN 的 LayeredFS 未开启。"; *c = C_WARN; }
}

static const char *when_text(void) { return when_text_for(true); }

static const char *when_text_for(bool hosted) {
    static char buf[200];
    const Library *L = &U.lib;
    if (!L->play_user_set)
        snprintf(buf, sizeof(buf), "先选择游玩用户：存档页按 Y。");
    else if (hosted && lib_host_unguarded(L))
        snprintf(buf, sizeof(buf), "Start %s on %s to play. Never on the launcher's user: the game would use its "
                 "save.", lib_host(L)->name, L->play_user_name);
    else
        snprintf(buf, sizeof(buf), "在 %s 上启动 %s 开始游玩。", lib_host(L)->name, L->play_user_name);
    return buf;
}

static int kaihen_fork(void); /* 1 = kaiHEN 是 nx2 fork（能从 U 盘读 RomFS） */

/* One read of the drive per selection change, not per frame: a failed attempt is
 * remembered too, so an unplugged drive does not retry in the draw loop. */
static const Image *ug_big(const char *id) {
    if (g_ug_big_tried && !strcmp(g_ug_big_id, id)) return g_ug_big.px ? &g_ug_big : NULL;
    img_free(&g_ug_big);
    snprintf(g_ug_big_id, sizeof(g_ug_big_id), "%s", id);
    g_ug_big_tried = true;
    void *jpg;
    size_t jn;
    if (!usbmove_icon(id, &jpg, &jn)) return NULL;
    Image full;
    if (img_decode_jpeg(jpg, (int)jn, &full)) {
        img_scale(&full, 176, 176, &g_ug_big);
        img_free(&full);
    }
    free(jpg);
    return g_ug_big.px ? &g_ug_big : NULL;
}


static void draw_library(void) {
    Library *L = &U.lib;
    const int rowh = LIB_ROW_H, per = lib_per();
    const int rows = lib_rows();
    if (U.sel[TAB_LIBRARY] >= rows) U.sel[TAB_LIBRARY] = rows ? rows - 1 : 0;
    if (!g_list_drag && !g_list_pinned) ensure_visible(TAB_LIBRARY, rows, per);
    lib_set_px(lib_px(), rows); /* keep the pixel scroll inside the list */
    Rect area = {LEFT_X, LIST_Y, LEFT_W, per * rowh};
    const int top_row = U.scroll[TAB_LIBRARY], off = U.scroll_px[TAB_LIBRARY];
    gfx_clip(area);
    list_rows(area, rowh, top_row, rows, per, U.sel[TAB_LIBRARY], -off);
    for (int k = 0; k <= per; k++) {
        int i = top_row + k;
        if (i < 0 || i >= rows) continue;
        Rect r = {area.x, area.y + k * rowh - off, area.w, rowh};
        if (row_usb(i)) {
            const int u = i - L->count;
            const Rect ir = {r.x + 14, r.y + 12, 64, 64};
            if (g_ug_icon[u].px) gfx_image(&g_ug_icon[u], ir, 12, 255);
            else {
                gfx_round(ir, 12, tint(C_INFO, 45));
                text_center(FONT_TITLE, ir, C_INFO, "U");
            }
            gfx_text_ellipsis(FONT_BODY, r.x + 94, r.y + 14, r.w - 110, C_TEXT, g_ug_name[u]);
            char sub[220], sz[32], plate[96] = "";
            const bool fork = kaihen_fork() == 1;
            if (g_ug_pub[u][0] || g_ug_ver[u][0])
                snprintf(plate, sizeof(plate), "%s%s%s", g_ug_pub[u],
                         g_ug_pub[u][0] && g_ug_ver[u][0] ? "  \xe2\x80\xa2  " : "", g_ug_ver[u]);
            if (g_ug_size[u] >= 0) {
                fmt_bytes((unsigned long long)g_ug_size[u], sz, sizeof(sz));
                snprintf(sub, sizeof(sub), "在 U 盘上%s%s  \xe2\x80\xa2  %s  \xe2\x80\xa2  %s",
                         plate[0] ? "  \xe2\x80\xa2  " : "", plate, sz, fork ? "按 A 直接从盘上跑" : "按 A 搬回并玩");
            } else
                snprintf(sub, sizeof(sub), "在 U 盘上%s%s  \xe2\x80\xa2  %s", plate[0] ? "  \xe2\x80\xa2  " : "",
                         plate, fork ? "按 A 直接从盘上跑" : "按 A 搬回并玩");
            gfx_circle(r.x + 99, r.y + 60, 5, C_INFO);
            gfx_text_ellipsis(FONT_SMALL, r.x + 112, r.y + 48, r.w - 128, C_DIM, sub);
            continue;
        }
        const Game *g = &L->games[i];
        game_icon(g, (Rect){r.x + 14, r.y + 12, 64, 64}, false);
        int bx = r.x + r.w - 16;
        const char *tag = g->active ? "运行中" : !g->builtin && g->host >= 0 ? "其他宿主"
                        : !g->builtin && !g->parked ? "无文件" : NULL;
        if (tag) {
            bx -= gfx_text_width(FONT_SMALL, tag) + 22;
            pill(bx, r.y + 14, tag, g->active ? C_ACCENT : g->host >= 0 ? C_PANEL2 : tint(C_BAD, 50),
                 g->active ? C_ACCENT_DK : g->host >= 0 ? C_DIM : C_BAD);
            bx -= 8;
        }
        gfx_text_ellipsis(FONT_BODY, r.x + 94, r.y + 14, bx - (r.x + 94) - 8, C_TEXT, g->name);
        char sub[200];
        const char *st;
        Color sc;
        status_style(g, &st, &sc);
        snprintf(sub, sizeof(sub), "%s%s%s", g->publisher[0] ? g->publisher : (g->builtin ? "" : "未知发行商"),
                 g->version[0] ? "  \xe2\x80\xa2  " : "", g->version);
        gfx_circle(r.x + 99, r.y + 60, 5, sc);
        gfx_text_ellipsis(FONT_SMALL, r.x + 112, r.y + 48, r.w - 128, C_DIM, sub[0] ? sub : st);
    }
    gfx_unclip();
    scrollbar(area, U.scroll[TAB_LIBRARY], rows, per);

    Rect d = {RIGHT_X, LIST_Y, RIGHT_W, LIST_H - 8};
    panel(d);
    if (!rows) {
        if (!L->host_chosen) {
            gfx_text(FONT_BODY_BOLD, d.x + 28, d.y + 28, C_TEXT, "尚无宿主");
            gfx_text_wrap(FONT_SMALL, d.x + 28, d.y + 64, d.w - 56, 6, C_DIM,
                          "你的游戏以某个已安装游戏（宿主）运行。按 - 选择。");
        }
        return;
    }
    if (row_usb(U.sel[TAB_LIBRARY])) {
        const int u = U.sel[TAB_LIBRARY] - L->count;
        const Rect ir = {d.x + 20, d.y + 20, 128, 128};
        const Image *big = ug_big(g_ug_id[u]);
        if (big) gfx_image(big, ir, 16, 255);
        else if (g_ug_icon[u].px) gfx_image(&g_ug_icon[u], ir, 16, 255);
        else {
            gfx_round(ir, 16, tint(C_INFO, 45));
            text_center(FONT_HERO, ir, C_INFO, "U");
        }
        /* Same panel geometry as an SD game below: icon + title at the top,
         * info rows anchored at the fixed d.y+166 baseline across the full
         * panel width, notes in the free slot, and the action button pinned
         * to the bottom. The old flow layout let the info block slide down
         * with the title and get clipped by the panel's bottom edge. */
        const bool fork = kaihen_fork() == 1;
        int tx = d.x + 168, tw = d.w - 188, y = d.y + 20;
        y += gfx_text_wrap(FONT_TITLE, tx, y, tw, 2, C_TEXT, g_ug_name[u]);
        char plate[120] = "";
        if (g_ug_pub[u][0] || g_ug_ver[u][0])
            snprintf(plate, sizeof(plate), "%s%s%s", g_ug_pub[u],
                     g_ug_pub[u][0] && g_ug_ver[u][0] ? "  \xe2\x80\xa2  " : "", g_ug_ver[u]);
        gfx_text_ellipsis(FONT_BODY, tx, y + 2, tw, C_DIM, plate[0] ? plate : "U 盘上的游戏");
        y += gfx_line_height(FONT_BODY) + 12;
        int fx = d.x + 20, fw = d.w - 40;
        int fy = y + 18 > d.y + 166 ? y + 18 : d.y + 166;
        info_row(fx, fy, fw, "位置", "U 盘上的游戏库", C_INFO);
        fy += INFO_H;
        if (g_ug_size[u] >= 0) {
            char sz[32];
            fmt_bytes((unsigned long long)g_ug_size[u], sz, sizeof(sz));
            info_row(fx, fy, fw, "大小", sz, C_TEXT);
            fy += INFO_H;
        }
        info_row(fx, fy, fw, "目录", g_ug_id[u], C_DIM);
        fy += INFO_H;
        Rect act = {d.x + 20, d.y + d.h - 80, d.w - 40, 60};
        int note_lines = (act.y - 10 - (fy + 6)) / gfx_line_height(FONT_SMALL);
        if (note_lines > 3) note_lines = 3;
        if (note_lines > 0)
            gfx_text_wrap(FONT_SMALL, fx, fy + 6, fw, note_lines, C_DIM,
                          fork ? "按 A 从盘上跑：代码拷入宿主目录，RomFS 留在盘上；存档保留。R3 只搬回卡上，不启动。"
                               : "这版读不了盘上 RomFS：按 A 整份搬回 SD 卡并启动；R3 只搬回不启动。");
        gfx_round(act, act.h / 2, C_ACCENT);
        const char *lab = fork ? "从盘上跑" : "搬回并玩";
        int bw = glyph_w("A") + 12 + gfx_text_width(FONT_BODY_BOLD, lab);
        int bx = act.x + (act.w - bw) / 2;
        button_glyph(bx, act.y + (act.h - 30) / 2, "A", C_ACCENT_DK, C_ACCENT);
        gfx_text(FONT_BODY_BOLD, bx + glyph_w("A") + 12,
                 act.y + (act.h - gfx_line_height(FONT_BODY_BOLD)) / 2, C_ACCENT_DK, lab);
        return;
    }
    const Game *g = &L->games[U.sel[TAB_LIBRARY]];
    game_icon(g, (Rect){d.x + 20, d.y + 20, 128, 128}, true);
    int tx = d.x + 168, tw = d.w - 188;
    int y = d.y + 20;
    y += gfx_text_wrap(FONT_TITLE, tx, y, tw, 2, C_TEXT, g->name);
    gfx_text_ellipsis(FONT_BODY, tx, y + 2, tw, C_DIM, g->publisher[0] ? g->publisher : "发行商未知");
    y += gfx_line_height(FONT_BODY) + 12;
    const char *st;
    Color sc;
    status_style(g, &st, &sc);
    int px = tx;
    px += pill(px, y, st, tint(sc, 45), sc) + 8;
    const Host *gh = lib_game_host(L, g);
    if (g->active) pill(px, y, "运行中", C_ACCENT, C_ACCENT_DK);
    else if (gh && !g->builtin) {
        char in[80];
        snprintf(in, sizeof(in), "在 %s 中", gh->name);
        pill(px, y, in, C_PANEL2, C_DIM);
    } else if (g->parked) pill(px, y, "位于 SD 卡", C_PANEL2, C_DIM);

    char v[160], a[32], b[32];
    int fy = y + 28 + 18 > d.y + 166 ? y + 28 + 18 : d.y + 166, fx = d.x + 20, fw = d.w - 40;
    if (g->builtin) snprintf(v, sizeof(v), "已安装在主机上");
    else if (g->romfs_size >= 0) {
        fmt_bytes(g->romfs_size + (g->exefs_size > 0 ? g->exefs_size : 0), a, sizeof(a));
        snprintf(v, sizeof(v), "%s", a);
    } else snprintf(v, sizeof(v), "文件不在 SD 卡上");
    info_row(fx, fy, fw, "游戏文件", v, g->builtin || gh || g->parked ? C_TEXT : C_BAD);
    fy += INFO_H;
    if (g->active || (gh && !g->builtin)) snprintf(v, sizeof(v), "正被 %s 使用", L->play_user_name);
    else if (g->slot) {
        fmt_bytes(g->slot_stats.bytes, b, sizeof(b));
        snprintf(v, sizeof(v), "已保留（%s）", b);
    } else snprintf(v, sizeof(v), "尚无");
    info_row(fx, fy, fw, "存档", v, g->slot || g->active || gh ? C_TEXT : C_DIM);
    fy += INFO_H;
    if (g->title_id) {
        char num[40] = "";
        if (g->version_code > 0 && version_code_from_text(g->version) != g->version_code)
            snprintf(num, sizeof(num), " (%lld)", (long long)g->version_code);
        snprintf(v, sizeof(v), "%016llX%s%s%s", (unsigned long long)g->title_id, g->version[0] ? "  \xe2\x80\xa2  " : "",
                 g->version, g->version[0] ? num : "");
        info_row(fx, fy, fw, "标题 ID", v, C_TEXT);
        fy += INFO_H;
    }
    if (g->added[0]) {
        if (g->prev_version[0])
            snprintf(v, sizeof(v), "%s，原为 %s%s%s", g->added, g->prev_version, g->source[0] ? "，来自 " : "", g->source);
        else snprintf(v, sizeof(v), "%s%s%s", g->added, g->source[0] ? " 来自 " : "", g->source);
        info_row(fx, fy, fw, g->prev_version[0] ? "已更新" : "已添加", v, C_TEXT);
        fy += INFO_H;
    }
    if (!g->builtin && !g->unknown && (gh || g->parked)) {
        Color cc = C_DIM;
        compat_text(g, v, sizeof(v), &cc);
        info_row(fx, fy, fw, "补丁", v, cc);
        fy += INFO_H;
    }
    const char *glang = g->builtin || g->unknown ? "" : lib_language(g->id);
    if (glang[0]) {
        snprintf(v, sizeof(v), "%s（%s）", lib_lang_label(glang), glang);
        info_row(fx, fy, fw, "语言", v, C_TEXT);
        fy += INFO_H;
    }
    if (g->dlc && g->dlc[0]) {
        if (dlc_count(g) > 3) snprintf(v, sizeof(v), "内置 %d 个追加内容", dlc_count(g));
        else snprintf(v, sizeof(v), "内置 %s", g->dlc_names[0] ? g->dlc_names : g->dlc);
        info_row(fx, fy, fw, "DLC", v, C_GOOD);
        fy += INFO_H;
    }
    if (g->has_compat_words) {
        info_row(fx, fy, fw, "设置项", "任天堂为此游戏提供的", C_TEXT);
        fy += INFO_H;
    }
    Rect act = {d.x + 20, d.y + d.h - 80, d.w - 40, 60};
    const char *why = lib_switch_blocker(L, U.sel[TAB_LIBRARY]);
    const char *ntitle = NULL, *nbody = NULL;
    Color ncol = C_ACCENT;
    char nb[200], mt[96];
    bool elsewhere = gh && !g->builtin && L->host_chosen && g->host != L->host;
    const char *mwhy = elsewhere ? lib_move_blocker(L, U.sel[TAB_LIBRARY]) : NULL;
    if (g->unknown) {
        ntitle = "不在库中", nbody = "按 A 辨认它是哪个游戏，或作为新游戏添加。";
        ncol = C_WARN;
    } else if (g->active) {
        snprintf(nb, sizeof(nb), "%s", when_text());
        ntitle = "运行中的游戏", nbody = nb;
    } else if (elsewhere) {
        snprintf(mt, sizeof(mt), "在 %s 中", gh->name);
        snprintf(nb, sizeof(nb), "%s", mwhy ? mwhy : "按 A 连同存档一起移动到此处。");
        ntitle = mt, nbody = nb, ncol = mwhy ? C_WARN : C_INFO;
    } else if (why) {
        ntitle = "暂无法切换", nbody = why, ncol = C_WARN;
    }
    int act_top = nbody ? act.y + act.h - notice_height(act.w, ntitle, nbody) : act.y;
    int note_lines = (act_top - 10 - (fy + 6)) / gfx_line_height(FONT_SMALL);
    if (g->notes[0] && note_lines > 0) gfx_text_wrap(FONT_SMALL, fx, fy + 6, fw, note_lines > 2 ? 2 : note_lines, C_DIM, g->notes);
    if (nbody) {
        notice_bottom(act.x, act.y + act.h, act.w, ncol, ntitle, nbody);
    } else {
        gfx_round(act, act.h / 2, C_ACCENT);
        snprintf(v, sizeof(v), "切换到 %s", g->name);
        int w = glyph_w("A") + 12 + gfx_text_width(FONT_BODY_BOLD, v);
        if (w > act.w - 40) w = act.w - 40;
        int x = act.x + (act.w - w) / 2;
        button_glyph(x, act.y + (act.h - 30) / 2, "A", C_ACCENT_DK, C_ACCENT);
        gfx_text_ellipsis(FONT_BODY_BOLD, x + glyph_w("A") + 12, act.y + (act.h - gfx_line_height(FONT_BODY_BOLD)) / 2,
                          w - glyph_w("A") - 12, C_ACCENT_DK, v);
    }

}

static void library_compat(void) {
    Library *L = &U.lib;
    if (!L->count) return;
    int i = U.sel[TAB_LIBRARY];
    if (row_usb(i)) { message(C_INFO, "这一份在 U 盘上", "补丁只对 SD 卡上的那份起作用。先按 R3 搬回来。"); return; }
    Game *g = &L->games[i];
    if (g->builtin) { message(C_INFO, g->name, "宿主游戏无需补丁。"); return; }
    if (g->unknown || !(g->host >= 0 || g->parked)) {
        message(C_WARN, "无文件可打补丁", "%s 的文件不在 SD 卡上。", g->name);
        return;
    }
    if (g->compat.state == COMPAT_ST_APPLIED && g->compat.have_original) {
        U.dlg = DLG_CONFIRM;
        U.act = ACT_COMPAT_REVERT;
        U.act_arg = i;
        U.dlg_color = C_WARN;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "移除 %s 的任天堂补丁吗？", g->name);
        snprintf(U.dlg_body, sizeof(U.dlg_body), "这将还原 %s 的文件并去除 %d 项补丁%s。仅用于测试。", g->name, g->compat.changes, g->compat.changes == 1 ? "" : "es");
        return;
    }
    if (!L->patcher_present) {
        char err[200];
        if (!compat_ensure_patcher(false, err, sizeof(err))) {
            message(C_WARN, "无法获取任天堂补丁器", "SeedSwap 会从主机系统中拷贝。%s", err);
            return;
        }
        L->patcher_present = true;
    }
    U.act = ACT_COMPAT;
    U.act_arg = i;
    run_action();
}

/* R3 在库页：把选中的游戏搬到另一边。SD 上的整目录传到 U 盘，U 盘上的整目录
 * 搬回 SD；两边都是先逐个文件核对大小，再删原件。
 * mode 0 = 只搬，1 = 搬回并启动，2 = 原地从 U 盘启动（要 kaiHEN 的 nx2 fork）。 */
static void library_usb_move(int mode) {
    const bool play = mode != 0;
    Library *L = &U.lib;
    int i = U.sel[TAB_LIBRARY];
    if (!usbmsc_ready()) {
        message(C_WARN, "没有挂上 U 盘",
                "U 盘上的游戏库要挂着才看得见。到最下面的「U盘」页按 Y 挂上，再回这一页。");
        return;
    }
    if (row_usb(i)) {
        const int u = i - L->count;
        char s[32];
        s[0] = 0;
        if (g_ug_size[u] > 0) fmt_bytes((unsigned long long)g_ug_size[u], s, sizeof(s));
        snprintf(U.move_id, sizeof(U.move_id), "%s", g_ug_id[u]);
        U.move_play = play;
        if (mode == 2) {
            U.dlg = DLG_CONFIRM;
            U.act = ACT_USB_PLAY;
            U.dlg_color = C_ACCENT;
            snprintf(U.dlg_title, sizeof(U.dlg_title), "从 U 盘直接跑 %s？", g_ug_name[u]);
            snprintf(U.dlg_body, sizeof(U.dlg_body),
                     "只把它的代码（exefs.nsp，几十 MB）拷进当前宿主的目录，RomFS（%s）仍留在 U 盘上，"
                     "由 kaiHEN 的 nx2 边跑边读。\n\n"
                     "宿主里原来那个游戏会先收回卡上（存档照样存进它自己的槽）。"
                     "游戏运行期间 U 盘必须一直插着，也不能同时用 SeedSwap 读写这块盘。",
                     s[0] ? s : "大小未知");
            return;
        }
        U.dlg = DLG_CONFIRM;
        U.act = ACT_USB_IN;
        U.dlg_color = C_ACCENT;
        if (play) {
            snprintf(U.dlg_title, sizeof(U.dlg_title), "搬回 SD 卡并启动 %s？", g_ug_name[u]);
            snprintf(U.dlg_body, sizeof(U.dlg_body),
                     "会先把整个 games/%s 目录（%s）拷回卡上、核对大小后删掉 U 盘那份，"
                     "接着直接切换到它。卡上要留出这么多空间，过程中别拔 U 盘。", U.move_id, s[0] ? s : "大小未知");
        } else {
            snprintf(U.dlg_title, sizeof(U.dlg_title), "把 %s 搬回 SD 卡？", g_ug_name[u]);
            snprintf(U.dlg_body, sizeof(U.dlg_body),
                     "整个 games/%s 目录（%s）会拷回卡上的库，每个文件核对完大小才删掉 U 盘上那份。"
                     "卡上要留出这么多空间。过程中别拔 U 盘。", U.move_id, s[0] ? s : "大小未知");
        }
        return;
    }
    const Game *g = &L->games[i];
    if (g->builtin) { message(C_INFO, g->name, "宿主游戏装在主机上，不在库里，没有可搬的目录。"); return; }
    if (g->active) { message(C_WARN, "正在运行", "%s 正在使用，先切到别的游戏再搬。", g->name); return; }
    if (g->unknown) { message(C_WARN, "没认出这个游戏", "先在库页按 A 认出它是哪个游戏，再搬。"); return; }
    if (!g->parked) {
        message(C_WARN, "文件不在库目录里",
                "%s 已经切换进某个宿主的目录了，游戏文件现在不在 %s 下。先在库页按 A 切换到别的游戏，"
                "等它回到库里再传。", g->name, GAMES_DIR);
        return;
    }
    char s[32];
    s[0] = 0;
    int64_t sz = usbmove_size(g->id);
    if (sz > 0) fmt_bytes((unsigned long long)sz, s, sizeof(s));
    /* Ask for the drive now, so a missing stick is a sentence instead of a
     * transfer that quietly does nothing. A volume that was mounted before the
     * stick was pulled still answers "ready", so probe it for real. */
    if (usbmsc_ready() && usbmsc_free() < 0) usbmsc_umount();
    if (!usbmsc_ready() && !usbmsc_mount()) {
        char why[220];
        snprintf(why, sizeof(why), "%s", usbmsc_error());
        seedmtp_note("传U盘中止 %s：U 盘没挂上（%s）", g->id, why);
        message(C_BAD, "U 盘没有挂上",
                "没检测到 U 盘。把盘插到主机下面的 USB-C 口，等两秒，到「U盘」页按 Y 刷新，"
                "看到盘里内容再回来传。\n\n（%s）", why[0] ? why : "查不到 USB 接口");
        return;
    }
    snprintf(U.move_id, sizeof(U.move_id), "%s", g->id);
    U.move_play = false;
    U.dlg = DLG_CONFIRM;
    U.act = ACT_USB_OUT;
    U.dlg_color = C_WARN;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "把 %s 传到 U 盘？", g->name);
    snprintf(U.dlg_body, sizeof(U.dlg_body),
             "整个 games/%s 目录（%s）会拷到 U 盘的 games/ 下，核对完大小才删掉卡上的原件。"
             "搬走后它就不在 SD 卡上了，到时在库里选中它按 A 就能搬回来并启动。", U.move_id, s[0] ? s : "大小未知");
}

/* ZL：给选中的游戏挑语言。只开列表，选完再写，省得一下下按着试。 */
static void library_language(void) {
    Library *L = &U.lib;
    if (!lib_rows()) return;
    int i = U.sel[TAB_LIBRARY];
    U.lang_usb = row_usb(i);
    if (U.lang_usb) {
        const int u = i - L->count;
        snprintf(U.lang_id, sizeof(U.lang_id), "%s", g_ug_id[u]);
        snprintf(U.lang_name, sizeof(U.lang_name), "%s", g_ug_name[u]);
    } else {
        Game *g = &L->games[i];
        if (g->builtin) { message(C_INFO, g->name, "宿主游戏装在主机上，由系统按主机语言跑，这一项对它无效。"); return; }
        snprintf(U.lang_id, sizeof(U.lang_id), "%s", g->id);
        snprintf(U.lang_name, sizeof(U.lang_name), "%s", g->name);
    }
    const char *cur = lib_language(U.lang_id);
    int k = 0;
    for (int j = 0; j < LIB_LANG_COUNT; j++)
        if (!strcmp(LIB_LANGS[j], cur)) k = j;
    U.lang_sel = k;
    U.lang_top = k >= HOST_ROWS ? k - HOST_ROWS + 1 : 0;
    U.dlg = DLG_LANG;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "%s 的语言", U.lang_name);
}

static void library_lang_choose(void) {
    const char *code = LIB_LANGS[U.lang_sel];
    if (!lib_set_language(U.lang_id, code)) {
        U.dlg = DLG_NONE;
        message(C_BAD, "语言没有存下", "写不了卡上的 lang 目录（%s）。", vfs_last_error());
        return;
    }
    lib_apply_language(&U.lib, U.lang_id);
    U.dlg = DLG_NONE;
    message(C_INFO, U.lang_name, "游戏语言：%s\n\n%s", lib_lang_label(code),
            !code[0] ? "游戏照旧听系统的，和以前一样。"
                     : "下次启动它，游戏问「现在是什么语言」时得到的就是这个码；"
                       "有些游戏只认自己带的语言包，换了也一样。");
}

static void library_delete(void) {
    Library *L = &U.lib;
    if (!L->count) return;
    int i = U.sel[TAB_LIBRARY];
    if (row_usb(i)) {
        message(C_INFO, "这一份在 U 盘上", "Y 只删 SD 卡上的游戏。要动这一份请按 R3 把它搬回 SD 卡。");
        return;
    }
    const Game *g = &L->games[i];
    const char *why = lib_delete_blocker(L, i);
    if (why) { message(C_WARN, "无法删除", "%s", why); return; }
    int64_t gb, sb;
    lib_delete_sizes(L, i, &gb, &sb);
    char gs[32], ss[32];
    fmt_bytes(gb, gs, sizeof(gs));
    U.dlg = DLG_CONFIRM;
    U.act = ACT_DELETE_GAME;
    U.act_arg = i;
    U.del_saves_offer = sb >= 0;
    U.del_saves = false;
    U.dlg_color = C_WARN;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "删除 %s？", g->name);
    if (sb >= 0) {
        fmt_bytes(sb, ss, sizeof(ss));
        snprintf(U.dlg_body, sizeof(U.dlg_body), "其文件（%s）将从 SD 卡删除。A 保留其存档（%s），X 一并删除存档。", gs, ss);
    } else {
        snprintf(U.dlg_body, sizeof(U.dlg_body), "其文件（%s）将从 SD 卡删除。", gs);
    }
}

static void open_hosts(void) {
    Library *L = &U.lib;
    U.host_row_count = 0;
    free(U.apps);
    U.app_count = lib_host_candidates(L, &U.apps);
    if (grow(&U.host_rows, &U.host_row_cap, L->hs.count + (U.app_count > 0 ? U.app_count : 0), sizeof(HostRow))) {
        for (int i = 0; i < L->hs.count; i++) U.host_rows[U.host_row_count++] = (HostRow){false, i};
        for (int i = 0; i < U.app_count; i++) U.host_rows[U.host_row_count++] = (HostRow){true, i};
    }
    U.host_sel = L->host_chosen ? L->host : 0;
    U.host_top = U.host_sel >= HOST_ROWS ? U.host_sel - HOST_ROWS + 1 : 0;
    U.dlg = DLG_HOSTS;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "宿主");
}

static void add_host_confirm(int app) {
    const AppEntry *a = &U.apps[app];
    char hex[17];
    hosts_hex(a->id, hex);
    U.act = ACT_ADD_HOST;
    U.act_arg = app;
    U.dlg = DLG_CONFIRM;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "将 %s 用作宿主吗？", a->name[0] ? a->name : hex);
    snprintf(U.dlg_body, sizeof(U.dlg_body), "在把游戏切进去之前，它仍以自身身份运行。无需重启。");
}

static void hosts_choose(void) {
    Library *L = &U.lib;
    if (!U.host_row_count) return;
    int i = U.host_rows[U.host_sel].i;
    if (U.host_rows[U.host_sel].app) { add_host_confirm(i); return; }
    U.dlg = DLG_NONE;
    if (i != L->host || !L->host_chosen) {
        lib_set_host(L, i);
        reload();
        U.sel[TAB_LIBRARY] = lib_active(L) >= 0 ? lib_active(L) : 0;
    }
}

static void settings_note(const Game *g, const Host *H, const char *extra, char *out, size_t n) {
    snprintf(out, n, "%s has Nintendo settings that %s doesn't (%s). %s gets them too. If it acts up, try another "
             "host.\n\n", H->name, g->name, extra, g->name);
}

static void adopt_offer(int i) {
    Library *L = &U.lib;
    Game *g = &L->games[i];
    U.dlg = DLG_CONFIRM;
    U.act = ACT_ADOPT;
    U.act_arg = i;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "将此游戏加入库中吗？");
    snprintf(U.dlg_body, sizeof(U.dlg_body), "SeedSwap 不识别 %s 目录中的游戏。这会将其加入库中，并保留当前存档，以便再次切换游戏。",
             g->host >= 0 && g->host < L->hs.count ? L->hs.list[g->host].name : "该宿主");
}

static void link_offer(int i) {
    Library *L = &U.lib;
    U.link_unknown = i;
    U.link_program = lib_unknown_program(L, i);
    U.link_rows = 1;
    if (!grow(&U.link, &U.link_cap, L->count + 1, sizeof(int))) return;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < L->count; k++) {
            const Game *x = &L->games[k];
            if (x->builtin || x->unknown || x->host >= 0) continue;
            bool same = U.link_program && x->title_id == U.link_program;
            if (same == (pass == 0)) U.link[U.link_rows++ - 1] = k;
        }
    if (U.link_rows == 1) {
        adopt_offer(i);
        return;
    }
    U.link_sel = U.link_program && L->games[U.link[0]].title_id == U.link_program ? 1 : 0;
    U.link_top = 0;
    U.dlg = DLG_LINK;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "这是哪个游戏？");
}

static void link_choose(void) {
    Library *L = &U.lib;
    int i = U.link_unknown;
    if (U.link_sel == 0) {
        adopt_offer(i);
        return;
    }
    const Game *g = &L->games[i], *x = &L->games[U.link[U.link_sel - 1]];
    const char *hn = g->host >= 0 && g->host < L->hs.count ? L->hs.list[g->host].name : "该宿主";
    U.link_game = U.link[U.link_sel - 1];
    U.dlg = DLG_CONFIRM;
    U.act = ACT_LINK;
    U.act_arg = i;
    U.dlg_color = x->parked ? C_WARN : C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "是 %s 吗？", x->name);
    char size[24];
    fmt_bytes(x->romfs_size + x->exefs_size, size, sizeof(size));
    if (x->parked)
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%s 在库中也有自己的副本（%s）。SeedSwap 会把 %s 文件夹中的游戏保留为 %s，连同当前存档，并删除库中副本。%s", x->name,
                 size, hn, x->name, x->slot ? " 其库中存档将转入备份（存档页）。" : "");
    else
        snprintf(U.dlg_body, sizeof(U.dlg_body), "SeedSwap 把 %s 文件夹中的游戏作为 %s 取用，连同当前存档，以便再次切换游戏。%s", hn, x->name,
                 x->slot ? " 其库中存档将转入备份（存档页）。" : "");
}

static void library_activate(void) {
    Library *L = &U.lib;
    if (!lib_rows()) return;
    int i = U.sel[TAB_LIBRARY];
    if (row_usb(i)) { library_usb_move(kaihen_fork() == 1 ? 2 : 1); return; }
    Game *g = &L->games[i];
    const char *why = lib_switch_blocker(L, i);
    if (g->unknown) {
        link_offer(i);
        return;
    }
    if (g->active) { message(C_ACCENT, g->name, "%s", when_text_for(!g->builtin)); return; }
    const Host *other = !g->builtin ? lib_game_host(L, g) : NULL;
    if (other && L->host_chosen && g->host != L->host) {
        const char *mwhy = lib_move_blocker(L, i);
        if (mwhy) { message(C_WARN, "暂无法移动", "%s", mwhy); return; }
        U.dlg = DLG_CONFIRM;
        U.act = ACT_MOVE;
        U.act_arg = i;
        char extra[120], note[300] = "";
        if (lib_host_adds_settings(g, lib_host(L), extra, sizeof(extra))) settings_note(g, lib_host(L), extra, note, sizeof(note));
        U.dlg_color = note[0] ? C_WARN : C_ACCENT;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "将 %s 移动到 %s 吗？", g->name, lib_host(L)->name);
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%s存档会一并搬过去。%s 会重新以自身身份运行。请先关闭这两个游戏。", note, other->name);
        return;
    }
    if (why) { message(C_WARN, "暂无法切换", "%s", why); return; }
    int a = lib_active(L);
    const char *from = a >= 0 ? L->games[a].name : "当前游戏";
    char warn[820] = "", extra[120];
    if (!strcmp(g->status, "crashes") || !strcmp(g->status, "broken") || !strcmp(g->status, "partial")) {
        size_t nl = strlen(g->notes);
        bool dot = nl && (g->notes[nl - 1] == '.' || g->notes[nl - 1] == '!');
        snprintf(warn, sizeof(warn), "%s（%s）。%s%s\\n\\n", g->name,
                 g->status[0] == 'p' ? "only partly works" : "doesn't work", g->notes, nl && !dot ? "." : "");
    }
    if (lib_host_adds_settings(g, lib_host(L), extra, sizeof(extra)))
        settings_note(g, lib_host(L), extra, warn + strlen(warn), sizeof(warn) - strlen(warn));
    U.dlg = DLG_CONFIRM;
    U.act = ACT_SWITCH;
    U.act_arg = i;
    U.dlg_color = warn[0] ? C_WARN : C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "切换到 %s 吗？", g->name);
    if ((g->builtin || lib_self_hosted(L, g)) && (a < 0 || L->games[a].builtin || lib_self_hosted(L, &L->games[a])))
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%s两者均为 %s，存档保持不变。%s", warn,
                 lib_host(L)->name, when_text_for(!g->builtin));
    else
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%s你在 %s 的存档已保留，%s %s。%s", warn, from, g->name,
                 g->slot ? "从上次进度继续" : "以新存档开始", when_text_for(!g->builtin));
}

static int find_by_title(uint64_t tid) {
    for (int i = 0; i < U.lib.count; i++)
        if (U.lib.games[i].title_id && U.lib.games[i].title_id == tid) return i;
    if ((tid >> 56) == 0x04) {
        uint64_t base = tid & ~0xFFFull;
        for (int i = 0; i < U.lib.count; i++)
            if (U.lib.games[i].title_id && (U.lib.games[i].title_id & ~0xFFFull) == base) return i;
    }
    return -1;
}

static int find_for_dlc(uint64_t dlc_base) {
    int gi = find_by_title(dlc_base);
    if (gi >= 0) return gi;
    for (int i = 0; i < U.lib.count; i++)
        if (U.lib.games[i].title_id && dlc_for_game(dlc_base, U.lib.games[i].title_id)) return i;
    return -1;
}

static const char *dump_kind(const NspInfo *n) {
    return n->with_update ? "本体 + 更新" : nsp_kind_name(n->kind);
}

/* ---------------- U 盘：只读来源，从 U 盘上的包转进库 ---------------- */

static VfsEntry *g_usb;
static int g_usb_n, g_usb_sel;
static bool g_usb_live;
static char g_usb_note[220];
static char g_usb_job[768];
static int g_usb_job_dst;
static bool g_usb_scanning;

static const char *PKG_EXT[] = {".nsp", ".nsz", ".xci", ".xcz", ".nup"};

static bool is_package_name(const char *n) {
    const size_t l = strlen(n);
    for (int i = 0; i < 5; i++) {
        const size_t e = strlen(PKG_EXT[i]);
        if (l <= e) continue;
        const char *s = n + l - e;
        bool same = true;
        for (size_t k = 0; k < e; k++) {
            char a = s[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (a != PKG_EXT[i][k]) { same = false; break; }
        }
        if (same) return true;
    }
    return false;
}

void ui_usb_shutdown(void) { usbmsc_umount(); }

const char *ui_usb_job(void) { return g_usb_job[0] ? g_usb_job : NULL; }
void ui_usb_job_clear(void) { g_usb_job[0] = 0; }
/* 0: the converted copy goes into the card library, 1: straight onto the drive. */
int ui_usb_job_dst(void) { return g_usb_job_dst; }

static void usb_drop(void) {
    free(g_usb);
    g_usb = NULL;
    g_usb_n = 0;
    g_usb_sel = 0;
}

/* Hand the controller back before MTP takes it. */
void ui_usb_detach(void) {
    usbmsc_umount();
    usb_drop();
    g_usb_live = false;
}

/* Mounting costs a few hundred milliseconds and happens on the main thread, so
 * it only runs when the page is entered or Y is pressed - never per frame. */
static void usb_scan(bool fresh) {
    usb_drop();
    g_usb_note[0] = 0;
    g_usb_live = false;
    if (ui_mtp_ready()) {
        snprintf(g_usb_note, sizeof(g_usb_note),
                 "MTP 正在占用 USB。到「MTP」页按 B 断开，再回这里按 Y。");
        return;
    }
    if (fresh) usbmsc_umount();
    /* A stick just plugged in is not on the bus yet; enumeration takes a moment.
     * But when the drive answered nothing at all, another try stalls the page for
     * seconds without ever helping - that case needs the user, so stop right away. */
    bool up = usbmsc_mount();
    for (int i = 0; i < 3 && !up && !usbmsc_last_xfer_failed(); i++) {
        svcSleepThread(300000000ULL);
        usbmsc_umount();
        up = usbmsc_mount();
    }
    if (!up) {
        snprintf(g_usb_note, sizeof(g_usb_note), "%s", usbmsc_error());
        app_log("U盘：没有挂上（%s）", g_usb_note);
        return;
    }
    VfsEntry *all = NULL;
    int n = 0;
    if (usbmsc_list("/", &all, &n) != 0) {
        snprintf(g_usb_note, sizeof(g_usb_note), "%s", usbmsc_error());
        return;
    }
    /* The drive keeps its games in games/<id>. Making that folder here means a
     * brand-new card needs no manual preparation before a game can be sent to
     * it, and the U-side list has somewhere to look. */
    bool is_dir = false;
    if (usbmsc_stat("/games", &is_dir, NULL) != 0 || !is_dir) {
        if (usbmsc_mkdir("/games") != 0)
            app_log("U盘：建不了 games 目录（%s）", usbmsc_error());
    }
    int m = 0;
    for (int i = 0; i < n; i++)
        if (!all[i].is_dir && is_package_name(all[i].name)) all[m++] = all[i];
    g_usb = all;
    g_usb_n = m;
    g_usb_live = true;
    ug_scan();
    app_log("U盘：%d 个可转换的包", m);
}

static void usb_worker(void *arg) {
    bool fresh = arg != NULL;
    usb_scan(fresh);
    mutexLock(&g_usb_mutex);
    g_usb_scanning = false;
    mutexUnlock(&g_usb_mutex);
}

void ui_usb_scan_async(bool fresh) {
    mutexLock(&g_usb_mutex);
    if (g_usb_scanning) { mutexUnlock(&g_usb_mutex); return; }
    g_usb_scanning = true;
    mutexUnlock(&g_usb_mutex);
    if (g_usb_thread) { plat_thread_join(g_usb_thread); g_usb_thread = NULL; }
    g_usb_thread = plat_thread_start(usb_worker, fresh ? (void *)true : NULL);
}

bool ui_usb_busy(void) {
    bool busy;
    mutexLock(&g_usb_mutex);
    busy = g_usb_scanning;
    mutexUnlock(&g_usb_mutex);
    return busy;
}

/* Does the kaiHEN on the card carry the nx2 fork (the one that can read a
 * game's romfs off a USB drive)? Two independent tells are collected, because a
 * wrong answer here decides whether "run it off the drive" may be offered:
 *   - the fork's payload has to name the config file it reads ("nx2.ini"), and
 *     to know the "usb:" path prefix;
 *   - the two files it replaces are the only ones whose timestamp differs from
 *     the rest of the kaiHEN install. */
typedef struct {
    int state;            /* -1 = no hen/main, 0 = stock, 1 = fork */
    int64_t hen_size, ro_size;
    int hen_mark, ro_mark;
} KaihenInfo;

/* Size of one kaiHEN payload and whether it names what only the fork knows.
 * Returns the size, or -1 when the file is not on the card. */
static int64_t probe_file(const char *path, int *mark) {
    *mark = 0;
    bool d = false;
    int64_t size = -1;
    if (vfs_stat(VFS_SD, path, &d, &size) != 0 || d) return -1;
    VfsFile *f = vfs_open(VFS_SD, path, false);
    if (!f) return size;
    static char win[0x40000 + 16];
    static const char *MARK[] = {"nx2.ini", "usb:/"};
    int64_t at = 0;
    while (!*mark) {
        size_t got = 0;
        if (vfs_read(f, at, win, 0x40000, &got) != 0 || !got) break;
        for (size_t i = 0; i + 8 <= got && !*mark; i++)
            for (size_t m = 0; m < sizeof(MARK) / sizeof(*MARK); m++) {
                const size_t len = strlen(MARK[m]);
                if (i + len <= got && !memcmp(win + i, MARK[m], len)) { *mark = 1; break; }
            }
        if (got < 0x40000) break;
        at += (int64_t)got;
    }
    vfs_close(f);
    return size;
}

static void kaihen_probe(KaihenInfo *k) {
    static KaihenInfo cache;
    static bool have;
    if (have) { *k = cache; return; }
    memset(k, 0, sizeof(*k));
    k->hen_size = probe_file("/kaihen/bin/hen/main", &k->hen_mark);
    k->ro_size = probe_file("/kaihen/bin/ro/main", &k->ro_mark);
    if (k->hen_size < 0 && k->ro_size < 0) k->state = -1;
    else if (k->hen_mark || k->ro_mark) k->state = 1;
    else k->state = 0;
    cache = *k;
    have = true;
    seedmtp_note("kaihen: hen %lld B mark=%d, ro %lld B mark=%d -> %s",
                 (long long)k->hen_size, k->hen_mark, (long long)k->ro_size, k->ro_mark,
                 k->state == 1 ? "nx2 fork" : k->state == 0 ? "原版" : "缺文件");
}

static int kaihen_fork(void) {
    static int cache = -2;
    if (cache == -2) {
        KaihenInfo k;
        kaihen_probe(&k);
        cache = k.state;
    }
    return cache;
}


static void draw_usb(void) {
    const int rowh = 76, per = LIST_H / rowh;
    bool scanning = ui_usb_busy();
    if (U.sel[TAB_USB] >= g_usb_n) U.sel[TAB_USB] = g_usb_n ? g_usb_n - 1 : 0;
    g_usb_sel = U.sel[TAB_USB];
    ensure_visible(TAB_USB, g_usb_n, per);
    Rect area = {LEFT_X, LIST_Y, LEFT_W, per * rowh};
    if (!g_usb_live || !g_usb_n) {
        panel((Rect){area.x, area.y, area.w, LIST_H - 8});
        gfx_text(FONT_BODY_BOLD, area.x + 28, area.y + 28, C_TEXT,
                 scanning ? "正在后台扫描 U 盘…" : g_usb_live ? "U 盘上没有可转换的包" : "没有读到 U 盘");
        char b[400];
        if (scanning)
            snprintf(b, sizeof(b), "扫描在后台进行，列表出现后会自动刷新，不用反复按 Y。");
        else if (!g_usb_live)
            snprintf(b, sizeof(b), "%s\n\n把 U 盘插进底座或主机上的 USB 口，按 Y 重新扫描。",
                     g_usb_note[0] ? g_usb_note : "");
        else
            snprintf(b, sizeof(b), "把 .nsp/.nsz/.xci/.xcz/.nup 放到 U 盘根目录，再按 Y 重新扫描。");
        gfx_text_wrap(FONT_SMALL, area.x + 28, area.y + 70, area.w - 56, 8, C_DIM, b);
    } else {
        list_rows(area, rowh, U.scroll[TAB_USB], g_usb_n, per, g_usb_sel, 0);
        for (int k = 0; k < per && U.scroll[TAB_USB] + k < g_usb_n; k++) {
            const VfsEntry *e = &g_usb[U.scroll[TAB_USB] + k];
            Rect r = {area.x, area.y + k * rowh, area.w, rowh};
            Rect badge = {r.x + 14, r.y + 12, 52, 52};
            gfx_round(badge, 12, tint(C_INFO, 45));
            text_center(FONT_TITLE, badge, C_INFO, "U");
            gfx_text_ellipsis(FONT_BODY, r.x + 80, r.y + 10, r.w - 96, C_TEXT, e->name);
            char sz[32];
            fmt_bytes(e->size, sz, sizeof(sz));
            gfx_text_ellipsis(FONT_SMALL, r.x + 80, r.y + 42, r.w - 96, C_DIM, sz);
        }
        scrollbar(area, U.scroll[TAB_USB], g_usb_n, per);
    }

    Rect d = {RIGHT_X, LIST_Y, RIGHT_W, LIST_H - 8};
    panel(d);
    int x = d.x + 20, w = d.w - 40, y = d.y + 20;
    char v[220], sz[32];
    y += gfx_text_wrap(FONT_TITLE, x, y, w, 2, C_TEXT, "U 盘") + 6;
    const int64_t total = usbmsc_total();
    if (g_usb_live && total > 0) {
        fmt_bytes(total, sz, sizeof(sz));
        snprintf(v, sizeof(v), "已挂载，%s", sz);
    } else {
        snprintf(v, sizeof(v), "未挂载");
    }
    info_row(x, y, w, "状态", v, g_usb_live ? C_GOOD : C_BAD);
    y += INFO_H;
    snprintf(v, sizeof(v), "%s", g_usb_live ? "exFAT / FAT，可读写" : "—");
    info_row(x, y, w, "分区", v, C_TEXT);
    y += INFO_H;
    {
        KaihenInfo k;
        kaihen_probe(&k);
        char kb[24] = "", kr[24] = "";
        if (k.hen_size >= 0) fmt_bytes((unsigned long long)k.hen_size, kb, sizeof(kb));
        if (k.ro_size >= 0) fmt_bytes((unsigned long long)k.ro_size, kr, sizeof(kr));
        if (k.state == 1)
            snprintf(v, sizeof(v), "nx2 fork（能从 U 盘跑）");
        else if (k.state < 0)
            snprintf(v, sizeof(v), "没找到 hen/main");
        else if (kb[0])
            snprintf(v, sizeof(v), "原版 %s / %s", kb, kr[0] ? kr : "—");
        else
            snprintf(v, sizeof(v), "原版");
        info_row(x, y, w, "kaiHEN", v, k.state == 1 ? C_GOOD : C_DIM);
        y += INFO_H;
    }
    {
        const Host *H = lib_host(&U.lib);
        if (H && lib_usb_playing(H->dir)) {
            info_row(x, y, w, "从盘跑", "已备好，去主页启动该宿主", C_WARN);
            y += INFO_H;
        }
    }
    if (g_usb_n) {
        const VfsEntry *e = &g_usb[g_usb_sel];
        gfx_text(FONT_SMALL, x, y + 4, C_FAINT, "选中");
        gfx_text_ellipsis(FONT_BODY, x, y + 26, w, C_TEXT, e->name);
        y += 70;
        fmt_bytes(e->size, sz, sizeof(sz));
        info_row(x, y, w, "大小", sz, C_TEXT);
        y += INFO_H;
    }
    gfx_text_wrap(FONT_SMALL, x, y + 14, w, 6, C_DIM,
                  "按 A 选转换到哪：写进 SD 卡的库，或直接写回这块 U 盘（不占卡的空间，大包也能转）。转完自动刷新列表。"
                  "R3 打开文件管理器，可浏览/复制/删除盘内文件；Y 重新扫描，X 安全卸载，- 诊断（读不出来时用）。");
}

/* Flush, close the volume and give the controller back: after this the stick can
 * be pulled without leaving a half-written cluster behind. */
static void usb_eject(void) {
    if (!usbmsc_ready()) {
        message(C_INFO, "U 盘没有挂载", "现在没有挂上的盘，直接拔不会丢东西。插好到这一页按 Y 重新扫描。");
        return;
    }
    usbmsc_flush();
    usbmsc_umount();
    usb_drop();
    g_usb_live = false;
    ug_scan();
    seedmtp_note("U盘：已安全卸载");
    message(C_ACCENT, "已安全卸载", "写入都刷出去了，现在可以拔 U 盘。\n\n库页里 U 盘上那几项会暂时不显示——"
                                   "它们还在盘上，插回来在这一页按 Y 就都回来了。");
}

static void usb_start(const VfsEntry *e, int dst) {
    snprintf(g_usb_job, sizeof(g_usb_job), "usb:/%s", e->name);
    g_usb_job_dst = dst;
}

/* A package picked on the drive can be converted into the card library or written
 * straight back onto the drive; the second is the only way a game larger than the
 * card has room for gets converted at all. */
static void usb_activate(void) {
    if (!g_usb_n) return;
    const VfsEntry *e = &g_usb[g_usb_sel];
    if (!is_package_name(e->name)) return;
    U.home_where_ok[HOME_NAND] = home_where_ready(HOME_NAND, &U.home_where_free[HOME_NAND],
                                                  U.home_where_why[HOME_NAND], sizeof(U.home_where_why[HOME_NAND]));
    U.dlg = DLG_USB_TARGET;
    U.dlg_color = C_ACCENT;
    U.usb_tgt_sel = 0;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "把 %s 转换/安装到哪里？", e->name);
    char free_s[32];
    int64_t free_now = usbmsc_free();
    if (free_now > 0) fmt_bytes((uint64_t)free_now, free_s, sizeof(free_s));
    else snprintf(free_s, sizeof(free_s), "读不到");
    snprintf(U.dlg_body, sizeof(U.dlg_body), "盘上还剩 %s。", free_s);
}

static void draw_convert(void) {
    const int rowh = 88, per = LIST_H / rowh;
    ensure_visible(TAB_CONVERT, U.nsp_count, per);
    Rect area = {LEFT_X, LIST_Y, LEFT_W, per * rowh};
    if (!U.nsp_count) {
        panel((Rect){area.x, area.y, area.w, LIST_H - 8});
        gfx_text(FONT_BODY_BOLD, area.x + 28, area.y + 28, C_TEXT, "未找到游戏文件");
        char hint[220];
        snprintf(hint, sizeof(hint), "将游戏文件（.nsp/.nsz/.xci/.xcz/.nup）放到 SD:%s 或 SD 卡根目录，然后按 Y。", NSP_DIR);
        gfx_text_wrap(FONT_SMALL, area.x + 28, area.y + 64, area.w - 56, 6, C_DIM, hint);
    }
    list_rows(area, rowh, U.scroll[TAB_CONVERT], U.nsp_count, per, U.sel[TAB_CONVERT], 0);
    for (int k = 0; k < per && U.scroll[TAB_CONVERT] + k < U.nsp_count; k++) {
        int i = U.scroll[TAB_CONVERT] + k;
        NspInfo *n = &U.nsps[i];
        Rect r = {area.x, area.y + k * rowh, area.w, rowh};
        Color kc = n->kind == NSP_BASE ? C_GOOD : n->kind == NSP_UPDATE ? C_INFO : n->kind == NSP_DLC ? C_WARN : C_FAINT;
        Rect badge = {r.x + 14, r.y + 14, 60, 60};
        gfx_round(badge, 12, tint(kc, 45));
        text_center(FONT_TITLE, badge, kc, n->kind == NSP_BASE ? "G" : n->kind == NSP_UPDATE ? "U" : n->kind == NSP_DLC ? "D" : "?");
        gfx_text_ellipsis(FONT_BODY, r.x + 92, r.y + 14, r.w - 108, C_TEXT, n->name[0] ? n->name : n->file);
        char sub[96], sz[32];
        fmt_bytes(n->size, sz, sizeof(sz));
        snprintf(sub, sizeof(sub), "%s%s%s  \xe2\x80\xa2  %s", dump_kind(n), n->version[0] ? "  \xe2\x80\xa2  " : "",
                 n->version, sz);
        gfx_text_ellipsis(FONT_SMALL, r.x + 92, r.y + 48, r.w - 108, C_DIM, sub);
    }
    scrollbar(area, U.scroll[TAB_CONVERT], U.nsp_count, per);

    Rect d = {RIGHT_X, LIST_Y, RIGHT_W, LIST_H - 8};
    panel(d);
    int x = d.x + 20, w = d.w - 40, y = d.y + 20;
    char v[200], sz[32];
    if (U.nsp_count) {
        NspInfo *n = &U.nsps[U.sel[TAB_CONVERT]];
        if (!n->inspected) nsp_inspect(n);
        y += gfx_text_wrap(FONT_TITLE, x, y, w, 2, C_TEXT, n->name[0] ? n->name : n->file) + 6;
        gfx_text_ellipsis(FONT_SMALL, x, y, w, C_FAINT, n->path);
        y += 36;
        snprintf(v, sizeof(v), "%s (%s)", dump_kind(n), n->container);
        info_row(x, y, w, "内容", v, C_TEXT);
        y += INFO_H;
        if (n->title_id) snprintf(v, sizeof(v), "%016llX", (unsigned long long)n->title_id);
        else snprintf(v, sizeof(v), "未知");
        info_row(x, y, w, "标题 ID", v, C_TEXT);
        y += INFO_H;
        fmt_bytes(n->size, sz, sizeof(sz));
        if (n->ok && nup_is_name(n->path)) snprintf(v, sizeof(v), "%s，游戏文件", sz);
        else if (n->ok && !n->files) snprintf(v, sizeof(v), "%s，卡带镜像", sz);
        else if (n->ok) snprintf(v, sizeof(v), "%s，%d 个 NCA%s%s%s", sz, n->ncas, n->ncas == 1 ? "" : "s", n->ticket ? "，含票据" : "，无票据",
                            n->cnmt ? "" : "，无 CNMT");
        else snprintf(v, sizeof(v), "%s: %s", sz, n->err[0] ? n->err : "未读取");
        info_row(x, y, w, "包体", v, n->ok ? C_TEXT : C_BAD);
        y += INFO_H;
        int gi = n->title_id ? (n->kind == NSP_DLC ? find_for_dlc(nsp_base_id(n->title_id))
                                                   : find_by_title(nsp_base_id(n->title_id)))
                             : -1;
        Color lc = gi >= 0 ? C_GOOD : C_DIM;
        if (gi >= 0 && n->kind != NSP_DLC) {
            const Game *lg = &U.lib.games[gi];
            const char *have = lg->version[0] ? lg->version : "版本未知";
            switch (lib_version_relation(lg, version_code_from_text(n->version))) {
            case VER_NEWER: snprintf(v, sizeof(v), "比你的 %s 更新", have); break;
            case VER_SAME: snprintf(v, sizeof(v), "与你的 %s 相同", have); break;
            case VER_OLDER:
                snprintf(v, sizeof(v), "比你的 %s 更旧", have);
                lc = C_WARN;
                break;
            default: snprintf(v, sizeof(v), "已在库中（%s）", have); break;
            }
        } else if (gi >= 0) {
            const Game *lg = &U.lib.games[gi];
            bool in = lib_dlc_built_in(lg, n->title_id);
            snprintf(v, sizeof(v), "%s: %s", lg->name, in ? "added" : "尚未添加");
        } else if (n->kind == NSP_BASE) snprintf(v, sizeof(v), "尚未在库中");
        else if (n->kind == NSP_DLC && home_whole(nsp_base_id(n->title_id)) >= 0) snprintf(v, sizeof(v), "其游戏已在主页");
        else snprintf(v, sizeof(v), "其游戏不在库中");
        info_row(x, y, w, "库内状态", v, lc);
        y += INFO_H;
    } else {
        gfx_text(FONT_TITLE, x, y, C_TEXT, "添加游戏");
        y += 60;
    }
    snprintf(v, sizeof(v), "%s", U.keys_path[0] ? U.keys_path : "未找到（SD:/switch/prod.keys）");
    info_row(x, y, w, "prod.keys", v, U.keys_path[0] ? C_GOOD : C_WARN);
    y += INFO_H;
    info_row(x, y, w, "title.keys", U.title_keys ? U.title_keys : "未找到（SD:/switch/title.keys）",
             U.title_keys ? C_GOOD : C_DIM);
    const NspInfo *sel = U.nsp_count ? &U.nsps[U.sel[TAB_CONVERT]] : NULL;
    if (sel && sel->kind == NSP_DLC)
        notice_bottom(d.x + 20, d.y + d.h - 20, d.w - 40, C_WARN, "DLC",
               "按 A 将此 DLC 添加到对应游戏；再按 A 移除。");
    else if (sel && sel->kind == NSP_UPDATE)
        notice_bottom(d.x + 20, d.y + d.h - 20, d.w - 40, C_INFO, "更新",
               "按 A 更新游戏。本体文件也需在 SD 卡上，存档会保留。");
    else if (sel && nup_is_name(sel->path))
        notice_bottom(d.x + 20, d.y + d.h - 20, d.w - 40, C_GOOD, "游戏",
               sel->with_update ? "按 A 将此游戏加入库中，文件内含更新。"
                                : "按 A 将此游戏加入库中。");
    else
        notice_bottom(d.x + 20, d.y + d.h - 20, d.w - 40, C_GOOD, "游戏",
               "按 A 将此游戏加入库中，已包含 SD 卡上的更新。");
}

static void convert_confirm(int k);

static bool pick_dumps(const NspInfo *n, const NspInfo **base, const NspInfo **update) {
    *base = *update = NULL;
    uint64_t game = n->title_id ? nsp_base_id(n->title_id) : 0;
    if (n->kind == NSP_UPDATE) *update = n;
    else *base = n;
    int64_t best = n->with_update ? version_code_from_text(n->version) : -1;
    for (int i = 0; game && i < U.nsp_count; i++) {
        const NspInfo *o = &U.nsps[i];
        if (!o->title_id || nsp_base_id(o->title_id) != game) continue;
        if (o->kind == NSP_BASE && !*base) *base = o;
        if (o->kind == NSP_UPDATE && n->kind != NSP_UPDATE && version_code_from_text(o->version) > best) {
            best = version_code_from_text(o->version);
            *update = o;
        }
        if (o->kind == NSP_UPDATE && n->kind != NSP_UPDATE && !*update && !n->with_update) *update = o;
    }
    return *base != NULL;
}

static bool title_unknown(const NspInfo *o) { return o->ok && !o->title_id && o->kind != NSP_UPDATE && o->kind != NSP_DLC; }

static void plan_newer_update(const NspInfo *base) {
    static ConvertPlan alt;
    for (int i = 0; i < U.nsp_count; i++) {
        NspInfo *o = &U.nsps[i];
        if (o != base && !o->inspected) nsp_inspect(o);
        if (o == base || !o->ok || o->kind != NSP_UPDATE || !o->title_id || nsp_base_id(o->title_id) != U.plan.app_id)
            continue;
        int64_t v = version_code_from_text(o->version);
        if (U.plan.has_update && v >= 0 && v <= (int64_t)U.plan.update_version) continue;
        char e[400];
        progress_cb(-1, "正在查看卡上的其他更新");
        if (convert_plan(&U.lib, base->path, o->path, U.keys_path, &alt, e, sizeof(e)) && alt.has_update &&
            (!U.plan.has_update || alt.update_version > U.plan.update_version))
            U.plan = alt;
    }
}

static void convert_dumps(const NspInfo *n) {
    if (nup_is_name(n->path)) {
        char err[400];
        begin_progress("正在读取文件");
        progress_cb(-1, n->name[0] ? n->name : n->file);
        bool ok = convert_plan(&U.lib, n->path, NULL, U.keys_path, &U.plan, err, sizeof(err));
        U.dlg = DLG_NONE;
        if (!ok) {
            message(C_BAD, "无法使用此文件", "%s", err);
            return;
        }
        U.allow_older = false;
        convert_confirm(0);
        return;
    }
    if (!U.keys_path[0]) {
        message(C_WARN, "缺少 prod.keys", "请把本机 prod.keys 放到 SD:/switch/prod.keys。");
        return;
    }
    const NspInfo *base, *update;
    bool found_base = false;
    char err[400];
    if (!pick_dumps(n, &base, &update) && n->cnmts >= 2) {
        base = n;
        update = NULL;
    } else if (!base) {
        begin_progress("正在查找本体游戏");
        for (int i = 0; i < U.nsp_count && !found_base; i++) {
            NspInfo *o = &U.nsps[i];
            if (o != n && !o->inspected) nsp_inspect(o);
            if (!title_unknown(o)) continue;
            progress_cb(-1, o->name[0] ? o->name : o->file);
            if (convert_plan(&U.lib, o->path, NULL, U.keys_path, &U.plan, err, sizeof(err)) &&
                U.plan.app_id == nsp_base_id(n->title_id)) {
                base = o;
                found_base = true;
            }
        }
        U.dlg = DLG_NONE;
        if (!found_base) {
            message(C_WARN, "需要本体游戏", "%s 是一个更新。请把本体游戏的包（%016llX）也放到 SD 卡上。", n->name, (unsigned long long)nsp_base_id(n->title_id));
            return;
        }
        update = n;
    }
    begin_progress("Reading the dumps");
    progress_cb(-1, update ? "本体游戏及其更新" : "The base game");
    bool ok = convert_plan(&U.lib, base->path, update ? update->path : NULL, U.keys_path, &U.plan, err, sizeof(err));
    if (ok && (!base->title_id || !strcmp(U.plan.update_path, U.plan.base_path))) plan_newer_update(base);
    U.dlg = DLG_NONE;
    if (!ok) {
        message(C_BAD, "无法使用此文件", "%s", err);
        return;
    }
    U.allow_older = false;
    if (U.plan.count > 1) {
        U.dlg = DLG_CHOOSE;
        U.dlg_color = C_ACCENT;
        U.choose_sel = 0;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "是哪个游戏？");
        return;
    }
    convert_confirm(0);
}

static void convert_confirm(int k) {
    const ConvertProgram *p = &U.plan.programs[k];
    U.plan_prog = k;
    const char *why = convert_blocker(&U.lib, &U.plan, k, true);
    if (why) {
        message(C_WARN, "暂不可用", "%s", why);
        return;
    }
    char size[32], ver[96], lib[560] = "";
    fmt_bytes((int64_t)p->romfs_size, size, sizeof(size));
    bool upd = U.plan.has_update && p->with_update;
    unsigned code = upd ? U.plan.update_version : U.plan.base_version;
    if (U.plan.display_version[0])
        snprintf(ver, sizeof(ver), "v%s (%s v%u)", U.plan.display_version, upd ? "update" : "本体", code);
    else snprintf(ver, sizeof(ver), "%s v%u", upd ? "更新" : "本体游戏", code);
    bool older = false;
    if (p->library >= 0) {
        const Game *g = &U.lib.games[p->library];
        older = p->relation == VER_OLDER;
        const char *have = g->version[0] ? g->version : "（版本未知）";
        if (older)
            snprintf(lib, sizeof(lib), "\\n\\n这比你的 %s 版本旧，存档可能不兼容。", have);
        else if (p->relation == VER_SAME)
            snprintf(lib, sizeof(lib), "\\n\\n你已有 %s，将重新构建。", have);
        else snprintf(lib, sizeof(lib), "\\n\\n这将替换你的 %s，存档会保留。", have);
        if (g->active) snprintf(lib + strlen(lib), sizeof(lib) - strlen(lib), " 已先备份。");
        if (g->dlc && g->dlc[0]) snprintf(lib + strlen(lib), sizeof(lib) - strlen(lib), " 其 DLC 会重新添加。");
    }
    U.allow_older = older;
    U.act = ACT_CONVERT;
    U.dlg = DLG_CONFIRM;
    U.dlg_color = older ? C_WARN : C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "%s %s？", p->library >= 0 ? "更新" : "转换", p->name);
    snprintf(U.dlg_body, sizeof(U.dlg_body), "%s，来自 %s%s（%s）。大型游戏需要几分钟。%s%s%s", ver,
             U.plan.base_file, U.plan.has_update && strcmp(U.plan.update_path, U.plan.base_path) ? " 及其更新" : "",
             size, p->note[0] ? "\\n\\n注意：" : "", p->note, lib);
}

static void hs_icon_clear(void) {
    free(U.hs_icon);
    U.hs_icon = NULL;
    U.hs_icon_n = 0;
    U.hs_icon_from[0] = 0;
    img_free(&U.hs_preview);
}

static void hs_icon_set(uint8_t *jpeg, size_t n, const char *from) {
    hs_icon_clear();
    U.hs_icon = jpeg;
    U.hs_icon_n = n;
    snprintf(U.hs_icon_from, sizeof(U.hs_icon_from), "%s", from);
    if (!img_decode_jpeg(jpeg, (int)n, &U.hs_preview)) memset(&U.hs_preview, 0, sizeof(U.hs_preview));
}

static void home_style_show(void) {
    U.dlg = DLG_HOMESTYLE;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "%s 已在主页", U.hs_dump_name);
}

static void home_style_open(int nsp) {
    const NspInfo *n = &U.nsps[nsp];
    hs_icon_clear();
    img_free(&U.hs_dump_preview);
    U.hs_has_dump_icon = false;
    U.hs_nsp = nsp;
    U.hs_app = 0;
    U.hs_sel = 0;
    U.hs_icon_only = !nup_is_name(n->path);
    U.hs_id = n->title_id & ~0xfffull;
    U.hs_name[0] = U.hs_publisher[0] = U.hs_status[0] = 0;
    U.hs_name_typed = false;
    U.hs_store_languages = 0;
    snprintf(U.hs_dump_name, sizeof(U.hs_dump_name), "%s", n->name[0] ? n->name : n->file);
    if (!U.hs_icon_only && nup_is_name(n->path)) {
        VfsFile *f = vfs_open(VFS_SD, n->path, false);
        if (f) {
            char e2[128];
            Nup *nup = nup_open(ui_nup_read, f, (uint64_t)vfs_size(f), e2, sizeof(e2));
            if (nup) {
                uint8_t *jpg = NULL;
                size_t jn = 0;
                if (nup_icon(nup, &jpg, &jn)) {
                    U.hs_has_dump_icon = true;
                    if (!img_decode_jpeg(jpg, (int)jn, &U.hs_dump_preview))
                        memset(&U.hs_dump_preview, 0, sizeof(U.hs_dump_preview));
                    free(jpg);
                }
                nup_close(nup);
            }
            vfs_close(f);
        }
    }
    home_style_show();
}

static bool https_progress(size_t bytes, size_t total, void *user) {
    const char *what = user ? (const char *)user : "正在下载";
    char text[128];
    if (total) snprintf(text, sizeof(text), "%s：%zu%%", what, bytes * 100 / total);
    else snprintf(text, sizeof(text), "%s：%zu KB", what, bytes / 1024);
    return home_progress(total ? (float)bytes / (float)total : -1.0f, text);
}

static void home_style_download(void) {
    char name[128] = "", store_name[128] = "", publisher[96] = "", nerr[200] = "", ierr[200] = "";
    bool only = U.hs_icon_only, get_name = !only && !U.hs_name_typed, got_name = false;
    uint64_t s1 = (U.hs_id >> 56) == 0x04 ? (U.hs_id & 0x00fffffffffff000ull) | 0x0100000000000000ull : 0;
    begin_progress(get_name ? "正在下载名称与图标" : "正在下载图标");
    if (get_name) {
        progress_cb(0.0f, "名称，来自 switchbrew.org");
        got_name = titleinfo_fetch_name(U.hs_id, name, sizeof(name), https_progress, "名称", nerr, sizeof(nerr));
    }
    progress_cb(get_name ? 0.5f : 0.0f, only ? "图标，来自任天堂美区商店页面"
                                         : "The icon and languages, from Nintendo's US store page");
    uint8_t *jpeg = NULL;
    size_t jn = 0;
    uint32_t languages = 0;
    bool got_icon = titleinfo_fetch_icon(U.hs_id, &jpeg, &jn, store_name, sizeof(store_name), publisher,
                                         sizeof(publisher), &languages, https_progress, "图标", ierr, sizeof(ierr));
    if (get_name && !got_name) {
        if (store_name[0]) {
            snprintf(name, sizeof(name), "%s", store_name);
            got_name = true;
        } else if (s1 && strcmp(nerr, "已停止。") != 0 && strcmp(ierr, "已停止。") != 0) {
            progress_cb(0.9f, "名称，来自 switchbrew.org");
            got_name = titleinfo_fetch_name(s1, name, sizeof(name), https_progress, "名称", nerr, sizeof(nerr));
        }
    }
    if (languages) U.hs_store_languages = languages;
    if (got_name) snprintf(U.hs_name, sizeof(U.hs_name), "%s", name);
    if (publisher[0]) snprintf(U.hs_publisher, sizeof(U.hs_publisher), "%s", publisher);
    if (got_icon) hs_icon_set(jpeg, jn, "来自任天堂商店");
    if (only) {
        if (got_icon) U.hs_status[0] = 0;
        else snprintf(U.hs_status, sizeof(U.hs_status), "无图标：%s", ierr);
        app_log("HOME icon for %016llx: %s", (unsigned long long)U.hs_id, got_icon ? "downloaded" : ierr);
        home_style_show();
        return;
    }
    if ((got_name || !get_name) && got_icon) U.hs_status[0] = 0;
    else if (got_name || !get_name) snprintf(U.hs_status, sizeof(U.hs_status), "无图标：%s", ierr);
    else if (got_icon) snprintf(U.hs_status, sizeof(U.hs_status), "无名称：%s", nerr);
    else if (languages) snprintf(U.hs_status, sizeof(U.hs_status), "仅语言：%s", nerr);
    else snprintf(U.hs_status, sizeof(U.hs_status), "未下载任何内容：%s", nerr);
    app_log("HOME name and icon for %016llx: name %s, icon %s", (unsigned long long)U.hs_id,
            get_name && !got_name ? nerr : U.hs_name, got_icon ? "downloaded" : ierr);
    home_style_show();
}

static void home_style_type_name(void) {
    char out[128] = "";
    if (plat_keyboard("主页上的游戏名称", U.hs_name[0] ? U.hs_name : U.hs_dump_name, out, sizeof(out))) {
        snprintf(U.hs_name, sizeof(U.hs_name), "%s", out);
        U.hs_name_typed = U.hs_name[0] != 0;
        U.hs_status[0] = 0;
    }
}

static bool picture_name(const char *s) {
    const char *dot = strrchr(s, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".png"));
}

static int cmp_entry_name(const void *a, const void *b) {
    return strcasecmp(((const VfsEntry *)a)->name, ((const VfsEntry *)b)->name);
}

static void home_style_icons_open(void) {
    char dir[160];
    snprintf(dir, sizeof(dir), "%s/" TITLEINFO_ICON_DIR_NAME, SS_ROOT);
    vfs_mkdir(VFS_SD, dir);
    free(U.icons);
    U.icons = NULL;
    U.icon_count = 0;
    VfsEntry *e = NULL;
    int c = 0;
    if (vfs_list(VFS_SD, dir, &e, &c) != 0) c = 0;
    for (int i = 0; i < c; i++)
        if (!e[i].is_dir && picture_name(e[i].name)) e[U.icon_count++] = e[i];
    if (!U.icon_count) {
        free(e);
        snprintf(U.hs_status, sizeof(U.hs_status), "SD:%s 中暂无图片，请放入 .jpg 或 .png 文件。", dir);
        return;
    }
    U.icons = e;
    qsort(U.icons, (size_t)U.icon_count, sizeof(VfsEntry), cmp_entry_name);
    U.icon_sel = U.icon_top = 0;
    U.dlg = DLG_ICONS;
}

static void home_style_icon_pick(void) {
    char path[512];
    snprintf(path, sizeof(path), "%s/" TITLEINFO_ICON_DIR_NAME "/%s", SS_ROOT, U.icons[U.icon_sel].name);
    void *data = NULL;
    size_t len = 0;
    uint8_t *jpeg = NULL;
    size_t jn = 0;
    if (read_blob(VFS_SD, path, 32u * 1024 * 1024, &data, &len) && titleinfo_icon_from_image(data, len, &jpeg, &jn)) {
        hs_icon_set(jpeg, jn, U.icons[U.icon_sel].name);
        U.hs_status[0] = 0;
    } else {
        snprintf(U.hs_status, sizeof(U.hs_status), "%s 无法作为 JPEG 或 PNG 图片读取。",
                 U.icons[U.icon_sel].name);
    }
    free(data);
    home_style_show();
}

static void home_offer_go(void);

static int64_t home_where_reused(uint64_t app, HomeWhere w) {
    for (int i = 0; i < U.home_count; i++)
        if (U.home_installs[i].app_id == app && U.home_installs[i].where == w) return U.home_installs[i].bytes;
    return 0;
}

static void home_where_line(HomeWhere w, bool convert, char *out, size_t n) {
    HomeTarget t;
    bool own = home_plan(w, &t);
    const char *name = w == HOME_NAND ? "机身内存（A）" : "SD 卡（X）";
    char size[32], fr[48] = "";
    if (!U.home_ok[w]) {
        snprintf(out, n, "%s: %s", name, U.home_why[w]);
        return;
    }
    fmt_bytes(U.home_info[w].bytes, size, sizeof(size));
    if (t.where == w && U.home_where_free[w] >= 0) {
        char f[32];
        fmt_bytes(U.home_where_free[w], f, sizeof(f));
        snprintf(fr, sizeof(fr), " 剩余 %s。", f);
    }
    if (own)
        snprintf(out, n, "%s: %s%s.%s", name, convert ? "先加入库中并从库中运行" : "从库中运行",
                 t.where == HOME_NAND ? ", with a small part in system memory" : "", fr);
    else if (w == HOME_NAND && U.home_nup[0] != 0 && convert)
        snprintf(out, n, "%s：整个游戏，%s，直装机身（不占额外 SD 空间）。%s", name, size, fr);
    else
        snprintf(out, n, "%s：整个游戏，%s%s。%s", name, size,
                 t.files == HOME_FILES_LIBRARY && convert ? "，先加入库中" : "", fr);
}

static void home_add_text(void) {
    const HomeInstall *in = &U.home;
    int gi = game_by_title(in->app_id);
    bool convert = gi < 0 || !game_has_files(&U.lib.games[gi]);
    char ver[48], signer[96] = "", sd[600], nand[600];
    if (in->display_version[0]) snprintf(ver, sizeof(ver), "v%s", in->display_version);
    else snprintf(ver, sizeof(ver), "版本 %u", in->version);
    if (in->signer[0]) snprintf(signer, sizeof(signer), " 它以宿主 %s 的签名启动。", in->signer);
    home_where_line(HOME_SD, convert, sd, sizeof(sd));
    home_where_line(HOME_NAND, convert, nand, sizeof(nand));
    snprintf(U.dlg_body, sizeof(U.dlg_body), "将以自带图标放到主页（%s）。仅在 kaiHEN 运行期间启动，并拥有独立存档。%s%s%s\\n\\n%s\\n%s\\n隐藏更新提示（Y）：%s。若非最新更新，可将其开启。", ver, signer, convert ? " 大型游戏加入库中需要一段时间。" : "",
             U.home_ours ? "\\n\\nSeedSwap 此前已添加过，再次添加将覆盖原有内容。" : "", sd, nand,
             U.home_remove_prompt ? "on" : "off");
}

static void home_where_probe(void) {
    for (int w = HOME_SD; w <= HOME_NAND; w++)
        U.home_where_ok[w] = home_where_ready((HomeWhere)w, &U.home_where_free[w], U.home_where_why[w],
                                              sizeof(U.home_where_why[w]));
}

static void home_choice_check(HomeWhere w, const NspInfo *dump) {
    HomeTarget t, c;
    bool own = home_plan(w, &t);
    char *why = U.home_why[w];
    size_t wn = sizeof(U.home_why[w]);
    HomeInstall *in = &U.home_info[w];
    c = t;
    if (c.files == HOME_FILES_LIBRARY) {
        c.files = HOME_FILES_DUMP;
        c.stub_package = true;
    }
    bool ok = home_check(U.home_base, home_update_path(), U.keys_path, &c, in, why, wn);
    int gi_check = game_by_title(in->app_id);
    bool direct_nand = w == HOME_NAND && U.home_nup[0] != 0 && (gi_check < 0 || !game_has_files(&U.lib.games[gi_check]));
    bool direct_planned = false;
    char direct_plan_err[400] = "";
    if (ok && t.files == HOME_FILES_LIBRARY) {
        char exefs[SS_PATH_MAX + 80], romfs[SS_PATH_MAX + 80];
        int64_t files = dump->size;
        if (direct_nand) {
            direct_planned = convert_plan(&U.lib, U.home_nup, NULL, U.keys_path, &U.plan, direct_plan_err,
                                          sizeof(direct_plan_err));
            if (direct_planned) {
                int pi = plan_preferred_program(&U.plan, in->app_id);
                uint64_t uncomp = 0;
                if (ui_nup_uncompressed_romfs(U.home_nup, U.plan.programs[pi].program_id, U.plan.programs[pi].romfs_size,
                                              &uncomp)) {
                    files = (int64_t)uncomp;
                } else {
                    files = (int64_t)U.plan.programs[pi].romfs_size;
                }
            }
        } else if (gi_check >= 0 && lib_game_files(&U.lib, gi_check, exefs, sizeof(exefs), romfs, sizeof(romfs))) {
            vfs_stat(VFS_SD, romfs, NULL, &files);
        }
        in->bytes += files;
        in->files_sd = false;
        int64_t room = U.home_where_free[HOME_NAND] + home_where_reused(in->app_id, HOME_NAND);
        if (U.home_where_free[HOME_NAND] >= 0 && room < in->bytes + HOME_SPARE) {
            char a[32], b[32];
            fmt_bytes(in->bytes, a, sizeof(a));
            fmt_bytes(U.home_where_free[HOME_NAND], b, sizeof(b));
            snprintf(why, wn, "机身内存需要 %s，剩余 %s。", a, b);
            ok = false;
        }
    }
    if (ok && direct_nand) {
        const char *b = U.lib.journal_pending ? "上次切换未完成，请先查看 runlog。" : NULL;
        if (!b && !direct_planned) b = direct_plan_err[0] ? direct_plan_err : "Could not plan .nup conversion.";
        if (!b) {
            int64_t sd_free = vfs_free_space(VFS_SD);
            uint64_t sd_need = STAGE_EXEFS_PAD + (64ull << 20);
            if (sd_free >= 0 && (uint64_t)sd_free < sd_need) {
                snprintf(why, wn, "SD 卡需要约 %.0f MB 临时空间，当前仅剩 %.0f MB。",
                         (double)sd_need / 1e6, (double)sd_free / 1e6);
                ok = false;
            }
        } else {
            snprintf(why, wn, "%s", b);
            ok = false;
        }
    } else if (ok && (own || t.files == HOME_FILES_LIBRARY)) {
        const char *b = own ? home_nup_blocker(in->app_id)
                      : U.lib.journal_pending ? "上次切换未完成，请先查看 runlog。" : NULL;
        int gi = game_by_title(in->app_id);
        char e2[400];
        if (!b) {
            const char *src = U.home_nup[0] ? U.home_nup : U.home_base;
            bool need = gi < 0 || !game_has_files(&U.lib.games[gi]);
            bool planned = convert_plan(&U.lib, src, home_update_path(), U.keys_path, &U.plan, e2, sizeof(e2));
            if (planned) {
                int pi = plan_preferred_program(&U.plan, in->app_id);
                if (!need && gi >= 0) {
                    const ConvertProgram *cp = &U.plan.programs[pi];
                    need = cp->relation == VER_NEWER ||
                           (cp->program_id && cp->program_id != U.lib.games[gi].title_id) ||
                           nup_has_missing_addon(U.home_nup, &U.lib.games[gi]);
                }
                if (need) {
                    int lib_i = U.plan.programs[pi].library;
                    bool in_own = lib_i >= 0 && !U.lib.games[lib_i].active && U.lib.games[lib_i].host >= 0 &&
                                  U.lib.hs.list[U.lib.games[lib_i].host].id == in->app_id;
                    if (in_own) U.lib.games[lib_i].active = true;
                    b = convert_blocker(&U.lib, &U.plan, pi, false);
                    if (in_own) U.lib.games[lib_i].active = false;
                }
            } else if (need) {
                b = e2;
            }
        }
        if (b) {
            snprintf(why, wn, "%s", b);
            ok = false;
        }
    }
    U.home_ok[w] = ok;
}

static void home_offer(void) {
    const NspInfo *n = &U.nsps[U.sel[TAB_CONVERT]];
    if (!n->inspected) nsp_inspect(&U.nsps[U.sel[TAB_CONVERT]]);
    if (!n->ok || n->kind == NSP_DLC) {
        message(C_WARN, "不是游戏", "只有本体游戏（含或不含更新）才能放到主页。");
        return;
    }
    home_style_open(U.sel[TAB_CONVERT]);
}

static void home_offer_go(void) {
    const NspInfo *n = &U.nsps[U.sel[TAB_CONVERT]];
    const NspInfo *base = n, *update = NULL;
    const char *base_path = n->path;
    char err[400];
    home_stub_drop();
    U.home_nup[0] = 0;
    if (nup_is_name(n->path)) {
        snprintf(U.home_nup, sizeof(U.home_nup), "%s", n->path);
        begin_progress("正在读取文件");
        NupHomeStyle style = {
            .name = U.hs_name, .name_typed = U.hs_name_typed,
            .publisher = U.hs_publisher, .icon = U.hs_icon, .icon_size = U.hs_icon_n,
            .lookup_id = U.hs_id, .store_languages = U.hs_store_languages,
        };
        if (!nupkg_build(n->path, &style, U.home_stub, sizeof(U.home_stub), home_progress, err, sizeof(err))) {
            message(C_BAD, "无法添加到主页", "%s", err);
            return;
        }
        base_path = U.home_stub;
    } else if (!pick_dumps(n, &base, &update)) {
        if (n->cnmts < 2) {
            message(C_WARN, "需要本体游戏", "%s 是更新包，请把本体游戏文件也放到 SD 卡上。", n->name);
            return;
        }
        base = n;
        update = NULL;
        base_path = base->path;
    } else base_path = base->path;
    begin_progress("Reading the dumps");
    progress_cb(-1, update ? "本体游戏及其更新" : "The base game");
    snprintf(U.home_base, sizeof(U.home_base), "%s", base_path);
    snprintf(U.home_update, sizeof(U.home_update), "%s", update ? update->path : "");
    home_where_probe();
    for (int w = HOME_SD; w <= HOME_NAND; w++) home_choice_check((HomeWhere)w, n);
    U.dlg = DLG_NONE;
    if (!U.home_ok[HOME_SD] && !U.home_ok[HOME_NAND]) {
        home_stub_drop();
        if (!strcmp(U.home_why[HOME_SD], U.home_why[HOME_NAND]))
            message(C_BAD, "无法添加到主页", "%s", U.home_why[HOME_SD]);
        else
            message(C_BAD, "无法添加到主页", "SD 卡：%s\\n\\n机身内存：%s", U.home_why[HOME_SD],
                    U.home_why[HOME_NAND]);
        return;
    }
    if (!U.home_ok[HOME_SD]) app_log("HOME: not on the SD card (%s), system memory offered", U.home_why[HOME_SD]);
    U.home_where = U.home_ok[HOME_SD] ? HOME_SD : HOME_NAND;
    U.home = U.home_info[U.home_where];
    U.home_ours = home_is_ours(U.home.app_id);
    U.act = ACT_HOME_ADD;
    U.dlg = DLG_CONFIRM;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "将 %s 添加到主页？", U.home.name);
    home_add_text();
}

static bool home_added_title(uint64_t id) {
    uint64_t base = nsp_base_id(id);
    for (int i = 0; i < U.home_count; i++)
        if (U.home_installs[i].app_id == base) return true;
    return false;
}

static void home_add_open(void) {
    U.home_pick_count = 0;
    int unread = 0;
    for (int i = 0; i < U.nsp_count; i++) unread += !U.nsps[i].inspected;
    if (unread > 4) begin_progress("Reading the dumps");
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < U.nsp_count && U.home_pick_count < U.nsp_room; i++) {
            NspInfo *n = &U.nsps[i];
            if (!n->inspected) {
                if (unread > 4) progress_cb((float)i / (float)U.nsp_count, n->file);
                nsp_inspect(n);
            }
            if (!n->ok || n->kind == NSP_DLC) continue;
            bool added = home_added_title(n->title_id);
            if (added != (pass == 1)) continue;
            U.home_pick[U.home_pick_count] = i;
            U.home_pick_added[U.home_pick_count] = added;
            U.home_pick_count++;
        }
    if (!U.home_pick_count) {
        message(C_WARN, "没有可添加的游戏", "请先把游戏文件（.nsp/.xci/.nup）放到 SD 卡上。");
        return;
    }
    U.home_pick_sel = U.home_pick_top = 0;
    U.dlg = DLG_HOME_PICK;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "向主页添加游戏");
}

static void home_dlc_find(void) {
    const HomeInstall *h = &U.home;
    bool code_only = home_code_only(h);
    int gi = game_by_title(h->app_id), unread = 0;
    const Game *g = gi >= 0 ? &U.lib.games[gi] : NULL;
    for (int i = 0; i < U.nsp_count; i++) unread += !U.nsps[i].inspected;
    if (unread > 4) begin_progress("Reading the dumps");
    U.home_dlc_n = 0;
    for (int i = 0; i < U.nsp_count; i++) {
        NspInfo *n = &U.nsps[i];
        if (!n->inspected) {
            if (unread > 4) progress_cb((float)i / (float)U.nsp_count, n->file);
            nsp_inspect(n);
        }
        bool base_ok = code_only ? dlc_for_game(nsp_base_id(n->title_id), h->app_id)
                                 : nsp_base_id(n->title_id) == h->app_id;
        if (!n->ok || n->kind != NSP_DLC || !base_ok) continue;
        if (code_only ? !g || lib_dlc_built_in(g, n->title_id)
                      : nup_is_name(n->path) || home_dlc_has(h->app_id, n->title_id))
            continue;
        U.home_dlc[U.home_dlc_n++] = i;
    }
    if (unread > 4) U.dlg = DLG_NONE;
}

static void home_dlc_offer(void) {
    const HomeInstall *h = &U.home;
    char err[400];
    if (!U.home_dlc_n) {
        message(C_INFO, "没有可添加的 DLC", "SD 卡上没有 %s 尚缺的 DLC，请把其 DLC 文件放到 SD:%s。", h->name, NSP_DIR);
        return;
    }
    bool keys = false;
    for (int i = 0; i < U.home_dlc_n; i++) keys |= !nup_is_name(U.nsps[U.home_dlc[i]].path);
    if (keys && !U.keys_path[0]) {
        message(C_WARN, "缺少 prod.keys", "请把本机 prod.keys 放到 SD:/switch/prod.keys。");
        return;
    }
    if (home_code_only(h)) {
        int gi = game_by_title(h->app_id);
        const char *why = gi < 0 ? "游戏不在库中。" : lib_dlc_blocker(&U.lib, gi);
        if (why) {
            message(C_WARN, "暂不可用", "%s", why);
            return;
        }
        snprintf(U.dlg_body, sizeof(U.dlg_body), "将 %s 添加到运行所用的库中副本，之后可在转换页再次移除。", U.home_dlc_n == 1 ? U.nsps[U.home_dlc[0]].name : "其位于 SD 卡的 DLC");
    } else {
        const char **paths = U.nsp_paths;
        for (int i = 0; i < U.home_dlc_n; i++) paths[i] = U.nsps[U.home_dlc[i]].path;
        HomeDlcInfo in;
        begin_progress("正在读取 DLC");
        progress_cb(-1, h->name);
        int r = home_dlc_add(h->app_id, paths, U.home_dlc_n, U.keys_path, true, NULL, &in, err, sizeof(err));
        char newer[200] = "";
        if (in.left_out)
            snprintf(newer, sizeof(newer), "%s DLC 需要游戏版本 %u 或更高，请先把含更新的游戏重新添加到主页。", in.left_out == 1 ? "一个" : "部分", in.needs);
        if (r < 0) {
            message(C_BAD, "无法添加 DLC", "%s", err);
            return;
        }
        if (!r) {
            if (in.left_out) message(C_WARN, "没有可添加的 DLC", "%s", newer);
            else message(C_INFO, "没有可添加的 DLC", "%s 已包含这些文件中的 DLC。", h->name);
            return;
        }
        char size[32];
        fmt_bytes(in.bytes, size, sizeof(size));
        snprintf(U.dlg_body, sizeof(U.dlg_body), "随游戏安装 %d 个 DLC（%s）%s。从主页移除游戏时也会一并移除。%s%s", r, size, home_where_name(h->where), newer[0] ? "\\n\\n未包含：" : "", newer);
    }
    U.act = ACT_HOME_DLC;
    U.dlg = DLG_CONFIRM;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "将 DLC 添加到 %s？", h->name);
}

static void home_clean_open(void) {
    uint64_t app = U.home.app_id;
    int gi = game_by_title(app);
    bool code_only = home_code_only(&U.home);
    int64_t dumps_bytes = 0, lib_bytes = 0;
    U.del_n = 0;
    U.del_dlc = false;
    U.del_lib = false;
    U.del_lib_game = -1;
    for (int i = 0; i < U.nsp_count; i++) {
        NspInfo *n = &U.nsps[i];
        if (!n->inspected) nsp_inspect(n);
        if (!n->ok) continue;
        bool base_ok = n->kind == NSP_DLC ? dlc_for_game(nsp_base_id(n->title_id), app)
                                          : nsp_base_id(n->title_id) == app;
        if (!base_ok) continue;
        bool take = false;
        if (n->kind == NSP_BASE) take = true;
        else if (n->kind == NSP_UPDATE) {
            int64_t v = version_code_from_text(n->version);
            take = v >= 0 && (uint64_t)v <= U.home.version;
        } else if (n->kind == NSP_DLC) {
            take = home_dlc_has(app, n->title_id) ||
                   (gi >= 0 && lib_dlc_built_in(&U.lib.games[gi], n->title_id));
        }
        if (!take) continue;
        bool d = false;
        int64_t sz = 0;
        if (vfs_stat(VFS_SD, n->path, &d, &sz) != 0 || d || !del_add(n->path)) continue;
        dumps_bytes += sz;
    }
    bool lib_blocked = !code_only && gi >= 0 && lib_delete_blocker(&U.lib, gi) != NULL;
    if (!code_only && gi >= 0 && !lib_blocked) {
        int64_t save_bytes = 0;
        lib_delete_sizes(&U.lib, gi, &lib_bytes, &save_bytes);
        U.del_lib = lib_bytes > 0;
        U.del_lib_game = gi;
    }
    if (!U.del_n && !U.del_lib) {
        message(C_INFO, "无可删除", (code_only || lib_blocked)
                ? "本体文件已不存在。库中副本仍需保留，故保留。"
                : "本体文件已不存在，也没有可删除的库中副本。");
        return;
    }
    char dumps[32], lib[32];
    fmt_bytes(dumps_bytes, dumps, sizeof(dumps));
    fmt_bytes(lib_bytes, lib, sizeof(lib));
    U.del_bytes = dumps_bytes + lib_bytes;
    U.act = ACT_HOME_CLEAN;
    U.dlg = DLG_CONFIRM;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "删除残留文件吗？");
    if (U.del_n && U.del_lib)
        snprintf(U.dlg_body, sizeof(U.dlg_body), "将删除 %d 个本体文件%s（%s），以及这个主页安装不再需要的库中副本（%s）。游戏仍留在主页，存档也会保留。", U.del_n,
                 U.del_n == 1 ? "" : "s", dumps, lib);
    else if (U.del_n)
        snprintf(U.dlg_body, sizeof(U.dlg_body), "将删除 %d 个本体文件%s（%s）。库中副本仍需要，故保留。游戏仍留在主页，存档也会保留。", U.del_n, U.del_n == 1 ? "" : "s", dumps);
    else
        snprintf(U.dlg_body, sizeof(U.dlg_body), "将删除这个主页安装不再需要的库中副本（%s）。游戏仍留在主页，存档也会保留。", lib);
    snprintf(U.dlg_body + strlen(U.dlg_body), sizeof(U.dlg_body) - strlen(U.dlg_body),
             "\\n\\n若稍后可能重新安装或更新游戏，请保留本体文件。");
}

static void home_choose(void) {
    if (U.sel[TAB_HOME] >= U.home_count) {
        home_add_open();
        return;
    }
    U.home = U.home_installs[U.sel[TAB_HOME]];
    U.home_nup[0] = 0;
    home_dlc_find();
    U.home_action_sel = 0;
    U.dlg = DLG_HOME_ACTION;
    U.dlg_color = C_ACCENT;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "%s", U.home.name);
}

static void home_icon_open(void) {
    hs_icon_clear();
    img_free(&U.hs_dump_preview);
    U.hs_has_dump_icon = false;
    U.hs_app = U.home.app_id;
    U.hs_sel = 0;
    U.hs_icon_only = true;
    U.hs_id = U.home.app_id & ~0xfffull;
    U.hs_name[0] = U.hs_publisher[0] = U.hs_status[0] = 0;
    U.hs_name_typed = false;
    U.hs_store_languages = 0;
    snprintf(U.hs_dump_name, sizeof(U.hs_dump_name), "%s", U.home.name);
    home_style_show();
}

static void home_icon_go(void) {
    char err[400];
    if (U.hs_icon && !titleinfo_icon_fit(&U.hs_icon, &U.hs_icon_n, HOME_ICON_MAX)) {
        snprintf(U.hs_status, sizeof(U.hs_status), "图标压缩后仍超过 %u KB，请另选一个。",
                 HOME_ICON_MAX / 1024);
        return;
    }
    bool chosen = U.hs_icon != NULL;
    begin_progress("正在更换图标");
    progress_cb(-1, U.home.name);
    int r = home_set_icon(U.hs_app, U.keys_path, U.hs_icon, U.hs_icon_n, err, sizeof(err));
    hs_icon_clear();
    U.hs_app = 0;
    reload();
    if (r < 0) message(C_BAD, "图标未更改", "%s", err);
    else if (!r) message(C_ACCENT, "无需更改", "%s 仍使用添加时的图标。", U.home.name);
    else if (chosen) message(C_ACCENT, "图标已更改", "%s 主页图标已更换。", U.home.name);
    else message(C_ACCENT, "图标已更改", "%s 已恢复为添加时的图标。", U.home.name);
}

static void draw_home(void) {
    /* 列表是堆上的：没扫到东西时 count 必须是 0，别拿着空指针往下走。 */
    if (!U.home_installs) U.home_count = 0;
    if (U.sel[TAB_HOME] > U.home_count) U.sel[TAB_HOME] = U.home_count;
    const int rowh = 88, per = LIST_H / rowh;
    int rows = U.home_count + 1;
    ensure_visible(TAB_HOME, rows, per);
    Rect area = {LEFT_X, LIST_Y, LEFT_W, per * rowh};
    list_rows(area, rowh, U.scroll[TAB_HOME], rows, per, U.sel[TAB_HOME], 0);
    for (int k = 0; k < per && U.scroll[TAB_HOME] + k < rows; k++) {
        int i = U.scroll[TAB_HOME] + k;
        Rect r = {area.x, area.y + k * rowh, area.w, rowh};
        if (i == U.home_count) {
            gfx_round((Rect){r.x + 14, r.y + 12, 64, 64}, 12, tint(C_ACCENT, 38));
            gfx_fill((Rect){r.x + 42, r.y + 27, 8, 34}, C_ACCENT);
            gfx_fill((Rect){r.x + 29, r.y + 40, 34, 8}, C_ACCENT);
            gfx_text(FONT_BODY_BOLD, r.x + 94, r.y + 16, C_TEXT, "向主页添加游戏");
            gfx_text(FONT_SMALL, r.x + 94, r.y + 46, C_DIM, "选择 SD 卡上的文件");
            continue;
        }
        const HomeInstall *h = &U.home_installs[i];
        int gi = game_by_title(h->app_id);
        if (gi >= 0) game_icon(&U.lib.games[gi], (Rect){r.x + 14, r.y + 12, 64, 64}, false);
        else {
            gfx_round((Rect){r.x + 14, r.y + 12, 64, 64}, 12, tint(C_ACCENT, 28));
            char ini[4];
            initials(h->name, ini);
            text_center(FONT_HERO, (Rect){r.x + 14, r.y + 12, 64, 64}, C_TEXT, ini);
        }
        const char *ver = h->display_version[0] ? h->display_version
                          : gi >= 0 && U.lib.games[gi].version[0] ? U.lib.games[gi].version : "版本？";
        char sub[200];
        snprintf(sub, sizeof(sub), "%s%s%s", ver, h->signer[0] ? "  |  " : "", h->signer[0] ? h->signer : "");
        gfx_text_ellipsis(FONT_BODY_BOLD, r.x + 94, r.y + 14, r.w - 112, C_TEXT, h->name[0] ? h->name : "未命名");
        gfx_text_ellipsis(FONT_SMALL, r.x + 94, r.y + 48, r.w - 112, C_DIM, sub);
    }
    scrollbar(area, U.scroll[TAB_HOME], rows, per);

    Rect d = {RIGHT_X, LIST_Y, RIGHT_W, LIST_H - 8};
    panel(d);
    int x = d.x + 20, y = d.y + 20, w = d.w - 40;
    if (U.sel[TAB_HOME] >= U.home_count) {
        gfx_text(FONT_TITLE, x, y, C_TEXT, "主页");
        gfx_text_wrap(FONT_BODY, x, y + 54, w, 6, C_DIM, "SeedSwap 放到主菜单的游戏。");
        return;
    }
    const HomeInstall *h = &U.home_installs[U.sel[TAB_HOME]];
    y += gfx_text_wrap(FONT_TITLE, x, y, w, 2, C_TEXT, h->name);
    int gi = game_by_title(h->app_id);
    const char *ver = h->display_version[0] ? h->display_version
                      : gi >= 0 && U.lib.games[gi].version[0] ? U.lib.games[gi].version : "";
    char v[200];
    if (ver[0]) snprintf(v, sizeof(v), "%s (version %u)", ver, h->version);
    else snprintf(v, sizeof(v), "版本 %u", h->version);
    info_row(x, y + 8, w, "版本", v, C_TEXT);
    y += INFO_H;
    snprintf(v, sizeof(v), "%016llX", (unsigned long long)h->app_id);
    info_row(x, y, w, "标题 ID", v, C_DIM);
    y += INFO_H;
    snprintf(v, sizeof(v), "%d 个文件%s", h->contents, h->contents == 1 ? "" : "s");
    info_row(x, y, w, "文件数", v, C_TEXT);
    y += INFO_H;
    info_row(x, y, w, "安装位置", h->where == HOME_NAND
             ? home_code_only(h) ? "机身内存，文件在 SD 卡" : "机身内存" : "SD 卡", C_TEXT);
    y += INFO_H;
    int dlc = home_code_only(h) ? gi >= 0 ? dlc_count(&U.lib.games[gi]) : 0 : h->dlc;
    if (dlc) {
        snprintf(v, sizeof(v), "%d", dlc);
        info_row(x, y, w, "DLC", v, C_TEXT);
        y += INFO_H;
    }
    if (h->signer[0]) {
        info_row(x, y, w, "签名", h->signer, C_TEXT);
        y += INFO_H;
    }
}

static void convert_activate(void) {
    NspInfo *n = &U.nsps[U.sel[TAB_CONVERT]];
    if (!n->inspected) nsp_inspect(n);
    if (n->kind != NSP_DLC) {
        if (!n->ok) { message(C_BAD, "无法使用此文件", "%s: %s", n->file, n->err); return; }
        convert_dumps(n);
        return;
    }
    if (!n->inspected) nsp_inspect(n);
    if (!n->ok) { message(C_BAD, "无法使用此文件", "%s: %s", n->file, n->err); return; }
    int gi = n->title_id ? find_for_dlc(nsp_base_id(n->title_id)) : -1;
    int hw = gi < 0 ? home_whole(nsp_base_id(n->title_id)) : -1;
    if (hw >= 0) {
        U.home = U.home_installs[hw];
        U.home_dlc_n = 0;
        if (!nup_is_name(n->path) && !home_dlc_has(U.home.app_id, n->title_id)) U.home_dlc[U.home_dlc_n++] = U.sel[TAB_CONVERT];
        home_dlc_offer();
        return;
    }
    if (gi < 0) {
        message(C_WARN, "游戏不在库中", "请先将游戏（%016llX）加入库中。",
                (unsigned long long)nsp_base_id(n->title_id));
        return;
    }
    Game *g = &U.lib.games[gi];
    const char *why = lib_dlc_blocker(&U.lib, gi);
    if (why) { message(C_WARN, "暂不可用", "%s", why); return; }
    U.act_arg = gi;
    snprintf(U.act_path, sizeof(U.act_path), "%s", n->path);
    U.dlg = DLG_CONFIRM;
    if (lib_dlc_built_in(g, n->title_id)) {
        if (!g->dlc_removable) {
            message(C_INFO, "已添加", "%s 是 %s 的一部分，无法在此移除：SD 卡上没有不含它的游戏副本。", n->name, g->name);
            return;
        }
        U.act = ACT_DLC_REMOVE;
        U.dlg_color = C_WARN;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "从 %s 移除 DLC？", g->name);
        if (dlc_count(g) > 3)
            snprintf(U.dlg_body, sizeof(U.dlg_body), "这将移除 %s 的全部 DLC（%d 个追加内容），不会改动存档。",
                     g->name, dlc_count(g));
        else
            snprintf(U.dlg_body, sizeof(U.dlg_body), "这将移除 %s 的全部 DLC（%s），不会改动存档。", g->name,
                     g->dlc_names[0] ? g->dlc_names : n->name);
        return;
    }
    if (!U.keys_path[0] && !nup_is_name(n->path)) {
        U.dlg = DLG_NONE;
        message(C_WARN, "缺少 prod.keys", "请把本机 prod.keys 放到 SD:/switch/prod.keys。");
        return;
    }
    U.act = ACT_DLC_ADD;
    U.dlg_color = C_ACCENT;
    U.dlc_all = false;
    U.dlc_all_n = 0;
    for (int i = 0; i < U.nsp_count; i++)
        if (U.nsps[i].kind == NSP_DLC && nsp_base_id(U.nsps[i].title_id) == nsp_base_id(n->title_id) &&
            !lib_dlc_built_in(g, U.nsps[i].title_id))
            U.dlc_all_n++;
    snprintf(U.dlg_title, sizeof(U.dlg_title), "将 DLC 添加到 %s？", g->name);
    snprintf(U.dlg_body, sizeof(U.dlg_body), "%s 将被添加到 %s，之后可再次移除。", n->name, g->name);
    if (U.dlc_all_n > 1)
        snprintf(U.dlg_body + strlen(U.dlg_body), sizeof(U.dlg_body) - strlen(U.dlg_body),
                 "\\n\\n或按 X 一次性添加 SD 卡上全部 %d 个 DLC。", U.dlc_all_n);
    if (g->host >= 0)
        snprintf(U.dlg_body + strlen(U.dlg_body), sizeof(U.dlg_body) - strlen(U.dlg_body),
                 "\\n\\n宿主游戏运行期间请勿操作。");
}

static void draw_saves(void) {
    Library *L = &U.lib;
    Rect c = {LEFT_X, LIST_Y, LEFT_W, LIST_H - 8};
    panel(c);
    int x = c.x + 20, w = c.w - 40, y = c.y + 20;
    char v[160], b[32];
    snprintf(v, sizeof(v), "%s 存档", lib_host(L)->name);
    gfx_text_ellipsis(FONT_TITLE, x, y, w, C_TEXT, v);
    y += 50;
    info_row(x, y, w, "游玩用户", L->play_user_set ? L->play_user_name : "未选择（按 Y）",
             L->play_user_set ? C_TEXT : C_WARN);
    y += INFO_H;
    if (L->play_user_set)
        snprintf(v, sizeof(v), "%.8s\xe2\x80\xa6%s", L->play_user_hex, L->play_user_hex + 24);
    else snprintf(v, sizeof(v), "-");
    info_row(x, y, w, "用户 ID", v, C_DIM);
    y += INFO_H;
    if (!L->play_user_has_save) snprintf(v, sizeof(v), "尚无存档");
    else if (!L->current_save_ok) snprintf(v, sizeof(v), "无法读取");
    else {
        fmt_bytes(L->current_save.bytes, b, sizeof(b));
        snprintf(v, sizeof(v), "%d 个文件%s，%s", L->current_save.files, L->current_save.files == 1 ? "" : "s", b);
    }
    info_row(x, y, w, "当前包含", v, L->current_save_ok ? C_TEXT : C_WARN);
    y += INFO_H;
    int a = lib_active(L);
    info_row(x, y, w, "所属", a >= 0 ? L->games[a].name : "-", C_TEXT);
    y += INFO_H + 18;
    gfx_text(FONT_BODY_BOLD, x, y, C_TEXT, "已保留的游戏存档");
    y += 38;
    int shown = 0;
    for (int i = 0; i < L->count && y < c.y + c.h - 120; i++) {
        const Game *g = &L->games[i];
        if (!g->slot) continue;
        fmt_bytes(g->slot_stats.bytes, b, sizeof(b));
        snprintf(v, sizeof(v), "%d 个文件%s，%s", g->slot_stats.files, g->slot_stats.files == 1 ? "" : "s", b);
        int vw = gfx_text_width(FONT_SMALL, v);
        gfx_circle(x + 5, y + 15, 4, C_ACCENT);
        gfx_text_ellipsis(FONT_BODY, x + 20, y, w - 20 - vw - 16, C_TEXT, g->name);
        gfx_text(FONT_SMALL, x + w - vw, y + 3, C_DIM, v);
        y += 34;
        shown++;
    }
    if (!shown) gfx_text(FONT_SMALL, x, y, C_DIM, "尚无。");
    if (!L->play_user_set)
        notice_bottom(c.x + 20, c.y + c.h - 20, c.w - 40, C_WARN, NULL, "按 Y 选择游玩用户。");

    Rect d = {RIGHT_X, LIST_Y, RIGHT_W, LIST_H - 8};
    panel(d);
    snprintf(v, sizeof(v), "备份（%d）", L->backup_count);
    gfx_text(FONT_TITLE, d.x + 20, d.y + 20, C_TEXT, v);
    gfx_text(FONT_SMALL, d.x + 20, d.y + 60, C_DIM, "每次切换前自动备份，保留最近 30 份。");
    const int rowh = 72, per = (d.h - 112) / rowh;
    ensure_visible(TAB_SAVES, L->backup_count, per);
    Rect area = {d.x + 10, d.y + 96, d.w - 20 - 10, per * rowh};
    if (!L->backup_count) gfx_text_wrap(FONT_BODY, area.x + 10, area.y + 8, area.w - 16, 3, C_DIM, "尚无备份。按 X 立即备份。");
    list_rows(area, rowh, U.scroll[TAB_SAVES], L->backup_count, per, U.sel[TAB_SAVES], 0);
    for (int k = 0; k < per && U.scroll[TAB_SAVES] + k < L->backup_count; k++) {
        int i = U.scroll[TAB_SAVES] + k;
        const Backup *bk = &L->backups[i];
        Rect r = {area.x, area.y + k * rowh, area.w, rowh};
        int gi = find_game(bk->game);
        gfx_text(FONT_BODY, r.x + 18, r.y + 10, C_TEXT, bk->when);
        fmt_bytes(bk->st.bytes, b, sizeof(b));
        snprintf(v, sizeof(v), "%s  \\xe2\\x80\\xa2  %d 个文件%s，%s", gi >= 0 ? L->games[gi].name : bk->game, bk->st.files,
                 bk->st.files == 1 ? "" : "s", b);
        gfx_text_ellipsis(FONT_SMALL, r.x + 18, r.y + 42, r.w - 36, C_DIM, v);

    }
    scrollbar(area, U.scroll[TAB_SAVES], L->backup_count, per);
}

static void mod_row(int game, int mod) {
    if (grow(&U.mod_rows, &U.mod_row_cap, U.mod_row_count + 1, sizeof(ModRow))) U.mod_rows[U.mod_row_count++] = (ModRow){game, mod};
}

static void cheat_row(int game, int mod) {
    if (grow(&U.cheat_rows, &U.cheat_row_cap, U.cheat_row_count + 1, sizeof(ModRow))) U.cheat_rows[U.cheat_row_count++] = (ModRow){game, mod};
}

static int mod_view_count(void) { return U.mod_view ? U.cheat_row_count : U.mod_row_count; }

static const ModRow *mod_view_row(int i) { return U.mod_view ? &U.cheat_rows[i] : &U.mod_rows[i]; }

static void mods_switch_view(void) {
    U.mod_view = !U.mod_view;
    U.sel[TAB_MODS] = 0;
    U.scroll[TAB_MODS] = 0;
    U.scroll_px[TAB_MODS] = 0;
    g_list_pinned = false;
}

static void draw_mod_view_tabs(int x, int y) {
    const char *lbl[2] = {"模组", "金手指"};
    int tw[2] = {86, 104};
    int cx = x;
    for (int i = 0; i < 2; i++) {
        Rect r = {cx, y, tw[i], 34};
        bool on = U.mod_view == i;
        gfx_round(r, 16, on ? tint(C_ACCENT, 45) : C_PANEL2);
        if (on) gfx_round_outline(r, 16, 1, C_ACCENT);
        text_center(FONT_BODY_BOLD, r, on ? C_TEXT : C_DIM, lbl[i]);
        hit_add(r, BTN_ZR);
        cx += tw[i] + 8;
    }
}

static void load_mods(void) {
    Library *L = &U.lib;
    U.mod_row_count = 0;
    U.cheat_row_count = 0;
    for (int i = 0; i < U.mod_set_count; i++) mods_set_free(&U.mod_sets[i]);
    U.mod_set_count = 0;
    free(U.ktitles);
    U.ktitle_count = lib_kaihen_titles(L, &U.ktitles);
    if (!grow(&U.kgames, &U.kgame_cap, U.ktitle_count, sizeof(Game))) U.ktitle_count = 0;
    U.mod_kbase = L->count;
    if (!grow(&U.mod_sets, &U.mod_set_cap, L->count + U.ktitle_count, sizeof(ModSet))) {
        U.ktitle_count = 0;
        U.mods_loaded = true;
        return;
    }
    U.mod_set_count = L->count + U.ktitle_count;
    for (int i = 0; i < L->count; i++) {
        ModSet *s = &U.mod_sets[i];
        if (lib_mods_scan(L, i, s) < 0) continue;
        for (int k = 0; k < s->count; k++) {
            if (s->mods[k].is_cheat) cheat_row(i, k);
            else mod_row(i, k);
        }
        if (!s->count && (s->applied || s->partial)) mod_row(i, -1);
    }
    for (int i = 0; i < U.ktitle_count; i++) {
        const KaihenTitle *t = &U.ktitles[i];
        ModSet *s = &U.mod_sets[U.mod_kbase + i];
        Game *g = &U.kgames[i];
        memset(g, 0, sizeof(*g));
        snprintf(g->id, sizeof(g->id), "%016llx", (unsigned long long)t->id);
        snprintf(g->name, sizeof(g->name), "%s", t->name);
        g->title_id = t->id;
        mods_scan(t->id, t->rec, s);
        for (int k = 0; k < s->count; k++) {
            if (s->mods[k].is_cheat) cheat_row(U.mod_kbase + i, k);
            else mod_row(U.mod_kbase + i, k);
        }
        if (!s->count && s->applied) mod_row(U.mod_kbase + i, -1);
    }
    U.mods_loaded = true;
}

static void mod_state(const ModSet *s, int k, const char **tag, Color *c, const char **line) {
    if (k < 0) { *tag = "已内置"; *c = C_WARN; *line = "目录已缺失，按 X 移除。"; return; }
    const ModInfo *m = &s->mods[k];
    if (m->problem[0]) { *tag = "无法使用"; *c = C_BAD; *line = m->problem; }
    else if (m->on && m->applied) { *tag = "已内置"; *c = C_GOOD; *line = NULL; }
    else if (m->on) { *tag = "开"; *c = C_WARN; *line = "尚未内置，按 X。"; }
    else if (m->applied) { *tag = "关"; *c = C_WARN; *line = "仍处于内置状态，按 X 移出。"; }
    else { *tag = "关"; *c = C_FAINT; *line = NULL; }
}

static void draw_mods(void) {
    Library *L = &U.lib;
    if (!U.mods_loaded) load_mods();
    Rect d = {RIGHT_X, LIST_Y, RIGHT_W, LIST_H - 8};
    int count = mod_view_count();
    if (count && U.sel[TAB_MODS] >= count) U.sel[TAB_MODS] = count - 1;
    if (!count) {
        Rect c = {LEFT_X, LIST_Y, EDGE_X + EDGE_W - LEFT_X, LIST_H - 8};
        panel(c);
        draw_mod_view_tabs(c.x + c.w - 224, c.y + 18);
        int x = c.x + 28, w = c.w - 56, y = c.y + 72;
        if (U.mod_view) {
            gfx_text(FONT_TITLE, x, y, C_TEXT, "尚无金手指");
            y += 56;
            char where[320];
            snprintf(where, sizeof(where),
                     "将金手指文件（.pchtxt / .ips / .ips32）放入 SD:%s/<标题 ID>/ 下，按 A 开启或选择，按 X 写入游戏，重启游戏后生效；标题 ID 见游戏库页面。",
                     CHEATS_DIR);
            y += gfx_text_wrap(FONT_BODY, x, y, w, 5, C_DIM, where) + 18;
            gfx_text_wrap(FONT_BODY, x, y, w, 4, C_DIM,
                          "推荐使用 .pchtxt：文件名可自由取名，补丁里已写明 Build ID。.ips / .ips32 需以 Build ID 或模块名命名。");
        } else {
            gfx_text(FONT_TITLE, x, y, C_TEXT, "尚无模组");
            y += 56;
            char where[320];
            snprintf(where, sizeof(where), "将每个模组放入 SD:%s/<标题 ID>/ 下的独立目录，结构同LayeredFS：romfs/ 放游戏文件，exefs/ 放代码，exefs_patches/ 放 IPS 与 pchtxt 补丁。", MODS_DIR);
            y += gfx_text_wrap(FONT_BODY, x, y, w, 4, C_DIM, where) + 18;
            gfx_text_wrap(FONT_BODY, x, y, w, 4, C_DIM,
                          "SeedSwap 会将其内置到游戏文件中，因此可在任意宿主上运行，支持 Switch 1 与Switch 2 游戏。标题 ID 见游戏库页面。");
        }
        return;
    }
    const int rowh = 76, per = LIST_H / rowh;
    ensure_visible(TAB_MODS, count, per);
    Rect area = {LEFT_X, LIST_Y, LEFT_W, per * rowh};
    list_rows(area, rowh, U.scroll[TAB_MODS], count, per, U.sel[TAB_MODS], 0);
    for (int k = 0; k < per && U.scroll[TAB_MODS] + k < count; k++) {
        const ModRow *mr = mod_view_row(U.scroll[TAB_MODS] + k);
        const Game *g = row_game(mr->game);
        const ModSet *s = &U.mod_sets[mr->game];
        Rect r = {area.x, area.y + k * rowh, area.w, rowh};
        game_icon(g, (Rect){r.x + 14, r.y + 14, 48, 48}, false);
        const char *tag, *line;
        Color c;
        mod_state(s, mr->mod, &tag, &c, &line);
        int tw = gfx_text_width(FONT_SMALL, tag) + 22, bx = r.x + r.w - 16 - tw;
        pill(bx, r.y + 12, tag, tint(c, 45), c);
        gfx_text_ellipsis(FONT_BODY, r.x + 78, r.y + 12, bx - (r.x + 78) - 10, C_TEXT,
                          mr->mod >= 0 ? s->mods[mr->mod].name : "内置模组");
        char sub[200];
        const ModInfo *rm = mr->mod >= 0 ? &s->mods[mr->mod] : NULL;
        if (rm && rm->is_cheat && rm->is_pchtxt && rm->cheat_count > 1) {
            int on = 0;
            for (int q = 0; q < rm->cheat_count; q++) on += rm->cheats[q].on;
            snprintf(sub, sizeof(sub), "%s  ·  %d/%d", g->name, on, rm->cheat_count);
        } else snprintf(sub, sizeof(sub), "%s", g->name);
        gfx_text_ellipsis(FONT_SMALL, r.x + 78, r.y + 44, r.w - 94, C_DIM, sub);
    }
    scrollbar(area, U.scroll[TAB_MODS], count, per);

    panel(d);
    draw_mod_view_tabs(d.x + 20, d.y + 14);
    const ModRow *mr = mod_view_row(U.sel[TAB_MODS]);
    const Game *g = row_game(mr->game);
    const ModSet *s = &U.mod_sets[mr->game];
    const ModInfo *m = mr->mod >= 0 ? &s->mods[mr->mod] : NULL;
    bool kai = row_kaihen(mr->game) != NULL;
    int x = d.x + 20, w = d.w - 40, y = d.y + 62;
    y += gfx_text_wrap(FONT_TITLE, x, y, w, 2, C_TEXT, m ? m->name : "内置模组");
    gfx_text_ellipsis(FONT_BODY, x, y + 2, w, C_DIM, g->name);
    y += gfx_line_height(FONT_BODY) + 12;
    const char *tag, *line;
    Color c;
    mod_state(s, mr->mod, &tag, &c, &line);
    pill(x, y, tag, tint(c, 45), c);
    y += 28 + 18;
    char v[200], a[32];
    if (m) {
        if (m->romfs_files) {
            fmt_bytes(m->romfs_bytes, a, sizeof(a));
            snprintf(v, sizeof(v), "%d 个文件%s，%s", m->romfs_files, m->romfs_files == 1 ? "" : "s", a);
        } else snprintf(v, sizeof(v), "无");
        info_row(x, y, w, "游戏文件", v, m->romfs_files ? C_TEXT : C_DIM);
        y += INFO_H;
        v[0] = 0;
        if (m->patches) snprintf(v, sizeof(v), "%d patch%s", m->patches, m->patches == 1 ? "" : "es");
        if (m->modules)
            snprintf(v + strlen(v), sizeof(v) - strlen(v), "%s%d module%s", v[0] ? ", " : "", m->modules,
                     m->modules == 1 ? "" : "s");
        info_row(x, y, w, "代码", v[0] ? v : "无", v[0] ? C_TEXT : C_DIM);
        y += INFO_H;
        if (m->is_cheat && m->is_pchtxt && m->cheat_count > 1) {
            int con = 0;
            for (int q = 0; q < m->cheat_count; q++) con += m->cheats[q].on;
            snprintf(v, sizeof(v), "%d / %d", con, m->cheat_count);
            info_row(x, y, w, "金手指", v, C_TEXT);
            y += INFO_H;
        }
    }
    int usable = 0;
    for (int i = 0; i < s->count; i++) usable += !s->mods[i].problem[0];
    snprintf(v, sizeof(v), "%d / %d %s", s->applied, usable, kai ? "位于 kaiHEN 目录" : "内置");
    info_row(x, y, w, "本游戏", v, C_TEXT);
    y += INFO_H;
    snprintf(v, sizeof(v), "%016llX", (unsigned long long)g->title_id);
    info_row(x, y, w, "目录", v, C_DIM);
    y += INFO_H;
    const char *why = row_blocker(mr->game), *nt = NULL, *nb = NULL;
    char body[300];
    Color nc = C_INFO;
    int on = mods_on(s);
    if (why) nt = kai ? "暂无法拷贝" : "暂无法内置", nb = why, nc = C_WARN;
    else if (s->partial) nt = "中途停止", nb = "按 X 重新内置模组。", nc = C_WARN;
    else if (m && m->problem[0]) nt = "无法使用此模组", nb = m->problem, nc = C_BAD;
    else if (s->pending) {
        if (on && kai)
            snprintf(body, sizeof(body), "按 X 将 %d 个模组%s拷贝到 %s 的 kaiHEN 目录。", on, on == 1 ? "" : "s",
                     g->name);
        else if (on) snprintf(body, sizeof(body), "按 X 将 %d 个模组%s内置到 %s。", on, on == 1 ? "" : "s", g->name);
        else snprintf(body, sizeof(body), "按 X 移除 %s 的模组。", g->name);
        nt = "待应用更改", nb = body;
    }
    int note_bottom = d.y + d.h - 20;
    if (nb) {
        notice_bottom(x, note_bottom, w, nc, nt, nb);
        note_bottom -= notice_height(w, nt, nb) + 12;
    }
    if (line && !nb && note_bottom - y > 30)
        gfx_text_wrap(FONT_SMALL, x, y + 8, w, 2, c == C_FAINT ? C_DIM : c, line);
    else if (kai && !nb && note_bottom - y > 60)
        gfx_text_wrap(FONT_SMALL, x, y + 8, w, 3, C_DIM,
                      "此游戏以自身运行：kaiHEN 启动时读取其模组。kaiHEN 无法补丁经ZBIC 存储的代码，多数 Switch 2 游戏采用此方式。");
    else if (ADD_TO_HOME && !kai && !lib_self_hosted(L, g) && home_is_ours(g->title_id) && note_bottom - y > 60)
        gfx_text_wrap(FONT_SMALL, x, y + 8, w, 3, C_DIM,
                      "从主页启动时游戏读取已安装文件。如需在此使用模组，请将其设为宿主（-），再把此副本切换进去。");
}

static bool mods_cheat_toggleable(const ModInfo *m) {
    return m && m->is_cheat && m->is_pchtxt && m->cheat_count > 1;
}

static void cheat_dlg_toggle(void) {
    int cnt = cheat_dlg_count();
    if (!cnt) return;
    if (U.cheat_dlg_sel >= cnt) U.cheat_dlg_sel = cnt - 1;
    int i = U.cheat_dlg_sel;
    U.cheat_dlg_on[i] = !U.cheat_dlg_on[i];
    if (!cheat_dlg_save()) {
        U.cheat_dlg_on[i] = !U.cheat_dlg_on[i];
        message(C_BAD, "未更改", "无法写入 mods.ini。");
    }
}

static void cheat_dlg_toggle_all(void) {
    int cnt = cheat_dlg_count();
    if (!cnt) return;
    bool all_on = true, old[CHEAT_MAX_SECTIONS];
    for (int i = 0; i < cnt && i < CHEAT_MAX_SECTIONS; i++) {
        old[i] = U.cheat_dlg_on[i];
        all_on &= U.cheat_dlg_on[i];
    }
    for (int i = 0; i < cnt && i < CHEAT_MAX_SECTIONS; i++) U.cheat_dlg_on[i] = !all_on;
    if (!cheat_dlg_save()) {
        for (int i = 0; i < cnt && i < CHEAT_MAX_SECTIONS; i++) U.cheat_dlg_on[i] = old[i];
        message(C_BAD, "未更改", "无法写入 mods.ini。");
    }
}

static void mods_toggle(void) {
    int count = mod_view_count();
    if (!count) return;
    if (U.sel[TAB_MODS] >= count) U.sel[TAB_MODS] = count - 1;
    const ModRow *mr = mod_view_row(U.sel[TAB_MODS]);
    if (mr->mod < 0) return;
    ModSet *s = &U.mod_sets[mr->game];
    ModInfo *m = &s->mods[mr->mod];
    if (m->problem[0]) { message(C_WARN, m->name, "%s", m->problem); return; }
    const KaihenTitle *kt = row_kaihen(mr->game);
    if (m->is_cheat && m->is_pchtxt && m->cheat_count > 1) {
        U.cheat_dlg_game = mr->game;
        U.cheat_dlg_mod = mr->mod;
        U.cheat_dlg_sel = 0;
        U.cheat_dlg_top = 0;
        g_scroll_drag = false;
        for (int i = 0; i < m->cheat_count && i < CHEAT_MAX_SECTIONS; i++) U.cheat_dlg_on[i] = m->cheats[i].on;
        U.dlg = DLG_CHEATS;
        U.dlg_color = C_ACCENT;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "金手指内容");
        return;
    }
    if (m->is_cheat && m->is_pchtxt && m->cheat_count == 1) {
        bool on = !m->cheats[0].on;
        bool ok = kt ? mods_cheat_save(kt->rec, m->name, &on, 1)
                     : lib_mods_cheat_save(&U.lib, mr->game, m->name, &on, 1);
        if (!ok) {
            message(C_BAD, "未更改", "无法写入 mods.ini。");
            return;
        }
        m->cheats[0].on = on;
        m->on = on;
        mods_update_pending(s);
        return;
    }
    if (kt ? !mods_set_on(kt->rec, m->name, !m->on) : !lib_mods_set_on(&U.lib, mr->game, m->name, !m->on)) {
        message(C_BAD, "未更改", "无法写入 mods.ini。");
        return;
    }
    m->on = !m->on;
    mods_update_pending(s);
}

static void mods_confirm(void) {
    int count = mod_view_count();
    if (!count) return;
    if (U.sel[TAB_MODS] >= count) U.sel[TAB_MODS] = count - 1;
    Library *L = &U.lib;
    int gi = mod_view_row(U.sel[TAB_MODS])->game;
    const Game *g = row_game(gi);
    const ModSet *s = &U.mod_sets[gi];
    const char *why = row_blocker(gi);
    bool kai = row_kaihen(gi) != NULL;
    (void)L;
    if (why) { message(C_WARN, kai ? "暂无法拷贝" : "暂无法内置", "%s", why); return; }
    int on = mods_on(s);
    if (!on && !s->applied && !s->partial) {
        message(C_INFO, "无需内置", "请先用 A 开启一个模组。");
        return;
    }
    int64_t bytes = 0;
    for (int i = 0; i < s->count; i++)
        if (s->mods[i].on && !s->mods[i].problem[0]) bytes += s->mods[i].romfs_bytes;
    char size[32];
    fmt_bytes(bytes, size, sizeof(size));
    U.dlg = DLG_CONFIRM;
    U.act = ACT_MODS_APPLY;
    U.act_arg = gi;
    U.dlg_color = C_ACCENT;
    if (on && kai) {
        snprintf(U.dlg_title, sizeof(U.dlg_title), "为 %s 拷贝模组？", g->name);
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%d 个模组%s%s进入该游戏的 kaiHEN 目录%s%s%s。游戏启动时由 kaiHEN 加载；已关闭的模组会被移出。\\n\\n按 B 停止。", on, on == 1 ? "" : "s",
                 on == 1 ? "es" : "", bytes ? " (" : "", bytes ? size : "", bytes ? " 待拷贝）" : "");
    } else if (on) {
        snprintf(U.dlg_title, sizeof(U.dlg_title), "将模组内置到 %s？", g->name);
        snprintf(U.dlg_body, sizeof(U.dlg_body), "%d 个模组%s%s写入 SD 卡上的游戏文件%s%s%s。已关闭的模组会被移出。\\n\\n按 B 停止。", on, on == 1 ? "" : "s", on == 1 ? "es" : "",
                 bytes ? " (" : "", bytes ? size : "", bytes ? " 待拷贝）" : "");
    } else {
        snprintf(U.dlg_title, sizeof(U.dlg_title), "移除 %s 的模组？", g->name);
        snprintf(U.dlg_body, sizeof(U.dlg_body), kai ? "SeedSwap 的副本将从 kaiHEN 目录移出。"
                                                     : "游戏将恢复为自带文件。");
    }
}

static void redraw(void) {
    Canvas *c = plat_frame_begin();
    gfx_begin(c);
    ui_draw();
    plat_frame_end();
}

static void draw_mtp_nand_prompt(void) {
    if (!seedmtp_nand_prompt_active()) return;
    char name[160] = "";
    uint64_t nup_size = 0;
    int64_t sd_free = -1, nand_free = -1;
    seedmtp_nand_prompt_info(name, sizeof(name), &nup_size, &sd_free, &nand_free);

    gfx_fill((Rect){0, 0, SCREEN_W, SCREEN_H}, RGBA(0, 0, 0, 175));
    const int w = 780, h = 360;
    const int x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2;
    Rect box = {x, y, w, h};
    gfx_round(box, 14, C_DLG);
    gfx_round_outline(box, 14, 2, C_ACCENT);

    gfx_text(FONT_TITLE, x + 28, y + 24, C_WARN, "该 NUP 文件表在末尾，需借用 SD 卡中转");
    gfx_text_wrap(FONT_SMALL, x + 28, y + 66, w - 56, 2, C_TEXT, name);

    char a[48], b[48], c[48], line[260];
    fmt_bytes(nup_size, a, sizeof(a));
    if (sd_free >= 0) fmt_bytes((uint64_t)sd_free, b, sizeof(b));
    else snprintf(b, sizeof(b), "未知");
    if (nand_free >= 0) fmt_bytes((uint64_t)nand_free, c, sizeof(c));
    else snprintf(c, sizeof(c), "未知");
    snprintf(line, sizeof(line), "包大小 %s    SD 剩余 %s    机身剩余 %s", a, b, c);
    gfx_text(FONT_SMALL, x + 28, y + 126, C_ACCENT, line);

    gfx_text_wrap(FONT_SMALL, x + 28, y + 162, w - 56, 4, C_DIM,
                  "检测到该 .nup 的目录表位于文件末尾，无法单遍流式直装。\n"
                  "是否临时借用 SD 卡接收此 .nup（不解包 romfs，仅多占约 150 MB），"
                  "然后直接写入机身内存并在完成后自动删除临时文件？");

    const int bw = 320, bh = 52, by = y + h - 74;
    Rect btn_cancel = {x + 36, by, bw, bh};
    Rect btn_ok = {x + w - 36 - bw, by, bw, bh};
    gfx_round(btn_cancel, 10, C_PANEL2);
    gfx_round_outline(btn_cancel, 10, 2, C_RULE);
    gfx_text(FONT_BODY, btn_cancel.x + (bw - gfx_text_width(FONT_BODY, "B 取消")) / 2, by + 13, C_TEXT, "B 取消");

    gfx_round(btn_ok, 10, C_SEL_DLG);
    gfx_round_outline(btn_ok, 10, 2, C_ACCENT);
    const char *ok_lbl = "A 借用SD卡直装机身";
    gfx_text(FONT_BODY, btn_ok.x + (bw - gfx_text_width(FONT_BODY, ok_lbl)) / 2, by + 13, C_ACCENT, ok_lbl);
}

void ui_draw(void) {
    if (U.dlg == DLG_NONE && lib_cleanup_note()[0]) {
        message(C_ACCENT, "旧加载器已清理", "%s%s", lib_cleanup_note(),
                U.lib.old_loader_gone ? "\\n\\n重启主机以开启 kaiHEN 的 LayeredFS。" : "");
        lib_cleanup_note_clear();
    }
    gfx_clear_gradient(C_BG_TOP, C_BG);
    g_btn_n = 0;
    g_dlg_row_n = 0;

    draw_header();
    const char *st;
    Color sc;
    loader_status(&st, &sc);
    draw_tabs(st, sc);
    if (U.tab == TAB_MTP) {
        ui_mtp_draw();
        if (ui_mtp_ready()) {
            Hint h[] = {{"X", "文件管理器"}, {"B", "停止"}, {"+", "退出"}};
            draw_footer(h, 3);
        } else {
            Hint h[] = {{"X", "文件管理器"}, {"A", "挂载"}, {"+", "退出"}};
            draw_footer(h, 3);
        }
        draw_mtp_nand_prompt();
        return;
    }
    switch (U.tab) {
    case TAB_LIBRARY: {
        draw_library();
        if (row_usb(U.sel[TAB_LIBRARY])) {
            Hint h[] = {{"A", kaihen_fork() == 1 ? "从盘上跑" : "搬回并玩"}, {"R3", "只搬回"}, {"ZL", "语言"},
                        {"LR", "翻页"}, {"+", "退出"}};
            draw_footer(h, 5);
            break;
        }
        bool add = U.lib.count && U.sel[TAB_LIBRARY] < U.lib.count && U.lib.games[U.sel[TAB_LIBRARY]].unknown;
        Hint h[] = {{"A", add ? "选择" : "切换"}, {"X", "补丁"}, {"Y", "删除"}, {"-", "宿主"},
                    {"R3", "传 U 盘"}, {"ZL", "语言"}, {"LR", "翻页"}, {"+", "退出"}};
        draw_footer(h, 8);
        break;
    }
    case TAB_CONVERT: {
        draw_convert();
        bool dlc = U.nsp_count && U.nsps[U.sel[TAB_CONVERT]].kind == NSP_DLC;
        Hint h[] = {{"A", dlc ? "添加 / 移除 DLC" : "转换"}, {"Y", "刷新"}, {"LR", "翻页"}, {"+", "退出"}};
        draw_footer(U.nsp_count ? h : h + 1, U.nsp_count ? 4 : 3);
        break;
    }
    case TAB_USB: {
        draw_usb();
        Hint h[] = {{"A", "转换进库"}, {"Y", "重新扫描"}, {"R3", "文件管理器"}, {"X", "安全退出"}, {"LR", "翻页"}, {"+", "退出"}};
        draw_footer(g_usb_n ? h : h + 1, g_usb_n ? 6 : 5);
        break;
    }
    case TAB_HOME: {
        draw_home();
        const char *a = U.sel[TAB_HOME] >= U.home_count ? "添加到主页" : "选择";
        if (U.vl_hidden) {
            Hint h[] = {{"A", a}, {"Y", "显示更新提示"}, {"LR", "翻页"}, {"+", "退出"}};
            draw_footer(h, 4);
        } else {
            Hint h[] = {{"A", a}, {"LR", "翻页"}, {"+", "退出"}};
            draw_footer(h, 3);
        }
        break;
    }
    case TAB_SAVES: {
        draw_saves();
        Hint h[] = {{"A", "恢复"}, {"X", "立即备份"}, {"Y", "游玩用户"}, {"LR", "翻页"}, {"+", "退出"}};
        draw_footer(h, 5);
        break;
    }
    case TAB_MODS: {
        draw_mods();
        int count = mod_view_count();
        const ModRow *mr = count ? mod_view_row(U.sel[TAB_MODS]) : NULL;
        bool on = mr && mr->mod >= 0 && U.mod_sets[mr->game].mods[mr->mod].on;
        bool sel_open = mr && mr->mod >= 0 && mods_cheat_toggleable(&U.mod_sets[mr->game].mods[mr->mod]);
        Hint h[] = {{"A", sel_open ? "选择" : on ? "关闭" : "开启"}, {"X", mr && row_kaihen(mr->game) ? "拷贝" : "内置"},
                    {"ZR", U.mod_view ? "模组" : "金手指"}, {"Y", "刷新"}, {"LR", "翻页"},
                    {"+", "退出"}};
        bool a = mr && mr->mod >= 0 && !U.mod_sets[mr->game].mods[mr->mod].problem[0];
        draw_footer(!mr ? h + 2 : a ? h : h + 1, !mr ? 4 : a ? 6 : 5);
        break;
    }
    }

    draw_dialog();
    draw_mtp_nand_prompt();
}

/* Keep the first frame fast: the card library is shown before the USB drive is
 * touched. The drive is mounted later, from the USB page, so a late or missing
 * stick cannot hold up the whole UI. */
static void lib_enter(void) {
    ug_scan();
    if (U.sel[TAB_LIBRARY] >= lib_rows()) U.sel[TAB_LIBRARY] = lib_rows() ? lib_rows() - 1 : 0;
}

/* Row under a screen point. Scroll position is stored as row index + partial
 * offset (px in [0,rowh) hidden above the top), so the row hit test is exact
 * for every tab. area_h > 0 rejects points below the list viewport. */
static int touch_row_index(int tab, int count, int area_x, int area_y, int area_w, int area_h, int rowh, int x, int y) {
    if (count <= 0) return -1;
    if (x < area_x || x > area_x + area_w || y < area_y) return -1;
    if (area_h > 0 && y >= area_y + area_h) return -1;
    int rel = y - area_y + U.scroll[tab] * rowh + U.scroll_px[tab];
    int idx = rel / rowh;
    if (idx < 0 || idx >= count) return -1;
    return idx;
}

/* Sphaira-style drag:
 *  - the gesture is decided once in the platform layer: tap (click on lift) or
 *    scroll (drag); a drag never turns into a click;
 *  - while the list is dragged its pixel position is base + (where the finger
 *    landed - where it is now), clamped, so the list tracks the finger 1:1;
 *  - on lift the position simply stays committed; the selected row is not
 *    touched and ensure_visible() is held back (g_list_pinned) so the list is
 *    not snapped back to the old selection. */
void ui_handle_drag(void) {
    PlatTouch t;
    plat_touch_get(&t);

    /* Host-picker scrollbar: drag thumb / track (dialog keeps its scrollbar). */
    if (U.dlg == DLG_CHEATS) {
        const int pad = 36, rowh = 58;
        Rect area = {g_dlg_rect.x + pad, g_dlg_rect.y + pad + 52 + 32, g_dlg_rect.w - pad * 2, rowh * HOST_ROWS};
        if (!g_scroll_drag) {
            if (t.down && scrollbar_hit(area, t.x, t.y)) {
                g_scroll_drag = true;
                g_scroll_area = area;
                g_scroll_count = cheat_dlg_count();
                g_scroll_per = HOST_ROWS;
            }
        }
        if (g_scroll_drag) {
            int target = scrollbar_target_top(g_scroll_area, t.y, g_scroll_count, g_scroll_per);
            U.cheat_dlg_top = target;
            if (U.cheat_dlg_sel < target) U.cheat_dlg_sel = target;
            if (U.cheat_dlg_sel >= target + g_scroll_per) U.cheat_dlg_sel = target + g_scroll_per - 1;
            if (!t.touching) g_scroll_drag = false;
        }
        return;
    }
    if (U.dlg == DLG_HOSTS) {
        const int pad = 36, rowh = 58;
        Rect area = {g_dlg_rect.x + pad, g_dlg_rect.y + pad + 52 + 32, g_dlg_rect.w - pad * 2, rowh * HOST_ROWS};
        if (!g_scroll_drag) {
            if (t.down && scrollbar_hit(area, t.x, t.y)) {
                g_scroll_drag = true;
                g_scroll_area = area;
                g_scroll_count = U.host_row_count;
                g_scroll_per = HOST_ROWS;
            }
        }
        if (g_scroll_drag) {
            int target = scrollbar_target_top(g_scroll_area, t.y, g_scroll_count, g_scroll_per);
            U.host_top = target;
            if (U.host_sel < target) U.host_sel = target;
            if (U.host_sel >= target + g_scroll_per) U.host_sel = target + g_scroll_per - 1;
            if (!t.touching) g_scroll_drag = false;
        }
        return;
    }

    if (U.tab != TAB_LIBRARY || U.dlg != DLG_NONE) {
        g_list_drag = false;
        g_list_ignored = false;
        return;
    }
    if (!t.down && !t.touching && !t.up) return;

    const int rowh = LIB_ROW_H, per = lib_per();
    const int rows = lib_rows();
    Rect area = {LEFT_X, LIST_Y, LEFT_W, per * rowh};

    if (t.down) { g_list_drag = false; g_list_ignored = false; }

    if (g_list_drag) {
        int np = g_list_base_px + (g_list_base_y - t.y);
        lib_set_px(np, rows);
        g_list_pinned = true;
        if (!t.touching) g_list_drag = false; /* released: position already committed */
        return;
    }
    if (t.touching && !g_list_ignored) {
        /* The first frame the gesture counts as a drag: only start if it began
         * on the list viewport. Dragging elsewhere (tabs, footer, details) stays
         * a plain gesture. */
        if (t.scroll) {
            if (t.x0 >= area.x && t.x0 <= area.x + area.w && t.y0 >= area.y && t.y0 <= area.y + area.h) {
                g_list_drag = true;
                g_list_base_px = lib_px();
                g_list_base_y = t.y0;
                lib_set_px(g_list_base_px + (g_list_base_y - t.y), rows);
                g_list_pinned = true;
            } else {
                g_list_ignored = true;
            }
        }
    }
}

bool ui_handle_touch(int x, int y) {
    if (seedmtp_nand_prompt_active()) {
        const int w = 780, h = 360;
        const int px = (SCREEN_W - w) / 2, py = (SCREEN_H - h) / 2;
        const int bw = 320, bh = 52, by = py + h - 74;
        Rect btn_cancel = {px + 36, by, bw, bh};
        Rect btn_ok = {px + w - 36 - bw, by, bw, bh};
        if (hit_inside(btn_ok, x, y)) seedmtp_nand_prompt_reply(true);
        else if (hit_inside(btn_cancel, x, y)) seedmtp_nand_prompt_reply(false);
        return true;
    }
    if (hit_inside(g_lang_rect, x, y)) {
        i18n_set_english(!i18n_english());
        return true;
    }
    if (U.dlg != DLG_NONE) {
        for (int i = 0; i < g_btn_n; i++) {
            if (hit_inside(g_btn_rects[i], x, y)) {
                uint64_t btn = g_btn_btns[i];
                ui_input(btn);
                return btn != BTN_PLUS;
            }
        }
        if (U.dlg == DLG_HOSTS || U.dlg == DLG_LANG || U.dlg == DLG_CHEATS) {
            for (int i = 0; i < g_dlg_row_n; i++) {
                if (!hit_inside(g_dlg_row_rects[i], x, y)) continue;
                int idx = g_dlg_row_idx[i];
                if (U.dlg == DLG_CHEATS) {
                    U.cheat_dlg_sel = idx;
                    if (U.cheat_dlg_sel < U.cheat_dlg_top) U.cheat_dlg_top = U.cheat_dlg_sel;
                    if (U.cheat_dlg_sel >= U.cheat_dlg_top + HOST_ROWS) U.cheat_dlg_top = U.cheat_dlg_sel - HOST_ROWS + 1;
                    cheat_dlg_toggle();
                    return true;
                }
                if (U.dlg == DLG_HOSTS) {
                    if (U.host_sel != idx) {
                        U.host_sel = idx;
                        if (U.host_sel < U.host_top) U.host_top = U.host_sel;
                        if (U.host_sel >= U.host_top + HOST_ROWS) U.host_top = U.host_sel - HOST_ROWS + 1;
                    } else {
                        ui_input(BTN_A);
                    }
                } else {
                    if (U.lang_sel != idx) {
                        U.lang_sel = idx;
                        if (U.lang_sel < U.lang_top) U.lang_top = U.lang_sel;
                        if (U.lang_sel >= U.lang_top + HOST_ROWS) U.lang_top = U.lang_sel - HOST_ROWS + 1;
                    } else {
                        ui_input(BTN_A);
                    }
                }
                return true;
            }
        }
        Rect r = g_dlg_rect;
        int by = r.y + r.h - 72;
        if (y >= by && y <= r.y + r.h - 10 && x >= r.x && x <= r.x + r.w) {
            if (x >= r.x + r.w / 2) ui_input(BTN_A);
            else ui_input(BTN_B);
        }
        return true;
    }

    for (int i = 0; i < TAB_COUNT; i++) {
        if (hit_inside(g_tab_rects[i], x, y)) {
            if (i != U.tab) {
                U.tab = i;
                if (U.tab == TAB_LIBRARY) lib_enter();
                if (U.tab == TAB_USB && !g_usb_live) ui_usb_scan_async(false);
                if (U.tab == TAB_MODS) U.mods_loaded = false;
            }
            return true;
        }
    }

    for (int i = 0; i < g_btn_n; i++) {
        if (hit_inside(g_btn_rects[i], x, y)) {
            uint64_t btn = g_btn_btns[i];
            ui_input(btn);
            return btn != BTN_PLUS;
        }
    }

    int count = 0, area_h = 0;
    int area_x = LEFT_X, area_y = LIST_Y, area_w = LEFT_W, rowh = 88;
    if (U.tab == TAB_LIBRARY) { count = lib_rows(); area_h = lib_per() * rowh; }
    else if (U.tab == TAB_CONVERT) { count = U.nsp_count; area_h = (LIST_H / rowh) * rowh; }
    else if (U.tab == TAB_HOME) { count = U.home_count + 1; area_h = (LIST_H / rowh) * rowh; }
    else if (U.tab == TAB_SAVES) {
        count = U.lib.backup_count;
        area_x = RIGHT_X; area_y = LIST_Y + 96; area_w = RIGHT_W; rowh = 72;
    } else if (U.tab == TAB_MODS) {
        count = mod_view_count();
        rowh = 76;
        area_h = (LIST_H / rowh) * rowh;
    } else if (U.tab == TAB_USB) {
        count = g_usb_n;
        rowh = 76;
        area_h = (LIST_H / rowh) * rowh;
    } else {
        return true;
    }

    int idx = touch_row_index(U.tab, count, area_x, area_y, area_w, area_h, rowh, x, y);
    if (idx < 0) return true;
    if (U.sel[U.tab] != idx) {
        U.sel[U.tab] = idx;
        g_list_pinned = false;
        ensure_visible(U.tab, count, (LIST_H - 8) / rowh);
        return true;
    }
    ui_input(BTN_A);
    return true;
}

bool ui_input(uint64_t b) {
    /* Quit has to work unconditionally. Every dialog below swallows the keys it
     * does not use, so a message left on screen made + look dead and the only way
     * out was the HOME menu, which reads like a crash. */
    if (b & BTN_PLUS) return false;
    if (seedmtp_nand_prompt_active()) {
        if (b & BTN_A) seedmtp_nand_prompt_reply(true);
        else if (b & BTN_B) seedmtp_nand_prompt_reply(false);
        return true;
    }
    if (U.tab == TAB_MTP && (b & BTN_A)) { ui_mtp_start(); return true; }
    if (U.tab == TAB_MTP && (b & BTN_B)) { ui_mtp_stop(); return true; }
    if (U.tab == TAB_MTP && U.dlg == DLG_NONE && (b & BTN_X)) { mtp_open_fm(); return true; }
    if (U.dlg == DLG_MESSAGE) {
        if (b & (BTN_A | BTN_B)) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_CHOOSE) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy && U.plan.count) U.choose_sel = (U.choose_sel + dy + U.plan.count) % U.plan.count;
        if (b & BTN_A) {
            U.dlg = DLG_NONE;
            convert_confirm(U.choose_sel);
        } else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_HOMESTYLE) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy) U.hs_sel = (U.hs_sel + dy + hs_rows()) % hs_rows();
        int row = hs_row(U.hs_sel);
        if (b & BTN_A) {
            if (row == 0) home_style_download();
            else if (row == 1) home_style_type_name();
            else if (row == 2) home_style_icons_open();
            else if (U.hs_app) home_icon_go();
            else {
                if (U.hs_icon_only && U.hs_icon && !titleinfo_icon_fit(&U.hs_icon, &U.hs_icon_n, HOME_ICON_MAX)) {
                    app_log("HOME: the chosen icon is over %u KB even saved smaller; the dump's is used",
                            HOME_ICON_MAX / 1024);
                    hs_icon_clear();
                }
                U.dlg = DLG_NONE;
                U.sel[TAB_CONVERT] = U.hs_nsp;
                home_offer_go();
            }
        } else if (b & BTN_X) {
            if (row == 1) {
                U.hs_name[0] = 0;
                U.hs_publisher[0] = 0;
                U.hs_name_typed = false;
            }
            if (row == 2) hs_icon_clear();
        } else if (b & BTN_B) {
            U.dlg = DLG_NONE;
        }
        return true;
    }
    if (U.dlg == DLG_ICONS) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy && U.icon_count) U.icon_sel = (U.icon_sel + dy + U.icon_count) % U.icon_count;
        if (U.icon_sel < U.icon_top) U.icon_top = U.icon_sel;
        if (U.icon_sel >= U.icon_top + HOST_ROWS) U.icon_top = U.icon_sel - HOST_ROWS + 1;
        if ((b & BTN_A) && U.icon_count) home_style_icon_pick();
        else if (b & BTN_B) home_style_show();
        return true;
    }
    if (U.dlg == DLG_CHEATS) {
        int cnt = cheat_dlg_count();
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy && cnt) U.cheat_dlg_sel = (U.cheat_dlg_sel + dy + cnt) % cnt;
        if (U.cheat_dlg_sel < U.cheat_dlg_top) U.cheat_dlg_top = U.cheat_dlg_sel;
        if (U.cheat_dlg_sel >= U.cheat_dlg_top + HOST_ROWS) U.cheat_dlg_top = U.cheat_dlg_sel - HOST_ROWS + 1;
        if (b & BTN_A) cheat_dlg_toggle();
        else if (b & BTN_Y) cheat_dlg_toggle_all();
        else if (b & BTN_B) {
            U.dlg = DLG_NONE;
            U.mods_loaded = false;
        }
        return true;
    }
    if (U.dlg == DLG_HOSTS) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0), rows = U.host_row_count;
        if (dy && rows) U.host_sel = (U.host_sel + dy + rows) % rows;
        if (U.host_sel < U.host_top) U.host_top = U.host_sel;
        if (U.host_sel >= U.host_top + HOST_ROWS) U.host_top = U.host_sel - HOST_ROWS + 1;
        if (b & BTN_A) hosts_choose();
        else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_LANG) {
        int total = LIB_LANG_COUNT;
        int sel = U.lang_sel < 0 || U.lang_sel >= total ? 0 : U.lang_sel;
        const int cols = 4;
        int rows = (total + cols - 1) / cols;
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        int dx = (b & BTN_RIGHT ? 1 : 0) - (b & BTN_LEFT ? 1 : 0);
        if (dy) {
            int r = sel / cols, c = sel % cols;
            r = (r + dy + rows) % rows;
            int last = r == rows - 1 ? total - r * cols : cols;
            if (c >= last) c = last - 1;
            sel = r * cols + c;
        }
        if (dx) sel = (sel + dx + total) % total;
        U.lang_sel = sel;
        if (b & BTN_A) library_lang_choose();
        else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_USERS) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy && U.user_count) U.user_sel = (U.user_sel + dy + U.user_count) % U.user_count;
        if (b & BTN_A) users_choose();
        else if (b & BTN_Y) users_keep_out();
        else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_HOME_PICK) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy && U.home_pick_count) U.home_pick_sel = (U.home_pick_sel + dy + U.home_pick_count) % U.home_pick_count;
        if (U.home_pick_sel < U.home_pick_top) U.home_pick_top = U.home_pick_sel;
        if (U.home_pick_sel >= U.home_pick_top + HOST_ROWS) U.home_pick_top = U.home_pick_sel - HOST_ROWS + 1;
        if ((b & BTN_A) && U.home_pick_count) {
            U.dlg = DLG_NONE;
            U.sel[TAB_CONVERT] = U.home_pick[U.home_pick_sel];
            home_offer();
        } else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_LINK) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy) U.link_sel = (U.link_sel + dy + U.link_rows) % U.link_rows;
        if (U.link_sel < U.link_top) U.link_top = U.link_sel;
        if (U.link_sel >= U.link_top + HOST_ROWS) U.link_top = U.link_sel - HOST_ROWS + 1;
        if (b & BTN_A) link_choose();
        else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_HOME_ACTION) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy) U.home_action_sel = (U.home_action_sel + dy + 7) % 7;
        if ((b & BTN_A) && U.home_action_sel == 2) home_icon_open();
        else if ((b & BTN_A) && U.home_action_sel == 3) home_dlc_offer();
        else if ((b & BTN_A) && U.home_action_sel == 5) home_clean_open();
        else if ((b & BTN_A) && U.home_action_sel == 6) {
            U.act = ACT_HOME_REPAIR;
            U.dlg = DLG_CONFIRM;
            U.dlg_color = C_ACCENT;
            snprintf(U.dlg_title, sizeof(U.dlg_title), "修复主页上的 %s 吗？", U.home.name);
            snprintf(U.dlg_body, sizeof(U.dlg_body), "会重新生成它在主页上的条目。它的文件与存档都会保留。主页提示游戏数据损坏时可用。");
        }
        else if ((b & BTN_A) && U.home_action_sel == 4) {
            bool broken = home_broken(&U.home), code_only = home_code_only(&U.home);
            HomeWhere to = broken ? HOME_NAND : U.home.where == HOME_NAND ? HOME_SD : HOME_NAND;
            U.act = ACT_HOME_MOVE;
            U.dlg = DLG_CONFIRM;
            U.dlg_color = C_ACCENT;
            if (broken) {
                snprintf(U.dlg_title, sizeof(U.dlg_title), "修复 %s 吗？", U.home.name);
                snprintf(U.dlg_body, sizeof(U.dlg_body), "将用库中副本、以宿主签名把整个游戏重新安装到机身内存。存档与主页条目都会保留。");
            } else {
                snprintf(U.dlg_title, sizeof(U.dlg_title), "将 %s 移动到 %s 吗？", U.home.name,
                         to == HOME_NAND ? "机身内存" : "SD 卡");
                if (code_only && to == HOME_NAND)
                    snprintf(U.dlg_body, sizeof(U.dlg_body), "将用库中副本把整个游戏安装到机身内存，然后移除旧的主页安装。存档与主页条目都会保留。之后不再需要 SD 卡上的库中副本。");
                else
                    snprintf(U.dlg_body, sizeof(U.dlg_body), "已安装的文件会复制到 %s，然后从 %s 移除。存档与主页条目都会保留。%s", to == HOME_NAND ? "机身内存" : "SD 卡",
                             U.home.where == HOME_NAND ? "机身内存" : "SD 卡",
                             code_only ? "\\n\\n其游戏文件仍保留在 SD 卡的库中副本内。" : "");
            }
        } else if (b & BTN_A) {
            bool rm = U.home_action_sel == 0;
            U.act = rm ? ACT_HOME_REMOVE : ACT_HOME_UPDATE_PROMPT;
            U.dlg = DLG_CONFIRM;
            U.dlg_color = rm ? C_WARN : C_ACCENT;
            if (rm) {
                snprintf(U.dlg_title, sizeof(U.dlg_title), "将 %s 从主页移除？", U.home.name);
                snprintf(U.dlg_body, sizeof(U.dlg_body), "该处存档已保留。%s",
                         hosts_find(&U.lib.hs, U.home.app_id) >= 0 ? " 其文件将移回库中。" : "");
            } else {
                snprintf(U.dlg_title, sizeof(U.dlg_title), "隐藏 %s 的更新提示吗？", U.home.name);
                snprintf(U.dlg_body, sizeof(U.dlg_body), "主机将把版本 %u 视为最新版，主页不再提示更新。在主页按 Y 可撤销。", U.home.version);
            }
        } else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_USB_TARGET) {
        int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
        if (dy) U.usb_tgt_sel = (U.usb_tgt_sel + dy + 3) % 3;
        if ((b & BTN_A) && g_usb_n) {
            if (U.usb_tgt_sel == 2 && !U.home_where_ok[HOME_NAND]) {
                message(C_BAD, "无法安装至机身", "%s",
                        U.home_where_why[HOME_NAND][0] ? U.home_where_why[HOME_NAND] : "机身内存不可用");
                return true;
            }
            int dst = U.usb_tgt_sel == 0 ? 1 : (U.usb_tgt_sel == 1 ? 0 : 2);
            usb_start(&g_usb[g_usb_sel], dst);
            U.dlg = DLG_NONE;
        } else if (b & BTN_B) U.dlg = DLG_NONE;
        return true;
    }
    if (U.dlg == DLG_CONFIRM) {
        if (U.act == ACT_HOME_ADD && (b & (BTN_A | BTN_X))) {
            HomeWhere w = b & BTN_X ? HOME_SD : HOME_NAND;
            if (U.home_ok[w]) {
                U.home_where = w;
                U.home = U.home_info[w];
                run_action();
            }
        } else if (b & BTN_A) run_action();
        else if ((b & BTN_X) && U.act == ACT_DLC_ADD && U.dlc_all_n > 1) {
            U.dlc_all = true;
            run_action();
        } else if ((b & BTN_X) && U.act == ACT_DELETE_GAME && U.del_saves_offer) {
            U.del_saves = true;
            run_action();
        } else if ((b & BTN_Y) && U.act == ACT_HOME_ADD) {
            U.home_remove_prompt = !U.home_remove_prompt;
            home_add_text();
        } else if (b & BTN_B) {
            bool back = U.act == ACT_SET_USER, back_hosts = U.act == ACT_ADD_HOST;
            int sel = U.host_sel, top = U.host_top;
            U.dlg = DLG_NONE;
            if (U.act == ACT_HOME_ADD) {
                home_stub_drop();
                U.home_nup[0] = 0;
            }
            U.act = ACT_NONE;
            if (back) open_users_at(U.users[U.user_sel].hex);
            if (back_hosts) { open_hosts(); U.host_sel = sel; U.host_top = top; }
        }
        return true;
    }
    if (U.auto_compat) {
        U.auto_compat = false;
        int a = lib_active(&U.lib);
        if (a >= 0 && lib_compat_wanted(&U.lib, a)) {
            U.act = ACT_COMPAT;
            U.act_arg = a;
            U.compat_auto_run = true;
            run_action();
            return true;
        }
    }
    /* ZL is the library's own key, so it must not double as "previous page": the
     * list would open on the page it had already turned. Everywhere else it
     * still turns pages. */
    if ((b & BTN_ZL) && U.tab == TAB_LIBRARY) {
        library_language();
        return true;
    }
    if ((b & BTN_ZR) && U.tab == TAB_MODS) {
        mods_switch_view();
        return true;
    }
    if (b & BTN_PLUS) return false;
    if (b & BTN_L) {
        U.tab = (U.tab + TAB_COUNT - 1) % TAB_COUNT;
        if (!ADD_TO_HOME && U.tab == TAB_HOME) U.tab--;
        if (U.tab == TAB_LIBRARY) lib_enter();
    }
    if (b & (BTN_R | BTN_ZR)) {
        U.tab = (U.tab + 1) % TAB_COUNT;
        if (!ADD_TO_HOME && U.tab == TAB_HOME) U.tab++;
        if (U.tab == TAB_USB && !g_usb_live) ui_usb_scan_async(false);
        if (U.tab == TAB_LIBRARY) lib_enter();
    }
    if (b & (BTN_L | BTN_ZL | BTN_R | BTN_ZR)) {
        app_log("页：%s（上一页是崩溃现场时，这一行就是它）", TAB_NAMES[U.tab]);
        U.scroll_px[U.tab] = 0;
        g_list_pinned = false;
        if (U.tab == TAB_MODS) U.mods_loaded = false;
    }
    int dy = (b & BTN_DOWN ? 1 : 0) - (b & BTN_UP ? 1 : 0);
    int count = U.tab == TAB_LIBRARY ? lib_rows() : U.tab == TAB_CONVERT ? U.nsp_count
              : U.tab == TAB_USB ? g_usb_n
              : U.tab == TAB_HOME ? U.home_count + 1
              : U.tab == TAB_MODS ? mod_view_count() : U.lib.backup_count;
    if (dy && count) {
        U.sel[U.tab] = (U.sel[U.tab] + dy + count) % count;
        U.scroll_px[U.tab] = 0;
        g_list_pinned = false;
    }
    if ((b & BTN_Y) && U.tab == TAB_SAVES) {
        reload();
        open_users();
        return true;
    }
    if ((b & BTN_Y) && U.tab == TAB_LIBRARY) {
        library_delete();
        return true;
    }
    if ((b & BTN_RS) && U.tab == TAB_LIBRARY) {
        library_usb_move(0);
        return true;
    }
    if (U.tab == TAB_USB && (b & BTN_Y)) { ui_usb_scan_async(true); return true; }
    if (U.tab == TAB_USB && (b & BTN_RS)) { usb_open_fm(); return true; }
    if (U.tab == TAB_USB && (b & BTN_X)) { usb_eject(); return true; }
    if (U.tab == TAB_USB && (b & BTN_MINUS)) {
        usbmsc_probe();
        message(C_INFO, "已经查过一遍 U 盘",
                "结果已写入主机上的 runlog：\n\n"
                "· 拿不到客户端：还有程序占着 USB，退出它再按 Y\n"
                "· 接口被占用：同上\n"
                "· 看到的不是一个能用的 U 盘接口：盘没被系统认到，换口或拔插\n"
                "· 设备复位了：按 Y 重新扫描就该好了");
        return true;
    }
    if (U.tab == TAB_USB && (b & BTN_A)) { if (g_usb_n) usb_activate(); return true; }
    if ((b & BTN_Y) && U.tab != TAB_LIBRARY && U.tab != TAB_USB) reload();
    if (U.tab == TAB_LIBRARY && (b & BTN_A)) library_activate();
    else if (U.tab == TAB_LIBRARY && (b & BTN_X)) library_compat();
    else if (U.tab == TAB_LIBRARY && (b & BTN_MINUS)) open_hosts();
    if (U.tab == TAB_CONVERT && (b & BTN_A) && U.nsp_count) convert_activate();
    if (U.tab == TAB_HOME && (b & BTN_A)) home_choose();
    if (U.tab == TAB_HOME && (b & BTN_Y) && U.vl_hidden) {
        U.dlg = DLG_CONFIRM;
        U.act = ACT_HOME_RESTORE_LIST;
        U.dlg_color = C_WARN;
        snprintf(U.dlg_title, sizeof(U.dlg_title), "恢复显示更新提示吗？");
        snprintf(U.dlg_body, sizeof(U.dlg_body), "主页将再次为 SeedSwap 隐藏过提示的游戏提供更新。");
        return true;
    }
    if (U.tab == TAB_MODS && (b & BTN_A)) mods_toggle();
    else if (U.tab == TAB_MODS && (b & BTN_X)) mods_confirm();
    if (U.tab == TAB_SAVES) {
        if ((b & BTN_X) && U.lib.play_user_has_save) {
            U.act = ACT_BACKUP;
            run_action();
        } else if ((b & BTN_X) && !U.lib.play_user_set) {
            message(C_WARN, "未设定游玩用户", "先按 Y 选择游玩用户。");
        } else if ((b & BTN_X)) {
            message(C_WARN, "没有可备份内容", "%s 尚无 %s 存档。", U.lib.play_user_name, lib_host(&U.lib)->name);
        } else if ((b & BTN_A) && U.lib.backup_count && !U.lib.play_user_set) {
            message(C_WARN, "未设定游玩用户", "先按 Y 选择游玩用户。");
        } else if ((b & BTN_A) && U.lib.backup_count) {
            const Backup *bk = &U.lib.backups[U.sel[TAB_SAVES]];
            U.dlg = DLG_CONFIRM;
            U.act = ACT_RESTORE;
            U.act_arg = U.sel[TAB_SAVES];
            U.dlg_color = C_WARN;
            snprintf(U.dlg_title, sizeof(U.dlg_title), "从 %s 恢复备份吗？", bk->when);
            snprintf(U.dlg_body, sizeof(U.dlg_body), "这将用备份（%d 个文件%s）替换当前存档，当前存档会先备份。\\n\\n仅可恢复当前运行游戏的备份。",
                     bk->st.files, bk->st.files == 1 ? "" : "s");
        }
    }
    return true;
}



/* 转换入库后由主循环调用：重扫库列表，用户不必再按刷新键。 */
void ui_refresh_library(void) { reload(); }
