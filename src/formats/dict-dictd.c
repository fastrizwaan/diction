#include "dict-mmap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utime.h>
#include <ctype.h>
#include "dict-cache.h"
#include "dict-cache-builder.h"
#include "dictzip.h"
#include "settings.h"

/* Dictd support for local .index and .dict(.dz) files.
 * .index format: headword\toffset\tsize[\toriginal_headword]
 * Offset and size are in a custom base64-based encoding.
 */

static uint64_t decode_dictd_base64(const char *s) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint64_t number = 0;
    for (const char *p = s; *p; p++) {
        const char *d = strchr(digits, *p);
        if (!d) return 0;
        number = number * 64 + (uint64_t)(d - digits);
    }
    return number;
}

typedef struct {
    char *headword;
    uint64_t offset;
    uint64_t size;
} DictdIndexEntry;

static gint compare_index_entries(gconstpointer a, gconstpointer b) {
    const DictdIndexEntry *ea = (const DictdIndexEntry *)a;
    const DictdIndexEntry *eb = (const DictdIndexEntry *)b;
    if (ea->offset < eb->offset) return -1;
    if (ea->offset > eb->offset) return 1;
    return 0;
}

static char* get_dict_path(const char *index_path) {
    size_t len = strlen(index_path);
    if (len < 6) return NULL;
    char *base = g_strndup(index_path, len - 6);
    char *dict_dz = g_strconcat(base, ".dict.dz", NULL);
    if (g_file_test(dict_dz, G_FILE_TEST_EXISTS)) {
        g_free(base);
        return dict_dz;
    }
    g_free(dict_dz);
    char *dict = g_strconcat(base, ".dict", NULL);
    if (g_file_test(dict, G_FILE_TEST_EXISTS)) {
        g_free(base);
        return dict;
    }
    g_free(dict);
    g_free(base);
    return NULL;
}

/* Read an article into a buffer ending in two NULs (caller must free). NULL if it
 * lies outside the file. */
static unsigned char *read_dictd_article(const DictMmap *source, uint64_t offset, uint64_t size, size_t *len) {
    if (size > UINT32_MAX) return NULL;
    if (source->source_dz) return dictzip_read(source->source_dz, offset, (uint32_t)size, len);
    if (offset > source->source_size || size > source->source_size - offset) return NULL;

    unsigned char *data = malloc(size + 2);
    if (!data) return NULL;
    memcpy(data, source->source_mmap + offset, size);
    data[size] = data[size + 1] = '\0';
    *len = size;
    return data;
}

static char *dictd_name_from_path(const char *index_path) {
    char *name = g_path_get_basename(index_path);
    char *dot = strrchr(name, '.');
    if (dot) *dot = '\0';
    return name;
}

DictMmap* parse_dictd_file(const char *index_path, volatile gint *cancel_flag, gint expected) {
    if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) return NULL;
    fprintf(stderr, "[DICTD] Loading Dictd: %s\n", index_path);

    char *dict_path = get_dict_path(index_path);
    if (!dict_path) {
        fprintf(stderr, "[DICTD] Missing .dict file for %s\n", index_path);
        return NULL;
    }

    /* The pair is checked against the index file; the .dict must not be newer. */
    DictMmap *cached = NULL;
    char *cache_path = dict_cache_path_for(index_path);
    if (dict_cache_is_valid(cache_path, dict_path)) cached = dict_mmap_open_cached(index_path);
    if (cached) {
        if (!cached->name) cached->name = dictd_name_from_path(index_path);
        g_free(cache_path);
        g_free(dict_path);
        return cached;
    }

    dict_cache_ensure_dir();
    DictMmap source = { 0 };
    DictCacheBuilder *builder = NULL;
    FILE *fidx = fopen(index_path, "r");
    if (fidx && dict_mmap_open_source(&source, dict_path)) builder = dict_cache_builder_new(cache_path, 0);
    if (!builder) {
        if (source.source_mmap) munmap((void *)source.source_mmap, source.source_size);
        if (source.source_dz) dictzip_close(source.source_dz);
        if (fidx) fclose(fidx);
        g_free(dict_path);
        g_free(cache_path);
        return NULL;
    }

    GArray *index_entries = g_array_new(FALSE, FALSE, sizeof(DictdIndexEntry));
    char line[16384];
    char *bookname = NULL;
    while (fgets(line, sizeof(line), fidx)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = '\0';

        char *tab1 = strchr(line, '\t');
        if (!tab1) continue;
        *tab1 = '\0';
        char *headword = line;
        char *offset_s = tab1 + 1;
        char *tab2 = strchr(offset_s, '\t');
        if (!tab2) continue;
        *tab2 = '\0';
        char *size_s = tab2 + 1;
        char *tab3 = strchr(size_s, '\t');
        if (tab3) *tab3 = '\0';

        uint64_t offset = decode_dictd_base64(offset_s);
        uint64_t size = decode_dictd_base64(size_s);
        if (size == 0) continue;

        if (strcmp(headword, "00-database-short") == 0 || strcmp(headword, "00databaseshort") == 0) {
            size_t raw_len = 0;
            unsigned char *raw_def = read_dictd_article(&source, offset, size, &raw_len);
            if (raw_def) {
                char *p = (char*)raw_def;
                while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
                if (g_str_has_prefix(p, "00-database-short")) p += 17;
                else if (g_str_has_prefix(p, "00databaseshort")) p += 15;
                else if (strncmp(p, headword, strlen(headword)) == 0) p += strlen(headword);
                while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
                char *end = p;
                while (*end && *end != '\n' && *end != '\r') end++;
                if (end > p && !bookname) bookname = g_strndup(p, (size_t)(end - p));
                free(raw_def);
            }
        }

        DictdIndexEntry ie = { g_strdup(headword), offset, size };
        g_array_append_val(index_entries, ie);
    }
    fclose(fidx);

    /* Sort by offset for sequential disk access and cache hits */
    g_array_sort(index_entries, (GCompareFunc)compare_index_entries);

    fprintf(stderr, "[DICTD] Processing %u entries sequentially...\n", index_entries->len);

    size_t count = 0;
    size_t cap = 4096;
    TreeEntry *entries = g_malloc(cap * sizeof(TreeEntry));

    for (guint i = 0; i < index_entries->len; i++) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected) break;
        
        DictdIndexEntry *ie = &g_array_index(index_entries, DictdIndexEntry, i);
        size_t raw_len = 0;
        unsigned char *raw_def = read_dictd_article(&source, ie->offset, ie->size, &raw_len);
        if (!raw_def) continue;

        uint64_t h_off, d_off;
        dict_cache_builder_add_headword(builder, ie->headword, strlen(ie->headword), &h_off);
        dict_cache_builder_add_definition(builder, (const char*)raw_def, raw_len, &d_off);

        if (count >= cap) {
            cap *= 2;
            entries = g_realloc(entries, cap * sizeof(TreeEntry));
        }
        entries[count].h_off = h_off;
        entries[count].h_len = (uint32_t)strlen(ie->headword);
        entries[count].d_off = d_off;
        entries[count].d_len = (uint32_t)raw_len;
        count++;

        free(raw_def);
    }

    /* Cleanup temporary index entries */
    for (guint i = 0; i < index_entries->len; i++) {
        g_free(g_array_index(index_entries, DictdIndexEntry, i).headword);
    }
    g_array_free(index_entries, TRUE);

    if (source.source_mmap) munmap((void *)source.source_mmap, source.source_size);
    if (source.source_dz) dictzip_close(source.source_dz);

    gboolean ok = count > 0 && (!cancel_flag || g_atomic_int_get(cancel_flag) == expected);
    if (ok) dict_cache_builder_finalize(builder, entries, count);
    dict_cache_builder_free(builder);
    if (ok) ok = dict_hw_index_build_from_cache(index_path, entries, count, bookname);
    g_free(entries);

    DictMmap *dict = NULL;
    if (ok) {
        const char *sources[] = { index_path, dict_path };
        dict_cache_sync_mtime(cache_path, sources, 2);
        dict = dict_mmap_open_cached(index_path);
    }
    if (dict && !dict->name) dict->name = dictd_name_from_path(index_path);
    g_free(bookname);
    g_free(dict_path);
    g_free(cache_path);
    return dict;
}
