// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t enc[44], dec[44];
} Aes128;

void aes128_init(Aes128 *ctx, const uint8_t key[16]);
void aes128_encrypt_block(const Aes128 *ctx, const uint8_t in[16], uint8_t out[16]);
void aes128_decrypt_block(const Aes128 *ctx, const uint8_t in[16], uint8_t out[16]);

void aes128_ecb_decrypt(const uint8_t key[16], const uint8_t *in, uint8_t *out, size_t n);
void aes128_ecb_encrypt(const uint8_t key[16], const uint8_t *in, uint8_t *out, size_t n);
void aes128_ctr(const Aes128 *ctx, const uint8_t counter[16], size_t skip, const uint8_t *in, uint8_t *out, size_t n);
void aes128_xts_decrypt(const uint8_t key[32], uint64_t first_sector, const uint8_t *in, uint8_t *out, size_t n);
void aes128_xts_encrypt(const uint8_t key[32], uint64_t first_sector, const uint8_t *in, uint8_t *out, size_t n);

bool keys_get(const char *text, const char *name, uint8_t *out, size_t len);

void ctr_crypt(const uint8_t key[16], const uint8_t counter[16], size_t skip, const uint8_t *in, uint8_t *out, size_t n);
void nca_counter(uint64_t upper, uint64_t nca_offset, uint8_t out[16]);

typedef struct {
    uint64_t opaque[32];
} FastSha256;
void fsha256_init(FastSha256 *ctx);
void fsha256_update(FastSha256 *ctx, const void *data, size_t n);
void fsha256_final(FastSha256 *ctx, uint8_t out[32]);
void fsha256(const void *data, size_t n, uint8_t out[32]);
