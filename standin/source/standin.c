// SPDX-License-Identifier: GPL-2.0-only
// (nx2 fork) The stand-in module: a fallback for services the console
// refuses a game. A game started over another title's description (its
// main.npdm, as tools that run a game from SD card files do) may only open
// that title's services. When it asks SM for one it may not open, SM answers
// "not allowed" (0x1015) and the game's SDK ends the game. With this module,
// only then, the game is given a session of the module's own, which answers
// every request with "done, nothing" (or what such a service says when it
// has nothing). What the game does with that service doesn't work; the game
// goes on. Every other request goes to the kernel as before.
//
// The game's kernel capabilities give it no system call to make sessions or
// events of its own, so the module's sessions are handles the kernel never
// sees: rtld runs the module's initializer before the game's main, and it
// patches the system calls in the game's SDK that take a handle (send a
// request, close, wait, clear, reset) to branch to the module first. Each
// patched call goes through a trampoline in this module (hooks.s) and
// standinSvc below. Handles that aren't the module's go to the kernel.
//
// The patches are written through RO (kaihenWriteCode), on an ldr:ro session
// attached to the game (kaihenAttachProcess), and checked: a call is
// patched only where its instruction is the one expected. When anything is
// missing (no SDK SM client, no RO session, too many calls to patch), the
// module does nothing and the game runs as it would without it.
//
// Not stood in for: services without which nothing works (graphics, input,
// file system, applets, audio and other core ones). Their refusal stays as
// SM gives it.
#include <switch.h>
#include <kaihen.h>

/// rtld keeps its record of this module here; MOD0 points at it.
__attribute__((visibility("hidden"), aligned(16))) u8 kaihenModuleObject[0x400];

// The game SDK's SM client, as in the attach module.
extern Result nnSmInitialize(void) __asm__("_ZN2nn2sm10InitializeEv")
    __attribute__((weak));
extern void nnSmFinalize(void) __asm__("_ZN2nn2sm8FinalizeEv")
    __attribute__((weak));
extern Result nnSmGetServiceHandle(Handle* out, const char* name, size_t length)
    __asm__("_ZN2nn2sm16GetServiceHandleEPNS_3svc6HandleEPKcm") __attribute__((weak));

// hooks.s
extern void standinEntry16(void);
extern void standinEntry12(void);
extern void standinEntry17(void);
extern void standinEntry18(void);
extern void standinEntry21(void);
extern void standinEntry22(void);
extern u32 standinTrampolines[];
#define MAX_SITES 64

/// The services the game's description lets it open, written into this
/// module's file by the tool that installs it (its data segment is stored
/// uncompressed for that): names of up to 8 bytes, zero-padded. With a list,
/// a refused service is stood in for only when no other form of it (the
/// same name with another suffix: "nifm:u" for "nifm:a") is on it, since the
/// SDK then asks for that form next. Without one, the forms SDKs ask for
/// first (":a", ":s", ":sys", ":m", ":r") are left refused.
__attribute__((used, visibility("hidden"))) volatile struct {
    char magic[16];
    u32 count;
    u32 reserved;
    char names[192][8];
} standinAllowed = {"NX2STANDIN-SAC1", 0, 0, {{0}}};

#ifdef STANDIN_LANGUAGE
/* SeedFusion addition (not in the upstream fork): a game's language, picked in
 * the library ("游戏语言"): 8 bytes of a console language code ("en-US",
 * "zh-Hans"). SeedFusion writes it here before the game starts. Empty: nothing
 * is changed, the game hears the console's own answer. */
__attribute__((used, visibility("hidden"))) volatile struct {
    char magic[16];
    u32 flags;
    char code[8];
} standinLang = {"NX2STANDIN-LNG1", 0, {0}};

/* What SetLanguage/GetDesiredLanguage hand back: handshake::LanguageCode is a
 * u64 holding up to 8 ASCII characters, zero padded. */
static const char* const LANGS[] = {"ja",     "en-US", "en-GB", "fr",   "fr-CA",  "de",     "it",
                                    "es",     "es-419", "nl",   "pt",   "pt-BR",  "ru",     "ko",
                                    "zh-Hans", "zh-Hant", "zh-CN", "zh-TW", "ar"};
static int langHere(const u8* p, u64 room) {
    for (u32 k = 0; k < sizeof LANGS / sizeof *LANGS; k++) {
        u32 n = 0;
        while (LANGS[k][n]) n++;
        if (n > 7 || (u64)n + 1 > room) continue;
        u32 same = 1;
        for (u32 i = 0; i < n && same; i++) same = p[i] == (u8)LANGS[k][i];
        if (same && !p[n]) return 1;
    }
    return 0;
}
#endif

static u32 rd32(const volatile u8* p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}
static void put32(u8* p, u32 v) {
    p[0] = (u8)v, p[1] = (u8)(v >> 8), p[2] = (u8)(v >> 16), p[3] = (u8)(v >> 24);
}
static void zero(u8* p, u32 n) {
    for (u32 k = 0; k < n; k++) p[k] = 0;
}
/// A result's own number: its module and description. Newer systems fill the
/// bits above them too (the file system's refusal of a device save came as
/// 0x87B20002 on 23.0.1, 2002-6400 in its low 22 bits).
#define RESULT_VALUE(r) ((u32)(r) & 0x3FFFFFu)
static int starts(const char* n, const char* with) {
    for (; *with; n++, with++)
        if (*n != *with) return 0;
    return 1;
}
static int same8(const char* a, const volatile char* b) {
    for (u32 k = 0; k < 8; k++) {
        if (a[k] != b[k]) return 0;
        if (!a[k]) return 1;
    }
    return 1;
}

// ---- the module's sessions ------------------------------------------------

/// A handle of the module's: a bit set that no kernel handle has.
#define STOOD_HANDLE(h) (((u32)(h) & 0xF0000000u) == 0x40000000u)
#define STOOD 24
static struct {
    char name[9];
    u8 calls[256];  // answers to each command (its low byte), see standinAnswer
} stood[STOOD];
static u32 stood_count, stood_objects, stood_handles;
/// What each handle is: the service (its index) and the session's kind:
/// 'n' the session SM gave, 'd' that session made a domain, 's' one a
/// session handed back. Looked up by the handle's low bits.
static struct {
    u8 kind;
    u8 index;
} stood_of[1024];

static u32 stoodHandle(void) {
    return 0x40000000u | (1 + (__atomic_fetch_add(&stood_handles, 1, __ATOMIC_RELAXED) & 0x0FFFFFFFu));
}
static void stoodSet(u32 h, char kind, u32 index) {
    stood_of[h & 1023].kind = (u8)kind;
    stood_of[h & 1023].index = (u8)index;
}

#define SFCI 0x49434653u
#define SFCO 0x4F434653u
static u8* tls(void) { return (u8*)armGetTls(); }

/// The data of a message: after "SFCI" (a request) or "SFCO" (an answer).
static const u8* payload(const u8* m, const char* magic) {
    for (u32 o = 8; o < 0xF0; o += 4)
        if (m[o] == magic[0] && m[o + 1] == magic[1] && m[o + 2] == magic[2] && m[o + 3] == magic[3]) return m + o;
    return 0;
}
/// The result of an answer in the shorter (TIPC) form: the first word after
/// the header and its handles.
static u32 shortResult(const u8* m) {
    u32 at = 8;
    if (rd32(m + 4) >> 31) {
        const u32 d = rd32(m + 8);
        at = 12 + ((d & 1) ? 8 : 0) + 4 * ((d >> 1 & 15) + (d >> 5 & 15));
    }
    return at + 4 <= 0x100 ? rd32(m + at) : 0;
}

/// The services no stand-in is of use for: with nothing behind them there is
/// no picture, no pad, no file.
static int neverStood(const char* n) {
    static const char* const core[] = {"nv", "vi:", "dispdrv", "gsv", "hid", "fsp", "applet", "aud",
                                       "ldr", "sm:", "lm", "apm", "set", "time", "pl:", "ro:", "pm:"};
    for (u32 k = 0; k < sizeof core / sizeof *core; k++)
        if (starts(n, core[k])) return 1;
    return 0;
}

static int allowed(const char* name) {
    const u32 count = standinAllowed.count < 192 ? standinAllowed.count : 192;
    for (u32 k = 0; k < count; k++)
        if (same8(name, standinAllowed.names[k])) return 1;
    return 0;
}

/// Whether the SDK may still be given the service in another form, so that
/// the refusal is left as SM gave it.
static int otherFormLikely(const char* name) {
    u32 stem = 0;
    while (stem < 8 && name[stem] && name[stem] != ':') stem++;
    if (standinAllowed.count) {
        static const char* const ends[] = {"", ":u", ":user", ":a", ":s", ":r", ":m", ":su", ":sc",
                                           ":c", ":e", ":app", ":u0", ":u1", ":sys", ":t", ":d", ":p"};
        for (u32 e = 0; e < sizeof ends / sizeof *ends; e++) {
            char other[9] = {0};
            u32 n = 0;
            for (; n < stem; n++) other[n] = name[n];
            const char* end = ends[e];
            for (; *end && n < 9; end++) other[n++] = *end;
            if (n > 8) continue;
            u32 same = 1;
            for (u32 k = 0; k < 9 && same; k++) same = other[k] == name[k];
            if (!same && allowed(other)) return 1;
        }
        return 0;
    }
    const char* suffix = name + stem;
    return !__builtin_strcmp(suffix, ":a") || !__builtin_strcmp(suffix, ":s") ||
           !__builtin_strcmp(suffix, ":sys") || !__builtin_strcmp(suffix, ":m") ||
           !__builtin_strcmp(suffix, ":r");
}

/// What such a service says when it has nothing, where "done" is wrong:
/// bcat's file or folder isn't there.
static u32 stoodResult(const char* service, int first, u32 in_bytes, int reads) {
    if (starts(service, "bcat") && !first && in_bytes >= 0x40 && !reads) return 0x147a;
    return 0;
}
/// Services that answer numbers and never objects: sockets (the network is
/// down, except what needs none), name lookups (no such host), nsd.
static int stoodPlain(const char* service, u32 cmd, u32* out0, u32* out1) {
    *out0 = *out1 = 0;
    if (starts(service, "bsd")) {
        static u32 events;
        switch (cmd) {
        case 0: case 1: case 28: case 32: case 33: case 36:
        case 19: case 20: case 21: case 22: case 23: case 26:
            break;
        case 31: *out0 = 100 + (__atomic_fetch_add(&events, 1, __ATOMIC_RELAXED) & 0xFFF); break;
        case 24: *out0 = 8; break;
        case 25: *out0 = 0xFFFFFFFFu, *out1 = 35; break;
        case 5: case 6: svcSleepThread(20000000); break;
        default: *out0 = 0xFFFFFFFFu, *out1 = 50;
        }
        return 1;
    }
    if (starts(service, "sfdnsres")) {
        *out0 = 1;
        return 1;
    }
    return starts(service, "nsd");
}

/// A request on one of the module's sessions, answered in place. As in
/// nx2-relink: the first four answers to each command carry a handle of
/// either kind (a command that hands back a session or an event is asked
/// once or a few times; an SDK that expects none leaves them be), a domain
/// is given a new object's number, and a request that reads is answered
/// with nothing read.
static u32 standinAnswer(u8* m, u32 h) {
    const u32 kind = stood_of[h & 1023].kind, index = stood_of[h & 1023].index % STOOD;
    const char* service = stood[index].name;
    const u32 type = rd32(m) & 0xFFFF;
    const u8* q = payload(m, "SFCI");
    const int tipc = !q && type >= 16;
    const int domain = !tipc && kind == 'd', control = !tipc && (type == 5 || type == 7);
    const u32 cmd = q ? rd32(q + 8) : tipc ? type - 16 : ~0u;
    if (type == 2 || type == 15) return 0xF601;  // closed
    u32 copy = 0, move = 0, word = 0, object = 0, result = 0, out0 = 0, out1 = 0;
    const int plain = !control && stoodPlain(service, cmd, &out0, &out1);
    if (control) {
        if (cmd == 0) word = 0x100, stoodSet(h, 'd', index);
        else if (cmd == 1 || cmd == 2 || cmd == 4) move = stoodHandle();
        else if (cmd == 3) word = 0xFFFF;
    } else {
        u8* calls = &stood[index].calls[cmd & 255];
        const u32 w0 = rd32(m), w1 = rd32(m + 4);
        const int reads = (w0 >> 24 & 15) || (w0 >> 28 & 15) || (w1 >> 10 & 15);
        const u8* dom = domain && q && q - m >= 16 ? q - 16 : 0;
        const int first = dom ? rd32(dom + 4) == 0x100 : kind == 'n';
        const u32 in_bytes = dom ? (u32)dom[2] | (u32)dom[3] << 8
                           : q ? (w1 & 0x3FF) * 4 - (u32)(q - m - 8)
                           : tipc ? (w1 & 0x3FF) * 4 : 0;
        result = stoodResult(service, first, in_bytes, reads);
        if (domain && !reads && !result && !plain)
            object = 0x100 * (2 + (__atomic_fetch_add(&stood_objects, 1, __ATOMIC_RELAXED) & 0x3FFF));
        if (*calls < 4 && !reads && !result && !plain) {
            (*calls)++;
            copy = stoodHandle();
            if (!domain) move = stoodHandle();
        }
    }
    if (copy) stoodSet(copy, 's', index);
    if (move) stoodSet(move, control ? (domain ? 'd' : 'n') : 's', index);
    zero(m, 0x100);
    u32 o = 8;
    if (copy || move) {
        put32(m + 8, (copy ? 1u : 0) << 1 | (move ? 1u : 0) << 5);
        o = 12;
        if (copy) put32(m + o, copy), o += 4;
        if (move) put32(m + o, move), o += 4;
    }
    if (tipc) {
        put32(m + o, result);
        if (plain) put32(m + o + 4, out0), put32(m + o + 8, out1);
    } else {
        u8* d = m + ((o + 15) & ~15u);
        if (domain && !control) put32(d, object ? 1 : 0), d += 16;
        put32(d, 0x4F434653), put32(d + 8, result), put32(d + 16, control ? word : plain ? out0 : object);
        if (plain) put32(d + 20, out1);
    }
    put32(m + 4, ((copy || move) ? 0x80000000u : 0) | (0xF0 - o) / 4);
    return 0;
}

static void aocNoteService(const char* name, const u8* m);  // (below, "the game's add-on content on the SD card")
static void romNoteService(const char* name, const u8* m);  // (below, romfs.inc: the game's RomFS from its NSP)

// ---- the console's startup logo ---------------------------------------------
// A title's control data says who takes the startup logo off the screen: the
// console by itself, or the title (nn::oe::FinishStartupLogo, the applet
// manager's IApplicationFunctions 40). In place of a title that does it, a
// game that leaves it to the console keeps the logo over its picture as long
// as it runs. So it is asked for here, a second after the game's first frame
// (or ten seconds after its applet session, when no frame is seen), and a
// game that asks by itself later is answered "done" here: its SDK ends the
// program on any other answer.
// A Switch game's applet session is kept by the console's compatibility
// modules, whose calls aren't this module's to see: there the SDK's own
// function is called, some seconds after the start.
static u32 logo_session;               // the SDK's session of appletOE
static u32 logo_proxy, logo_functions; // its objects in it: the application's proxy, and its IApplicationFunctions
static u64 logo_since, logo_frame;     // when that object was given, when the first frame was queued (0: not yet)
static u8 logo_done;   // asked for, by the game or here
static u8 logo_mine;   // asked for here
static u64 logo_start; // when the module started; with no session seen, when the SDK's function is tried next
extern void nnOeFinishStartupLogo(void) __asm__("_ZN2nn2oe17FinishStartupLogoEv") __attribute__((weak));
extern void** nnAmGetApplicationFunctions(void) __asm__("_ZN2nn2am23GetApplicationFunctionsEv") __attribute__((weak));
#define LOGO_SECONDS 6
static void saveAnswerDomain(u8* m, u32 result, const u8* raw, u32 raw_size, u32 object);  // (below, "the game's saves")

/// What a request is to the above: 1 makes the proxy, 2 asks it for the
/// functions, 3 is the game's own end of the logo, 0 none.
static int logoAsked(const u8* m, u32 h) {
    const u32 type = rd32(m) & 0xFFFF;
    if (type != 4 && type != 6) return 0;
    const u8* q = payload(m, "SFCI");
    if (!q || q + 12 > m + 0x100) return 0;
    const u32 cmd = rd32(q + 8);
    if (h == logo_session && q - m >= 16 && (q - m) % 16 == 0 && q[-16] == 1) {
        const u32 object = rd32(q - 12);
        if (logo_functions) return object == logo_functions && cmd == 40 ? 3 : 0;
        return !logo_proxy ? (cmd == 0 ? 1 : 0) : object == logo_proxy && cmd == 20 ? 2 : 0;
    }
    // (a frame queued: the display's binder, TransactParcelAuto with QUEUE_BUFFER)
    if (!logo_frame && cmd == 3 && q + 28 <= m + 0x100 && rd32(q + 20) == 7 && (rd32(m) >> 16)) logo_frame = armGetSystemTick();
    return 0;
}
/// The answer to one of those, with the object it gives.
static void logoAnswered(const u8* m, int asked) {
    const u8* a = payload(m, "SFCO");
    if (!a || a - m < 24 || a + 20 > m + 0x100 || rd32(a + 8) || rd32(a - 16) != 1) return;
    if (asked == 1) logo_proxy = rd32(a + 16);
    if (asked == 2) logo_since = armGetSystemTick(), __atomic_store_n(&logo_functions, rd32(a + 16), __ATOMIC_RELEASE);
}
/// Called after each of the SDK's requests: when it is time, the logo's end is
/// asked for. The thread's message buffer is the answer the SDK is about to
/// read, so it is put back.
__attribute__((noinline)) static void logoEnd(void) {
    const u64 now = armGetSystemTick();
    const s64 second = (s64)armGetSystemTickFreq();  // (signed: another thread may have noted its frame after `now` was read)
    if (logo_frame ? (s64)(now - logo_frame) < second : (s64)(now - logo_since) < 10 * second) return;
    if (__atomic_exchange_n(&logo_done, 1, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&logo_mine, 1, __ATOMIC_RELEASE);
    u8* m = tls();
    u32 kept[64];
    for (u32 k = 0; k < 64; k++) kept[k] = rd32(m + 4 * k);
    zero(m, 0x100);
    put32(m, 4), put32(m + 4, 12);
    put32(m + 16, 1 | 16u << 16), put32(m + 20, logo_functions);
    put32(m + 32, SFCI), put32(m + 40, 40);
    svcSendSyncRequest(logo_session);
    for (u32 k = 0; k < 64; k++) put32(m + 4 * k, kept[k]);
}
/// The same through the SDK, in a program whose applet session isn't seen:
/// once the applet manager's object is there, on a thread with room for it.
__attribute__((noinline)) static void logoEndBySdk(void) {
    const u64 now = armGetSystemTick();
    const s64 second = (s64)armGetSystemTickFreq();
    const u64 since = __atomic_load_n(&logo_start, __ATOMIC_RELAXED);
    if ((s64)(now - since) < LOGO_SECONDS * second) return;
    MemoryInfo info = {0};
    u32 page = 0;
    const u64 here = (u64)(uintptr_t)&info;
    if (R_FAILED(svcQueryMemory(&info, &page, here)) || here - info.addr < 0x3000) return;
    u32 one = 0;  // (one thread tries it; another, a second later, if it wasn't to be)
    static u32 trying;
    if (!__atomic_compare_exchange_n(&trying, &one, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    u8* m = tls();
    u32 kept[64];
    for (u32 k = 0; k < 64; k++) kept[k] = rd32(m + 4 * k);
    void** functions = logo_done ? 0 : nnAmGetApplicationFunctions();
    if (functions && *functions) {
        logo_done = 1;
        nnOeFinishStartupLogo();
    } else {
        __atomic_store_n(&logo_start, now - (LOGO_SECONDS - 1) * (u64)second, __ATOMIC_RELAXED);
    }
    for (u32 k = 0; k < 64; k++) put32(m + 4 * k, kept[k]);
    __atomic_store_n(&trying, 0, __ATOMIC_RELEASE);
}
/// SM's answer giving the SDK its applet session.
static void logoNoteService(const char* name, const u8* m) {
    if (logo_session || !same8(name, "appletOE") || !(rd32(m + 4) >> 31)) return;
    const u32 special = rd32(m + 8);
    if (special >> 5 & 15) logo_session = rd32(m + 12 + ((special & 1) ? 8 : 0) + 4 * (special >> 1 & 15));
}

/// A request sent to the kernel. When it asked SM for a service (in either
/// form) and SM refused it, the answer is made over into a session of the
/// module's, if the service is one to stand in for.
#ifdef STANDIN_LANGUAGE
/* Only the answer to a call that handed back a language code is touched: the
 * "SFCO" header is where every cmif reply puts it, the out data starts 16 bytes
 * after it, and a failed call (result != 0) is left alone. Anything that isn't
 * already a console language code is not a language answer, so it is not
 * changed either: that keeps this off every other call in the process. */
static void overrideLanguage(u8* m, u64 size) {
    char want[8];
    if (!standinLang.code[0]) return;
    for (u32 k = 0; k < 8; k++) want[k] = standinLang.code[k];
    if (!want[0]) return;
    for (u32 o = 8; o + 24 <= 0xF0 && o + 24 <= size; o += 4) {
        if (rd32(m + o) != 0x4F434653u) continue; /* "SFCO" */
        if (rd32(m + o + 8) != 0) return;         /* the call itself failed */
        u8* out = m + o + 16;
        if (out - m + 8 > (s64)size || !langHere(out, 8)) return;
        for (u32 k = 0; k < 8; k++) out[k] = want[k];
        return;
    }
}
#endif

static u32 sendReal(u8* m, u64 size, u32 h, int user_buffer) {
    const u32 type = rd32(m) & 0xFFFF;
    const u8* q = payload(m, "SFCI");
    char name[9] = {0};
    int asks = 0;
    if (!q && type == 17) {  // TIPC: sm's GetServiceHandle, the name at the eighth byte
        asks = 1;
        for (u32 k = 0; k < 8; k++) name[k] = (char)m[8 + k];
    } else if (q && (type == 4 || type == 6) && rd32(q + 8) == 1 && q + 24 <= m + 0x100) {
        asks = 1;
        for (u32 k = 0; k < 8; k++) name[k] = (char)q[16 + k];
    }
    const int logo = logo_session && (!logo_done || logo_mine) ? logoAsked(m, h) : 0;
    if (logo == 3 && __atomic_exchange_n(&logo_done, 1, __ATOMIC_ACQ_REL) && logo_mine) {
        static const u8 nothing[4];
        saveAnswerDomain(m, 0, nothing, 4, 0);
        return 0;
    }
    const u32 rc = user_buffer ? svcSendSyncRequestWithUserBuffer(m, size, h) : svcSendSyncRequest(h);
#ifdef STANDIN_LANGUAGE
    if (!rc) overrideLanguage(m, size);
#endif
    if (!rc && logo) logoAnswered(m, logo);
    if (!logo_done && logo_functions) logoEnd();
    else if (!logo_done && !logo_session && logo_start && nnOeFinishStartupLogo && nnAmGetApplicationFunctions) logoEndBySdk();
    if (rc || !asks) return rc;
    const u8* answer = payload(m, "SFCO");
    const u32 said = q ? (answer ? rd32(answer + 8) : 0) : shortResult(m);
    if (!said) logoNoteService(name, m);
    if (!said) aocNoteService(name, m);  // (the add-on content service's session, given: its requests are the module's to see)
    if (!said) romNoteService(name, m);  // (fsp-srv's, for a prepared game: its data storage is the module's to give)
    if (RESULT_VALUE(said) != 0x1015) return rc;
    for (u32 k = 0; k < 8; k++)
        if (name[k] && (name[k] < 0x20 || name[k] >= 0x7F)) return rc;
    if (!name[0] || neverStood(name) || otherFormLikely(name)) return rc;

    u32 index = __atomic_load_n(&stood_count, __ATOMIC_RELAXED);
    int claimed = 0;
    while (index < STOOD) {
        if (__atomic_compare_exchange_n(&stood_count, &index, index + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            claimed = 1;
            break;
        }
    }
    if (!claimed) return rc;
    for (u32 k = 0; k < 9; k++) stood[index].name[k] = name[k];
    const u32 mine = stoodHandle();
    stoodSet(mine, 'n', index);
    // SM's answer as the SDK asked: a handle, and "done".
    zero(m, 0x100);
    put32(m + 8, 1u << 5), put32(m + 12, mine);
    if (q) put32(m + 4, 0x80000000u | 8), put32(m + 16, 0x4F434653);
    else put32(m + 4, 0x80000000u | 1);
    return rc;
}

// ---- the game's saves on the SD card ---------------------------------------
// A game run in another title's place saves into that title's saves, which a
// tool then has to swap with the game's own at every start. With a folder
// written here by the tool that installs the module (standinSaves.dir, an SD
// path: the game's slot of saves, one folder per user in it), the game's own
// account saves are served from that folder instead, and the title's saves
// are never touched.
//
// The SD card is opened at start through HEN (a game's description has no SD
// permission; RO gives an attached module a HEN session, and HEN a clone of
// its file system root). Then a request to open the account save of a user
// (fsp-srv OpenSaveDataFileSystem, 51, or its read-only form, 53), or the
// game's save for the console ("device": in "<dir>/device"), is answered here
// with a file system of the module's own. What the game asks of it is
// sent on to the SD card's file system with "<dir>/<user id>" put before each
// path; the files and directories the card hands back are the card's own, so
// reads and writes go straight to it. Whether the SDK speaks to fsp-srv as a
// domain (objects are numbers in one session) or not (objects are sessions) is
// told from each request, and both are served.
//
// Other save data (cache, BCAT, temporary, another program's) and
// everything else go to fsp-srv as before. The tool no longer swaps the
// saves when it sets a folder, so the module must not let the game reach the
// title's own: when a folder is set and the SDK's calls couldn't be patched,
// the game is ended as it starts (standinInit); when the card can't be
// opened, the account save is answered "not there".
__attribute__((used, visibility("hidden"))) volatile struct {
    char magic[16];
    char dir[0x200];
    u64 title;  // the game's own id, for a save asked by id (0: not told)
} standinSaves = {"NX2STANDIN-SAV1", {0}, 0};

#define SAVE_HANDLE(h) (((u32)(h) & 0xF0000000u) == 0x50000000u)
#define SAVE_OBJECT(id) (((u32)(id) & 0xFFFF0000u) == 0x4E580000u)
#define SAVE_SLOTS 192
#define SAVE_USERS 8
#define SAVE_NONE 0x7D402u  // 2002-1002, the file system's "not there"
enum { SaveFree, SaveFs, SaveObject };
static struct {
    u8 kind;
    u8 user;
    Handle real;  // SaveObject: the card's file or directory
} save_slots[SAVE_SLOTS];
static struct {
    u64 lo, hi;
    u8 ready;            // its folder is on the card
    char prefix[0x230];  // "<dir>/<user id>"
} save_users[SAVE_USERS];
static u32 save_user_count;
static Handle save_sd;  // the SD card's file system
static int save_state;  // 0: no folder set; 1: served; 2: a folder set, and the card not reached
static u8 save_lock;

static void saveTake(void) {
    // (a moment's sleep after a few tries: a yield alone never lets a thread of lower priority on the same core go on)
    for (u32 tries = 0; __atomic_test_and_set(&save_lock, __ATOMIC_ACQUIRE); tries++) svcSleepThread(tries < 4 ? 0 : 100000);
}
static void saveGive(void) { __atomic_clear(&save_lock, __ATOMIC_RELEASE); }
static u64 rd64(const u8* p) { return (u64)rd32(p) | (u64)rd32(p + 4) << 32; }

/// A directory made on the card; its result (there already: 2002-0002). Uses
/// the thread's message buffer: only called when the game's request in it has
/// been read.
__attribute__((noinline)) static Result saveMkdir(const char* path) {
    char p[0x301];
    u32 n = 0;
    for (; path[n] && n < sizeof p - 1; n++) p[n] = path[n];
    for (u32 k = n; k < sizeof p; k++) p[k] = 0;
    Service sd;
    serviceCreate(&sd, save_sd);
    return serviceDispatch(&sd, 2, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In}, .buffers = {{p, sizeof p}});
}

/// The user's folder: its place in save_users, or -1. Made on the card; a
/// folder that can't be made isn't served (and is tried again when asked).
static int saveUser(u64 lo, u64 hi) {
    saveTake();
    int at = -1;
    for (u32 k = 0; k < save_user_count; k++)
        if (save_users[k].lo == lo && save_users[k].hi == hi) at = (int)k;
    if (at < 0 && save_user_count < SAVE_USERS) {
        at = (int)save_user_count++;
        char* p = save_users[at].prefix;
        u32 n = 0;
        for (; standinSaves.dir[n] && n < sizeof standinSaves.dir - 1; n++) p[n] = standinSaves.dir[n];
        p[n++] = '/';
        if (lo | hi) {
            for (int half = 0; half < 2; half++)
                for (int shift = 60; shift >= 0; shift -= 4) p[n++] = "0123456789abcdef"[((half ? lo : hi) >> shift) & 15];
        } else {  // (the game's save for the console, no user's)
            for (const char* name = "device"; *name; name++) p[n++] = *name;
        }
        p[n] = 0;
        save_users[at].lo = lo, save_users[at].hi = hi, save_users[at].ready = 0;
    }
    const int ready = at >= 0 && save_users[at].ready;
    saveGive();
    if (at < 0) return -1;
    if (!ready) {
        const Result rc = saveMkdir(save_users[at].prefix);
        if (R_FAILED(rc) && RESULT_VALUE(rc) != 0x402) return -1;
        save_users[at].ready = 1;
    }
    return at;
}

static int saveSlot(u8 kind, u8 user, Handle real) {
    saveTake();
    int at = -1;
    for (int k = 0; k < SAVE_SLOTS && at < 0; k++)
        if (save_slots[k].kind == SaveFree) at = k;
    if (at >= 0) save_slots[at].kind = kind, save_slots[at].user = user, save_slots[at].real = real;
    saveGive();
    return at;
}

/// The data of a request: where it starts (16-aligned from the message).
static u8* saveData(u8* m, const HipcParsedRequest* req) {
    const u8* d = (const u8*)req->data.data_words;
    return m + (((u64)(d - m) + 15) & ~15ull);
}

/// The paths of a request to the save's file system (its pointer buffers),
/// given the user's folder before them. At most two (a rename's). 0 when one
/// doesn't fit: the request is then not sent on (cut short, it would name
/// another file).
static int savePaths(HipcParsedRequest* req, const char* prefix, char (*paths)[0x301]) {
    const u32 count = req->meta.num_send_statics < 2 ? req->meta.num_send_statics : 2;
    for (u32 k = 0; k < count; k++) {
        HipcStaticDescriptor* desc = &req->data.send_statics[k];
        const char* said = hipcGetStaticAddress(desc);
        const u64 size = hipcGetStaticSize(desc);
        char* p = paths[k];
        u32 n = 0;
        for (; prefix[n] && n < 0x300; n++) p[n] = prefix[n];
        // (the save's root, "/", is the user's folder itself)
        const int root = said && size >= 2 && said[0] == '/' && !said[1];
        for (u64 j = 0; said && !root && j < size && said[j]; j++) {
            if (n >= 0x300) return 0;
            p[n++] = said[j];
        }
        for (u32 j = n; j < 0x301; j++) p[j] = 0;
        *desc = hipcMakeSendStatic(p, 0x301, (u8)desc->index);
    }
    return 1;
}

/// An answer with no domain: a result, and a session when there is one.
static void saveAnswerPlain(u8* m, u32 result, u32 session) {
    zero(m, 0x100);
    if (session) {
        put32(m + 4, 0x80000000u | 8), put32(m + 8, 1u << 5), put32(m + 12, session);
    } else {
        put32(m + 4, 6);
    }
    put32(m + 16, SFCO), put32(m + 24, result);
}
/// An answer in a domain: a result, what it carries, and an object's number
/// when there is one (right after the answer's header).
static void saveAnswerDomain(u8* m, u32 result, const u8* raw, u32 raw_size, u32 object) {
    zero(m, 0x100);
    if (raw_size > 0xD0) raw_size = 0xD0;
    put32(m + 16, object ? 1 : 0);
    put32(m + 32, SFCO), put32(m + 40, result);
    for (u32 k = 0; k < raw_size && !object; k++) m[48 + k] = raw[k];
    if (object) put32(m + 48, object);
    put32(m + 4, (8 + 16 + 16 + (object ? 4 : raw_size) + 3) / 4);
}

/// Whether what follows a request's header opens the account save of a user:
/// the space (1, the user's), then the save's attribute: the program at 0 (the
/// game itself: none, or its own id), the user at 8, its kind at 0x20 (1, an
/// account's), its rank and index at 0x21 and 0x22 (none).
static int saveAsked(const u8* raw, u64* lo, u64* hi) {
    const u8* attr = raw + 8;
    const u64 program = rd64(attr);
    *lo = rd64(attr + 8), *hi = rd64(attr + 16);
    // (kind 1, a user's; kind 3, the console's, which names no user)
    return raw[0] == 1 && (attr[0x20] == 1 ? (*lo | *hi) != 0 : attr[0x20] == 3 && !(*lo | *hi)) && !attr[0x21] && !attr[0x22] && !attr[0x23] &&
           (!program || !standinSaves.title || program == standinSaves.title);
}

static u32 saveSend(u8* m, u64 size, Handle to, int user_buffer) {
    return user_buffer ? svcSendSyncRequestWithUserBuffer(m, size, to) : svcSendSyncRequest(to);
}

/// A request to one of the module's objects in the game's fsp-srv domain,
/// sent to the card's own object without the domain's header, and its answer
/// made a domain's again.
__attribute__((noinline)) static u32 saveDomain(u8* m, u64 size, int user_buffer, HipcParsedRequest* req, u8* d, u32 object) {
    const u32 at = object & 0xFFFF;
    if (at >= SAVE_SLOTS || save_slots[at].kind == SaveFree) {
        saveAnswerDomain(m, SAVE_NONE, 0, 0, 0);
        return 0;
    }
    char paths[2][0x301];
    const int fs = save_slots[at].kind == SaveFs;
    const Handle real = fs ? save_sd : save_slots[at].real;
    // the domain's 16 bytes out: what follows them moved down, four words fewer
    u32 lists = req->meta.num_recv_statics;
    if (lists == HIPC_AUTO_RECV_STATIC) lists = 1;
    u8* end = (u8*)req->data.data_words + 4 * req->meta.num_data_words + 8 * lists;
    const u64 limit = user_buffer ? size : 0x100;
    if (end > m + limit || d + 32 > end || req->meta.num_data_words < 8 ||
        (fs && !savePaths(req, save_users[save_slots[at].user % SAVE_USERS].prefix, paths))) {
        saveAnswerDomain(m, SAVE_NONE, 0, 0, 0);
        return 0;
    }
    const u32 token = rd32(d + 12);  // (a request with a context: its token goes with it)
    for (u8* p = d; p + 16 < end; p++) p[0] = p[16];
    put32(d + 12, token);
    u32 w1 = rd32(m + 4);
    const u32 list_at = w1 >> 20 & 0x7FF;  // (where the receive list is, in words, when the SDK says so)
    w1 = (w1 & ~0x3FFu) | ((req->meta.num_data_words - 4) & 0x3FF);
    if (list_at >= 4) w1 = (w1 & ~(0x7FFu << 20)) | (list_at - 4) << 20;
    put32(m + 4, w1);
    const u32 rc = saveSend(m, size, real, user_buffer);
    if (rc) return rc;
    const HipcResponse answer = hipcParseResponse(m);
    const u8* words = (const u8*)answer.data_words;
    const u8* s = m + (((u64)(words - m) + 15) & ~15ull);
    u8 raw[0xD0];
    u32 result = SAVE_NONE, made = 0, raw_size = 0;
    if (s + 16 <= m + limit && rd32(s) == SFCO) {
        result = rd32(s + 8);
        const s64 had = (s64)answer.num_data_words * 4 - (s64)(s - words) - 16;
        raw_size = had < 0 ? 0 : had > (s64)sizeof raw ? (u32)sizeof raw : (u32)had;
        if (s + 16 + raw_size > m + limit) raw_size = 0;
        for (u32 k = 0; k < raw_size; k++) raw[k] = s[16 + k];
    }
    if (answer.num_move_handles) {
        const Handle given = answer.move_handles[0];
        const int slot = result ? -1 : saveSlot(SaveObject, 0, given);
        if (slot < 0) {
            svcCloseHandle(given);
            if (!result) result = SAVE_NONE;
        } else {
            made = 0x4E580000u | (u32)slot;
        }
    }
    saveAnswerDomain(m, result, raw, raw_size, made);
    return 0;
}

/// A request to the save's file system as a session of its own: its paths
/// given the user's folder, and sent to the card's file system as it is.
/// The session's own commands are answered here, since the card's file system
/// is one session shared by every user's save: a copy of the session is
/// another of the module's (the same user), how large a buffer it takes is
/// the card's to say, and it is never made a domain.
/// (Apart, as saveDomain is, so that the room for the paths is taken from the
/// stack only when a save is really asked of.)
__attribute__((noinline)) static u32 saveSession(u8* m, u64 size, int user_buffer, u32 at) {
    HipcParsedRequest req = hipcParseRequest(m);
    const u32 type = req.meta.type;
    if (type == 5 || type == 7) {
        const u8* d = saveData(m, &req);
        const u32 cmd = d + 16 <= m + (user_buffer ? size : 0x100) && rd32(d) == SFCI ? rd32(d + 8) : ~0u;
        if (cmd == 3) return saveSend(m, size, save_sd, user_buffer);
        if (cmd == 2 || cmd == 4) {
            const int slot = saveSlot(SaveFs, save_slots[at].user, 0);
            if (slot < 0) saveAnswerPlain(m, SAVE_NONE, 0);
            else saveAnswerPlain(m, 0, 0x50000000u | (u32)slot);
            return 0;
        }
        saveAnswerPlain(m, SAVE_NONE, 0);
        return 0;
    }
    char paths[2][0x301];
    if (!savePaths(&req, save_users[save_slots[at].user % SAVE_USERS].prefix, paths)) {
        saveAnswerPlain(m, SAVE_NONE, 0);
        return 0;
    }
    return saveSend(m, size, save_sd, user_buffer);
}

/// A request the SDK sends, looked at for the saves. 1: answered here (*out is
/// what the system call returns); 0: not the module's.
__attribute__((noinline)) static int savesTry(u8* m, u64 size, u32 h, int user_buffer, u32* out) {
    if (!save_state) return 0;
    const u32 type = rd32(m) & 0xFFFF;
    if (SAVE_HANDLE(h)) {  // the save's file system, as a session of its own
        const u32 at = h & 0xFFFF;
        if (type == 2 || at >= SAVE_SLOTS || save_slots[at].kind != SaveFs) {
            *out = 0xF601;
            return 1;
        }
        *out = saveSession(m, size, user_buffer, at);
        return 1;
    }
    if (type != 4 && type != 6) return 0;
    HipcParsedRequest req = hipcParseRequest(m);
    u8* d = saveData(m, &req);
    const u8* end = (const u8*)req.data.data_words + 4 * req.meta.num_data_words;
    if (end > m + (user_buffer ? size : 0x100) || d + 16 > end) return 0;
    // (a request to open a save brings nothing but its numbers: no buffer, no handle, no process id)
    const int bare = !(rd32(m) >> 16) && !(rd32(m + 4) >> 31);
    u64 lo, hi;
    if (rd32(d) == SFCI) {  // no domain
        const u32 cmd = rd32(d + 8);
        if ((cmd != 51 && cmd != 53) || !bare || d + 16 + 0x48 > end || d + 16 + 0x48 + 16 < end || !saveAsked(d + 16, &lo, &hi)) return 0;
        const int user = save_state == 1 ? saveUser(lo, hi) : -1;
        const int slot = user < 0 ? -1 : saveSlot(SaveFs, (u8)user, 0);
        if (slot < 0) saveAnswerPlain(m, SAVE_NONE, 0);
        else saveAnswerPlain(m, 0, 0x50000000u | (u32)slot);
        *out = 0;
        return 1;
    }
    if (d[0] == 2 && SAVE_OBJECT(rd32(d + 4))) {  // an object of the module's closed
        const u32 at = rd32(d + 4) & 0xFFFF;
        if (at < SAVE_SLOTS) {
            saveTake();
            const u8 kind = save_slots[at].kind;
            const Handle real = save_slots[at].real;
            save_slots[at].kind = SaveFree;
            saveGive();
            if (kind == SaveObject) svcCloseHandle(real);
        }
        zero(m, 0x100);
        *out = 0;
        return 1;
    }
    if (d[0] != 1 || d + 32 > end || rd32(d + 16) != SFCI) return 0;
    const u32 object = rd32(d + 4);
    if (SAVE_OBJECT(object)) {
        *out = saveDomain(m, size, user_buffer, &req, d, object);
        return 1;
    }
    const u32 cmd = rd32(d + 24);
    // (in a domain: no object brought, and the header's own count of what follows it: the request's 16 bytes and the 0x48)
    if ((cmd != 51 && cmd != 53) || !bare || d[1] || (d[2] | d[3] << 8) != 0x58 || d + 32 + 0x48 > end || !saveAsked(d + 32, &lo, &hi)) return 0;
    const int user = save_state == 1 ? saveUser(lo, hi) : -1;
    const int slot = user < 0 ? -1 : saveSlot(SaveFs, (u8)user, 0);
    if (slot < 0) saveAnswerDomain(m, SAVE_NONE, 0, 0, 0);
    else saveAnswerDomain(m, 0, 0, 0, 0x4E580000u | (u32)slot);
    *out = 0;
    return 1;
}

// ---- the game's add-on content on the SD card -------------------------------
// A game run in another title's place asks the system for its add-on content
// and is told of that title's (most often none). With the list written here by
// the tool that installs the module (standinAoc: the game's aoc folder on the
// card, its id, and the indexes of the add-ons in that folder, each one
// <dir>/<its 16-digit id>/romfs.bin, a RomFS image), the game is told of those
// instead, and given them:
//
// - aoc:u (the session SM gave the SDK, seen as it is given, and that session
//   made a domain or copied): how many (2, or 0 by the game's id), which (3, 1),
//   the first id (5, 4: the game's own id + 0x1000), prepare (7, 6), mounted
//   and unmounted (11, 12) and the mount status (50) are answered here; "the
//   list changed" (8, 10) is an event of the module's that never signals.
//   Anything else goes to the service.
// - fsp-srv OpenDataStorageByDataId (202) for one of those ids (by the game's
//   base or the title's: the SDK adds the index to the base it was told) is
//   answered with a storage of the module's own. Its reads (IStorage 0) are
//   sent to that file on the card as the file's reads (IFile 0), straight into
//   the game's buffer; its size (4) is the file's; flush and the rest are done
//   with nothing. Each file is opened once, at its first storage, and kept.
//
// Nothing is answered when the list is empty, or the card couldn't be opened:
// the game gets the title's add-on content then, as before.
#define AOC_MOST 1024
__attribute__((used, visibility("hidden"))) volatile struct {
    char magic[16];
    char dir[0x200];  // the game's aoc folder on the card ("/nx2-flow/games/<game>/aoc"), without "sdmc:"
    u64 title;        // the game's own id: its add-ons' ids are (title & ~0xFFF) + 0x1000 + index
    u32 count;
    u32 reserved;
    u16 indexes[AOC_MOST];  // the add-ons in that folder, by index (1 to 0xFFF), in order
} standinAoc = {"NX2STANDIN-AOC1", {0}, 0, 0, 0, {0}};

#define AOC_HANDLE(h) (((u32)(h) & 0xFFFF0000u) == 0x51000000u)
#define AOC_OBJECT(id) (((u32)(id) & 0xFFFF0000u) == 0x4E410000u)
#define AOC_STORAGES 64
#define AOC_SESSIONS 8
#define AOC_RANGE 0x2EE202u  // fs: out of range
static int aoc_state;  // 1: the game's add-on content answered
static u64 aoc_title, aoc_base, aoc_donor, aoc_donor_base;
static u32 aoc_count;
static u16 aoc_index[AOC_MOST];
static char aoc_dir[0x200];
static struct {
    Handle file;
    s64 size;
    u8 state;  // 0: not opened yet; 1: open; 2: couldn't be opened
} aoc_files[AOC_MOST];
static struct {
    u32 handle;  // a session of aoc:u (0: a free place)
    u32 root;    // the manager's object in it, once a domain (0: not one)
} aoc_sessions[AOC_SESSIONS];
static struct {
    u16 place;  // in aoc_index
    u8 used;
} aoc_storages[AOC_STORAGES];
static u8 aoc_lock;

static void aocTake(void) {
    for (u32 tries = 0; __atomic_test_and_set(&aoc_lock, __ATOMIC_ACQUIRE); tries++) svcSleepThread(tries < 4 ? 0 : 100000);
}
static void aocGive(void) { __atomic_clear(&aoc_lock, __ATOMIC_RELEASE); }

static void aocSessionAdd(u32 h, u32 root) {
    if (!h) return;
    aocTake();
    int at = -1;
    for (int k = 0; k < AOC_SESSIONS && at < 0; k++)
        if (aoc_sessions[k].handle == h) at = k;
    for (int k = 0; k < AOC_SESSIONS && at < 0; k++)
        if (!aoc_sessions[k].handle) at = k;
    if (at >= 0) aoc_sessions[at].handle = h, aoc_sessions[at].root = root;
    aocGive();
}
static int aocSessionFind(u32 h, u32* root) {
    for (int k = 0; k < AOC_SESSIONS; k++)
        if (h && aoc_sessions[k].handle == h) {
            *root = aoc_sessions[k].root;
            return k;
        }
    return -1;
}
static void aocSessionDrop(u32 h) {
    if (!aoc_state) return;
    aocTake();
    for (int k = 0; k < AOC_SESSIONS; k++)
        if (h && aoc_sessions[k].handle == h) aoc_sessions[k].handle = 0, aoc_sessions[k].root = 0;
    aocGive();
}

/// SM's answer giving the SDK a session: kept when the service is aoc:u.
static void aocNoteService(const char* name, const u8* m) {
    if (aoc_state != 1 || !same8(name, "aoc:u")) return;
    if (!(rd32(m + 4) >> 31)) return;
    const u32 special = rd32(m + 8);
    if (!(special >> 5 & 15)) return;
    aocSessionAdd(rd32(m + 12 + ((special & 1) ? 8 : 0) + 4 * (special >> 1 & 15)), 0);
}

/// Where a request's data starts (16-aligned from the message), and *end, where it ends.
static u32 aocData(const u8* m, u32* end) {
    const u32 w0 = rd32(m), w1 = rd32(m + 4);
    u32 o = 8;
    if (w1 >> 31) {
        const u32 special = rd32(m + 8);
        o = 12 + ((special & 1) ? 8 : 0) + 4 * ((special >> 1 & 15) + (special >> 5 & 15));
    }
    o += 8 * (w0 >> 16 & 15) + 12 * ((w0 >> 20 & 15) + (w0 >> 24 & 15) + (w0 >> 28 & 15));
    *end = o + 4 * (w1 & 0x3FF);
    return (o + 15) & ~15u;
}
/// The first buffer a request brings to receive into (its address, size and mode); 0 when it brings none.
static int aocRecvBuffer(const u8* m, u64* addr, u64* size, u32* mode) {
    const u32 w0 = rd32(m), w1 = rd32(m + 4);
    if (!(w0 >> 24 & 15)) return 0;
    u32 o = 8;
    if (w1 >> 31) {
        const u32 special = rd32(m + 8);
        o = 12 + ((special & 1) ? 8 : 0) + 4 * ((special >> 1 & 15) + (special >> 5 & 15));
    }
    o += 8 * (w0 >> 16 & 15) + 12 * (w0 >> 20 & 15);
    if (o + 12 > 0x100) return 0;
    const u32 w = rd32(m + o + 8);
    *size = rd32(m + o) | (u64)(w >> 24 & 15) << 32;
    *addr = rd32(m + o + 4) | (u64)(w >> 28 & 15) << 32 | (u64)(w >> 2 & 0x3FFFFF) << 36;
    *mode = w & 3;
    return 1;
}

/// An answer as a service's: a result and what it carries, a handle to copy (an event), and a session (with no domain) or an
/// object (in one).
static void aocAnswer(u8* m, int domain, u32 result, const void* raw, u32 raw_size, u32 copy, u32 session) {
    const u8* r = (const u8*)raw;
    zero(m, 0x100);
    if (raw_size > 0x80) raw_size = 0x80;
    const u32 move = !domain && session;
    u32 o = 8;
    if (copy || move) {
        put32(m + 8, (copy ? 1u : 0) << 1 | (move ? 1u : 0) << 5);
        o = 12;
        if (copy) put32(m + o, copy), o += 4;
        if (move) put32(m + o, session), o += 4;
    }
    u8* const start = m + ((o + 15) & ~15u);
    u8* d = start;
    if (domain) put32(d, session ? 1 : 0), d += 16;
    put32(d, SFCO), put32(d + 8, result), d += 16;
    for (u32 k = 0; k < raw_size; k++) d[k] = r[k];
    d += raw_size;
    if (domain && session) put32(d, session), d += 4;
    // (as the system's services count it: the data and 16 bytes for its alignment)
    put32(m + 4, ((copy || move) ? 0x80000000u : 0) | (16 + (u32)(d - start)) / 4);
}

static int aocMine(u64 id) { return id && (id == aoc_title || id == aoc_donor); }

/// A request to the add-on content manager (q: its "SFCI"). 1: answered here; 0: for the service.
static int aocManager(u8* m, const u8* q, int domain, u32* out) {
    const u32 cmd = rd32(q + 8);
    const u8* raw = q + 16;
    u8 said[8] = {0};
    u32 said_size = 0, copy = 0;
    switch (cmd) {
    case 0:  // CountAddOnContentByApplicationId
        if (!aocMine(rd64(raw))) return 0;
        // fall through
    case 2:  // CountAddOnContent
        put32(said, aoc_count), said_size = 4;
        break;
    case 1:  // ListAddOnContentByApplicationId(offset, count, id)
        if (!aocMine(rd64(raw + 8))) return 0;
        // fall through
    case 3: {  // ListAddOnContent(offset, count): the indexes, into the buffer
        const s32 from = (s32)rd32(raw), want = (s32)rd32(raw + 4);
        u64 addr = 0, size = 0;
        u32 mode, n = 0;
        if (aocRecvBuffer(m, &addr, &size, &mode) && addr && from >= 0 && want > 0)
            for (u32 k = (u32)from; k < aoc_count && n < (u32)want && (n + 1) * 4 <= size; k++, n++)
                put32((u8*)(uintptr_t)addr + 4 * n, aoc_index[k]);
        put32(said, n), said_size = 4;
        break;
    }
    case 4:  // GetAddOnContentBaseIdByApplicationId
        if (!aocMine(rd64(raw))) return 0;
        // fall through
    case 5:  // GetAddOnContentBaseId
        put32(said, (u32)aoc_base), put32(said + 4, (u32)(aoc_base >> 32)), said_size = 8;
        break;
    case 6:  // PrepareAddOnContentByApplicationId(index, id)
        if (!aocMine(rd64(raw + 8))) return 0;
        break;
    case 7:    // PrepareAddOnContent(index)
    case 11:   // NotifyMountAddOnContent
    case 12:   // NotifyUnmountAddOnContent
    case 50:   // CheckAddOnContentMountStatus (the service knows nothing of these mounts: it answered 320a6 in the loader)
        break;
    case 8:    // GetAddOnContentListChangedEvent
    case 10:   // GetAddOnContentListChangedEventWithProcessId
        copy = stoodHandle();  // (one of the module's: it never signals)
        break;
    default:
        return 0;
    }
    aocAnswer(m, domain, 0, said, said_size, copy, 0);
    *out = 0;
    return 1;
}

/// A control request on a session of aoc:u: sent to the service; a domain made of it, or a copy of it, is kept too.
static u32 aocControl(u8* m, u64 size, u32 h, int user_buffer, u32 root) {
    const u8* q = payload(m, "SFCI");
    const u32 cmd = q ? rd32(q + 8) : ~0u;
    const u32 rc = saveSend(m, size, h, user_buffer);
    if (rc) return rc;
    const u8* s = payload(m, "SFCO");
    if (!s || rd32(s + 8)) return 0;
    if (cmd == 0) {  // ConvertCurrentObjectToDomain: the manager's object number
        aocSessionAdd(h, rd32(s + 16));
    } else if ((cmd == 2 || cmd == 4) && rd32(m + 4) >> 31) {  // a copy of the session
        const u32 special = rd32(m + 8);
        if (special >> 5 & 15) aocSessionAdd(rd32(m + 12 + ((special & 1) ? 8 : 0) + 4 * (special >> 1 & 15)), root);
    }
    return 0;
}

/// The add-on of an id (the game's base or the title's, and an index of the list): its place in the list, or -1.
static int aocPlace(u64 id) {
    const u64 base = id & ~0xFFFull;
    if (base != aoc_base && (!aoc_donor_base || base != aoc_donor_base)) return -1;
    const u32 index = (u32)(id & 0xFFF);
    for (u32 k = 0; k < aoc_count; k++)
        if (aoc_index[k] == index) return (int)k;
    return -1;
}

/// The add-on's file on the card, opened at its first use and kept. Uses the thread's message buffer: only called when the
/// game's request in it has been read.
__attribute__((noinline)) static int aocFile(u32 place) {
    aocTake();
    if (!aoc_files[place].state) {
        aoc_files[place].state = 2;
        char path[0x301];
        u32 n = 0;
        for (; aoc_dir[n] && n < sizeof aoc_dir - 1; n++) path[n] = aoc_dir[n];
        path[n++] = '/';
        const u64 id = aoc_base + aoc_index[place];
        for (int shift = 60; shift >= 0; shift -= 4) path[n++] = "0123456789abcdef"[(id >> shift) & 15];
        static const char file_name[] = "/romfs.bin";
        for (u32 k = 0; file_name[k]; k++) path[n++] = file_name[k];
        for (u32 k = n; k < sizeof path; k++) path[k] = 0;
        Service sd, file;
        serviceCreate(&sd, save_sd);
        const u32 mode = FsOpenMode_Read;
        if (R_SUCCEEDED(serviceDispatchIn(&sd, 8, mode, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                                          .buffers = {{path, sizeof path}}, .out_num_objects = 1, .out_objects = &file))) {
            s64 size = 0;
            if (R_SUCCEEDED(serviceDispatchOut(&file, 4, size)) && size > 0) {  // GetSize
                aoc_files[place].file = file.session, aoc_files[place].size = size, aoc_files[place].state = 1;
            } else {
                serviceClose(&file);
            }
        }
    }
    const int open = aoc_files[place].state == 1;
    aocGive();
    return open;
}

/// OpenDataStorageByDataId for one of the add-ons (q: the request's "SFCI"): a storage of the module's. 0: not one of them.
static int aocOpenStorage(u8* m, const u8* q, int domain, u32* out) {
    if (rd32(q + 8) != 202) return 0;
    const int place = aocPlace(rd64(q + 24));
    if (place < 0) return 0;
    int slot = -1;
    if (aocFile((u32)place)) {  // (the request read: the message buffer may be used)
        aocTake();
        for (int k = 0; k < AOC_STORAGES && slot < 0; k++)
            if (!aoc_storages[k].used) slot = k;
        if (slot >= 0) aoc_storages[slot].used = 1, aoc_storages[slot].place = (u16)place;
        aocGive();
    }
    if (slot < 0) aocAnswer(m, domain, SAVE_NONE, 0, 0, 0, 0);
    else aocAnswer(m, domain, 0, 0, 0, 0, (domain ? 0x4E410000u : 0x51000000u) | (u32)slot);
    *out = 0;
    return 1;
}

static void aocStorageFree(u32 slot) {
    if (slot >= AOC_STORAGES) return;
    aocTake();
    aoc_storages[slot].used = 0;
    aocGive();
}

/// A request to one of the module's storages (q: its "SFCI"). What the system call returns.
__attribute__((noinline)) static u32 aocStorage(u8* m, u64 size, int user_buffer, u32 slot, const u8* q, int domain) {
    if (slot >= AOC_STORAGES || !aoc_storages[slot].used) {
        aocAnswer(m, domain, SAVE_NONE, 0, 0, 0, 0);
        return 0;
    }
    const u32 place = aoc_storages[slot].place;
    const s64 whole = aoc_files[place].size;
    const u32 cmd = rd32(q + 8);
    if (cmd == 0) {  // Read(offset, size), into the buffer
        const s64 offset = (s64)rd64(q + 16), want = (s64)rd64(q + 24);
        u64 addr = 0, room = 0;
        u32 mode = 0;
        const int has = aocRecvBuffer(m, &addr, &room, &mode);
        if (!has || offset < 0 || want < 0 || (u64)want > room || offset > whole || want > whole - offset) {
            aocAnswer(m, domain, AOC_RANGE, 0, 0, 0, 0);
            return 0;
        }
        if (!want) {
            aocAnswer(m, domain, 0, 0, 0, 0, 0);
            return 0;
        }
        // the card's file read (IFile Read: option, offset, size; the bytes read), into the game's buffer as the game gave it
        zero(m, 0x100);
        put32(m, 4 | 1u << 24);
        put32(m + 4, (16 + 16 + 24) / 4);
        put32(m + 8, (u32)want), put32(m + 12, (u32)addr);
        put32(m + 16, mode | (u32)(addr >> 36 & 0x3FFFFF) << 2 | (u32)((u64)want >> 32 & 15) << 24 | (u32)(addr >> 32 & 15) << 28);
        put32(m + 32, SFCI);
        put32(m + 56, (u32)offset), put32(m + 60, (u32)((u64)offset >> 32));
        put32(m + 64, (u32)want), put32(m + 68, (u32)((u64)want >> 32));
        const u32 rc = saveSend(m, size, aoc_files[place].file, user_buffer);
        const u8* s = rc ? 0 : payload(m, "SFCO");
        u32 result = s ? rd32(s + 8) : SAVE_NONE;
        if (!result && rd64(s + 16) != (u64)want) result = AOC_RANGE;
        aocAnswer(m, domain, result, 0, 0, 0, 0);
        return 0;
    }
    if (cmd == 4) {  // GetSize
        u8 said[8];
        put32(said, (u32)whole), put32(said + 4, (u32)((u64)whole >> 32));
        aocAnswer(m, domain, 0, said, 8, 0, 0);
        return 0;
    }
    // (flush, and the rest: done, with nothing, as the loader answers them)
    static const u8 nothing[0x40];
    aocAnswer(m, domain, 0, nothing, sizeof nothing, 0, 0);
    return 0;
}

/// A storage of the module's as a session of its own (handle h).
__attribute__((noinline)) static u32 aocStorageSession(u8* m, u64 size, int user_buffer, u32 slot) {
    const u32 type = rd32(m) & 0xFFFF;
    if (type == 2 || slot >= AOC_STORAGES || !aoc_storages[slot].used) return 0xF601;
    u32 end;
    const u32 at = aocData(m, &end);
    const u8* d = m + at;
    const int read = at + 16 <= 0x100 && rd32(d) == SFCI;
    if (type == 5 || type == 7) {
        const u32 cmd = read ? rd32(d + 8) : ~0u;
        if (cmd == 3) return saveSend(m, size, save_sd, user_buffer);  // (how large a buffer: the card's to say)
        if (cmd == 2 || cmd == 4) {  // a copy: another storage of the same add-on
            int copy = -1;
            aocTake();
            for (int k = 0; k < AOC_STORAGES && copy < 0; k++)
                if (!aoc_storages[k].used) copy = k;
            if (copy >= 0) aoc_storages[copy].used = 1, aoc_storages[copy].place = aoc_storages[slot].place;
            aocGive();
            saveAnswerPlain(m, copy < 0 ? SAVE_NONE : 0, copy < 0 ? 0 : 0x51000000u | (u32)copy);
            return 0;
        }
        saveAnswerPlain(m, SAVE_NONE, 0);
        return 0;
    }
    if (!read) {
        aocAnswer(m, 0, SAVE_NONE, 0, 0, 0, 0);
        return 0;
    }
    return aocStorage(m, size, user_buffer, slot, d, 0);
}

// ---- the device's save, where the title may not open one ----------------------
// A game may open its device save (fsp-srv 51 or 53, the user's space, kind 3,
// no user) even when it has none (its control data giving it no size): on its
// own console it is told "not there" (2002-1002), and goes on. A title that
// doesn't have the file system's DeviceSaveData permission is told "permission
// denied" (2002-6400) instead, and such a game aborts as it starts. That answer
// is made the console's "not there" here: the request is sent as it is, so a
// title that may open it gets its own answer. Only with the saves not served
// from the card: there the game has a device save of its own (savesTry).
#define FS_DENIED 0x320002u  // 2002-6400, the file system's "permission denied"

/// Whether the 0x48 bytes of an open-save request ask for the game's device save.
static int deviceAsked(const u8* raw) {
    const u8* attr = raw + 8;
    const u64 program = rd64(attr);
    return raw[0] == 1 && attr[0x20] == 3 && !(rd64(attr + 8) | rd64(attr + 16)) &&
           (!program || program == standinSaves.title || program == standinAoc.title);
}

/// A request that opens the device save, sent; a refusal for the permission
/// made "not there". 1: done here (*out is what the system call returns).
__attribute__((noinline)) static int deviceTry(u8* m, u64 size, u32 h, int user_buffer, u32* out) {
    if (save_state) return 0;  // (the saves are on the card: savesTry answers it, with the game's own)
    const u32 type = rd32(m) & 0xFFFF;
    if (type != 4 && type != 6) return 0;
    HipcParsedRequest req = hipcParseRequest(m);
    u8* d = saveData(m, &req);
    const u8* end = (const u8*)req.data.data_words + 4 * req.meta.num_data_words;
    if (end > m + (user_buffer ? size : 0x100) || d + 16 > end) return 0;
    if ((rd32(m) >> 16) || (rd32(m + 4) >> 31)) return 0;  // (it brings nothing but its numbers)
    int domain;
    if (rd32(d) == SFCI) {
        const u32 cmd = rd32(d + 8);
        if ((cmd != 51 && cmd != 53) || d + 16 + 0x48 > end || !deviceAsked(d + 16)) return 0;
        domain = 0;
    } else {
        if (d[0] != 1 || d + 32 + 0x48 > end || rd32(d + 16) != SFCI) return 0;
        const u32 cmd = rd32(d + 24);
        if ((cmd != 51 && cmd != 53) || !deviceAsked(d + 32)) return 0;
        domain = 1;
    }
    const u32 rc = sendReal(m, size, h, user_buffer);
    *out = rc;
    if (rc) return 1;
    // the answer's result: right after its "SFCO" (in a domain, after the domain's 16 bytes)
    for (u32 at = 8; at + 12 <= 0x40; at += 4) {
        if (rd32(m + at) != SFCO) continue;
        if (RESULT_VALUE(rd32(m + at + 8)) == FS_DENIED) {
            if (domain) saveAnswerDomain(m, SAVE_NONE, 0, 0, 0);
            else saveAnswerPlain(m, SAVE_NONE, 0);
        }
        break;
    }
    return 1;
}

/// A request the SDK sends, looked at for the add-on content. 1: answered here (*out is what the system call returns); 0: not
/// the module's.
__attribute__((noinline)) static int aocTry(u8* m, u64 size, u32 h, int user_buffer, u32* out) {
    if (aoc_state != 1) return 0;
    if (AOC_HANDLE(h)) {
        *out = aocStorageSession(m, size, user_buffer, h & 0xFFFF);
        return 1;
    }
    const u32 type = rd32(m) & 0xFFFF;
    u32 root = 0;
    const int manager = aocSessionFind(h, &root) >= 0;
    if (manager && (type == 5 || type == 7)) {
        *out = aocControl(m, size, h, user_buffer, root);
        return 1;
    }
    if (type != 4 && type != 6) return 0;
    u32 end;
    const u32 at = aocData(m, &end);
    if (at + 48 > 0x100 || end > (user_buffer ? size : 0x100) || at + 16 > end) return 0;
    u8* d = m + at;
    if (rd32(d) == SFCI) {  // no domain
        if (manager && !root) return aocManager(m, d, 0, out);
        return aocOpenStorage(m, d, 0, out);
    }
    const u32 kind = d[0], object = rd32(d + 4);
    if (AOC_OBJECT(object)) {  // one of the module's storages, in the game's fsp-srv domain
        if (kind == 2) {  // closed
            aocStorageFree(object & 0xFFFF);
            zero(m, 0x100);
            *out = 0;
            return 1;
        }
        if (kind == 1 && at + 32 <= end && rd32(d + 16) == SFCI) {
            *out = aocStorage(m, size, user_buffer, object & 0xFFFF, d + 16, 1);
            return 1;
        }
        aocAnswer(m, 1, SAVE_NONE, 0, 0, 0, 0);
        *out = 0;
        return 1;
    }
    if (kind != 1 || at + 32 > end || rd32(d + 16) != SFCI) return 0;
    if (manager && root && object == root) return aocManager(m, d + 16, 1, out);
    return aocOpenStorage(m, d + 16, 1, out);
}

// ---- the game's own RomFS from its NSP on the SD card: romfs.inc -------------
#include "romfs.inc"

#if defined(STANDIN_DIAG) && (STANDIN_DIAG == 7 || STANDIN_DIAG == 8 || STANDIN_DIAG == 9)
// (builds 7 to 9: build 6 without hooks.s. Its entries and trampolines are these, never run)
void standinEntry16(void) {}
void standinEntry12(void) {}
void standinEntry17(void) {}
void standinEntry18(void) {}
void standinEntry21(void) {}
void standinEntry22(void) {}
u32 standinTrampolines[64 * 4];
#if STANDIN_DIAG == 8
// (build 8: build 7 with its code made longer than a page, by instructions that do nothing and are never run)
__asm__(".section .text.pad8, \"ax\"\n"
        ".global standinPad8\n"
        ".hidden standinPad8\n"
        "standinPad8:\n"
        ".fill 1200, 4, 0xd503201f\n"
        ".previous\n");
extern const u32 standinPad8[];
#endif
#if STANDIN_DIAG == 9
// (build 9: build 7 with a few brk instructions in its code, never run, as the trampolines are before they are written)
__asm__(".section .text.pad9, \"ax\"\n"
        ".global standinPad9\n"
        ".hidden standinPad9\n"
        "standinPad9:\n"
        ".fill 16, 4, 0xd4200000\n"
        ".previous\n");
extern const u32 standinPad9[];
#endif
#endif
/// A patched system call: r holds x0-x7 in, and x0-x7 out.
__attribute__((visibility("hidden"))) void standinSvc(u64* r, u32 n) {
#if defined(STANDIN_DIAG) && (STANDIN_DIAG == 2 || STANDIN_DIAG >= 4)
    // (a test build: the calls are patched, and every one goes to the kernel as it came)
    switch (n) {
    case 0x21: r[0] = svcSendSyncRequest((Handle)r[0]); return;
    case 0x22: r[0] = svcSendSyncRequestWithUserBuffer((void*)r[0], r[1], (Handle)r[2]); return;
    case 0x16: r[0] = svcCloseHandle((Handle)r[0]); return;
    case 0x12: r[0] = svcClearEvent((Handle)r[0]); return;
    case 0x17: r[0] = svcResetSignal((Handle)r[0]); return;
    case 0x18: {
        s32 index = -1;
        r[0] = svcWaitSynchronization(&index, (const Handle*)r[1], (s32)r[2], r[3]);
        r[1] = (u64)(s64)index;
        return;
    }
    }
    return;
#endif
    switch (n) {
    case 0x21: {
        const u32 h = (u32)r[0];
        u32 saved = 0;
        if (STOOD_HANDLE(h)) r[0] = standinAnswer(tls(), h);
        else if (romTry(tls(), 0x100, h, 0, &saved)) r[0] = saved;
        else if (aocTry(tls(), 0x100, h, 0, &saved)) r[0] = saved;
        else if (deviceTry(tls(), 0x100, h, 0, &saved)) r[0] = saved;
        else if (savesTry(tls(), 0x100, h, 0, &saved)) r[0] = saved;
        else r[0] = sendReal(tls(), 0x100, h, 0);
        return;
    }
    case 0x22: {
        const u32 h = (u32)r[2];
        u8* m = (u8*)r[0];
        u32 saved = 0;
        if (STOOD_HANDLE(h)) r[0] = standinAnswer(m, h);
        else if (r[1] >= 0x100 && romTry(m, r[1], h, 1, &saved)) r[0] = saved;
        else if (r[1] >= 0x100 && aocTry(m, r[1], h, 1, &saved)) r[0] = saved;
        else if (r[1] >= 0x100 && deviceTry(m, r[1], h, 1, &saved)) r[0] = saved;
        else if (r[1] >= 0x100 && savesTry(m, r[1], h, 1, &saved)) r[0] = saved;
        else r[0] = sendReal(m, r[1], h, 1);
        return;
    }
    case 0x16:
        if (ROM_HANDLE(r[0])) {  // one of the module's storages of the game's RomFS closed
            romStorageFree((u32)r[0] & 0xFFFF);
            r[0] = 0;
            return;
        }
        if (AOC_HANDLE(r[0])) {  // one of the module's storages closed
            aocStorageFree((u32)r[0] & 0xFFFF);
            r[0] = 0;
            return;
        }
        if (SAVE_HANDLE(r[0])) {  // the save's file system closed: its place free again
            const u32 at = (u32)r[0] & 0xFFFF;
            if (at < SAVE_SLOTS) {
                saveTake();
                if (save_slots[at].kind == SaveFs) save_slots[at].kind = SaveFree;
                saveGive();
            }
            r[0] = 0;
            return;
        }
        if (!STOOD_HANDLE(r[0])) aocSessionDrop((u32)r[0]), romSessionDrop((u32)r[0]);  // (a session of aoc:u closed: its number may be another's next)
        r[0] = STOOD_HANDLE(r[0]) ? 0 : svcCloseHandle((Handle)r[0]);
        return;
    case 0x12:
        r[0] = STOOD_HANDLE(r[0]) ? 0 : svcClearEvent((Handle)r[0]);
        return;
    case 0x17:
        r[0] = STOOD_HANDLE(r[0]) ? 0 : svcResetSignal((Handle)r[0]);
        return;
    case 0x18: {  // in: x1 handles, w2 count, x3 timeout; out: w0 result, w1 index
        const u32* all = (const u32*)r[1];
        const s32 count = (s32)r[2];
        u32 real[64], place[64], used = 0, mine = 0;
        if (all && count > 0 && count <= 64) {
            for (s32 k = 0; k < count; k++) {
                if (STOOD_HANDLE(all[k])) mine++;
                else real[used] = all[k], place[used++] = (u32)k;
            }
        }
        s32 index = -1;
        if (!mine) {
            r[0] = svcWaitSynchronization(&index, (const Handle*)all, count, r[3]);
            r[1] = (u64)(s64)index;
            return;
        }
        // The module's handles never signal: the wait goes on for the
        // kernel's alone (with none, until its time is up).
        const u32 rc = svcWaitSynchronization(&index, (const Handle*)real, (s32)used, r[3]);
        r[0] = rc;
        r[1] = !rc && index >= 0 && (u32)index < used ? place[index] : (u64)(s64)index;
        return;
    }
    }
}

// ---- installing -----------------------------------------------------------

static u32 svcWord(u32 n) { return 0xD4000001u | n << 5; }
static int branchFits(u64 from, u64 to) {
    const s64 offset = (s64)(to - from);
    return offset >= -0x8000000LL && offset < 0x8000000LL && !(offset & 3);
}
static u32 branch(u64 from, u64 to, int link) {
    return (link ? 0x94000000u : 0x14000000u) | ((u32)((s64)(to - from) >> 2) & 0x3FFFFFFu);
}

static Result openRo(Service* ro) {
    if (!nnSmInitialize || !nnSmFinalize || !nnSmGetServiceHandle)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    Result rc = nnSmInitialize();
    if (R_FAILED(rc)) return rc;
    static const char Name[] = "ldr:ro";
    Handle session = INVALID_HANDLE;
    rc = nnSmGetServiceHandle(&session, Name, sizeof(Name) - 1);
    nnSmFinalize();
    if (R_SUCCEEDED(rc)) serviceCreate(ro, session);
    return rc;
}

static struct {
    KaihenCodeWrite writes[MAX_SITES];
    u32 tramp_payload[2 * 4 * MAX_SITES];
    u32 site_payload[2 * MAX_SITES];
    u64 sites[MAX_SITES];
    u32 numbers[MAX_SITES];
} work;

#ifdef STANDIN_DIAG
static u32 diag_found, diag_rc_ro = 0xFFFFFFFF, diag_rc_attach = 0xFFFFFFFF, diag_rc_tramp = 0xFFFFFFFF, diag_rc_sites = 0xFFFFFFFF;
static u64 diag_site, diag_tramp;
#endif
/// 1 when the SDK's calls were patched (both writes done); 0 when the game is left as it is.
static int install(void) {
    // The SDK's code: the region that holds its SM client.
    MemoryInfo info = {0};
    u32 page = 0;
    if (!nnSmGetServiceHandle ||
        R_FAILED(svcQueryMemory(&info, &page, (u64)(uintptr_t)nnSmGetServiceHandle)) ||
        info.perm != Perm_Rx || !info.size)
        return 0;
    static const u32 numbers[] = {0x21, 0x22, 0x16, 0x12, 0x17, 0x18};
    void (*const entries[])(void) = {standinEntry21, standinEntry22, standinEntry16,
                                     standinEntry12, standinEntry17, standinEntry18};
    const u32* code = (const u32*)(uintptr_t)info.addr;
    const u64 words = info.size / 4;
    u32 found = 0;
    for (u64 k = 0; k < words; k++) {
        const u32 word = code[k];
        if ((word & 0xFFE0001Fu) != 0xD4000001u) continue;
        const u32 n = (word >> 5) & 0xFFFF;
        u32 which = 0;
        while (which < 6 && numbers[which] != n) which++;
        if (which == 6) continue;
        if (found == MAX_SITES) return 0;  // more than expected: leave the game as it is
        work.sites[found] = info.addr + k * 4;
        work.numbers[found++] = which;
    }
    if (!found) return 0;

    const u64 tramp = (u64)(uintptr_t)standinTrampolines;
    for (u32 k = 0; k < found; k++) {
        const u64 t = tramp + 16 * k;
        const u64 entry = (u64)(uintptr_t)entries[work.numbers[k]];
        if (!branchFits(work.sites[k], t) || !branchFits(t + 12, work.sites[k] + 4) ||
            !branchFits(t + 4, entry))
            return 0;
    }

    Service ro;
#ifdef STANDIN_DIAG
    diag_found = found, diag_site = work.sites[0], diag_tramp = tramp;
    diag_rc_ro = openRo(&ro);
    if (R_FAILED(diag_rc_ro)) return 0;
    diag_rc_attach = kaihenAttachProcess(&ro);
    if (R_FAILED(diag_rc_attach)) {
        serviceClose(&ro);
        return 0;
    }
#else
    if (R_FAILED(openRo(&ro))) return 0;
    if (R_FAILED(kaihenAttachProcess(&ro))) {
        serviceClose(&ro);
        return 0;
    }
#endif
    // The trampolines first, in one range: brk until now.
    u32* tp = work.tramp_payload;
    for (u32 k = 0; k < 4 * found; k++) *tp++ = 0xD4200000u;
    for (u32 k = 0; k < found; k++) {
        const u64 t = tramp + 16 * k;
        *tp++ = 0xA9BF7BFDu;  // stp x29, x30, [sp, #-16]!
        *tp++ = branch(t + 4, (u64)(uintptr_t)entries[work.numbers[k]], 1);
        *tp++ = 0xA8C17BFDu;  // ldp x29, x30, [sp], #16
        *tp++ = branch(t + 12, work.sites[k] + 4, 0);
    }
    work.writes[0] = (KaihenCodeWrite){tramp, 16 * found, KaihenCodeWriteFlag_CheckExpected};
    Result rc = kaihenWriteCode(&ro, work.writes, 1, work.tramp_payload, 2 * 16 * found, 0);
#ifdef STANDIN_DIAG
    diag_rc_tramp = rc;
    if (STANDIN_DIAG == 5) {  // (the trampolines alone: the SDK's code isn't written)
        serviceClose(&ro);
        return 0;
    }
#endif
    if (R_SUCCEEDED(rc)) {
        // Then each call: its own instruction expected, a branch to its
        // trampoline written.
        for (u32 k = 0; k < found; k++) {
            work.writes[k] = (KaihenCodeWrite){work.sites[k], 4, KaihenCodeWriteFlag_CheckExpected};
            work.site_payload[2 * k] = svcWord(numbers[work.numbers[k]]);
            work.site_payload[2 * k + 1] = branch(work.sites[k], tramp + 16 * k, 0);
        }
        rc = kaihenWriteCode(&ro, work.writes, found, work.site_payload, 8 * found, 0);
#ifdef STANDIN_DIAG
        diag_rc_sites = rc;
#endif
    }
    serviceClose(&ro);
    return R_SUCCEEDED(rc);
}

/// The SD card, opened once, through RO and HEN, as a game's description has no SD permission (save_sd). 1 when it is open.
static int sdOpen(void) {
    static int tried;
    if (tried) return save_sd != INVALID_HANDLE;
    tried = 1;
    Service ro = {0}, hen = {0}, root = {0}, sd = {0};
    if (R_FAILED(openRo(&ro))) return 0;
    if (R_FAILED(kaihenAttachProcess(&ro))) {
        serviceClose(&ro);
        return 0;
    }
    Result rc = kaihenOpenHomebrewSession(&ro, &hen);
    serviceClose(&ro);
    if (R_FAILED(rc)) return 0;
    Handle root_handle = INVALID_HANDLE;
    rc = henGetFilesystemRoot(&hen, &root_handle);
    serviceClose(&hen);
    if (R_FAILED(rc)) return 0;
    serviceCreate(&root, root_handle);
    rc = serviceDispatch(&root, 18, .out_num_objects = 1, .out_objects = &sd);  // OpenSdCardFileSystem
    serviceClose(&root);
    if (R_FAILED(rc)) return 0;
    save_sd = sd.session;
    return 1;
}

/// The card opened for the saves, when the installing tool set their folder.
static void savesOpen(void) {
    if (!standinSaves.dir[0]) return;
    save_state = 2;
    if (!sdOpen()) return;
    save_state = 1;
    char dir[sizeof standinSaves.dir];
    for (u32 k = 0; k < sizeof dir; k++) dir[k] = standinSaves.dir[k];
    dir[sizeof dir - 1] = 0;
    saveMkdir(dir);
}

/// The game's add-on content, when the installing tool listed it: the list taken, and the card opened.
static void aocOpen(void) {
    if (!standinAoc.dir[0] || !standinAoc.title) return;
    const u32 count = standinAoc.count < AOC_MOST ? standinAoc.count : AOC_MOST;
    for (u32 k = 0; k < count; k++) {
        const u16 index = standinAoc.indexes[k];
        if (index && index <= 0xFFF) aoc_index[aoc_count++] = index;
    }
    if (!aoc_count) return;
    for (u32 k = 0; k < sizeof aoc_dir; k++) aoc_dir[k] = standinAoc.dir[k];
    aoc_dir[sizeof aoc_dir - 1] = 0;
    aoc_title = standinAoc.title;
    aoc_base = (aoc_title & ~0xFFFull) + 0x1000;
    u64 own = 0;  // (the title's id: an SDK told its base would ask for those)
    if (R_SUCCEEDED(svcGetInfo(&own, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) && own)
        aoc_donor = own, aoc_donor_base = (own & ~0xFFFull) + 0x1000;
    if (!sdOpen()) return;
    aoc_state = 1;
}

#if defined(STANDIN_SDPROBE) || (defined(STANDIN_DIAG) && (STANDIN_DIAG == 4 || STANDIN_DIAG == 5))
// ---- a test build: does a game's module reach the SD card through HEN? ------
// (make SDPROBE=1.) A game's description has no SD card permission, but RO
// gives a module a HEN session (kaihenOpenHomebrewSession on an attached
// ldr:ro session), and HEN a clone of its file system root, with full access
// (henGetFilesystemRoot). This asks for each in turn and opens the SD card
// with it (fsp-srv OpenSdCardFileSystem, 18). What each step answered is
// written to sdmc:/nx2/standin-sd-probe.txt, which is the proof it got
// there: saves and add-on content could then be served from the card
// (SAVES.md, ADDONS.md). When the card isn't reached nothing can be written,
// so the game's start is held 6 seconds times the number of the step that
// failed (1 ldr:ro, 2 attach, 3 HEN session, 4 file system root, 5 SD card,
// 6 the file), to be told by the clock. Nothing else is touched.
static char probe_text[4096];
static u32 probe_used;
static void probeSay(const char* s) {
    for (; *s && probe_used < sizeof probe_text - 1; s++) probe_text[probe_used++] = *s;
}
static void probeHex(const char* what, u32 v) {
    probeSay(what);
    probeSay("0x");
    for (int shift = 28; shift >= 0; shift -= 4) {
        const char digit[2] = {"0123456789abcdef"[(v >> shift) & 15], 0};
        probeSay(digit);
    }
    probeSay("\n");
}
__attribute__((unused)) static void sdProbe(void) {
    u32 step = 0;
    Service ro = {0}, hen = {0}, root = {0}, sd = {0}, file = {0};
    Result rc = openRo(&ro);
    probeSay("standin SD probe: a game's module reaching the SD card through HEN\n");
    probeHex("ldr:ro through the SDK's sm: ", rc);
    if (R_FAILED(rc)) goto held;
    step = 1;
    rc = kaihenAttachProcess(&ro);
    probeHex("ldr:ro AttachProcess: ", rc);
    if (R_FAILED(rc)) {
        serviceClose(&ro);
        goto held;
    }
    step = 2;
    rc = kaihenOpenHomebrewSession(&ro, &hen);
    probeHex("ldr:ro GetHomebrewSession (a HEN session): ", rc);
    serviceClose(&ro);
    if (R_FAILED(rc)) goto held;
    step = 3;
    Handle root_handle = INVALID_HANDLE;
    rc = henGetFilesystemRoot(&hen, &root_handle);
    probeHex("HEN GetFilesystemRoot: ", rc);
    serviceClose(&hen);
    if (R_FAILED(rc)) goto held;
    serviceCreate(&root, root_handle);
    step = 4;
    rc = serviceDispatch(&root, 18, .out_num_objects = 1, .out_objects = &sd);
    probeHex("fsp-srv OpenSdCardFileSystem: ", rc);
    serviceClose(&root);
    if (R_FAILED(rc)) goto held;
    step = 5;
    probeSay("the SD card is open from inside the game: saves and add-on content can be served from it\n");
    static char path[0x301] = "/nx2/standin-sd-probe.txt";
    const struct {
        u32 option;
        u64 size;
    } make = {0, 0};
    serviceDispatch(&sd, 1, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                    .buffers = {{path, sizeof path}});  // DeleteFile (an earlier report)
    serviceDispatchIn(&sd, 0, make, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                      .buffers = {{path, sizeof path}});  // CreateFile
    const u32 mode = FsOpenMode_Write | FsOpenMode_Append;
    rc = serviceDispatchIn(&sd, 8, mode, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                           .buffers = {{path, sizeof path}}, .out_num_objects = 1, .out_objects = &file);  // OpenFile
    if (R_SUCCEEDED(rc)) {
        const struct {
            u32 option;
            u32 pad;
            s64 offset;
            u64 size;
        } write = {FsWriteOption_Flush, 0, 0, probe_used};
        rc = serviceDispatchIn(&file, 1, write, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In | SfBufferAttr_HipcMapTransferAllowsNonSecure},
                               .buffers = {{probe_text, probe_used}});  // Write
        serviceClose(&file);
        if (R_SUCCEEDED(rc)) step = 6;
    }
    serviceClose(&sd);
held:
    if (step < 6) svcSleepThread(6000000000ull * (step + 1));
}
#endif
#if defined(STANDIN_DIAG) && (STANDIN_DIAG == 4 || STANDIN_DIAG == 5)
// (builds 4 and 5: what the memory at an address is, for the report: its block's start and size, permission, type and attribute)
static void diagMemory(const char* what, u64 at) {
    MemoryInfo info = {0};
    u32 page = 0;
    const Result rc = svcQueryMemory(&info, &page, at);
    probeSay(what);
    probeSay("\n");
    probeHex("  query: ", rc);
    probeHex("  at (high): ", (u32)(at >> 32));
    probeHex("  at (low): ", (u32)at);
    probeHex("  block (high): ", (u32)(info.addr >> 32));
    probeHex("  block (low): ", (u32)info.addr);
    probeHex("  size (high): ", (u32)(info.size >> 32));
    probeHex("  size (low): ", (u32)info.size);
    probeHex("  perm: ", info.perm);
    probeHex("  type: ", info.type);
    probeHex("  attr: ", info.attr);
}
// (the card opened before anything is patched, through RO and HEN, and kept: the reports are then written by the module's own
// system calls, whatever became of the SDK's)
static Service diag_sd;
static u32 diagOpenSd(void) {
    Service ro = {0}, hen = {0}, root = {0};
    Result rc = openRo(&ro);
    if (R_FAILED(rc)) return rc;
    rc = kaihenAttachProcess(&ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, &hen);
    serviceClose(&ro);
    if (R_FAILED(rc)) return rc;
    Handle root_handle = INVALID_HANDLE;
    rc = henGetFilesystemRoot(&hen, &root_handle);
    serviceClose(&hen);
    if (R_FAILED(rc)) return rc;
    serviceCreate(&root, root_handle);
    rc = serviceDispatch(&root, 18, .out_num_objects = 1, .out_objects = &diag_sd);  // OpenSdCardFileSystem
    serviceClose(&root);
    return rc;
}
// what was said so far, written to a file of the card (made anew)
static void diagWrite(const char* name) {
    static char path[0x301];
    u32 k = 0;
    for (; name[k] && k < sizeof path - 1; k++) path[k] = name[k];
    for (u32 z = k; z < sizeof path; z++) path[z] = 0;
    Service file = {0};
    const struct {
        u32 option;
        u64 size;
    } make = {0, 0};
    serviceDispatch(&diag_sd, 1, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In}, .buffers = {{path, sizeof path}});
    serviceDispatchIn(&diag_sd, 0, make, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In}, .buffers = {{path, sizeof path}});
    const u32 mode = FsOpenMode_Write | FsOpenMode_Append;
    if (R_FAILED(serviceDispatchIn(&diag_sd, 8, mode, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                                   .buffers = {{path, sizeof path}}, .out_num_objects = 1, .out_objects = &file)))
        return;
    const struct {
        u32 option;
        u32 pad;
        s64 offset;
        u64 size;
    } write = {FsWriteOption_Flush, 0, 0, probe_used};
    serviceDispatchIn(&file, 1, write, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In | SfBufferAttr_HipcMapTransferAllowsNonSecure},
                      .buffers = {{probe_text, probe_used}});
    serviceClose(&file);
}
#endif

/// rtld runs this (DT_INIT) after it relocated the game's modules, before the
/// game's main.
__attribute__((visibility("hidden"))) void standinInit(void) {
#ifdef STANDIN_DIAG
    // (test builds, make DIAG=n. 1: the module is loaded and does nothing. 2: the SDK's calls are patched and each goes to the
    // kernel as it came; no service is stood in for and no saves are served. 3: RO is opened and the process attached, nothing
    // written. The saves' folder is never read by these: the tool is to swap the saves, with its option off)
    (void)standinAllowed.count, (void)standinSaves.title, (void)standinAoc.title;  // (read, so that both stay in the file for the tool to find)
    // (a test build serves no saves: a game whose tool left them to the module is ended here, before it can save into the
    // title's own)
    if (standinSaves.dir[0]) svcExitProcess();
#if STANDIN_DIAG == 2
    install();
#elif STANDIN_DIAG == 4 || STANDIN_DIAG == 5
    // (4: as 2, with a report on the card of what the memory was before and after and what each write answered,
    // sdmc:/nx2/standin-sd-probe.txt. 5: the same with the trampolines written and the SDK's code left alone)
    const u64 sdk = (u64)(uintptr_t)nnSmGetServiceHandle;
    probeSay(STANDIN_DIAG == 5 ? "standin diag 5 (trampolines only)\n" : "standin diag 4 (patched, passed through)\n");
    const u32 sd_rc = diagOpenSd();
    if (sd_rc) {  // (no card, no report: held, so that it shows)
        svcSleepThread(8000000000ull);
        return;
    }
    diagMemory("before: the SDK's code", sdk);
    diagMemory("before: the trampolines", (u64)(uintptr_t)standinTrampolines);
    diagWrite("/nx2/standin-diag-1.txt");  // (before anything is written to the code)
    const int done = install();
    probeHex("install: ", (u32)done);
    probeHex("sites found: ", diag_found);
    probeHex("ldr:ro: ", diag_rc_ro);
    probeHex("attach: ", diag_rc_attach);
    probeHex("write, trampolines: ", diag_rc_tramp);
    probeHex("write, sites: ", diag_rc_sites);
    diagMemory("after: the SDK's code (the same address)", sdk);
    if (diag_site) {
        diagMemory("after: the first patched call", diag_site);
        probeHex("  its word now: ", rd32((const volatile u8*)(uintptr_t)diag_site));
    }
    diagMemory("after: the trampolines", diag_tramp ? diag_tramp : (u64)(uintptr_t)standinTrampolines);
    if (diag_tramp) {
        const volatile u8* t = (const volatile u8*)(uintptr_t)diag_tramp;
        probeHex("  its words now: ", rd32(t));
        probeHex("  ", rd32(t + 4));
        probeHex("  ", rd32(t + 8));
        probeHex("  ", rd32(t + 12));
    }
    diagWrite("/nx2/standin-diag-2.txt");  // (after the writes, before any patched call is made)
    // (then one of the SDK's patched calls, on purpose: sm asked for a session)
    probeSay("a patched call is made now (the SDK's sm)\n");
    diagWrite("/nx2/standin-diag-3.txt");
    Handle again = INVALID_HANDLE;
    Result call = nnSmInitialize();
    probeHex("sm Initialize: ", call);
    if (R_SUCCEEDED(call)) {
        static const char Name[] = "ldr:ro";
        call = nnSmGetServiceHandle(&again, Name, sizeof(Name) - 1);
        probeHex("sm GetServiceHandle: ", call);
        nnSmFinalize();
        if (R_SUCCEEDED(call)) svcCloseHandle(again);
    }
    probeSay("the patched calls came back\n");
    diagWrite("/nx2/standin-diag-4.txt");
#elif STANDIN_DIAG >= 6 && STANDIN_DIAG <= 9
    // (6: all of build 2's code and data in the file, and at run time only what build 3 does: whether a game that closes with
    // build 2 closes for what the module holds, as it is loaded, or for what it does)
    static volatile int never;
    Service ro6 = {0};
    if (R_SUCCEEDED(openRo(&ro6))) {
        kaihenAttachProcess(&ro6);
        serviceClose(&ro6);
    }
    if (never) install();
#if STANDIN_DIAG == 8
    if (never) never = (int)standinPad8[0];  // (kept in the file)
#endif
#if STANDIN_DIAG == 9
    if (never) never = (int)standinPad9[0];
#endif
#elif STANDIN_DIAG == 3
    Service ro = {0};
    if (R_SUCCEEDED(openRo(&ro))) {
        kaihenAttachProcess(&ro);
        serviceClose(&ro);
    }
#endif
    return;
#endif
    const int patched = install();
    // (the saves were to be served from the card, so the tool didn't swap them: with the SDK's calls not patched the game would
    // save into the title's own. Ended here instead, before its main; the tool's option is to be turned off for this game)
    if (standinSaves.dir[0] && !patched) svcExitProcess();
    savesOpen();
    if (patched) aocOpen();
    // (a prepared game: its RomFS is nowhere but in its NSP, and without the module the game would be given the title's. Ended
    // here instead, before its main, when it can't be served; why is in the log on the card, when the card could be opened)
    if (standinRom.map[0]) {
        const int card = sdOpen();
        if (card) romLogOpen();
        if (!patched) romSay("[romfs] the SDK's calls couldn't be patched: the game can't be given its files; ended\n", 0, 0, 0);
        if (!card || !patched || !romOpen()) svcExitProcess();
    }
    logo_start = armGetSystemTick();
#ifdef STANDIN_SDPROBE
    sdProbe();
#endif
}
