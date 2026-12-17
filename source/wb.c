// SPDX-License-Identifier: GPL-2.0-only
#include "wb.h"
#include "crypto.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBUF 3

typedef struct {
    uint64_t off;
    size_t n;
    bool quit;
} Job;

typedef struct {
    uint64_t off;
    uint32_t len;
    uint8_t sha[32];
} Sample;

struct Wb {
    WbWriteFn write;
    void *user;
    WbErrFn why;
    size_t size;
    int nbuf;
    uint8_t *buf[NBUF];
    Job job[NBUF];
    int head, tail, cur;
    PlatSem *free_sem, *full_sem;
    PlatThread *thread;
    int failed, stop;
    char err[200];
    uint64_t bytes, wait_ms;
    bool finished, threaded;
    uint64_t every;
    size_t slen;
    Sample *s;
    int ns, cap;
    Sample end;
    bool have_end;
    uint64_t end_at;
};

static void write_slot(Wb *w, int slot, uint64_t off, size_t n) {
    if (__atomic_load_n(&w->failed, __ATOMIC_ACQUIRE) || __atomic_load_n(&w->stop, __ATOMIC_ACQUIRE)) return;
    if (w->write(w->user, off, w->buf[slot], n) != 0) {
        const char *why = w->why ? w->why() : NULL;
        snprintf(w->err, sizeof(w->err), "%s", why && *why ? why : "write failed");
        __atomic_store_n(&w->failed, 1, __ATOMIC_RELEASE);
        return;
    }
    w->bytes += n;
}

static void writer(void *p) {
    Wb *w = p;
    for (;;) {
        plat_sem_wait(w->full_sem);
        int slot = w->tail;
        Job j = w->job[slot];
        w->tail = (w->tail + 1) % w->nbuf;
        if (j.quit) break;
        write_slot(w, slot, j.off, j.n);
        plat_sem_post(w->free_sem);
    }
}

Wb *wb_start(WbWriteFn write, void *user, WbErrFn why, size_t size) {
    Wb *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->write = write;
    w->user = user;
    w->why = why;
    w->size = size;
    w->cur = -1;
    for (int i = 0; i < NBUF; i++) {
        if (!(w->buf[i] = malloc(size))) break;
        w->nbuf++;
    }
    if (!w->nbuf) {
        free(w);
        return NULL;
    }
    if (w->nbuf >= 2 && (w->free_sem = plat_sem_new(w->nbuf)) && (w->full_sem = plat_sem_new(0)))
        w->thread = plat_thread_start(writer, w);
    if (!w->thread) {
        for (int i = 1; i < w->nbuf; i++) free(w->buf[i]), w->buf[i] = NULL;
        w->nbuf = 1;
        if (w->free_sem) plat_sem_free(w->free_sem);
        if (w->full_sem) plat_sem_free(w->full_sem);
        w->free_sem = w->full_sem = NULL;
    }
    w->threaded = w->thread != NULL;
    return w;
}

Wb *wb_start_inline(WbWriteFn write, void *user, WbErrFn why, size_t size) {
    Wb *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->write = write;
    w->user = user;
    w->why = why;
    w->size = size;
    w->cur = -1;
    if (!(w->buf[0] = malloc(size))) {
        free(w);
        return NULL;
    }
    w->nbuf = 1;
    w->threaded = false;
    return w;
}

size_t wb_size(const Wb *w) { return w->size; }
bool wb_threaded(const Wb *w) { return w->threaded; }

uint8_t *wb_buf(Wb *w) {
    if (w->cur < 0) {
        if (w->thread) {
            uint64_t t0 = plat_ms();
            plat_sem_wait(w->free_sem);
            w->wait_ms += plat_ms() - t0;
        }
        w->cur = w->head;
    }
    return w->buf[w->cur];
}

static void add_sample(Wb *w, uint64_t off, const uint8_t *data, size_t len) {
    if (w->ns == w->cap) {
        int cap = w->cap ? 2 * w->cap : 64;
        Sample *s = realloc(w->s, (size_t)cap * sizeof(Sample));
        if (!s) return;
        w->s = s;
        w->cap = cap;
    }
    Sample *s = &w->s[w->ns++];
    s->off = off;
    s->len = (uint32_t)len;
    fsha256(data, len, s->sha);
}

static void note(Wb *w, uint64_t off, const uint8_t *data, size_t n) {
    if (!w->every || !n) return;
    uint64_t end = off + n;
    for (uint64_t m = (off + w->every - 1) / w->every * w->every; m < end; m += w->every)
        add_sample(w, m, data + (m - off), end - m < w->slen ? (size_t)(end - m) : w->slen);
    if (end > w->end_at) {
        size_t len = n < w->slen ? n : w->slen;
        w->end.off = end - len;
        w->end.len = (uint32_t)len;
        fsha256(data + n - len, len, w->end.sha);
        w->have_end = true;
        w->end_at = end;
    }
}

bool wb_put(Wb *w, uint64_t off, size_t n) {
    if (w->finished || w->cur < 0 || n > w->size) return false;
    if (!n) return !wb_failed(w);
    note(w, off, w->buf[w->cur], n);
    if (!w->thread) {
        write_slot(w, w->cur, off, n);
        w->cur = -1;
        return !w->failed;
    }
    w->job[w->cur] = (Job){off, n, false};
    w->head = (w->head + 1) % w->nbuf;
    w->cur = -1;
    plat_sem_post(w->full_sem);
    return !wb_failed(w);
}

bool wb_write(Wb *w, uint64_t off, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n) {
        size_t k = n < w->size ? n : w->size;
        memcpy(wb_buf(w), p, k);
        if (!wb_put(w, off, k)) return false;
        p += k;
        off += k;
        n -= k;
    }
    return !wb_failed(w);
}

void wb_sample(Wb *w, uint64_t every, size_t len) {
    w->every = every;
    w->slen = len;
}

bool wb_finish(Wb *w) {
    if (!w->finished) {
        if (w->thread) {
            if (w->cur < 0) {
                plat_sem_wait(w->free_sem);
                w->cur = w->head;
            }
            w->job[w->cur] = (Job){0, 0, true};
            w->head = (w->head + 1) % w->nbuf;
            w->cur = -1;
            plat_sem_post(w->full_sem);
            plat_thread_join(w->thread);
            w->thread = NULL;
        }
        for (int i = 0; i < w->nbuf; i++) free(w->buf[i]), w->buf[i] = NULL;
        if (w->free_sem) plat_sem_free(w->free_sem);
        if (w->full_sem) plat_sem_free(w->full_sem);
        w->free_sem = w->full_sem = NULL;
        w->finished = true;
    }
    return !w->failed;
}

bool wb_failed(const Wb *w) { return __atomic_load_n(&w->failed, __ATOMIC_ACQUIRE) != 0; }
const char *wb_error(const Wb *w) { return wb_failed(w) ? w->err : ""; }

static int check_one(const Sample *s, WbReadFn read, void *user, uint8_t *b, uint64_t *bad_at) {
    uint8_t digest[32];
    if (read(user, s->off, b, s->len) != 0) {
        if (bad_at) *bad_at = s->off;
        return -1;
    }
    fsha256(b, s->len, digest);
    if (memcmp(digest, s->sha, 32)) {
        if (bad_at) *bad_at = s->off;
        return 1;
    }
    return 0;
}

int wb_check(const Wb *w, WbReadFn read, void *user, uint64_t *bad_at) {
    if (!w->every) return 0;
    uint8_t *b = malloc(w->slen ? w->slen : 1);
    if (!b) return -1;
    int r = 0;
    for (int i = 0; !r && i < w->ns; i++) r = check_one(&w->s[i], read, user, b, bad_at);
    if (!r && w->have_end) r = check_one(&w->end, read, user, b, bad_at);
    free(b);
    return r;
}

int wb_samples(const Wb *w) { return w->ns + (w->have_end ? 1 : 0); }
uint64_t wb_bytes(const Wb *w) { return w->bytes; }
uint64_t wb_wait_ms(const Wb *w) { return w->wait_ms; }

void wb_free(Wb *w) {
    if (!w) return;
    if (!w->finished) {
        __atomic_store_n(&w->stop, 1, __ATOMIC_RELEASE);
        wb_finish(w);
    }
    free(w->s);
    free(w);
}

int wb_vfs_write(void *file, uint64_t off, const void *buf, size_t n) {
    return vfs_write((VfsFile *)file, (int64_t)off, buf, n);
}

int wb_vfs_read(void *file, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)file, (int64_t)off, buf, n, &got) == 0 && got == n ? 0 : -1;
}
