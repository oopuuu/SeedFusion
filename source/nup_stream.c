// SPDX-License-Identifier: GPL-2.0-only
#include "nup_stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void app_log(const char *fmt, ...);

#ifndef __SWITCH__
static void mutexInit(Mutex *m) { pthread_mutex_init(m, NULL); }
static void mutexLock(Mutex *m) { pthread_mutex_lock(m); }
static void mutexUnlock(Mutex *m) { pthread_mutex_unlock(m); }
static void condvarInit(CondVar *c) { pthread_cond_init(c, NULL); }
static void condvarWait(CondVar *c, Mutex *m) { pthread_cond_wait(c, m); }
static void condvarWakeAll(CondVar *c) { pthread_cond_broadcast(c); }
#endif

static void wake(NupStream *s) { condvarWakeAll(&s->cv); }

void nup_stream_init(NupStream *s, const char *name, uint64_t size) {
    memset(s, 0, sizeof(*s));
    mutexInit(&s->mutex);
    condvarInit(&s->cv);
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "stream.nup");
    s->size = size;
    s->ring = malloc(NUP_STREAM_RING_SIZE);
    s->history = malloc(NUP_STREAM_HISTORY_SIZE);
    if (!s->ring || !s->history) {
        app_log("MTP stream: init OOM for %s (size=%llu ring=%u hist=%u)",
                s->name, (unsigned long long)size, NUP_STREAM_RING_SIZE, NUP_STREAM_HISTORY_SIZE);
        nup_stream_fail(s, "Not enough memory for the NUP stream buffer.");
    } else {
        app_log("MTP stream: init %s size=%llu ring=%u MiB hist=%u MiB",
                s->name, (unsigned long long)size, NUP_STREAM_RING_SIZE >> 20, NUP_STREAM_HISTORY_SIZE >> 20);
    }
}

void nup_stream_destroy(NupStream *s) {
    if (!s) return;
    free(s->ring);
    free(s->history);
    free(s->toc_data);
    for (size_t i = 0; i < s->span_count; i++) free(s->spans[i].data);
    free(s->spans);
    memset(s, 0, sizeof(*s));
}

static void fail_locked(NupStream *s, const char *reason) {
    if (!s->error[0]) snprintf(s->error, sizeof(s->error), "%s", reason ? reason : "NUP stream failed.");
    s->failed = true;
    s->eof = true;
    wake(s);
}

void nup_stream_fail(NupStream *s, const char *reason) {
    mutexLock(&s->mutex);
    fail_locked(s, reason);
    mutexUnlock(&s->mutex);
}

void nup_stream_finish(NupStream *s) {
    mutexLock(&s->mutex);
    s->eof = true;
    if (s->write_pos != s->size && !s->error[0])
        snprintf(s->error, sizeof(s->error), "The NUP ended at %llu of %llu bytes.",
                 (unsigned long long)s->write_pos, (unsigned long long)s->size);
    s->failed = s->write_pos != s->size;
    app_log("MTP stream: finish write=%llu/%llu read=%llu toc=%zu/%zu spans=%zu/%zu failed=%d err=%s",
            (unsigned long long)s->write_pos, (unsigned long long)s->size, (unsigned long long)s->read_pos,
            s->toc_filled, s->toc_size, s->spans_ready, s->span_count, (int)s->failed,
            s->error[0] ? s->error : "<none>");
    wake(s);
    mutexUnlock(&s->mutex);
}

static void cache_overlap(NupStream *s, uint64_t write_at, const uint8_t *data, size_t n) {
    for (size_t i = 0; i < s->span_count; i++) {
        NupStreamSpan *sp = &s->spans[i];
        if (sp->filled == sp->size || write_at >= sp->off + sp->size || write_at + n <= sp->off) continue;
        uint64_t begin = write_at > sp->off ? write_at : sp->off;
        uint64_t end = write_at + n < sp->off + sp->size ? write_at + n : sp->off + sp->size;
        size_t take = (size_t)(end - begin);
        memcpy(sp->data + (begin - sp->off), data + (begin - write_at), take);
        sp->filled += take;
        if (sp->filled == sp->size) s->spans_ready++;
    }
}

static bool prepare_span(NupStream *s, size_t index, uint64_t off, uint64_t size) {
    NupStreamSpan *sp = &s->spans[index];
    sp->off = off;
    sp->size = size;
    sp->data = malloc(size ? (size_t)size : 1);
    if (!sp->data) {
        fail_locked(s, "Not enough memory for the NUP code/control cache.");
        return false;
    }
    if (off + size <= s->read_pos) {
        fail_locked(s, "A code/control range was read before the stream cache was ready.");
        return false;
    }
    uint64_t begin = s->read_pos > off ? s->read_pos : off;
    uint64_t available = s->write_pos > begin ? s->write_pos - begin : 0;
    if (begin < off + size && available) {
        uint64_t end = off + size;
        if (end > s->write_pos) end = s->write_pos;
        size_t take = (size_t)(end - begin);
        size_t ring_at = (size_t)((s->ring_head + (begin - s->read_pos)) % NUP_STREAM_RING_SIZE);
        size_t first = take < NUP_STREAM_RING_SIZE - ring_at ? take : NUP_STREAM_RING_SIZE - ring_at;
        memcpy(sp->data + (begin - off), s->ring + ring_at, first);
        if (take > first) memcpy(sp->data + (begin - off) + first, s->ring, take - first);
        sp->filled += take;
        if (sp->filled == sp->size) s->spans_ready++;
    }
    return true;
}

bool nup_stream_prepare(NupStream *s, Nup *n, char *err, size_t errn) {
    if (!s || !n) return false;
    mutexLock(&s->mutex);
    if (s->prepared) { mutexUnlock(&s->mutex); return true; }
    const NupTitle *t = nup_newest(n), *base = nup_base(n);
    size_t count = t ? nup_exefs_span_count(n, t) : 0;
    size_t records = 0;
    if (t && t->record_size) records++;
    if (base && base != t && base->record_size) records++;
    s->spans = calloc(count + records, sizeof(*s->spans));
    if (!s->spans) {
        fail_locked(s, "Not enough memory for the NUP stream index.");
        mutexUnlock(&s->mutex);
        return false;
    }
    s->span_count = count + records;
    bool ok = true;
    for (size_t i = 0; i < count && ok; i++) {
        uint64_t off = 0, stored = 0;
        if (!nup_exefs_span(n, t, i, &off, &stored)) {
            snprintf(err, errn, "The NUP's code index is damaged.");
            ok = false;
            break;
        }
        ok = prepare_span(s, i, off, stored);
    }
    size_t at = count;
    if (ok && t && t->record_size) ok = prepare_span(s, at++, t->record_offset, t->record_size);
    if (ok && base && base != t && base->record_size) ok = prepare_span(s, at++, base->record_offset, base->record_size);
    if (ok) s->prepared = true;
    app_log("MTP stream: prepared ok=%d spans=%zu (exefs=%zu rec=%zu) ready=%zu read=%llu write=%llu",
            (int)ok, s->span_count, count, records, s->spans_ready,
            (unsigned long long)s->read_pos, (unsigned long long)s->write_pos);
    for (size_t i = 0; ok && i < s->span_count; i++) {
        app_log("MTP stream: span[%zu] off=%llu size=%llu filled=%llu",
                i, (unsigned long long)s->spans[i].off, (unsigned long long)s->spans[i].size,
                (unsigned long long)s->spans[i].filled);
    }
    mutexUnlock(&s->mutex);
    return ok;
}

static NupStreamSpan *find_span(NupStream *s, uint64_t off, size_t n) {
    for (size_t i = 0; i < s->span_count; i++) {
        NupStreamSpan *sp = &s->spans[i];
        if (off >= sp->off && off + n <= sp->off + sp->size) return sp;
    }
    return NULL;
}

static void drop_locked(NupStream *s, uint64_t to) {
    uint64_t take = to - s->read_pos;
    s->ring_head = (s->ring_head + (size_t)take) % NUP_STREAM_RING_SIZE;
    s->ring_used -= (size_t)take;
    s->read_pos = to;
}

static uint64_t stream_rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void cache_toc(NupStream *s, uint64_t off, const void *buf, size_t n) {
    if (off < 0x80) {
        size_t take = n < 0x80 - off ? n : (size_t)(0x80 - off);
        memcpy(s->head + off, buf, take);
        if (off + take > s->head_filled) s->head_filled = (size_t)(off + take);
    }
    if (!s->toc_data && s->head_filled >= 0x18) {
        uint64_t toc_off = stream_rd64(s->head + 8), toc_bytes = stream_rd64(s->head + 0x10);
        if (toc_off == 0x80 && toc_bytes && toc_bytes <= s->size - toc_off && toc_off + toc_bytes <= NUP_STREAM_TOC_MAX) {
            s->toc_size = (size_t)(toc_off + toc_bytes);
            s->toc_data = malloc(s->toc_size);
            if (s->toc_data) memcpy(s->toc_data, s->head, s->head_filled < s->toc_size ? s->head_filled : s->toc_size);
        }
    }
    if (s->toc_data && off < s->toc_size) {
        size_t take = n < s->toc_size - off ? n : s->toc_size - (size_t)off;
        memcpy(s->toc_data + off, buf, take);
        if (off + take > s->toc_filled) s->toc_filled = (size_t)(off + take);
    }
}

static size_t history_read(NupStream *s, uint64_t off, void *buf, size_t n) {
    if (!s->history_len || off < s->history_start || off >= s->read_pos) return 0;
    uint64_t available64 = s->history_start + s->history_len - off;
    size_t take = n;
    if (available64 < take) take = (size_t)available64;
    if (s->read_pos - off < take) take = (size_t)(s->read_pos - off);
    if (!take) return 0;
    size_t at = (size_t)((s->history_head + (off - s->history_start)) % NUP_STREAM_HISTORY_SIZE);
    size_t first = take < NUP_STREAM_HISTORY_SIZE - at ? take : NUP_STREAM_HISTORY_SIZE - at;
    memcpy(buf, s->history + at, first);
    if (take > first) memcpy((uint8_t *)buf + first, s->history, take - first);
    return take;
}

static void history_push(NupStream *s, uint64_t off, const void *buf, size_t n) {
    if (!s->history || !n) return;
    if (n >= NUP_STREAM_HISTORY_SIZE) {
        s->history_start = off + n - NUP_STREAM_HISTORY_SIZE;
        s->history_head = 0;
        s->history_len = NUP_STREAM_HISTORY_SIZE;
        memcpy(s->history, (const uint8_t *)buf + n - NUP_STREAM_HISTORY_SIZE, NUP_STREAM_HISTORY_SIZE);
        return;
    }
    if (!s->history_len || off != s->history_start + s->history_len) {
        s->history_start = off;
        s->history_head = 0;
        s->history_len = 0;
    }
    size_t overflow = s->history_len + n > NUP_STREAM_HISTORY_SIZE ? s->history_len + n - NUP_STREAM_HISTORY_SIZE : 0;
    if (overflow) {
        s->history_head = (s->history_head + overflow) % NUP_STREAM_HISTORY_SIZE;
        s->history_start += overflow;
        s->history_len -= overflow;
    }
    size_t at = (s->history_head + s->history_len) % NUP_STREAM_HISTORY_SIZE;
    size_t first = n < NUP_STREAM_HISTORY_SIZE - at ? n : NUP_STREAM_HISTORY_SIZE - at;
    memcpy(s->history + at, buf, first);
    if (n > first) memcpy(s->history, (const uint8_t *)buf + first, n - first);
    s->history_len += n;
}

int nup_stream_read(void *user, uint64_t off, void *buf, size_t n) {
    NupStream *s = user;
    if (!s || off + n > s->size) return -1;
    mutexLock(&s->mutex);
    if (s->toc_data && off + n <= s->toc_filled) {
        memcpy(buf, s->toc_data + off, n);
        mutexUnlock(&s->mutex);
        return 0;
    }
    NupStreamSpan *sp = find_span(s, off, n);
    if (!sp && off < s->read_pos) {
        size_t prefix = history_read(s, off, buf, n);
        if (prefix == n) {
            mutexUnlock(&s->mutex);
            return 0;
        }
        if (prefix) {
            off += prefix;
            buf = (uint8_t *)buf + prefix;
            n -= prefix;
        }
    }
    if (sp) {
        if (sp->filled != sp->size)
            app_log("MTP stream: waiting span off=%llu filled=%llu size=%llu read=%llu write=%llu",
                    (unsigned long long)sp->off, (unsigned long long)sp->filled, (unsigned long long)sp->size,
                    (unsigned long long)s->read_pos, (unsigned long long)s->write_pos);
        while (sp->filled != sp->size && !s->failed) {
            if (s->ring_used == NUP_STREAM_RING_SIZE && sp->off + sp->filled >= s->write_pos) {
                app_log("MTP stream: span deadlocked on full ring (span=%llu+%llu write=%llu read=%llu)",
                        (unsigned long long)sp->off, (unsigned long long)sp->filled,
                        (unsigned long long)s->write_pos, (unsigned long long)s->read_pos);
                fail_locked(s, "The .nup keeps part of its code too far from the rest to install it while it arrives. "
                               "Copy it to the SD card and convert it there.");
                break;
            }
            condvarWait(&s->cv, &s->mutex);
        }
        if (sp->filled == sp->size) {
            memcpy(buf, sp->data + (off - sp->off), n);
            mutexUnlock(&s->mutex);
            return 0;
        }
        app_log("MTP stream: span wait aborted off=%llu filled=%llu size=%llu err=%s",
                (unsigned long long)sp->off, (unsigned long long)sp->filled, (unsigned long long)sp->size,
                s->error[0] ? s->error : "<none>");
    } else {
        if (off < s->read_pos) {
            char backward[220];
            snprintf(backward, sizeof(backward), "The NUP converter asked for an uncached backward read (off=%llu, read=%llu, len=%zu); the stream was stopped instead of risking corrupt output.",
                     (unsigned long long)off, (unsigned long long)s->read_pos, n);
            app_log("MTP stream: %s", backward);
            fail_locked(s, "This .nup's files are in an order that can't be installed while it arrives. Copy it to the "
                           "SD card and convert it there.");
        } else {
            size_t done = 0;
            while (done < n && !s->failed) {
                uint64_t target = off + done;
                while (s->read_pos < target && !s->failed) {
                    uint64_t skip_to = target < s->write_pos ? target : s->write_pos;
                    drop_locked(s, skip_to);
                    wake(s);
                    if (s->read_pos < target && !s->eof) condvarWait(&s->cv, &s->mutex);
                    else if (s->read_pos < target) break;
                }
                uint64_t last_wait_log = 0;
                while (s->read_pos == s->write_pos && !s->failed && !s->eof) {
                    uint64_t now = plat_ms();
                    if (!last_wait_log || now - last_wait_log >= 5000) {
                        last_wait_log = now;
                        app_log("MTP stream: consumer waiting for USB data at read=%llu target=%llu len=%zu",
                                (unsigned long long)s->read_pos, (unsigned long long)target, n);
                    }
                    condvarWait(&s->cv, &s->mutex);
                }
                if (s->failed || s->read_pos > target) break;
                if (s->read_pos < target || s->read_pos == s->write_pos) break;
                size_t available = (size_t)(s->write_pos - s->read_pos);
                size_t take = n - done < available ? n - done : available;
                size_t ring_at = (size_t)(s->read_pos % NUP_STREAM_RING_SIZE);
                size_t first = take < NUP_STREAM_RING_SIZE - ring_at ? take : NUP_STREAM_RING_SIZE - ring_at;
                memcpy((uint8_t *)buf + done, s->ring + ring_at, first);
                if (take > first) memcpy((uint8_t *)buf + done + first, s->ring, take - first);
                cache_toc(s, target, (uint8_t *)buf + done, take);
                history_push(s, target, (uint8_t *)buf + done, take);
                drop_locked(s, target + take);
                wake(s);
                done += take;
            }
            if (done == n) {
                mutexUnlock(&s->mutex);
                return 0;
            }
            if (!s->error[0]) fail_locked(s, "The NUP stream ended before the requested data arrived.");
        }
    }
    mutexUnlock(&s->mutex);
    return -1;
}

int nup_stream_write(NupStream *s, uint64_t off, const void *buf, size_t n) {
    if (!s || !n) return 0;
    mutexLock(&s->mutex);
    if (off != s->write_pos) {
        app_log("MTP stream: out-of-order write off=%llu expected=%llu len=%zu",
                (unsigned long long)off, (unsigned long long)s->write_pos, n);
        fail_locked(s, "The NUP transport wrote data out of order.");
        mutexUnlock(&s->mutex);
        return -1;
    }
    const uint8_t *in = buf;
    size_t left = n;
    uint64_t last_full_log = 0;
    while (left && !s->failed) {
        size_t free_bytes = NUP_STREAM_RING_SIZE - s->ring_used;
        while (!free_bytes && !s->failed) {
            uint64_t now = plat_ms();
            if (!last_full_log || now - last_full_log >= 5000) {
                last_full_log = now;
                app_log("MTP stream: ring full, USB writer waiting (write=%llu read=%llu used=%zu)",
                        (unsigned long long)s->write_pos, (unsigned long long)s->read_pos, s->ring_used);
            }
            condvarWait(&s->cv, &s->mutex);
            free_bytes = NUP_STREAM_RING_SIZE - s->ring_used;
        }
        if (s->failed) break;
        size_t tail = NUP_STREAM_RING_SIZE - ((s->write_pos) % NUP_STREAM_RING_SIZE);
        size_t take = left < free_bytes ? left : free_bytes;
        if (take > tail) take = tail;
        size_t ring_at = (size_t)(s->write_pos % NUP_STREAM_RING_SIZE);
        memcpy(s->ring + ring_at, in, take);
        cache_overlap(s, off, in, take);
        s->write_pos += take;
        s->ring_used += take;
        off += take;
        in += take;
        left -= take;
        wake(s);
    }
    mutexUnlock(&s->mutex);
    return left ? -1 : 0;
}

bool nup_stream_is_ready(const NupStream *s) { return s && s->eof && !s->failed && s->write_pos == s->size; }
uint64_t nup_stream_received(const NupStream *s) { return s ? s->write_pos : 0; }
const char *nup_stream_error(const NupStream *s) { return s && s->error[0] ? s->error : NULL; }
