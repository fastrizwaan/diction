#ifndef DICT_RENDER_H
#define DICT_RENDER_H

#include "dict-loader.h"

/* Forward declaration for lazy resource loading (Phase 2) */
typedef struct ResourceReader ResourceReader;
void dict_render_set_resource_reader(ResourceReader *reader);

/**
 * Render DSL tags inside an entry segment to straightforward HTML.
 * The resulting string must be freed by the caller.
 *
 * @param dark_mode If non-zero, use dark theme colors; otherwise use light theme.
 */
char* dsl_render_to_html(const char *dsl_text,
                         size_t length,
                         const char *headword,
                         size_t hw_length,
                         DictFormat format,
                         const char *resource_dir,
                         const char *source_dir,
                         const char *mdx_stylesheet,
                         int dark_mode,
                         const char *theme_name,
                         const char *render_style,
                         const char *font_family,
                         int font_size,
                         const char *highlight_query);

char* dict_render_shared_styles(int dark_mode, const char *theme_name, const char *font_family, int font_size);

char* dsl_render_body_only(const char *dsl_text,
                           size_t length,
                           const char *headword,
                           size_t hw_length,
                           DictFormat format,
                           const char *resource_dir,
                           const char *source_dir,
                           const char *mdx_stylesheet,
                           int dark_mode,
                           const char *theme_name,
                           const char *render_style,
                           const char *highlight_query);

char *normalize_headword_for_render(const char *text, size_t length, gboolean keep_middle_dot);
typedef struct {
    const char *bg;
    const char *fg;
    const char *accent;
    const char *link;
    const char *border;
    const char *heading;
    const char *trn;
    const char *translit;
    const char *ex;
    const char *com;
    const char *pos;
    const char *string;
    const char *code_bg;      /* code, info boxes and table headers */
    const char *table_border;
} dsl_theme_palette;

void dict_render_get_theme_palette(const char *theme_name, int dark_mode, dsl_theme_palette *out_palette);
void lighten_hex_color(char *output, const char *hex, size_t output_size);
void darken_hex_color(char *output, const char *hex, size_t output_size, double factor);

/* dict-stardict-render.c */
void append_html_escaped_text(GString *article, const char *s, size_t n);
gboolean append_stardict_article(GString *article, const unsigned char *data, size_t size, const char *sametypesequence);

#endif // DICT_RENDER_H
