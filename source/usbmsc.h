/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A USB mass-storage volume as a read-only source.
 *
 * Switch 2 exposes USB drives through the "usb:hs" service in its domain
 * form; the SDK has no client for it, so the whole chain lives here:
 *   smGetService -> ConvertCurrentObjectToDomain -> OpenClientSession
 *   -> QueryAvailableInterface -> AcquireInterface -> OpenEndpoint(OUT/IN)
 *   -> BindBuffer(one per endpoint, exactly once) -> Bulk-Only/SCSI
 * Volumes are read through FatFs (FAT/exFAT), mounted on the first partition
 * the MBR points at.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "platform.h"

/* Mount if needed. False when there is no drive, or the drive refused us. */
bool usbmsc_mount(void);
void usbmsc_umount(void);
bool usbmsc_ready(void);
/* True when the last mount attempt died in the transfer layer: the drive did not
 * answer at all, which retrying right away cannot fix. */
bool usbmsc_last_xfer_failed(void);
const char *usbmsc_error(void);

/* Bytes on the volume / free bytes (exFAT keeps a bitmap, so this is cheap). */
int64_t usbmsc_total(void);
int64_t usbmsc_free(void);

/* A directory of the volume ("/" for the root). Caller frees *out. */
int usbmsc_list(const char *dir, VfsEntry **out, int *count);

/* A file opened for random reads: "usb:/name" or "/name". */
void *usbmsc_open(const char *path);
int usbmsc_read(void *h, int64_t off, void *buf, size_t n, size_t *got);
int64_t usbmsc_size(void *h);
void usbmsc_close(void *h);

int usbmsc_stat(const char *path, bool *is_dir, int64_t *size);

/* Writing. Only the "move a game onto / off the drive" feature uses these, and
 * every step reports its own error instead of failing silently. */
void *usbmsc_create(const char *path);
int usbmsc_write(void *h, const void *buf, size_t n);
int usbmsc_finish(void *h);
int usbmsc_mkdir(const char *path);
int usbmsc_unlink(const char *path);

/* A file being written can also be read back and written at an offset: the
 * converter checks every block it wrote, and it reopens nothing to do it. */
int usbmsc_write_at(void *h, int64_t off, const void *buf, size_t n);
int64_t usbmsc_written(void *h);
/* Push what was written out without closing the file. */
int usbmsc_sync(void *h);
int usbmsc_rename(const char *from, const char *to);
int usbmsc_rmtree(const char *path);
/* Largest file this volume takes: 4 GB - 1 on FAT32, far more on exFAT. */
int64_t usbmsc_max_file(void);

/* Flush the drive's write cache so the stick can be pulled right after. */
void usbmsc_flush(void);

/* Write what usb:hs reports about the drive into the runlog, and try a device
 * reset: the answer is what tells a stuck pipe apart from "no drive at all". */
void usbmsc_probe(void);

/* "usb:/..." paths are served by this module instead of the card. */
bool usbmsc_is_path(const char *path);
