/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Moving a whole game directory between the card and the USB drive.
 *
 * A game in the library is one directory, games/<id>, with exefs.nsp,
 * romfs.bin, control.nacp and icon.jpg inside. The drive keeps the very same
 * shape under /games/<id>, so "move it to the drive" is a plain recursive copy
 * (SD -> FatFs, or FatFs -> SD) followed by removing the source - and the source
 * is only removed once every file has been read back at its full size.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "util.h"

/* Write a 4 KiB probe to the drive root, read it back and delete it again.
 * Refuses to move anything onto a drive whose write path is not proven. */
bool usbmove_write_ok(char *err, size_t errn);

/* Game directories found in /games on the drive. Returns how many were filled.
 * The id is the directory name; the name, publisher and version are read from
 * the game.ini that rode along with the copy (same file the card library reads),
 * then from control.nacp on dumps that carry one, and only then fall back to id. */
int usbmove_ids(char ids[][24], char (*names)[128], char (*pubs)[64], char (*vers)[24], int max);

/* The copy's own icon.jpg (games/<id>/icon.jpg on the drive), still JPEG-encoded.
 * Caller frees. False when the folder has no icon. */
bool usbmove_icon(const char *id, void **jpeg, size_t *n);

/* Whole games/<id> directory to the drive, then off the card. */
bool usbmove_export(const char *id, ProgressFn cb, char *err, size_t errn);

/* Whole /games/<id> directory to the card, then off the drive. */
bool usbmove_import(const char *id, ProgressFn cb, char *err, size_t errn);

/* Bytes a game directory occupies (0 when it cannot be listed). */
int64_t usbmove_size(const char *id);
