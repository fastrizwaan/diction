#ifndef THEME_PALETTE_H
#define THEME_PALETTE_H

#include "dict-render.h"
#include <glib.h>

/* Built-in color presets, in the order they are listed in Preferences */
int theme_palette_builtin_count(void);
const char *theme_palette_builtin_id(int index);
const char *theme_palette_builtin_title(int index);

/* Whether the palette has a dark background. A preset may be light on a dark
 * desktop or the other way round, so this decides about all derived colors. */
gboolean theme_palette_is_dark(const dsl_theme_palette *palette);

/* The accent of the window: the first vivid color of the palette */
const char *theme_palette_ui_accent(const dsl_theme_palette *palette);

/* The returned colors are "#rrggbb" and never freed */
const char *theme_color_readable(const char *color, const char *bg, const char *towards, double min_contrast);
const char *theme_color_text_on(const char *bg); /* black or white */
const char *theme_color_mix(const char *a, const char *b, double amount_of_b);

/* "#rgb", "#rrggbb" or with alpha, which is blended with bg (may be NULL), as
 * "#rrggbb"; NULL if it is not a valid color */
const char *theme_color_normalize(const char *color, const char *bg);
gboolean theme_color_is_dark(const char *color);

#endif
