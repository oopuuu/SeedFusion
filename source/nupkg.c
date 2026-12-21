// SPDX-License-Identifier: GPL-2.0-only
#include "nupkg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "crypto.h"
#include "home.h"
#include "nsp.h"
#include "nup.h"
#include "pkg.h"
#include "stage.h"
#include "titleinfo.h"

#define PFS_BLOCK 0x10000u
#define IVFC_BLOCK NUPKG_IVFC_BLOCK
#define IVFC_LEVELS NUPKG_IVFC_LEVELS
#define SDK_VERSION 0x000c1100u
#define CHUNK (4u << 20)
#define NONE 0xffffffffu

static const uint8_t ICON[] = {
    0xff,0xd8,0xff,0xe0,0x00,0x10,0x4a,0x46,0x49,0x46,0x00,0x01,0x01,0x00,0x00,0x01,0x00,0x01,0x00,0x00,
    0xff,0xdb,0x00,0x43,0x00,0x0a,0x07,0x07,0x08,0x07,0x06,0x0a,0x08,0x08,0x08,0x0b,0x0a,0x0a,0x0b,0x0e,
    0x18,0x10,0x0e,0x0d,0x0d,0x0e,0x1d,0x15,0x16,0x11,0x18,0x23,0x1f,0x25,0x24,0x22,0x1f,0x22,0x21,0x26,
    0x2b,0x37,0x2f,0x26,0x29,0x34,0x29,0x21,0x22,0x30,0x41,0x31,0x34,0x39,0x3b,0x3e,0x3e,0x3e,0x25,0x2e,
    0x44,0x49,0x43,0x3c,0x48,0x37,0x3d,0x3e,0x3b,0xff,0xdb,0x00,0x43,0x01,0x0a,0x0b,0x0b,0x0e,0x0d,0x0e,
    0x1c,0x10,0x10,0x1c,0x3b,0x28,0x22,0x28,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,
    0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,
    0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0x3b,0xff,0xc0,
    0x00,0x11,0x08,0x01,0x00,0x01,0x00,0x03,0x01,0x22,0x00,0x02,0x11,0x01,0x03,0x11,0x01,0xff,0xc4,0x00,
    0x1f,0x00,0x00,0x01,0x05,0x01,0x01,0x01,0x01,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,
    0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0xff,0xc4,0x00,0xb5,0x10,0x00,0x02,0x01,0x03,0x03,
    0x02,0x04,0x03,0x05,0x05,0x04,0x04,0x00,0x00,0x01,0x7d,0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,
    0x31,0x41,0x06,0x13,0x51,0x61,0x07,0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,
    0x52,0xd1,0xf0,0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,0x29,
    0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x53,0x54,0x55,0x56,
    0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,
    0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,
    0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,0xc6,
    0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,
    0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xff,0xc4,0x00,0x1f,0x01,0x00,0x03,
    0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x02,0x03,0x04,0x05,
    0x06,0x07,0x08,0x09,0x0a,0x0b,0xff,0xc4,0x00,0xb5,0x11,0x00,0x02,0x01,0x02,0x04,0x04,0x03,0x04,0x07,
    0x05,0x04,0x04,0x00,0x01,0x02,0x77,0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,
    0x07,0x61,0x71,0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,0x15,
    0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,0x27,0x28,0x29,0x2a,0x35,
    0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,
    0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,
    0x85,0x86,0x87,0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,
    0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,
    0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,
    0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xff,0xda,0x00,0x0c,0x03,0x01,0x00,0x02,0x11,0x03,0x11,
    0x00,0x3f,0x00,0xf3,0x3a,0x28,0xa2,0xac,0x90,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,
    0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x96,
    0xda,0xda,0x5b,0xb9,0xc4,0x51,0x2e,0x58,0xf7,0xec,0x07,0xa9,0xa0,0x08,0xa8,0xae,0xa6,0xd7,0x46,0xb4,
    0xb6,0x5f,0x99,0x04,0xce,0x47,0x2d,0x20,0xc8,0xfc,0x07,0x4a,0xbf,0x4e,0xc2,0xb9,0xc3,0xd1,0x5d,0xc5,
    0x14,0x58,0x2e,0x70,0xf4,0x57,0x71,0x45,0x16,0x0b,0x9c,0x3d,0x15,0xdc,0x51,0x45,0x82,0xe7,0x0f,0x45,
    0x77,0x14,0x51,0x60,0xb9,0xc3,0xd1,0x5d,0xc5,0x50,0xba,0xd1,0xad,0x2e,0x57,0xe5,0x41,0x0b,0x81,0xc3,
    0x46,0x30,0x3f,0x11,0xd2,0x8b,0x05,0xce,0x5a,0x8a,0x96,0xe6,0xda,0x5b,0x49,0xcc,0x52,0xae,0x18,0x77,
    0xec,0x47,0xa8,0xa8,0xa9,0x0c,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,
    0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x2b,0xa9,
    0xd1,0xad,0x45,0xb5,0x82,0x37,0x05,0xe5,0x1b,0xd8,0xfd,0x7a,0x0f,0xcb,0xfa,0xd7,0x2d,0x5d,0xc5,0x34,
    0x26,0x60,0xea,0xfa,0xbb,0xf9,0x8d,0x6d,0x6c,0xcc,0x81,0x0e,0x1d,0xc7,0x04,0x91,0xd8,0x7f,0x9f,0xfe,
    0xbe,0x33,0x31,0x66,0x2c,0xc4,0x96,0x27,0x24,0x9e,0xa6,0x86,0x62,0xcc,0x59,0x89,0x2c,0x4e,0x49,0x3d,
    0x4d,0x25,0x03,0x0a,0x28,0xa2,0x90,0x05,0x14,0x51,0x40,0x05,0x14,0x51,0x40,0x05,0x14,0x51,0x40,0x0a,
    0xac,0x55,0x83,0x29,0x21,0x81,0xc8,0x23,0xa8,0xad,0x9d,0x23,0x57,0x7f,0x31,0x6d,0xae,0x59,0x9c,0x39,
    0xc2,0x39,0xe4,0x82,0x7b,0x1f,0xf3,0xff,0x00,0xd6,0xc5,0xa5,0x56,0x2a,0xc1,0x94,0x90,0xc0,0xe4,0x11,
    0xd4,0x53,0x03,0xa8,0xd6,0x6d,0x45,0xcd,0x83,0xb7,0x01,0xe2,0x1b,0xd4,0xfd,0x3a,0x8f,0xcb,0xfa,0x57,
    0x2d,0x5d,0xc5,0x70,0xf4,0x31,0x20,0xa2,0x8a,0x29,0x0c,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,
    0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x2b,
    0xb8,0xae,0x1e,0xbb,0x8a,0x68,0x4c,0xe1,0xe8,0xa2,0x8a,0x43,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x3b,0x8a,0xe1,0xeb,0xb8,0xae,0x1e,0x9b,
    0x12,0x0a,0x28,0xa2,0x90,0xc2,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,
    0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0xbb,0x8a,0xe1,0xeb,0xb8,0xa6,
    0x84,0xce,0x1e,0x8a,0x28,0xa4,0x30,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,
    0x8a,0x28,0x00,0xa2,0x8a,0x28,0x03,0xb8,0xae,0x1e,0xbb,0x8a,0xe1,0xe9,0xb1,0x20,0xa2,0x8a,0x29,0x0c,
    0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,
    0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x2b,0xb8,0xae,0x1e,0xbb,0x8a,0x68,0x4c,0xe1,0xe8,0xa2,0x8a,
    0x43,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,
    0x80,0x3b,0x8a,0xe1,0xeb,0xb8,0xae,0x1e,0x9b,0x12,0x0a,0x28,0xa2,0x90,0xc2,0x8a,0x28,0xa0,0x02,0x8a,
    0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,0x28,0xa0,0x02,0x8a,
    0x28,0xa0,0x02,0xbb,0x8a,0xe1,0xeb,0xb8,0xa6,0x84,0xce,0x1e,0x8a,0x28,0xa4,0x30,0xa2,0x8a,0x28,0x00,
    0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x00,0xa2,0x8a,0x28,0x03,0xb8,0xae,0x1e,0xbb,
    0x8a,0xe1,0xe9,0xb1,0x20,0xa2,0x8a,0x29,0x0c,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,
    0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x2b,0xb8,0xae,
    0x1e,0xba,0x9d,0x1a,0xe8,0x5c,0xd8,0x22,0xf0,0x1e,0x21,0xb1,0x87,0xd3,0xa1,0xfc,0xbf,0xad,0x34,0x26,
    0x72,0xec,0xa5,0x58,0xab,0x02,0x18,0x1c,0x10,0x7a,0x8a,0x4a,0xda,0xd5,0xf4,0x87,0xf3,0x1a,0xe6,0xd9,
    0x59,0xc3,0x9c,0xba,0x0e,0x48,0x27,0xb8,0xff,0x00,0x3f,0xfd,0x6c,0x66,0x52,0xac,0x55,0x81,0x0c,0x0e,
    0x08,0x3d,0x45,0x03,0x12,0x8a,0x28,0xa4,0x01,0x45,0x14,0x50,0x01,0x45,0x14,0x50,0x01,0x45,0x14,0x50,
    0x01,0x4a,0xaa,0x59,0x82,0xa8,0x25,0x89,0xc0,0x03,0xa9,0xa1,0x54,0xb3,0x05,0x50,0x4b,0x13,0x80,0x07,
    0x53,0x5b,0x3a,0x46,0x90,0xfe,0x62,0xdc,0xdc,0xab,0x20,0x43,0x94,0x43,0xc1,0x24,0x77,0x3f,0xe7,0xff,
    0x00,0xae,0xc0,0xde,0xae,0x1e,0xba,0x9d,0x66,0xe8,0x5b,0x58,0x3a,0xf0,0x5e,0x51,0xb1,0x47,0xd7,0xa9,
    0xfc,0xbf,0xa5,0x72,0xd4,0x31,0x20,0xa2,0x8a,0x29,0x0c,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,
    0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x28,0xa2,0x8a,0x00,0x2a,
    0x5b,0x6b,0x99,0x6d,0x27,0x12,0xc4,0xd8,0x61,0xdb,0xb1,0x1e,0x86,0xa2,0xa2,0x80,0x3a,0x9b,0x5d,0x66,
    0xd2,0xe5,0x7e,0x67,0x10,0xb8,0x1c,0xac,0x87,0x03,0xf0,0x3d,0x2a,0xfd,0x70,0xf4,0x53,0xb8,0xac,0x77,
    0x14,0x57,0x0f,0x45,0x17,0x0b,0x1d,0xc5,0x15,0xc3,0xd1,0x45,0xc2,0xc7,0x71,0x45,0x70,0xf4,0x51,0x70,
    0xb1,0xdc,0x51,0x5c,0x3d,0x14,0x5c,0x2c,0x77,0x15,0x42,0xeb,0x59,0xb4,0xb6,0x5f,0x95,0xc4,0xce,0x47,
    0x0b,0x19,0xc8,0xfc,0x4f,0x4a,0xe5,0xa8,0xa2,0xe1,0x62,0x5b,0x9b,0x99,0x6e,0xe7,0x32,0xca,0xd9,0x63,
    0xdb,0xb0,0x1e,0x82,0xa2,0xa2,0x8a,0x43,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,0x0a,0x28,0xa2,0x80,
    0x3f,0xff,0xd9,
};

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> 8 * i); }
static uint64_t align_up(uint64_t v, uint64_t to) { return (v + to - 1) & ~(to - 1); }

static int vfs_cb(void *user, uint64_t off, void *buf, size_t n) {
    size_t got = 0;
    return vfs_read((VfsFile *)user, (int64_t)off, buf, n, &got) == 0 && got == n ? 0 : -1;
}

typedef struct {
    uint8_t fs[0x200];
    uint8_t *head;
    size_t head_size;
    const uint8_t *body;
    size_t body_size;
    uint64_t size;
} Section;

typedef struct {
    uint8_t header[0xc00];
    Section s[2];
    int count;
    uint64_t size;
    uint8_t sha[32];
    char name[48];
} StubNca;

bool nupkg_pfs_section_size(size_t size, uint64_t *section_size) {
    if (!size) return false;
    uint32_t block = PFS_BLOCK;
    while ((uint64_t)size > (uint64_t)block * (block / 32u) && block < (1u << 24)) block <<= 1;
    if ((uint64_t)size > (uint64_t)block * (block / 32u)) return false;
    size_t blocks = (size - 1) / block + 1;
    size_t table = 32 * blocks, body_at = (size_t)align_up(table, 0x200);
    *section_size = align_up((uint64_t)body_at + (uint64_t)size, 0x200);
    return true;
}

bool nupkg_pfs_head(const uint8_t *pfs, size_t size, uint8_t fs[0x200], uint8_t **head, size_t *head_size,
                    uint64_t *section_size) {
    if (!size) return false;
    uint32_t block = PFS_BLOCK;
    while ((uint64_t)size > (uint64_t)block * (block / 32u) && block < (1u << 24)) block <<= 1;
    if ((uint64_t)size > (uint64_t)block * (block / 32u)) return false;
    size_t blocks = (size - 1) / block + 1;
    size_t table = 32 * blocks, body_at = (size_t)align_up(table, 0x200);
    uint8_t *t = calloc(1, body_at);
    if (!t) return false;
    for (size_t b = 0; b < blocks; b++) {
        size_t off = b * (size_t)block;
        size_t chunk = size - off < block ? size - off : block;
        fsha256(pfs + off, chunk, t + 32 * b);
    }
    memset(fs, 0, 0x200);
    fs[0] = 2;
    fs[2] = 1;
    fs[3] = 2;
    fs[4] = 1;
    fsha256(t, table, fs + 8);
    wr32(fs + 0x28, block);
    wr32(fs + 0x2c, 2);
    wr64(fs + 0x38, table);
    wr64(fs + 0x40, body_at);
    wr64(fs + 0x48, size);
    *head = t;
    *head_size = body_at;
    *section_size = align_up((uint64_t)body_at + (uint64_t)size, 0x200);
    return true;
}

void nupkg_tree(uint64_t size, NupkgTree *t) {
    uint64_t at = 0;
    t->size[IVFC_LEVELS - 1] = size;
    for (int i = IVFC_LEVELS - 2; i >= 0; i--) t->size[i] = 32 * ((t->size[i + 1] + IVFC_BLOCK - 1) / IVFC_BLOCK);
    for (int i = 0; i < IVFC_LEVELS; i++) {
        t->off[i] = at;
        at = align_up(at + t->size[i], IVFC_BLOCK);
    }
    t->total = at;
}

void nupkg_tree_fs(const NupkgTree *t, const uint8_t master[32], uint8_t fs[0x200]) {
    memset(fs, 0, 0x200);
    fs[0] = 2;
    fs[3] = 3;
    fs[4] = 1;
    memcpy(fs + 8, "IVFC", 4);
    wr32(fs + 0xc, 0x20000);
    wr32(fs + 0x10, 0x20);
    wr32(fs + 0x14, IVFC_LEVELS + 1);
    for (int i = 0; i < IVFC_LEVELS; i++) {
        wr64(fs + 0x18 + 0x18 * i, t->off[i]);
        wr64(fs + 0x20 + 0x18 * i, t->size[i]);
        wr32(fs + 0x28 + 0x18 * i, 14);
    }
    memcpy(fs + 0xc8, master, 32);
}

static bool pfs_section(StubNca *n, const uint8_t *pfs, size_t size) {
    Section *s = &n->s[n->count];
    if (!nupkg_pfs_head(pfs, size, s->fs, &s->head, &s->head_size, &s->size)) return false;
    s->body = pfs;
    s->body_size = size;
    n->count++;
    return true;
}

static bool ivfc_section(StubNca *n, const uint8_t *img, size_t size) {
    Section *s = &n->s[n->count];
    NupkgTree t;
    nupkg_tree(size, &t);
    uint8_t *d = calloc(1, (size_t)t.total), master[32];
    if (!d) return false;
    memcpy(d + t.off[IVFC_LEVELS - 1], img, size);
    for (int i = IVFC_LEVELS - 1; i > 0; i--)
        for (uint64_t o = 0; o < t.size[i]; o += IVFC_BLOCK)
            fsha256(d + t.off[i] + o, IVFC_BLOCK, d + t.off[i - 1] + o / IVFC_BLOCK * 32);
    s->head = d;
    s->head_size = (size_t)t.total;
    s->size = t.total;
    fsha256(d, IVFC_BLOCK, master);
    nupkg_tree_fs(&t, master, s->fs);
    n->count++;
    return true;
}

typedef bool (*Sink)(void *ctx, const void *data, size_t n);

static bool nca_emit(const StubNca *n, Sink sink, void *ctx) {
    static const uint8_t zero[0x200];
    if (!sink(ctx, n->header, sizeof(n->header))) return false;
    for (int i = 0; i < n->count; i++) {
        const Section *s = &n->s[i];
        if (!sink(ctx, s->head, s->head_size)) return false;
        for (size_t at = 0; at < s->body_size; at += CHUNK)
            if (!sink(ctx, s->body + at, s->body_size - at < CHUNK ? s->body_size - at : CHUNK)) return false;
        if (!sink(ctx, zero, (size_t)(s->size - s->head_size - s->body_size))) return false;
    }
    return true;
}

static bool sha_sink(void *ctx, const void *data, size_t n) {
    fsha256_update(ctx, data, n);
    return true;
}

static void nca_finish(StubNca *n, uint8_t type, uint64_t id) {
    uint8_t *h = n->header;
    uint64_t at = sizeof(n->header);
    memset(h, 0, sizeof(n->header));
    for (int i = 0; i < n->count; i++) {
        wr32(h + 0x240 + 16 * i, (uint32_t)(at / 0x200));
        at += n->s[i].size;
        wr32(h + 0x244 + 16 * i, (uint32_t)(at / 0x200));
        memcpy(h + 0x400 + 0x200 * i, n->s[i].fs, 0x200);
        fsha256(n->s[i].fs, 0x200, h + 0x280 + 0x20 * i);
    }
    memcpy(h + 0x200, "NCA3", 4);
    h[0x205] = type;
    h[0x206] = 1;
    wr64(h + 0x208, at);
    wr64(h + 0x210, id);
    wr32(h + 0x21c, SDK_VERSION);
    n->size = at;
    FastSha256 c;
    fsha256_init(&c);
    nca_emit(n, sha_sink, &c);
    fsha256_final(&c, n->sha);
    for (int i = 0; i < 16; i++) snprintf(n->name + 2 * i, 3, "%02x", n->sha[i]);
    strcat(n->name, type == NCA_META ? ".cnmt.nca" : ".nca");
}

static void nca_free(StubNca *n) {
    for (int i = 0; i < n->count; i++) free(n->s[i].head);
}

uint8_t *nupkg_small_romfs(const StagePfsFile *f, int n, size_t *size) {
    uint32_t hd = nup_hash_count(1), hf = nup_hash_count((uint32_t)n);
    uint64_t fmeta = 0, data = 0;
    for (int i = 0; i < n; i++) {
        fmeta += align_up(0x20 + strlen(f[i].name), 4);
        data = align_up(data, 0x10) + f[i].size;
    }
    uint64_t dh_at = 0x50, dm_at = dh_at + 4 * hd, fh_at = dm_at + 0x18, fm_at = fh_at + 4 * hf;
    uint64_t data_at = align_up(fm_at + fmeta, 0x10);
    uint8_t *img = calloc(1, (size_t)(data_at + data));
    if (!img) return NULL;
    uint64_t hdr[10] = {0x50, dh_at, 4 * hd, dm_at, 0x18, fh_at, 4 * hf, fm_at, fmeta, data_at};
    for (int i = 0; i < 10; i++) wr64(img + 8 * i, hdr[i]);
    memset(img + dh_at, 0xff, 4 * hd);
    memset(img + fh_at, 0xff, 4 * hf);
    wr32(img + dh_at + 4 * (nup_name_hash(0, NULL, 0) % hd), 0);
    uint8_t *root = img + dm_at;
    wr32(root + 4, NONE);
    wr32(root + 8, NONE);
    wr32(root + 12, n ? 0 : NONE);
    wr32(root + 16, NONE);
    uint32_t meta = 0;
    uint64_t off = 0;
    for (int i = 0; i < n; i++) {
        uint8_t *r = img + fm_at + meta, *bucket;
        uint32_t len = (uint32_t)strlen(f[i].name), next = meta + (uint32_t)align_up(0x20 + len, 4);
        off = align_up(off, 0x10);
        wr32(r + 4, i + 1 < n ? next : NONE);
        wr64(r + 8, off);
        wr64(r + 16, f[i].size);
        bucket = img + fh_at + 4 * (nup_name_hash(0, (const uint8_t *)f[i].name, len) % hf);
        memcpy(r + 24, bucket, 4);
        wr32(bucket, meta);
        wr32(r + 28, len);
        memcpy(r + 0x20, f[i].name, len);
        memcpy(img + data_at + off, f[i].data, f[i].size);
        off += f[i].size;
        meta = next;
    }
    *size = (size_t)(data_at + data);
    return img;
}

typedef struct {
    uint8_t *p;
    size_t at;
} Mem;

static bool mem_sink(void *ctx, const void *data, size_t n) {
    Mem *m = ctx;
    memcpy(m->p + m->at, data, n);
    m->at += n;
    return true;
}

bool nupkg_control_nca(const StagePfsFile *f, int n, uint64_t id, uint8_t **out, size_t *size) {
    StubNca nca;
    memset(&nca, 0, sizeof(nca));
    size_t romfs_size = 0;
    uint8_t *romfs = nupkg_small_romfs(f, n, &romfs_size);
    bool ok = romfs && ivfc_section(&nca, romfs, romfs_size);
    if (ok) {
        nca_finish(&nca, NCA_CONTROL, id);
        Mem m = {malloc((size_t)nca.size), 0};
        ok = m.p && nca_emit(&nca, mem_sink, &m);
        if (ok) {
            *out = m.p;
            *size = (size_t)nca.size;
        } else {
            free(m.p);
        }
    }
    nca_free(&nca);
    free(romfs);
    return ok;
}

bool nupkg_stub_program(const uint8_t *code, size_t code_n, uint64_t program_id, uint8_t **out, size_t *out_n,
                        char *err, size_t errn) {
    static const char NOTE[] = "The game's files are in SeedSwap's library copy.\n";
    StagePfsFile note = {"note.txt", (const uint8_t *)NOTE, sizeof(NOTE) - 1};
    StubNca nca;
    memset(&nca, 0, sizeof(nca));
    size_t romfs_size = 0;
    uint8_t *romfs = nupkg_small_romfs(&note, 1, &romfs_size);
    bool ok = romfs && pfs_section(&nca, code, code_n) && ivfc_section(&nca, romfs, romfs_size);
    if (!ok) snprintf(err, errn, "Not enough memory.");
    if (ok) {
        nca_finish(&nca, NCA_PROGRAM, program_id);
        Mem m = {malloc((size_t)nca.size), 0};
        ok = m.p && nca_emit(&nca, mem_sink, &m);
        if (ok) {
            *out = m.p;
            *out_n = (size_t)nca.size;
        } else {
            free(m.p);
            snprintf(err, errn, "Not enough memory.");
        }
    }
    nca_free(&nca);
    free(romfs);
    return ok;
}

#define NACP_LANGUAGES 0x302c
#define NACP_TITLE_BYTES (NACP_PLAIN_TITLES * sizeof(PkgNacpTitle))

static uint32_t language_flags(NupField nacp) {
    if (nacp.size < NACP_SIZE) return 0;
    const uint8_t *p = nacp.data + NACP_LANGUAGES;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool write_titles(uint8_t *nacp, PkgNacpTitle *titles, bool packed) {
    if (!packed) {
        memcpy(nacp, titles, NACP_TITLE_BYTES);
        nacp[NACP_TITLES_FORMAT] = 0;
        return true;
    }
    z_stream z = {0};
    if (deflateInit2(&z, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
    z.next_in = (uint8_t *)titles;
    z.avail_in = NACP_PACKED_TITLES * sizeof(*titles);
    z.next_out = nacp + 2;
    z.avail_out = NACP_TITLE_BYTES - 2;
    bool ok = deflate(&z, Z_FINISH) == Z_STREAM_END;
    if (ok) {
        wr16(nacp, (uint16_t)z.total_out);
        nacp[NACP_TITLES_FORMAT] = 1;
    }
    deflateEnd(&z);
    return ok;
}

static void make_nacp(uint8_t *nacp, uint32_t languages, uint64_t app_id, uint64_t src_id, const char *display_version,
                      bool from_source) {
    wr32(nacp + NACP_LANGUAGES, languages);
    if (!from_source) {
        nacp[0x3025] = 1;
        wr64(nacp + 0x3038, app_id);
        snprintf((char *)nacp + 0x3060, 0x10, "%s", display_version);
        wr64(nacp + 0x3070, app_id + 0x1000);
        wr64(nacp + 0x3078, app_id);
        nacp[0x3214] = 3;
    } else {
        if (display_version[0]) snprintf((char *)nacp + 0x3060, 0x10, "%s", display_version);
        nacp[0x3212] = 0;
        nacp[0x3216] = 0;
        nacp[0x34d0] = 0;
        nacp[0x34d1] = 0;
        wr32(nacp + 0x34d4, 0);
        memset(nacp + 0x3448, 0, 0x88);
        nacp[0x318a] &= (uint8_t)~3u;
        if (src_id != app_id) {
            wr64(nacp + 0x3038, app_id);
            wr64(nacp + 0x3078, app_id);
            if ((app_id >> 56) == 0x04) {
                wr16(nacp + 0x34e0, 0x0401);
                wr64(nacp + 0x34e8, app_id);
            }
        } else if ((app_id >> 56) == 0x04) {
            uint64_t ref = rd64(nacp + 0x34e8);
            if ((ref >> 56) == 0x01 && (ref & 0x00FFFFFFFFFFF000ull) == (app_id & 0x00FFFFFFFFFFF000ull)) {
                wr16(nacp + 0x34e0, 0x0401);
                wr64(nacp + 0x34e8, app_id);
            }
        }
    }
    if ((app_id >> 56) == 0x04) nacp[0x3217] = 1;
}

static NupField home_icon(NupField icon, uint8_t **owned) {
    if (!icon.size) return icon;
    if (icon.size > 2 && icon.size <= HOME_ICON_MAX && icon.data[icon.size - 2] == 0xff &&
        icon.data[icon.size - 1] == 0xd9 && (titleinfo_baseline_jpeg(icon.data, icon.size, 256) ||
        titleinfo_baseline_jpeg(icon.data, icon.size, TITLEINFO_ICON_SIZE)))
        return icon;
    size_t size = 0;
    if (titleinfo_icon_from_image(icon.data, icon.size, owned, &size) &&
        titleinfo_icon_fit(owned, &size, HOME_ICON_MAX))
        return (NupField){*owned, (uint32_t)size};
    free(*owned);
    *owned = NULL;
    return (NupField){0};
}

static void fill_localized(const NupControl *m, int i, bool primary, PkgNacpTitle *title,
                           NupField *icon, uint8_t **owned) {
    const PkgNacpLanguage *lang = &pkg_nacp_languages[i];
    size_t len = primary ? strcspn(lang->tag, "-") : strlen(lang->tag);
    if (primary && !lang->tag[len]) return;
    const char *alias = primary ? NULL : lang->alias;
    if (!title->name[0])
        nup_field_text(nup_localized(m->names, lang->tag, len, alias), title->name, sizeof(title->name));
    if (!icon->size)
        *icon = home_icon(nup_localized(m->icons, lang->tag, len, alias), owned);
}

static uint8_t *make_control(const Nup *n, char name[0x200], const NupHomeStyle *style, uint64_t app_id, uint64_t src_id,
                             char version[32], size_t *size, char *err, size_t errn) {
    NupField icon = {style->icon, style->icon && style->icon_size <= UINT32_MAX ? (uint32_t)style->icon_size : 0};
    const NupTitle *newest = nup_newest(n), *game = nup_base(n);
    const NupTitle *order[] = {newest, newest == game ? NULL : game};
    NupControl meta[2] = {0};
    PkgNacpTitle *titles = calloc(NACP_PACKED_TITLES, sizeof(*titles));
    uint8_t *nacp = calloc(1, NACP_SIZE);
    uint8_t *owned[NACP_LANGUAGE_COUNT] = {0}, *default_owned = NULL, *img = NULL;
    NupField art[NACP_LANGUAGE_COUNT] = {0}, default_icon = icon;
    bool have_nacp = false;
    if (!titles || !nacp) goto done;
    for (int i = 0; i < NACP_LANGUAGE_COUNT; i++) art[i] = icon;

    uint32_t languages = 0;
    char default_name[0x200] = "", publisher[0x100] = "";
    for (int k = 0; k < 2 && order[k]; k++) {
        NupControl *m = &meta[k];
        if (!nup_control(n, order[k], m)) {
            snprintf(err, errn, "The .nup cannot be read.");
            goto done;
        }
        if (!have_nacp && m->nacp.data && m->nacp.size >= NACP_SIZE) {
            memcpy(nacp + 0x3000, m->nacp.data + 0x3000, NACP_SIZE - 0x3000);
            have_nacp = true;
        }
        if (!languages) languages = language_flags(m->nacp);
        if (!default_name[0]) nup_field_text(m->name, default_name, sizeof(default_name));
        if (!publisher[0]) nup_field_text(m->publisher, publisher, sizeof(publisher));
        if (!default_icon.size) default_icon = home_icon(m->icon, &default_owned);
    }
    for (int k = 0; k < 2 && order[k]; k++) {
        const NupControl *m = &meta[k];
        if (!default_name[0]) nup_field_text(nup_preferred_name(m->names), default_name, sizeof(default_name));
        int count;
        PkgNacpTitle *unpacked;
        const PkgNacpTitle *src = pkg_nacp_titles(m->nacp.data, m->nacp.size, &unpacked, &count);
        if (count < 0) goto done;
        for (int i = 0; i < count; i++) {
            PkgNacpTitle *t = &titles[i];
            if (!t->name[0]) pkg_copy_text(t->name, sizeof(t->name), src[i].name, sizeof(src[i].name));
            if (!t->publisher[0])
                pkg_copy_text(t->publisher, sizeof(t->publisher), src[i].publisher, sizeof(src[i].publisher));
            if (!default_name[0]) pkg_copy_text(default_name, sizeof(default_name), src[i].name, sizeof(src[i].name));
            if (!publisher[0]) pkg_copy_text(publisher, sizeof(publisher), src[i].publisher, sizeof(src[i].publisher));
        }
        free(unpacked);
        for (int i = 0; i < NACP_LANGUAGE_COUNT; i++)
            fill_localized(m, i, false, &titles[i], &art[i], &owned[i]);
    }
    for (int k = 0; k < 2 && order[k]; k++)
        for (int i = 0; i < NACP_LANGUAGE_COUNT; i++)
            fill_localized(&meta[k], i, true, &titles[i], &art[i], &owned[i]);

    const uint32_t known = (1u << NACP_LANGUAGE_COUNT) - 1, plain = (1u << NACP_PLAIN_TITLES) - 1;
    bool matching_game = style->lookup_id == app_id || style->lookup_id == src_id;
    if (!languages && matching_game) languages = style->store_languages;
    if (!(languages & known)) languages = plain;
    uint32_t display = languages & known;
    if (!publisher[0] && matching_game && style->publisher && style->publisher[0])
        snprintf(publisher, sizeof(publisher), "%s", style->publisher);
    for (int i = 0; !default_icon.size && i < NACP_LANGUAGE_COUNT; i++) default_icon = art[i];
    if (!default_icon.size) default_icon = (NupField){ICON, sizeof(ICON)};

    StagePfsFile files[NACP_LANGUAGE_COUNT + 1] = {{"control.nacp", nacp, NACP_SIZE}};
    char icon_names[NACP_LANGUAGE_COUNT][48];
    int count = 1;
    bool typed = style->name_typed && style->name && style->name[0];
    bool s2e_name = matching_game && (app_id >> 56) == 0x04 && style->name && style->name[0] &&
                    strstr(style->name, "Switch 2");
    if (style->name && style->name[0] && (typed || matching_game))
        snprintf(name, sizeof(titles->name), "%s", style->name);
    else if (default_name[0]) snprintf(name, sizeof(titles->name), "%s", default_name);
    nup_field_text(meta[0].version, version, 32);
    if (!version[0]) snprintf(version, 32, "%u", newest->version);
    bool packed = false;
    for (int i = 0; i < NACP_PACKED_TITLES; i++) {
        PkgNacpTitle *t = &titles[i];
        if (!t->name[0] && !t->publisher[0] && !(display & (1u << i))) continue;
        if (!t->name[0] || typed || (s2e_name && !strstr(t->name, "Switch 2")))
            snprintf(t->name, sizeof(t->name), "%s", name);
        if (!t->publisher[0])
            snprintf(t->publisher, sizeof(t->publisher), "%s", publisher[0] ? publisher : "Unknown");
        packed |= i >= NACP_PLAIN_TITLES;
        if (i >= NACP_LANGUAGE_COUNT) continue;
        NupField chosen = art[i].size ? art[i] : default_icon;
        snprintf(icon_names[i], sizeof(icon_names[i]), "icon_%s.dat", pkg_nacp_languages[i].icon);
        files[count++] = (StagePfsFile){icon_names[i], chosen.data, chosen.size};
    }
    if (!write_titles(nacp, titles, packed)) goto done;
    make_nacp(nacp, languages, app_id, src_id, version, have_nacp);
    img = nupkg_small_romfs(files, count, size);
done:
    for (int i = 0; i < NACP_LANGUAGE_COUNT; i++) free(owned[i]);
    free(default_owned);
    for (int k = 0; k < 2; k++) free(meta[k].record);
    free(nacp);
    free(titles);
    return img;
}

typedef struct {
    VfsFile *f;
    int64_t at, total;
    ProgressFn cb;
    bool stopped;
} Out;

static bool file_sink(void *ctx, const void *data, size_t n) {
    Out *o = ctx;
    if (n && vfs_write(o->f, o->at, data, n) != 0) return false;
    o->at += (int64_t)n;
    if (o->cb && !o->cb((float)((double)o->at / (double)o->total), "Writing the HOME package")) o->stopped = true;
    return !o->stopped;
}

bool nupkg_build_reader(NupReadFn read, void *user, uint64_t size, const char *nup_name, const NupHomeStyle *style,
                        char *out_path, size_t outn, ProgressFn cb, char *err, size_t errn) {
    StubNca nca[3];
    memset(nca, 0, sizeof(nca));
    StageExefs x;
    memset(&x, 0, sizeof(x));
    uint8_t *code = NULL, *romfs = NULL, *control = NULL, *meta = NULL, *head = NULL;
    size_t code_size = 0, romfs_size = 0, control_size = 0;
    char name[0x200], display_version[32], e2[300];
    bool ok = false;
    Nup *n = NULL;
    out_path[0] = 0;
    if (cb) cb(-1.0f, "Reading the game's code");
    VfsFile *out = NULL;
    if (!(n = nup_open(read, user, size, e2, sizeof(e2)))) {
        snprintf(err, errn, "%s", e2);
        goto done;
    }
    if (!nup_base(n)) {
        snprintf(err, errn, "This .nup is DLC, not a game.");
        goto done;
    }
    const NupTitle *newest = nup_newest(n);
    uint64_t id = newest->title_id & ~0x800ull;
    uint32_t version = newest->version;
    if (!nup_exefs(n, newest, id, &x, err, errn)) goto done;
    stage_exefs_strip_injected(&x);
    const uint64_t app_id = id & ~0xfffull;
    if (id != app_id) {
        uint32_t aci = x.game_npdm_size >= 0x80 ? rd32(x.game_npdm + 0x70) : 0;
        uint32_t aci_sz = x.game_npdm_size >= 0x80 ? rd32(x.game_npdm + 0x74) : 0;
        if (x.game_npdm_size < 0x80 || memcmp(x.game_npdm, "META", 4) != 0 ||
            (uint64_t)aci + 0x18 > x.game_npdm_size || aci_sz < 0x18 ||
            memcmp(x.game_npdm + aci, "ACI0", 4) != 0) {
            snprintf(err, errn, "The game's main.npdm can't be read.");
            goto done;
        }
        wr64(x.game_npdm + aci + 0x10, app_id);
    }
    nsp_name_from_file(nup_name, name, sizeof(name));
    if (!name[0]) snprintf(name, sizeof(name), "%016llx", (unsigned long long)app_id);
    if (!stage_image(&x, x.game_npdm, x.game_npdm_size, STAGE_NPDM_PAD, &code, &code_size, err, errn)) goto done;
    stage_exefs_free(&x);

    snprintf(err, errn, "Not enough memory.");
    static const char NOTE[] = "The game's files are in SeedSwap's library copy.\n";
    StagePfsFile note = {"seedswap.txt", (const uint8_t *)NOTE, sizeof(NOTE) - 1};
    if (!(romfs = nupkg_small_romfs(&note, 1, &romfs_size)) || !pfs_section(&nca[0], code, code_size) ||
        !ivfc_section(&nca[0], romfs, romfs_size))
        goto done;
    nca_finish(&nca[0], NCA_PROGRAM, app_id);
    if (style && style->program_content_id) {
        nca[0].name[0] = 0;
        for (int i = 0; i < 16; i++) snprintf(nca[0].name + strlen(nca[0].name), 3, "%02x", style->program_content_id[i]);
        strcat(nca[0].name, ".nca");
    }

    control = make_control(n, name, style, app_id, id, display_version, &control_size, err, errn);
    if (!control || !ivfc_section(&nca[1], control, control_size)) goto done;
    nca_finish(&nca[1], NCA_CONTROL, app_id);

    uint8_t cnmt[0x20 + 0x10 + 2 * 0x38 + 0x20] = {0};
    wr64(cnmt, app_id);
    wr32(cnmt + 8, version);
    cnmt[0xc] = META_APPLICATION;
    if ((app_id >> 56) == 0x04) cnmt[0xd] = 1;
    wr16(cnmt + 0xe, 0x10);
    wr16(cnmt + 0x10, 2);
    wr64(cnmt + 0x20, app_id | 0x800);
    for (int i = 0; i < 2; i++) {
        uint8_t *r = cnmt + 0x30 + 0x38 * i;
        memcpy(r, nca[i].sha, 32);
        memcpy(r + 0x20, nca[i].sha, 16);
        if (!i && style && style->program_content_id) memcpy(r + 0x20, style->program_content_id, 16);
        wr32(r + 0x30, (uint32_t)nca[i].size);
        r[0x34] = (uint8_t)(nca[i].size >> 32);
        r[0x36] = i ? CONTENT_CONTROL : CONTENT_PROGRAM;
    }
    char cnmt_name[48];
    snprintf(cnmt_name, sizeof(cnmt_name), "Application_%016llx.cnmt", (unsigned long long)app_id);
    StagePfsFile mf = {cnmt_name, cnmt, sizeof(cnmt)};
    size_t mh = stage_pfs0_header(&mf, 1, NULL);
    if (!(meta = malloc(mh + sizeof(cnmt)))) goto done;
    stage_pfs0_header(&mf, 1, meta);
    memcpy(meta + mh, cnmt, sizeof(cnmt));
    if (!pfs_section(&nca[2], meta, mh + sizeof(cnmt))) goto done;
    nca_finish(&nca[2], NCA_META, app_id);

    StagePfsFile pf[3];
    for (int i = 0; i < 3; i++) pf[i] = (StagePfsFile){nca[i].name, (const uint8_t *)&nca[i], (size_t)nca[i].size};
    size_t ph = stage_pfs0_header(pf, 3, NULL);
    if (!(head = malloc(ph))) goto done;
    stage_pfs0_header(pf, 3, head);
    int64_t total = (int64_t)ph;
    for (int i = 0; i < 3; i++) total += (int64_t)nca[i].size;
    if (vfs_free_space(VFS_SD) >= 0 && vfs_free_space(VFS_SD) < 2 * total + (64 << 20)) {
        char need[32];
        fmt_bytes(2 * total + (64 << 20), need, sizeof(need));
        snprintf(err, errn, "The SD card needs %s free to add this game to HOME.", need);
        goto done;
    }
    snprintf(out_path, outn, "%s/%016llx.nsp", NUPKG_DIR, (unsigned long long)app_id);
    if (vfs_stat(VFS_SD, out_path, NULL, NULL) == 0) vfs_delete(VFS_SD, out_path);
    if (!mkdirs(VFS_SD, NUPKG_DIR) || vfs_create(VFS_SD, out_path, total) != 0 || !(out = vfs_open(VFS_SD, out_path, true))) {
        snprintf(err, errn, "%s cannot be written (%s).", out_path, vfs_last_error());
        goto done;
    }
    Out o = {out, 0, total, cb, false};
    ok = file_sink(&o, head, ph);
    for (int i = 0; ok && i < 3; i++) ok = nca_emit((const StubNca *)pf[i].data, file_sink, &o);
    ok = ok && vfs_flush(out) == 0;
    if (o.stopped) snprintf(err, errn, "已停止。");
    else if (!ok) snprintf(err, errn, "%s cannot be written (%s).", out_path, vfs_last_error());
    else app_log("HOME: %s made from the .nup: %016llx (src %016llx) v%u (%s) \"%s\", %lld bytes", out_path,
                 (unsigned long long)app_id, (unsigned long long)id, version, display_version, name, (long long)total);
done:
    if (out) vfs_close(out);
    if (!ok && out_path[0] && vfs_stat(VFS_SD, out_path, NULL, NULL) == 0) vfs_delete(VFS_SD, out_path);
    if (!ok) out_path[0] = 0;
    stage_exefs_free(&x);
    for (int i = 0; i < 3; i++) nca_free(&nca[i]);
    free(code);
    free(romfs);
    free(control);
    free(meta);
    free(head);
    nup_close(n);
    return ok;
}

bool nupkg_build(const char *nup_path, const NupHomeStyle *style, char *out_path, size_t outn,
                 ProgressFn cb, char *err, size_t errn) {
    VfsFile *in = vfs_open(VFS_SD, nup_path, false);
    if (!in) {
        snprintf(err, errn, "The .nup cannot be opened (%s).", vfs_last_error());
        return false;
    }
    bool ok = nupkg_build_reader(vfs_cb, in, (uint64_t)vfs_size(in), nup_path, style, out_path, outn, cb, err, errn);
    vfs_close(in);
    return ok;
}

/* ---- a stub package built from the library copy ----------------------------
 * A streamed .nup is gone once it has been converted, so the package that goes
 * on HOME is built from the converted copy instead: the converter saves the
 * game's NACP next to exefs.nsp, and both are enough for a stub.
 */
static uint8_t *lib_read(const char *path, size_t max, size_t *out_n) {
    VfsFile *f = vfs_open(VFS_SD, path, false);
    if (!f) return NULL;
    const int64_t size = vfs_size(f);
    uint8_t *p = NULL;
    if (size > 0 && (uint64_t)size <= max) {
        size_t got = 0;
        p = malloc((size_t)size);
        if (p && vfs_read(f, 0, p, (size_t)size, &got) == 0 && got == (size_t)size) *out_n = got;
        else {
            free(p);
            p = NULL;
        }
    }
    vfs_close(f);
    return p;
}

static bool exefs_from_pfs(const char *path, StageExefs *x, char *err, size_t errn) {
    size_t n = 0;
    uint8_t *b = lib_read(path, STAGE_EXEFS_MAX, &n);
    if (!b) {
        snprintf(err, errn, "The converted copy's code (%s) can't be read.", path);
        return false;
    }
    bool ok = false;
    if (n < 0x10 || memcmp(b, "PFS0", 4) != 0) {
        snprintf(err, errn, "The converted copy's code is not a PFS0.");
        goto done;
    }
    const uint32_t count = rd32(b + 4), strtab = rd32(b + 8);
    const uint64_t table = 0x10 + (uint64_t)count * 0x18, data = table + strtab;
    if (!count || count > STAGE_MAX_FILES || data > n || table + strtab > n) {
        snprintf(err, errn, "The converted copy's code is odd (%u files).", count);
        goto done;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = b + 0x10 + (uint64_t)i * 0x18;
        const uint64_t off = rd64(e), size = rd64(e + 8);
        const uint32_t no = rd32(e + 0x10);
        if (data + off + size > n || no >= strtab) continue;
        StageFile *sf = &x->files[x->count];
        snprintf(sf->name, sizeof(sf->name), "%s", (const char *)(b + table + no));
        sf->size = (size_t)size;
        sf->data = malloc(sf->size ? sf->size : 1);
        if (!sf->data) {
            snprintf(err, errn, "Not enough memory.");
            goto done;
        }
        memcpy(sf->data, b + data + off, sf->size);
        x->count++;
    }
    StageFile *npdm = stage_file(x, "main.npdm");
    if (!npdm || !npdm->size) {
        snprintf(err, errn, "The converted copy has no main.npdm.");
        goto done;
    }
    x->game_npdm = malloc(npdm->size);
    if (!x->game_npdm) {
        snprintf(err, errn, "Not enough memory.");
        goto done;
    }
    memcpy(x->game_npdm, npdm->data, npdm->size);
    x->game_npdm_size = npdm->size;
    ok = true;
done:
    free(b);
    return ok;
}

bool nupkg_build_library(const char *exefs_path, const char *nacp_path, const char *icon_path, uint64_t app_id,
                         uint32_t version, char *out_path, size_t outn, ProgressFn cb, char *err, size_t errn) {
    StubNca nca[4];
    memset(nca, 0, sizeof(nca));
    StageExefs x;
    memset(&x, 0, sizeof(x));
    uint8_t *code = NULL, *romfs = NULL, *control = NULL, *meta = NULL, *head = NULL, *nacp = NULL, *icon = NULL;
    size_t code_size = 0, romfs_size = 0, control_size = 0, nacp_size = 0, icon_size = 0;
    char display_version[32] = "";
    bool ok = false;
    VfsFile *out = NULL;
    out_path[0] = 0;
    if (cb) cb(-1.0f, "Reading the converted copy");
    if (!exefs_from_pfs(exefs_path, &x, err, errn)) goto done;
    stage_exefs_strip_injected(&x);
    if ((uint64_t)rd32(x.game_npdm + 0x70) + 0x18 > x.game_npdm_size ||
        memcmp(x.game_npdm, "META", 4) != 0 || memcmp(x.game_npdm + rd32(x.game_npdm + 0x70), "ACI0", 4) != 0) {
        snprintf(err, errn, "The converted copy's main.npdm can't be read.");
        goto done;
    }
    wr64(x.game_npdm + rd32(x.game_npdm + 0x70) + 0x10, app_id);
    if (!stage_image(&x, x.game_npdm, x.game_npdm_size, STAGE_NPDM_PAD, &code, &code_size, err, errn)) goto done;
    stage_exefs_free(&x);

    nacp = lib_read(nacp_path, NACP_SIZE, &nacp_size);
    if (!nacp || nacp_size != NACP_SIZE) {
        snprintf(err, errn, "The converted copy has no control data (%s).", nacp_path);
        goto done;
    }
    uint32_t languages = rd32(nacp + NACP_LANGUAGES) & ((1u << NACP_LANGUAGE_COUNT) - 1);
    if (!languages) languages = (1u << NACP_PLAIN_TITLES) - 1;
    snprintf(display_version, sizeof(display_version), "%u", version);
    make_nacp(nacp, languages, app_id, app_id, display_version, true);

    icon = lib_read(icon_path, HOME_ICON_MAX, &icon_size);
    if (!icon || icon_size < 4) {
        free(icon);
        icon = (uint8_t *)ICON;
        icon_size = sizeof(ICON);
    }
    StagePfsFile cf[NACP_LANGUAGE_COUNT + 1] = {{"control.nacp", nacp, NACP_SIZE}};
    char icon_names[NACP_LANGUAGE_COUNT][48];
    int cf_n = 1;
    size_t budget = 12u << 20;
    for (int i = 0; i < NACP_LANGUAGE_COUNT && budget >= icon_size; i++) {
        if (!(languages & (1u << i))) continue;
        snprintf(icon_names[i], sizeof(icon_names[i]), "icon_%s.dat", pkg_nacp_languages[i].icon);
        cf[cf_n++] = (StagePfsFile){icon_names[i], icon, icon_size};
        budget -= icon_size;
    }
    if (cf_n == 1) cf[cf_n++] = (StagePfsFile){"icon_en-US.dat", icon, icon_size};
    static const char NOTE2[] = "The game's files are in SeedSwap's library copy.\n";
    StagePfsFile note2 = {"seedswap.txt", (const uint8_t *)NOTE2, sizeof(NOTE2) - 1};
    if (!(romfs = nupkg_small_romfs(&note2, 1, &romfs_size))) {
        snprintf(err, errn, "Not enough memory.");
        goto done;
    }
    if (!pfs_section(&nca[0], code, code_size) || !ivfc_section(&nca[0], romfs, romfs_size)) goto done;
    nca_finish(&nca[0], NCA_PROGRAM, app_id);

    /* the control NCA is a PFS0 of control.nacp plus one icon per language */
    uint8_t *ctl_romfs = nupkg_small_romfs(cf, cf_n, &control_size);
    if (!ctl_romfs || !ivfc_section(&nca[1], ctl_romfs, control_size)) {
        free(ctl_romfs);
        goto done;
    }
    free(ctl_romfs);
    nca_finish(&nca[1], NCA_CONTROL, app_id);

    /* 数据 NCA：只有一句说明。信息是给系统看的「这块内容存在」，
     * 真正的 romfs 由 kaiHEN 的 LayeredFS 从库目录重定向过去。 */
    {
        size_t dsz = 0;
        uint8_t *drom = nupkg_small_romfs(&note2, 1, &dsz);
        if (!drom || !ivfc_section(&nca[3], drom, dsz)) {
            free(drom);
            goto done;
        }
        free(drom);
        nca_finish(&nca[3], NCA_DATA, app_id);
    }

    uint8_t cnmt[0x20 + 0x10 + 3 * 0x38 + 0x20] = {0};
    wr64(cnmt, app_id);
    wr32(cnmt + 8, version);
    cnmt[0xc] = META_APPLICATION;
    if ((app_id >> 56) == 0x04) cnmt[0xd] = 1;
    wr16(cnmt + 0xe, 0x10);
    wr16(cnmt + 0x10, 3);
    wr64(cnmt + 0x20, app_id | 0x800);
    {
        static const int cidx[3] = {0, 1, 3};
        static const uint8_t ctype[3] = {CONTENT_PROGRAM, CONTENT_CONTROL, CONTENT_DATA};
        for (int i = 0; i < 3; i++) {
            const StubNca *n = &nca[cidx[i]];
            uint8_t *r = cnmt + 0x30 + 0x38 * i;
            memcpy(r, n->sha, 32);
            memcpy(r + 0x20, n->sha, 16);
            wr32(r + 0x30, (uint32_t)n->size);
            r[0x34] = (uint8_t)(n->size >> 32);
            r[0x36] = ctype[i];
        }
    }
    char cnmt_name[48];
    snprintf(cnmt_name, sizeof(cnmt_name), "Application_%016llx.cnmt", (unsigned long long)app_id);
    StagePfsFile mf = {cnmt_name, cnmt, sizeof(cnmt)};
    size_t mh = stage_pfs0_header(&mf, 1, NULL);
    if (!(meta = malloc(mh + sizeof(cnmt)))) goto done;
    stage_pfs0_header(&mf, 1, meta);
    memcpy(meta + mh, cnmt, sizeof(cnmt));
    if (!pfs_section(&nca[2], meta, mh + sizeof(cnmt))) goto done;
    nca_finish(&nca[2], NCA_META, app_id);

    StagePfsFile pf[4];
    for (int i = 0; i < 4; i++) pf[i] = (StagePfsFile){nca[i].name, (const uint8_t *)&nca[i], (size_t)nca[i].size};
    size_t ph = stage_pfs0_header(pf, 4, NULL);
    if (!(head = malloc(ph))) goto done;
    stage_pfs0_header(pf, 4, head);
    int64_t total = (int64_t)ph;
    for (int i = 0; i < 4; i++) total += (int64_t)nca[i].size;
    if (vfs_free_space(VFS_SD) >= 0 && vfs_free_space(VFS_SD) < 2 * total + (64 << 20)) {
        char need[32];
        fmt_bytes(2 * total + (64 << 20), need, sizeof(need));
        snprintf(err, errn, "The SD card needs %s free to add this game to HOME.", need);
        goto done;
    }
    snprintf(out_path, outn, "%s/%016llx.nsp", NUPKG_DIR, (unsigned long long)app_id);
    if (vfs_stat(VFS_SD, out_path, NULL, NULL) == 0) vfs_delete(VFS_SD, out_path);
    if (!mkdirs(VFS_SD, NUPKG_DIR) || vfs_create(VFS_SD, out_path, total) != 0 || !(out = vfs_open(VFS_SD, out_path, true))) {
        snprintf(err, errn, "%s cannot be written (%s).", out_path, vfs_last_error());
        goto done;
    }
    Out o = {out, 0, total, cb, false};
    ok = file_sink(&o, head, ph);
    for (int i = 0; ok && i < 4; i++) ok = nca_emit((const StubNca *)pf[i].data, file_sink, &o);
    ok = ok && vfs_flush(out) == 0;
    if (o.stopped) snprintf(err, errn, "已停止。");
    else if (!ok) snprintf(err, errn, "%s cannot be written (%s).", out_path, vfs_last_error());
    else app_log("HOME: %s made from the converted copy: %016llx v%u (%s) \"%s\", %lld bytes", out_path,
                 (unsigned long long)app_id, version, display_version, exefs_path, (long long)total);
done:
    if (out) vfs_close(out);
    if (!ok && out_path[0] && vfs_stat(VFS_SD, out_path, NULL, NULL) == 0) vfs_delete(VFS_SD, out_path);
    if (!ok) out_path[0] = 0;
    stage_exefs_free(&x);
    for (int i = 0; i < 4; i++) nca_free(&nca[i]);
    free(code);
    free(romfs);
    free(control);
    free(meta);
    free(head);
    free(nacp);
    if (icon != (uint8_t *)ICON) free(icon);
    return ok;
}

/* 库里没有 control.nacp 时，用库里的游戏名/发行商现造一份：
 * 16 个语言条目都填同一份文本，剩下的头部交给 make_nacp 补齐。 */
bool nupkg_nacp_make(uint8_t *nacp, uint64_t app_id, uint32_t version, const char *name,
                     const char *publisher) {
    if (!nacp) return false;
    memset(nacp, 0, NACP_SIZE);
    for (int i = 0; i < NACP_PLAIN_TITLES; i++) {
        snprintf((char *)nacp + (size_t)i * 0x300, 0x200, "%s", name ? name : "");
        snprintf((char *)nacp + (size_t)i * 0x300 + 0x200, 0x100, "%s", publisher ? publisher : "");
    }
    char ver[32];
    snprintf(ver, sizeof(ver), "%u", version);
    make_nacp(nacp, (1u << NACP_PLAIN_TITLES) - 1u, app_id, app_id, ver, false);
    return true;
}
