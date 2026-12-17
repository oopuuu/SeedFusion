/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A file image that is fed by the MTP server instead of the SD card.
 *
 * The first `pin` bytes and a `window` of the newest bytes are kept in RAM.
 * Anything older than the window is dropped, so a game never needs more RAM
 * than pin + window, and it never needs room for the whole dump on the card.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct StreamSrc StreamSrc;

StreamSrc *stream_new(uint64_t size, uint64_t pin, uint64_t window);

/* Cut the incoming file into 256 MB chunks under `dir` and read it back from
 * there. Chunks the converter has gone past are deleted, so a package bigger
 * than RAM converts without ever needing room for two copies. */
StreamSrc *stream_new_spill(const char *dir, const char *base);
bool stream_is_spill(StreamSrc *s);
void stream_discard(StreamSrc *s);

/* Reserve the RAM before the server starts and reuse it for every copy. */
size_t stream_pool_init(size_t bytes);
size_t stream_pool_size(void);
StreamSrc *stream_new_pooled(uint64_t size, uint64_t pin, uint64_t window);
void stream_free(StreamSrc *s);

/* MTP side: data arriving in file order. */
int stream_push(StreamSrc *s, uint64_t off, const void *buf, size_t n);
/* Once the size is known and nothing has arrived yet, take a buffer big enough
 * to hold the whole package, so the converter can read it in any order. */
int stream_fit_size(StreamSrc *s, uint64_t size);
void stream_set_size(StreamSrc *s, uint64_t size);
void stream_finish(StreamSrc *s);
void stream_abort(StreamSrc *s);

/* Reader side: the converter. Blocks until the bytes have arrived. */
int stream_read(StreamSrc *s, uint64_t off, void *buf, size_t n, size_t *got);

uint64_t stream_size(StreamSrc *s);
uint64_t stream_written(StreamSrc *s);
/* Where the reader is, and how far the writer has been allowed to run: the two
 * numbers that tell a stall from a healthy transfer in the log. */
uint64_t stream_read_pos(StreamSrc *s);
uint64_t stream_ahead_pos(StreamSrc *s);
uint64_t stream_capacity(StreamSrc *s);
bool stream_eof(StreamSrc *s);
bool stream_failed(StreamSrc *s);
const char *stream_error(StreamSrc *s);

/* After the conversion: throw the rest away so the copy can finish. */
void stream_drain(StreamSrc *s);

/* vfs: let this path be opened as the streaming source. */
void vfs_bind_stream(const char *path, StreamSrc *s);

#ifdef __cplusplus
}
#endif
