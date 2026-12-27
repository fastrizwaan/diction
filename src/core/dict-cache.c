#include "dict-cache.h"
#include "flat-index.h"
#include <stdio.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <utime.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <zlib.h>

#define DICT_CACHE_WRITE_HEADROOM_MIN_BYTES (8ULL * 1024ULL * 1024ULL)
#define DICT_CACHE_WRITE_HEADROOM_MAX_BYTES (64ULL * 1024ULL * 1024ULL)
#define DICT_CACHE_FAILURE_SUFFIX ".fail"
#define DICT_CACHE_PLAIN_SUFFIX ".plain"
#define DICT_CACHE_TEMP_INFIX ".tmp-"
#define DICT_CACHE_STALE_TEMP_SECONDS (24 * 60 * 60)

const char* dict_cache_base_dir(void) {
    static const char *cache_dir = NULL;
    if (!cache_dir) cache_dir = g_get_user_cache_dir();
    return cache_dir;
}

char* dict_cache_dir_path(void) {
    const char *base = dict_cache_base_dir();
    return g_build_filename(base, "diction", "dicts", NULL);
}

const char *dict_cache_bundled_file(const char *path) {
    static const char dir[] = "/diction/dictionaries/";
    const char *file = path ? g_strrstr(path, dir) : NULL;
    if (!file) return NULL;
    file += strlen(dir);
    gsize len = strlen(file);
    return len > 7 && g_ascii_strcasecmp(file + len - 7, ".dsl.dz") == 0 && !strchr(file, '/')
        ? file : NULL;
}

char* dict_cache_key_for(const char *original_path) {
    char *canonical = NULL;
    if (original_path && original_path[0] == '~') {
        char *expanded = g_build_filename(g_get_home_dir(), original_path + 1, NULL);
        canonical = g_canonicalize_filename(expanded, NULL);
        g_free(expanded);
    } else {
        canonical = g_canonicalize_filename(original_path ? original_path : "", NULL);
    }

    /* An AppImage is in another folder each time */
    const char *bundled = g_getenv("DICTION_APPDIR") ? dict_cache_bundled_file(canonical) : NULL;
    char *versioned = g_strdup_printf("v%d:%s", DICT_CACHE_LAYOUT_VERSION,
                                      bundled ? bundled : canonical);
    /* Files that come in a Flatpak are all dated 1970, so their date never shows an update */
    struct stat st;
    if (stat(canonical, &st) == 0 && (bundled || st.st_mtime <= 1)) {
        char *sized = g_strdup_printf("%s:%" G_GINT64_FORMAT, versioned, (gint64)st.st_size);
        g_free(versioned);
        versioned = sized;
    }
    char *key = g_compute_checksum_for_string(G_CHECKSUM_SHA1, versioned, -1);
    g_free(versioned);
    g_free(canonical);
    return key;
}

char* dict_cache_path_for(const char *original_path) {
    char *key = dict_cache_key_for(original_path);
    char *path = g_build_filename(dict_cache_base_dir(), "diction", "dicts", key, NULL);
    g_free(key);
    return path;
}

char* dict_cache_resource_dir_for(const char *original_path) {
    /* Not versioned: extracted files don't depend on the index layout. */
    char *key = g_compute_checksum_for_string(G_CHECKSUM_SHA1, original_path, -1);
    char *path = g_build_filename(dict_cache_base_dir(), "diction", "resources", key, NULL);
    g_free(key);
    return path;
}

char* dict_cache_temp_path_for(const char *target_path) {
    static gint counter = 0;
    return g_strdup_printf("%s%s%d-%d", target_path, DICT_CACHE_TEMP_INFIX,
                           (int)getpid(), g_atomic_int_add(&counter, 1));
}

char* dict_cache_plain_copy(const char *gz_path) {
    char *cache_path = dict_cache_path_for(gz_path);
    char *plain_path = g_strconcat(cache_path, DICT_CACHE_PLAIN_SUFFIX, NULL);
    g_free(cache_path);
    if (dict_cache_is_valid(plain_path, gz_path)) return plain_path;

    char *tmp_path = dict_cache_temp_path_for(plain_path);
    gboolean ok = FALSE;
    struct stat st;
    gzFile gz = gzopen(gz_path, "rb");
    if (gz && stat(gz_path, &st) == 0 &&
        dict_cache_prepare_target_path(tmp_path, (guint64)st.st_size * 4)) {
        FILE *out = fopen(tmp_path, "wb");
        if (out) {
            char buf[65536];
            int n;
            ok = TRUE;
            while ((n = gzread(gz, buf, sizeof(buf))) > 0) {
                if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) { ok = FALSE; break; }
            }
            if (n < 0) ok = FALSE;
            if (fclose(out) != 0) ok = FALSE;
        }
    }
    if (gz) gzclose(gz);

    if (ok) {
        dict_cache_sync_mtime(tmp_path, &gz_path, 1);
        ok = g_rename(tmp_path, plain_path) == 0;
    }
    if (!ok) {
        g_unlink(tmp_path);
        g_clear_pointer(&plain_path, g_free);
    }
    g_free(tmp_path);
    return plain_path;
}

gboolean dict_cache_is_valid(const char *cache_path, const char *original_path) {
    struct stat cache_st, orig_st;
    if (stat(cache_path, &cache_st) != 0) {
        // fprintf(stderr, "[CACHE] Missing cache: %s\n", cache_path);
        return FALSE;
    }
    if (stat(original_path, &orig_st) != 0) {
        return FALSE;
    }
    gboolean valid = (cache_st.st_size > 0 && cache_st.st_mtime >= orig_st.st_mtime);
    if (!valid) {
        fprintf(stderr, "[CACHE] MISS (outdated): %s (cache=%ld, orig=%ld)\n", original_path, (long)cache_st.st_mtime, (long)orig_st.st_mtime);
    } else {
        fprintf(stderr, "[CACHE] HIT: %s\n", original_path);
    }
    return valid;
}

gboolean dict_cache_pair_is_valid(const char *original_path) {
    char *cache_path = dict_cache_path_for(original_path);
    char *hw_path = dict_hw_index_path_for(original_path);
    gboolean valid = dict_cache_is_valid(cache_path, original_path) &&
                     dict_cache_is_valid(hw_path, original_path);
    g_free(cache_path);
    g_free(hw_path);
    return valid;
}

static char *dict_cache_failure_path(const char *cache_path) {
    return cache_path ? g_strconcat(cache_path, DICT_CACHE_FAILURE_SUFFIX, NULL) : NULL;
}

gboolean dict_cache_ensure_dir(void) {
    char *dir = dict_cache_dir_path();
    int ret = g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    return ret == 0;
}

static guint64 dict_cache_required_free_bytes(guint64 bytes_needed) {
    guint64 headroom = bytes_needed / 4;
    if (headroom < DICT_CACHE_WRITE_HEADROOM_MIN_BYTES) {
        headroom = DICT_CACHE_WRITE_HEADROOM_MIN_BYTES;
    }
    if (headroom > DICT_CACHE_WRITE_HEADROOM_MAX_BYTES) {
        headroom = DICT_CACHE_WRITE_HEADROOM_MAX_BYTES;
    }

    if (G_MAXUINT64 - bytes_needed < headroom) {
        return G_MAXUINT64;
    }
    return bytes_needed + headroom;
}

gboolean dict_cache_prepare_target_path(const char *target_path, guint64 bytes_needed) {
    if (!target_path || !*target_path) {
        return FALSE;
    }

    char *dir = g_path_get_dirname(target_path);
    if (g_mkdir_with_parents(dir, 0755) != 0) {
        fprintf(stderr, "[CACHE] Failed to create directory %s: %s\n",
                dir, g_strerror(errno));
        g_free(dir);
        return FALSE;
    }

    struct statvfs fs;
    if (statvfs(dir, &fs) != 0) {
        fprintf(stderr, "[CACHE] Unable to check free space for %s: %s\n",
                dir, g_strerror(errno));
        g_free(dir);
        return TRUE;
    }

    guint64 free_bytes = (guint64)fs.f_bavail * (guint64)fs.f_frsize;
    guint64 required_bytes = dict_cache_required_free_bytes(bytes_needed);
    if (free_bytes < required_bytes) {
        fprintf(stderr,
                "[CACHE] Not enough free space for %s (need about %" G_GUINT64_FORMAT
                " bytes, have %" G_GUINT64_FORMAT ")\n",
                target_path, required_bytes, free_bytes);
        g_free(dir);
        return FALSE;
    }

    g_free(dir);
    return TRUE;
}

void dict_cache_sync_mtime(const char *cache_path, const char **sources, int n_sources) {
    time_t newest = 0;
    for (int i = 0; i < n_sources; i++) {
        if (!sources[i]) continue;
        struct stat st;
        if (stat(sources[i], &st) == 0 && st.st_mtime > newest)
            newest = st.st_mtime;
    }
    if (newest > 0) {
        struct utimbuf times = { .actime = newest, .modtime = newest };
        utime(cache_path, &times);
    }
}

gboolean dict_cache_failure_is_current(const char *cache_path, const char *original_path) {
    char *failure_path = dict_cache_failure_path(cache_path);
    if (!failure_path) {
        return FALSE;
    }

    struct stat failure_st, orig_st;
    gboolean current = FALSE;
    if (stat(failure_path, &failure_st) == 0 &&
        stat(original_path, &orig_st) == 0 &&
        failure_st.st_size > 0 &&
        failure_st.st_mtime >= orig_st.st_mtime) {
        current = TRUE;
    }

    g_free(failure_path);
    return current;
}

void dict_cache_mark_failure(const char *cache_path, const char **sources, int n_sources) {
    char *failure_path = dict_cache_failure_path(cache_path);
    if (!failure_path) {
        return;
    }

    if (!dict_cache_prepare_target_path(failure_path, 1)) {
        g_free(failure_path);
        return;
    }

    FILE *fp = fopen(failure_path, "wb");
    if (fp) {
        fputc('\n', fp);
        fclose(fp);
        dict_cache_sync_mtime(failure_path, sources, n_sources);
    }

    g_free(failure_path);
}

void dict_cache_clear_failure(const char *cache_path) {
    char *failure_path = dict_cache_failure_path(cache_path);
    if (!failure_path) {
        return;
    }

    if (g_unlink(failure_path) != 0 && errno != ENOENT) {
        fprintf(stderr, "[CACHE] Failed to remove failure marker %s: %s\n",
                failure_path, g_strerror(errno));
    }
    g_free(failure_path);
}

static gboolean dict_cache_name_has_hex_prefix(const char *name) {
    if (!name || strlen(name) < 40) {
        return FALSE;
    }

    for (int j = 0; j < 40; j++) {
        if (!g_ascii_isxdigit(name[j])) {
            return FALSE;
        }
    }
    return TRUE;
}

/* Remove a directory of extracted files. Symbolic links are not followed. */
static void dict_cache_remove_tree(const char *path) {
    GStatBuf st;
    if (g_lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        GDir *dir = g_dir_open(path, 0, NULL);
        const char *name;
        while (dir && (name = g_dir_read_name(dir)) != NULL) {
            char *child = g_build_filename(path, name, NULL);
            dict_cache_remove_tree(child);
            g_free(child);
        }
        if (dir) g_dir_close(dir);
    }
    g_remove(path);
}

/* Every file below is named <sha1><suffix>. Remove the ones whose key belongs to
 * no active dictionary, plus temporary files left behind by an interrupted
 * build. Recent temporary files may belong to a build in another process. */
static void dict_cache_collect_dir(const char *subdir, GHashTable *active_keys) {
    char *dir_path = g_build_filename(dict_cache_base_dir(), "diction", subdir, NULL);
    GDir *dir = g_dir_open(dir_path, 0, NULL);
    if (!dir) {
        g_free(dir_path);
        return;
    }

    const char *name = NULL;
    guint64 freed_bytes = 0;
    guint64 deleted_count = 0;
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (!dict_cache_name_has_hex_prefix(name)) continue;

        char *file_path = g_build_filename(dir_path, name, NULL);
        char key[41];
        memcpy(key, name, 40);
        key[40] = '\0';

        struct stat st;
        if (stat(file_path, &st) == 0 && S_ISREG(st.st_mode)) {
            gboolean remove_it = !g_hash_table_contains(active_keys, key);
            if (strstr(name + 40, DICT_CACHE_TEMP_INFIX)) {
                remove_it = st.st_mtime < time(NULL) - DICT_CACHE_STALE_TEMP_SECONDS;
            }
            if (remove_it && g_unlink(file_path) == 0) {
                freed_bytes += (guint64)st.st_size;
                deleted_count++;
            }
        } else if (strcmp(name + 40, ".res") == 0 && !g_hash_table_contains(active_keys, key)) {
            dict_cache_remove_tree(file_path); /* XML and images extracted from an XDXF archive */
        }
        g_free(file_path);
    }
    g_dir_close(dir);
    g_free(dir_path);

    if (deleted_count > 0) {
        fprintf(stderr, "[CACHE GC] Cleaned up %" G_GUINT64_FORMAT " orphaned %s files, freeing %" G_GUINT64_FORMAT " bytes.\n",
                deleted_count, subdir, freed_bytes);
    }
}

void dict_cache_garbage_collect(const GPtrArray *active_paths) {
    if (!active_paths) return;

    GHashTable *active_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < active_paths->len; i++) {
        const char *path = g_ptr_array_index(active_paths, i);
        if (path) g_hash_table_add(active_keys, dict_cache_key_for(path));
    }

    dict_cache_collect_dir("dicts", active_keys);
    dict_cache_collect_dir("fts", active_keys);
    dict_cache_collect_dir("hw", active_keys);

    g_hash_table_unref(active_keys);
}
