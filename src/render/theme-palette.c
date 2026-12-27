#include "theme-palette.h"
#include "json-theme.h"
#include <math.h>
#include <string.h>

/* --- Colors ---
 * Results are interned strings: palettes are also used by the render threads,
 * and the number of different colors is limited by the number of themes. */

typedef struct { double r, g, b; } Rgb;

static gboolean parse_hex(const char *s, Rgb *out, double *alpha) {
    if (!s || s[0] != '#') return FALSE;
    size_t len = strlen(s + 1);
    if (len != 3 && len != 4 && len != 6 && len != 8) return FALSE;

    int v[4] = {0, 0, 0, 255};
    size_t digits = len <= 4 ? 1 : 2;
    for (size_t i = 0; i < len / digits; i++) {
        int hi = g_ascii_xdigit_value(s[1 + i * digits]);
        int lo = g_ascii_xdigit_value(s[i * digits + digits]);
        if (hi < 0 || lo < 0) return FALSE;
        v[i] = hi * 16 + lo;
    }
    *out = (Rgb){v[0] / 255.0, v[1] / 255.0, v[2] / 255.0};
    if (alpha) *alpha = v[3] / 255.0;
    return TRUE;
}

static const char *to_hex(Rgb c) {
    char buf[8];
    g_snprintf(buf, sizeof(buf), "#%02x%02x%02x",
               (unsigned)lround(CLAMP(c.r, 0.0, 1.0) * 255),
               (unsigned)lround(CLAMP(c.g, 0.0, 1.0) * 255),
               (unsigned)lround(CLAMP(c.b, 0.0, 1.0) * 255));
    return g_intern_string(buf);
}

static Rgb mix(Rgb a, Rgb b, double t) {
    return (Rgb){a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

static double linear(double v) {
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

/* WCAG contrast ratio, from 1 to 21 */
static double contrast(Rgb a, Rgb b) {
    double la = 0.2126 * linear(a.r) + 0.7152 * linear(a.g) + 0.0722 * linear(a.b);
    double lb = 0.2126 * linear(b.r) + 0.7152 * linear(b.g) + 0.0722 * linear(b.b);
    return (MAX(la, lb) + 0.05) / (MIN(la, lb) + 0.05);
}

const char *theme_color_normalize(const char *color, const char *bg) {
    Rgb c, b;
    double alpha;
    if (!parse_hex(color, &c, &alpha)) return NULL;
    if (alpha < 1.0 && parse_hex(bg, &b, NULL)) c = mix(b, c, alpha);
    return to_hex(c);
}

gboolean theme_color_is_dark(const char *color) {
    Rgb c;
    return parse_hex(color, &c, NULL) && c.r * 0.299 + c.g * 0.587 + c.b * 0.114 < 0.5;
}

const char *theme_color_mix(const char *a, const char *b, double amount_of_b) {
    Rgb ca, cb;
    if (!parse_hex(a, &ca, NULL) || !parse_hex(b, &cb, NULL)) return a;
    return to_hex(mix(ca, cb, amount_of_b));
}

const char *theme_color_text_on(const char *bg) {
    Rgb b;
    if (!parse_hex(bg, &b, NULL)) return "#ffffff";
    return contrast((Rgb){1, 1, 1}, b) >= 3.0 ? "#ffffff" : "#000000";
}

/* Shift a color towards another one until it is readable as text on bg */
const char *theme_color_readable(const char *color, const char *bg, const char *towards, double min_contrast) {
    Rgb c, b, t;
    if (!parse_hex(color, &c, NULL)) return towards;
    if (!parse_hex(bg, &b, NULL) || !parse_hex(towards, &t, NULL)) return color;
    for (int i = 0; i < 20; i++) {
        /* measure what is returned, rounding must not drop it below the limit */
        const char *hex = to_hex(c);
        parse_hex(hex, &c, NULL);
        if (contrast(c, b) >= min_contrast) return hex;
        c = mix(c, t, 0.15);
    }
    return towards;
}

/* --- Presets --- */

typedef struct {
    const char *bg, *fg;
    const char *accent;   /* keywords */
    const char *link;     /* functions */
    const char *heading;
    const char *translit; /* comments */
    const char *string;   /* strings */
} PresetColors;

typedef struct {
    const char *id;
    const char *title;
    PresetColors light, dark;
} Preset;

/* Default has the built-in colors of ViTE. Solarized to Material are the Base16
 * themes that ViTE has; where it lacks a (usable) light one, it is our own. */
static const Preset presets[] = {
    { "default", "Default",
      { "#ffffff", "#000000", "#a626a4", "#4078f2", "#000000", "#a0a1a7", "#50a14f" },
      { "#1e1e1e", "#ffffff", "#c678dd", "#61afef", "#ffffff", "#5c6370", "#98c379" } },
    { "solarized", "Solarized",
      { "#fdf6e3", "#586e75", "#6c71c4", "#268bd2", "#268bd2", "#839496", "#859900" },
      { "#002b36", "#93a1a1", "#6c71c4", "#268bd2", "#268bd2", "#657b83", "#859900" } },
    { "dracula", "Dracula",
      { "#ffffff", "#282a36", "#d6308f", "#22a2c9", "#6272a4", "#6272a4", "#2a9d47" },
      { "#282a36", "#f8f8f2", "#ff79c6", "#80bfff", "#80bfff", "#6272a4", "#50fa7b" } },
    { "nord", "Nord",
      { "#e5e9f0", "#2e3440", "#97365b", "#3b6ea8", "#3b6ea8", "#aebacf", "#4f894c" },
      { "#2e3440", "#e5e9f0", "#b48ead", "#81a1c1", "#81a1c1", "#4c566a", "#a3be8c" } },
    { "gruvbox", "Gruvbox",
      { "#fbf1c7", "#3c3836", "#b16286", "#458588", "#458588", "#bdae93", "#98971a" },
      { "#282828", "#ebdbb2", "#b16286", "#458588", "#458588", "#665c54", "#98971a" } },
    { "monokai", "Monokai",
      { "#ffffff", "#272822", "#f92672", "#1c8ca8", "#1c8ca8", "#75715e", "#5f8a00" },
      { "#272822", "#f8f8f2", "#ae81ff", "#66d9ef", "#66d9ef", "#75715e", "#a6e22e" } },
    { "material", "Material",
      { "#fafafa", "#263238", "#7c4dff", "#6182b8", "#6182b8", "#90a4ae", "#91b859" },
      { "#263238", "#eeffff", "#c792ea", "#82aaff", "#82aaff", "#546e7a", "#c3e88d" } },
    { "ocean", "Ocean",
      { "#ffffff", "#0f111a", "#7c4dff", "#3498db", "#3498db", "#95a5a6", "#2ecc71" },
      { "#0f111a", "#eeffff", "#c792ea", "#89ddff", "#82aaff", "#546e7a", "#c3e88d" } },
    { "forest", "Forest",
      { "#f0f5f0", "#1b2b1b", "#d7263d", "#2e8b57", "#228b22", "#7a9a7a", "#2e8b57" },
      { "#1b2b1b", "#ddeecc", "#ff6b6b", "#66aa99", "#77bb77", "#5a7a5a", "#88cc88" } },
};

/* The themes of epubviewer. They only have a text and a page color, which also give
 * the dark variant. */
typedef struct {
    const char *id;
    const char *title;
    const char *fg, *bg;
} PagePreset;

static const PagePreset page_presets[] = {
    { "sepia",            "Sepia",             "#5b4636", "#f1e8d0" },
    { "epub-gray",        "Gray",              "#222222", "#e0e0e0" },
    { "epub-grass",       "Grass",             "#242d17", "#d7dbbd" },
    { "epub-cherry",      "Cherry",            "#4e1609", "#f0d1d5" },
    { "epub-sky",         "Sky",               "#262d48", "#cedef5" },
    { "epub-green",       "Green",             "#111111", "#8acf00" },
    { "epub-solarized",   "Solarized (Page)",  "#002b36", "#fdf6e3" },
    { "epub-nord",        "Nord (Page)",       "#2e3440", "#d8dee9" },
    { "epub-turmeric",    "Turmeric",          "#28282c", "#ffcf00" },
    { "epub-purple-gold", "Purple Gold",       "#451843", "#ffcf00" },
    { "epub-green2",      "Green 2",           "#004b01", "#8acf00" },
    { "epub-blue-yellow", "Blue Yellow",       "#010745", "#fbfc33" },
    { "epub-blue-black",  "Blue Black",        "#050505", "#71cfef" },
};

int theme_palette_builtin_count(void) {
    return (int)(G_N_ELEMENTS(presets) + G_N_ELEMENTS(page_presets));
}

const char *theme_palette_builtin_id(int index) {
    if (index < 0 || index >= theme_palette_builtin_count()) return NULL;
    if (index < (int)G_N_ELEMENTS(presets)) return presets[index].id;
    return page_presets[index - (int)G_N_ELEMENTS(presets)].id;
}

const char *theme_palette_builtin_title(int index) {
    if (index < 0 || index >= theme_palette_builtin_count()) return NULL;
    if (index < (int)G_N_ELEMENTS(presets)) return presets[index].title;
    return page_presets[index - (int)G_N_ELEMENTS(presets)].title;
}

static void apply_preset(const PresetColors *p, dsl_theme_palette *out) {
    out->bg = p->bg;
    out->fg = p->fg;
    out->accent = p->accent;
    out->link = p->link;
    out->heading = p->heading;
    out->translit = p->translit;
    out->string = p->string;
}

static void apply_page_preset(const PagePreset *p, gboolean dark, dsl_theme_palette *out) {
    out->bg = dark ? theme_color_mix(p->fg, "#000000", 0.1) : p->bg;
    out->fg = dark ? theme_color_mix(p->bg, "#000000", 0.2) : p->fg;
    out->heading = out->fg;
    out->translit = theme_color_mix(out->fg, out->bg, 0.3);
    /* Links and the like need a color of their own, tinted with the text color.
     * Text on these pages is small and the pages colorful: ask for more contrast. */
    const char *accent = theme_color_mix(dark ? "#ffa348" : "#a51d2d", out->fg, 0.15);
    const char *link = theme_color_mix(dark ? "#78aeed" : "#1a5fb4", out->fg, 0.15);
    const char *string = theme_color_mix(dark ? "#8ff0a4" : "#1b6b3a", out->fg, 0.15);
    out->accent = theme_color_readable(accent, out->bg, out->fg, 4.5);
    out->link = theme_color_readable(link, out->bg, out->fg, 4.5);
    out->string = theme_color_readable(string, out->bg, out->fg, 4.5);
}

gboolean theme_palette_is_dark(const dsl_theme_palette *palette) {
    return theme_color_is_dark(palette->bg);
}

static gboolean is_vivid(const char *color, const char *bg) {
    Rgb c, b;
    if (!parse_hex(color, &c, NULL) || !parse_hex(bg, &b, NULL)) return FALSE;
    double max = MAX(c.r, MAX(c.g, c.b)), min = MIN(c.r, MIN(c.g, c.b));
    return max - min >= 0.25 && contrast(c, b) >= 2.0;
}

const char *theme_palette_ui_accent(const dsl_theme_palette *palette) {
    const char *candidates[] = { palette->link, palette->accent, palette->string };
    for (guint i = 0; i < G_N_ELEMENTS(candidates); i++) {
        if (is_vivid(candidates[i], palette->bg)) return candidates[i];
    }
    return palette->fg;
}

void dict_render_get_theme_palette(const char *theme_name, int dark_mode, dsl_theme_palette *out) {
    gboolean is_default = !theme_name || g_strcmp0(theme_name, "default") == 0;
    gboolean found = FALSE;

    if (!is_default) {
        json_theme_manager_init();
        found = json_theme_get_palette_by_name(theme_name, out);
        for (guint i = 0; !found && i < G_N_ELEMENTS(presets); i++) {
            if (strcmp(presets[i].id, theme_name) == 0) {
                apply_preset(dark_mode ? &presets[i].dark : &presets[i].light, out);
                found = TRUE;
            }
        }
        for (guint i = 0; !found && i < G_N_ELEMENTS(page_presets); i++) {
            if (strcmp(page_presets[i].id, theme_name) == 0) {
                apply_page_preset(&page_presets[i], dark_mode, out);
                found = TRUE;
            }
        }
    }
    if (!found) {
        apply_preset(dark_mode ? &presets[0].dark : &presets[0].light, out);
        is_default = TRUE;
    }

    /* Some themes have text that can hardly be told from the background */
    out->fg = theme_color_readable(out->fg, out->bg,
                                   theme_palette_is_dark(out) ? "#ffffff" : "#000000", 3.0);
    const char **colors[] = { &out->accent, &out->link, &out->heading, &out->translit, &out->string };
    for (guint i = 0; i < G_N_ELEMENTS(colors); i++) {
        *colors[i] = theme_color_readable(*colors[i], out->bg, out->fg, 3.0);
    }

    out->trn = out->fg;
    out->com = out->fg;
    out->ex = out->string;
    out->pos = out->accent;

    if (is_default) {
        out->border = dark_mode ? "#444444" : "#cccccc";
        out->code_bg = dark_mode ? "#2a2a2a" : "#f5f5f5";
        out->table_border = dark_mode ? "#555555" : "#d0d0d0";
    } else {
        out->border = theme_color_mix(out->bg, out->fg, 0.18);
        out->code_bg = theme_color_mix(out->bg, out->fg, 0.07);
        out->table_border = theme_color_mix(out->bg, out->fg, 0.28);
    }
}
