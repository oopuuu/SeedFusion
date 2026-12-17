// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "font_data.h"
#include "platform.h"

typedef uint32_t Color;
#define RGBA(r, g, b, a) ((Color)(r) | ((Color)(g) << 8) | ((Color)(b) << 16) | ((Color)(a) << 24))
#define RGB(r, g, b) RGBA(r, g, b, 255)
#define HEX(v) RGB(((v) >> 16) & 0xff, ((v) >> 8) & 0xff, (v) & 0xff)

typedef struct { int x, y, w, h; } Rect;
typedef struct { int w, h; uint32_t *px; } Image;

void gfx_begin(Canvas *c);
void gfx_clip(Rect r);
void gfx_unclip(void);
void gfx_clear_gradient(Color top, Color bottom);
void gfx_fill(Rect r, Color c);
void gfx_round(Rect r, int radius, Color c);
void gfx_round_outline(Rect r, int radius, int thickness, Color c);
void gfx_round_outline_conic(Rect r, int radius, int thickness, const Color *stops, int n);
void gfx_circle(int cx, int cy, int radius, Color c);
void gfx_image(const Image *img, Rect dst, int radius, uint8_t alpha);

int gfx_text(int font, int x, int y, Color c, const char *utf8);
int gfx_text_width(int font, const char *utf8);
int gfx_text_ellipsis(int font, int x, int y, int max_w, Color c, const char *utf8);
int gfx_text_wrap(int font, int x, int y, int max_w, int max_lines, Color c, const char *utf8);
int gfx_line_height(int font);

bool img_decode_jpeg(const void *data, int size, Image *out);
bool img_scale(const Image *src, int w, int h, Image *out);
void img_free(Image *img);
