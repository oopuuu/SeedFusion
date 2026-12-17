// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "util.h"

#define KLFS_CONTENTS "/kaihen/contents"
#define KLFS_FILES_WARN 12000
#define KLFS_OWN_SUFFIX ".host"
#define KLFS_NPDM_MARK "exefs.seedswap"

bool klfs_covers(uint64_t program);
void klfs_set_level(int level);
int klfs_level(void);
bool klfs_serves(uint64_t program);
void klfs_dir(uint64_t program, char *out, size_t n);
bool klfs_split(const char *path);
bool klfs_set_replace(const char *dir, bool on);
bool klfs_set_npdm(const char *dir, const uint8_t *npdm, size_t n);
#define KLFS_SIGNATURE_DATA_BYTES 0x4000
void klfs_signature_data_path(uint64_t program, char *out, size_t n);
#define KLFS_VERIFICATION_RECORD (0x20 + 0x1a4)
#define KLFS_VERIFICATION_MAX 16
void klfs_code_verification_path(uint64_t program, char *out, size_t n);
int klfs_romfs_files(const char *romfs_path);

int klfs_hosts_read(uint64_t **ids);
bool klfs_hosts_add(uint64_t id);
bool klfs_hosts_remove(uint64_t id);

bool klfs_park_own(const char *dir, bool park, char *err, size_t errn);
