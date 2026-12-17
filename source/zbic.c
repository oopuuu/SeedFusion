// SPDX-License-Identifier: GPL-2.0-only
#define __EMSCRIPTEN__ 1
#define ZSTD_ZBIC_SUPPORT 1
#define NDEBUG 1
#include "vendor/zstd-zbic/zstd.inc"

long zbic_decompress(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size);

long zbic_decompress(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size) {
    size_t r = ZSTD_decompress(dst, dst_size, src, src_size);
    return ZSTD_isError(r) ? -1 : (long)r;
}
