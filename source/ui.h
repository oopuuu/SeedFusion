// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifndef SEEDSWAP_VERSION
#define SEEDSWAP_VERSION "dev"
#endif

void ui_init(void);
bool ui_input(uint64_t down);
bool ui_handle_touch(int x, int y);
void ui_handle_drag(void);
void ui_draw(void);
void ui_exit(void);
void ui_mtp_draw(void);
void ui_mtp_start(void);
bool ui_mtp_ready(void);
void ui_usb_detach(void);
void ui_mtp_stop(void);
void mtp_open_fm(void);
void usb_open_fm(void);
void ui_refresh_library(void);

/* A package on the USB volume the U 盘 page asked to convert: "usb:/name". */
const char *ui_usb_job(void);
void ui_usb_job_clear(void);
/* 0: the converted copy goes into the card library, 1: straight onto the drive. */
int ui_usb_job_dst(void);
void ui_usb_scan_async(bool fresh);
bool ui_usb_busy(void);
void ui_usb_shutdown(void);
