// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Built-in Chinese / English UI text switch.
 *
 * The Chinese literals in the sources are the original texts; the English
 * texts live in i18n_table.c and are looked up locally when drawing. Nothing
 * here uses the network. */
typedef struct { const char *zh; const char *en; } I18nPair;
typedef struct {
    const char *zh;
    const char *en;
    int nseg;
    const char *seg[20];
} I18nTemplate;

extern const I18nPair i18n_exact[];
extern const int i18n_exact_count;
extern const I18nTemplate i18n_templates[];
extern const int i18n_template_count;

void i18n_init(void);
bool i18n_english(void);
void i18n_set_english(bool on);
/* Returns the text to draw: the English text when English is selected (and a
 * translation exists), otherwise s itself. The returned pointer may point to
 * an internal ring buffer that is reused; use it before the next call. */
const char *i18n_str(const char *s);