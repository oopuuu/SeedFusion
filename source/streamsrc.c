/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#include "platform.h"
#include "streamsrc.h"

#define STALL_TICKS 150 /* 100 ms each: 15 s with no new byte at all */

/* Spill mode: the incoming file is cut into chunks on the card, and every chunk
 * the converter has gone past is deleted again. A package bigger than RAM can
 * therefore be converted, and the card never has to hold two full copies. */
#define SPILL_CHUNK (256ull << 20)
#define SPILL_MARGIN (512ull << 20) /* keep this much behind before deleting */

struct StreamSrc {
    Mutex m;
    CondVar cv;
    uint8_t *buf;
    uint64_t cap, pin, win;
    uint64_t size;
    uint64_t written;
    uint64_t head;
    uint64_t rpos;
    uint64_t cov;
    bool eof, failed, drained, owned;
    /* chunked-on-card mode */
    bool spill;
    char dir[320];
    char base[64];
    uint64_t del_before;
    uint64_t dropped;
    char err[160];
};

static void chunk_path(StreamSrc *s, uint64_t idx, char *out, size_t n) {
    snprintf(out, n, "%s/%s.p%04llu", s->dir, s->base, (unsigned long long)idx);
}

/* Bytes of this package that are still on the card and will be deleted once
 * they have been read: the converter may count them as available room. */
static void bonus_update(StreamSrc *s) {
    const uint64_t live = s->written > s->dropped ? s->written - s->dropped : 0;
    plat_set_free_bonus((int64_t)live);
}

StreamSrc *stream_new_spill(const char *dir, const char *base) {
    StreamSrc *s = (StreamSrc *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->spill = true;
    snprintf(s->dir, sizeof(s->dir), "%s", dir);
    snprintf(s->base, sizeof(s->base), "%s", base);
    mutexInit(&s->m);
    condvarInit(&s->cv);
    return s;
}

StreamSrc *stream_new(uint64_t size, uint64_t pin, uint64_t window) {
    StreamSrc *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    if (pin < (1ull << 20)) pin = 1ull << 20;
    if (window < (8ull << 20)) window = 8ull << 20;
    s->cap = pin + window;
    s->pin = pin;
    s->win = window;
    s->size = size;
    s->owned = true;
    s->buf = malloc((size_t)s->cap);
    if (!s->buf) {
        free(s);
        return NULL;
    }
    mutexInit(&s->m);
    condvarInit(&s->cv);
    return s;
}

static uint8_t *g_pool = NULL;
static size_t g_pool_cap = 0;

size_t stream_pool_init(size_t bytes) {
    if (g_pool) return g_pool_cap;
    static const size_t try_bytes[] = {256u << 20, 192u << 20, 128u << 20, 96u << 20, 64u << 20};
    for (unsigned i = 0; i < sizeof(try_bytes) / sizeof(*try_bytes); i++) {
        size_t want = try_bytes[i];
        if (bytes && want > bytes) want = bytes;
        uint8_t *p = (uint8_t *)malloc(want);
        if (!p) continue;
        for (size_t j = 0; j < want; j += 4096) p[j] = 0;
        g_pool = p;
        g_pool_cap = want;
        return want;
    }
    return 0;
}

size_t stream_pool_size(void) { return g_pool_cap; }

StreamSrc *stream_new_pooled(uint64_t size, uint64_t pin, uint64_t window) {
    (void)pin;
    (void)window;
    if (!g_pool || g_pool_cap < (24ull << 20)) return NULL;

    StreamSrc *s = (StreamSrc *)calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->cap = g_pool_cap;
    s->pin = 0;
    s->win = s->cap;
    s->size = size;
    s->buf = g_pool;
    s->owned = false;
    mutexInit(&s->m);
    condvarInit(&s->cv);
    return s;
}

/* Deletes every chunk still on the card. */
void stream_discard(StreamSrc *s) {
    if (!s || !s->spill) return;
    mutexLock(&s->m);
    const uint64_t upto = s->written ? (s->written - 1) / SPILL_CHUNK : 0;
    const uint64_t from = s->del_before;
    s->del_before = upto + 1;
    s->dropped = s->written;
    plat_set_free_bonus(0);
    mutexUnlock(&s->m);

    for (uint64_t i = from; i <= upto; i++) {
        char path[420];
        chunk_path(s, i, path, sizeof(path));
        vfs_delete(VFS_SD, path);
    }
}

void stream_free(StreamSrc *s) {
    if (!s) return;
    if (s->spill) stream_discard(s);
    else if (s->owned) free(s->buf);
    free(s);
}

/* ---- chunked-on-card mode ------------------------------------------------ */

int stream_fit_size(StreamSrc *s, uint64_t size) {
    if (!s) return -1;
    if (s->spill) return 0;
    if (size == 0) return 0;

    mutexLock(&s->m);
    if (!s->owned) {          /* 共享池借来的缓冲，不能自己缩放 */
        s->size = size;
        mutexUnlock(&s->m);
        return -1;
    }
    if (size > s->cap) {
        const uint64_t want = size + (24ull << 20);
        uint8_t *p = (uint8_t *)realloc(s->buf, (size_t)want);
        if (!p) {
            mutexUnlock(&s->m);
            return -1;
        }
        s->buf = p;
        s->cap = want;
        s->pin = 0;
        s->win = want;
    }
    s->size = size;
    condvarWakeAll(&s->cv);
    mutexUnlock(&s->m);
    return 0;
}

static int spill_push(StreamSrc *s, uint64_t off, const void *buf, size_t n) {
    const uint8_t *p = buf;
    size_t done = 0;

    mutexLock(&s->m);
    if (s->failed) {
        mutexUnlock(&s->m);
        return -1;
    }
    if (off != s->written) {
        snprintf(s->err, sizeof(s->err), "写入顺序被打乱");
        s->failed = true;
        mutexUnlock(&s->m);
        return -1;
    }
    mutexUnlock(&s->m);

    while (done < n) {
        mutexLock(&s->m);
        if (s->failed) {
            mutexUnlock(&s->m);
            return -1;
        }
        const uint64_t pos = s->written;
        const uint64_t idx = pos / SPILL_CHUNK;
        const uint64_t in = pos % SPILL_CHUNK;
        size_t k = (size_t)(SPILL_CHUNK - in);
        if (k > n - done) k = n - done;
        mutexUnlock(&s->m);

        char path[420];
        chunk_path(s, idx, path, sizeof(path));

        bool is_dir = false;
        int64_t have = 0;
        if (vfs_stat(VFS_SD, path, &is_dir, &have) != 0) {
            if (vfs_create(VFS_SD, path, 0) != 0) {
                mutexLock(&s->m);
                snprintf(s->err, sizeof(s->err), "卡上新建分块失败（空间不够？）");
                s->failed = true;
                mutexUnlock(&s->m);
                return -1;
            }
        }

        VfsFile *f = vfs_open(VFS_SD, path, true);
        int rc = -1;
        if (f) {
            rc = vfs_write(f, (int64_t)in, p + done, k);
            vfs_flush(f);
            vfs_close(f);
        }
        if (rc != 0) {
            mutexLock(&s->m);
            snprintf(s->err, sizeof(s->err), "卡上写不进去（空间不够？）");
            s->failed = true;
            mutexUnlock(&s->m);
            return -1;
        }

        mutexLock(&s->m);
        s->written += k;
        bonus_update(s);
        mutexUnlock(&s->m);
        condvarWakeAll(&s->cv);
        done += k;
    }
    return 0;
}

/* Chunks that are far enough behind the reading front are no longer needed, so
 * the space they take can go to the files the conversion is writing.
 *
 * `cov` only grows while the reads stay near it: the converter first jumps to
 * the end of the package for the tables and comes back to the head afterwards,
 * and nothing may be deleted during that jump. */
static void spill_drop(StreamSrc *s) {
    uint64_t kill_from, kill_to = 0, written_now = 0;
    mutexLock(&s->m);
    const uint64_t want = s->cov > SPILL_MARGIN ? (s->cov - SPILL_MARGIN) / SPILL_CHUNK : 0;
    kill_from = s->del_before;
    written_now = s->written;
    if (want > kill_from) {
        kill_to = want;
        s->del_before = want;
    }
    mutexUnlock(&s->m);

    for (uint64_t i = kill_from; i < kill_to; i++) {
        char path[420];
        chunk_path(s, i, path, sizeof(path));
        vfs_delete(VFS_SD, path);

        mutexLock(&s->m);
        const uint64_t start = i * SPILL_CHUNK;
        if (written_now > start) {
            const uint64_t have = written_now - start;
            s->dropped += have > SPILL_CHUNK ? SPILL_CHUNK : have;
        }
        mutexUnlock(&s->m);
    }
    if (kill_to > kill_from) {
        mutexLock(&s->m);
        bonus_update(s);
        mutexUnlock(&s->m);
    }
}

static int spill_read(StreamSrc *s, uint64_t off, void *buf, size_t n, size_t *got) {
    uint8_t *out = buf;
    size_t done = 0;
    int ticks = 0;
    uint64_t seen;

    mutexLock(&s->m);
    seen = s->written;
    while (done < n) {
        if (s->failed) {
            mutexUnlock(&s->m);
            if (got) *got = done;
            return -1;
        }
        const uint64_t pos = off + done;
        if (pos >= s->written) {
            if (s->eof || s->drained) break;
            if (s->written != seen) {
                seen = s->written;
                ticks = 0;
            } else if (++ticks > STALL_TICKS) {
                snprintf(s->err, sizeof(s->err), "电脑那边 %llu MB 之后没有新数据了",
                         (unsigned long long)(s->written >> 20));
                s->failed = true;
                mutexUnlock(&s->m);
                if (got) *got = done;
                return -1;
            }
            condvarWaitTimeout(&s->cv, &s->m, 100000000ull);
            continue;
        }

        const uint64_t idx = pos / SPILL_CHUNK;
        const uint64_t in = pos % SPILL_CHUNK;
        size_t k = (size_t)(SPILL_CHUNK - in);
        if (k > n - done) k = n - done;
        if ((uint64_t)k > s->written - pos) k = (size_t)(s->written - pos);
        if (idx < s->del_before) {
            snprintf(s->err, sizeof(s->err), "需要重读已删掉的分块 %llu", (unsigned long long)idx);
            s->failed = true;
            mutexUnlock(&s->m);
            if (got) *got = done;
            return -1;
        }
        mutexUnlock(&s->m);

        char path[420];
        chunk_path(s, idx, path, sizeof(path));
        size_t g = 0;
        VfsFile *f = vfs_open(VFS_SD, path, false);
        int rc = -1;
        if (f) {
            rc = vfs_read(f, (int64_t)in, out + done, k, &g);
            vfs_close(f);
        }

        mutexLock(&s->m);
        if (rc != 0 || g == 0) {
            snprintf(s->err, sizeof(s->err), "分块 %llu 读不出来", (unsigned long long)idx);
            s->failed = true;
            mutexUnlock(&s->m);
            if (got) *got = done;
            return -1;
        }
        done += g;
        if (off + done > s->rpos) s->rpos = off + done;
        /* A read that starts near where the last one ended means the converter
         * is walking the package in order, so the front may move on. */
        if (off <= s->cov + (64ull << 20) && off + done > s->cov) s->cov = off + done;
        mutexUnlock(&s->m);
        spill_drop(s);
        mutexLock(&s->m);
    }
    if (off + done > s->rpos) s->rpos = off + done;
    mutexUnlock(&s->m);
    if (got) *got = done;
    return 0;
}

/* ---- in-RAM mode --------------------------------------------------------- */

static void store(StreamSrc *s, uint64_t pos, const uint8_t *src, size_t n) {
    while (n) {
        if (pos < s->pin) {
            size_t k = (size_t)(s->pin - pos);
            if (k > n) k = n;
            memcpy(s->buf + pos, src, k);
            pos += k;
            src += k;
            n -= k;
        } else {
            const uint64_t q = pos - s->pin;
            const uint64_t at = q % s->win;
            size_t k = (size_t)(s->win - at);
            if (k > n) k = n;
            memcpy(s->buf + s->pin + at, src, k);
            pos += k;
            src += k;
            n -= k;
        }
    }
}

static void drop_old(StreamSrc *s) {
    if (s->drained) {
        s->head = s->written;
        return;
    }
    const uint64_t keep_from = s->written > s->win ? s->written - s->win : 0;
    if (keep_from > s->head) s->head = keep_from;
}

int stream_push(StreamSrc *s, uint64_t off, const void *buf, size_t n) {
    if (!s || !n) return 0;
    if (s->spill) return spill_push(s, off, buf, n);
    if (!s->buf) return 0;

    const uint8_t *p = buf;
    size_t done = 0;
    mutexLock(&s->m);
    while (done < n) {
        if (s->failed) {
            mutexUnlock(&s->m);
            return -1;
        }
        if (off + done != s->written) {
            snprintf(s->err, sizeof(s->err), "写入顺序被打乱");
            s->failed = true;
            mutexUnlock(&s->m);
            return -1;
        }
        drop_old(s);
        const uint64_t rd = s->rpos < s->written ? s->rpos : s->written;
        if (!s->drained && s->written - rd >= s->win) {
            condvarWaitTimeout(&s->cv, &s->m, 100000000ull);
            continue;
        }
        size_t k = (size_t)(n - done);
        store(s, s->written, p + done, k);
        s->written += k;
        done += k;
        condvarWakeAll(&s->cv);
    }
    mutexUnlock(&s->m);
    return 0;
}

void stream_set_size(StreamSrc *s, uint64_t size) {
    if (!s) return;
    mutexLock(&s->m);
    if (size > s->written) s->size = size;
    mutexUnlock(&s->m);
}

void stream_finish(StreamSrc *s) {
    if (!s) return;
    mutexLock(&s->m);
    s->eof = true;
    if (s->size < s->written) s->size = s->written;
    condvarWakeAll(&s->cv);
    mutexUnlock(&s->m);
}

void stream_abort(StreamSrc *s) {
    if (!s) return;
    mutexLock(&s->m);
    if (!s->err[0]) snprintf(s->err, sizeof(s->err), "传输被中止");
    s->failed = true;
    condvarWakeAll(&s->cv);
    mutexUnlock(&s->m);
}

int stream_read(StreamSrc *s, uint64_t off, void *buf, size_t n, size_t *got) {
    if (got) *got = 0;
    if (!s) return -1;
    if (s->spill) return spill_read(s, off, buf, n, got);

    uint8_t *out = buf;
    size_t done = 0;
    int ticks = 0;
    uint64_t seen = 0;
    mutexLock(&s->m);
    seen = s->written;
    while (done < n) {
        if (s->failed) {
            mutexUnlock(&s->m);
            if (got) *got = done;
            return -1;
        }
        const uint64_t pos = off + done;
        if (pos < s->pin) {
            const uint64_t avail = s->written < s->pin ? s->written : s->pin;
            if (pos < avail) {
                size_t k = (size_t)(n - done);
                if ((uint64_t)k > avail - pos) k = (size_t)(avail - pos);
                memcpy(out + done, s->buf + pos, k);
                done += k;
                continue;
            }
        } else if (pos < s->head) {
            snprintf(s->err, sizeof(s->err), "需要回读已被丢弃的数据");
            s->failed = true;
            mutexUnlock(&s->m);
            if (got) *got = done;
            return -1;
        } else if (pos < s->written) {
            const uint64_t avail = s->written - pos;
            size_t k = (size_t)(n - done);
            if ((uint64_t)k > avail) k = (size_t)avail;
            const uint64_t at = (pos - s->pin) % s->win;
            const size_t first = (size_t)(s->win - at) < k ? (size_t)(s->win - at) : k;
            memcpy(out + done, s->buf + s->pin + at, first);
            if (k > first) memcpy(out + done + first, s->buf + s->pin, k - first);
            done += k;
            continue;
        }
        if (s->eof || s->drained) break;
        if (s->written != seen) {
            seen = s->written;
            ticks = 0;
        } else if (++ticks > STALL_TICKS) {
            snprintf(s->err, sizeof(s->err), "卡在 %llu MB 等数据",
                     (unsigned long long)((off + done) >> 20));
            s->failed = true;
            mutexUnlock(&s->m);
            if (got) *got = done;
            return -1;
        }
        condvarWaitTimeout(&s->cv, &s->m, 100000000ull);
    }
    if (off + done > s->rpos) s->rpos = off + done;
    mutexUnlock(&s->m);
    if (got) *got = done;
    return 0;
}

uint64_t stream_size(StreamSrc *s) {
    if (!s) return 0;
    mutexLock(&s->m);
    const uint64_t v = s->size ? s->size : s->written;
    mutexUnlock(&s->m);
    return v;
}

uint64_t stream_written(StreamSrc *s) {
    if (!s) return 0;
    return s->written;
}

uint64_t stream_read_pos(StreamSrc *s) { return s ? s->rpos : 0; }

uint64_t stream_ahead_pos(StreamSrc *s) {
    if (!s) return 0;
    return s->written;
}

uint64_t stream_capacity(StreamSrc *s) { return s ? s->cap : 0; }

bool stream_is_spill(StreamSrc *s) { return s && s->spill; }

bool stream_eof(StreamSrc *s) {
    if (!s) return true;
    mutexLock(&s->m);
    const bool v = s->eof;
    mutexUnlock(&s->m);
    return v;
}

bool stream_failed(StreamSrc *s) {
    if (!s) return true;
    mutexLock(&s->m);
    const bool v = s->failed;
    mutexUnlock(&s->m);
    return v;
}

const char *stream_error(StreamSrc *s) {
    static char out[160];
    if (!s) return "stream";
    mutexLock(&s->m);
    snprintf(out, sizeof(out), "%s", s->err[0] ? s->err : "未知错误");
    mutexUnlock(&s->m);
    return out;
}

void stream_drain(StreamSrc *s) {
    if (!s) return;
    mutexLock(&s->m);
    s->drained = true;
    s->head = s->written;
    condvarWakeAll(&s->cv);
    mutexUnlock(&s->m);
}
