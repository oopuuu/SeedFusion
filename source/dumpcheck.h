// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool rsa2048_pss_sha256_verify(const uint8_t modulus[256], const uint8_t signature[256], const uint8_t *msg, size_t n);
bool rsa2048_pss_sha256_verify_digest(const uint8_t modulus[256], const uint8_t signature[256], const uint8_t mhash[32]);
bool rsa3072_pss_sha256_verify(const uint8_t modulus[384], const uint8_t signature[384], const uint8_t *msg, size_t n);
bool rsa3072_pss_sha256_verify_digest(const uint8_t modulus[384], const uint8_t signature[384], const uint8_t mhash[32]);
bool nca_header_signed(const uint8_t *header);

char *romfs_names(const uint8_t *image, size_t size, int *count);

typedef struct {
    const char *name;
    const uint8_t *image;
    size_t size;
    int is_signed;
} DlcPack;

typedef enum { DLC_OK, DLC_WARN, DLC_REFUSE } DlcVerdict;
DlcVerdict dlc_judge(const DlcPack *pack, const DlcPack *others, int n, char *msg, size_t msgn);
