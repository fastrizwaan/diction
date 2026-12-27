#include "dict-mmap.h"
#include "flat-index.h"
#include "resource-reader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <zlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>
#include <utime.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <archive.h>
#include <archive_entry.h>
#include "dict-cache.h"
#include "settings.h"
#include "dict-chunked.h"
#include "dictzip.h"

void dict_mmap_close(DictMmap *dict) {
    if (dict) {
        flat_index_close(dict->index);
        resource_reader_close(dict->resource_reader);
        if (dict->mdx_ctx) mdx_free_context(dict->mdx_ctx);
        if (dict->chunk_reader) dict_chunk_reader_free(dict->chunk_reader);
        if (dict->data) munmap((void*)dict->data, dict->size);
        if (dict->source_mmap) munmap((void*)dict->source_mmap, dict->source_size);
        if (dict->source_dz) dictzip_close(dict->source_dz);
        if (dict->source_fd >= 3) close(dict->source_fd);
        if (dict->fd >= 3) close(dict->fd);
        if (dict->tmp_file) fclose(dict->tmp_file);
        g_free(dict->name);
        g_free(dict->source_dir);
        g_free(dict->resource_dir);
        g_free(dict->mdx_stylesheet);
        g_free(dict->source_lang);
        g_free(dict->target_lang);
        g_free(dict->icon_path);
        g_free(dict->stardict_sts);
        g_free(dict->wiki_url);
        g_free(dict->wiki_lang);
        g_free(dict);
    }
}

gboolean dict_mmap_map_source(DictMmap *dict, const char *path) {
    dict->source_fd = -1;
    dict->source_mmap = NULL;
    dict->source_size = 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return FALSE;

    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            dict->source_mmap = map;
            dict->source_size = (size_t)st.st_size;
        }
    }
    close(fd);
    return dict->source_mmap != NULL;
}

gboolean dict_mmap_open_source(DictMmap *dict, const char *path) {
    size_t len = strlen(path);
    if (len <= 3 || g_ascii_strcasecmp(path + len - 3, ".dz") != 0) {
        return dict_mmap_map_source(dict, path);
    }

    dict->source_dz = dictzip_open(path);
    if (dict->source_dz) return TRUE;

    char *plain = dict_cache_plain_copy(path);
    gboolean ok = plain && dict_mmap_map_source(dict, plain);
    g_free(plain);
    return ok;
}

DictMmap *dict_mmap_open_cached(const char *path) {
    if (!dict_cache_pair_is_valid(path)) return NULL;

    char *cache_path = dict_cache_path_for(path);
    char *hw_path = dict_hw_index_path_for(path);
    DictMmap *dict = g_new0(DictMmap, 1);
    dict->fd = -1;

    int fd = open(cache_path, O_RDONLY);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0) {
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            dict->data = map;
            dict->size = (size_t)st.st_size;
        }
    }
    if (fd >= 0) close(fd); /* the mapping stays valid */

    if (dict->data && dict_cache_is_compressed(dict->data, dict->size)) {
        dict->is_compressed = TRUE;
        dict->chunk_reader = dict_chunk_reader_new(dict->data, dict->size, (const DictCacheHeader*)dict->data);
    }
    if (dict->chunk_reader) dict->index = flat_index_open(hw_path);
    g_free(cache_path);
    g_free(hw_path);

    if (!dict->index || dict->index->count == 0 || !flat_index_validate(dict->index)) {
        dict_mmap_close(dict);
        return NULL;
    }
    dict->name = g_strdup(flat_index_get_metadata(dict->index, "dict_name"));
    return dict;
}
