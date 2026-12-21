// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#ifdef __SWITCH__
#include <switch.h>
#else
#include <pthread.h>
typedef pthread_mutex_t Mutex;
typedef pthread_cond_t CondVar;
#endif
#include "nup.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NUP_STREAM_RING_SIZE
#define NUP_STREAM_RING_SIZE (16u * 1024 * 1024)
#endif
#ifndef NUP_STREAM_HISTORY_SIZE
#define NUP_STREAM_HISTORY_SIZE (8u * 1024 * 1024)
#endif
#define NUP_STREAM_TOC_MAX (64u * 1024 * 1024)

typedef struct {
    uint64_t off, size, filled;
    uint8_t *data;
} NupStreamSpan;

typedef struct NupStream {
    Mutex mutex;
    CondVar cv;
    char name[160];
    uint64_t size, write_pos, read_pos;
    uint8_t *ring;
    uint8_t *history;
    size_t history_head, history_len;
    uint64_t history_start;
    uint8_t *toc_data;
    size_t toc_size, toc_filled;
    uint8_t head[0x80];
    size_t head_filled;
    size_t ring_head, ring_used;
    NupStreamSpan *spans;
    size_t span_count, spans_ready;
    bool prepared, eof, failed;
    char error[200];
} NupStream;

void nup_stream_init(NupStream *s, const char *name, uint64_t size);
void nup_stream_destroy(NupStream *s);
bool nup_stream_prepare(NupStream *s, Nup *n, char *err, size_t errn);
int nup_stream_read(void *user, uint64_t off, void *buf, size_t n);
int nup_stream_write(NupStream *s, uint64_t off, const void *buf, size_t n);
void nup_stream_finish(NupStream *s);
void nup_stream_fail(NupStream *s, const char *reason);
bool nup_stream_is_ready(const NupStream *s);
uint64_t nup_stream_received(const NupStream *s);
const char *nup_stream_error(const NupStream *s);

#ifdef __cplusplus
}
#endif
