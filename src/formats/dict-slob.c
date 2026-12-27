#include "dict-mmap.h"
#include "dict-cache.h"
#include "flat-index.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <zlib.h>
#include <zstd.h>
#include <zstd_errors.h>
#include <lzma.h>
#include <bzlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <utime.h>
#include <errno.h>
#include "settings.h"
#include "dict-cache-builder.h"
#include "dict-chunked.h"

#define SLOB_MAGIC "\x21\x2d\x31\x53\x4c\x4f\x42\x1f"

typedef enum {
    SLOB_COMP_NONE,
    SLOB_COMP_ZLIB,
    SLOB_COMP_BZ2,
    SLOB_COMP_LZMA2,
    SLOB_COMP_ZSTD,
    SLOB_COMP_UNKNOWN
} SlobCompression;

typedef struct {
    SlobCompression compression;
    char *title;
    uint32_t refs_count;
    const unsigned char *refs;      /* refs_count offsets relative to refs_data */
    const unsigned char *refs_data;
    uint32_t items_count;
    const unsigned char *items;     /* items_count offsets relative to items_data */
    const unsigned char *items_data;
    const unsigned char *end;
} SlobHeader;

/* Endianness helpers (SLOB is Big Endian) */
static uint16_t read_u16be(const unsigned char *p) {
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t read_u32be(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | 
           ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t read_u64be(const unsigned char *p) {
    return ((uint64_t)read_u32be(p) << 32) | read_u32be(p + 4);
}

static char* read_slob_text(const unsigned char **p, const unsigned char *end) {
    if (end - *p < 2) return NULL;
    uint16_t len = read_u16be(*p);
    *p += 2;
    if (end - *p < len) return NULL;
    char *s = g_strndup((const char*)*p, len);
    *p += len;
    return s;
}

static char* read_slob_tinytext(const unsigned char **p, const unsigned char *end) {
    if (end - *p < 1) return NULL;
    uint8_t len = **p;
    *p += 1;
    if (end - *p < len) return NULL;
    char *s = g_strndup((const char*)*p, len);
    *p += len;
    return s;
}

static unsigned char* slob_decompress(SlobCompression comp, const unsigned char *src, size_t src_len, size_t *out_len) {
    if (comp == SLOB_COMP_NONE) {
        unsigned char *dst = g_malloc(src_len);
        memcpy(dst, src, src_len);
        *out_len = src_len;
        return dst;
    }
    if (comp == SLOB_COMP_ZLIB) {
        size_t cap = src_len * 5 + 1024;
        unsigned char *dst = g_malloc(cap);
        z_stream zs = {0};
        zs.next_in = (unsigned char *)src; zs.avail_in = src_len;
        zs.next_out = dst; zs.avail_out = cap;
        if (inflateInit(&zs) != Z_OK) { g_free(dst); return NULL; }
        int ret;
        while ((ret = inflate(&zs, Z_FINISH)) == Z_BUF_ERROR && zs.avail_out == 0) {
            cap *= 2;
            dst = g_realloc(dst, cap);
            zs.next_out = dst + zs.total_out;
            zs.avail_out = cap - zs.total_out;
        }
        inflateEnd(&zs);
        if (ret != Z_STREAM_END && ret != Z_OK) { g_free(dst); return NULL; }
        *out_len = zs.total_out;
        return dst;
    }
    if (comp == SLOB_COMP_ZSTD) {
        size_t dSize = ZSTD_getFrameContentSize(src, src_len);
        if (dSize == ZSTD_CONTENTSIZE_ERROR || dSize == ZSTD_CONTENTSIZE_UNKNOWN) dSize = src_len * 5 + 1024;
        unsigned char *dst = g_try_malloc(dSize); /* size taken from the file */
        if (!dst) return NULL;
        size_t actual = ZSTD_decompress(dst, dSize, src, src_len);
        while (ZSTD_isError(actual) && ZSTD_getErrorCode(actual) == ZSTD_error_dstSize_tooSmall) {
            dSize *= 2;
            dst = g_realloc(dst, dSize);
            actual = ZSTD_decompress(dst, dSize, src, src_len);
        }
        if (ZSTD_isError(actual)) { g_free(dst); return NULL; }
        *out_len = actual;
        return dst;
    }
    if (comp == SLOB_COMP_LZMA2) {
        size_t cap = src_len * 20 + 1024;
        unsigned char *dst = g_malloc(cap);
        lzma_options_lzma opt;
        lzma_lzma_preset(&opt, LZMA_PRESET_DEFAULT);
        lzma_filter filters[2] = {
            { .id = LZMA_FILTER_LZMA2, .options = &opt },
            { .id = LZMA_VLI_UNKNOWN, .options = NULL }
        };
        lzma_stream strm = LZMA_STREAM_INIT;
        lzma_ret ret = lzma_raw_decoder(&strm, filters);
        if (ret != LZMA_OK) { g_free(dst); return NULL; }
        
        strm.next_in = src;
        strm.avail_in = src_len;
        strm.next_out = dst;
        strm.avail_out = cap;
        
        ret = lzma_code(&strm, LZMA_FINISH);
        while ((ret == LZMA_OK || ret == LZMA_BUF_ERROR) && strm.avail_out == 0) {
            cap *= 2;
            dst = g_realloc(dst, cap);
            strm.next_out = dst + strm.total_out;
            strm.avail_out = cap - strm.total_out;
            ret = lzma_code(&strm, LZMA_FINISH);
        }
        lzma_end(&strm);
        
        if (ret != LZMA_STREAM_END && ret != LZMA_OK) { g_free(dst); return NULL; }
        *out_len = strm.total_out;
        return dst;
    }
    if (comp == SLOB_COMP_BZ2) {
        unsigned int cap = (unsigned int)src_len * 5 + 1024;
        unsigned char *dst = g_malloc(cap);
        int ret = BZ2_bzBuffToBuffDecompress((char*)dst, &cap, (char*)src, (unsigned int)src_len, 0, 0);
        while (ret == BZ_OUTBUFF_FULL && cap < (1u << 30)) {
            cap *= 4;
            dst = g_realloc(dst, cap);
            ret = BZ2_bzBuffToBuffDecompress((char*)dst, &cap, (char*)src, (unsigned int)src_len, 0, 0);
        }
        if (ret != BZ_OK) { g_free(dst); return NULL; }
        *out_len = cap;
        return dst;
    }
    return NULL;
}

typedef struct {
    DictMmap *dm;
} SlobResourceBackend;

static char* slob_res_get(ResourceReader *reader, const char *name) {
    SlobResourceBackend *backend = resource_reader_get_backend(reader);
    if (!backend || !backend->dm || !backend->dm->index) return NULL;

    const char *extract_dir = resource_reader_get_dir(reader);
    if (!extract_dir) return NULL;

    char *dest_path = g_build_filename(extract_dir, name, NULL);
    if (g_file_test(dest_path, G_FILE_TEST_EXISTS)) {
        return dest_path;
    }

    size_t pos = flat_index_search(backend->dm->index, name);
    if (pos != (size_t)-1) {
        const TreeEntry *entry = flat_index_get(backend->dm->index, pos);
        if (!entry) { g_free(dest_path); return NULL; }
        size_t len = 0;
        char *to_free = NULL;
        const char *data = NULL;
        
        if (backend->dm->chunk_reader) {
            char *chunk_data = dict_chunk_reader_get_definition(backend->dm->chunk_reader, entry->d_off, entry->d_len);
            if (chunk_data) {
                data = chunk_data;
                len = entry->d_len;
                to_free = chunk_data;
            }
        } else {
            if (entry->d_off + entry->d_len <= backend->dm->size) {
                data = backend->dm->data + entry->d_off;
                len = entry->d_len;
            }
        }
        
        if (data && len > 0) {
            dict_cache_prepare_target_path(dest_path, len);
            FILE *f = fopen(dest_path, "wb");
            if (f) {
                fwrite(data, 1, len, f);
                fclose(f);
                g_free(to_free);
                return dest_path;
            }
        }
        g_free(to_free);
    }
    
    g_free(dest_path);
    return NULL;
}

static gboolean slob_res_has(ResourceReader *reader, const char *name) {
    SlobResourceBackend *backend = resource_reader_get_backend(reader);
    if (!backend || !backend->dm || !backend->dm->index) return FALSE;

    return flat_index_search(backend->dm->index, name) != (size_t)-1;
}

static void slob_res_close(ResourceReader *reader) {
    SlobResourceBackend *backend = resource_reader_get_backend(reader);
    g_free(backend);
}

/* Parse the header and locate the tables. FALSE if the file is not a slob or is
 * truncated; hdr->title must be freed either way. */
static gboolean slob_read_header(const unsigned char *map, size_t size, SlobHeader *hdr) {
    const unsigned char *p = map, *end = map + size;
    hdr->end = end;
    if (size < 8 + 16 || memcmp(p, SLOB_MAGIC, 8) != 0) return FALSE;
    p += 8 + 16; /* magic, UUID */

    char *encoding = read_slob_tinytext(&p, end);
    char *compr = read_slob_tinytext(&p, end);
    gboolean ok = encoding && compr;
    if (ok) {
        if (!*compr || g_ascii_strcasecmp(compr, "none") == 0) hdr->compression = SLOB_COMP_NONE;
        else if (g_ascii_strcasecmp(compr, "zlib") == 0) hdr->compression = SLOB_COMP_ZLIB;
        else if (g_ascii_strcasecmp(compr, "bz2") == 0) hdr->compression = SLOB_COMP_BZ2;
        else if (g_ascii_strcasecmp(compr, "lzma2") == 0) hdr->compression = SLOB_COMP_LZMA2;
        else if (g_ascii_strcasecmp(compr, "zstd") == 0) hdr->compression = SLOB_COMP_ZSTD;
        else hdr->compression = SLOB_COMP_UNKNOWN;
    }
    g_free(encoding);
    g_free(compr);
    if (!ok || p >= end) return FALSE;

    for (int tags = *p++; tags > 0; tags--) {
        char *key = read_slob_tinytext(&p, end);
        char *val = read_slob_tinytext(&p, end);
        if (key && val && !hdr->title &&
            (g_ascii_strcasecmp(key, "label") == 0 || g_ascii_strcasecmp(key, "title") == 0)) {
            hdr->title = g_steal_pointer(&val);
        }
        ok = key != NULL;
        g_free(key);
        g_free(val);
        if (!ok) return FALSE;
    }

    if (p >= end) return FALSE;
    for (int types = *p++; types > 0; types--) {
        char *type = read_slob_text(&p, end);
        if (!type) return FALSE;
        g_free(type);
    }

    if (end - p < 4 + 8 + 8 + 4) return FALSE;
    uint64_t store_offset = read_u64be(p + 4); /* after the blob count */
    hdr->refs_count = read_u32be(p + 4 + 8 + 8);
    hdr->refs = p + 4 + 8 + 8 + 4;
    if ((uint64_t)(end - hdr->refs) < (uint64_t)hdr->refs_count * 8) return FALSE;
    hdr->refs_data = hdr->refs + (uint64_t)hdr->refs_count * 8;

    if (size < 4 || store_offset > size - 4) return FALSE;
    hdr->items_count = read_u32be(map + store_offset);
    hdr->items = map + store_offset + 4;
    if ((uint64_t)(end - hdr->items) < (uint64_t)hdr->items_count * 8) return FALSE;
    hdr->items_data = hdr->items + (uint64_t)hdr->items_count * 8;
    return TRUE;
}

/* Decompress one store item. NULL if it lies outside the file or is damaged. */
static unsigned char *slob_read_item(const SlobHeader *hdr, uint32_t item, uint32_t *bins, size_t *len) {
    uint64_t offset = read_u64be(hdr->items + (uint64_t)item * 8);
    uint64_t avail = hdr->end - hdr->items_data;
    if (offset > avail || avail - offset < 4) return NULL;
    const unsigned char *p = hdr->items_data + offset;
    avail -= offset;

    *bins = read_u32be(p);
    if (avail < 4 + (uint64_t)*bins + 4) return NULL; /* one content type id per bin */
    p += 4 + (uint64_t)*bins;
    avail -= 4 + (uint64_t)*bins + 4;
    uint32_t comp_size = read_u32be(p);
    if (comp_size > avail) return NULL;

    unsigned char *data = slob_decompress(hdr->compression, p + 4, comp_size, len);
    if (data && *len < (uint64_t)*bins * 4) g_clear_pointer(&data, g_free);
    return data;
}

typedef struct {
    uint32_t item;
    uint16_t bin;
    uint64_t h_off;
    uint32_t h_len;
} SlobRef;

static int compare_slob_refs(const void *a, const void *b) {
    const SlobRef *x = a, *y = b;
    if (x->item != y->item) return x->item < y->item ? -1 : 1;
    if (x->bin != y->bin) return x->bin < y->bin ? -1 : 1;
    return x->h_off < y->h_off ? -1 : x->h_off > y->h_off;
}

static gboolean slob_build_cache(const char *path, const SlobHeader *hdr, guint64 file_size,
                                 volatile gint *cancel_flag, gint expected) {
    char *cache_path = dict_cache_path_for(path);
    DictCacheBuilder *builder = dict_cache_prepare_target_path(cache_path, file_size)
        ? dict_cache_builder_new(cache_path, hdr->refs_count) : NULL;
    g_free(cache_path);
    if (!builder) return FALSE;

    gboolean cancelled = FALSE;
    SlobRef *refs = g_new(SlobRef, hdr->refs_count);
    size_t n_refs = 0;
    for (uint32_t i = 0; i < hdr->refs_count; i++) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) { cancelled = TRUE; break; }
        if (i % 500 == 0) settings_scan_progress_notify(path, (int)((uint64_t)i * 20 / hdr->refs_count));

        uint64_t offset = read_u64be(hdr->refs + (uint64_t)i * 8);
        if (offset > (uint64_t)(hdr->end - hdr->refs_data)) continue;
        const unsigned char *p = hdr->refs_data + offset;
        char *key = read_slob_text(&p, hdr->end);
        if (key && *key && hdr->end - p >= 4 + 2) {
            SlobRef *ref = &refs[n_refs++];
            ref->item = read_u32be(p);
            ref->bin = read_u16be(p + 4);
            ref->h_len = (uint32_t)strlen(key);
            dict_cache_builder_add_headword(builder, key, ref->h_len, &ref->h_off);
        }
        g_free(key);
    }

    /* Visit each item once, and store a text shared by several headwords once. */
    qsort(refs, n_refs, sizeof(SlobRef), compare_slob_refs);
    TreeEntry *entries = g_new(TreeEntry, n_refs);
    size_t n_entries = 0;
    unsigned char *item = NULL;
    uint32_t bins = 0;
    size_t item_len = 0;
    uint64_t def_off = 0;
    uint32_t def_len = 0;
    for (size_t i = 0; i < n_refs && !cancelled; i++) {
        gboolean new_item = i == 0 || refs[i].item != refs[i - 1].item;
        if (new_item) {
            if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) { cancelled = TRUE; break; }
            settings_scan_progress_notify(path, 20 + (int)((uint64_t)i * 70 / n_refs));
            g_clear_pointer(&item, g_free);
            if (refs[i].item < hdr->items_count) item = slob_read_item(hdr, refs[i].item, &bins, &item_len);
        }
        if (new_item || refs[i].bin != refs[i - 1].bin) {
            def_len = 0;
            if (item && refs[i].bin < bins) {
                uint64_t start = (uint64_t)bins * 4 + read_u32be(item + (size_t)refs[i].bin * 4);
                if (start + 4 <= item_len) {
                    uint32_t len = read_u32be(item + start);
                    if (len <= item_len - start - 4) {
                        def_len = len;
                        dict_cache_builder_add_definition(builder, (const char *)item + start + 4, len, &def_off);
                    }
                }
            }
        }
        if (def_len == 0) continue;
        entries[n_entries].h_off = refs[i].h_off;
        entries[n_entries].h_len = refs[i].h_len;
        entries[n_entries].d_off = def_off;
        entries[n_entries].d_len = def_len;
        n_entries++;
    }
    g_free(item);
    g_free(refs);

    gboolean ok = !cancelled && n_entries > 0;
    if (ok) dict_cache_builder_finalize(builder, entries, n_entries);
    dict_cache_builder_free(builder);
    if (ok) ok = dict_hw_index_build_from_cache(path, entries, n_entries, hdr->title);
    g_free(entries);
    return ok;
}

DictMmap* parse_slob_file(const char *path, volatile gint *cancel_flag, gint expected) {
    DictMmap *dm = dict_mmap_open_cached(path);
    if (!dm) {
        GMappedFile *file = g_mapped_file_new(path, FALSE, NULL);
        if (!file) return NULL;
        SlobHeader hdr = { 0 };
        size_t size = g_mapped_file_get_length(file);
        gboolean ok = slob_read_header((const unsigned char *)g_mapped_file_get_contents(file), size, &hdr) &&
                      dict_cache_ensure_dir() &&
                      slob_build_cache(path, &hdr, size, cancel_flag, expected);
        g_free(hdr.title);
        g_mapped_file_unref(file);
        if (ok) dm = dict_mmap_open_cached(path);
        if (!dm) return NULL;
    }

    dm->source_dir = g_path_get_dirname(path);
    if (!dm->name) dm->name = g_path_get_basename(path);

    char *res_dir = dict_cache_resource_dir_for(path);
    SlobResourceBackend *backend = g_new0(SlobResourceBackend, 1);
    backend->dm = dm;
    dm->resource_reader = resource_reader_new(res_dir, backend, slob_res_get, slob_res_has, slob_res_close);
    g_free(res_dir);

    settings_scan_progress_notify(path, 100);
    return dm;
}
