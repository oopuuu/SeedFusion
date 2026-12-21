// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCREEN_W 1280
#define SCREEN_H 720

typedef struct {
    uint32_t *px;
    int w, h, stride;
} Canvas;

bool plat_init(void);
void plat_exit(void);
bool plat_loop(void);
Canvas *plat_frame_begin(void);
void plat_frame_end(void);
uint64_t plat_buttons_down(void);
uint64_t plat_buttons_held(void);
/* One touch gesture, sampled once per frame (same model as Sphaira's TouchInfo):
 * a finger lands (down), either lifts without moving past the slop (click) or
 * becomes a drag (scroll) once it moves past the slop, and ends with up.
 * While touching, x/y follow the finger; x0/y0 is where it landed. */
typedef struct {
    bool touching;
    bool down;
    bool up;
    bool click;
    bool scroll;
    int x, y;
    int x0, y0;
} PlatTouch;
bool plat_touch_get(PlatTouch *out);
uint64_t plat_ms(void);
void plat_sleep_ms(int ms);
void plat_keep_awake(bool on);
void plat_awake_beat(void);
bool plat_poll_stop(void);
bool plat_now(char *out, size_t n, bool compact);

typedef struct PlatThread PlatThread;
typedef struct PlatSem PlatSem;
PlatThread *plat_thread_start(void (*fn)(void *), void *arg);
void plat_thread_join(PlatThread *t);
PlatSem *plat_sem_new(int count);
void plat_sem_wait(PlatSem *s);
void plat_sem_post(PlatSem *s);
void plat_sem_free(PlatSem *s);

enum {
    BTN_A = 1 << 0, BTN_B = 1 << 1, BTN_X = 1 << 2, BTN_Y = 1 << 3,
    BTN_L = 1 << 4, BTN_R = 1 << 5, BTN_ZL = 1 << 6, BTN_ZR = 1 << 7,
    BTN_PLUS = 1 << 8, BTN_MINUS = 1 << 9,
    BTN_UP = 1 << 10, BTN_DOWN = 1 << 11, BTN_LEFT = 1 << 12, BTN_RIGHT = 1 << 13,
    BTN_RS = 1 << 14,   /* right stick pressed (R3) */
};

/* VFS_SD is the card, VFS_SAVE the mounted save area. VFS_USB is a FAT/exFAT
 * volume reached through usbmsc: paths are relative to the volume root, and a
 * file there can only be written front to back (FatFs appends). */
typedef enum { VFS_SD = 0, VFS_SAVE = 1, VFS_USB = 2 } VfsRoot;
typedef struct { char name[256]; bool is_dir; int64_t size; } VfsEntry;
typedef struct VfsFile VfsFile;

int vfs_stat(VfsRoot r, const char *path, bool *is_dir, int64_t *size);
int vfs_list(VfsRoot r, const char *dir, VfsEntry **out, int *count);
int vfs_create(VfsRoot r, const char *path, int64_t size);
VfsFile *vfs_open(VfsRoot r, const char *path, bool write);
int vfs_read(VfsFile *f, int64_t off, void *buf, size_t n, size_t *got);
int vfs_write(VfsFile *f, int64_t off, const void *buf, size_t n);
int vfs_flush(VfsFile *f);
int64_t vfs_size(VfsFile *f);
void vfs_close(VfsFile *f);
int vfs_mkdir(VfsRoot r, const char *path);
int vfs_delete(VfsRoot r, const char *path);
int vfs_rmtree(VfsRoot r, const char *path);
int vfs_rename(VfsRoot r, const char *from, const char *to);
int64_t vfs_free_space(VfsRoot r);
/* Room that is about to come back (chunks of the package being converted), so
 * a before-start space check does not refuse a game that does fit. */
void plat_set_free_bonus(int64_t bytes);
/* Same measurement without the bonus: what the screen may honestly show. */
int64_t plat_real_free_space(void);
const char *vfs_last_error(void);

#define SEEDSOW_TITLE 0x0100ee5021c9e000ULL
#define SEEDSOW_DEMO_TITLE 0x010042d022aea000ULL
void save_set_title(uint64_t title);
uint64_t save_title(void);
typedef struct { uint8_t b[16]; } Uid;
int save_list_users(Uid *out, int max);
int save_list_users_of(uint64_t title, Uid *out, int max);
int user_list_all(Uid *out, int max);
void save_allow_only(const Uid *uid);
int save_find_files(uint64_t title, const Uid *uid, const char *const *names, int n, char *found, size_t fn);
#define SMILEBASIC_TITLE 0x0100c9100b06a000ULL
#define SMILEBASIC_DEMO_TITLE 0x0100b4b00f9f6000ULL
typedef bool (*SaveFileCheck)(const char *path, const uint8_t *data, size_t n, void *ctx);
int save_check_files(uint64_t title, const Uid *uid, const char *dir, int depth, size_t max_bytes, SaveFileCheck check,
                     void *ctx, char *found, size_t fn);
int save_mount(const Uid *uid, bool write);
int save_commit(void);
void save_unmount(void);
int save_get_size(const Uid *uid, int64_t *data, int64_t *journal);
int save_extend(const Uid *uid, int64_t data, int64_t journal);
int save_create_device(uint64_t title, int64_t size, int64_t journal);
bool user_name(const Uid *uid, char *out, size_t n);

typedef struct { uint64_t id; char name[64]; int platform; bool edition; } AppEntry;
int apps_list(AppEntry **out);

typedef struct { int64_t time; char code[32]; char program[24]; } ErrorReport;
int plat_error_reports(ErrorReport *out, int max);

typedef bool (*HttpsProgressFn)(size_t bytes, size_t total, void *user);
bool plat_https_get(const char *url, uint8_t **out, size_t *n, size_t max, HttpsProgressFn progress, void *user,
                    char *err, size_t errn);
bool plat_keyboard(const char *guide, const char *initial, char *out, size_t outn);

int plat_layeredfs(void);
typedef enum {
    SIGSRC_NONE,
    SIGSRC_HEN,
    SIGSRC_PLUGIN,
    SIGSRC_PLUGIN_NO_FS,
    SIGSRC_PLUGIN_OLD_HEN,
    SIGSRC_PLUGIN_OUTDATED,
} SigSource;
SigSource plat_signature_source(void);
int plat_hen_protocol(void);
int plat_signature_patches(void);
int plat_signature_patches_set(bool on);
int plat_signature_plugin_install(void);
int plat_read_program_policy(uint64_t program, uint8_t **npdm, size_t *n, uint8_t info[0x1a4]);

int plat_read_system_patcher(uint8_t **out, size_t *size, char *err, size_t errn);

typedef enum { HOME_SD, HOME_NAND } HomeWhere;
int home_open(HomeWhere where);
void home_close(void);
int64_t home_free_space(void);
int home_record_exists(uint64_t app);
int home_placeholder_create(const uint8_t content[16], uint8_t placeholder_out[16], int64_t size);
int home_placeholder_has(const uint8_t placeholder[16]);
int home_placeholder_write(const uint8_t placeholder[16], int64_t off, const void *buf, size_t n);
int home_placeholder_delete(const uint8_t placeholder[16]);
int home_content_register(const uint8_t content[16], const uint8_t placeholder[16]);
int home_content_delete(const uint8_t content[16]);
bool home_content_has(const uint8_t content[16]);
int home_content_size(const uint8_t content[16], int64_t *size);
int home_content_read(const uint8_t content[16], int64_t off, void *buf, size_t n);
int home_meta_set(const uint8_t key[16], const void *meta, size_t n);
int home_meta_remove(const uint8_t key[16]);
int home_meta_get(const uint8_t key[16], void *out, size_t max, size_t *n);
int home_record_push(uint64_t app, const uint8_t (*keys)[16], int n);
int home_record_push_with(uint64_t app, const uint8_t (*keys)[16], int n, const uint8_t (*more)[24], int nm);
int home_record_list(uint64_t app, uint8_t (*out)[24], int max, int *n);
int home_record_delete(uint64_t app);
int home_move_install(HomeWhere from, HomeWhere to, uint64_t app,
                      const uint8_t (*keys)[16], int nkeys,
                      const uint8_t (*contents)[16], int ncontents,
                      bool (*cb)(float, const char *), bool *stopped);
int home_launch_version(uint64_t app, uint32_t version);
int home_control_invalidate(uint64_t app);
typedef struct { uint64_t app; uint32_t version, required; } VersionEntry;
int home_version_list_read(VersionEntry *out, uint32_t max, uint32_t *count);
int home_version_list_write(const VersionEntry *e, uint32_t count);
const char *home_last_error(void);

#ifdef __cplusplus
}
#endif
