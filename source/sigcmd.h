// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>

#define SIGCMD_PLUGIN_NAME "seedswap-sig"
#define SIGCMD_PLUGIN_FILE "/kaihen/plugins/seedswap-sig.nso"
#define SIGCMD_VERSION 5
#define SIGCMD_SETTING "/kaihen/config/seedswap-sig.txt"
#define SIGCMD_STATUS_FILE "/kaihen/seedswap-sig-status.txt"
#define SIGCMD_GUARD_SETTING "/kaihen/config/seedswap-applet-guard.txt"
#define SIGCMD_START_SETTING "/kaihen/config/seedswap-auto-start.txt"

enum {
    SIGCMD_GET_STATUS = 0,
    SIGCMD_SET = 1,
    SIGCMD_GIVE_FS_PROCESS = 2,
};

enum {
    SIGCMD_HDR1 = 1 << 0,
    SIGCMD_HDR2 = 1 << 1,
    SIGCMD_SAVE = 1 << 2,
    SIGCMD_CODEINFO = 1 << 3,
    SIGCMD_READER = 1 << 4,
    SIGCMD_NEEDED = SIGCMD_HDR1 | SIGCMD_HDR2 | SIGCMD_CODEINFO,
};

enum {
    SIGCMD_HAS_FS = 1 << 0,
    SIGCMD_WANTED = 1 << 1,
};

typedef struct {
    uint32_t version;
    uint32_t flags;
    uint32_t found;
    uint32_t on;
    uint32_t result;
    uint32_t reserved;
} SigCmdStatus;

#define SIGCMD_CV_MAGIC "SeedSwCV"
enum {
    SIGCMD_CV_PLACE = 0x08,
    SIGCMD_CV_BOUND = 0x10,
    SIGCMD_CV_HASH = 0x30,
    SIGCMD_CV_END = 0x50,
};
