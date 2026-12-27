/* dict-ifo.c — StarDict .ifo + .idx(.gz) + .dict(.dz) parser
 *
 * This keeps article bytes structured in the on-disk cache instead of
 * flattening entries into line-based text. That preserves multiline content,
 * typed resources, and HTML articles more faithfully.
 */

#include "dict-mmap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>
#include <utime.h>
#include <fcntl.h>
#include <glib.h>
#include <ctype.h>
#include "dict-cache.h"
#include "dict-cache-builder.h"
#include "settings.h"
#include "dictzip.h"

/* IFO uses multi-source cache validation since it has .ifo + .idx + .dict */

static gboolean is_cache_valid_for_sources(const char *cache_path, const char **sources, size_t source_count) {
    struct stat cache_st;
    if (stat(cache_path, &cache_st) != 0) {
        return FALSE;
    }

    for (size_t i = 0; i < source_count; i++) {
        struct stat src_st;
        if (stat(sources[i], &src_st) != 0 || cache_st.st_mtime < src_st.st_mtime) {
            return FALSE;
        }
    }

    return TRUE;
}

/* sync_cache_mtime: Use dict_cache_sync_mtime from dict-cache.h instead */


static uint32_t read_u32be(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t read_u64be(const unsigned char *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8) | p[7];
}

static gboolean ends_with_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), xl = strlen(suffix);
    if (sl < xl) return FALSE;
    return strcasecmp(s + sl - xl, suffix) == 0;
}

static char *find_existing_sibling(const char *base_path, const char * const *suffixes, size_t count) {
    for (size_t i = 0; i < count; i++) {
        char *candidate = g_strconcat(base_path, suffixes[i], NULL);
        if (g_file_test(candidate, G_FILE_TEST_EXISTS)) {
            return candidate;
        }
        g_free(candidate);
    }

    return NULL;
}

static char *find_stardict_resource_dir(const char *ifo_path) {
    size_t base_len = strlen(ifo_path) - 4;
    char *base = g_strndup(ifo_path, base_len);
    const char *suffixes[] = { ".files", ".dict.files", ".ifo.files" };
    char *result = find_existing_sibling(base, suffixes, G_N_ELEMENTS(suffixes));
    g_free(base);
    return result;
}

static gboolean load_file_bytes_plain(const char *path, unsigned char **data_out, size_t *size_out) {
    gboolean ok = FALSE;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return FALSE;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return FALSE;
    }

    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return FALSE;
    }

    unsigned char *data = g_malloc(size > 0 ? (size_t)size : 1);
    if (size > 0 && fread(data, 1, (size_t)size, f) != (size_t)size) {
        g_free(data);
        fclose(f);
        return FALSE;
    }

    *data_out = data;
    *size_out = (size_t)size;
    ok = TRUE;
    fclose(f);
    return ok;
}

static gboolean load_file_bytes_gzip(const char *path, unsigned char **data_out, size_t *size_out) {
    gzFile gz = gzopen(path, "rb");
    if (!gz) {
        return FALSE;
    }

    struct stat st;
    int64_t total_src = (stat(path, &st) == 0) ? st.st_size : 1;
    int64_t total_transferred = 0;

    size_t cap = 1024 * 1024;
    size_t len = 0;
    unsigned char *data = g_malloc(cap);
    unsigned char buf[65536];

    for (;;) {
        int n = gzread(gz, buf, sizeof(buf));
        total_transferred += n;
        if (total_src > 0 && n > 0 && (total_transferred % (1024 * 1024)) == 0) {
            /* Heuristic: we report some progress for loading. 
             * Since there are multiple files, we take only a small slice. */
            settings_scan_progress_notify(path, (int)(total_transferred * 15 / total_src));
        }
        if (n < 0) {
            g_free(data);
            gzclose(gz);
            return FALSE;
        }
        if (n == 0) {
            break;
        }

        if (len + (size_t)n > cap) {
            while (len + (size_t)n > cap) {
                cap *= 2;
            }
            data = g_realloc(data, cap);
        }

        memcpy(data + len, buf, (size_t)n);
        len += (size_t)n;
    }

    gzclose(gz);
    *data_out = data;
    *size_out = len;
    return TRUE;
}

static gboolean load_file_bytes_auto(const char *path, unsigned char **data_out, size_t *size_out) {
    if (ends_with_ci(path, ".gz") || ends_with_ci(path, ".dz")) {
        return load_file_bytes_gzip(path, data_out, size_out);
    }
    return load_file_bytes_plain(path, data_out, size_out);
}

static void append_html_escaped_text(GString *out, const char *data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        switch (data[i]) {
            case '&':
                g_string_append(out, "&amp;");
                break;
            case '<':
                g_string_append(out, "&lt;");
                break;
            case '>':
                g_string_append(out, "&gt;");
                break;
            case '"':
                g_string_append(out, "&quot;");
                break;
            case '\n':
                g_string_append(out, "<br/>");
                break;
            case '\r':
                break;
            default:
                g_string_append_c(out, data[i]);
                break;
        }
    }
}

/* WordNet data ('n') is a small XML vocabulary: <type>, <wordgroup>, <word>
 * and <gloss>. Text inside it is already escaped. */
static void append_wordnet_html(GString *out, const char *data, size_t size) {
    static const struct { const char *tag, *html; } map[] = {
        { "</word><word>", ", " },
        { "<type>", "<i>" },      { "</type>", "</i> " },
        { "<wordgroup>", "<b>" }, { "</wordgroup>", "</b>" },
        { "<word>", "" },         { "</word>", "" },
        { "<gloss>", "<div>" },   { "</gloss>", "</div>" },
    };
    for (size_t i = 0; i < size; ) {
        size_t skip = 0;
        if (data[i] == '<') {
            for (size_t k = 0; k < G_N_ELEMENTS(map); k++) {
                size_t len = strlen(map[k].tag);
                if (len <= size - i && memcmp(data + i, map[k].tag, len) == 0) {
                    g_string_append(out, map[k].html);
                    skip = len;
                    break;
                }
            }
        }
        if (skip == 0) {
            g_string_append_c(out, data[i]);
            skip = 1;
        }
        i += skip;
    }
}

static void append_stardict_resource_html(GString *article, char type, const char *data, size_t size) {
    while (size > 0 && data[size - 1] == '\0') {
        size--;
    }

    switch (type) {
        case 'h':
        case 'g':
        case 'x':
            g_string_append_len(article, data, size);
            break;
        case 'm':
        case 'l':
        case 't':
        case 'y':
        case 'w':
            append_html_escaped_text(article, data, size);
            break;
        case 'n':
            append_wordnet_html(article, data, size);
            break;
        default:
            if (isupper((unsigned char)type)) {
                break; /* embedded sound or picture data, not text */
            }
            append_html_escaped_text(article, data, size);
            break;
    }
}

static gboolean append_stardict_article(GString *article,
                                        const unsigned char *data,
                                        size_t size,
                                        const char *sametypesequence) {
    const unsigned char *ptr = data;
    size_t remaining = size;

    if (sametypesequence && *sametypesequence) {
        size_t seq_len = strlen(sametypesequence);

        for (size_t i = 0; i < seq_len && remaining > 0; i++) {
            char type = sametypesequence[i];
            gboolean last = (i + 1 == seq_len);

            if (islower((unsigned char)type)) {
                size_t entry_size = 0;
                if (last) {
                    entry_size = remaining;
                } else {
                    while (entry_size < remaining && ptr[entry_size] != '\0') {
                        entry_size++;
                    }
                    if (entry_size == remaining) {
                        return FALSE;
                    }
                }

                append_stardict_resource_html(article, type, (const char *)ptr, entry_size);
                ptr += entry_size;
                remaining -= entry_size;

                if (!last && remaining > 0) {
                    ptr++;
                    remaining--;
                }
            } else if (isupper((unsigned char)type)) {
                size_t entry_size = 0;
                if (last) {
                    entry_size = remaining;
                } else {
                    if (remaining < 4) {
                        return FALSE;
                    }
                    entry_size = read_u32be(ptr);
                    ptr += 4;
                    remaining -= 4;
                    if (entry_size > remaining) {
                        return FALSE;
                    }
                }

                append_stardict_resource_html(article, type, (const char *)ptr, entry_size);
                ptr += entry_size;
                remaining -= entry_size;
            } else {
                return FALSE;
            }
        }

        return TRUE;
    }

    while (remaining > 0) {
        char type = (char)*ptr++;
        remaining--;

        if (islower((unsigned char)type)) {
            size_t entry_size = 0;
            while (entry_size < remaining && ptr[entry_size] != '\0') {
                entry_size++;
            }
            if (entry_size == remaining) {
                return FALSE;
            }

            append_stardict_resource_html(article, type, (const char *)ptr, entry_size);
            ptr += entry_size + 1;
            remaining -= entry_size + 1;
        } else if (isupper((unsigned char)type)) {
            if (remaining < 4) {
                return FALSE;
            }

            uint32_t entry_size = read_u32be(ptr);
            ptr += 4;
            remaining -= 4;
            if (entry_size > remaining) {
                return FALSE;
            }

            append_stardict_resource_html(article, type, (const char *)ptr, entry_size);
            ptr += entry_size;
            remaining -= entry_size;
        } else {
            return FALSE;
        }
    }

    return TRUE;
}

char* stardict_transcode_article(const char *raw_data, size_t size, const char *sametypesequence) {
    if (!raw_data || size == 0) return NULL;
    GString *article = g_string_new("");
    if (!append_stardict_article(article, (const unsigned char*)raw_data, size, sametypesequence)) {
        g_string_assign(article, "");
        append_html_escaped_text(article, raw_data, size);
    }
    return g_string_free(article, FALSE);
}

static int parse_ifo_metadata(const char *ifo_path,
                              uint32_t *wordcount,
                              uint32_t *idxfilesize,
                              int *idxoffsetbits,
                              char *sametypesequence,
                              size_t sts_len,
                              char **bookname) {
    FILE *f = fopen(ifo_path, "r");
    if (!f) return -1;

    char line[1024];
    *wordcount = 0;
    *idxfilesize = 0;
    *idxoffsetbits = 32;
    sametypesequence[0] = '\0';
    if (bookname) *bookname = NULL;

    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return -1;
    }
    if (strncmp(line, "StarDict's dict ifo file", 24) != 0) {
        fclose(f);
        return -1;
    }

    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        nl = strchr(line, '\r');
        if (nl) *nl = '\0';

        if (strncmp(line, "wordcount=", 10) == 0) {
            *wordcount = (uint32_t)g_ascii_strtoull(line + 10, NULL, 10);
        } else if (strncmp(line, "idxfilesize=", 12) == 0) {
            *idxfilesize = (uint32_t)g_ascii_strtoull(line + 12, NULL, 10);
        } else if (strncmp(line, "sametypesequence=", 17) == 0) {
            g_strlcpy(sametypesequence, line + 17, sts_len);
        } else if (strncmp(line, "bookname=", 9) == 0 && bookname) {
            g_free(*bookname);
            *bookname = g_strdup(line + 9);
        } else if (strncmp(line, "idxoffsetbits=", 14) == 0) {
            *idxoffsetbits = atoi(line + 14);
        }
    }

    fclose(f);
    return 0;
}

/* Layout of the numbers following each headword in the .idx file. The offset is
 * 32 or 64 bits as declared by idxoffsetbits, but some dictionaries declare it
 * wrongly, and some (GCIDE) use 64-bit sizes too. */
typedef struct {
    int offset_size;
    int size_size;
} IdxLayout;

/* Some of those 64-bit files store a 32-bit value in the first half of the slot. */
static uint64_t read_idx_number(const unsigned char *p, int size, uint64_t limit) {
    if (size == 4) return read_u32be(p);
    uint32_t high = read_u32be(p), low = read_u32be(p + 4);
    if (high > 0 && low == 0 && high <= limit) return high;
    return read_u64be(p);
}

/* Read the next .idx record at *pos. FALSE at the end or on a truncated record. */
static gboolean read_idx_record(const unsigned char **pos, const unsigned char *end,
                                IdxLayout layout, uint64_t dict_len,
                                const char **word, size_t *word_len,
                                uint64_t *offset, uint64_t *size) {
    const unsigned char *p = *pos;
    const unsigned char *nul = memchr(p, '\0', end - p);
    if (!nul || end - (nul + 1) < layout.offset_size + layout.size_size) return FALSE;

    *word = (const char *)p;
    *word_len = nul - p;
    p = nul + 1;
    *offset = read_idx_number(p, layout.offset_size, dict_len);
    *size = read_idx_number(p + layout.offset_size, layout.size_size, dict_len);
    *pos = p + layout.offset_size + layout.size_size;
    return TRUE;
}

static IdxLayout detect_idx_layout(const unsigned char *idx, size_t idx_size, uint64_t dict_len,
                                   uint32_t wordcount, int declared_offset_bits) {
    /* The declared layout comes first, so it wins ties. */
    IdxLayout candidates[] = { { 4, 4 }, { 8, 4 }, { 8, 8 } };
    if (declared_offset_bits == 64) {
        candidates[0] = (IdxLayout){ 8, 4 };
        candidates[1] = (IdxLayout){ 4, 4 };
    }

    IdxLayout best = candidates[0];
    double best_score = -1;
    for (size_t c = 0; c < G_N_ELEMENTS(candidates); c++) {
        const unsigned char *p = idx, *end = idx + idx_size;
        const char *word;
        size_t word_len;
        uint64_t offset, size;
        size_t total = 0, in_range = 0;
        while (p < end && read_idx_record(&p, end, candidates[c], dict_len,
                                          &word, &word_len, &offset, &size)) {
            total++;
            if (word_len > 0 && offset <= dict_len && size <= dict_len - offset) in_range++;
        }

        double score = total ? (double)in_range / total : 0;
        if (p == end) score += 1;
        if (total == wordcount) score += 1;
        if (score > best_score) {
            best_score = score;
            best = candidates[c];
        }
    }
    return best;
}

typedef struct {
    uint64_t offset;
    uint32_t size;
} IdxArticle;

/* Add the .idx headwords, then the .syn ones, which name an .idx record by number. */
static size_t build_stardict_index(DictHwBuilder *hw,
                                   const unsigned char *idx, size_t idx_size,
                                   const unsigned char *syn, size_t syn_size,
                                   uint64_t dict_len, IdxLayout layout,
                                   const char *path, volatile gint *cancel_flag, gint expected) {
    GArray *articles = g_array_new(FALSE, FALSE, sizeof(IdxArticle));
    const unsigned char *p = idx, *end = idx + idx_size;
    const char *word;
    size_t word_len, added = 0;
    uint64_t offset, size;
    size_t next_notify = idx_size / 20;

    while (p < end && read_idx_record(&p, end, layout, dict_len, &word, &word_len, &offset, &size)) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) break;
        if ((size_t)(p - idx) > next_notify) {
            settings_scan_progress_notify(path, 30 + (int)((p - idx) * 60 / idx_size));
            next_notify += idx_size / 20 + 1;
        }

        IdxArticle article = { 0, 0 }; /* kept even if unusable, so .syn numbers match */
        if (offset <= dict_len && size <= dict_len - offset && size <= UINT32_MAX) {
            article.offset = offset;
            article.size = (uint32_t)size;
        }
        g_array_append_val(articles, article);
        if (article.size > 0 && word_len > 0) {
            dict_hw_builder_add(hw, word, word_len, article.offset, article.size);
            added++;
        }
    }

    p = syn;
    end = syn + syn_size;
    while (p < end) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) break;
        const unsigned char *nul = memchr(p, '\0', end - p);
        if (!nul || end - (nul + 1) < 4) break;
        uint32_t target = read_u32be(nul + 1);
        if (nul > p && target < articles->len) {
            IdxArticle article = g_array_index(articles, IdxArticle, target);
            if (article.size > 0) {
                dict_hw_builder_add(hw, (const char *)p, nul - p, article.offset, article.size);
                added++;
            }
        }
        p = nul + 1 + 4;
    }

    g_array_free(articles, TRUE);
    return added;
}

static DictMmap *open_indexed_stardict(const char *hw_path) {
    FlatIndex *index = flat_index_open(hw_path);
    if (!index) return NULL;
    if (index->count == 0 || !flat_index_validate(index)) {
        flat_index_close(index);
        return NULL;
    }

    DictMmap *dict = g_new0(DictMmap, 1);
    dict->fd = -1;
    dict->index = index;
    /* Without a sametypesequence every article carries its own type markers. */
    const char *sts = flat_index_get_metadata(index, "sametypesequence");
    dict->stardict_sts = g_strdup(sts ? sts : "");
    return dict;
}

DictMmap* parse_stardict(const char *ifo_path, volatile gint *cancel_flag, gint expected) {
    if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) return NULL;
    fprintf(stderr, "[IFO] Loading StarDict: %s\n", ifo_path);

    uint32_t wordcount = 0;
    uint32_t idxfilesize = 0;
    int idxoffsetbits = 32;
    char sametypesequence[32];
    char *bookname = NULL;

    if (parse_ifo_metadata(ifo_path, &wordcount, &idxfilesize, &idxoffsetbits,
                           sametypesequence, sizeof(sametypesequence), &bookname) != 0) {
        fprintf(stderr, "[IFO] Failed to parse .ifo: %s\n", ifo_path);
        g_free(bookname);
        return NULL;
    }

    char *base = g_strndup(ifo_path, strlen(ifo_path) - 4);
    const char *idx_suffixes[] = { ".idx", ".idx.gz", ".idx.dz", ".IDX", ".IDX.GZ", ".IDX.DZ" };
    const char *dict_suffixes[] = { ".dict.dz", ".dict", ".DICT.DZ", ".DICT" };
    const char *syn_suffixes[] = { ".syn", ".syn.gz", ".syn.dz", ".SYN", ".SYN.GZ", ".SYN.DZ" };
    char *idx_path = find_existing_sibling(base, idx_suffixes, G_N_ELEMENTS(idx_suffixes));
    char *dict_path = find_existing_sibling(base, dict_suffixes, G_N_ELEMENTS(dict_suffixes));
    char *syn_path = find_existing_sibling(base, syn_suffixes, G_N_ELEMENTS(syn_suffixes));
    g_free(base);

    char *hw_path = NULL;
    DictMmap *dict = NULL;
    unsigned char *idx_data = NULL, *syn_data = NULL;
    size_t idx_size = 0, syn_size = 0;

    if (!idx_path || !dict_path) {
        fprintf(stderr, "[IFO] Missing companion files for %s\n", ifo_path);
        goto done;
    }

    dict_cache_ensure_dir();
    hw_path = dict_hw_index_path_for(ifo_path);
    const char *sources[] = { ifo_path, idx_path, dict_path, syn_path };
    size_t n_sources = syn_path ? 4 : 3;
    if (is_cache_valid_for_sources(hw_path, sources, n_sources)) {
        dict = open_indexed_stardict(hw_path);
    }

    if (!dict) {
        if (!load_file_bytes_auto(idx_path, &idx_data, &idx_size)) {
            fprintf(stderr, "[IFO] Failed reading .idx for %s\n", ifo_path);
            goto done;
        }
        if (syn_path && !load_file_bytes_auto(syn_path, &syn_data, &syn_size)) {
            fprintf(stderr, "[IFO] Ignoring unreadable %s\n", syn_path);
            syn_data = NULL;
            syn_size = 0;
        }

        /* Articles stay in the .dict file; only its length is needed here. */
        DictMmap source = { 0 };
        if (!dict_mmap_open_source(&source, dict_path)) {
            fprintf(stderr, "[IFO] Failed to load .dict for %s\n", ifo_path);
            goto done;
        }
        uint64_t dict_len = source.source_mmap ? source.source_size
                                               : dictzip_get_capacity(source.source_dz);
        if (source.source_mmap) munmap((void *)source.source_mmap, source.source_size);
        if (source.source_dz) dictzip_close(source.source_dz);

        settings_scan_progress_notify(ifo_path, 30);
        DictHwBuilder *hw = dict_cache_prepare_target_path(hw_path, (guint64)idx_size + syn_size)
            ? dict_hw_builder_new(hw_path) : NULL;
        if (!hw) goto done;

        IdxLayout layout = detect_idx_layout(idx_data, idx_size, dict_len, wordcount, idxoffsetbits);
        size_t added = build_stardict_index(hw, idx_data, idx_size, syn_data, syn_size, dict_len,
                                            layout, ifo_path, cancel_flag, expected);
        gboolean cancelled = cancel_flag && g_atomic_int_get(cancel_flag) != expected;
        if (cancelled || added == 0) {
            dict_hw_builder_free(hw);
            goto done;
        }

        dict_hw_builder_set_metadata(hw, "source_path", ifo_path);
        dict_hw_builder_set_metadata(hw, "sametypesequence", sametypesequence);
        if (!dict_hw_builder_finalize(hw)) goto done;
        dict_cache_sync_mtime(hw_path, sources, (int)n_sources);
        dict = open_indexed_stardict(hw_path);
        settings_scan_progress_notify(ifo_path, 100);
    }

    if (dict) {
        dict_mmap_open_source(dict, dict_path);
        dict->name = g_steal_pointer(&bookname);
        dict->resource_dir = find_stardict_resource_dir(ifo_path);
    }

done:
    g_free(idx_data);
    g_free(syn_data);
    g_free(bookname);
    g_free(hw_path);
    g_free(idx_path);
    g_free(dict_path);
    g_free(syn_path);
    return dict;
}
