/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MTP server (libhaze) that publishes the SD card plus three SeedSwap delivery
 * storages, so games can be copied straight into the inbox that means what the
 * user wants done with them.
 */

#include <switch.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <memory>
#include <vector>

#include "haze.h"
#include "haze/log.hpp"
#include "mtpbridge.h"
#include "platform.h"
#include "streamsrc.h"

/* libhaze's vapours helpers return ams::Result while the proxy interface uses
 * libnx Result, so the plain-Result macros from the libhaze example are used. */
#define R_SUCCEED_MTP() return (Result)0
#define R_THROW_MTP(_rc) return _rc
#define R_TRY_MTP(r) { if (const auto _rc = (r); R_FAILED(_rc)) { R_THROW_MTP(_rc); } }

/* Implemented by main.c: puts a line into the on-screen log. */
extern "C" void seedmtp_ui_note(const char *fmt, ...);
/* Implemented by main.c: records "last step reached" for the on-card run log. */
extern "C" void seedmtp_mark(const char *what);

namespace {

    constexpr const char *InboxRoot        = "/switch/seedswap/inbox";
    constexpr const char *InboxConvert     = "/switch/seedswap/inbox/convert";
    constexpr const char *SpoolDir         = "/switch/seedswap/inbox/convert/.spool";
    /* Anything above this is chunked on the card rather than kept in memory. */
    constexpr uint64_t StreamRamLimit      = 320ull << 20;
    constexpr const char *InboxInstallSd   = "/switch/seedswap/inbox/install-sd";
    constexpr const char *InboxInstallNand = "/switch/seedswap/inbox/install-nand";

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

    mutexInit(&g_mutex);

    /* libhaze logs every MTP operation it sees; keep it on the card so a lock-up
     * still shows how far the PC got. */
    haze::log_file_init();

    g_entries.clear();
    g_entries.emplace_back(std::make_shared<FsSdmc>());
    g_entries.emplace_back(std::make_shared<FsStreamInbox>(PrefixConvert, InboxConvert, "转换至SD [convert]"));

    seedmtp_mark("mtp:启动服务器");
    g_ready = haze::Initialize(callbackHandler, g_entries, 0x057e, 0x201d, "SeedFusion", false);
    seedmtp_mark(g_ready ? "mtp:服务器已就绪" : "mtp:服务器启动失败");
    return g_ready;
}

void seedmtp_stop(void) {
    if (g_ready) {
        haze::Exit();
        g_ready = false;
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


} // extern "C"
