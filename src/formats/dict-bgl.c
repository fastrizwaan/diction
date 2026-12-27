/* dict-bgl.c — Babylon BGL dictionary parser (UTF-8 transcoded cache)
 */

#include "dict-mmap.h"
#include "flat-index.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <utime.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <iconv.h>
#include "settings.h"

#include "dict-cache.h"
#include "dict-cache-builder.h"
#include "dict-chunked.h"

static const char *bgl_charset[] = {
    "WINDOWS-1252", /* Default */
    "WINDOWS-1252", /* Latin */
    "WINDOWS-1250", /* Eastern European */
    "WINDOWS-1251", /* Cyrillic */
    "CP932",        /* Japanese */
    "BIG5",         /* Traditional Chinese */
    "GB18030",      /* Simplified Chinese */
    "CP1257",       /* Baltic */
    "CP1253",       /* Greek */
    "EUC-KR",       /* Korean */
    "ISO-8859-9",   /* Turkish */
    "WINDOWS-1255", /* Hebrew */
    "CP1256",       /* Arabic */
    "CP874"         /* Thai */
};
#define BGL_CHARSET_COUNT (sizeof(bgl_charset)/sizeof(bgl_charset[0]))

static unsigned int read_be(const unsigned char *p, int bytes) {
    unsigned int val = 0;
    for (int i = 0; i < bytes; i++) val = (val << 8) | p[i];
    return val;
}

static char *find_bgl_resource_dir(const char *path) {
    char *base = g_strdup(path);
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';
    char *resource_dir = g_strconcat(base, ".files", NULL);
    g_free(base);
    if (g_file_test(resource_dir, G_FILE_TEST_IS_DIR)) return resource_dir;
    g_free(resource_dir);
    return NULL;
}

static void trim_whitespace(char *s, size_t *len) {
    if (!s || *len == 0) return;
    char *start = s;
    char *end = s + (*len) - 1;
    while (start <= end && (unsigned char)*start <= 32) start++;
    while (end >= start && (unsigned char)*end <= 32) end--;
    size_t new_len = (start <= end) ? (end - start + 1) : 0;
    if (new_len < *len) {
        memmove(s, start, new_len);
        s[new_len] = '\0';
        *len = new_len;
    }
}

static char *bgl_decode_string(const char *data, size_t len, const char *charset, size_t *out_len) {
    if (!data || len == 0) {
        if (out_len) *out_len = 0;
        return g_strdup("");
    }
    if (!charset || strcmp(charset, "UTF-8") == 0) {
        if (out_len) *out_len = len;
        return g_strndup(data, len);
    }
    
    iconv_t cd = iconv_open("UTF-8", charset);
    if (cd == (iconv_t)-1) {
        if (out_len) *out_len = len;
        return g_strndup(data, len);
    }
    
    size_t inbytesleft = len;
    char *inbuf = (char *)data;
    
    size_t out_cap = len * 4 + 1;
    char *out_buf = g_malloc(out_cap);
    size_t outbytesleft = out_cap - 1;
    char *outptr = out_buf;
    
    while (inbytesleft > 0) {
        size_t res = iconv(cd, &inbuf, &inbytesleft, &outptr, &outbytesleft);
        if (res == (size_t)-1) {
            if (errno == EILSEQ || errno == EINVAL) {
                inbuf++; inbytesleft--;
            } else if (errno == E2BIG) {
                size_t used = outptr - out_buf;
                out_cap *= 2;
                out_buf = g_realloc(out_buf, out_cap);
                outptr = out_buf + used;
                outbytesleft = out_cap - used - 1;
            } else {
                break;
            }
        }
    }
    *outptr = '\0';
    if (out_len) *out_len = outptr - out_buf;
    iconv_close(cd);
    return out_buf;
}

static char *bgl_postfix_to_superscript(const char *in) {
    if (!in || !*in) return g_strdup("");
    size_t len = strlen(in);
    if (len >= 3 && in[len - 1] == '$') {
        int x = (int)len - 2;
        while (x >= 0) {
            if (in[x] == '$') break;
            x--;
        }
        if (x >= 0) {
            GString *s = g_string_new("");
            g_string_append_len(s, in, x);
            g_string_append(s, "<sup>");
            g_string_append_len(s, in + x + 1, len - x - 2);
            g_string_append(s, "</sup>");
            return g_string_free(s, FALSE);
        }
    }
    return g_strdup(in);
}

static void fix_heb_string(char **str_ptr, size_t *len_ptr) {
    if (!str_ptr || !*str_ptr) return;
    char *str = *str_ptr;
    glong ulen = 0;
    gunichar *ustr = g_utf8_to_ucs4_fast(str, -1, &ulen);
    if (!ustr) return;
    gboolean changed = FALSE;
    for (glong i = 0; i < ulen; i++) {
        if ((ustr[i] >= 224 && ustr[i] <= 250) || (ustr[i] >= 192 && ustr[i] <= 210)) {
            ustr[i] += 1488 - 224;
            changed = TRUE;
        }
    }
    if (changed) {
        char *new_str = g_ucs4_to_utf8(ustr, ulen, NULL, NULL, NULL);
        if (new_str) {
            g_free(str);
            *str_ptr = new_str;
            if (len_ptr) *len_ptr = strlen(new_str);
        }
    }
    g_free(ustr);
}

static void fix_heb_article(char *str, size_t *len_ptr) {
    if (!str || !len_ptr || *len_ptr == 0) return;
    size_t len = *len_ptr;
    while (len > 0) {
        unsigned char c = (unsigned char)str[len - 1];
        if (c <= 32 || (c >= 65 && c <= 90)) {
            len--;
        } else {
            break;
        }
    }
    if (len < *len_ptr) {
        str[len] = '\0';
        *len_ptr = len;
    }
}

static char *format_bgl_definition(const unsigned char *def_data, size_t def_len, const char *target_charset, size_t *out_len) {
    if (def_len == 0) { *out_len = 0; return g_strdup(""); }
    
    gboolean def_body_ended = FALSE;
    GString *raw_str = g_string_sized_new(def_len + 64);
    for (size_t i = 0; i < def_len; i++) {
        unsigned char c = def_data[i];
        if (c == 0x0a) {
            g_string_append(raw_str, "<br>");
        } else if (c == 0x06) {
            if (i + 1 < def_len) i++;
            g_string_append_c(raw_str, ' ');
        } else if (c >= 0x40 && (def_len - i) >= 2 && def_data[i+1] == 0x18) {
            unsigned int len = c - 0x3F;
            if (len <= def_len - i - 2) i += len + 1;
        } else if (c == 0x18 && def_len - i >= 2) {
            unsigned int len = def_data[i+1];
            if (len <= def_len - i - 2) i += len + 1;
        } else if (c == 0x28 && def_body_ended && (def_len - i) >= 3) {
            // we should technically check if Previous Body Ended but simplicity rules
            unsigned int len = (def_data[i+1] << 8) | def_data[i+2];
            if (len <= def_len - i - 3) i += len + 2;
        } else if (c == 0x50 && (def_len - i) >= 3 && def_data[i+1] == 0x1B) {
            unsigned int len = def_data[i+2];
            if (len <= def_len - i - 3) i += len + 2;
        } else if (c == 0x60 && (def_len - i) >= 4 && def_data[i+1] == 0x1B) {
            unsigned int len = (def_data[i+2] << 8) | def_data[i+3];
            if (len <= def_len - i - 4) i += len + 3;
        } else if (c >= 0x40 && (def_len - i) >= 2 && def_data[i+1] == 0x1B) {
            unsigned int len = c - 0x3F;
            if (len <= def_len - i - 2) i += len + 1;
        } else if (c == 0x1E) {
            // resource prefix
        } else if (c == 0x1F) {
            // resource suffix
        } else if (c < 0x20) {
            if (def_len - i >= 3 && c == 0x14 && def_data[i+1] == 0x02) {
                // POS
                i += 2;
            } else if (c == 0x14) {
                def_body_ended = TRUE;
            } else if (c == 0x1A && def_len - i >= 2) {
                unsigned int len = def_data[i+1];
                if (len <= 10 && len <= def_len - i - 2) {
                    i += len + 1;
                }
            } else {
                g_string_append_c(raw_str, c);
            }
        } else {
            g_string_append_c(raw_str, c);
        }
    }
    
    char *utf8_def = bgl_decode_string(raw_str->str, raw_str->len, target_charset, out_len);
    g_string_free(raw_str, TRUE);
    return utf8_def;
}

static size_t transcode_bgl_blocks(const char *data, size_t data_size, DictCacheBuilder *builder,
                                   TreeEntry **out_entries, char **out_name,
                                   const char *path, volatile gint *cancel_flag, gint expected) {
    const unsigned char *p = (const unsigned char *)data;
    const unsigned char *end = p + data_size;
    int word_count = 0;

    size_t entry_cap = 4096;
    TreeEntry *entries = calloc(entry_cap, sizeof(TreeEntry));
    char *dict_name = NULL;

    size_t last_notified_pos = 0;
    size_t notify_interval = data_size / 20;
    if (notify_interval < 4096) notify_interval = 4096;
    
    const char *default_charset = "UTF-8"; // Usually missing metadata means the file was natively compiled as UTF-8
    const char *source_charset_override = NULL;
    const char *target_charset_override = NULL;
    gboolean is_utf8 = FALSE;

    // Scan for charsets first
    const unsigned char *sp = p;
    while (sp < end && !is_utf8) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) break;
        if (sp + 1 > end) break;
        unsigned int first_byte = sp[0];
        unsigned int block_type = first_byte & 0x0F;
        if (block_type == 4) break; 
        unsigned int len_code = first_byte >> 4;
        sp++;
        unsigned int block_len;
        if (len_code < 4) {
            int num_bytes = len_code + 1;
            if (sp + num_bytes > end) break;
            block_len = read_be(sp, num_bytes);
            sp += num_bytes;
        } else { block_len = len_code - 4; }
        
        if (block_len == 0 || sp + block_len > end) { sp += block_len; continue; }
        const unsigned char *block_data = sp;
        sp += block_len;
        
        if (block_type == 0 && block_len > 2) {
            if (block_data[0] == 8) {
                unsigned int type = block_data[2];
                if (type > 64) type -= 65;
                if (type >= BGL_CHARSET_COUNT) type = 0;
                default_charset = bgl_charset[type];
            }
        } else if (block_type == 3 && block_len > 1) {
            unsigned int sub = block_data[1]; // FIX: Block 3 metadata subtype is at byte 1, not 0!
            if (sub == 17 && block_len >= 5 && (block_data[4] & 0x80)) is_utf8 = TRUE;
            else if (sub == 26 && block_len >= 3) {
                unsigned int type = block_data[2];
                if (type > 64) type -= 65;
                if (type >= BGL_CHARSET_COUNT) type = 0;
                source_charset_override = bgl_charset[type];
            } else if (sub == 27 && block_len >= 3) {
                unsigned int type = block_data[2];
                if (type > 64) type -= 65;
                if (type >= BGL_CHARSET_COUNT) type = 0;
                target_charset_override = bgl_charset[type];
            } else if (sub == 1 && !dict_name) {
                dict_name = g_strndup((const char *)block_data + 2, block_len - 2);
            }
        }
    }
    
    const char *source_charset = is_utf8 ? "UTF-8" : (source_charset_override ? source_charset_override : default_charset);
    const char *target_charset = is_utf8 ? "UTF-8" : (target_charset_override ? target_charset_override : default_charset);

    if (dict_name) {
        size_t name_len = strlen(dict_name);
        char *utf8_name = bgl_decode_string(dict_name, name_len, source_charset, NULL);
        if (utf8_name) {
            g_free(dict_name);
            dict_name = utf8_name;
        }
    }

    while (p < end) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) break;

        size_t current_pos = (size_t)(p - (const unsigned char *)data);
        if (current_pos - last_notified_pos > notify_interval) {
            int pct = (int)(current_pos * 100 / data_size);
            if (pct > 100) pct = 100;
            settings_scan_progress_notify(path, pct);
            last_notified_pos = current_pos;
        }

        if (p + 1 > end) break;

        unsigned int first_byte = p[0];
        unsigned int block_type = first_byte & 0x0F;

        if (block_type == 4) break; 

        unsigned int len_code = first_byte >> 4;
        p++;

        unsigned int block_len;
        if (len_code < 4) {
            int num_bytes = len_code + 1;
            if (p + num_bytes > end) break;
            block_len = read_be(p, num_bytes);
            p += num_bytes;
        } else {
            block_len = len_code - 4;
        }

        if (block_len == 0 || p + block_len > end) {
            p += block_len;
            continue;
        }

        const unsigned char *block_data = p;
        p += block_len;

        if (block_type == 1 || block_type == 7 ||
            block_type == 10 || block_type == 11) {

            size_t pos = 0; /* wide enough that adding a 32-bit length cannot wrap */
            unsigned int hw_len;

            if (block_type == 11) {
                if (pos + 5 > block_len) continue;
                pos = 1;
                hw_len = read_be(block_data + pos, 4);
                pos += 4;
            } else {
                if (pos + 1 > block_len) continue;
                hw_len = block_data[pos++];
            }

            if (pos + hw_len > block_len) continue;
            
            const unsigned char *hw_data = block_data + pos;
            pos += hw_len;

            unsigned int def_len;
            if (block_type == 11) {
                if (pos + 4 > block_len) continue;
                unsigned int alts_num = read_be(block_data + pos, 4);
                pos += 4;
                for (unsigned int j = 0; j < alts_num; j++) {
                    if (pos + 4 > block_len) break;
                    unsigned int alt_len = read_be(block_data + pos, 4);
                    pos += 4 + (size_t)alt_len;
                }
                if (pos + 4 > block_len) continue;
                def_len = read_be(block_data + pos, 4);
                pos += 4;
            } else {
                if (pos + 2 > block_len) continue;
                def_len = read_be(block_data + pos, 2);
                pos += 2;
            }

            if (pos + def_len > block_len) {
                def_len = block_len - pos;
            }

            const unsigned char *def_data = block_data + pos;

            if (hw_len > 0 && def_len > 0) {
                if ((size_t)word_count >= entry_cap) {
                    entry_cap *= 2;
                    entries = realloc(entries, entry_cap * sizeof(TreeEntry));
                }
                
                size_t decoded_hw_len = 0;
                char *hw_utf8 = bgl_decode_string((const char*)hw_data, hw_len, source_charset, &decoded_hw_len);
                if (decoded_hw_len == 0) { g_free(hw_utf8); continue; }

                trim_whitespace(hw_utf8, &decoded_hw_len);

                /* Generate superscript formatted display headword */
                char *display_hw = bgl_postfix_to_superscript(hw_utf8);

                /* Strip BGL $123$ numeric postfixes for the index search key */
                if (decoded_hw_len > 0 && hw_utf8[decoded_hw_len - 1] == '$') {
                    if (decoded_hw_len >= 2) {
                        int x = (int)decoded_hw_len - 2;
                        while (x >= 0) {
                            if (hw_utf8[x] == '$') {
                                hw_utf8[x] = '\0';
                                decoded_hw_len = (size_t)x;
                                trim_whitespace(hw_utf8, &decoded_hw_len);
                                break;
                            } else if (hw_utf8[x] < '0' || hw_utf8[x] > '9') {
                                break;
                            }
                            x--;
                        }
                    }
                } else if (decoded_hw_len >= 13 && g_str_has_suffix(hw_utf8, "</sup>")) {
                    /* Strip explicit <sup>1</sup> literal tags that are embedded directly in the BGL file */
                    int x = (int)decoded_hw_len - 7;
                    while (x >= 5) {
                        if (strncmp(&hw_utf8[x - 5], "<sup>", 5) == 0) {
                            hw_utf8[x - 5] = '\0';
                            decoded_hw_len = (size_t)(x - 5);
                            trim_whitespace(hw_utf8, &decoded_hw_len);
                            break;
                        }
                        x--;
                    }
                }
                
                size_t decoded_def_len = 0;
                char *def_utf8 = format_bgl_definition(def_data, def_len, target_charset, &decoded_def_len);

                /* Apply Hebrew text normalisation if the dictionary is Hebrew */
                if (source_charset && (strcmp(source_charset, "WINDOWS-1255") == 0 || strcmp(source_charset, "CP1255") == 0 || strcmp(source_charset, "ISO-8859-8") == 0)) {
                    fix_heb_string(&def_utf8, &decoded_def_len);
                    fix_heb_article(def_utf8, &decoded_def_len);
                    fix_heb_string(&display_hw, NULL);
                }

                uint64_t hw_off = 0;
                uint64_t def_off = 0;
                dict_cache_builder_add_headword(builder, hw_utf8, decoded_hw_len, &hw_off);
                dict_cache_builder_add_definition(builder, def_utf8, decoded_def_len, &def_off);
                
                entries[word_count].h_off = hw_off;
                entries[word_count].h_len = decoded_hw_len;
                entries[word_count].d_off = def_off;
                entries[word_count].d_len = decoded_def_len;
                word_count++;
                
                g_free(hw_utf8);
                g_free(def_utf8);
                g_free(display_hw);
            }
        }
    }

    if (out_name) *out_name = dict_name;
    else g_free(dict_name);
    
    if (word_count > 0) {
        // Read everything back and sort the array by referencing the file offsets?
        // Wait, flat_index_sort_entries needs `data` mapping!
        // We can just sort entries by reading the data from `out_file`.
        *out_entries = entries;
        dict_cache_builder_flush(builder);
        // Let the caller handle index sorting since it requires memory map of the new file.
    } else {
        g_free(entries);
        *out_entries = NULL;
    }
    
    printf("[BGL] Transcoded %d entries into cache\n", word_count);
    settings_scan_progress_notify(path, 100);
    return (size_t)word_count;
}

/* Decompress the blocks to a temporary file, which is mapped to parse them. */
static gboolean bgl_build_cache(const char *path, gzFile gz, volatile gint *cancel_flag, gint expected) {
    if (!dict_cache_ensure_dir()) return FALSE;
    char *cache_path = dict_cache_path_for(path);
    char *raw_path = dict_cache_temp_path_for(cache_path);
    gboolean ok = FALSE;

    struct stat src_st;
    guint64 src_size = stat(path, &src_st) == 0 ? (guint64)src_st.st_size : 0;
    FILE *raw = dict_cache_prepare_target_path(raw_path, src_size) ? fopen(raw_path, "wb") : NULL;
    if (!raw) goto done;

    unsigned char buf[65536];
    int n;
    guint64 total = 0;
    ok = TRUE;
    while (ok && (n = gzread(gz, buf, sizeof(buf))) > 0) {
        total += (guint64)n;
        if (src_size > 0 && total % (1024 * 1024) == 0) {
            settings_scan_progress_notify(path, (int)MIN(total * 30 / src_size, 30));
        }
        ok = fwrite(buf, 1, (size_t)n, raw) == (size_t)n &&
             (!cancel_flag || g_atomic_int_get(cancel_flag) == expected);
    }
    if (fclose(raw) != 0) ok = FALSE;

    GMappedFile *map = ok ? g_mapped_file_new(raw_path, FALSE, NULL) : NULL;
    ok = FALSE;
    if (!map) goto done;

    DictCacheBuilder *builder = NULL;
    if (g_mapped_file_get_length(map) > 0 &&
        dict_cache_prepare_target_path(cache_path, g_mapped_file_get_length(map))) {
        builder = dict_cache_builder_new(cache_path, 0);
    }
    if (builder) {
        TreeEntry *entries = NULL;
        char *dict_name = NULL;
        settings_scan_progress_notify(path, 35);
        size_t count = transcode_bgl_blocks(g_mapped_file_get_contents(map), g_mapped_file_get_length(map),
                                            builder, &entries, &dict_name, path, cancel_flag, expected);
        ok = count > 0 && (!cancel_flag || g_atomic_int_get(cancel_flag) == expected);
        if (ok) dict_cache_builder_finalize(builder, entries, count);
        dict_cache_builder_free(builder);
        if (ok) ok = dict_hw_index_build_from_cache(path, entries, count, dict_name);
        g_free(entries);
        g_free(dict_name);
    }
    g_mapped_file_unref(map);

done:
    g_unlink(raw_path);
    g_free(raw_path);
    g_free(cache_path);
    return ok;
}

DictMmap* parse_bgl_file(const char *path, volatile gint *cancel_flag, gint expected) {
    if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    unsigned char hdr[6];
    if (fread(hdr, 1, 6, f) < 6) { fclose(f); return NULL; }

    if (hdr[0] != 0x12 || hdr[1] != 0x34 || hdr[2] != 0x00 ||
        (hdr[3] != 0x01 && hdr[3] != 0x02)) {
        fprintf(stderr, "[BGL] Invalid signature in %s\n", path);
        fclose(f);
        return NULL;
    }

    int gz_offset = (hdr[4] << 8) | hdr[5];
    if (gz_offset < 6) { fclose(f); return NULL; }

    fseek(f, gz_offset, SEEK_SET);
    int fd_dup = dup(fileno(f));
    lseek(fd_dup, gz_offset, SEEK_SET);
    fclose(f);

    gzFile gz = gzdopen(fd_dup, "rb");
    if (!gz) { close(fd_dup); return NULL; }

    DictMmap *dict = dict_mmap_open_cached(path);
    if (!dict) {
        printf("[BGL] Transcoding and building UTF-8 cache from source: %s\n", path);
        if (bgl_build_cache(path, gz, cancel_flag, expected)) dict = dict_mmap_open_cached(path);
    }
    gzclose(gz);
    if (dict) dict->resource_dir = find_bgl_resource_dir(path);
    return dict;
}
