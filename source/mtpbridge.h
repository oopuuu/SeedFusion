/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the MTP server and publishes the SeedSwap delivery storages. */
bool seedmtp_start(void);
void seedmtp_stop(void);

int seedmtp_ready(void);     /* the MTP server came up */
int seedmtp_connected(void); /* a PC session is open */
int seedmtp_busy(void);      /* a file is being read or written right now */
unsigned seedmtp_writes(void); /* number of finished writes, ever */
const char *seedmtp_last_name(void);
struct StreamSrc *seedmtp_stream_active(void);
const char *seedmtp_stream_name(void);
bool seedmtp_stream_install_sd(void);
void seedmtp_stream_done(void);

/* Copy progress for the plain delivery storages (the ones that are not streamed
 * into while the converter reads them). The MTP side knows how many bytes the
 * PC has written and how big the file claims to be. */
const char *seedmtp_copy_name(void);
unsigned long long seedmtp_copy_done(void);
unsigned long long seedmtp_copy_total(void);

#ifdef __cplusplus
}
#endif
