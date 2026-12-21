// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nupkg.h"
#include "platform.h"

typedef struct HomePrebuild HomePrebuild;

HomePrebuild *home_prebuild_start(HomeWhere where, uint64_t program_id, uint64_t romfs_size, uint64_t code_image_size,
                                     char *err, size_t errn);
int home_prebuild_write(void *user, uint64_t off, const void *buf, size_t n);
bool home_prebuild_finish_data(HomePrebuild *pb, char *err, size_t errn);
void home_prebuild_destroy(HomePrebuild *pb, bool delete_placeholder);
int home_prebuild_cleanup_orphans(void);

bool home_prebuild_ready(const HomePrebuild *pb);
const char *home_prebuild_error(const HomePrebuild *pb);
uint64_t home_prebuild_romfs_size(const HomePrebuild *pb);
uint64_t home_prebuild_allocated_size(const HomePrebuild *pb);
uint64_t home_prebuild_code_image_size(const HomePrebuild *pb);
uint64_t home_prebuild_code_sec(const HomePrebuild *pb);
const uint8_t *home_prebuild_content_id(const HomePrebuild *pb);
const uint8_t *home_prebuild_placeholder(const HomePrebuild *pb);
const uint8_t *home_prebuild_master(const HomePrebuild *pb);
const NupkgTree *home_prebuild_tree(const HomePrebuild *pb);
uint64_t home_prebuild_romfs_at(const HomePrebuild *pb);
