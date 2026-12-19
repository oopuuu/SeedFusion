// SPDX-License-Identifier: GPL-2.0-only
// (nx2 fork) Part of standin.c, included there: the game's own RomFS read from its NSP on the SD card.
//
// A game a tool (nx2-flow) prepared in place of unpacking it: its code is in the title's place, and its RomFS stays inside its
// NSP (or XCI) file on the card, encrypted as it is there. The map the tool wrote with the console's keys (its path written into
// this module, standinRom) says where each stretch of the RomFS image is in that file, or in its update's, and how it is
// encrypted (AES-128-CTR: which key, the counter's upper half, the stretch's place in its NCA); for a compressed RomFS (a
// Switch 2 game's) it also says where each block is and how it is kept.
//
// The game's request for its data storage on a session of fsp-srv's (200, OpenDataStorageByCurrentProcess, or 205 for program
// index 0) is answered with a storage of the module's own. A read of it is sent to the NSP's file on the card, straight into the
// game's buffer, and decrypted there with the CPU's AES instructions; a compressed block is read and unpacked in the module's
// own buffers. The title's RomFS, and kaiHEN's LayeredFS view of it, is never opened by the game, and nothing of the game's
// RomFS needs to be on the card but its NSP.
//
// A game prepared from a NUP container is mapped the same way, unencrypted (crypto 1): the stream is the NUP's parts one after the
// other, then the tool's romfs.extra (the image's header and tables, and the files the NUP keeps in Zstandard, written again in
// LZ4 blocks); the files it keeps whole, or in LZ4B blocks, are read from the NUP where they are.
//
// The map, little endian:
//   "NXR32MAP", u32 version (3), u32 stretches, u64 the image's size, u32 files (1 to ROM_FILES_MOST: an NSP and its update, or a NUP's parts and romfs.extra's), u32 blocks,
//   files x char[0x300] (paths on the card, as fsp-srv takes them), 4 x 16 bytes of keys,
//   stretches x 48 bytes {u64 its place in the stream, its size, its place in its file, its place in its NCA; u8 the counter's
//                         upper half [8]; u8 file, key, crypto (1 none, 3 AES-CTR); u8 [5]},
//   blocks x 24 bytes {u64 its place in the image, its place in the stream; u32 its size there; u8 kind (0 kept, 1 zeros,
//                      3 LZ4); u8 [3]},
//   then the place in the stream of the first stretch of each 256 (u64 each), and the place in the image of the first block of
//   each 256.
// The stream is the RomFS section's data as it is in its NCA, decrypted (an update's: its patch laid over the game's). With no
// blocks the image is the stream. The tables are read from the map 256 entries at a time and a few such pages are kept, so a
// game of many blocks costs the game no more memory than one of few (the module's memory is the game's).

__attribute__((used, visibility("hidden"))) volatile struct {
    char magic[16];
    char map[0x200];  // the map on the card ("/nx2-flow/games/<game>/romfs.map"), without "sdmc:"; none: not served
} standinRom = {"NX2STANDIN-ROM1", {0}};

#define ROM_LOG "/nx2-flow/romfs-log.txt"
#define ROM_OBJECT(id) (((u32)(id) & 0xFFFF0000u) == 0x4E520000u)
#define ROM_HANDLE(h) (((u32)(h) & 0xFFFF0000u) == 0x52000000u)
#define ROM_STORAGES 32
#define ROM_SESSIONS 16
#define ROM_PAGE 256
#define ROM_PAGES_MOST 16384  // (pages of each table: 4 million stretches or blocks)
#define ROM_CACHED 16
#define ROM_BLOCK_MOST 0x40000u
#define ROM_RANGE 0x177A02u  // fs: out of range (2002-3005)
#define ROM_READ_ONLY 0x313802u  // fs: unsupported operation (2002-6300): the game's files are read only
#define ROM_MAP_HEAD (8 + 4 + 4 + 8 + 4 + 4)

typedef struct {
    u64 at, size, file_at, nca_at;
    u8 upper[8];
    u8 file, key, crypto, pad[5];
} RomExtent;
typedef struct {
    u64 at, from;
    u32 size;
    u8 kind, pad[3];
} RomBlock;
_Static_assert(sizeof(RomExtent) == 48, "the map's stretch");
_Static_assert(sizeof(RomBlock) == 24, "the map's block");

static int rom_state;  // 0: not served (no map); 1: served
#define ROM_FILES_MOST 8
static Handle rom_map_file, rom_files[ROM_FILES_MOST], rom_log_file;
static u32 rom_file_count;
static u64 rom_log_at;
static u64 rom_image;
static u32 rom_ext_count, rom_blk_count, rom_ext_pages, rom_blk_pages;
static u64 rom_ext_table, rom_blk_table;  // (their places in the map)
static u64 rom_ext_first[ROM_PAGES_MOST], rom_blk_first[ROM_PAGES_MOST];
static u8 rom_round[4][176] __attribute__((aligned(16)));
static struct {
    u32 page, used;
    u8 valid;
} rom_ext_tag[ROM_CACHED], rom_blk_tag[ROM_CACHED];
static RomExtent rom_ext_cache[ROM_CACHED][ROM_PAGE];
static RomBlock rom_blk_cache[ROM_CACHED][ROM_PAGE];
static u32 rom_clock;
// (rom_lock: the map's pages, held over the card's reads; rom_sess_lock: the sessions and the storages' places, which every
// handle the game closes looks at, so not to wait on those reads)
static u8 rom_lock, rom_lz_lock, rom_log_lock, rom_sess_lock;
static u8 rom_packed[ROM_BLOCK_MOST] __attribute__((aligned(16)));
static u8 rom_unpacked[ROM_BLOCK_MOST] __attribute__((aligned(16)));
static u64 rom_unpacked_at = ~0ull;
static u8 rom_storage_used[ROM_STORAGES];
static u32 rom_storage_owner[ROM_STORAGES];  // (an object of a domain: that domain's session, freed with it; 0: a session of its own)
static u32 rom_bare_handle, rom_bare_object;  // (the fsp-srv session the module didn't see given, and its object that asked)
static struct {
    u32 handle;  // a session of fsp-srv's (0: a free place)
    u32 root;    // its file system proxy's object, once a domain (0: not one)
} rom_sessions[ROM_SESSIONS];
static u32 rom_session_count;
// what the reads cost: their count, their bytes, and the ticks spent in the card's reads, in decrypting and in unpacking
static u64 rom_reads, rom_bytes, rom_ticks_card, rom_ticks_aes, rom_ticks_lz, rom_said_at;

static void romTake(u8* lock) {
    for (u32 tries = 0; __atomic_test_and_set(lock, __ATOMIC_ACQUIRE); tries++) svcSleepThread(tries < 4 ? 0 : 100000);
}
static void romGive(u8* lock) { __atomic_clear(lock, __ATOMIC_RELEASE); }

// ---- requests of the module's own to the card, in the thread's buffer (what was there put back after) ----

/// IFile::Read of `file` into `to` (mode: the receiving buffer's, as a game's request gives it; 1, non-secure memory allowed, for
/// the module's own, as libnx sends it).
static Result romFileRead(Handle file, u64 offset, void* to, u64 size, u32 mode, u64* got) {
    u8 kept[0x100];
    u8* m = tls();
    __builtin_memcpy(kept, m, sizeof kept);
    const u64 addr = (u64)(uintptr_t)to;
    zero(m, 0x100);
    put32(m, 4 | 1u << 24);
    put32(m + 4, (16 + 16 + 24) / 4);
    put32(m + 8, (u32)size), put32(m + 12, (u32)addr);
    put32(m + 16, (mode & 3) | (u32)(addr >> 36 & 0x3FFFFF) << 2 | (u32)(size >> 32 & 15) << 24 | (u32)(addr >> 32 & 15) << 28);
    put32(m + 32, SFCI);
    put32(m + 56, (u32)offset), put32(m + 60, (u32)(offset >> 32));
    put32(m + 64, (u32)size), put32(m + 68, (u32)(size >> 32));
    Result rc = svcSendSyncRequest(file);
    *got = 0;
    if (R_SUCCEEDED(rc)) {
        const u8* s = payload(m, "SFCO");
        rc = s ? rd32(s + 8) : SAVE_NONE;
        if (R_SUCCEEDED(rc)) *got = rd64(s + 16);
    }
    __builtin_memcpy(m, kept, sizeof kept);
    return rc;
}

/// IFile::Write of `n` bytes at `offset`, flushed.
static Result romFileWrite(Handle file, u64 offset, const void* from, u64 n) {
    u8 kept[0x100];
    u8* m = tls();
    __builtin_memcpy(kept, m, sizeof kept);
    const u64 addr = (u64)(uintptr_t)from;
    zero(m, 0x100);
    put32(m, 4 | 1u << 20);
    put32(m + 4, (16 + 16 + 24) / 4);
    put32(m + 8, (u32)n), put32(m + 12, (u32)addr);
    put32(m + 16, 1 | (u32)(addr >> 36 & 0x3FFFFF) << 2 | (u32)(n >> 32 & 15) << 24 | (u32)(addr >> 32 & 15) << 28);
    put32(m + 32, SFCI), put32(m + 40, 1);
    put32(m + 48, 1);  // (option 1: flush)
    put32(m + 56, (u32)offset), put32(m + 60, (u32)(offset >> 32));
    put32(m + 64, (u32)n), put32(m + 68, (u32)(n >> 32));
    Result rc = svcSendSyncRequest(file);
    if (R_SUCCEEDED(rc)) {
        const u8* s = payload(m, "SFCO");
        rc = s ? rd32(s + 8) : SAVE_NONE;
    }
    __builtin_memcpy(m, kept, sizeof kept);
    return rc;
}

/// The card's file system: a command on a path (0 CreateFile, 1 DeleteFile, 8 OpenFile), its four or more bytes of arguments;
/// the file opened (OpenFile).
static Result romCardPath(u32 cmd, const char* path, const void* in, u32 in_size, Handle* file) {
    u8 kept[0x100];
    __builtin_memcpy(kept, tls(), sizeof kept);
    char p[0x301];
    u32 n = 0;
    for (; path[n] && n < sizeof p - 1; n++) p[n] = path[n];
    for (u32 k = n; k < sizeof p; k++) p[k] = 0;
    Service sd, out = {0};
    serviceCreate(&sd, save_sd);
    const Result rc = serviceDispatchImpl(&sd, cmd, in, in_size, 0, 0,
                                          (SfDispatchParams){.buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                                                             .buffers = {{p, sizeof p}},
                                                             .out_num_objects = file ? 1 : 0,
                                                             .out_objects = file ? &out : 0});
    if (file) *file = R_SUCCEEDED(rc) ? out.session : INVALID_HANDLE;
    __builtin_memcpy(tls(), kept, sizeof kept);
    return rc;
}
static Result romOpenFile(const char* path, u32 mode, Handle* file) { return romCardPath(8, path, &mode, 4, file); }

// ---- the log, on the card ----

static void romLog(const char* s) {
    if (!rom_log_file) return;
    u32 n = 0;
    while (s[n]) n++;
    romTake(&rom_log_lock);
    if (R_SUCCEEDED(romFileWrite(rom_log_file, rom_log_at, s, n))) rom_log_at += n;
    romGive(&rom_log_lock);
}
/// A line: the text, with each %u a number in decimal and each %x one in hexadecimal (u64 each, three at most).
static void romSay(const char* fmt, u64 a, u64 b, u64 c) {
    const u64 args[3] = {a, b, c};
    char line[256];
    u32 n = 0, k = 0;
    for (const char* f = fmt; *f && n < sizeof line - 24; f++) {
        if (f[0] == '%' && (f[1] == 'u' || f[1] == 'x')) {
            const int hex = f[1] == 'x';
            f++;
            u64 v = k < 3 ? args[k++] : 0;
            char digits[20];
            u32 d = 0;
            do digits[d++] = "0123456789abcdef"[hex ? v & 15 : v % 10], v = hex ? v >> 4 : v / 10;
            while (v);
            while (d) line[n++] = digits[--d];
        } else {
            line[n++] = *f;
        }
    }
    line[n] = 0;
    romLog(line);
}
static void romLogOpen(void) {
    romCardPath(1, ROM_LOG, 0, 0, 0);  // DeleteFile (an earlier start's)
    const struct {
        u32 option, pad;
        s64 size;
    } create = {0, 0, 0};
    romCardPath(0, ROM_LOG, &create, sizeof create, 0);  // CreateFile
    if (R_FAILED(romOpenFile(ROM_LOG, FsOpenMode_Write | FsOpenMode_Append, &rom_log_file))) rom_log_file = 0;
    rom_log_at = 0;
}

// ---- AES-128-CTR, with the CPU's instructions ----

static const u8 rom_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59,
    0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1,
    0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83,
    0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
    0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c,
    0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee,
    0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6,
    0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9,
    0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1,
    0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

/// The eleven round keys of a key, in the order the AES instructions take them (FIPS-197's key expansion, bytes in order).
static void romKeyExpand(const u8 key[16], u8 out[176]) {
    for (u32 k = 0; k < 16; k++) out[k] = key[k];
    u8 rcon = 1;
    for (u32 i = 16; i < 176; i += 4) {
        u8 t[4] = {out[i - 4], out[i - 3], out[i - 2], out[i - 1]};
        if (i % 16 == 0) {
            const u8 first = t[0];
            t[0] = (u8)(rom_sbox[t[1]] ^ rcon), t[1] = rom_sbox[t[2]], t[2] = rom_sbox[t[3]], t[3] = rom_sbox[first];
            rcon = (u8)((rcon << 1) ^ ((rcon & 0x80) ? 0x1B : 0));
        }
        for (u32 k = 0; k < 4; k++) out[i + k] = out[i - 16 + k] ^ t[k];
    }
}

typedef u8 RomV __attribute__((vector_size(16)));
#ifdef __aarch64__
static inline RomV romAese(RomV s, RomV k) {
    __asm__("aese %0.16b, %1.16b" : "+w"(s) : "w"(k));
    return s;
}
static inline RomV romAesmc(RomV s) {
    RomV r;
    __asm__("aesmc %0.16b, %1.16b" : "=w"(r) : "w"(s));
    return r;
}
#else
// (the host test's, tests/aoc_test.c: the same two steps in plain C. AESE: the round key added, then SubBytes and ShiftRows;
// AESMC: MixColumns. The state's byte 4 * column + row)
static inline RomV romAese(RomV s, RomV k) {
    s ^= k;
    RomV r;
    for (int c = 0; c < 4; c++)
        for (int w = 0; w < 4; w++) r[4 * c + w] = rom_sbox[s[4 * ((c + w) & 3) + w]];
    return r;
}
static inline RomV romAesmc(RomV s) {
    RomV r;
    for (int c = 0; c < 4; c++) {
        const u8 a0 = s[4 * c], a1 = s[4 * c + 1], a2 = s[4 * c + 2], a3 = s[4 * c + 3];
#define ROM_X2(v) ((u8)(((v) << 1) ^ (((v) & 0x80) ? 0x1B : 0)))
        r[4 * c] = (u8)(ROM_X2(a0) ^ ROM_X2(a1) ^ a1 ^ a2 ^ a3);
        r[4 * c + 1] = (u8)(a0 ^ ROM_X2(a1) ^ ROM_X2(a2) ^ a2 ^ a3);
        r[4 * c + 2] = (u8)(a0 ^ a1 ^ ROM_X2(a2) ^ ROM_X2(a3) ^ a3);
        r[4 * c + 3] = (u8)(ROM_X2(a0) ^ a0 ^ a1 ^ a2 ^ ROM_X2(a3));
#undef ROM_X2
    }
    return r;
}
#endif
static inline RomV romLoad(const u8* p) {
    RomV v;
    __builtin_memcpy(&v, p, 16);
    return v;
}
static inline void romStore(u8* p, RomV v) { __builtin_memcpy(p, &v, 16); }
static inline RomV romEncrypt(const RomV* rk, RomV s) {
    for (int r = 0; r < 9; r++) s = romAesmc(romAese(s, rk[r]));
    return romAese(s, rk[9]) ^ rk[10];
}
/// The counter block: the upper half as the map gives it, then the block's number, big endian.
static inline RomV romCounter(const u8 upper[8], u64 block) {
    u8 c[16];
    for (int k = 0; k < 8; k++) c[k] = upper[k], c[8 + k] = (u8)(block >> (56 - 8 * k));
    return romLoad(c);
}
/// `n` bytes at `p` decrypted in place, the first of them at byte `at` of its NCA.
static void romCtr(u32 key, const u8 upper[8], u64 at, u8* p, u64 n) {
    RomV rk[11];
    for (int r = 0; r < 11; r++) rk[r] = romLoad(rom_round[key & 3] + 16 * r);
    u64 block = at >> 4;
    const u32 skew = (u32)(at & 15);
    if (skew) {  // (the first block's end)
        u8 pad[16];
        romStore(pad, romEncrypt(rk, romCounter(upper, block++)));
        const u64 m = n < 16 - skew ? n : 16 - skew;
        for (u64 k = 0; k < m; k++) p[k] ^= pad[skew + k];
        p += m, n -= m;
    }
    while (n >= 64) {  // (four at a time: the instructions' latency hidden)
        RomV c0 = romCounter(upper, block), c1 = romCounter(upper, block + 1), c2 = romCounter(upper, block + 2),
             c3 = romCounter(upper, block + 3);
        for (int r = 0; r < 9; r++) {
            c0 = romAesmc(romAese(c0, rk[r])), c1 = romAesmc(romAese(c1, rk[r]));
            c2 = romAesmc(romAese(c2, rk[r])), c3 = romAesmc(romAese(c3, rk[r]));
        }
        c0 = romAese(c0, rk[9]) ^ rk[10], c1 = romAese(c1, rk[9]) ^ rk[10];
        c2 = romAese(c2, rk[9]) ^ rk[10], c3 = romAese(c3, rk[9]) ^ rk[10];
        romStore(p, romLoad(p) ^ c0), romStore(p + 16, romLoad(p + 16) ^ c1);
        romStore(p + 32, romLoad(p + 32) ^ c2), romStore(p + 48, romLoad(p + 48) ^ c3);
        p += 64, n -= 64, block += 4;
    }
    while (n) {
        u8 pad[16];
        romStore(pad, romEncrypt(rk, romCounter(upper, block++)));
        const u64 m = n < 16 ? n : 16;
        for (u64 k = 0; k < m; k++) p[k] ^= pad[k];
        p += m, n -= m;
    }
}

// ---- the map's tables, a page at a time ----

/// The page `page` of a table (blocks: 1 for the blocks', 0 for the stretches'), read into the cache if it isn't there. Under
/// rom_lock. Its entries' count in *count; 0 when it can't be read.
static const void* romPage(int blocks, u32 page, u32* count) {
    const u32 entry = blocks ? sizeof(RomBlock) : sizeof(RomExtent), all = blocks ? rom_blk_count : rom_ext_count;
    if ((u64)page * ROM_PAGE >= all) return 0;
    *count = all - page * ROM_PAGE < ROM_PAGE ? all - page * ROM_PAGE : ROM_PAGE;
    __typeof__(rom_ext_tag[0])* tags = blocks ? rom_blk_tag : rom_ext_tag;
    u32 at = 0, oldest = ~0u;
    for (u32 k = 0; k < ROM_CACHED; k++) {
        if (tags[k].valid && tags[k].page == page) {
            tags[k].used = ++rom_clock;
            return blocks ? (const void*)rom_blk_cache[k] : (const void*)rom_ext_cache[k];
        }
        const u32 age = tags[k].valid ? tags[k].used : 0;
        if (age < oldest) oldest = age, at = k;
    }
    void* to = blocks ? (void*)rom_blk_cache[at] : (void*)rom_ext_cache[at];
    const u64 bytes = (u64)*count * entry;
    u64 got = 0;
    tags[at].valid = 0;
    if (R_FAILED(romFileRead(rom_map_file, (blocks ? rom_blk_table : rom_ext_table) + (u64)page * ROM_PAGE * entry, to, bytes, 1,
                             &got)) ||
        got != bytes)
        return 0;
    tags[at].valid = 1, tags[at].page = page, tags[at].used = ++rom_clock;
    return to;
}
/// The page whose first entry is the last at or before `at` (firsts: the pages' first places).
static u32 romPageOf(const u64* firsts, u32 pages, u64 at) {
    u32 lo = 0, hi = pages;
    while (hi - lo > 1) {
        const u32 mid = (lo + hi) / 2;
        if (firsts[mid] <= at) lo = mid;
        else hi = mid;
    }
    return lo;
}
/// The stretch the stream's byte `at` is in, copied to *out. 0 when none is.
static int romExtentAt(u64 at, RomExtent* out) {
    romTake(&rom_lock);
    const u32 page = romPageOf(rom_ext_first, rom_ext_pages, at);
    u32 n = 0;
    const RomExtent* e = romPage(0, page, &n);
    int found = 0;
    if (e) {
        u32 lo = 0, hi = n;
        while (hi - lo > 1) {
            const u32 mid = (lo + hi) / 2;
            if (e[mid].at <= at) lo = mid;
            else hi = mid;
        }
        if (at >= e[lo].at && at - e[lo].at < e[lo].size) *out = e[lo], found = 1;
    }
    romGive(&rom_lock);
    return found;
}
/// The block the image's byte `at` is in, copied to *out, and where it ends in the image. 0 when none is.
static int romBlockAt(u64 at, RomBlock* out, u64* end) {
    romTake(&rom_lock);
    const u32 page = romPageOf(rom_blk_first, rom_blk_pages, at);
    u32 n = 0;
    const RomBlock* b = romPage(1, page, &n);
    int found = 0;
    if (b) {
        u32 lo = 0, hi = n;
        while (hi - lo > 1) {
            const u32 mid = (lo + hi) / 2;
            if (b[mid].at <= at) lo = mid;
            else hi = mid;
        }
        if (b[lo].at <= at) {
            *out = b[lo], found = 1;
            *end = lo + 1 < n ? b[lo + 1].at : page + 1 < rom_blk_pages ? rom_blk_first[page + 1] : rom_image;
            if (at >= *end) found = 0;
        }
    }
    romGive(&rom_lock);
    return found;
}

// ---- reads ----

/// `n` bytes of the stream at `at`, into `to` (mode: the buffer's, a game's or 1), decrypted there.
static Result romStream(u64 at, u8* to, u64 n, u32 mode) {
    while (n) {
        RomExtent e;
        if (!romExtentAt(at, &e)) return ROM_RANGE;
        const u64 in = at - e.at, piece = n < e.size - in ? n : e.size - in;
        const u64 t0 = armGetSystemTick();
        u64 got = 0;
        if (e.file >= rom_file_count) return ROM_RANGE;
        const Result rc = romFileRead(rom_files[e.file], e.file_at + in, to, piece, mode, &got);
        const u64 t1 = armGetSystemTick();
        if (R_FAILED(rc) || got != piece) {
            romSay("[romfs] the NSP's read at %x failed: %x (%u read)\n", e.file_at + in, rc, got);
            return R_FAILED(rc) ? rc : ROM_RANGE;
        }
        if (e.crypto == 3) romCtr(e.key, e.upper, e.nca_at + in, to, piece);
        const u64 t2 = armGetSystemTick();
        __atomic_fetch_add(&rom_ticks_card, t1 - t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&rom_ticks_aes, t2 - t1, __ATOMIC_RELAXED);
        to += piece, at += piece, n -= piece;
    }
    return 0;
}

/// An LZ4 block unpacked: its size, or -1 if it isn't one that fits.
static s64 romLz4(const u8* in, u32 in_size, u8* out, u32 out_size) {
    const u8 *ip = in, *const iend = in + in_size;
    u8 *op = out, *const oend = out + out_size;
    while (ip < iend) {
        const u32 token = *ip++;
        u32 lit = token >> 4;
        if (lit == 15) {
            u32 b;
            do {
                if (ip >= iend) return -1;
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if ((u64)(iend - ip) < lit || (u64)(oend - op) < lit) return -1;
        __builtin_memcpy(op, ip, lit);
        op += lit, ip += lit;
        if (ip >= iend) break;  // (the last sequence has no match)
        if (iend - ip < 2) return -1;
        const u32 off = ip[0] | (u32)ip[1] << 8;
        ip += 2;
        if (!off || off > (u64)(op - out)) return -1;
        u32 len = token & 15;
        if (len == 15) {
            u32 b;
            do {
                if (ip >= iend) return -1;
                b = *ip++;
                len += b;
            } while (b == 255);
        }
        len += 4;
        if ((u64)(oend - op) < len) return -1;
        const u8* from = op - off;
        if (off >= 8)
            while (len >= 8) __builtin_memcpy(op, from, 8), op += 8, from += 8, len -= 8;
        while (len--) *op++ = *from++;
    }
    return op - out;
}

/// `n` bytes of the image at `at`, into the game's buffer `to` (mode: its own).
static Result romImage(u64 at, u8* to, u64 n, u32 mode) {
    if (!rom_blk_count) return romStream(at, to, n, mode);
    while (n) {
        RomBlock b;
        u64 end;
        if (!romBlockAt(at, &b, &end)) return ROM_RANGE;
        const u64 in = at - b.at, piece = n < end - at ? n : end - at;
        Result rc = 0;
        if (b.kind == 0) {
            rc = romStream(b.from + in, to, piece, mode);
        } else if (b.kind == 1) {
            __builtin_memset(to, 0, piece);
        } else if (b.kind == 3) {
            const u64 whole = end - b.at;
            if (whole > ROM_BLOCK_MOST || b.size > ROM_BLOCK_MOST) {
                romSay("[romfs] a compressed block at %x is too large: %u bytes\n", b.at, whole, 0);
                return ROM_RANGE;
            }
            romTake(&rom_lz_lock);
            if (rom_unpacked_at != b.at) {
                rom_unpacked_at = ~0ull;
                rc = romStream(b.from, rom_packed, b.size, 1);
                const u64 t0 = armGetSystemTick();
                const s64 got = R_FAILED(rc) ? -1 : romLz4(rom_packed, b.size, rom_unpacked, (u32)whole);
                __atomic_fetch_add(&rom_ticks_lz, armGetSystemTick() - t0, __ATOMIC_RELAXED);
                if (R_SUCCEEDED(rc) && got != (s64)whole) {
                    romSay("[romfs] the block at %x isn't LZ4 that fits (%x of %x)\n", b.at, (u64)got, whole);
                    rc = ROM_RANGE;
                }
                if (R_SUCCEEDED(rc)) rom_unpacked_at = b.at;
            }
            if (R_SUCCEEDED(rc)) __builtin_memcpy(to, rom_unpacked + in, piece);
            romGive(&rom_lz_lock);
        } else {
            romSay("[romfs] a block of a kind not known (%u) at %x\n", b.kind, b.at, 0);
            return ROM_RANGE;
        }
        if (R_FAILED(rc)) return rc;
        to += piece, at += piece, n -= piece;
    }
    return 0;
}

// ---- the map, read at the start ----

/// 1 when the map, its files and the keys are ready (rom_state 1). What went wrong is in the log.
static int romOpen(void) {
    char path[sizeof standinRom.map];
    for (u32 k = 0; k < sizeof path; k++) path[k] = standinRom.map[k];
    path[sizeof path - 1] = 0;
    if (R_FAILED(romOpenFile(path, FsOpenMode_Read, &rom_map_file))) {
        romSay("[romfs] the map can't be opened: the game can't be given its files\n", 0, 0, 0);
        romLog(path), romLog("\n");
        return 0;
    }
    static u8 head[ROM_MAP_HEAD + ROM_FILES_MOST * 0x300 + 64];
    u64 got = 0;
    if (R_FAILED(romFileRead(rom_map_file, 0, head, sizeof head, 1, &got)) || got < ROM_MAP_HEAD || rd32(head) != 0x3352584Eu ||
        rd32(head + 8) != 3) {
        romSay("[romfs] the map isn't one of version 3 (%u bytes read)\n", got, 0, 0);
        return 0;
    }
    rom_ext_count = rd32(head + 12);
    rom_image = rd64(head + 16);
    const u32 files = rd32(head + 24);
    rom_blk_count = rd32(head + 28);
    // (in 64 bits: a count near 2^32 would wrap to no pages at all, and pass)
    const u64 ext_pages = ((u64)rom_ext_count + ROM_PAGE - 1) / ROM_PAGE, blk_pages = ((u64)rom_blk_count + ROM_PAGE - 1) / ROM_PAGE;
    rom_ext_pages = ext_pages > ROM_PAGES_MOST ? ROM_PAGES_MOST + 1 : (u32)ext_pages;
    rom_blk_pages = blk_pages > ROM_PAGES_MOST ? ROM_PAGES_MOST + 1 : (u32)blk_pages;
    if (!rom_ext_count || files < 1 || files > ROM_FILES_MOST || rom_ext_pages > ROM_PAGES_MOST || rom_blk_pages > ROM_PAGES_MOST ||
        got < ROM_MAP_HEAD + files * 0x300 + 64) {
        romSay("[romfs] the map has %u stretches, %u blocks and %u files: not taken\n", rom_ext_count, rom_blk_count, files);
        return 0;
    }
    const u8* keys = head + ROM_MAP_HEAD + files * 0x300;
    for (u32 k = 0; k < 4; k++) romKeyExpand(keys + 16 * k, rom_round[k]);
    rom_ext_table = ROM_MAP_HEAD + files * 0x300 + 64;
    rom_blk_table = rom_ext_table + (u64)rom_ext_count * sizeof(RomExtent);
    const u64 index = rom_blk_table + (u64)rom_blk_count * sizeof(RomBlock);
    u64 got_e = 0, got_b = 0;
    if (R_FAILED(romFileRead(rom_map_file, index, rom_ext_first, 8ull * rom_ext_pages, 1, &got_e)) || got_e != 8ull * rom_ext_pages ||
        (rom_blk_pages && (R_FAILED(romFileRead(rom_map_file, index + 8ull * rom_ext_pages, rom_blk_first, 8ull * rom_blk_pages, 1, &got_b)) ||
                           got_b != 8ull * rom_blk_pages))) {
        romSay("[romfs] the map's index of its pages can't be read\n", 0, 0, 0);
        return 0;
    }
    rom_file_count = files;
    for (u32 f = 0; f < files; f++) {
        char name[0x301];
        for (u32 k = 0; k < 0x300; k++) name[k] = (char)head[ROM_MAP_HEAD + f * 0x300 + k];
        name[0x300] = 0;
        if (R_FAILED(romOpenFile(name, FsOpenMode_Read, &rom_files[f]))) {
            romSay("[romfs] file %u of the map can't be opened (moved or deleted since it was prepared?):\n", f, 0, 0);
            romLog(name), romLog("\n");
            return 0;
        }
    }
    romSay("[romfs] the game's RomFS: %u MB in %u stretches of its files", rom_image >> 20, rom_ext_count, 0);
    romSay(" (%u files), %u blocks\n", files, rom_blk_count, 0);
    // (the image's first bytes read as the game would: a RomFS starts with its header's size, 0x50. The keys and the map checked)
    u64 first = 0;
    const Result rc = romImage(0, (u8*)&first, 8, 1);
    if (R_FAILED(rc) || first != 0x50) {
        romSay("[romfs] the image's first word reads %x (%x): the keys or the map are wrong; not served\n", first, rc, 0);
        return 0;
    }
    romSay("[romfs] the image's header reads right: the game's data storage will be given from its files\n", 0, 0, 0);
    rom_ticks_card = rom_ticks_aes = rom_ticks_lz = 0;
    rom_state = 1;
    return 1;
}

/// What the reads have cost, now and then (every 256 MB, and the first time a game's read is served).
static void romCost(void) {
    const u64 bytes = __atomic_load_n(&rom_bytes, __ATOMIC_RELAXED);
    u64 said = __atomic_load_n(&rom_said_at, __ATOMIC_RELAXED);
    // (often at first, where a game's start is, then every 256 MB)
    if (said && bytes - said < (bytes < (512ull << 20) ? 32ull << 20 : 256ull << 20)) return;
    if (!__atomic_compare_exchange_n(&rom_said_at, &said, bytes ? bytes : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const u64 khz = armGetSystemTickFreq() / 1000;
    romSay("[romfs] %u MB read from the game's files in %u reads", bytes >> 20, __atomic_load_n(&rom_reads, __ATOMIC_RELAXED), 0);
    romSay(": %u ms in the card's reads, %u ms decrypting, %u ms unpacking\n", rom_ticks_card / khz, rom_ticks_aes / khz,
           rom_ticks_lz / khz);
}

// ---- the game's requests ----

static void romSessionAdd(u32 h, u32 root) {
    if (!h) return;
    romTake(&rom_sess_lock);
    int at = -1;
    for (int k = 0; k < ROM_SESSIONS && at < 0; k++)
        if (rom_sessions[k].handle == h) at = k;
    for (int k = 0; k < ROM_SESSIONS && at < 0; k++)
        if (!rom_sessions[k].handle) at = k;
    if (at >= 0) rom_sessions[at].handle = h, rom_sessions[at].root = root, rom_session_count++;
    romGive(&rom_sess_lock);
}
static int romSessionFind(u32 h, u32* root) {
    for (int k = 0; k < ROM_SESSIONS; k++)
        if (h && rom_sessions[k].handle == h) {
            *root = rom_sessions[k].root;
            return k;
        }
    return -1;
}
/// A handle the game closed: when it was a session of fsp-srv's, it and the storages of its domain go (their places free again).
static void romSessionDrop(u32 h) {
    if (rom_state != 1 || !h) return;
    // (first without the lock: almost every handle closed is none of these)
    int ours = h == __atomic_load_n(&rom_bare_handle, __ATOMIC_RELAXED);
    for (int k = 0; k < ROM_SESSIONS && !ours; k++) ours = __atomic_load_n(&rom_sessions[k].handle, __ATOMIC_RELAXED) == h;
    for (int k = 0; k < ROM_STORAGES && !ours; k++) ours = __atomic_load_n(&rom_storage_owner[k], __ATOMIC_RELAXED) == h;
    if (!ours) return;
    romTake(&rom_sess_lock);
    for (int k = 0; k < ROM_SESSIONS; k++)
        if (rom_sessions[k].handle == h) rom_sessions[k].handle = 0, rom_sessions[k].root = 0;
    for (int k = 0; k < ROM_STORAGES; k++)
        if (rom_storage_owner[k] == h) rom_storage_owner[k] = 0, rom_storage_used[k] = 0;
    if (rom_bare_handle == h) rom_bare_handle = 0, rom_bare_object = 0;
    romGive(&rom_sess_lock);
}

/// SM's answer giving the SDK a session: kept when the service is fsp-srv.
static void romNoteService(const char* name, const u8* m) {
    if (rom_state != 1 || !same8(name, "fsp-srv")) return;
    if (!(rd32(m + 4) >> 31)) return;
    const u32 special = rd32(m + 8);
    if (!(special >> 5 & 15)) return;
    romSessionAdd(rd32(m + 12 + ((special & 1) ? 8 : 0) + 4 * (special >> 1 & 15)), 0);
}

/// A control request on a session of fsp-srv's: sent on; a domain made of it, or a copy of it, is kept too.
static u32 romControl(u8* m, u64 size, u32 h, int user_buffer, u32 root) {
    const u8* q = payload(m, "SFCI");
    const u32 cmd = q ? rd32(q + 8) : ~0u;
    const u32 rc = saveSend(m, size, h, user_buffer);
    if (rc) return rc;
    const u8* s = payload(m, "SFCO");
    if (!s || rd32(s + 8)) return 0;
    if (cmd == 0) {  // ConvertCurrentObjectToDomain: the proxy's object number
        romSessionAdd(h, rd32(s + 16));
    } else if ((cmd == 2 || cmd == 4) && rd32(m + 4) >> 31) {  // a copy of the session
        const u32 special = rd32(m + 8);
        if (special >> 5 & 15) romSessionAdd(rd32(m + 12 + ((special & 1) ? 8 : 0) + 4 * (special >> 1 & 15)), root);
    }
    return 0;
}

/// A place for one more storage: `owner` the domain's session it is an object of (0: given as a session of its own).
static int romStorageNew(u32 owner) {
    romTake(&rom_sess_lock);
    int slot = -1;
    for (int k = 0; k < ROM_STORAGES && slot < 0; k++)
        if (!rom_storage_used[k]) slot = k;
    if (slot >= 0) rom_storage_used[slot] = 1, rom_storage_owner[slot] = owner;
    romGive(&rom_sess_lock);
    return slot;
}
static void romStorageFree(u32 slot) {
    if (slot >= ROM_STORAGES) return;
    romTake(&rom_sess_lock);
    rom_storage_used[slot] = 0, rom_storage_owner[slot] = 0;
    romGive(&rom_sess_lock);
}

/// A request to one of the module's storages (q: its "SFCI"). What the system call returns.
__attribute__((noinline)) static u32 romStorage(u8* m, u32 slot, const u8* q, int domain) {
    if (slot >= ROM_STORAGES || !rom_storage_used[slot]) {
        aocAnswer(m, domain, SAVE_NONE, 0, 0, 0, 0);
        return 0;
    }
    const u32 cmd = rd32(q + 8);
    if (cmd == 0) {  // Read(offset, size), into the buffer
        const u64 offset = rd64(q + 16), want = rd64(q + 24);
        u64 addr = 0, room = 0;
        u32 mode = 0;
        const int has = aocRecvBuffer(m, &addr, &room, &mode);
        Result rc = 0;
        if (!has || want > room || offset > rom_image || want > rom_image - offset) rc = ROM_RANGE;
        else if (want) rc = romImage(offset, (u8*)(uintptr_t)addr, want, mode);
        const u64 reads = __atomic_add_fetch(&rom_reads, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&rom_bytes, want, __ATOMIC_RELAXED);
        if (reads <= 6 || R_FAILED(rc)) romSay("[romfs] the game read %u bytes at %x from its files: %x\n", want, offset, rc);
        romCost();
        aocAnswer(m, domain, rc, 0, 0, 0, 0);
        return 0;
    }
    if (cmd == 1 || cmd == 3) {  // Write, SetSize: the game's files can't be changed
        aocAnswer(m, domain, ROM_READ_ONLY, 0, 0, 0, 0);
        return 0;
    }
    if (cmd == 4) {  // GetSize
        u8 said[8];
        put32(said, (u32)rom_image), put32(said + 4, (u32)(rom_image >> 32));
        aocAnswer(m, domain, 0, said, 8, 0, 0);
        return 0;
    }
    static u32 others;
    if (others++ < 8) romSay("[romfs] the game's storage asked for command %u: done, with nothing\n", cmd, 0, 0);
    static const u8 nothing[0x40];  // (flush, OperateRange and the rest, as the game loader answers them)
    aocAnswer(m, domain, 0, nothing, sizeof nothing, 0, 0);
    return 0;
}

/// A storage of the module's as a session of its own (with no domain).
__attribute__((noinline)) static u32 romStorageSession(u8* m, u64 size, int user_buffer, u32 slot) {
    const u32 type = rd32(m) & 0xFFFF;
    if (type == 2 || slot >= ROM_STORAGES || !rom_storage_used[slot]) return 0xF601;
    u32 end;
    const u32 at = aocData(m, &end);
    const u8* d = m + at;
    const int read = at + 32 <= 0x100 && rd32(d) == SFCI;  // (its header, and a Read's offset and size after it)
    if (type == 5 || type == 7) {
        const u32 cmd = read ? rd32(d + 8) : ~0u;
        if (cmd == 3) return saveSend(m, size, save_sd, user_buffer);  // (how large a buffer: the card's to say)
        if (cmd == 2 || cmd == 4) {  // a copy: another storage of the same
            const int copy = romStorageNew(0);
            saveAnswerPlain(m, copy < 0 ? SAVE_NONE : 0, copy < 0 ? 0 : 0x52000000u | (u32)copy);
            return 0;
        }
        saveAnswerPlain(m, SAVE_NONE, 0);
        return 0;
    }
    if (!read) {
        aocAnswer(m, 0, SAVE_NONE, 0, 0, 0, 0);
        return 0;
    }
    return romStorage(m, slot, d, 0);
}

/// Whether a request (q: its "SFCI") asks for the game's own data storage.
static int romAsked(const u8* q, const u8* end) {
    const u32 cmd = rd32(q + 8);
    if (cmd == 200) return 1;
    return cmd == 205 && q + 17 <= end && q[16] == 0;  // (program index 0: the game's own)
}

/// A request the SDK sends, looked at for the game's RomFS. 1: answered here (*out is what the system call returns).
__attribute__((noinline)) static int romTry(u8* m, u64 size, u32 h, int user_buffer, u32* out) {
    if (rom_state != 1) return 0;
    if (ROM_HANDLE(h)) {
        *out = romStorageSession(m, size, user_buffer, h & 0xFFFF);
        return 1;
    }
    const u32 type = rd32(m) & 0xFFFF;
    u32 root = 0;
    const int fs = romSessionFind(h, &root) >= 0;
    if (fs && (type == 5 || type == 7)) {
        *out = romControl(m, size, h, user_buffer, root);
        return 1;
    }
    if (type != 4 && type != 6) return 0;
    u32 end;
    const u32 at = aocData(m, &end);
    if (at + 48 > 0x100 || end > (user_buffer ? size : 0x100) || at + 16 > end) return 0;
    u8* d = m + at;
    // (no fsp-srv session seen yet, its session given before the module was in: the request's own shape tells it, no buffer and no
    // handle, in a domain)
    const int bare = !(rd32(m) >> 16) && !(rd32(m + 4) >> 31);
    if (rd32(d) == SFCI) {  // no domain: the proxy's own session
        if (!fs || !romAsked(d, m + end)) return 0;
        const int slot = romStorageNew(0);
        romSay("[romfs] the SDK asks for the game's data storage (command %u, no domain): given the NSP's\n", rd32(d + 8), 0, 0);
        saveAnswerPlain(m, slot < 0 ? SAVE_NONE : 0, slot < 0 ? 0 : 0x52000000u | (u32)slot);
        *out = 0;
        return 1;
    }
    const u32 kind = d[0], object = rd32(d + 4);
    if (ROM_OBJECT(object)) {  // one of the module's storages, in the game's fsp-srv domain
        if (kind == 2) {  // closed
            romStorageFree(object & 0xFFFF);
            zero(m, 0x100);
            *out = 0;
            return 1;
        }
        if (kind == 1 && at + 32 <= end && rd32(d + 16) == SFCI) {
            *out = romStorage(m, object & 0xFFFF, d + 16, 1);
            return 1;
        }
        aocAnswer(m, 1, SAVE_NONE, 0, 0, 0, 0);
        *out = 0;
        return 1;
    }
    if (kind != 1 || at + 32 > end || rd32(d + 16) != SFCI || !romAsked(d + 16, m + end)) return 0;
    // (on a session not seen given: the object first asked, the proxy, as the SDK mounts the game's files before it runs; then
    // that one only, while the session lasts. Command 200 of another object of it, as IDeviceOperator's IsGameCardInserted,
    // isn't one)
    if (fs ? root && object != root
           : rom_session_count || !bare || d[1] || (rom_bare_object && h == rom_bare_handle && object != rom_bare_object)) {
        return 0;
    }
    if (!fs) {
        romTake(&rom_sess_lock);
        rom_bare_handle = h, rom_bare_object = object;
        romGive(&rom_sess_lock);
    }
    const int slot = romStorageNew(h);
    romSay(fs ? "[romfs] the SDK asks for the game's data storage (command %u): given the NSP's\n"
              : "[romfs] the SDK asks for the game's data storage (command %u, on a session not seen given): given the NSP's\n",
           rd32(d + 24), 0, 0);
    if (slot < 0) aocAnswer(m, 1, SAVE_NONE, 0, 0, 0, 0);
    else aocAnswer(m, 1, 0, 0, 0, 0, 0x4E520000u | (u32)slot);
    *out = 0;
    return 1;
}
