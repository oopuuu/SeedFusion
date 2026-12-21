/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MTP server (libhaze) that publishes the SD card plus three SeedSwap delivery
 * storages, so games can be copied straight into the inbox that means what the
 * user wants done with them.
 */

#include <switch.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <ctime>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include <haze.hpp>
#include "haze/log.hpp"
#include "mtpbridge.h"
#include "platform.h"
#include "streamsrc.h"

extern "C" {
#include "aoc.h"
#include "convert.h"
#include "dlc_game.h"
#include "home.h"
#include "home_prebuild.h"
#include "model.h"
#include "nup.h"
#include "nup_stream.h"
#include "nupkg.h"
#include "stage.h"
#include "util.h"
#include "wb.h"
}

/* libhaze's vapours helpers return ams::Result while the proxy interface uses
 * libnx Result, so the plain-Result macros from the libhaze example are used. */
#define R_SUCCEED_MTP() return (Result)0
#define R_THROW_MTP(_rc) return _rc
#define R_TRY_MTP(r) { if (const auto _rc = (r); R_FAILED(_rc)) { R_THROW_MTP(_rc); } }

/* Implemented by main.c: puts a line into the on-screen log. */
extern "C" void seedmtp_ui_note(const char *fmt, ...);
/* Implemented by main.c: records "last step reached" for the on-card run log. */
extern "C" void seedmtp_mark(const char *what);
/* Implemented by main.c: writes a persistent line to /switch/seedmtp-log.txt. */
extern "C" void seedmtp_note(const char *fmt, ...);
/* Implemented by main.c: returns active prod.keys path. */
extern "C" const char *seedmtp_keys_path(void);

static void nand_dbg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void nand_dbg(const char *fmt, ...) {
    char msg[360];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    app_log("[MTP-NAND] %s", msg);
    seedmtp_note("[MTP-NAND] %s", msg);
}

namespace {

    constexpr const char *InboxRoot        = "/switch/seedswap/inbox";
    constexpr const char *InboxConvert     = "/switch/seedswap/inbox/convert";
    constexpr const char *SpoolDir         = "/switch/seedswap/inbox/convert/.spool";
    /* Anything above this is chunked on the card rather than kept in memory. */
    constexpr uint64_t StreamRamLimit      = 320ull << 20;
    constexpr const char *InboxInstallSd   = "/switch/seedswap/inbox/install-sd";
    constexpr const char *InboxInstallNand = "/switch/seedswap/inbox/install-nand";
    constexpr const char *NandTmpDir       = "/switch/seedswap/nand-tmp";
    constexpr const char *NandTmpFile      = "/switch/seedswap/nand-tmp/upload.nup";

    constexpr const char *PrefixConvert     = "seedswap-convert:/";
    constexpr const char *PrefixInstallSd   = "seedswap-installsd:/";
    constexpr const char *PrefixInstallNand = "seedswap-installnand:/";

    /* RAM the streaming source may use: the start of the dump is pinned so the
     * converter can re-read its tables, the tail is a sliding window. */
    constexpr uint64_t StreamPin    = 64ull << 20;
    constexpr uint64_t StreamWindow = 64ull << 20;

    struct StreamJob {
        StreamSrc *src = nullptr;
        StreamSrc *retired = nullptr;
        bool write_error = false;
        bool write_seen = false;
        bool install_sd = false;
        char full[FS_MAX_PATH] = "";
        char name[FS_MAX_PATH] = "";
    };

    StreamJob g_job;
    Mutex g_mutex;
    bool g_ready = false;
    int g_connected = 0;
    int g_busy = 0;
    unsigned g_writes = 0;
    char g_last[FS_MAX_PATH] = "";

    /* Copies of the counters above that the screen thread reads without touching
     * g_mutex, so a stalled USB request can never freeze the interface again. */
    volatile int g_pub_connected = 0;
    volatile int g_pub_busy = 0;
    volatile unsigned g_pub_writes = 0;

    /* Copy progress for a storage that is not streamed into (the "2 安装到SD"
     * one is a plain folder): the PC sets the size, then writes chunk by chunk
     * through FsNative, which counts the bytes here. Plain words on purpose -
     * the screen thread reads them without touching g_mutex. */
    char g_cp_name[FS_MAX_PATH] = "";
    volatile unsigned long long g_cp_done = 0;
    volatile unsigned long long g_cp_total = 0;

    /* g_mutex is not recursive (libnx Mutex = _LOCK_T): this must only be called
     * with the lock already held. Taking it again here is what used to hang the
     * whole app the moment Explorer started a copy. */
    void set_last_locked(const char *path) {
        const char *name = std::strrchr(path, '/');
        name = name ? name + 1 : path;
        std::snprintf(g_last, sizeof(g_last), "%s", name);
    }

    void callbackHandler(const haze::CallbackData *data) {
        mutexLock(&g_mutex);
        switch (data->type) {
            case haze::CallbackType_OpenSession: g_connected = 1; break;
            case haze::CallbackType_CloseSession: g_connected = 0; break;
            case haze::CallbackType_CreateFile: set_last_locked(data->file.filename); break;
            case haze::CallbackType_WriteBegin:
                g_busy++;
                set_last_locked(data->file.filename);
                break;
            case haze::CallbackType_WriteEnd:
                if (g_busy > 0) g_busy--;
                g_writes++;
                set_last_locked(data->file.filename);
                break;
            case haze::CallbackType_ReadBegin: g_busy++; break;
            case haze::CallbackType_ReadEnd:
                if (g_busy > 0) g_busy--;
                break;
            default: break;
        }
        g_pub_connected = g_connected;
        g_pub_busy = g_busy;
        g_pub_writes = g_writes;
        mutexUnlock(&g_mutex);
    }

    /* A name holding Chinese or Japanese characters cannot be shown by any
     * card-side listing - not by this app, not by the file shells, not by the
     * PC's MTP view - while its clusters stay allocated and unusable. So a file
     * arriving with such a name is created under a plain ASCII name instead, and
     * the original name is remembered for the rest of the session so the same
     * copy keeps working: create, open, write and close all land on the ASCII
     * file. */
    struct NameAlias {
        char from[FS_MAX_PATH];
        char to[FS_MAX_PATH];
    };

    static NameAlias s_alias[8];
    static int s_alias_n;

    static const char *alias_lookup(const char *path) {
        for (int i = 0; i < s_alias_n; i++) {
            if (std::strcmp(s_alias[i].from, path) == 0) {
                return s_alias[i].to;
            }
        }
        return nullptr;
    }

    static void alias_store(const char *from, const char *to) {
        if (std::strcmp(from, to) == 0) {
            return;
        }
        if (s_alias_n >= 8) {
            std::memmove(&s_alias[0], &s_alias[1], sizeof(NameAlias) * 7);
            s_alias_n = 7;
        }
        std::snprintf(s_alias[s_alias_n].from, FS_MAX_PATH, "%s", from);
        std::snprintf(s_alias[s_alias_n].to, FS_MAX_PATH, "%s", to);
        s_alias_n++;
    }

    static bool has_wide_char(const char *s) {
        for (const unsigned char *p = (const unsigned char *)s; *p != 0; p++) {
            if (*p >= 0x80) {
                return true;
            }
        }
        return false;
    }

    /* Plain ASCII stand-in for a name: the 16 digit title id when the name
     * carries one, otherwise everything that is not [A-Za-z0-9._-] squeezed into
     * a dash. The extension is kept. */
    static void ascii_basename(const char *in, char *out, size_t n) {
        char ext[8] = "";
        const char *dot = std::strrchr(in, '.');
        if (dot != nullptr && dot[1] != 0 && std::strlen(dot + 1) <= 5) {
            bool ok = true;
            for (const char *p = dot + 1; *p != 0; p++) {
                if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e) {
                    ok = false;
                }
            }
            if (ok) {
                std::snprintf(ext, sizeof(ext), "%s", dot);
            }
        }

        char id[17] = "";
        for (const char *p = in; *p != 0 && id[0] == 0; p++) {
            int k = 0;
            while (k < 16) {
                const char c = p[k];
                const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                if (!hex) {
                    break;
                }
                k++;
            }
            if (k == 16) {
                std::memcpy(id, p, 16);
                id[16] = 0;
            }
        }
        if (id[0] != 0) {
            std::snprintf(out, n, "%s%s", id, ext);
            return;
        }

        const size_t stop = ext[0] != 0 ? (size_t)(dot - in) : std::strlen(in);
        char tmp[112];
        size_t k = 0;
        for (size_t i = 0; i < stop && k + 1 < sizeof(tmp); i++) {
            const unsigned char c = (unsigned char)in[i];
            if (c < 0x80 && (std::isalnum((int)c) != 0 || c == '-' || c == '_' || c == '.')) {
                tmp[k++] = (char)c;
            } else if (k > 0 && tmp[k - 1] != '-') {
                tmp[k++] = '-';
            }
        }
        while (k > 0 && (tmp[k - 1] == '-' || tmp[k - 1] == '.')) {
            tmp[--k] = 0;
        }
        tmp[k] = 0;
        if (k == 0) {
            std::snprintf(out, n, "package%s", ext);
        } else {
            std::snprintf(out, n, "%s%s", tmp, ext);
        }
    }

    /* Writes the ASCII replacement of `full` into `out`; false when the name is
     * already plain ASCII and nothing has to change. */
    static bool widen_to_ascii(const char *full, char *out, size_t n) {
        const char *slash = std::strrchr(full, '/');
        const char *base = slash != nullptr ? slash + 1 : full;
        if (!has_wide_char(base)) {
            return false;
        }
        char safe[128];
        ascii_basename(base, safe, sizeof(safe));
        std::snprintf(out, n, "%.*s%s", (int)(base - full), full, safe);
        return true;
    }

    struct FsNative : haze::FileSystemProxyImpl {
        using File = FsFile;
        using Dir = FsDir;
        using DirEntry = FsDirectoryEntry;

        FsNative() = default;
        FsNative(FsFileSystem *fs, bool own) {
            m_fs = *fs;
            m_own = own;
        }

        virtual ~FsNative() {
            fsFsCommit(&m_fs);
            if (m_own) {
                fsFsClose(&m_fs);
            }
        }

        virtual auto FixPath(const char *path, char *out = nullptr) const -> const char * {
            static char buf[FS_MAX_PATH];
            const auto len = std::strlen(GetName());

            if (!out) {
                out = buf;
            }

            if (len && !strncasecmp(path, GetName(), len)) {
                std::snprintf(out, FS_MAX_PATH, "/%s", path + len);
            } else if (path[0] == '/' || path[0] == '\0') {
                std::snprintf(out, FS_MAX_PATH, "%s", path[0] == '\0' ? "/" : path);
            } else {
                std::snprintf(out, FS_MAX_PATH, "/%s", path);
            }

            const char *alias = alias_lookup(out);
            return alias != nullptr ? alias : out;
        }

        Result GetTotalSpace(const char *path, s64 *out) override {
            return fsFsGetTotalSpace(&m_fs, FixPath(path), out);
        }

        Result GetFreeSpace(const char *path, s64 *out) override {
            return fsFsGetFreeSpace(&m_fs, FixPath(path), out);
        }

        Result GetEntryType(const char *path, haze::FileAttrType *out_entry_type) override {
            FsDirEntryType type;
            R_TRY_MTP(fsFsGetEntryType(&m_fs, FixPath(path), &type));
            *out_entry_type = (type == FsDirEntryType_Dir) ? haze::FileAttrType_DIR : haze::FileAttrType_FILE;
            R_SUCCEED_MTP();
        }

        Result GetEntryAttributes(const char *path, haze::FileAttr *out) override {
            FsDirEntryType type;
            R_TRY_MTP(fsFsGetEntryType(&m_fs, FixPath(path), &type));

            if (type == FsDirEntryType_File) {
                out->type = haze::FileAttrType_FILE;

                FsTimeStampRaw timestamp{};
                if (R_SUCCEEDED(fsFsGetFileTimeStampRaw(&m_fs, FixPath(path), &timestamp)) && timestamp.is_valid) {
                    out->ctime = timestamp.created;
                    out->mtime = timestamp.modified;
                }

                FsFile file;
                R_TRY_MTP(fsFsOpenFile(&m_fs, FixPath(path), FsOpenMode_Read, &file));
                s64 size = 0;
                const auto rc = fsFileGetSize(&file, &size);
                fsFileClose(&file);
                R_TRY_MTP(rc);
                out->size = size;
            } else {
                out->type = haze::FileAttrType_DIR;
            }

            if (IsReadOnly()) {
                out->flag |= haze::FileAttrFlag_READ_ONLY;
            }

            R_SUCCEED_MTP();
        }

        Result CreateFile(const char *path, s64 size) override {
            char real[FS_MAX_PATH];
            std::snprintf(real, sizeof(real), "%s", FixPath(path));

            char safe[FS_MAX_PATH];
            if (widen_to_ascii(real, safe, sizeof(safe))) {
                /* An earlier copy under this very name is likely still there:
                 * unlistable, holding gigabytes no one can reach. Freeing it
                 * first is what gives the space back. */
                if (fsFsDeleteFile(&m_fs, real) == 0) {
                    seedmtp_ui_note("清掉了同名的看不见的旧文件");
                }
                alias_store(real, safe);
                const char *slash = std::strrchr(safe, '/');
                seedmtp_ui_note("名字带日文/中文，改用：%s", slash != nullptr ? slash + 1 : safe);
                std::snprintf(real, sizeof(real), "%s", safe);
            }

            u32 flags = 0;
            const s64 _4_GB = 0x100000000;
            if (size >= _4_GB) {
                flags = FsCreateOption_BigFile;
            }

            const char *slash = std::strrchr(real, '/');
            std::snprintf(g_cp_name, sizeof(g_cp_name), "%s", slash != nullptr ? slash + 1 : real);
            g_cp_total = size > 0 ? (unsigned long long)size : 0;
            g_cp_done = 0;

            return fsFsCreateFile(&m_fs, real, 0, flags);
        }

        Result DeleteFile(const char *path) override {
            return fsFsDeleteFile(&m_fs, FixPath(path));
        }

        Result RenameFile(const char *old_path, const char *new_path) override {
            char temp[FS_MAX_PATH];
            return fsFsRenameFile(&m_fs, FixPath(old_path, temp), FixPath(new_path));
        }

        Result OpenFile(const char *path, haze::FileOpenMode mode, haze::File *out_file) override {
            u32 flags = FsOpenMode_Read;
            if (mode == haze::FileOpenMode_WRITE) {
                flags = FsOpenMode_Write | FsOpenMode_Append;
            }

            auto f = new File();
            const auto rc = fsFsOpenFile(&m_fs, FixPath(path), flags, f);
            if (R_FAILED(rc)) {
                delete f;
                return rc;
            }

            out_file->impl = f;
            R_SUCCEED_MTP();
        }

        Result GetFileSize(haze::File *file, s64 *out_size) override {
            auto f = static_cast<File *>(file->impl);
            return fsFileGetSize(f, out_size);
        }

        Result SetFileSize(haze::File *file, s64 size) override {
            auto f = static_cast<File *>(file->impl);
            if (size > 0) {
                g_cp_total = (unsigned long long)size;
                g_cp_done = 0;
            }
            return fsFileSetSize(f, size);
        }

        Result ReadFile(haze::File *file, s64 off, void *buf, u64 read_size, u64 *out_bytes_read) override {
            auto f = static_cast<File *>(file->impl);
            return fsFileRead(f, off, buf, read_size, FsReadOption_None, out_bytes_read);
        }

        Result WriteFile(haze::File *file, s64 off, const void *buf, u64 write_size) override {
            auto f = static_cast<File *>(file->impl);
            const Result rc = fsFileWrite(f, off, buf, write_size, FsWriteOption_None);
            if (R_SUCCEEDED(rc)) g_cp_done += (unsigned long long)write_size;
            return rc;
        }

        void CloseFile(haze::File *file) override {
            auto f = static_cast<File *>(file->impl);
            if (f) {
                fsFileClose(f);
                delete f;
                file->impl = nullptr;
            }
        }

        Result CreateDirectory(const char *path) override {
            return fsFsCreateDirectory(&m_fs, FixPath(path));
        }

        Result DeleteDirectoryRecursively(const char *path) override {
            return fsFsDeleteDirectoryRecursively(&m_fs, FixPath(path));
        }

        Result RenameDirectory(const char *old_path, const char *new_path) override {
            char temp[FS_MAX_PATH];
            return fsFsRenameDirectory(&m_fs, FixPath(old_path, temp), FixPath(new_path));
        }

        Result OpenDirectory(const char *path, haze::Dir *out_dir) override {
            auto dir = new Dir();
            const auto rc = fsFsOpenDirectory(&m_fs, FixPath(path), FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles | FsDirOpenMode_NoFileSize, dir);
            if (R_FAILED(rc)) {
                delete dir;
                return rc;
            }

            out_dir->impl = dir;
            R_SUCCEED_MTP();
        }

        Result ReadDirectory(haze::Dir *d, s64 *out_total_entries, size_t max_entries, haze::DirEntry *buf) override {
            auto dir = static_cast<Dir *>(d->impl);

            std::vector<FsDirectoryEntry> entries(max_entries);
            R_TRY_MTP(fsDirRead(dir, out_total_entries, entries.size(), entries.data()));

            for (s64 i = 0; i < *out_total_entries; i++) {
                std::strncpy(buf[i].name, entries[i].name, FS_MAX_PATH - 1);
                buf[i].name[FS_MAX_PATH - 1] = '\0';
            }

            R_SUCCEED_MTP();
        }

        Result GetDirectoryEntryCount(haze::Dir *d, s64 *out_count) override {
            auto dir = static_cast<Dir *>(d->impl);
            return fsDirGetEntryCount(dir, out_count);
        }

        void CloseDirectory(haze::Dir *d) override {
            auto dir = static_cast<Dir *>(d->impl);
            if (dir) {
                fsDirClose(dir);
                delete dir;
                d->impl = nullptr;
            }
        }

        FsFileSystem m_fs{};
        bool m_own{true};
    };

    struct FsSdmc final : FsNative {
        FsSdmc() : FsNative(fsdevGetDeviceFileSystem("sdmc"), false) {
        }

        const char *GetName() const override {
            return "";
        }

        const char *GetDisplayName() const override {
            return "microSD 卡 [SD card]";
        }
    };

    struct FsInbox : FsNative {
        FsInbox(const char *prefix, const char *root, const char *display)
            : FsNative(fsdevGetDeviceFileSystem("sdmc"), false), m_prefix(prefix), m_root(root), m_display(display) {
        }

        const char *GetName() const override {
            return m_prefix;
        }

        const char *GetDisplayName() const override {
            return m_display;
        }

        auto FixPath(const char *path, char *out = nullptr) const -> const char * override {
            static char buf[FS_MAX_PATH];
            if (!out) {
                out = buf;
            }

            const auto len = std::strlen(m_prefix);
            const char *rest = path;
            if (len && !strncasecmp(path, m_prefix, len)) {
                rest = path + len;
            }

            if (rest[0] == '/') {
                std::snprintf(out, FS_MAX_PATH, "%s%s", m_root, rest);
            } else if (rest[0] == '\0') {
                std::snprintf(out, FS_MAX_PATH, "%s", m_root);
            } else {
                std::snprintf(out, FS_MAX_PATH, "%s/%s", m_root, rest);
            }

            const char *alias = alias_lookup(out);
            return alias != nullptr ? alias : out;
        }

        const char *m_prefix;
        const char *m_root;
        const char *m_display;
    };


    /* The convert storage: the copied file never touches the card. The card is
     * FAT32, so a multi-gigabyte file cannot even be created there; the image
     * lives in RAM and the converter reads it while it arrives. */
    struct FsStreamInbox final : FsInbox {
        FsStreamInbox(const char *prefix, const char *root, const char *display)
            : FsInbox(prefix, root, display) {
        }

        bool streaming(const char *path) const {
            if (!g_job.src) {
                return false;
            }
            char tmp[FS_MAX_PATH];
            return std::strcmp(FixPath(path, tmp), g_job.full) == 0;
        }

        Result CreateFile(const char *path, s64 size) override {
            seedmtp_mark("mtp:CreateFile 进入");
            seedmtp_ui_note("MTP 新建：%s（%lld 字节）", path, (long long)size);

            char full[FS_MAX_PATH];
            std::snprintf(full, sizeof(full), "%s", FixPath(path));

            /* A name full of Chinese or Japanese characters would leave a file
             * that nothing on the card can list; the same copy under an ASCII
             * name works everywhere, and any leftover from an earlier attempt
             * under that name gives its space back right here. */
            char safe[FS_MAX_PATH];
            if (widen_to_ascii(full, safe, sizeof(safe))) {
                FsFileSystem *fs0 = fsdevGetDeviceFileSystem("sdmc");
                if (fs0 != nullptr && fsFsDeleteFile(fs0, full) == 0) {
                    seedmtp_ui_note("清掉了同名的看不见的旧文件");
                }
                alias_store(full, safe);
                const char *slash0 = std::strrchr(safe, '/');
                seedmtp_ui_note("名字带日文/中文，改用：%s", slash0 != nullptr ? slash0 + 1 : safe);
                std::snprintf(full, sizeof(full), "%s", safe);
            }
            seedmtp_mark("mtp:路径已换算");

            /* Only a .nup streams from the install storage: an .nsp or .xci still
             * has to land on the card whole, because it is unpacked twice. */
            if (std::strstr(full, InboxInstallSd) != nullptr) {
                const char *dot = std::strrchr(full, '.');
                if (dot == nullptr || strcasecmp(dot, ".nup") != 0) return FsInbox::CreateFile(path, size);
            }

            if (seedmtp_nand_busy()) {
                seedmtp_ui_note("内置直装正在进行中，拒绝新的转换任务");
                R_THROW_MTP(MAKERESULT(Module_Libnx, LibnxError_BadInput));
            }

            const uint64_t want = (uint64_t)(size > 0 ? size : 0);

            /* Small packages are held in RAM and converted straight from memory;
             * anything bigger is cut into chunks on the card instead, because a
             * converter that jumps to the end of the file before reading the
             * start cannot be served from a buffer smaller than the file. */
            StreamSrc *s = nullptr;
            if (want != 0 && want <= StreamRamLimit) {
                s = stream_new_pooled(want, StreamPin, StreamWindow);
                if (s == nullptr) s = stream_new(want, 32ull << 20, 16ull << 20);
            }
            if (s == nullptr) {
                s = stream_new_spill(SpoolDir, "job");
                seedmtp_ui_note("这个包用卡上的分块来转：%s", path);
            }
            if (s == nullptr) {
                seedmtp_ui_note("建流失败：内存和卡都用不上");
                seedmtp_mark("mtp:没有内存流，放弃");
                R_THROW_MTP(MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
            }
            seedmtp_mark(stream_is_spill(s) ? "mtp:分块流已建" : "mtp:内存流已建");

            mutexLock(&g_mutex);
            if (g_job.retired) {
                stream_free(g_job.retired);
                g_job.retired = nullptr;
            }
            if (g_job.src) {
                stream_abort(g_job.src);
                g_job.retired = g_job.src;
            }
            g_job.src = s;
            g_job.write_error = false;
            g_job.write_seen = false;
            g_job.install_sd = std::strstr(full, InboxInstallSd) != nullptr;
            std::snprintf(g_job.full, sizeof(g_job.full), "%s", full);
            const char *nm = std::strrchr(full, '/');
            std::snprintf(g_job.name, sizeof(g_job.name), "%s", nm ? nm + 1 : full);
            mutexUnlock(&g_mutex);

            vfs_bind_stream(g_job.full, s);
            seedmtp_mark("mtp:已绑定到转换器");
            seedmtp_ui_note("内存流就绪：%llu MB",
                            (unsigned long long)(stream_pool_size() >> 20));

            /* Windows looks for the object it just created in the folder listing,
             * so reserve the name with an empty placeholder. Its data never goes
             * to the card: every write is taken from RAM, and the size the card
             * would refuse (FAT32 stops at 4 GB) is only ever reported, never
             * allocated. The placeholder is deleted when the job is done. */
            FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
            if (fs != nullptr) {
                seedmtp_mark("mtp:占位-删旧");
                fsFsDeleteFile(fs, full);
                seedmtp_mark("mtp:占位-建新");
                const Result rc = fsFsCreateFile(fs, full, 0, 0);
                seedmtp_ui_note("占位文件：%s（%d）", g_job.name, (int)rc);
            }
            seedmtp_mark("mtp:CreateFile 完成");

            seedmtp_ui_note("电脑要写入：%s（%llu MB）", g_job.name,
                            (unsigned long long)(want >> 20));
            R_SUCCEED_MTP();
        }

        Result GetEntryType(const char *path, haze::FileAttrType *out_entry_type) override {
            if (streaming(path)) {
                *out_entry_type = haze::FileAttrType_FILE;
                R_SUCCEED_MTP();
            }
            return FsInbox::GetEntryType(path, out_entry_type);
        }

        Result GetEntryAttributes(const char *path, haze::FileAttr *out) override {
            if (streaming(path)) {
                seedmtp_mark("mtp:查流属性");
                out->type = haze::FileAttrType_FILE;
                out->size = (s64)stream_size(g_job.src);
                R_SUCCEED_MTP();
            }
            return FsInbox::GetEntryAttributes(path, out);
        }

        Result DeleteFile(const char *path) override {
            seedmtp_ui_note("MTP 删除：%s", path);
            if (streaming(path)) {
                stream_abort(g_job.src);
                R_SUCCEED_MTP();
            }
            return FsInbox::DeleteFile(path);
        }

        Result OpenFile(const char *path, haze::FileOpenMode mode, haze::File *out_file) override {
            seedmtp_ui_note("MTP 打开：%s", path);
            if (streaming(path)) {
                out_file->impl = (void *)1;
                R_SUCCEED_MTP();
            }
            return FsInbox::OpenFile(path, mode, out_file);
        }

        Result GetFileSize(haze::File *file, s64 *out_size) override {
            StreamSrc *s = g_job.src;
            if (s) {
                *out_size = (s64)stream_size(s);
                R_SUCCEED_MTP();
            }
            return FsInbox::GetFileSize(file, out_size);
        }

        Result SetFileSize(haze::File *file, s64 size) override {
            StreamSrc *s = g_job.src;
            if (s) {
                if (stream_is_spill(s)) {
                    /* The package has to sit on the card once, and the converted
                     * copy grows while the read chunks are deleted again; keep a
                     * margin so the last stretch still has room. */
                    const uint64_t need = (uint64_t)size + (384ull << 20);
                    const int64_t free_bytes = vfs_free_space(VFS_SD);
                    seedmtp_mark("mtp:分包转，检查卡上空间");
                    seedmtp_ui_note("电脑说包有 %llu MB，卡上剩 %llu MB，要 %llu MB",
                                    (unsigned long long)((uint64_t)size >> 20),
                                    (unsigned long long)(free_bytes >> 20),
                                    (unsigned long long)(need >> 20));
                    stream_set_size(s, (uint64_t)size);
                    if (free_bytes < need) {
                        seedmtp_ui_note("卡上空间不够放这个包：要 %llu MB，只剩 %llu MB",
                                        (unsigned long long)(need >> 20),
                                        (unsigned long long)(free_bytes >> 20));
                        stream_abort(s);
                    }
                    R_SUCCEED_MTP();
                }
                /* Now that the size is known, take a buffer that holds the whole
                 * package: the converter reads in no fixed order. */
                const int fitted = stream_fit_size(s, (uint64_t)size);
                seedmtp_mark(fitted == 0 ? "mtp:缓冲已按包大小准备" : "mtp:包太大，只能用固定缓冲");
                seedmtp_ui_note("电脑说包有 %llu MB，缓冲 %llu MB", (unsigned long long)((uint64_t)size >> 20),
                                (unsigned long long)(stream_capacity(s) >> 20));
                stream_set_size(s, (uint64_t)size);
                R_SUCCEED_MTP();
            }
            return FsInbox::SetFileSize(file, size);
        }

        Result ReadFile(haze::File *file, s64 off, void *buf, u64 read_size, u64 *out_bytes_read) override {
            seedmtp_ui_note("MTP 读文件：偏移 %lld", (long long)off);
            if (file->impl == (void *)1) {
                *out_bytes_read = 0;
                R_SUCCEED_MTP();
            }
            return FsInbox::ReadFile(file, off, buf, read_size, out_bytes_read);
        }

        Result WriteFile(haze::File *file, s64 off, const void *buf, u64 write_size) override {
            StreamSrc *s = g_job.src;
            if (s) {
                if (!g_job.write_seen) {
                    g_job.write_seen = true;
                    seedmtp_ui_note("MTP 开始收数据");
                    seedmtp_mark("mtp:收到第一块数据");
                }
                if (stream_push(s, (uint64_t)off, buf, (size_t)write_size) != 0) {
                    if (!g_job.write_error) {
                        g_job.write_error = true;
                        seedmtp_ui_note("写入被拒：偏移 %llu MB", (unsigned long long)(off >> 20));
                    }
                    R_THROW_MTP(MAKERESULT(Module_Libnx, LibnxError_BadInput));
                }
                R_SUCCEED_MTP();
            }
            return FsInbox::WriteFile(file, off, buf, write_size);
        }

        void CloseFile(haze::File *file) override {
            StreamSrc *s = g_job.src;
            if (s) {
                seedmtp_mark("mtp:CloseFile 收尾");
                if (stream_size(s) == 0) {
                    stream_set_size(s, stream_written(s));
                }
                stream_finish(s);
                file->impl = nullptr;
                return;
            }
            FsInbox::CloseFile(file);
        }
    };

    void ensure_directory(const char *path) {
        FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
        if (fs == nullptr) {
            return;
        }

        char buf[FS_MAX_PATH];
        std::snprintf(buf, sizeof(buf), "%s", path);

        for (char *p = buf + 1; *p != '\0'; p++) {
            if (*p == '/') {
                *p = '\0';
                fsFsCreateDirectory(fs, buf);
                *p = '/';
            }
        }

        fsFsCreateDirectory(fs, buf);
    }

    haze::FsEntries g_entries;

    /* ---- Direct .nup -> HOME_NAND streaming install (ported from SeedSwap PR 66) ---- */
    int64_t g_nand_free = -1;
    bool g_nand_changed = false;

    bool g_boost_active = false;
    bool g_boost_broken = false;
    u32 g_boost_from = 0;
    AppletOperationMode g_boost_operation = AppletOperationMode_Handheld;

    u32 boost_performance_configuration() {
        u32 configuration = 0;
        appletGetCurrentPerformanceConfiguration(&configuration);
        return configuration;
    }

    bool boost_restored() {
        for (int i = 0; i < 20; i++) {
            if (appletGetOperationMode() != g_boost_operation || boost_performance_configuration() == g_boost_from)
                return true;
            svcSleepThread(5000000);
        }
        return false;
    }

    void cpu_boost_begin() {
        if (g_boost_broken) {
            nand_dbg("cpu_boost skipped (broken)");
            return;
        }
        g_boost_from = boost_performance_configuration();
        g_boost_operation = appletGetOperationMode();
        Result rc = appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
        g_boost_active = R_SUCCEEDED(rc);
        nand_dbg("cpu_boost begin rc=0x%x active=%d from=0x%x op=%d",
                 (unsigned)rc, (int)g_boost_active, g_boost_from, (int)g_boost_operation);
    }

    void cpu_boost_end() {
        if (!g_boost_active) return;
        g_boost_active = false;
        Result rc = appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        if (R_SUCCEEDED(rc) && boost_restored()) return;
        Result cancel_rc = appletCancelCpuBoostMode();
        if (R_SUCCEEDED(cancel_rc) && boost_restored()) return;
        g_boost_broken = true;
        app_log("MTP NAND: CPU boost restore failed config=0x%x before=0x%x normal=0x%x cancel=0x%x",
                boost_performance_configuration(), g_boost_from, rc, cancel_rc);
    }

    struct CpuBoostScope {
        CpuBoostScope() { cpu_boost_begin(); }
        ~CpuBoostScope() { cpu_boost_end(); }
    };

    enum class NandJobState { Idle = 0, Receiving = 1, Converting = 2, Installing = 3, Done = 4, Failed = 5 };
    enum class NandMode { None = 0, Pending = 1, Stream = 2, SdTemp = 3 };
    constexpr size_t NAND_STATUS_FILE_SIZE = 4096;

    struct MemRomfsCtx {
        const uint8_t *hdr;
        uint64_t tail_at;
        const uint8_t *tail;
        size_t tail_size;
        uint64_t total;
    };

    int mem_romfs_read(void *user, uint64_t off, void *buf, size_t n) {
        const MemRomfsCtx *c = static_cast<const MemRomfsCtx *>(user);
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

    struct HeaderReplaceCtx {
        HomePrebuild *pb;
        const uint8_t *new_hdr;
    };

    int header_replace_sink(void *user, uint64_t off, const void *buf, size_t n) {
        HeaderReplaceCtx *c = static_cast<HeaderReplaceCtx *>(user);
        if (off < 0x50) {
            size_t h = (size_t)(0x50 - off);
            if (h > n) h = n;
            if (home_prebuild_write(c->pb, off, c->new_hdr + off, h)) return -1;
            if (n > h && home_prebuild_write(c->pb, off + h, (const uint8_t *)buf + h, n - h)) return -1;
            return 0;
        }
        return home_prebuild_write(c->pb, off, buf, n);
    }

    int prebuild_romfs_sink(void *user, uint64_t off, const void *buf, size_t n) {
        return home_prebuild_write(user, off, buf, n);
    }

    int vfs_read_cb(void *user, uint64_t off, void *buf, size_t n) {
        size_t got = 0;
        return vfs_read(static_cast<VfsFile *>(user), (int64_t)off, buf, n, &got) == 0 && got == n ? 0 : -1;
    }

    uint64_t rd64_le(const uint8_t *p) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
        return v;
    }

    struct MtpNandJob {
        Mutex mutex;
        CondVar prompt_cv;
        NupStream stream;
        Thread thread;
        NandJobState state = NandJobState::Idle;
        NandMode mode = NandMode::None;
        bool thread_active = false, thread_done = false, enabled = false;
        bool prompt_active = false;
        int prompt_choice = 0; /* 0 = pending, 1 = accept, -1 = reject */
        int64_t prompt_sd_free = -1;
        FsFileSystem tmp_sd_fs = {};
        bool tmp_sd_fs_open = false;
        FsFile tmp_fs_file = {};
        bool tmp_fs_file_open = false;
        uint64_t sd_written = 0;
        char detail[400] = "";
        char error[400] = "";
        float fraction = -1.0f;
        double recv_bps = 0.0;
        uint64_t speed_ms = 0, speed_write = 0, start_ms = 0, last_ckpt_ms = 0;
        bool first_write_logged = false;
        ConvertPlan plan;
        ConvertResult result;
        HomePrebuild *prebuild = nullptr;
        bool direct_home = false;
        bool session_file_valid = false;
        char session_file_name[160] = "";
        uint64_t session_file_size = 0;

        void init() {
            mutexInit(&mutex);
            condvarInit(&prompt_cv);
        }

        void cleanup_sd_temp_files() {
            if (tmp_fs_file_open) {
                fsFileClose(&tmp_fs_file);
                tmp_fs_file_open = false;
            }
            if (tmp_sd_fs_open) {
                fsFsDeleteFile(&tmp_sd_fs, NandTmpFile);
                fsFsClose(&tmp_sd_fs);
                tmp_sd_fs_open = false;
            }
            if (vfs_stat(VFS_SD, NandTmpFile, NULL, NULL) == 0) {
                vfs_delete(VFS_SD, NandTmpFile);
                nand_dbg("deleted SD temp .nup: %s", NandTmpFile);
            }
        }

        void drop_prebuild(bool delete_placeholder) {
            if (prebuild) {
                home_prebuild_destroy(prebuild, delete_placeholder);
                prebuild = nullptr;
            }
        }

        int tee_write(uint64_t off, const void *buf, size_t n) {
            if (!prebuild) return direct_home ? -1 : 0;
            if (home_prebuild_write(prebuild, off, buf, n)) {
                if (direct_home) {
                    app_log("MTP NAND: direct HOME write failed: %s", home_prebuild_error(prebuild));
                    return -1;
                }
                app_log("MTP NAND: parallel HOME write failed; continuing with the library copy only");
                drop_prebuild(true);
            }
            return 0;
        }

        static int tee_write_cb(void *user, uint64_t off, const void *buf, size_t n) {
            return static_cast<MtpNandJob *>(user)->tee_write(off, buf, n);
        }

        bool session_file_matches(const std::string &path, uint64_t *size) {
            mutexLock(&mutex);
            bool match = session_file_valid && path == session_file_name;
            if (match && size) *size = session_file_size;
            mutexUnlock(&mutex);
            return match;
        }

        bool busy_locked() const {
            return state == NandJobState::Receiving || state == NandJobState::Converting || state == NandJobState::Installing;
        }

        bool busy_now(char *err, size_t errn) {
            mutexLock(&mutex);
            bool b = busy_locked();
            if (b) snprintf(err, errn, "A .nup is still being installed to internal storage.");
            else if (thread_done) reset_locked();
            mutexUnlock(&mutex);
            return b;
        }

        void join_locked() {
            if (thread_active) {
                threadWaitForExit(&thread);
                threadClose(&thread);
                thread_active = false;
            }
        }

        void reset_locked() {
            join_locked();
            drop_prebuild(true);
            cleanup_sd_temp_files();
            nup_stream_destroy(&stream);
            state = NandJobState::Idle;
            mode = NandMode::None;
            thread_done = false;
            prompt_active = false;
            prompt_choice = 0;
            prompt_sd_free = -1;
            sd_written = 0;
            detail[0] = error[0] = 0;
            fraction = -1.0f;
            recv_bps = 0.0;
            speed_ms = speed_write = start_ms = last_ckpt_ms = 0;
            first_write_logged = false;
            direct_home = false;
            memset(&result, 0, sizeof(result));
        }

        void set_locked(NandJobState s, const char *text) {
            state = s;
            if (text) snprintf(detail, sizeof(detail), "%s", text);
        }

        void fail(const char *text) {
            seedmtp_mark("nand:失败");
            nand_dbg("FAILED: %s (mode=%d stream_err=%s write=%llu/%llu read=%llu)",
                     text ? text : "Unknown error", (int)mode,
                     nup_stream_error(&stream) ? nup_stream_error(&stream) : "<none>",
                     (unsigned long long)(mode == NandMode::SdTemp ? sd_written : stream.write_pos),
                     (unsigned long long)session_file_size,
                     (unsigned long long)stream.read_pos);
            mutexLock(&mutex);
            set_locked(NandJobState::Failed, text);
            snprintf(error, sizeof(error), "%s", text ? text : "Unknown error");
            if (mode == NandMode::Stream) nup_stream_fail(&stream, text);
            cleanup_sd_temp_files();
            prompt_active = false;
            thread_done = true;
            g_nand_changed = true;
            mutexUnlock(&mutex);
        }

        static void worker(void *arg) { static_cast<MtpNandJob *>(arg)->run(); }
        static void worker_sd_temp(void *arg) { static_cast<MtpNandJob *>(arg)->run_from_sd_temp(); }
        static bool progress_fn(float f, const char *t);

        void cleanup_direct_temp() {
            if (!direct_home) return;
            direct_home = false;
            if (!plan.count) return;
            char dir[SS_PATH_MAX + 32];
            snprintf(dir, sizeof(dir), "%s/%016llx", GAMES_DIR, (unsigned long long)plan.programs[0].program_id);
            if (vfs_stat(VFS_SD, dir, NULL, NULL) != 0) return;
            if (vfs_rmtree(VFS_SD, dir) == 0) app_log("MTP NAND: temporary conversion files deleted: %s", dir);
            else app_log("ERROR MTP NAND: temporary conversion files could not be deleted: %s (%s)", dir, vfs_last_error());
        }

        void note_write_locked(uint64_t off, size_t n, uint64_t cur_written, uint64_t total_sz) {
            uint64_t now = plat_ms();
            if (!first_write_logged) {
                first_write_logged = true;
                last_ckpt_ms = now;
                nand_dbg("first WriteFile: off=%llu len=%zu total=%llu",
                         (unsigned long long)off, n, (unsigned long long)total_sz);
            }
            if (!speed_ms) { speed_ms = now; speed_write = cur_written; }
            if (now > speed_ms && now - speed_ms >= 1000) {
                recv_bps = (double)(cur_written - speed_write) * 1000.0 / (double)(now - speed_ms);
                speed_ms = now;
                speed_write = cur_written;
            }
            if (now - last_ckpt_ms >= 5000) {
                last_ckpt_ms = now;
                double pct = total_sz ? (double)cur_written * 100.0 / (double)total_sz : 0.0;
                nand_dbg("recv ckpt: mode=%d state=%d %.1f/%.1f MiB (%.1f%%) %.1f MB/s read=%llu MiB ring=%zu/%u",
                         (int)mode, (int)state, (double)cur_written / 1048576.0, (double)total_sz / 1048576.0,
                         pct, recv_bps / 1048576.0,
                         (unsigned long long)(stream.read_pos >> 20), stream.ring_used, NUP_STREAM_RING_SIZE);
            }
        }

        bool progress(float frac, const char *text) {
            mutexLock(&mutex);
            fraction = frac;
            if (text) snprintf(detail, sizeof(detail), "%s", text);
            bool ok = enabled;
            mutexUnlock(&mutex);
            return ok;
        }

        void run() {
            uint64_t t_run0 = plat_ms();
            seedmtp_mark("nand:worker启动");
            nand_dbg("worker start: file=%s size=%llu", stream.name, (unsigned long long)stream.size);
            CpuBoostScope cpu_boost;
            char why[400] = "";
            Library job_lib = {};
            lib_load(&job_lib);
            nand_dbg("lib_load done: count=%d", job_lib.count);
            seedmtp_mark("nand:nup_open");
            uint64_t t0 = plat_ms();
            Nup *n = nup_open(nup_stream_read, &stream, stream.size, why, sizeof(why));
            if (!n) { lib_free(&job_lib); fail(why); return; }
            int addon_count = nup_addon_count(n);
            nand_dbg("nup_open ok in %llu ms: addons=%d", (unsigned long long)(plat_ms() - t0), addon_count);
            seedmtp_mark("nand:stream_prepare");
            t0 = plat_ms();
            bool prepared = nup_stream_prepare(&stream, n, why, sizeof(why));
            nup_close(n);
            if (!prepared) { lib_free(&job_lib); fail(why[0] ? why : nup_stream_error(&stream)); return; }
            nand_dbg("nup_stream_prepare ok in %llu ms: spans=%zu", (unsigned long long)(plat_ms() - t0), stream.span_count);
            mutexLock(&mutex);
            set_locked(NandJobState::Converting, "Reading the NUP table");
            mutexUnlock(&mutex);
            seedmtp_mark("nand:convert_plan");
            t0 = plat_ms();
            if (!convert_plan_stream(&job_lib, &stream, &plan, why, sizeof(why))) { lib_free(&job_lib); fail(why); return; }
            nand_dbg("convert_plan_stream ok in %llu ms: prog=%016llx name=%s base_v=%u upd_v=%u romfs=%llu code_img=%llu lib=%d",
                     (unsigned long long)(plat_ms() - t0), (unsigned long long)plan.programs[0].program_id,
                     plan.programs[0].name, plan.base_version, plan.update_version,
                     (unsigned long long)plan.programs[0].romfs_size,
                     (unsigned long long)plan.programs[0].code_image_size, plan.programs[0].library);
            const char *block = convert_blocker(&job_lib, &plan, 0, false);
            if (block) { lib_free(&job_lib); fail(block); return; }
            uint64_t app_id = plan.programs[0].program_id & ~0xFFFull;
            int existing = -1;
            if (!home_open(HOME_NAND)) {
                existing = home_record_exists(app_id);
                home_close();
            }
            bool is_ours = home_is_ours(app_id);
            nand_dbg("home check app=%016llx existing=%d is_ours=%d",
                     (unsigned long long)app_id, existing, (int)is_ours);
            if (existing > 0 || is_ours) {
                lib_free(&job_lib);
                snprintf(why, sizeof(why), "%016llX is already on HOME. Remove it there first.", (unsigned long long)app_id);
                fail(why);
                return;
            }
            char no_prebuild_marker[SS_PATH_MAX + 32], keep_library_marker[SS_PATH_MAX + 32];
            snprintf(no_prebuild_marker, sizeof(no_prebuild_marker), "%s/no-home-prebuild", SS_CONFIG);
            snprintf(keep_library_marker, sizeof(keep_library_marker), "%s/keep-nup-library", SS_CONFIG);
            bool prebuild_disabled = vfs_stat(VFS_SD, no_prebuild_marker, NULL, NULL) == 0;
            if (!addon_count && !prebuild_disabled) {
                seedmtp_mark("nand:prebuild_start");
                char pb_err[240] = "";
                size_t code_capacity = stage_image_size((size_t)plan.programs[0].code_image_size);
                prebuild = home_prebuild_start(HOME_NAND, plan.programs[0].program_id, plan.programs[0].romfs_size,
                                               code_capacity, pb_err, sizeof(pb_err));
                if (!prebuild) nand_dbg("prebuild start failed: %s (code_cap=%zu)", pb_err, code_capacity);
                else nand_dbg("prebuild started: code_cap=%zu", code_capacity);
            } else if (addon_count) {
                nand_dbg("prebuild skipped: bundled addons=%d", addon_count);
            } else {
                nand_dbg("prebuild disabled by %s", no_prebuild_marker);
            }
            bool keep_library = vfs_stat(VFS_SD, keep_library_marker, NULL, NULL) == 0;
            char temp_gdir[SS_PATH_MAX + 32];
            snprintf(temp_gdir, sizeof(temp_gdir), "%s/%016llx", GAMES_DIR,
                     (unsigned long long)plan.programs[0].program_id);
            bool temp_gdir_exists = vfs_stat(VFS_SD, temp_gdir, NULL, NULL) == 0;
            direct_home = prebuild && !addon_count && plan.programs[0].library < 0 && !temp_gdir_exists && !keep_library;
            nand_dbg("direct_home=%d (prebuild=%d addons=%d lib=%d temp_dir=%d keep_lib=%d)",
                     (int)direct_home, (int)(prebuild != nullptr), addon_count, plan.programs[0].library,
                     (int)temp_gdir_exists, (int)keep_library);
            NupWriteFn tee = prebuild ? tee_write_cb : NULL;
            const char *keys_path = seedmtp_keys_path();
            nand_dbg("keys_path=%s", keys_path && keys_path[0] ? keys_path : "<empty>");
            seedmtp_mark("nand:convert_run");
            t0 = plat_ms();
            if (!convert_run_stream(&job_lib, &plan, 0, false, keys_path, &stream, tee, this, direct_home,
                                    progress_fn, &result, why, sizeof(why))) {
                drop_prebuild(true);
                cleanup_direct_temp();
                lib_free(&job_lib);
                fail(nup_stream_error(&stream) ? nup_stream_error(&stream) : why);
                return;
            }
            nand_dbg("convert_run_stream ok in %llu ms: romfs=%llu fixes=%d warn=%s",
                     (unsigned long long)(plat_ms() - t0), (unsigned long long)result.romfs_size,
                     result.fixes_applied, result.warnings[0] ? result.warnings : "<none>");
            if (prebuild) {
                seedmtp_mark("nand:prebuild_finish");
                t0 = plat_ms();
                char pb_err[240] = "";
                if (!home_prebuild_finish_data(prebuild, pb_err, sizeof(pb_err))) {
                    if (direct_home) {
                        nand_dbg("direct prebuild finish failed in %llu ms: %s",
                                 (unsigned long long)(plat_ms() - t0), pb_err);
                        drop_prebuild(true);
                        cleanup_direct_temp();
                        lib_free(&job_lib);
                        fail(pb_err);
                        return;
                    }
                    nand_dbg("parallel prebuild finish failed (%s); falling back to library copy", pb_err);
                    drop_prebuild(true);
                } else {
                    nand_dbg("home_prebuild_finish_data ok in %llu ms", (unsigned long long)(plat_ms() - t0));
                }
            }
            mutexLock(&mutex);
            set_locked(NandJobState::Installing, "Building the HOME package");
            mutexUnlock(&mutex);
            finish_home(&job_lib, keys_path, t_run0);
            lib_free(&job_lib);
        }

        void game_files(const Library *L, uint64_t program, char *exefs, size_t en, char *romfs, size_t rn) {
            const Game *match = NULL;
            for (int i = 0; i < L->count; i++) {
                const Game *g = &L->games[i];
                if (!g->builtin && g->title_id == program) { match = g; break; }
            }
            if (match && match->host >= 0 && match->host < L->hs.count) {
                const Host *h = &L->hs.list[match->host];
                snprintf(exefs, en, "%s/exefs.nsp", h->dir);
                snprintf(romfs, rn, "%s/romfs.bin", h->dir);
                return;
            }
            if (match) {
                snprintf(exefs, en, "%s/%s/exefs.nsp", GAMES_DIR, match->id);
                snprintf(romfs, rn, "%s/%s/romfs.bin", GAMES_DIR, match->id);
            } else {
                snprintf(exefs, en, "%s/%016llx/exefs.nsp", GAMES_DIR, (unsigned long long)program);
                snprintf(romfs, rn, "%s/%016llx/romfs.bin", GAMES_DIR, (unsigned long long)program);
            }
        }

        void finish_home(const Library *L, const char *keys_path, uint64_t t_run0) {
            char why[400] = "";
            uint64_t program = plan.programs[0].program_id;
            uint64_t app = program & ~0xFFFull;
            int existing = -1;
            if (!home_open(HOME_NAND)) {
                existing = home_record_exists(app);
                home_close();
            }
            if (existing > 0 || home_is_ours(app)) {
                snprintf(why, sizeof(why), "%016llX is already on HOME. Remove it there first.", (unsigned long long)app);
                drop_prebuild(true);
                cleanup_direct_temp();
                fail(why);
                return;
            }
            char exefs[SS_PATH_MAX + 80], romfs[SS_PATH_MAX + 80];
            game_files(L, program, exefs, sizeof(exefs), romfs, sizeof(romfs));
            NupHomeStyle style = {};
            style.name = result.name[0] ? result.name : plan.programs[0].name;
            style.lookup_id = app;
            uint8_t *icon = NULL;
            size_t icon_n = 0;
            Nup *meta = nup_open(nup_stream_read, &stream, stream.size, why, sizeof(why));
            bool has_icon = meta && nup_icon(meta, &icon, &icon_n);
            if (meta) nup_close(meta);
            nand_dbg("finish_home: exefs=%s romfs=%s icon=%d (%zu B)",
                     exefs, romfs, (int)has_icon, icon_n);
            style.icon = icon;
            style.icon_size = icon_n;
            if (prebuild) style.program_content_id = home_prebuild_content_id(prebuild);
            char stub[96];
            seedmtp_mark("nand:nupkg_build");
            uint64_t t0 = plat_ms();
            bool stub_ok = nupkg_build_reader(nup_stream_read, &stream, stream.size, stream.name, &style, stub, sizeof(stub),
                                              progress_fn, why, sizeof(why));
            free(icon);
            if (!stub_ok) {
                drop_prebuild(true);
                cleanup_direct_temp();
                fail(why);
                return;
            }
            nand_dbg("nupkg_build_reader ok in %llu ms: stub=%s", (unsigned long long)(plat_ms() - t0), stub);
            HomeTarget target = {};
            target.where = HOME_NAND;
            target.files = HOME_FILES_LIBRARY;
            target.stub_package = false;
            if (prebuild && !direct_home) {
                VfsFile *rf = vfs_open(VFS_SD, romfs, false);
                int64_t actual = rf ? vfs_size(rf) : -1;
                if (rf) vfs_close(rf);
                if (actual < 0 || (uint64_t)actual != home_prebuild_romfs_size(prebuild)) {
                    nand_dbg("parallel HOME write size mismatch (%lld/%llu); using library copy",
                             (long long)actual, (unsigned long long)home_prebuild_romfs_size(prebuild));
                    drop_prebuild(true);
                }
            }
            target.exefs = exefs;
            target.romfs = romfs;
            target.prebuild = prebuild;
            HomeInstall installed;
            seedmtp_mark("nand:home_install");
            t0 = plat_ms();
            bool installed_ok = home_install(stub, NULL, keys_path, &target, NULL, 0,
                                             progress_fn, &installed, why, sizeof(why));
            drop_prebuild(true);
            cleanup_direct_temp();
            if (!installed_ok) {
                fail(why);
                return;
            }
            int64_t free_bytes = -1;
            char nand_err[200];
            if (home_where_ready(HOME_NAND, &free_bytes, nand_err, sizeof(nand_err))) g_nand_free = free_bytes;
            uint64_t total_ms = plat_ms() - t_run0;
            double avg_mbps = total_ms ? (double)stream.size / 1048576.0 * 1000.0 / (double)total_ms : 0.0;
            mutexLock(&mutex);
            set_locked(NandJobState::Done, "Installed");
            thread_done = true;
            g_nand_changed = true;
            mutexUnlock(&mutex);
            seedmtp_mark("nand:完成");
            nand_dbg("DONE app=%016llx home_install=%llu ms total=%llu ms (%.1f MB/s) nand_free=%lld MiB",
                     (unsigned long long)app, (unsigned long long)(plat_ms() - t0),
                     (unsigned long long)total_ms, avg_mbps, (long long)(g_nand_free >> 20));
        }

        bool begin(const char *path, uint64_t size, char *err, size_t errn) {
            mutexLock(&mutex);
            if (thread_done) reset_locked();
            if (busy_locked()) {
                snprintf(err, errn, "Another NUP is still being received or installed.");
                mutexUnlock(&mutex);
                return false;
            }
            reset_locked();
            enabled = true;
            start_ms = plat_ms();
            int64_t free_bytes = -1;
            if (!home_where_ready(HOME_NAND, &free_bytes, err, errn)) {
                mutexUnlock(&mutex);
                return false;
            }
            g_nand_free = free_bytes;
            mode = NandMode::Pending;
            snprintf(session_file_name, sizeof(session_file_name), "%s", path);
            session_file_size = size;
            session_file_valid = true;
            set_locked(NandJobState::Receiving, "Waiting for NUP header");
            nand_dbg("begin ok (pending header): file=%s size=%llu nand_free=%lld MiB",
                     path, (unsigned long long)size, (long long)(g_nand_free >> 20));
            mutexUnlock(&mutex);
            return true;
        }

        int handle_write(uint64_t off, const void *buf, size_t n) {
            mutexLock(&mutex);
            if (mode == NandMode::Pending) {
                if (off != 0 || n < 0x80) {
                    mutexUnlock(&mutex);
                    fail("The .nup header did not arrive at offset 0.");
                    return -1;
                }
                const uint8_t *h = static_cast<const uint8_t *>(buf);
                if (!nup_is_header(h, 0x80)) {
                    mutexUnlock(&mutex);
                    fail("This is not a valid .nup file.");
                    return -1;
                }
                uint64_t toc_off = rd64_le(h + 8);
                if (toc_off == 0x80) {
                    nand_dbg("header ok: toc_off=0x80 -> single-pass Stream mode");
                    nup_stream_init(&stream, session_file_name, session_file_size);
                    if (!stream.ring) {
                        mutexUnlock(&mutex);
                        fail("Not enough memory for the stream buffer.");
                        return -1;
                    }
                    mode = NandMode::Stream;
                    set_locked(NandJobState::Receiving, "Receiving the .nup");
                    Result rc = threadCreate(&thread, worker, this, NULL, 0x80000, 0x2c, -2);
                    if (R_FAILED(rc) || R_FAILED(threadStart(&thread))) {
                        char e[128];
                        snprintf(e, sizeof(e), "The install worker could not be started (0x%x).", rc);
                        mutexUnlock(&mutex);
                        fail(e);
                        return -1;
                    }
                    thread_active = true;
                } else {
                    nand_dbg("header ok: toc_off=%llu (not 0x80) -> checking SD space for temp fallback",
                             (unsigned long long)toc_off);
                    int64_t sd_free = vfs_free_space(VFS_SD);
                    uint64_t need = session_file_size + (192ull << 20);
                    if (sd_free >= 0 && (uint64_t)sd_free < need) {
                        char e[300];
                        snprintf(e, sizeof(e),
                                 "该 .nup 的文件表在末尾，需临时借用 SD 卡 %.1f GB（安装完自动删除），但 SD 卡仅剩 %.1f GB。",
                                 (double)need / 1e9, (double)sd_free / 1e9);
                        mutexUnlock(&mutex);
                        fail(e);
                        return -1;
                    }
                    prompt_sd_free = sd_free;
                    prompt_choice = 0;
                    prompt_active = true;
                    set_locked(NandJobState::Receiving, "等待确认借用 SD 卡中转");
                    nand_dbg("waiting for user confirmation (sd_free=%lld MiB, need=%llu MiB)",
                             (long long)(sd_free >> 20), (unsigned long long)(need >> 20));
                    while (prompt_choice == 0 && enabled) condvarWait(&prompt_cv, &mutex);
                    prompt_active = false;
                    int choice = prompt_choice;
                    if (!enabled || choice != 1) {
                        mutexUnlock(&mutex);
                        fail("已取消借用 SD 卡直装。");
                        return -1;
                    }
                    nand_dbg("user confirmed SD-temp fallback; creating %s", NandTmpFile);
                    mkdirs(VFS_SD, NandTmpDir);
                    vfs_delete(VFS_SD, NandTmpFile);
                    Result rc = fsOpenSdCardFileSystem(&tmp_sd_fs);
                    if (R_SUCCEEDED(rc)) tmp_sd_fs_open = true;
                    const u32 flags = session_file_size >= 0x100000000ull ? FsCreateOption_BigFile : 0;
                    if (R_SUCCEEDED(rc)) {
                        fsFsDeleteFile(&tmp_sd_fs, NandTmpFile);
                        rc = fsFsCreateFile(&tmp_sd_fs, NandTmpFile, 0, flags);
                    }
                    if (R_SUCCEEDED(rc)) {
                        rc = fsFsOpenFile(&tmp_sd_fs, NandTmpFile, FsOpenMode_Write | FsOpenMode_Append, &tmp_fs_file);
                        if (R_SUCCEEDED(rc)) tmp_fs_file_open = true;
                    }
                    if (R_SUCCEEDED(rc)) {
                        rc = fsFileSetSize(&tmp_fs_file, (s64)session_file_size);
                    }
                    if (R_FAILED(rc)) {
                        char e[240];
                        snprintf(e, sizeof(e), "SD 临时文件创建失败 (0x%x)", rc);
                        cleanup_sd_temp_files();
                        mutexUnlock(&mutex);
                        fail(e);
                        return -1;
                    }
                    mode = NandMode::SdTemp;
                    sd_written = 0;
                    start_ms = plat_ms();
                    speed_ms = 0;
                    speed_write = 0;
                    nand_dbg("SD-temp file ready: %s (%llu bytes, flags=0x%x)",
                             NandTmpFile, (unsigned long long)session_file_size, flags);
                    set_locked(NandJobState::Receiving, "正在接收至 SD 临时区（随后直装机身）");
                }
            }

            if (mode == NandMode::Stream) {
                note_write_locked(off, n, stream.write_pos, stream.size);
                mutexUnlock(&mutex);
                return nup_stream_write(&stream, off, buf, n);
            }
            if (mode == NandMode::SdTemp) {
                bool open = tmp_fs_file_open;
                uint64_t cur = sd_written;
                uint64_t total_sz = session_file_size;
                note_write_locked(off, n, cur, total_sz);
                mutexUnlock(&mutex);
                if (!open) {
                    fail("SD temp file is not open");
                    return -1;
                }
                Result rc = fsFileWrite(&tmp_fs_file, (s64)off, buf, (u64)n, FsWriteOption_None);
                if (R_FAILED(rc)) {
                    char e[160];
                    snprintf(e, sizeof(e), "SD 临时文件写入失败 (0x%x)", rc);
                    fail(e);
                    return -1;
                }
                mutexLock(&mutex);
                if (off + n > sd_written) sd_written = off + n;
                mutexUnlock(&mutex);
                return 0;
            }
            mutexUnlock(&mutex);
            return -1;
        }

        void handle_close() {
            mutexLock(&mutex);
            NandMode m = mode;
            if (m == NandMode::Stream) {
                uint64_t wp = stream.write_pos, sz = stream.size;
                uint64_t ms = start_ms ? plat_ms() - start_ms : 0;
                mutexUnlock(&mutex);
                double mbps = ms ? (double)wp / 1048576.0 * 1000.0 / (double)ms : 0.0;
                nand_dbg("CloseFile (Stream): write=%llu/%llu in %llu ms (avg %.1f MB/s)",
                         (unsigned long long)wp, (unsigned long long)sz, (unsigned long long)ms, mbps);
                nup_stream_finish(&stream);
                return;
            }
            if (m == NandMode::SdTemp) {
                FsFile tf = tmp_fs_file;
                bool tf_open = tmp_fs_file_open;
                FsFileSystem sdfs = tmp_sd_fs;
                bool sdfs_open = tmp_sd_fs_open;
                uint64_t got = sd_written, sz = session_file_size;
                uint64_t ms = start_ms ? plat_ms() - start_ms : 0;
                tmp_fs_file_open = false;
                tmp_sd_fs_open = false;
                tmp_fs_file = {};
                tmp_sd_fs = {};
                mutexUnlock(&mutex);
                bool flush_ok = tf_open && R_SUCCEEDED(fsFileFlush(&tf));
                if (tf_open) fsFileClose(&tf);
                if (sdfs_open) fsFsClose(&sdfs);
                bool ok = tf_open && flush_ok && got == sz;
                double mbps = ms ? (double)got / 1048576.0 * 1000.0 / (double)ms : 0.0;
                nand_dbg("CloseFile (SdTemp): write=%llu/%llu in %llu ms (avg %.1f MB/s) ok=%d",
                         (unsigned long long)got, (unsigned long long)sz, (unsigned long long)ms, mbps, (int)ok);
                if (!ok) {
                    fail("The .nup upload to SD temp storage did not complete.");
                    return;
                }
                mutexLock(&mutex);
                set_locked(NandJobState::Converting, "正在解析并准备直装机身");
                Result rc = threadCreate(&thread, worker_sd_temp, this, NULL, 0x80000, 0x2c, -2);
                if (R_FAILED(rc) || R_FAILED(threadStart(&thread))) {
                    char e[128];
                    snprintf(e, sizeof(e), "The SD-temp install worker could not be started (0x%x).", rc);
                    mutexUnlock(&mutex);
                    fail(e);
                    return;
                }
                thread_active = true;
                mutexUnlock(&mutex);
                return;
            }
            mutexUnlock(&mutex);
        }

        void run_from_sd_temp() {
            uint64_t t_run0 = plat_ms();
            seedmtp_mark("nand:sdtemp启动");
            nand_dbg("sdtemp worker start: file=%s size=%llu", NandTmpFile, (unsigned long long)session_file_size);
            CpuBoostScope cpu_boost;
            char why[400] = "";
            Library job_lib = {};
            lib_load(&job_lib);
            const char *keys_path = seedmtp_keys_path();

            if (!convert_plan(&job_lib, NandTmpFile, NULL, keys_path, &plan, why, sizeof(why))) {
                lib_free(&job_lib);
                fail(why);
                return;
            }
            uint64_t app_id = plan.programs[0].program_id & ~0xFFFull;
            int existing = -1;
            if (!home_open(HOME_NAND)) {
                existing = home_record_exists(app_id);
                home_close();
            }
            if (existing > 0 || home_is_ours(app_id)) {
                lib_free(&job_lib);
                snprintf(why, sizeof(why), "%016llX is already on HOME. Remove it there first.", (unsigned long long)app_id);
                fail(why);
                return;
            }

            char gdir[SS_PATH_MAX + 32], exefs[SS_PATH_MAX + 64], romfs_unused[SS_PATH_MAX + 64];
            snprintf(gdir, sizeof(gdir), "%s/%016llx", GAMES_DIR, (unsigned long long)plan.programs[0].program_id);
            bool gdir_existed = vfs_stat(VFS_SD, gdir, NULL, NULL) == 0;
            snprintf(exefs, sizeof(exefs), "%s/exefs.nsp", gdir);
            snprintf(romfs_unused, sizeof(romfs_unused), "%s/romfs.bin", gdir);

            auto cleanup_temp = [&]() {
                drop_prebuild(true);
                cleanup_sd_temp_files();
                if (!gdir_existed && vfs_stat(VFS_SD, gdir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, gdir);
            };

            seedmtp_mark("nand:sdtemp_exefs");
            if (!convert_run_exefs_only(&job_lib, &plan, 0, false, keys_path, progress_fn, &result, why, sizeof(why))) {
                cleanup_temp();
                lib_free(&job_lib);
                fail(why);
                return;
            }

            VfsFile *nf = vfs_open(VFS_SD, NandTmpFile, false);
            Nup *nup = nf ? nup_open(vfs_read_cb, nf, (uint64_t)vfs_size(nf), why, sizeof(why)) : NULL;
            if (!nup) {
                if (nf) vfs_close(nf);
                cleanup_temp();
                lib_free(&job_lib);
                fail(why[0] ? why : "Could not open temporary .nup.");
                return;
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
            RomfsPlan rplan = {0};

            auto cleanup_dlc_mem = [&]() {
                romfs_plan_free(&rplan);
                free(base_tail);
                free(aoc_files);
                free(addon_idx);
                free(addon_t);
            };

            if (addon_count > 0) {
                addon_t = (const NupTitle **)calloc((size_t)addon_count, sizeof(*addon_t));
                addon_idx = (int *)calloc((size_t)addon_count, sizeof(*addon_idx));
                aoc_files = (RomfsNewFile *)calloc((size_t)addon_count, sizeof(*aoc_files));
                if (!addon_t || !addon_idx || !aoc_files) {
                    cleanup_dlc_mem();
                    nup_close(nup);
                    vfs_close(nf);
                    cleanup_temp();
                    lib_free(&job_lib);
                    fail("Not enough memory for bundled add-on plan.");
                    return;
                }
                char (*aoc_names)[16] = (char (*)[16])calloc((size_t)addon_count, 16);
                if (!aoc_names) {
                    cleanup_dlc_mem();
                    nup_close(nup);
                    vfs_close(nf);
                    cleanup_temp();
                    lib_free(&job_lib);
                    fail("Not enough memory for bundled add-on names.");
                    return;
                }
                for (int i = 0; i < addon_count; i++) {
                    const NupTitle *at = nup_addon(nup, i);
                    uint64_t application = at ? (at->title_id & ~0xFFFull) - 0x1000 : 0;
                    int idx = at ? (int)((int64_t)at->title_id - (int64_t)(application + 0x1000)) : -1;
                    uint64_t asz = 0;
                    if (!at || !dlc_for_game(application, plan.programs[0].program_id) || idx < 0 || idx > AOC_MAX_INDEX ||
                        !nup_romfs_size(nup, at, &asz, why, sizeof(why))) {
                        free(aoc_names);
                        cleanup_dlc_mem();
                        nup_close(nup);
                        vfs_close(nf);
                        cleanup_temp();
                        lib_free(&job_lib);
                        fail(why[0] ? why : "Bundled add-on in .nup is invalid.");
                        return;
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
                if (!dlc_patch_exefs_only(exefs, addon_idx, addon_count, progress_fn, why, sizeof(why)) ||
                    !nup_romfs_meta(nup, nt, base_hdr, &base_tail_at, &base_tail, &base_tail_size, &base_total, why, sizeof(why))) {
                    free(aoc_names);
                    cleanup_dlc_mem();
                    nup_close(nup);
                    vfs_close(nf);
                    cleanup_temp();
                    lib_free(&job_lib);
                    fail(why);
                    return;
                }
                MemRomfsCtx mctx = {base_hdr, base_tail_at, base_tail, base_tail_size, base_total};
                uint64_t append_at = (base_total + 15) & ~15ull;
                if (!romfs_plan(mem_romfs_read, &mctx, base_hdr, append_at, AOC_DIRECTORY, aoc_files, addon_count,
                                &rplan, why, sizeof(why))) {
                    free(aoc_names);
                    cleanup_dlc_mem();
                    nup_close(nup);
                    vfs_close(nf);
                    cleanup_temp();
                    lib_free(&job_lib);
                    fail(why);
                    return;
                }
                free(aoc_names);
                final_romfs_size = rplan.new_size;
                nand_dbg("sdtemp DLC plan ok: addons=%d base=%llu final_romfs=%llu",
                         addon_count, (unsigned long long)base_total, (unsigned long long)final_romfs_size);
            }

            int64_t exefs_sz = 0;
            if (vfs_stat(VFS_SD, exefs, NULL, &exefs_sz) != 0 || exefs_sz <= 0) {
                cleanup_dlc_mem();
                nup_close(nup);
                vfs_close(nf);
                cleanup_temp();
                lib_free(&job_lib);
                fail("Temporary exefs.nsp could not be read.");
                return;
            }

            char pb_err[240] = "";
            prebuild = home_prebuild_start(HOME_NAND, plan.programs[0].program_id, final_romfs_size,
                                           (uint64_t)exefs_sz, pb_err, sizeof(pb_err));
            if (!prebuild) {
                cleanup_dlc_mem();
                nup_close(nup);
                vfs_close(nf);
                cleanup_temp();
                lib_free(&job_lib);
                fail(pb_err);
                return;
            }

            mutexLock(&mutex);
            set_locked(NandJobState::Installing, "正在直装游戏数据至机身内存");
            mutexUnlock(&mutex);
            seedmtp_mark("nand:sdtemp_write");

            auto copy_cb = [](void *, uint64_t done, uint64_t total) -> bool {
                char txt[128];
                snprintf(txt, sizeof(txt), "直装至机身内存 (%.2f / %.2f GB)", (double)done / 1e9, (double)total / 1e9);
                return progress_fn(total ? (float)((double)done / (double)total) * 0.85f : -1.0f, txt);
            };

            uint8_t sha[32];
            bool wrote = false;
            if (addon_count == 0) {
                wrote = nup_romfs_write(nup, nt, prebuild_romfs_sink, prebuild, 0, sha, copy_cb, NULL, why, sizeof(why));
            } else {
                HeaderReplaceCtx hctx = {prebuild, rplan.new_header};
                wrote = nup_romfs_write(nup, nt, header_replace_sink, &hctx, 0, sha, copy_cb, NULL, why, sizeof(why));
                for (int i = 0; wrote && i < addon_count; i++) {
                    wrote = nup_romfs_write(nup, addon_t[i], prebuild_romfs_sink, prebuild, rplan.file_offset[i],
                                            sha, copy_cb, NULL, why, sizeof(why));
                }
                if (wrote && home_prebuild_write(prebuild, rplan.tail_at, rplan.tail, rplan.tail_size)) {
                    snprintf(why, sizeof(why), "%s", home_prebuild_error(prebuild));
                    wrote = false;
                }
            }
            cleanup_dlc_mem();
            if (!wrote || !home_prebuild_finish_data(prebuild, why, sizeof(why))) {
                nup_close(nup);
                vfs_close(nf);
                cleanup_temp();
                lib_free(&job_lib);
                fail(why);
                return;
            }

            uint8_t *icon = NULL;
            size_t icon_n = 0;
            bool has_icon = nup_icon(nup, &icon, &icon_n);
            nup_close(nup);
            vfs_close(nf);
            nf = NULL;

            NupHomeStyle style = {};
            style.name = result.name[0] ? result.name : plan.programs[0].name;
            style.lookup_id = app_id;
            style.icon = has_icon ? icon : NULL;
            style.icon_size = has_icon ? icon_n : 0;
            style.program_content_id = home_prebuild_content_id(prebuild);

            char stub[96] = "";
            seedmtp_mark("nand:sdtemp_nupkg");
            bool stub_ok = nupkg_build(NandTmpFile, &style, stub, sizeof(stub), progress_fn, why, sizeof(why));
            free(icon);
            cleanup_sd_temp_files(); /* Temp .nup no longer needed; free space before home_install */
            if (!stub_ok) {
                cleanup_temp();
                lib_free(&job_lib);
                fail(why);
                return;
            }

            HomeTarget target = {};
            target.where = HOME_NAND;
            target.files = HOME_FILES_LIBRARY;
            target.stub_package = false;
            target.exefs = exefs;
            target.romfs = romfs_unused;
            target.prebuild = prebuild;
            HomeInstall installed;
            seedmtp_mark("nand:sdtemp_install");
            bool installed_ok = home_install(stub, NULL, keys_path, &target, NULL, 0,
                                             progress_fn, &installed, why, sizeof(why));
            cleanup_temp();
            lib_free(&job_lib);
            if (!installed_ok) {
                fail(why);
                return;
            }

            int64_t free_bytes = -1;
            char nand_err[200];
            if (home_where_ready(HOME_NAND, &free_bytes, nand_err, sizeof(nand_err))) g_nand_free = free_bytes;
            uint64_t total_ms = plat_ms() - t_run0;
            mutexLock(&mutex);
            set_locked(NandJobState::Done, "Installed");
            thread_done = true;
            g_nand_changed = true;
            mutexUnlock(&mutex);
            seedmtp_mark("nand:完成");
            nand_dbg("SD-TEMP DONE app=%016llx total=%llu ms nand_free=%lld MiB",
                     (unsigned long long)app_id, (unsigned long long)total_ms, (long long)(g_nand_free >> 20));
        }

        void cancel() {
            mutexLock(&mutex);
            nand_dbg("cancel requested: mode=%d state=%d write=%llu/%llu read=%llu",
                     (int)mode, (int)state,
                     (unsigned long long)(mode == NandMode::SdTemp ? sd_written : stream.write_pos),
                     (unsigned long long)session_file_size,
                     (unsigned long long)stream.read_pos);
            enabled = false;
            prompt_choice = -1;
            condvarWakeAll(&prompt_cv);
            if (mode == NandMode::Stream) nup_stream_fail(&stream, "Stopped by the user.");
            session_file_valid = false;
            mutexUnlock(&mutex);
            join_locked();
            mutexLock(&mutex);
            cleanup_sd_temp_files();
            mutexUnlock(&mutex);
        }

        std::string status() {
            mutexLock(&mutex);
            char text[900];
            if (state == NandJobState::Idle) {
                snprintf(text, sizeof(text), "Waiting for a .nup.\n");
            } else if (state == NandJobState::Failed) {
                snprintf(text, sizeof(text), "%s\nNot installed: %s\n", stream.name, error);
            } else if (state == NandJobState::Done) {
                snprintf(text, sizeof(text), "%s\nInstalled on HOME (system memory).\n", stream.name);
            } else {
                snprintf(text, sizeof(text), "%s\n%s\nReceived %.2f of %.2f GB, %.1f MB/s\n%s%.0f%%\n", stream.name,
                         detail, (double)stream.write_pos / 1e9, (double)stream.size / 1e9, recv_bps / 1048576.0,
                         state == NandJobState::Receiving ? "" : "Installing: ", fraction < 0 ? 0.0 : fraction * 100.0);
            }
            std::string out = text;
            mutexUnlock(&mutex);
            return out;
        }
    };

    MtpNandJob g_nand_job;

    bool MtpNandJob::progress_fn(float f, const char *t) { return g_nand_job.progress(f, t); }

    bool ends_nup(const std::string &name) {
        return name.size() >= 4 && !strcasecmp(name.c_str() + name.size() - 4, ".nup");
    }

    struct NandVirtualFile {
        bool status = false;
        std::string snapshot;
    };

    struct NandVirtualDir {
        std::vector<std::string> names;
        size_t pos = 0;
    };

    class FsNupHomeNand final : public haze::FileSystemProxyImpl {
    public:
        std::string path_of(const char *path) const {
            std::string p = path && *path ? path : "/";
            const char *root = GetName();
            size_t n = strlen(root);
            if (p == root) return "/";
            if (p.size() > n + 1 && !strncasecmp(p.c_str(), root, n) && p[n] == '/') return p.substr(n + 1);
            if (p.size() > 1 && p[0] == '/') return p.substr(1);
            return p;
        }

        const char *GetName() const override { return "安装至内置 [install-nand]"; }
        const char *GetDisplayName() const override { return GetName(); }

        Result GetTotalSpace(const char *, s64 *out) override { return GetFreeSpace(nullptr, out); }
        Result GetFreeSpace(const char *, s64 *out) override {
            mutexLock(&g_nand_job.mutex);
            bool busy = g_nand_job.busy_locked();
            mutexUnlock(&g_nand_job.mutex);
            if (!busy) {
                char err[200];
                int64_t free_bytes = -1;
                if (home_where_ready(HOME_NAND, &free_bytes, err, sizeof(err))) g_nand_free = free_bytes;
            }
            *out = g_nand_free;
            return 0;
        }

        Result GetEntryType(const char *path, haze::FileAttrType *out) override {
            std::string p = path_of(path);
            if (p == "/" || p.empty()) { *out = haze::FileAttrType_DIR; return 0; }
            if (p == "_status.txt") { *out = haze::FileAttrType_FILE; return 0; }
            if (g_nand_job.session_file_matches(p, nullptr)) { *out = haze::FileAttrType_FILE; return 0; }
            return ams::fs::ResultPathNotFound::Value;
        }

        Result GetEntryAttributes(const char *path, haze::FileAttr *out) override {
            std::string p = path_of(path);
            uint64_t stream_size = 0;
            if (p == "/" || p.empty()) {
                out->type = haze::FileAttrType_DIR;
                return 0;
            }
            if (p == "_status.txt") {
                out->type = haze::FileAttrType_FILE;
                out->size = NAND_STATUS_FILE_SIZE;
                out->ctime = out->mtime = (uint64_t)time(nullptr);
                return 0;
            }
            if (g_nand_job.session_file_matches(p, &stream_size)) {
                out->type = haze::FileAttrType_FILE;
                out->size = stream_size;
                out->ctime = out->mtime = (uint64_t)time(nullptr);
                return 0;
            }
            return ams::fs::ResultPathNotFound::Value;
        }

        Result CreateFile(const char *path, s64 size) override {
            seedmtp_mark("nand:CreateFile");
            std::string p = path_of(path);
            if (!ends_nup(p) || size <= 0 || p.find('/') != std::string::npos) {
                nand_dbg("CreateFile rejected: raw='%s' p='%s' size=%lld (only root .nup > 0 supported)",
                         path ? path : "", p.c_str(), (long long)size);
                return ams::fs::ResultNotImplemented::Value;
            }
            if (g_job.src != nullptr) {
                nand_dbg("CreateFile rejected %s: SD convert stream is active", p.c_str());
                return ams::fs::ResultNotImplemented::Value;
            }
            char err[300];
            if (!g_nand_job.begin(p.c_str(), (uint64_t)size, err, sizeof(err))) {
                nand_dbg("CreateFile rejected %s: %s", p.c_str(), err);
                return ams::fs::ResultNotImplemented::Value;
            }
            nand_dbg("CreateFile accepted: %s (%llu bytes / %.2f MiB)",
                     p.c_str(), (unsigned long long)size, (double)size / 1048576.0);
            return 0;
        }

        Result DeleteFile(const char *) override { return ams::fs::ResultNotImplemented::Value; }
        Result RenameFile(const char *, const char *) override { return ams::fs::ResultNotImplemented::Value; }

        Result OpenFile(const char *path, haze::FileOpenMode mode, haze::File *out_file) override {
            std::string p = path_of(path);
            if (mode != haze::FileOpenMode_READ && mode != haze::FileOpenMode_WRITE) {
                nand_dbg("OpenFile rejected: p='%s' mode=%d", p.c_str(), (int)mode);
                return ams::fs::ResultNotImplemented::Value;
            }
            auto f = new (std::nothrow) NandVirtualFile;
            if (!f) return ams::fs::ResultNotImplemented::Value;
            f->status = (p == "_status.txt");
            if (mode == haze::FileOpenMode_READ && !f->status) {
                nand_dbg("OpenFile READ rejected: p='%s'", p.c_str());
                delete f;
                return ams::fs::ResultNotImplemented::Value;
            }
            if (!f->status) nand_dbg("OpenFile WRITE: p='%s'", p.c_str());
            if (f->status) {
                f->snapshot = g_nand_job.status();
                if (f->snapshot.size() > NAND_STATUS_FILE_SIZE) f->snapshot.resize(NAND_STATUS_FILE_SIZE);
                else f->snapshot.append(NAND_STATUS_FILE_SIZE - f->snapshot.size(), ' ');
            }
            out_file->impl = f;
            return 0;
        }

        Result GetFileSize(haze::File *file, s64 *out_size) override {
            auto f = static_cast<NandVirtualFile *>(file->impl);
            if (f && f->status) {
                *out_size = (s64)NAND_STATUS_FILE_SIZE;
            } else {
                mutexLock(&g_nand_job.mutex);
                *out_size = (s64)g_nand_job.stream.size;
                mutexUnlock(&g_nand_job.mutex);
            }
            return 0;
        }

        Result SetFileSize(haze::File *, s64 size) override {
            mutexLock(&g_nand_job.mutex);
            bool ok = size >= 0 && (uint64_t)size == g_nand_job.session_file_size;
            uint64_t expected = g_nand_job.session_file_size;
            mutexUnlock(&g_nand_job.mutex);
            if (!ok) nand_dbg("SetFileSize mismatch: got=%lld expected=%llu", (long long)size, (unsigned long long)expected);
            return ok ? 0 : ams::fs::ResultNotImplemented::Value;
        }

        Result ReadFile(haze::File *file, s64 off, void *buf, u64 read_size, u64 *out_bytes_read) override {
            auto f = static_cast<NandVirtualFile *>(file->impl);
            if (!f || !f->status || off < 0) return ams::fs::ResultNotImplemented::Value;
            size_t at = (size_t)off;
            if (at >= f->snapshot.size()) { *out_bytes_read = 0; return 0; }
            size_t n = std::min<size_t>(read_size, f->snapshot.size() - at);
            memcpy(buf, f->snapshot.data() + at, n);
            *out_bytes_read = n;
            return 0;
        }

        Result WriteFile(haze::File *file, s64 off, const void *buf, u64 write_size) override {
            auto f = static_cast<NandVirtualFile *>(file->impl);
            if (!f || f->status) return ams::fs::ResultNotImplemented::Value;
            if (off < 0 || g_nand_job.handle_write((uint64_t)off, buf, (size_t)write_size) != 0) {
                mutexLock(&g_nand_job.mutex);
                bool failed_job = g_nand_job.state == NandJobState::Failed;
                mutexUnlock(&g_nand_job.mutex);
                if (failed_job) return 0;
                return ams::fs::ResultNotImplemented::Value;
            }
            return 0;
        }

        void CloseFile(haze::File *file) override {
            auto f = static_cast<NandVirtualFile *>(file->impl);
            if (f && !f->status) g_nand_job.handle_close();
            delete f;
            file->impl = nullptr;
        }

        Result CreateDirectory(const char *) override { return ams::fs::ResultNotImplemented::Value; }
        Result DeleteDirectoryRecursively(const char *) override { return ams::fs::ResultNotImplemented::Value; }
        Result RenameDirectory(const char *, const char *) override { return ams::fs::ResultNotImplemented::Value; }

        Result OpenDirectory(const char *path, haze::Dir *out_dir) override {
            if (path_of(path) != "/") return ams::fs::ResultPathNotFound::Value;
            auto d = new (std::nothrow) NandVirtualDir;
            if (!d) return ams::fs::ResultNotImplemented::Value;
            d->names.emplace_back("_status.txt");
            mutexLock(&g_nand_job.mutex);
            if (g_nand_job.session_file_valid) d->names.emplace_back(g_nand_job.session_file_name);
            mutexUnlock(&g_nand_job.mutex);
            out_dir->impl = d;
            return 0;
        }

        Result ReadDirectory(haze::Dir *d, s64 *out_total_entries, size_t max_entries, haze::DirEntry *buf) override {
            auto dir = static_cast<NandVirtualDir *>(d->impl);
            if (!dir) return ams::fs::ResultPathNotFound::Value;
            size_t count = 0;
            while (dir->pos < dir->names.size() && count < max_entries) {
                snprintf(buf[count].name, sizeof(buf[count].name), "%s", dir->names[dir->pos++].c_str());
                count++;
            }
            *out_total_entries = (s64)count;
            return 0;
        }

        Result GetDirectoryEntryCount(haze::Dir *d, s64 *out_count) override {
            auto dir = static_cast<NandVirtualDir *>(d->impl);
            if (!dir) return ams::fs::ResultPathNotFound::Value;
            *out_count = (s64)dir->names.size();
            return 0;
        }

        void CloseDirectory(haze::Dir *d) override {
            delete static_cast<NandVirtualDir *>(d->impl);
            d->impl = nullptr;
        }
    };

} // namespace

extern "C" {

bool seedmtp_start(void) {
    if (fsdevGetDeviceFileSystem("sdmc") == nullptr) {
        fsdevMountSdmc();
    }

    ensure_directory(InboxRoot);
    ensure_directory(InboxConvert);
    ensure_directory(SpoolDir);
    /* Chunks of an interrupted run would sit there taking room forever. */
    {
        VfsEntry *old = nullptr;
        int n_old = 0;
        if (vfs_list(VFS_SD, SpoolDir, &old, &n_old) == 0 && old != nullptr) {
            for (int i = 0; i < n_old; i++) {
                if (old[i].is_dir) continue;
                char path[FS_MAX_PATH];
                std::snprintf(path, sizeof(path), "%s/%s", SpoolDir, old[i].name);
                vfs_delete(VFS_SD, path);
            }
        }
        free(old);
    }
    ensure_directory(InboxInstallSd);
    ensure_directory(InboxInstallNand);
    if (vfs_stat(VFS_SD, NandTmpDir, NULL, NULL) == 0) vfs_rmtree(VFS_SD, NandTmpDir);

    mutexInit(&g_mutex);
    static bool nand_inited = false;
    if (!nand_inited) {
        g_nand_job.init();
        nand_inited = true;
    }
    g_nand_job.enabled = true;
    {
        char nand_err[200] = "";
        int64_t nand_free = -1;
        if (home_where_ready(HOME_NAND, &nand_free, nand_err, sizeof(nand_err))) {
            g_nand_free = nand_free;
            nand_dbg("HOME_NAND ready: free=%lld MiB", (long long)(nand_free >> 20));
        } else {
            nand_dbg("HOME_NAND not ready: %s", nand_err);
        }
    }

    /* libhaze logs every MTP operation it sees; keep it on the card so a lock-up
     * still shows how far the PC got. */
    haze::log_file_init();

    g_entries.clear();
    g_entries.emplace_back(std::make_shared<FsSdmc>());
    g_entries.emplace_back(std::make_shared<FsStreamInbox>(PrefixConvert, InboxConvert, "转换至SD [convert]"));
    g_entries.emplace_back(std::make_shared<FsNupHomeNand>());

    seedmtp_mark("mtp:启动服务器");
    g_ready = haze::Initialize(callbackHandler, g_entries, 0x057e, 0x201d, "SeedFusion", false);
    seedmtp_mark(g_ready ? "mtp:服务器已就绪" : "mtp:服务器启动失败");
    nand_dbg("MTP server init=%d storages=%zu", (int)g_ready, g_entries.size());
    return g_ready;
}

void seedmtp_stop(void) {
    if (g_ready) {
        g_nand_job.cancel();
        haze::Exit();
        g_ready = false;
        g_nand_job.reset_locked();
    }
}

int seedmtp_ready(void) { return g_ready ? 1 : 0; }

int seedmtp_connected(void) { return g_pub_connected; }

int seedmtp_busy(void) { return g_pub_busy; }

unsigned seedmtp_writes(void) { return g_pub_writes; }

const char *seedmtp_last_name(void) { return g_last; }

const char *seedmtp_copy_name(void) { return g_cp_name; }

unsigned long long seedmtp_copy_done(void) { return g_cp_done; }

unsigned long long seedmtp_copy_total(void) { return g_cp_total; }

StreamSrc *seedmtp_stream_active(void) { return g_job.src; }

const char *seedmtp_stream_name(void) { return g_job.name; }

bool seedmtp_stream_install_sd(void) { return g_job.install_sd; }

void seedmtp_stream_done(void) {
    StreamSrc *s;
    char path[FS_MAX_PATH];

    mutexLock(&g_mutex);
    s = g_job.src;
    std::snprintf(path, sizeof(path), "%s", g_job.full);
    mutexUnlock(&g_mutex);

    if (!s) {
        return;
    }

    /* Let the copy run to its end now that nothing is reading any more. */
    stream_drain(s);
    for (int i = 0; i < 300 && !stream_eof(s); i++) {
        svcSleepThread(100000000ull);
    }

    /* The zero-byte placeholder that reserved the name goes away here. */
    if (path[0] != '\0') {
        FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
        if (fs != nullptr) {
            fsFsDeleteFile(fs, path);
        }
    }

    /* Whatever chunks are left on the card go away before the next package. */
    stream_discard(s);

    mutexLock(&g_mutex);
    g_job.src = nullptr;
    g_job.name[0] = 0;
    if (g_job.retired) {
        stream_free(g_job.retired);
    }
    g_job.retired = s;
    mutexUnlock(&g_mutex);
}

bool seedmtp_nand_busy(void) {
    if (!g_ready) return false;
    mutexLock(&g_nand_job.mutex);
    bool b = g_nand_job.busy_locked();
    mutexUnlock(&g_nand_job.mutex);
    return b;
}

bool seedmtp_nand_take_changed(void) {
    mutexLock(&g_nand_job.mutex);
    bool c = g_nand_changed;
    g_nand_changed = false;
    mutexUnlock(&g_nand_job.mutex);
    return c;
}

void seedmtp_nand_cancel(void) { g_nand_job.cancel(); }

int64_t seedmtp_nand_free(void) { return g_nand_free; }

void seedmtp_nand_status(char *name, size_t nn, char *detail, size_t dn, uint64_t *got, uint64_t *tot,
                         float *frac, double *bps, int *state) {
    mutexLock(&g_nand_job.mutex);
    if (state) *state = (int)g_nand_job.state;
    if (name && nn) snprintf(name, nn, "%s", g_nand_job.session_file_name);
    if (detail && dn) {
        const char *msg = g_nand_job.state == NandJobState::Failed ? g_nand_job.error : g_nand_job.detail;
        snprintf(detail, dn, "%s", msg);
    }
    if (got) *got = g_nand_job.mode == NandMode::SdTemp ? g_nand_job.sd_written : g_nand_job.stream.write_pos;
    if (tot) *tot = g_nand_job.session_file_size;
    if (frac) *frac = g_nand_job.fraction;
    if (bps) *bps = g_nand_job.recv_bps;
    mutexUnlock(&g_nand_job.mutex);
}

bool seedmtp_nand_prompt_active(void) {
    if (!g_ready) return false;
    mutexLock(&g_nand_job.mutex);
    bool a = g_nand_job.prompt_active;
    mutexUnlock(&g_nand_job.mutex);
    return a;
}

void seedmtp_nand_prompt_info(char *name, size_t nn, uint64_t *nup_size, int64_t *sd_free, int64_t *nand_free) {
    mutexLock(&g_nand_job.mutex);
    if (name && nn) snprintf(name, nn, "%s", g_nand_job.session_file_name);
    if (nup_size) *nup_size = g_nand_job.session_file_size;
    if (sd_free) *sd_free = g_nand_job.prompt_sd_free;
    if (nand_free) *nand_free = g_nand_free;
    mutexUnlock(&g_nand_job.mutex);
}

void seedmtp_nand_prompt_reply(bool accept) {
    mutexLock(&g_nand_job.mutex);
    g_nand_job.prompt_choice = accept ? 1 : -1;
    condvarWakeAll(&g_nand_job.prompt_cv);
    mutexUnlock(&g_nand_job.mutex);
}


} // extern "C"
