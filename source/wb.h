// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WB_SPOT_EVERY (64ull << 20)
#define WB_SPOT_LEN (64u << 10)

typedef int (*WbWriteFn)(void *user, uint64_t off, const void *buf, size_t n);
typedef int (*WbReadFn)(void *user, uint64_t off, void *buf, size_t n);
typedef const char *(*WbErrFn)(void);

typedef struct Wb Wb;

Wb *wb_start(WbWriteFn write, void *user, WbErrFn why, size_t size);
/* Same buffer, no writer thread: for a target that must not be written from a
 * second thread (a FAT volume is not re-entrant, and the same volume is being
 * read for the package at the same time). */
Wb *wb_start_inline(WbWriteFn write, void *user, WbErrFn why, size_t size);
size_t wb_size(const Wb *w);
bool wb_threaded(const Wb *w);
uint8_t *wb_buf(Wb *w);
bool wb_put(Wb *w, uint64_t off, size_t n);
bool wb_write(Wb *w, uint64_t off, const void *data, size_t n);
void wb_sample(Wb *w, uint64_t every, size_t len);
bool wb_finish(Wb *w);
bool wb_failed(const Wb *w);
const char *wb_error(const Wb *w);
int wb_check(const Wb *w, WbReadFn read, void *user, uint64_t *bad_at);
int wb_samples(const Wb *w);
uint64_t wb_bytes(const Wb *w);
uint64_t wb_wait_ms(const Wb *w);
void wb_free(Wb *w);

int wb_vfs_write(void *file, uint64_t off, const void *buf, size_t n);
int wb_vfs_read(void *file, uint64_t off, void *buf, size_t n);
