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
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <utime.h>
#include "settings.h"
#include "dict-cache-builder.h"
#include "dict-chunked.h"

#define ZIM_MAGIC_V5 0x044D495A
#define ZIM_MAGIC_V6 0x054D495A

typedef struct {
    const unsigned char *data;
    uint64_t size;
    uint32_t article_count;
    uint32_t cluster_count;
    uint64_t url_ptr_pos;
    uint64_t cluster_ptr_pos;
    uint64_t mime_list_pos;
    uint64_t checksum_pos;
} ZimFile;

typedef struct {
    uint16_t mime;
    char ns;
    uint32_t redirect;  /* target entry if mime is ZIM_MIME_REDIRECT */
    uint32_t cluster;
    uint32_t blob;
    const char *url;
    const char *title;
} ZimEntry;

#define ZIM_MIME_REDIRECT 0xffff
#define ZIM_MIME_LINKTARGET 0xfffe
#define ZIM_MIME_DELETED 0xfffd
#define ZIM_MAX_REDIRECTS 16

static uint16_t read_u16le(const unsigned char *p) {
    return ((uint16_t)p[1] << 8) | p[0];
}

static uint32_t read_u32le(const unsigned char *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | 
           ((uint32_t)p[1] << 8) | p[0];
}

static uint64_t read_u64le(const unsigned char *p) {
    return ((uint64_t)read_u32le(p + 4) << 32) | read_u32le(p);
}

static unsigned char* zim_decompress(uint8_t comp, const unsigned char *src, size_t src_len, size_t *out_len) {
    if (comp == 0 || comp == 1) { // None
        unsigned char *dst = g_malloc(src_len);
        memcpy(dst, src, src_len);
        *out_len = src_len;
        return dst;
    }
    if (comp == 5) { // Zstd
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
    if (comp == 4) { // LZMA
        size_t cap = src_len * 20 + 1024;
        unsigned char *dst = g_malloc(cap);
        lzma_stream strm = LZMA_STREAM_INIT;
        lzma_ret ret = lzma_auto_decoder(&strm, UINT64_MAX, 0);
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
    return NULL;
}

/* Parse the MIME type list at mime_list_pos. Returns a NULL-terminated array. */
static char** zim_parse_mime_list(const unsigned char *data, uint64_t mime_list_pos, size_t file_size, int *out_count) {
    GPtrArray *arr = g_ptr_array_new();
    if (mime_list_pos > file_size) mime_list_pos = file_size;
    const unsigned char *p = data + mime_list_pos;
    const unsigned char *end = data + file_size;
    while (p < end) {
        const char *s = (const char *)p;
        size_t slen = strnlen(s, end - p);
        if (slen == 0) break;
        g_ptr_array_add(arr, g_strndup(s, slen));
        p += slen + 1;
    }
    if (out_count) *out_count = (int)arr->len;
    g_ptr_array_add(arr, NULL);
    return (char **)g_ptr_array_free(arr, FALSE);
}

static gboolean zim_is_article_mime(const char *mime) {
    /* May carry parameters, as in "text/html;charset=utf-8". */
    return mime && (g_str_has_prefix(mime, "text/html") || g_str_has_prefix(mime, "text/plain"));
}

/* Read directory entry number index. FALSE if it lies outside the file. */
static gboolean zim_read_entry(const ZimFile *zim, uint32_t index, ZimEntry *out) {
    if (index >= zim->article_count) return FALSE;
    uint64_t offset = read_u64le(zim->data + zim->url_ptr_pos + (uint64_t)index * 8);
    if (offset > zim->size || zim->size - offset < 16) return FALSE;

    const unsigned char *p = zim->data + offset, *end = zim->data + zim->size;
    out->mime = read_u16le(p);
    out->ns = (char)p[3];
    if (out->mime == ZIM_MIME_REDIRECT) {
        out->redirect = read_u32le(p + 8);
        p += 12;
    } else {
        out->cluster = read_u32le(p + 8);
        out->blob = read_u32le(p + 12);
        p += 16;
    }

    const unsigned char *nul = memchr(p, '\0', end - p);
    if (!nul) return FALSE;
    out->url = (const char *)p;
    p = nul + 1;
    if (!memchr(p, '\0', end - p)) return FALSE;
    out->title = (const char *)p;
    return TRUE;
}

typedef struct {
    unsigned char *data;
    size_t len;
    int offset_size;
    uint32_t blob_count;
} ZimCluster;

static gboolean zim_read_cluster(const ZimFile *zim, uint32_t index, ZimCluster *out) {
    if (index >= zim->cluster_count) return FALSE;
    const unsigned char *table = zim->data + zim->cluster_ptr_pos;
    uint64_t start = read_u64le(table + (uint64_t)index * 8);
    uint64_t end = index + 1 < zim->cluster_count ? read_u64le(table + ((uint64_t)index + 1) * 8)
                                                  : zim->checksum_pos;
    if (end > zim->size || start >= end) return FALSE;

    uint8_t info = zim->data[start];
    out->offset_size = (info & 0x10) ? 8 : 4; /* extended clusters */
    out->data = zim_decompress(info & 0x0f, zim->data + start + 1, end - start - 1, &out->len);
    if (!out->data) return FALSE;

    /* The first offset is also the size of the offset table, which has one
     * entry more than there are blobs. */
    uint64_t first = 0;
    if (out->len >= (size_t)out->offset_size) {
        first = out->offset_size == 8 ? read_u64le(out->data) : read_u32le(out->data);
    }
    if (first > out->len) first = 0;
    uint64_t offsets = first / out->offset_size;
    out->blob_count = offsets > 0 ? (uint32_t)(offsets - 1) : 0;
    return TRUE;
}

static gboolean zim_get_blob(const ZimCluster *cluster, uint32_t blob, const char **data, uint32_t *len) {
    if (blob >= cluster->blob_count) return FALSE;
    const unsigned char *p = cluster->data + (size_t)blob * cluster->offset_size;
    uint64_t start = cluster->offset_size == 8 ? read_u64le(p) : read_u32le(p);
    uint64_t end = cluster->offset_size == 8 ? read_u64le(p + 8) : read_u32le(p + 4);
    if (start > end || end > cluster->len || end - start > UINT32_MAX) return FALSE;
    *data = (const char *)cluster->data + start;
    *len = (uint32_t)(end - start);
    return TRUE;
}

/* Returns the value of a metadata entry, or NULL (caller must g_free). */
static char *zim_read_metadata(const ZimFile *zim, const char *key) {
    ZimEntry entry;
    for (uint32_t i = 0; i < zim->article_count; i++) {
        if (!zim_read_entry(zim, i, &entry) || entry.ns != 'M' || strcmp(entry.url, key) != 0) continue;
        if (entry.mime >= ZIM_MIME_DELETED) return NULL;

        ZimCluster cluster;
        char *value = NULL;
        if (zim_read_cluster(zim, entry.cluster, &cluster)) {
            const char *data;
            uint32_t len;
            if (zim_get_blob(&cluster, entry.blob, &data, &len)) value = g_strndup(data, len);
            g_free(cluster.data);
        }
        return value;
    }
    return NULL;
}

typedef struct {
    DictMmap *dm;
} ZimResourceBackend;

static char* zim_res_get(ResourceReader *reader, const char *name) {
    ZimResourceBackend *backend = resource_reader_get_backend(reader);
    if (!backend || !backend->dm || !backend->dm->index) return NULL;

    const char *extract_dir = resource_reader_get_dir(reader);
    if (!extract_dir) return NULL;

    char *dest_path = g_build_filename(extract_dir, name, NULL);
    if (g_file_test(dest_path, G_FILE_TEST_EXISTS)) return dest_path;

    char *res_name = g_strdup_printf("\x01%s", name);
    size_t pos = flat_index_search(backend->dm->index, res_name);
    g_free(res_name);
    if (pos == (size_t)-1) {
        pos = flat_index_search(backend->dm->index, name);
    }
    
    if (pos != (size_t)-1) {
        const TreeEntry *entry = flat_index_get(backend->dm->index, pos);
        if (!entry) { g_free(dest_path); return NULL; }
        size_t len = 0;
        char *to_free = NULL;
        const char *data = NULL;
        if (backend->dm->chunk_reader) {
            char *chunk_data = dict_chunk_reader_get_definition(backend->dm->chunk_reader, entry->d_off, entry->d_len);
            if (chunk_data) { data = chunk_data; len = entry->d_len; to_free = chunk_data; }
        } else {
            if (entry->d_off + entry->d_len <= backend->dm->size) {
                data = backend->dm->data + entry->d_off;
                len = entry->d_len;
            }
        }
        if (data && len > 0) {
            dict_cache_prepare_target_path(dest_path, len);
            FILE *f = fopen(dest_path, "wb");
            if (f) { fwrite(data, 1, len, f); fclose(f); g_free(to_free); return dest_path; }
        }
        g_free(to_free);
    }
    g_free(dest_path);
    return NULL;
}

static gboolean zim_res_has(ResourceReader *reader, const char *name) {
    ZimResourceBackend *backend = resource_reader_get_backend(reader);
    if (!backend || !backend->dm || !backend->dm->index) return FALSE;
    char *res_name = g_strdup_printf("\x01%s", name);
    size_t pos = flat_index_search(backend->dm->index, res_name);
    g_free(res_name);
    if (pos != (size_t)-1) return TRUE;
    return flat_index_search(backend->dm->index, name) != (size_t)-1;
}

static void zim_res_close(ResourceReader *reader) {
    ZimResourceBackend *backend = resource_reader_get_backend(reader);
    g_free(backend);
}

static gboolean zim_read_header(const unsigned char *data, uint64_t size, ZimFile *zim) {
    if (size < 80) return FALSE;
    uint32_t magic = read_u32le(data);
    if (magic != ZIM_MAGIC_V5 && magic != ZIM_MAGIC_V6) return FALSE;

    zim->data = data;
    zim->size = size;
    zim->article_count = read_u32le(data + 24);
    zim->cluster_count = read_u32le(data + 28);
    zim->url_ptr_pos = read_u64le(data + 32);
    zim->cluster_ptr_pos = read_u64le(data + 48);
    zim->mime_list_pos = read_u64le(data + 56);
    zim->checksum_pos = read_u64le(data + 72);
    return zim->url_ptr_pos <= size && zim->cluster_ptr_pos <= size &&
           (size - zim->url_ptr_pos) / 8 >= zim->article_count &&
           (size - zim->cluster_ptr_pos) / 8 >= zim->cluster_count;
}

typedef struct {
    uint32_t cluster;
    uint32_t blob;
    uint64_t h_off;
    uint32_t h_len;
} ZimRef;

static int compare_zim_refs(const void *a, const void *b) {
    const ZimRef *x = a, *y = b;
    if (x->cluster != y->cluster) return x->cluster < y->cluster ? -1 : 1;
    if (x->blob != y->blob) return x->blob < y->blob ? -1 : 1;
    return x->h_off < y->h_off ? -1 : x->h_off > y->h_off;
}

static gboolean zim_build_cache(const char *path, const ZimFile *zim,
                                volatile gint *cancel_flag, gint expected) {
    char *cache_path = dict_cache_path_for(path);
    DictCacheBuilder *builder = dict_cache_prepare_target_path(cache_path, zim->size)
        ? dict_cache_builder_new(cache_path, zim->article_count) : NULL;
    g_free(cache_path);
    if (!builder) return FALSE;

    int mime_count = 0;
    char **mime_types = zim_parse_mime_list(zim->data, zim->mime_list_pos, zim->size, &mime_count);
    gboolean cancelled = FALSE;
    ZimRef *refs = g_new(ZimRef, zim->article_count);
    size_t n_refs = 0;

    for (uint32_t i = 0; i < zim->article_count; i++) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) { cancelled = TRUE; break; }
        if (i % 1000 == 0) settings_scan_progress_notify(path, (int)((uint64_t)i * 20 / zim->article_count));

        ZimEntry entry, target;
        if (!zim_read_entry(zim, i, &entry)) continue;
        /* Skip metadata, well-known entries and search indexes. */
        if (entry.ns == 'M' || entry.ns == 'W' || entry.ns == 'X') continue;

        target = entry;
        for (int hops = 0; target.mime == ZIM_MIME_REDIRECT && hops < ZIM_MAX_REDIRECTS; hops++) {
            if (!zim_read_entry(zim, target.redirect, &target)) target.mime = ZIM_MIME_DELETED;
        }
        if (target.mime >= ZIM_MIME_DELETED) continue;

        /* What an entry shows is decided by where a redirect ends up: a PDF or an
         * image is not an article whatever its namespace. Resources get a \x01
         * prefix, which hides them from search. */
        const char *mime = target.mime < mime_count ? mime_types[target.mime] : NULL;
        gboolean is_article = (entry.ns == 'A' || entry.ns == 'C') && zim_is_article_mime(mime);
        char *headword = is_article ? g_strdup(*entry.title ? entry.title : entry.url)
                       : entry.ns == 'C' ? g_strdup_printf("\x01%s", entry.url)
                       : g_strdup_printf("\x01%c/%s", entry.ns, entry.url);
        ZimRef *ref = &refs[n_refs++];
        ref->cluster = target.cluster;
        ref->blob = target.blob;
        ref->h_len = (uint32_t)strlen(headword);
        dict_cache_builder_add_headword(builder, headword, ref->h_len, &ref->h_off);
        g_free(headword);
    }
    g_strfreev(mime_types);

    /* Visit each cluster once, and store a blob shared through redirects once. */
    qsort(refs, n_refs, sizeof(ZimRef), compare_zim_refs);
    TreeEntry *entries = g_new(TreeEntry, n_refs);
    size_t n_entries = 0;
    ZimCluster cluster = { 0 };
    uint64_t def_off = 0;
    uint32_t def_len = 0;
    for (size_t i = 0; i < n_refs && !cancelled; i++) {
        gboolean new_cluster = i == 0 || refs[i].cluster != refs[i - 1].cluster;
        if (new_cluster) {
            if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) { cancelled = TRUE; break; }
            settings_scan_progress_notify(path, 20 + (int)((uint64_t)i * 70 / n_refs));
            g_free(cluster.data);
            memset(&cluster, 0, sizeof(cluster));
            if (!zim_read_cluster(zim, refs[i].cluster, &cluster)) memset(&cluster, 0, sizeof(cluster));
        }
        if (new_cluster || refs[i].blob != refs[i - 1].blob) {
            const char *data;
            if (zim_get_blob(&cluster, refs[i].blob, &data, &def_len) && def_len > 0) {
                dict_cache_builder_add_definition(builder, data, def_len, &def_off);
            } else {
                def_len = 0;
            }
        }
        if (def_len == 0) continue;
        entries[n_entries].h_off = refs[i].h_off;
        entries[n_entries].h_len = refs[i].h_len;
        entries[n_entries].d_off = def_off;
        entries[n_entries].d_len = def_len;
        n_entries++;
    }
    g_free(cluster.data);
    g_free(refs);

    gboolean ok = !cancelled && n_entries > 0;
    if (ok) dict_cache_builder_finalize(builder, entries, n_entries);
    dict_cache_builder_free(builder);
    if (ok) {
        char *title = zim_read_metadata(zim, "Title");
        ok = dict_hw_index_build_from_cache(path, entries, n_entries, title);
        g_free(title);
    }
    g_free(entries);
    return ok;
}

DictMmap* parse_zim_file(const char *path, volatile gint *cancel_flag, gint expected) {
    DictMmap *dm = dict_mmap_open_cached(path);
    if (!dm) {
        GMappedFile *file = g_mapped_file_new(path, FALSE, NULL);
        if (!file) return NULL;
        ZimFile zim = { 0 };
        gboolean ok = zim_read_header((const unsigned char *)g_mapped_file_get_contents(file),
                                      g_mapped_file_get_length(file), &zim) &&
                      dict_cache_ensure_dir() &&
                      zim_build_cache(path, &zim, cancel_flag, expected);
        g_mapped_file_unref(file);
        if (ok) dm = dict_mmap_open_cached(path);
        if (!dm) return NULL;
    }

    dm->source_dir = g_path_get_dirname(path);
    if (!dm->name) dm->name = g_path_get_basename(path);

    /* Set resource_dir so the renderer can resolve <img>, <link>, etc. paths */
    dm->resource_dir = dict_cache_resource_dir_for(path);
    ZimResourceBackend *backend = g_new0(ZimResourceBackend, 1);
    backend->dm = dm;
    dm->resource_reader = resource_reader_new(dm->resource_dir, backend, zim_res_get, zim_res_has, zim_res_close);

    settings_scan_progress_notify(path, 100);
    return dm;
}
