#pragma once

#include <glib.h>

/* Shared cache directory helpers — used by all dictionary format parsers. */

/* Get the base user cache directory (cached, do not free). */
const char* dict_cache_base_dir(void);

/* Build path: $XDG_CACHE_HOME/diction/dicts  (caller must g_free). */
char* dict_cache_dir_path(void);

/* Bump whenever a parser or the index layout changes in a way that makes files
 * written by an older build wrong. It is part of every cache key, so old
 * caches, full-text indexes and failure markers are ignored and then collected. */
#define DICT_CACHE_LAYOUT_VERSION 2

/* SHA1 key naming every cache artifact of a dictionary (caller must g_free). */
char* dict_cache_key_for(const char *original_path);

/* The file name of a dictionary installed with Diction, else NULL. Only the end of the
 * path counts: the start differs between packages (/app/share, /app/extra/diction/share),
 * and each time an AppImage is started. */
const char *dict_cache_bundled_file(const char *path);

/* Directory where a dictionary's resources are extracted (caller must g_free). */
char* dict_cache_resource_dir_for(const char *original_path);

/* Unique name next to target_path to write to before renaming (caller must g_free). */
char* dict_cache_temp_path_for(const char *target_path);

/* Random access needs dictzip; for a plain gzip file, decompress it into the
 * cache once and return the path of the copy (caller must g_free), or NULL. */
char* dict_cache_plain_copy(const char *gz_path);

/* Build cache path for a given source file path using SHA1 hash (caller must g_free). */
char* dict_cache_path_for(const char *original_path);

/* TRUE if cache file exists and is at least as new as the source. */
gboolean dict_cache_is_valid(const char *cache_path, const char *original_path);

/* TRUE if both the definition cache and the headword index are valid. The index
 * holds offsets into that cache, so one must never be used without the other. */
gboolean dict_cache_pair_is_valid(const char *original_path);

/* Ensure the diction/dicts cache directory exists. Returns TRUE on success. */
gboolean dict_cache_ensure_dir(void);

/* Ensure the target parent directory exists and there is reasonable free
 * space before writing bytes_needed to it. Returns TRUE when writes should
 * proceed. */
gboolean dict_cache_prepare_target_path(const char *target_path, guint64 bytes_needed);

/* Set the mtime of cache_path to match the newest source. */
void dict_cache_sync_mtime(const char *cache_path, const char **sources, int n_sources);

/* Remember a failed cache build for the current source mtime, so startup does
 * not repeatedly rebuild dictionaries that cannot currently be indexed. */
gboolean dict_cache_failure_is_current(const char *cache_path, const char *original_path);
void dict_cache_mark_failure(const char *cache_path, const char **sources, int n_sources);
void dict_cache_clear_failure(const char *cache_path);

/* Clean up any orphaned cache files in dicts and fts that do not correspond
 * to any active dictionaries in active_paths. */
void dict_cache_garbage_collect(const GPtrArray *active_paths);
