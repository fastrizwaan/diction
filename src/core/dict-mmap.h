#pragma once

#include "flat-index.h"
#include "resource-reader.h"
#include <glib.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>

/* Re-export TreeEntry as alias for FlatTreeEntry for cache-building code */
typedef FlatTreeEntry TreeEntry;

typedef struct DictMmap {
    int fd;
    FILE *tmp_file;  // Used for temporary decompression (NULL for cached dicts)
    const char *data;
    size_t size;
    
    /* Fields for source-backed lightweight index caches */
    const char *source_mmap;
    size_t source_size;
    int source_fd;
    struct DictZip *source_dz;
    int source_encoding;
    char *stardict_sts;
    FlatIndex *index;
    struct DictChunkReader *chunk_reader;
    gboolean is_compressed;
    char *name;
    char *source_dir;
    char *resource_dir;
    char *mdx_stylesheet;
    char *source_lang;
    char *target_lang;
    char *icon_path;
    ResourceReader *resource_reader; /* lazy ZIP/MDD resource access */
    void *mdx_ctx; /* MdxContext for on-the-fly definition extraction */
    
    gboolean is_xdxf;
    int xdxf_standard;
    int xdxf_lousy_format;

    /* Wiki fields */
    char *wiki_url;
    char *wiki_lang;
} DictMmap;

/* Load/mmap a dictionary. `cancel_flag` may be NULL; if non-NULL the
 * loader should abort early when g_atomic_int_get(cancel_flag) != expected. */
DictMmap* dict_mmap_open(const char *path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_mdx_file(const char *path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_bgl_file(const char *path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_stardict(const char *path, volatile gint *cancel_flag, gint expected);
char* stardict_transcode_article(const char *raw_data, size_t size, const char *sametypesequence);
DictMmap* parse_slob_file(const char *path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_xdxf_file(const char *path, volatile gint *cancel_flag, gint expected);
/* TRUE if the archive holds an .xdxf file */
gboolean xdxf_archive_has_dictionary(const char *archive_path);
DictMmap* parse_sdict_file(const char *path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_zim_file(const char *path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_dictd_file(const char *index_path, volatile gint *cancel_flag, gint expected);
DictMmap* parse_wiki_file(const char *path, volatile gint *cancel_flag, gint expected);
GList* wiki_prefix_search(DictMmap *dict, const char *prefix, GError **error);
char* wiki_fetch_article(DictMmap *dict, const char *query, GError **error);
char* wiki_clean_html(const char *base_url, const char *raw_html);
const char* mdx_get_definition_on_the_fly(DictMmap *dict, const FlatTreeEntry *entry, size_t *out_len, char **out_to_free);
const char* xdxf_get_definition_on_the_fly(DictMmap *dict, const FlatTreeEntry *entry, size_t *out_len, char **out_to_free);
/* Follow the @@@LINK= redirects of an MDX entry to the position of the article.
 * If a target does not exist, returns (size_t)-1 and its name in missing_target,
 * which may be NULL (caller must g_free). */
size_t mdx_resolve_link(DictMmap *dict, size_t pos, char **missing_target);
void mdx_free_context(void *ctx_ptr);
void mdx_ensure_context(DictMmap *dict);
void mdx_ensure_resources(DictMmap *dict);
char* dsl_prepare_resource_dir(const char *path, ResourceReader **out_reader);
void dict_mmap_close(DictMmap *dict);

/* mmap a source file read-only into source_mmap/source_size. On failure both
 * are left cleared, so callers only need to test source_mmap. */
gboolean dict_mmap_map_source(DictMmap *dict, const char *path);

/* Open the definition cache and headword index of a dictionary whose text was
 * copied into the cache. NULL if either is missing, outdated, damaged or empty. */
DictMmap *dict_mmap_open_cached(const char *path);

/* Open a source file for random access to definitions: dictzip files directly,
 * other gzip files through a decompressed copy in the cache, the rest mapped. */
gboolean dict_mmap_open_source(DictMmap *dict, const char *path);

/* Lazy loading helpers */
void dict_mmap_ensure_source(DictMmap *dict);
void dict_mmap_ensure_resources(DictMmap *dict);
void dict_mmap_ensure_icon(DictMmap *dict);
