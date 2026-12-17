/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Switch 2 USB mass storage (usb:hs, domain form) + FatFs, read-only.
 *
 * Everything here is a single-threaded, strictly ordered session: one mount,
 * one transfer at a time, one teardown in the order the service expects.
 * The endpoints are opened OUT then IN, each bound exactly once (a second
 * BindBuffer tears the interface down server-side), and every transfer is one
 * BatchBufferAsync plus its completion event.
 */
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

#include "usbmsc.h"
#include "ff.h"
#include "diskio.h"
#include "util.h"

#define PAGE_SZ     0x1000      /* report page / transfer-memory page */
/* Every SCSI command carries one bulk transfer. At 16 KiB the drive sat at
 * 15 MB/s while the link was idle between commands, because the fixed cost of a
 * command (~0.6 ms round trip) dominated; measured on hardware, 256 KiB per
 * command reaches ~86 MB/s over USB 3.2. The page holds 256 KiB of data plus one
 * page above it for the CBW/CSW block. */
#define DATA_MAX    0x40000
#define MIN_XFER    0x2000      /* never go below 8 sectors */
#define OUT_DATA    (DATA_MAX + PAGE_SZ)   /* data-out +0, CBW page +0x40000 */
#define IN_DATA     (DATA_MAX + PAGE_SZ)   /* data phase +0, CSW page +0x40000 */
#define CBW_OFF     DATA_MAX
#define CSW_OFF     DATA_MAX
#define CBW_LEN     31
#define CSW_LEN     13
#define REPORT_SLOT 0x18
#define MAX_URB     4
#define CBW_SIG     0x43425355u
#define CSW_SIG     0x53425355u

#define NS_MS(x)    ((u64)(x) * 1000000ULL)

/* Drive 0 belongs to the card: libnx's fsdev mounts sdmc there, and FatFs keeps
 * one volume per drive, so the drive has to sit on another slot or every SD
 * read after mounting would look inside the USB stick. */
#define USB_DRIVE   "1:"

typedef struct { u8 present; u8 pad; u16 value; } F16;
typedef struct { u8 present; u8 value; } F8;
typedef struct {
    F16 idVendor, idProduct, bcdDevice_Min, bcdDevice_Max;
    F8 bDeviceClass, bDeviceSubClass, bDeviceProtocol;
    F8 bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol;
    u8 tail[4];
} ProbeFilter;
typedef struct { ProbeFilter filter; u64 arg; } OpenClientIn;
typedef struct { u8 addr; u8 pad[3]; u32 max_urb; } OpenEpIn;
typedef struct { u32 data_size; u32 report_size; u64 data_addr; } BindIn;
typedef struct { u32 offset; u32 unk; } BatchIn;

_Static_assert(sizeof(ProbeFilter) == 0x20, "filter");
_Static_assert(sizeof(OpenClientIn) == 0x28, "open in");
_Static_assert(sizeof(OpenEpIn) == 8, "open ep");
_Static_assert(sizeof(BindIn) == 0x10, "bind");
_Static_assert(sizeof(BatchIn) == 8, "batch");

typedef struct {
    const char *name;
    Service s;
    u8 *dpage;
    u32 dsize;
    u8 *rpage;
    TransferMemory tm;
    bool tm_made;
    Handle ev;
    bool outstanding;
    u32 xid;
} Ep;

static Ep g_out = {.name = "OUT", .ev = INVALID_HANDLE};
static Ep g_in  = {.name = "IN",  .ev = INVALID_HANDLE};
static Service g_root, g_client, g_iface;
static FATFS g_fs;
static bool g_sm, g_session, g_client_on, g_iface_on, g_mounted, g_fs_on;
static u32 g_tag = 1;
static u32 g_part_lba, g_part_secs, g_block = 512, g_last_lba;
static char g_err[220] = "";

/* A command that was handed to the controller and never came back is the one
 * failure a device reset can fix: whoever used the stick before us (nx2-flow
 * does) can leave the pipe holding a request the controller never retires, and
 * from then on every submit just times out. */
static bool g_xfer_bad;
static int g_reset_cmd = 8;      /* 0 once the service says it has no such command */
/* A half-dead drive still answers status-only commands, so a mount can walk past
 * them and then sit in FatFs retrying a data read that never completes — that is
 * the "opening it is just slow, + does nothing" report. One deadline for the
 * whole attempt turns it into "give up in four seconds". */
static u64 g_mount_deadline_ns;
static bool g_probed;            /* the diagnosis below only runs once per run */
static bool g_dumped;            /* the descriptor dump only once per run */

static void fail(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
    app_log("usb: %s", g_err);
    /* Also into the runlog the user actually copies out, otherwise every USB
     * problem only leaves a line in the log nobody sends back. */
    seedmtp_note("usb: %s", g_err);
}

const char *usbmsc_error(void) { return g_err; }
bool usbmsc_ready(void) { return g_fs_on; }
bool usbmsc_last_xfer_failed(void) { return g_xfer_bad; }
bool usbmsc_is_path(const char *path) {
    return path && path[0] == 'u' && path[1] == 's' && path[2] == 'b' && path[3] == ':';
}

/* ---------------- transport ---------------- */

static int reap(Ep *e, u32 *res, u32 *id, u64 *n) {
    volatile u32 *ring = (volatile u32 *)e->rpage;
    int found = 0;
    for (int i = 0; i < MAX_URB; i++) {
        if (ring[i * (REPORT_SLOT / 4)] == 0) continue;
        u8 raw[REPORT_SLOT];
        for (int k = 0; k < REPORT_SLOT; k++) raw[k] = ((volatile u8 *)e->rpage)[i * REPORT_SLOT + k];
        memcpy(id, raw, 4);
        memcpy(res, raw + 4, 4);
        memcpy(n, raw + 0x10, 8);
        ring[i * (REPORT_SLOT / 4)] = 0;
        found++;
    }
    return found;
}

/* Take back a request that was submitted and never retired. Without this the
 * slot stays busy, the controller starts refusing new submits (0x57f25) and the
 * driver looks hung for the rest of the run. */
static void ep_cancel(Ep *e) {
    if (!e->s.session || !e->outstanding) return;
    u32 xid = e->xid;
    Result rc = serviceDispatchIn(&e->s, 3, xid);
    if (R_FAILED(rc)) app_log("usb: %s 收回请求没成 0x%08x", e->name, rc);
    u32 res = 0, id = 0;
    u64 n = 0;
    reap(e, &res, &id, &n);
    e->outstanding = false;
}

static bool xfer(Ep *e, u32 off, u32 size, u64 wait_ns) {
    u32 res = 0, id = 0;
    u64 n = 0;    /* Past the mount deadline every further transfer fails at once instead of
     * waiting out its own timeout: a drive that answers status but not data
     * would otherwise keep the page busy for a minute while FatFs retries. */
    if (g_mount_deadline_ns && armTicksToNs(armGetSystemTick()) > g_mount_deadline_ns) {
        g_xfer_bad = true;
        fail("%s 挂载超时，不再等", e->name);
        return false;
    }
    if (reap(e, &res, &id, &n) != 0) {
        app_log("usb: %s stale report before a transfer", e->name);
        return false;
    }
    svcResetSignal(e->ev);
    armDCacheFlush(e->dpage + off, size);

    BatchIn in = {.offset = off, .unk = 0};
    u32 sizes[1] = {size};
    u32 xid = 0;
    Result rc = serviceDispatchInOut(&e->s, 2, in, xid, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},
                                     .buffers = {{sizes, sizeof(sizes)}});
    if (R_FAILED(rc)) { g_xfer_bad = true; fail("%s 提交失败 0x%08x", e->name, rc); return false; }
    e->xid = xid;
    e->outstanding = true;

    rc = svcWaitSynchronizationSingle(e->ev, wait_ns);
    if (R_FAILED(rc)) {
        g_xfer_bad = true;
        fail("%s 等待超时 0x%08x", e->name, rc);
        /* A request the controller never retires keeps the slot and makes every
         * following submit fail or hang, which is how one bad transfer turned
         * into "the whole page is dead until reboot". Ask for it back. */
        ep_cancel(e);
        return false;
    }
    svcResetSignal(e->ev);
    armDCacheFlush(e->dpage + off, size);

    const int k = reap(e, &res, &id, &n);
    e->outstanding = false;
    if (k != 1 || res != 0 || id != xid || n > size) {
        g_xfer_bad = true;
        /* Which of the four ways it failed decides what can be done about it: no
         * completion at all is a wedged controller, a completion with an error
         * field is the device refusing (a stalled endpoint looks exactly like
         * this), and a mismatched tag means the pipe answered a different
         * request than the one we just sent. */
        if (k == 0) { fail("%s 没有任何回报（dlen %u n %u）", e->name, size, (unsigned)n); ep_cancel(e); }
        else if (res != 0) fail("%s 回报带错误 0x%08x（dlen %u n %u id %u/%u）", e->name, res, size, (unsigned)n, id, xid);
        else if (id != xid) fail("%s 回报 xtag 不对 %u，等的是 %u", e->name, id, xid);
        else fail("%s 回报长度 %u 超过要的 %u", e->name, (unsigned)n, size);
        return false;
    }
    return true;
}

/* How long the 31-byte command block waits. A live drive answers in well under a
 * millisecond, so a short wait during mount makes a dead pipe fail fast instead of
 * freezing the page for five seconds per try; real I/O gets the long one back. */
static u64 g_cbw_wait = NS_MS(5000);

static int scsi(const u8 *cb, int cblen, u32 dlen, u8 flags, bool data_in) {
    const u32 tag = g_tag++;
    u8 *cbw = g_out.dpage + CBW_OFF;
    memset(cbw, 0, CBW_LEN);
    u32 sig = CBW_SIG;
    memcpy(cbw, &sig, 4);
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &dlen, 4);
    cbw[12] = flags;
    cbw[13] = 0;
    cbw[14] = (u8)cblen;
    memcpy(cbw + 15, cb, (size_t)cblen);

    if (!xfer(&g_out, CBW_OFF, CBW_LEN, g_cbw_wait)) return -1;
    /* In BOT a refused command is announced by stalling the data pipe, and the
     * status packet still follows. Jumping straight out on a failed data phase
     * threw that status away, so the reason (and the sense data behind it) was
     * lost and every report ended at the same "结果异常". */
    const bool data_ok = !(dlen && data_in) || xfer(&g_in, 0, dlen, NS_MS(10000));
    if (!xfer(&g_in, CSW_OFF, CSW_LEN, data_ok ? NS_MS(10000) : NS_MS(2000))) {
        if (!data_ok) fail("%s 数据阶段失败，状态包也拿不到", data_in ? "IN" : "OUT");
        return -1;
    }

    const u8 *csw = g_in.dpage + CSW_OFF;
    u32 rsig, rtag;
    memcpy(&rsig, csw, 4);
    memcpy(&rtag, csw + 4, 4);
    if (rsig != CSW_SIG || rtag != tag) { fail("CSW 不匹配 0x%08x", rsig); return -1; }
    if (!data_ok && csw[12] != 0) {
        seedmtp_note("usb: %s 数据阶段被拒，状态包到了（CSW 状态 %u）", data_in ? "IN" : "OUT", csw[12]);
        return 1;
    }
    return csw[12] == 0 ? 0 : 1;
}

/* How much one command may carry. Starts at the full page and halves itself if
 * the device or the link refuses a transfer, so a slow 2.0 stick still works. */
static u32 g_xfer = DATA_MAX;

/* Cheap card readers latch a CHECK CONDITION: once one command is refused with
 * an error status, every following command is refused too until the sense data
 * has been read out. Skipping this made one refused SYNCHRONIZE CACHE look like
 * "the disk died right after the first write". */
static int request_sense(u8 *out) {
    static const u8 cb[6] = {0x03, 0, 0, 0, 18, 0};
    if (scsi(cb, 6, 18, 0x80, true) != 0) return -1;
    if (out) memcpy(out, g_in.dpage, 18);
    return 0;
}

static int scsi_out(const u8 *cb, int cblen, u32 dlen);

/* Try a data command; if it comes back refused, read the sense data out to
 * unlock the drive and try exactly once more. Logs both halves into the runlog
 * so the next report says which command and which sense code it was. */
static int run_rw(const u8 *cb, u32 dlen, bool out_dir, const char *what, u32 lba, u32 nsect) {
    int st = out_dir ? scsi_out(cb, 10, dlen) : scsi(cb, 10, dlen, 0x80, true);
    if (st == 0) return 0;

    u8 s[18];
    memset(s, 0, sizeof(s));
    const int got_sense = st > 0 ? request_sense(s) : -1;

    st = out_dir ? scsi_out(cb, 10, dlen) : scsi(cb, 10, dlen, 0x80, true);
    if (st == 0) {
        if (got_sense == 0)
            seedmtp_note("usb: %s 先被拒 asc=0x%02x ascq=0x%02x，清掉后重试成功 lba=%u n=%u", what, s[12],
                         s[13], lba, nsect);
        else seedmtp_note("usb: %s 先失败，重试一次成功 lba=%u n=%u", what, lba, nsect);
        return 0;
    }
    if (st > 0) {
        request_sense(s);
        seedmtp_note("usb: %s 两次都被拒 asc=0x%02x ascq=0x%02x lba=%u n=%u", what, s[12], s[13], lba,
                     nsect);
    } else {
        seedmtp_note("usb: %s 两次都没传出去 lba=%u n=%u", what, lba, nsect);
    }
    return -1;
}

static bool shrink_xfer(void) {
    if (g_xfer <= MIN_XFER) return false;
    g_xfer /= 2;
    if (g_xfer < MIN_XFER) g_xfer = MIN_XFER;
    return true;
}

static int read_sectors(u32 lba, u32 nsect, void *dst) {
    if (nsect == 0 || nsect * g_block > g_xfer) return -1;
    u8 cb[10] = {0x28, 0x00, (u8)(lba >> 24), (u8)(lba >> 16), (u8)(lba >> 8), (u8)lba, 0,
                 (u8)(nsect >> 8), (u8)nsect, 0};
    if (run_rw(cb, nsect * g_block, false, "READ", lba, nsect) != 0) return -1;
    memcpy(dst, g_in.dpage, (size_t)nsect * g_block);
    return 0;
}

/* Host-to-device: CBW out, data out, then the status comes back on the IN pipe.
 * The data area sits at offset 0 of the OUT page and the CBW at 0x4000, so a
 * single command can carry at most 16 KiB. */
static int scsi_out(const u8 *cb, int cblen, u32 dlen) {
    const u32 tag = g_tag++;
    u8 *cbw = g_out.dpage + CBW_OFF;
    memset(cbw, 0, CBW_LEN);
    u32 sig = CBW_SIG;
    memcpy(cbw, &sig, 4);
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &dlen, 4);
    cbw[12] = 0x00;
    cbw[13] = 0;
    cbw[14] = (u8)cblen;
    memcpy(cbw + 15, cb, (size_t)cblen);

    if (!xfer(&g_out, CBW_OFF, CBW_LEN, g_cbw_wait)) return -1;
    const bool data_ok = !dlen || xfer(&g_out, 0, dlen, NS_MS(20000));
    if (!xfer(&g_in, CSW_OFF, CSW_LEN, data_ok ? NS_MS(10000) : NS_MS(2000))) {
        if (!data_ok) fail("OUT 数据阶段失败，状态包也拿不到");
        return -1;
    }

    const u8 *csw = g_in.dpage + CSW_OFF;
    u32 rsig, rtag;
    memcpy(&rsig, csw, 4);
    memcpy(&rtag, csw + 4, 4);
    if (rsig != CSW_SIG || rtag != tag) { fail("CSW 不匹配 0x%08x", rsig); return -1; }
    if (!data_ok && csw[12] != 0) {
        seedmtp_note("usb: OUT 数据阶段被拒，状态包到了（CSW 状态 %u）", csw[12]);
        return 1;
    }
    return csw[12] == 0 ? 0 : 1;
}

static int write_sectors(u32 lba, u32 nsect, const void *src) {
    const u32 bytes = nsect * g_block;
    if (nsect == 0 || bytes > g_xfer) return -1;
    memcpy(g_out.dpage, src, bytes);
    u8 cb[10] = {0x2A, 0x00, (u8)(lba >> 24), (u8)(lba >> 16), (u8)(lba >> 8), (u8)lba, 0,
                 (u8)(nsect >> 8), (u8)nsect, 0};
    return run_rw(cb, bytes, true, "WRITE", lba, nsect) == 0 ? 0 : -1;
}

/* The drive keeps a write cache of its own: without this the last cluster of a
 * file can still be in it when the console is told the copy is done. Plenty of
 * cheap bridges answer this with "illegal request", so a single refusal switches
 * it off for the rest of the session instead of poisoning every later command. */
static bool g_flush_ok = true;

static void sync_cache(void) {
    if (!g_flush_ok) return;
    static const u8 cb[10] = {0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int st = scsi(cb, 10, 0, 0x00, false);
    if (st == 0) return;
    g_flush_ok = false;
    u8 s[18];
    memset(s, 0, sizeof(s));
    if (st > 0) request_sense(s);
    seedmtp_note("usb: 这台读卡器不认刷缓存命令(asc=0x%02x)，本次不再发它", s[12]);
}

DSTATUS disk_status(BYTE pdrv) { (void)pdrv; return 0; }
DSTATUS disk_initialize(BYTE pdrv) { (void)pdrv; return 0; }

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    (void)pdrv;
    while (count) {
        u32 per = g_xfer / g_block;
        if (per > count) per = count;
        if (read_sectors(g_part_lba + (u32)sector, per, buff) != 0) {
            if (!shrink_xfer()) return RES_ERROR;
            continue;
        }
        buff += (size_t)per * g_block;
        sector += per;
        count -= per;
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    (void)pdrv;
    while (count) {
        u32 per = g_xfer / g_block;
        if (per > count) per = count;
        if (write_sectors(g_part_lba + (u32)sector, per, buff) != 0) {
            if (!shrink_xfer()) return RES_ERROR;
            continue;
        }
        buff += (size_t)per * g_block;
        sector += per;
        count -= per;
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC: sync_cache(); return RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)buff = g_part_secs ? g_part_secs : g_last_lba - g_part_lba + 1; return RES_OK;
    case GET_SECTOR_SIZE: *(WORD *)buff = (WORD)g_block; return RES_OK;
    case GET_BLOCK_SIZE: *(DWORD *)buff = 1; return RES_OK;
    default: return RES_PARERR;
    }
}

void *ff_memalloc(UINT msize) { return malloc(msize); }
void ff_memfree(void *mblock) { free(mblock); }

/* ---------------- endpoints ---------------- */

static void ep_down(Ep *e) {
    if (e->outstanding) {
        const u32 xid = e->xid;
        if (R_SUCCEEDED(serviceDispatchIn(&e->s, 3, xid))) {
            if (R_SUCCEEDED(svcWaitSynchronizationSingle(e->ev, NS_MS(2000)))) {
                u32 res = 0, id = 0;
                u64 n = 0;
                if (reap(e, &res, &id, &n) > 0) e->outstanding = false;
            }
        }
    }
    if (e->s.object_id != 0) serviceClose(&e->s);
    if (e->tm_made) { tmemClose(&e->tm); e->tm_made = false; }
    if (!e->outstanding) { free(e->rpage); free(e->dpage); }
    e->rpage = e->dpage = NULL;
    if (e->ev != INVALID_HANDLE) { svcCloseHandle(e->ev); e->ev = INVALID_HANDLE; }
}

static bool ep_up(Ep *e, u8 addr, u32 dsize) {
    OpenEpIn oin;
    memset(&oin, 0, sizeof(oin));
    oin.addr = addr;
    oin.max_urb = MAX_URB;
    memset(&e->s, 0, sizeof(e->s));
    Result rc = serviceDispatchIn(&g_iface, 4, oin, .out_num_objects = 1, .out_objects = &e->s);
    if (R_FAILED(rc) || e->s.object_id == 0) { fail("%s 端点打不开 0x%08x", e->name, rc); return false; }

    e->dsize = dsize;
    e->dpage = aligned_alloc(PAGE_SZ, dsize);
    e->rpage = aligned_alloc(PAGE_SZ, PAGE_SZ);
    if (!e->dpage || !e->rpage) { fail("%s 内存不足", e->name); return false; }
    memset(e->dpage, 0, dsize);
    memset(e->rpage, 0, PAGE_SZ);

    memset(&e->tm, 0, sizeof(e->tm));
    rc = tmemCreateFromMemory(&e->tm, e->rpage, PAGE_SZ, Perm_Rw);
    if (R_FAILED(rc)) { fail("%s 报告页无法共享 0x%08x", e->name, rc); return false; }
    e->tm_made = true;

    BindIn bin;
    bin.data_size = dsize;
    bin.report_size = PAGE_SZ;
    bin.data_addr = (u64)(uintptr_t)e->dpage;
    rc = serviceDispatchIn(&e->s, 0, bin, .in_num_handles = 1, .in_handles = {e->tm.handle});
    if (R_FAILED(rc)) { fail("%s 缓冲绑定失败 0x%08x", e->name, rc); return false; }

    Handle ev = INVALID_HANDLE;
    rc = serviceDispatch(&e->s, 1, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &ev);
    if (R_FAILED(rc) || ev == INVALID_HANDLE) { fail("%s 完成事件拿不到 0x%08x", e->name, rc); return false; }
    e->ev = ev;
    return true;
}

/* ---------------- mount / unmount ---------------- */

/* Ask usb:hs to reset the device behind an interface session. That is the only
 * thing that can clear a pipe the previous owner left half-done: closing and
 * reopening our own endpoints cannot reach it. The command number is not the
 * same as libnx's older numbering, and a wrong one just comes back as an error,
 * so the answer is reported and the runlog keeps it. */
static bool iface_reset_svc(Service *s) {
    if (g_reset_cmd == 0) return false;
    Result rc = serviceDispatch(s, g_reset_cmd);
    if (R_SUCCEEDED(rc)) {
        seedmtp_note("usb: 让 usb:hs 复位了设备（cmd %d）", g_reset_cmd);
        svcSleepThread(NS_MS(200));
        return true;
    }
    seedmtp_note("usb: usb:hs 不认复位命令 cmd %d（0x%08x）", g_reset_cmd, rc);
    g_reset_cmd = 0;
    return false;
}

static bool iface_reset(void) {
    if (!g_iface_on) return false;
    return iface_reset_svc(&g_iface);
}

void usbmsc_umount(void) {
    if (g_fs_on) { f_mount(NULL, USB_DRIVE, 0); g_fs_on = false; }
    if (g_iface_on || g_out.dpage || g_in.dpage) {
        ep_down(&g_out);
        ep_down(&g_in);
    }
    if (g_iface_on) { serviceClose(&g_iface); g_iface_on = false; }
    if (g_client_on) { serviceClose(&g_client); g_client_on = false; }
    if (g_session) { serviceClose(&g_root); g_session = false; }
    g_mounted = false;
    g_part_lba = g_part_secs = g_last_lba = 0;
    g_block = 512;
}

/* One attempt and nothing hidden behind it. The page already retries with a
 * pause between tries; retrying in here as well meant every failure froze the UI
 * for ten seconds or more, which looked like "the app is stuck". A pipe some
 * other program left stuck is handled by the reset probe instead. */
bool usbmsc_mount(void) {
    if (g_fs_on) return true;
    if (g_mounted) return false;
    g_mounted = true;
    g_err[0] = 0;
    g_xfer_bad = false;
    g_cbw_wait = NS_MS(1500);      /* fail a dead pipe fast; restored once mounted */
    g_mount_deadline_ns = armTicksToNs(armGetSystemTick()) + NS_MS(6000);

    Result rc = smInitialize();
    g_sm = R_SUCCEEDED(rc);
    memset(&g_root, 0, sizeof(g_root));
    rc = smGetService(&g_root, "usb:hs");
    if (R_FAILED(rc)) { fail("取不到 usb:hs (0x%08x)", rc); goto bad; }
    g_session = true;

    rc = serviceConvertToDomain(&g_root);
    if (R_FAILED(rc) || g_root.object_id == 0) { fail("usb:hs 转域失败 (0x%08x)", rc); goto bad; }

    OpenClientIn in;
    memset(&in, 0, sizeof(in));
    in.filter.bInterfaceClass.present = 1;    in.filter.bInterfaceClass.value = 0x08;
    in.filter.bInterfaceSubClass.present = 1; in.filter.bInterfaceSubClass.value = 0x06;
    in.filter.bInterfaceProtocol.present = 1; in.filter.bInterfaceProtocol.value = 0x50;
    memset(&g_client, 0, sizeof(g_client));
    rc = serviceDispatchIn(&g_root, 0, in, .in_num_handles = 1, .in_handles = {CUR_PROCESS_HANDLE},
                           .out_num_objects = 1, .out_objects = &g_client);
    if (R_FAILED(rc) || g_client.object_id == 0) { fail("没有可用的 USB 客户端 (0x%08x)", rc); goto bad; }
    g_client_on = true;

    static u8 profile[0x128];
    /* 0x725 here means usb:hs is alive but has no interface to hand out, i.e. the
     * console has not finished enumerating the stick. It shows up right after
     * boot even with the drive plugged in, so asking once and giving up reported
     * "no stick" on a drive that was simply a second late. */
    for (int i = 0; ; i++) {
        memset(profile, 0xCC, sizeof(profile));
        rc = serviceDispatch(&g_client, 1,
                             .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize},
                             .buffers = {{profile, sizeof(profile)}});
        if (R_SUCCEEDED(rc)) {
            if (i) app_log("usb: 等到第 %d 次才枚举到设备", i + 1);
            break;
        }
        if (i >= 19 || (g_mount_deadline_ns && armTicksToNs(armGetSystemTick()) > g_mount_deadline_ns)) {
            fail("查不到 USB 接口 (0x%08x)", rc);
            goto bad;
        }
        svcSleepThread(NS_MS(300));
    }
    if (!g_dumped) {
        /* The descriptor bytes are the only ground truth about this drive, and a
         * wrong endpoint guess is visible in them, so log them once instead of
         * inferring the layout from the outside. */
        g_dumped = true;
        for (int row = 0; row < 0x60; row += 16) {
            seedmtp_note("usb: 描述 %02x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                         row, profile[row], profile[row + 1], profile[row + 2], profile[row + 3],
                         profile[row + 4], profile[row + 5], profile[row + 6], profile[row + 7],
                         profile[row + 8], profile[row + 9], profile[row + 10], profile[row + 11],
                         profile[row + 12], profile[row + 13], profile[row + 14], profile[row + 15]);
        }
    }

    u32 iface_id = 0;
    u8 out_addr = 0, in_addr = 0;
    int no = 0, ni = 0;
    memcpy(&iface_id, profile, 4);
    /* Scan the whole profile for endpoint descriptors instead of assuming they
     * sit on a fixed stride: the offset differs between a 2.0 and a 3.x device,
     * and a wrong guess here looks like "the stick is not plugged in". */
    for (u32 i = 0; i + 7 <= sizeof(profile); i++) {
        if (profile[i] != 0x07 || profile[i + 1] != 0x05) continue;
        if ((profile[i + 3] & 0x03) != 2) continue;
        if (profile[i + 2] & 0x80) { in_addr = profile[i + 2]; ni++; }
        else { out_addr = profile[i + 2]; no++; }
    }
    if (iface_id == 0 || no != 1 || ni != 1) { fail("U 盘没有插好"); goto bad; }
    if (!g_dumped) app_log("usb: 接口 0x%x，端点 出 0x%02x 入 0x%02x", iface_id, out_addr, in_addr);

    memset(&g_iface, 0, sizeof(g_iface));
    rc = serviceDispatchIn(&g_client, 2, iface_id, .out_num_objects = 1, .out_objects = &g_iface);
    if (R_FAILED(rc) || g_iface.object_id == 0) { fail("接口被占用 (0x%08x)", rc); goto bad; }
    g_iface_on = true;

    if (!ep_up(&g_out, out_addr, OUT_DATA)) goto bad;
    if (!ep_up(&g_in, in_addr, IN_DATA)) goto bad;

    {
        static const u8 cb[6] = {0x00, 0, 0, 0, 0, 0};
        int st = -1;
        for (int i = 0; i < 4; i++) {
            st = scsi(cb, 6, 0, 0x00, false);
            if (st == 0 || st < 0) break;
            request_sense(NULL);       /* otherwise the retry inherits the refusal */
            svcSleepThread(NS_MS(200));
        }
        if (st != 0) { fail("U 盘没有就绪"); goto bad; }
    }

    {
        static const u8 cbc[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        if (scsi(cbc, 10, 8, 0x80, true) != 0) { fail("读不到容量"); goto bad; }
        const u8 *d = g_in.dpage;
        g_last_lba = ((u32)d[0] << 24) | ((u32)d[1] << 16) | ((u32)d[2] << 8) | d[3];
        g_block = ((u32)d[4] << 24) | ((u32)d[5] << 16) | ((u32)d[6] << 8) | d[7];
        if (g_block < 512 || g_block > PAGE_SZ) { fail("扇区大小不支持"); goto bad; }
        app_log("usb: 容量 %u 扇区 × %u 字节（%u MB）", g_last_lba, g_block,
                (unsigned)(((u64)g_last_lba * g_block) >> 20));
    }

    {
        static u8 sec[PAGE_SZ] __attribute__((aligned(4096)));
        if (read_sectors(0, 1, sec) != 0 || sec[510] != 0x55 || sec[511] != 0xAA) {
            fail("U 盘没有分区表"); goto bad;
        }
        /* Big sticks are routinely partitioned as GPT. The MBR then carries one
         * protective entry (type 0xEE, start LBA 1), and using that start as the
         * volume offset makes FatFs read the GPT header as a boot sector: it
         * computes nonsense sector numbers from it, the drive answers "LBA out of
         * range" (asc 0x21) and the mount dies with a disk error that looks like
         * a broken cable. Follow the GPT instead. */
        const u8 *p = sec + 446;
        seedmtp_note("usb: 第 0 扇区头 %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x",
                     sec[0], sec[1], sec[2], sec[3], sec[4], sec[5], sec[6], sec[7], sec[8], sec[9],
                     sec[54], sec[55], sec[56], sec[57], sec[58], sec[59]);
        /* A stick formatted straight on the device (no partition table, the
         * classic "superfloppy") starts with the FAT/exFAT boot sector itself. It
         * also ends in 55 AA, so it passes the MBR check above, and the four
         * "partition entries" read out of its boot code are garbage — which is
         * that type=0xff / lba=0xffffffff report, followed by a mount that asks
         * for a sector that cannot exist. Mount that one from LBA 0. */
        if (memcmp(sec + 3, "EXFAT   ", 8) == 0 || memcmp(sec + 54, "FAT", 3) == 0) {
            g_part_lba = 0;
            g_part_secs = g_last_lba;
            seedmtp_note("usb: 整盘就是一个卷（没有分区表），从 LBA 0 直接挂");
        } else {
        for (int i = 0; i < 4; i++) {
            const u8 *e = p + i * 16;
            if (!e[4]) continue;
            seedmtp_note("usb: 分区表第 %d 项 type=0x%02x lba=%u 扇区=%u", i + 1, e[4],
                         (u32)(e[8] | (e[9] << 8) | (e[10] << 16) | ((u32)e[11] << 24)),
                         (u32)(e[12] | (e[13] << 8) | (e[14] << 16) | ((u32)e[15] << 24)));
        }
        g_part_lba = (u32)(p[8] | (p[9] << 8) | (p[10] << 16) | ((u32)p[11] << 24));
        g_part_secs = (u32)(p[12] | (p[13] << 8) | (p[14] << 16) | ((u32)p[15] << 24));
        /* An entry has to point somewhere inside the drive to be believable;
         * 0xff / 0xffffffff is boot code that happened to look like one. */
        if (p[4] == 0 || p[4] >= 0x10 || g_part_lba == 0 || g_part_lba >= g_last_lba) {
            fail("第 0 扇区既不像分区表也不像引导扇区"); goto bad;
        }

        if (p[4] == 0xEE) {
            static u8 hdr[PAGE_SZ] __attribute__((aligned(4096)));
            if (read_sectors(1, 1, hdr) != 0 || memcmp(hdr, "EFI PART", 8) != 0) {
                fail("GPT 表头读不出来"); goto bad;
            }
            u64 ent_lba = 0;
            for (int k = 7; k >= 0; k--) ent_lba = (ent_lba << 8) | hdr[0x48 + k];
            u32 ent_num = (u32)(hdr[0x50] | (hdr[0x51] << 8) | (hdr[0x52] << 16) | ((u32)hdr[0x53] << 24));
            u32 ent_sz = (u32)(hdr[0x54] | (hdr[0x55] << 8) | (hdr[0x56] << 16) | ((u32)hdr[0x57] << 24));
            seedmtp_note("usb: GPT 表在 LBA %u，%u 项 × %u 字节", (u32)ent_lba, ent_num, ent_sz);
            if (!ent_sz || ent_sz > 512 || ent_lba > 0xFFFFFFFFull) { fail("GPT 表头不合理"); goto bad; }
            static u8 ent[PAGE_SZ] __attribute__((aligned(4096)));
            if (read_sectors((u32)ent_lba, 1, ent) != 0) { fail("GPT 分区项读不出来"); goto bad; }
            u32 found = 0, found_secs = 0;
            for (u32 i = 0; i + ent_sz <= PAGE_SZ && i / ent_sz < ent_num && i / ent_sz < 16; i += ent_sz) {
                const u8 *e = ent + i;
                bool zero = true;
                for (int k = 0; k < 16; k++) if (e[k]) { zero = false; break; }
                if (zero) continue;
                u64 s = 0, t = 0;
                for (int k = 7; k >= 0; k--) s = (s << 8) | e[0x20 + k];
                for (int k = 7; k >= 0; k--) t = (t << 8) | e[0x28 + k];
                if (s > 0xFFFFFFFFull) continue;
                found = (u32)s;
                found_secs = (u32)(t >= s ? t - s + 1 : 0);
                seedmtp_note("usb: GPT 分区 %u 起 LBA %u，%u 扇区", i / ent_sz + 1, found, found_secs);
                break;
            }
            if (!found) { fail("GPT 里没有可用分区"); goto bad; }
            g_part_lba = found;
            g_part_secs = found_secs;
        }
        }
    }

    /* Read the volume's own first sector before handing it to FatFs: it says
     * whether the offset above is right, and if it is not, this line is the one
     * that shows it instead of a mystery "disk error" three layers down. */
    {
        static u8 boot[PAGE_SZ] __attribute__((aligned(4096)));
        if (read_sectors(g_part_lba, 1, boot) != 0) {
            fail("分区起点 %u 的引导扇区读不出来", g_part_lba); goto bad;
        }
        seedmtp_note("usb: 引导扇区头 %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x",
                     boot[0], boot[1], boot[2], boot[3], boot[4], boot[5], boot[6], boot[7],
                     boot[8], boot[9], boot[10], boot[11], boot[12], boot[13], boot[14], boot[15]);
        if (memcmp(boot + 3, "EXFAT   ", 8) != 0 && memcmp(boot + 54, "FAT", 3) != 0 &&
            memcmp(boot + 54, "FAT32", 5) != 0) {
            fail("分区里没有可识别的文件系统（引导扇区不像 FAT/exFAT）"); goto bad;
        }
    }

    memset(&g_fs, 0, sizeof(g_fs));
    g_xfer = DATA_MAX;
    g_flush_ok = true;
    FRESULT fr = f_mount(&g_fs, USB_DRIVE, 1);
    if (fr != FR_OK) {
        /* FR_DISK_ERR means the reads underneath failed, which is not the same
         * thing as "this partition is not FAT32/exFAT" and used to send people
         * looking at the wrong end of the problem. */
        if (fr == FR_DISK_ERR) fail("%s", "分区读不出来：扇区读一直在失败");
        else fail("这个分区不是 FAT/exFAT (err %d)", (int)fr);
        goto bad;
    }
    g_fs_on = true;
    g_cbw_wait = NS_MS(5000);
    g_mount_deadline_ns = 0;
    app_log("usb: mounted, %u sectors of %u bytes from LBA %u, fs %u, cluster %u",
            g_part_secs, g_block, g_part_lba, g_fs.fs_type, g_fs.csize);
    return true;

bad:
    g_mount_deadline_ns = 0;
    g_cbw_wait = NS_MS(5000);
    /* A half-dead pipe (status answers, data does not) is exactly what a reset can
     * clear, and this is the moment we still hold the interface. Doing it here
     * means the verdict lands in the runlog by itself, whether or not the user
     * ever finds the - key. */
    if (g_xfer_bad && g_iface_on) iface_reset();
    usbmsc_umount();
    /* The technical reason is already in the log; what the page shows has to say
     * what can be done about it. */
    if (g_xfer_bad)
        snprintf(g_err, sizeof(g_err), "%s",
                 "U 盘没回话：命令发出去了，盘一直不应答。可能是另一个用 U 盘的软件还占着它 —— "
                 "退出那个软件，或在这页按 - 做一次诊断，再按 Y 重新扫描。");
    /* Nobody presses - when the page looks frozen, and without that dump every
     * report comes back with the same four lines. So the first failure of a run
     * writes the diagnosis itself. */
    if (!g_probed) { g_probed = true; usbmsc_probe(); }
    return false;
}

/* One-key diagnosis from the U 盘 page: what usb:hs actually sees right now, and
 * whether the device takes a reset. Everything it opens is closed again, and it
 * only runs while nothing is mounted, so it cannot disturb a working session. */
void usbmsc_probe(void) {
    seedmtp_note("usb: ===== 诊断 =====");
    if (g_fs_on) {
        seedmtp_note("usb: 已经挂上了：%u 扇区 × %u 字节，分区起点 LBA %u", g_part_secs, g_block, g_part_lba);
        if (iface_reset()) seedmtp_note("usb: 复位之后再按 Y 重新扫描");
        return;
    }
    Service root = {0}, client = {0}, iface = {0};
    bool have_root = false, have_client = false, have_iface = false;
    smInitialize();
    Result rc = smGetService(&root, "usb:hs");
    seedmtp_note("usb: usb:hs = 0x%08x", rc);
    if (R_FAILED(rc)) { seedmtp_note("usb: 系统里没有 usb:hs 这个服务"); goto out; }
    have_root = true;
    rc = serviceConvertToDomain(&root);
    if (R_FAILED(rc) || root.object_id == 0) { seedmtp_note("usb: 转域失败 0x%08x", rc); goto out; }
    {
        OpenClientIn in;
        memset(&in, 0, sizeof(in));
        in.filter.bInterfaceClass.present = 1;    in.filter.bInterfaceClass.value = 0x08;
        in.filter.bInterfaceSubClass.present = 1; in.filter.bInterfaceSubClass.value = 0x06;
        in.filter.bInterfaceProtocol.present = 1; in.filter.bInterfaceProtocol.value = 0x50;
        rc = serviceDispatchIn(&root, 0, in, .in_num_handles = 1, .in_handles = {CUR_PROCESS_HANDLE},
                               .out_num_objects = 1, .out_objects = &client);
        seedmtp_note("usb: 打开客户端 = 0x%08x", rc);
        if (R_FAILED(rc) || client.object_id == 0) {
            seedmtp_note("usb: 拿不到客户端：另一个进程还占着 usb:hs，或者系统根本没认到这块盘");
            goto out;
        }
        have_client = true;

        static u8 profile[0x128];
        memset(profile, 0xCC, sizeof(profile));
        rc = serviceDispatch(&client, 1,
                             .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize},
                             .buffers = {{profile, sizeof(profile)}});
        if (R_FAILED(rc)) { seedmtp_note("usb: 读接口描述 = 0x%08x", rc); goto out; }
        u32 id = 0;
        int no = 0, ni = 0;
        memcpy(&id, profile, 4);
        for (u32 i = 0; i + 7 <= sizeof(profile); i++) {
            if (profile[i] != 0x07 || profile[i + 1] != 0x05) continue;
            if ((profile[i + 3] & 0x03) != 2) continue;
            if (profile[i + 2] & 0x80) ni++; else no++;
        }
        seedmtp_note("usb: 接口 0x%x，端点 出%d 入%d，描述头 %02x %02x %02x %02x", id, no, ni, profile[0],
                     profile[1], profile[2], profile[3]);
        if (!id || no != 1 || ni != 1) {
            seedmtp_note("usb: 看到的不是一个能用的 U 盘接口：换口/拔插再试");
            goto out;
        }
        rc = serviceDispatchIn(&client, 2, id, .out_num_objects = 1, .out_objects = &iface);
        seedmtp_note("usb: 打开接口 = 0x%08x", rc);
        if (R_FAILED(rc) || iface.object_id == 0) {
            seedmtp_note("usb: 接口被占用：有别的程序已经拿着它了");
            goto out;
        }
        have_iface = true;
        if (iface_reset_svc(&iface)) seedmtp_note("usb: 设备复位了，接着按 Y 重新扫描");
        else seedmtp_note("usb: 这个服务不给复位，只能拔插一次");
    }
out:
    if (have_iface) serviceClose(&iface);
    if (have_client) serviceClose(&client);
    if (have_root) serviceClose(&root);
    seedmtp_note("usb: ===== 诊断结束 =====");
}

/* Push everything still sitting in the drive's own cache out, so it is safe to
 * pull the stick straight after. Called by the safe-eject key. */
void usbmsc_flush(void) {
    if (!g_fs_on) return;
    sync_cache();
}

int64_t usbmsc_total(void) {    if (!g_fs_on) return -1;
    return (int64_t)g_fs.n_fatent * g_fs.csize * g_block;
}

int64_t usbmsc_free(void) {
    if (!g_fs_on) return -1;
    DWORD nfree = 0;
    FATFS *fs = &g_fs;
    if (f_getfree(USB_DRIVE, &nfree, &fs) != FR_OK) return -1;
    return (int64_t)nfree * fs->csize * g_block;
}

/* ---------------- files ---------------- */

static const char *strip(const char *path) {
    if (usbmsc_is_path(path)) {
        path += 4;
        return path[0] == '/' ? path + 1 : path;
    }
    return path[0] == '/' ? path + 1 : path;
}

typedef struct { FIL f; int64_t at; int64_t size; } UsbFile;

void *usbmsc_open(const char *path) {
    if (!g_fs_on && !usbmsc_mount()) return NULL;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(path));
    UsbFile *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    FRESULT fr = f_open(&h->f, p, FA_READ);
    if (fr != FR_OK) {
        fail("打不开 %s (err %d)", p, (int)fr);
        free(h);
        return NULL;
    }
    h->size = (int64_t)f_size(&h->f);
    h->at = 0;
    return h;
}

int usbmsc_read(void *vh, int64_t off, void *buf, size_t n, size_t *got) {
    UsbFile *h = vh;
    if (got) *got = 0;
    if (!h) return -1;
    if (h->at != off) {
        FRESULT fr = f_lseek(&h->f, (FSIZE_t)off);
        if (fr != FR_OK) { fail("定位失败 (err %d)", (int)fr); return -1; }
        h->at = off;
    }
    UINT br = 0;
    FRESULT fr = f_read(&h->f, buf, (UINT)n, &br);
    if (fr != FR_OK) { fail("读取失败 (err %d)", (int)fr); return -1; }
    h->at += br;
    if (got) *got = br;
    return 0;
}

int64_t usbmsc_size(void *vh) {
    UsbFile *h = vh;
    return h ? h->size : -1;
}

void usbmsc_close(void *vh) {
    UsbFile *h = vh;
    if (!h) return;
    f_close(&h->f);
    free(h);
}

/* ---------------- writing ---------------- */

void *usbmsc_create(const char *path) {
    if (!g_fs_on && !usbmsc_mount()) return NULL;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(path));
    UsbFile *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    /* Read as well: the converter reads back what it wrote to check it. */
    FRESULT fr = f_open(&h->f, p, FA_READ | FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) {
        fail("建不了 %s (err %d)", p, (int)fr);
        free(h);
        return NULL;
    }
    h->size = 0;
    h->at = 0;
    return h;
}

int usbmsc_write(void *vh, const void *buf, size_t n) {
    UsbFile *h = vh;
    if (!h) return -1;
    if (!n) return 0;
    UINT bw = 0;
    FRESULT fr = f_write(&h->f, buf, (UINT)n, &bw);
    if (fr != FR_OK || bw != (UINT)n) { fail("写入失败 (err %d)", (int)fr); return -1; }
    h->at += (int64_t)bw;
    h->size = h->at;
    return 0;
}

/* Write at an offset: the converter streams front to back, but the write-behind
 * thread may hand a chunk out of step after a retry, and reading a block back
 * moves the position too, so seek whenever it does not line up. */
int usbmsc_write_at(void *vh, int64_t off, const void *buf, size_t n) {
    UsbFile *h = vh;
    if (!h) return -1;
    if (!n) return 0;
    if (off != h->at) {
        FRESULT sr = f_lseek(&h->f, (FSIZE_t)off);
        if (sr != FR_OK) { fail("定位失败 (err %d)", (int)sr); return -1; }
        h->at = off;
    }
    UINT bw = 0;
    FRESULT fr = f_write(&h->f, buf, (UINT)n, &bw);
    if (fr != FR_OK || bw != (UINT)n) { fail("写入失败 (err %d)", (int)fr); return -1; }
    h->at += (int64_t)bw;
    if (h->at > h->size) h->size = h->at;
    return 0;
}

int64_t usbmsc_written(void *vh) {
    UsbFile *h = vh;
    return h ? h->size : -1;
}

/* f_sync keeps the file open: a long write does not want to reopen it. */
int usbmsc_sync(void *vh) {
    UsbFile *h = vh;
    if (!h) return -1;
    FRESULT fr = f_sync(&h->f);
    if (fr != FR_OK) { fail("落盘失败 (err %d)", (int)fr); return -1; }
    sync_cache();
    return 0;
}

int usbmsc_rename(const char *from, const char *to) {
    if (!g_fs_on && !usbmsc_mount()) return -1;
    char a[768], b[768];
    snprintf(a, sizeof(a), USB_DRIVE "/%s", strip(from));
    snprintf(b, sizeof(b), USB_DRIVE "/%s", strip(to));
    FRESULT fr = f_rename(a, b);
    if (fr != FR_OK) { fail("改名失败 %s -> %s (err %d)", a, b, (int)fr); return -1; }
    sync_cache();
    return 0;
}

/* Delete a folder and everything below it. */
int usbmsc_rmtree(const char *path) {
    if (!g_fs_on && !usbmsc_mount()) return -1;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(path));
    FILINFO fi;
    FRESULT fr = f_stat(p, &fi);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) return 0;
    if (fr != FR_OK) { fail("看不到 %s (err %d)", p, (int)fr); return -1; }
    if (!(fi.fattrib & AM_DIR)) {
        fr = f_unlink(p);
        if (fr != FR_OK) { fail("删不掉 %s (err %d)", p, (int)fr); return -1; }
        return 0;
    }
    static DIR d;
    fr = f_opendir(&d, p);
    if (fr != FR_OK) { fail("列不出 %s (err %d)", p, (int)fr); return -1; }
    static FILINFO e;
    char name[256];
    for (;;) {
        fr = f_readdir(&d, &e);
        if (fr != FR_OK || e.fname[0] == 0) break;
        if (!strcmp(e.fname, ".") || !strcmp(e.fname, "..")) continue;
        snprintf(name, sizeof(name), "%s", e.fname);
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s/%s", strip(path), name);
        usbmsc_rmtree(sub);
    }
    f_closedir(&d);
    fr = f_unlink(p);
    if (fr != FR_OK && fr != FR_NO_FILE) { fail("删不掉目录 %s (err %d)", p, (int)fr); return -1; }
    sync_cache();
    return 0;
}

int64_t usbmsc_max_file(void) {
    if (!g_fs_on) return -1;
    return g_fs.fs_type == FS_EXFAT ? 0x7FFFFFFF0000ll : 0xFFFFFFFFll;
}

/* Sync, close and push the drive's own cache out. 0 only when all of it stuck. */
int usbmsc_finish(void *vh) {
    UsbFile *h = vh;
    if (!h) return -1;
    FRESULT fr = f_sync(&h->f);
    if (fr == FR_OK) fr = f_close(&h->f);
    else f_close(&h->f);
    free(h);
    if (fr != FR_OK) { fail("落盘失败 (err %d)", (int)fr); return -1; }
    sync_cache();
    return 0;
}

int usbmsc_mkdir(const char *path) {
    if (!g_fs_on && !usbmsc_mount()) return -1;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(path));
    FRESULT fr = f_mkdir(p);
    if (fr == FR_EXIST) return 0;
    if (fr != FR_OK) { fail("建不了目录 %s (err %d)", p, (int)fr); return -1; }
    sync_cache();
    return 0;
}

int usbmsc_unlink(const char *path) {
    if (!g_fs_on && !usbmsc_mount()) return -1;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(path));
    FRESULT fr = f_unlink(p);
    if (fr == FR_OK || fr == FR_NO_FILE || fr == FR_NO_PATH) return 0;
    fail("删不掉 %s (err %d)", p, (int)fr);
    return -1;
}

int usbmsc_stat(const char *path, bool *is_dir, int64_t *size) {    if (!g_fs_on && !usbmsc_mount()) return -1;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(path));
    FILINFO fi;
    FRESULT fr = f_stat(p, &fi);
    if (fr != FR_OK) return -1;
    if (is_dir) *is_dir = (fi.fattrib & AM_DIR) != 0;
    if (size) *size = (int64_t)fi.fsize;
    return 0;
}

int usbmsc_list(const char *dir, VfsEntry **out, int *count) {
    *out = NULL;
    *count = 0;
    if (!g_fs_on && !usbmsc_mount()) return -1;
    char p[768];
    snprintf(p, sizeof(p), USB_DRIVE "/%s", strip(dir ? dir : "/"));

    static DIR d;
    FRESULT fr = f_opendir(&d, p);
    if (fr != FR_OK) { fail("列不出目录 (err %d)", (int)fr); return -1; }

    int cap = 32, n = 0;
    VfsEntry *v = malloc((size_t)cap * sizeof(*v));
    if (!v) { f_closedir(&d); return -1; }
    static FILINFO fi;
    for (;;) {
        fr = f_readdir(&d, &fi);
        if (fr != FR_OK || fi.fname[0] == 0) break;
        if (!strcmp(fi.fname, "System Volume Information")) continue;
        if (n == cap) {
            cap *= 2;
            VfsEntry *w = realloc(v, (size_t)cap * sizeof(*v));
            if (!w) break;
            v = w;
        }
        snprintf(v[n].name, sizeof(v[n].name), "%s", fi.fname);
        v[n].is_dir = (fi.fattrib & AM_DIR) != 0;
        v[n].size = (int64_t)fi.fsize;
        n++;
    }
    f_closedir(&d);
    *out = v;
    *count = n;
    return 0;
}
