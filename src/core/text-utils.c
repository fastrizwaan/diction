#include <stdlib.h>
#include "text-utils.h"
#include <glib.h>
#include <string.h>

size_t convert_utf16le_to_utf8(const unsigned char *in_buf, size_t in_len, unsigned char *out_buf, uint32_t *offset_map) {
    size_t in = 0, out = 0;
    while (in + 1 < in_len) {
        if (offset_map) offset_map[out] = (uint32_t)in;
        uint32_t wc = in_buf[in] | (in_buf[in+1] << 8);
        in += 2;
        if (wc >= 0xD800 && wc <= 0xDBFF && in + 1 < in_len) {
            uint32_t wc2 = in_buf[in] | (in_buf[in+1] << 8);
            if (wc2 >= 0xDC00 && wc2 <= 0xDFFF) {
                in += 2;
                wc = 0x10000 + ((wc & 0x3FF) << 10) + (wc2 & 0x3FF);
            }
        }
        if (wc >= 0xD800 && wc <= 0xDFFF) { wc = 0xFFFD; }
        if (wc < 0x80) { out_buf[out++] = wc; }
        else if (wc < 0x800) {
            out_buf[out++] = 0xC0 | (wc >> 6);
            if (offset_map) offset_map[out] = (uint32_t)in - 2;
            out_buf[out++] = 0x80 | (wc & 0x3F);
        } else if (wc < 0x10000) {
            out_buf[out++] = 0xE0 | (wc >> 12);
            if (offset_map) offset_map[out] = (uint32_t)in - 2;
            out_buf[out++] = 0x80 | ((wc >> 6) & 0x3F);
            if (offset_map) offset_map[out] = (uint32_t)in - 2;
            out_buf[out++] = 0x80 | (wc & 0x3F);
        } else {
            out_buf[out++] = 0xF0 | (wc >> 18);
            if (offset_map) offset_map[out] = (uint32_t)in - 4;
            out_buf[out++] = 0x80 | ((wc >> 12) & 0x3F);
            if (offset_map) offset_map[out] = (uint32_t)in - 4;
            out_buf[out++] = 0x80 | ((wc >> 6) & 0x3F);
            if (offset_map) offset_map[out] = (uint32_t)in - 4;
            out_buf[out++] = 0x80 | (wc & 0x3F);
        }
    }
    return out;
}

size_t convert_utf16be_to_utf8(const unsigned char *in_buf, size_t in_len, unsigned char *out_buf, uint32_t *offset_map) {
    size_t in = 0, out = 0;
    while (in + 1 < in_len) {
        if (offset_map) offset_map[out] = (uint32_t)in;
        uint32_t wc = (in_buf[in] << 8) | in_buf[in+1];
        in += 2;
        if (wc >= 0xD800 && wc <= 0xDBFF && in + 1 < in_len) {
            uint32_t wc2 = (in_buf[in] << 8) | in_buf[in+1];
            if (wc2 >= 0xDC00 && wc2 <= 0xDFFF) {
                in += 2;
                wc = 0x10000 + ((wc & 0x3FF) << 10) + (wc2 & 0x3FF);
            }
        }
        if (wc >= 0xD800 && wc <= 0xDFFF) { wc = 0xFFFD; }
        if (wc < 0x80) { out_buf[out++] = wc; }
        else if (wc < 0x800) {
            out_buf[out++] = 0xC0 | (wc >> 6);
            if (offset_map) offset_map[out] = (uint32_t)in - 2;
            out_buf[out++] = 0x80 | (wc & 0x3F);
        } else if (wc < 0x10000) {
            out_buf[out++] = 0xE0 | (wc >> 12);
            if (offset_map) offset_map[out] = (uint32_t)in - 2;
            out_buf[out++] = 0x80 | ((wc >> 6) & 0x3F);
            if (offset_map) offset_map[out] = (uint32_t)in - 2;
            out_buf[out++] = 0x80 | (wc & 0x3F);
        } else {
            out_buf[out++] = 0xF0 | (wc >> 18);
            if (offset_map) offset_map[out] = (uint32_t)in - 4;
            out_buf[out++] = 0x80 | ((wc >> 12) & 0x3F);
            if (offset_map) offset_map[out] = (uint32_t)in - 4;
            out_buf[out++] = 0x80 | ((wc >> 6) & 0x3F);
            if (offset_map) offset_map[out] = (uint32_t)in - 4;
            out_buf[out++] = 0x80 | (wc & 0x3F);
        }
    }
    return out;
}

char *text_unescape_entities(const char *text) {
    if (!text) {
        return NULL;
    }

    GString *out = g_string_new("");
    const char *p = text;

    while (*p) {
        if (*p != '&') {
            g_string_append_c(out, *p++);
            continue;
        }

        const char *semi = strchr(p, ';');
        if (!semi) {
            g_string_append_c(out, *p++);
            continue;
        }

        size_t entity_len = semi - p + 1;
        if (g_str_has_prefix(p, "&lt;")) {
            g_string_append_c(out, '<');
        } else if (g_str_has_prefix(p, "&gt;")) {
            g_string_append_c(out, '>');
        } else if (g_str_has_prefix(p, "&amp;")) {
            g_string_append_c(out, '&');
        } else if (g_str_has_prefix(p, "&quot;")) {
            g_string_append_c(out, '"');
        } else if (g_str_has_prefix(p, "&apos;")) {
            g_string_append_c(out, '\'');
        } else if (g_str_has_prefix(p, "&nbsp;")) {
            g_string_append(out, "\xC2\xA0");
        } else if (entity_len >= 4 && p[1] == '#') {
            guint32 codepoint = 0;
            gboolean ok = FALSE;

            if ((p[2] == 'x' || p[2] == 'X') && entity_len > 4) {
                char *digits = g_strndup(p + 3, entity_len - 4);
                if (digits && *digits) {
                    char *endptr = NULL;
                    unsigned long parsed = strtoul(digits, &endptr, 16);
                    ok = endptr && *endptr == '\0' && g_unichar_validate((gunichar)parsed);
                    codepoint = (guint32)parsed;
                }
                g_free(digits);
            } else {
                char *digits = g_strndup(p + 2, entity_len - 3);
                if (digits && *digits) {
                    char *endptr = NULL;
                    unsigned long parsed = strtoul(digits, &endptr, 10);
                    ok = endptr && *endptr == '\0' && g_unichar_validate((gunichar)parsed);
                    codepoint = (guint32)parsed;
                }
                g_free(digits);
            }

            if (ok) {
                char utf8[7] = {0};
                int n = g_unichar_to_utf8((gunichar)codepoint, utf8);
                g_string_append_len(out, utf8, n);
            } else {
                g_string_append_len(out, p, entity_len);
            }
        } else {
            /* A plain "&": the next entity may start before this semicolon */
            g_string_append_c(out, *p++);
            continue;
        }

        p = semi + 1;
    }

    return g_string_free(out, FALSE);
}

char *text_from_html(const char *html) {
    static const char *const rules[][2] = {
        { "<(style|script)\\b[^>]*>.*?</\\1\\s*>", "" },
        { "<br\\b[^>]*>|</?(div|p|li|tr|h[1-6])\\b[^>]*>", "\n" },
        { "<[^>]*>", "" },
        { "[ \\t]*\\n\\s*", "\n" },
    };
    char *text = g_utf8_make_valid(html ? html : "", -1); /* GRegex needs valid UTF-8 */
    for (size_t i = 0; i < G_N_ELEMENTS(rules); i++) {
        GRegex *regex = g_regex_new(rules[i][0], G_REGEX_CASELESS | G_REGEX_DOTALL, 0, NULL);
        char *next = regex ? g_regex_replace_literal(regex, text, -1, 0, rules[i][1], 0, NULL) : NULL;
        if (next) {
            g_free(text);
            text = next;
        }
        if (regex) g_regex_unref(regex);
    }
    char *plain = text_unescape_entities(text);
    g_free(text);
    return g_strstrip(plain);
}
