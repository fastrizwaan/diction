#include "dict-loader.h"
#include "dict-cache.h"
#include "settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <archive.h>
#include <archive_entry.h>
#include "dict-chunked.h"
#include "dict-fts-index.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "dictzip.h"
#include "dict-dsl-scanner.h"
#include <errno.h>
#define DICT_SCAN_MAX_DEPTH 10

volatile gboolean g_emfile_hit = FALSE;

extern GMutex dict_loader_mutex;

static int ends_with_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), xl = strlen(suffix);
    if (sl < xl) return 0;
    return strcasecmp(s + sl - xl, suffix) == 0;
}

void dict_mmap_ensure_source(DictMmap *dict) {
    if (!dict || !dict->index) return;
    if (dict->source_fd >= 3 || dict->source_mmap || dict->source_dz || dict->mdx_ctx) return;
    
    g_mutex_lock(&dict_loader_mutex);
    if (dict->source_fd >= 3 || dict->source_mmap || dict->source_dz || dict->mdx_ctx) {
        g_mutex_unlock(&dict_loader_mutex);
        return;
    }

    const char *path = flat_index_get_metadata(dict->index, "source_path");
    if (!path) {
        g_mutex_unlock(&dict_loader_mutex);
        return;
    }

    if (dict->is_xdxf) {
        /* Archives are indexed from the XML extracted next to the index. */
        const char *xml_path = flat_index_get_metadata(dict->index, "xml_path");
        dict_mmap_open_source(dict, xml_path ? xml_path : path);
    } else if (ends_with_ci(path, ".dsl") || ends_with_ci(path, ".dsl.dz")) {
        dict_mmap_open_source(dict, path);
    } else if (ends_with_ci(path, ".mdx")) {
        mdx_ensure_context(dict);
    }
    g_mutex_unlock(&dict_loader_mutex);
}

void dict_mmap_ensure_resources(DictMmap *dict) {
    if (!dict || !dict->index) return;
    if (dict->resource_dir || dict->resource_reader) return;
    
    g_mutex_lock(&dict_loader_mutex);
    if (dict->resource_dir || dict->resource_reader) {
        g_mutex_unlock(&dict_loader_mutex);
        return;
    }

    const char *path = flat_index_get_metadata(dict->index, "source_path");
    if (!path) {
        g_mutex_unlock(&dict_loader_mutex);
        return;
    }
    
    if (ends_with_ci(path, ".dsl") || ends_with_ci(path, ".dsl.dz")) {
        dict->resource_dir = dsl_prepare_resource_dir(path, &dict->resource_reader);
    } else if (ends_with_ci(path, ".mdx")) {
        mdx_ensure_resources(dict);
    }
    g_mutex_unlock(&dict_loader_mutex);
}

static const char* dict_get_definition_raw(DictMmap *dict, const FlatTreeEntry *entry, size_t *out_len, char **out_to_free) {
    if (!dict || !entry) return NULL;
    dict_mmap_ensure_source(dict);
    if (out_len) *out_len = entry->d_len;
    if (out_to_free) *out_to_free = NULL;

    /* Moved up: on-the-fly extractors must intercept before source_mmap returns raw data */
    if (dict->mdx_ctx) {
        return mdx_get_definition_on_the_fly(dict, entry, out_len, out_to_free);
    }

    if (dict->is_xdxf) {
        return xdxf_get_definition_on_the_fly(dict, entry, out_len, out_to_free);
    }

    /* 1. Direct memory map read for plain source-backed dicts (e.g., .dsl, .dict) */
    if (dict->source_mmap) {
        if (entry->d_off > dict->source_size || entry->d_len > dict->source_size - entry->d_off) {
            if (out_len) *out_len = 0;
            return NULL;
        }
        if (dict->stardict_sts) {
            char *transcoded = stardict_transcode_article(dict->source_mmap + entry->d_off, entry->d_len, dict->stardict_sts);
            if (out_len) *out_len = transcoded ? strlen(transcoded) : 0;
            if (out_to_free) *out_to_free = transcoded;
            return transcoded;
        }

        if (dict->source_encoding == 1 || dict->source_encoding == 2) {
            char *utf8 = dsl_utf16_to_utf8(dict->source_mmap + entry->d_off, entry->d_len,
                                           dict->source_encoding == 2, out_len);
            if (out_to_free) *out_to_free = utf8;
            return utf8;
        }
        return dict->source_mmap + entry->d_off;
    }

    /* 2. dictzip random access for .dsl.dz / .dict.dz */
    if (dict->source_dz) {
        size_t raw_len = 0;
        unsigned char *raw = (unsigned char*)dictzip_read(dict->source_dz, entry->d_off, entry->d_len, &raw_len);
        if (!raw) return NULL;
        
        if (dict->stardict_sts) {
            char *transcoded = stardict_transcode_article((const char*)raw, raw_len, dict->stardict_sts);
            g_free(raw);
            if (out_len) *out_len = transcoded ? strlen(transcoded) : 0;
            if (out_to_free) *out_to_free = transcoded;
            return transcoded;
        }

        if (dict->source_encoding == 1 || dict->source_encoding == 2) {
            char *utf8 = dsl_utf16_to_utf8((const char*)raw, raw_len,
                                           dict->source_encoding == 2, out_len);
            g_free(raw);
            if (out_to_free) *out_to_free = utf8;
            return utf8;
        }

        if (out_len) *out_len = raw_len;
        if (out_to_free) *out_to_free = (char*)raw;
        return (char*)raw;
    }

    /* 3. Chunked self-contained format (DCMP) */
    if (dict->is_compressed && dict->chunk_reader) {
        char *decomp = dict_chunk_reader_get_definition(dict->chunk_reader, (uint64_t)entry->d_off, (uint64_t)entry->d_len);
        if (out_to_free) *out_to_free = decomp;
        return decomp;
    }

    /* 4. Fallback (if using old in-memory ->data logic) */
    if (dict->data) {
        return dict->data + entry->d_off;
    }
    return NULL;
}

const char* dict_get_definition(DictMmap *dict, const FlatTreeEntry *entry, size_t *out_len, char **out_to_free) {
    size_t raw_len = 0;
    char *raw_to_free = NULL;
    const char *raw_ptr = dict_get_definition_raw(dict, entry, &raw_len, &raw_to_free);
    
    if (!raw_ptr) {
        if (out_len) *out_len = 0;
        if (out_to_free) *out_to_free = NULL;
        return NULL;
    }
    
    if (g_utf8_validate(raw_ptr, raw_len, NULL)) {
        if (out_len) *out_len = raw_len;
        if (out_to_free) *out_to_free = raw_to_free;
        return raw_ptr;
    }
    
    /* Enforce valid UTF-8 to prevent WebKit and SQLite crashes */
    char *valid_str = g_utf8_make_valid(raw_ptr, raw_len);
    if (raw_to_free) g_free(raw_to_free);
    
    if (out_len) *out_len = strlen(valid_str);
    if (out_to_free) *out_to_free = valid_str;
    return valid_str;
}


size_t dict_search_fts(DictMmap *dict, const char *dict_path,
                       const char *query, GRegex *regex,
                       size_t start_pos, gboolean fts_enabled)
{
    if (!fts_enabled || !dict || !dict->index || !query || !regex)
        return (size_t)-1;

    /* Get FTS5 candidate entry IDs — NULL if index missing or no hit. */
    GArray *candidates = dict_fts_query_candidates(dict_path, query,
                                                   start_pos, 2000);
    if (!candidates)
        return (size_t)-1; /* no index or no FTS hit — no fallback scan */

    size_t result = (size_t)-1;
    for (guint i = 0; i < candidates->len; i++) {
        guint32 eid = g_array_index(candidates, guint32, i);
        const FlatTreeEntry *entry = flat_index_get(dict->index, (size_t)eid);
        if (!entry || entry->d_len == 0) continue;

        char *to_free = NULL;
        size_t def_len = 0;
        const char *def = dict_get_definition(dict, entry, &def_len, &to_free);
        gboolean matches = def &&
            g_regex_match_full(regex, def, (gssize)def_len, 0, 0, NULL, NULL);
        g_free(to_free);
        if (matches) {
            result = (size_t)eid;
            break;
        }
    }

    g_array_free(candidates, TRUE);
    return result;
}




/* ── helpers ─────────────────────────────────────────────── */

static char *basename_noext(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t len = dot ? (size_t)(dot - base) : strlen(base);
    return g_strndup(base, len);
}

static gboolean file_exists_at(const char *path) {
    return path && access(path, F_OK) == 0;
}

static char *dsl_family_key(const char *path) {
    if (ends_with_ci(path, ".dsl.dz")) {
        return g_strndup(path, strlen(path) - 3);
    }
    return g_strdup(path);
}

static char *dsl_preferred_variant(const char *path) {
    if (ends_with_ci(path, ".dsl.dz")) {
        return g_strdup(path);
    }
    if (ends_with_ci(path, ".dsl")) {
        char *compressed = g_strconcat(path, ".dz", NULL);
        if (file_exists_at(compressed)) {
            return compressed;
        }
        g_free(compressed);
    }
    return g_strdup(path);
}

static char *dsl_fallback_variant(const char *preferred_path) {
    if (ends_with_ci(preferred_path, ".dsl.dz")) {
        char *plain = g_strndup(preferred_path, strlen(preferred_path) - 3);
        if (file_exists_at(plain)) {
            return plain;
        }
        g_free(plain);
    } else if (ends_with_ci(preferred_path, ".dsl")) {
        char *compressed = g_strconcat(preferred_path, ".dz", NULL);
        if (file_exists_at(compressed)) {
            return compressed;
        }
        g_free(compressed);
    }
    return NULL;
}

/* ── format detection ────────────────────────────────────── */

DictFormat dict_detect_format(const char *path) {
    if (ends_with_ci(path, ".dsl.dz") || ends_with_ci(path, ".dsl"))
        return DICT_FORMAT_DSL;
    if (ends_with_ci(path, ".ifo"))
        return DICT_FORMAT_STARDICT;
    if (ends_with_ci(path, ".mdx"))
        return DICT_FORMAT_MDX;
    if (ends_with_ci(path, ".bgl"))
        return DICT_FORMAT_BGL;
    if (ends_with_ci(path, ".slob"))
        return DICT_FORMAT_SLOB;
    if (ends_with_ci(path, ".zim") || ends_with_ci(path, ".zimaa"))
        return DICT_FORMAT_ZIM;
    if (ends_with_ci(path, ".wiki"))
        return DICT_FORMAT_WIKI;
    if (ends_with_ci(path, ".xdxf") || ends_with_ci(path, ".xdxf.dz"))
        return DICT_FORMAT_XDXF;
    if (ends_with_ci(path, ".index"))
        return DICT_FORMAT_DICTD;
    if (ends_with_ci(path, ".dct"))
        return DICT_FORMAT_SDICT;
    if (ends_with_ci(path, ".tar.bz2") || ends_with_ci(path, ".tar.gz") || ends_with_ci(path, ".tar.xz") || ends_with_ci(path, ".tgz") || ends_with_ci(path, "xdxf.zip")) {
        return DICT_FORMAT_XDXF;
    }
    return DICT_FORMAT_UNKNOWN;
}

/* ── single dictionary loader ────────────────────────────── */


void dict_mmap_ensure_icon(DictMmap *dict) {
    if (!dict || dict->icon_path) return;
    
    const char *path = NULL;
    if (dict->index) {
        path = flat_index_get_metadata(dict->index, "source_path");
    }
    /* Fallback if metadata not yet loaded or for other formats */
    if (!path) return;

    const char *img_exts[] = {".png", ".ico", ".jpg", ".jpeg", ".bmp", NULL};
    char *base_no_ext = g_strdup(path);

    /* Strip double extension for compressed DSL (.dsl.dz) */
    if (ends_with_ci(base_no_ext, ".dsl.dz")) {
        base_no_ext[strlen(base_no_ext) - 7] = '\0'; /* strip ".dsl.dz" */
    } else if (ends_with_ci(base_no_ext, ".dsl")) {
        base_no_ext[strlen(base_no_ext) - 4] = '\0';
    } else {
        /* Generic: strip the last extension */
        char *dot = strrchr(base_no_ext, '.');
        if (dot) *dot = '\0';
    }
    
    /* 1. Try basename match (e.g. dictname.png / dictname.bmp) */
    for (int i = 0; img_exts[i]; i++) {
        char *icon_candidate = g_strconcat(base_no_ext, img_exts[i], NULL);
        if (g_file_test(icon_candidate, G_FILE_TEST_EXISTS)) {
            dict->icon_path = icon_candidate;
            break;
        }
        g_free(icon_candidate);
    }
    
    /* 2. Try generic names (e.g. icon.png) in the same directory */
    if (!dict->icon_path) {
        char *dir = g_path_get_dirname(path);
        const char *generic_names[] = {"icon.png", "icon.ico", "icon.jpg", "logo.png", NULL};
        for (int i = 0; generic_names[i]; i++) {
            char *icon_candidate = g_build_filename(dir, generic_names[i], NULL);
            if (g_file_test(icon_candidate, G_FILE_TEST_EXISTS)) {
                dict->icon_path = icon_candidate;
                break;
            }
            g_free(icon_candidate);
        }
        g_free(dir);
    }

    /* 3. Convert BMP/ICO to PNG */
    if (dict->icon_path) {
        gboolean is_bmp = g_str_has_suffix(dict->icon_path, ".bmp") ||
                            g_str_has_suffix(dict->icon_path, ".BMP");
        gboolean is_ico = g_str_has_suffix(dict->icon_path, ".ico") ||
                            g_str_has_suffix(dict->icon_path, ".ICO");
        if (is_bmp || is_ico) {
            char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA1, dict->icon_path, -1);
            const char *base = dict_cache_base_dir();
            char *icons_dir = g_build_filename(base, "diction", "icons", NULL);
            g_mkdir_with_parents(icons_dir, 0755);

            char *png_path = g_strdup_printf("%s/%s.png", icons_dir, hash);
            g_free(icons_dir);
            g_free(hash);

            if (!g_file_test(png_path, G_FILE_TEST_EXISTS)) {
                GError *err = NULL;
                GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(dict->icon_path, &err);
                if (pixbuf) {
                    if (!gdk_pixbuf_save(pixbuf, png_path, "png", &err, NULL)) {
                        g_clear_error(&err);
                        g_free(png_path);
                        png_path = NULL;
                    }
                    g_object_unref(pixbuf);
                } else {
                    g_clear_error(&err);
                    g_free(png_path);
                    png_path = NULL;
                }
            }

            if (png_path) {
                g_free(dict->icon_path);
                dict->icon_path = png_path;
            }
        }
    }
    g_free(base_no_ext);
}

DictMmap* dict_load_any(const char *path, DictFormat fmt, volatile gint *cancel_flag, gint expected_generation) {
    if (g_atomic_int_get((int *)&g_emfile_hit)) {
        return NULL;
    }

    char *hw_path = dict_cache_path_for(path);
    if (hw_path && dict_cache_failure_is_current(hw_path, path)) {
        g_free(hw_path);
        return NULL;
    }

    gint64 start_time = g_get_monotonic_time();
    DictMmap *dict = NULL;
    errno = 0; /* checked below; don't blame this file for an earlier error */
    switch (fmt) {
        case DICT_FORMAT_DSL:
            dict = (DictMmap*)dict_mmap_open(path, cancel_flag, expected_generation);
            break;

        case DICT_FORMAT_STARDICT:
            dict = parse_stardict(path, cancel_flag, expected_generation);
            break;

        case DICT_FORMAT_MDX:
            dict = parse_mdx_file(path, cancel_flag, expected_generation);
            break;

        case DICT_FORMAT_BGL:
            dict = parse_bgl_file(path, cancel_flag, expected_generation);
            break;
        case DICT_FORMAT_SLOB:
            dict = parse_slob_file(path, cancel_flag, expected_generation);
            break;
        case DICT_FORMAT_XDXF:
            dict = parse_xdxf_file(path, cancel_flag, expected_generation);
            break;
        case DICT_FORMAT_DICTD:
            dict = parse_dictd_file(path, cancel_flag, expected_generation);
            break;
        case DICT_FORMAT_SDICT:
            dict = parse_sdict_file(path, cancel_flag, expected_generation);
            break;
        case DICT_FORMAT_ZIM:
            dict = parse_zim_file(path, cancel_flag, expected_generation);
            break;
        case DICT_FORMAT_WIKI:
            dict = parse_wiki_file(path, cancel_flag, expected_generation);
            break;

        default:
            dict = NULL;
            break;
    }

    gint64 duration = g_get_monotonic_time() - start_time;

    if (dict) {
        if (hw_path) {
            dict_cache_clear_failure(hw_path);
        }
        fprintf(stderr, "[LOADER] SUCCESS %s loaded in %" G_GINT64_FORMAT " us\n", path, duration);
    } else {
        gboolean is_cancelled = (cancel_flag && g_atomic_int_get(cancel_flag) != expected_generation);
        if (errno == EMFILE || errno == ENFILE) {
            g_atomic_int_set((int *)&g_emfile_hit, TRUE);
            fprintf(stderr, "[LOADER] ulimit hit (EMFILE/ENFILE) loading %s. Aborting further loads.\n", path);
        } else if (!is_cancelled && hw_path) {
            const char *sources[] = { path };
            dict_cache_mark_failure(hw_path, sources, 1);
            fprintf(stderr, "[LOADER] FAILURE %s marked as failed in %" G_GINT64_FORMAT " us\n", path, duration);
        } else {
            fprintf(stderr, "[LOADER] SKIPPED %s (cancelled/emfile) in %" G_GINT64_FORMAT " us\n", path, duration);
        }
    }

    if (hw_path) {
        g_free(hw_path);
    }
    return dict;
}


/* ── directory scanner ───────────────────────────────────── */

/* State shared by all folders of one discovery run. */
typedef struct {
    GPtrArray *paths;
    GHashTable *seen_paths;     /* also holds the .dsl name of every .dsl.dz */
    GHashTable *visited_dirs;   /* "device:inode", so linked folders end */
    volatile gint *cancel_flag;
    gint expected_generation;
} CollectState;

static gboolean collect_cancelled(const CollectState *state) {
    return state->cancel_flag &&
           g_atomic_int_get(state->cancel_flag) != state->expected_generation;
}

static void collect_file(CollectState *state, const char *path) {
    DictFormat fmt = dict_detect_format(path);
    if (fmt == DICT_FORMAT_UNKNOWN) return;

    /* foo.dsl and foo.dsl.dz are the same dictionary */
    char *key = fmt == DICT_FORMAT_DSL ? dsl_family_key(path) : g_strdup(path);
    if (g_hash_table_add(state->seen_paths, key)) {
        g_ptr_array_add(state->paths,
                        fmt == DICT_FORMAT_DSL ? dsl_preferred_variant(path) : g_strdup(path));
    }
}

static gboolean collect_should_skip_dir(const char *name) {
    static const char *const skipped[] = { "node_modules", "__pycache__", "build", "dist" };
    if (ends_with_ci(name, ".files")) return TRUE; /* extracted resources */
    for (gsize i = 0; i < G_N_ELEMENTS(skipped); i++) {
        if (strcmp(name, skipped[i]) == 0) return TRUE;
    }
    return FALSE;
}

static void collect_directory(CollectState *state, const char *dirpath, int depth) {
    if (depth > DICT_SCAN_MAX_DEPTH || collect_cancelled(state)) return;

    struct stat st;
    if (stat(dirpath, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    if (!g_hash_table_add(state->visited_dirs,
                          g_strdup_printf("%llu:%llu", (unsigned long long)st.st_dev,
                                          (unsigned long long)st.st_ino))) {
        return;
    }

    DIR *dir = opendir(dirpath);
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && !collect_cancelled(state)) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        if (!g_utf8_validate(name, -1, NULL)) {
            /* Settings are stored as JSON, which cannot hold such a path */
            if (dict_detect_format(name) != DICT_FORMAT_UNKNOWN) {
                fprintf(stderr, "[LOADER] Skipping a file in %s: its name is not valid UTF-8\n", dirpath);
            }
            continue;
        }

        char *full = g_build_filename(dirpath, name, NULL);
        gboolean is_dir = ent->d_type == DT_DIR;
        gboolean is_file = ent->d_type == DT_REG;
        if (ent->d_type == DT_LNK || ent->d_type == DT_UNKNOWN) {
            is_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
            is_file = !is_dir && dict_detect_format(name) != DICT_FORMAT_UNKNOWN &&
                      stat(full, &st) == 0 && S_ISREG(st.st_mode);
        }

        if (is_dir) {
            if (!collect_should_skip_dir(name)) {
                collect_directory(state, full, depth + 1);
            }
        } else if (is_file) {
            collect_file(state, full);
        }
        g_free(full);
    }
    closedir(dir);
}

static gint compare_paths(gconstpointer a, gconstpointer b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

GPtrArray *dict_loader_collect_files(char **paths, int n_paths,
                                     volatile gint *cancel_flag, gint expected_generation) {
    CollectState state = {
        .paths = g_ptr_array_new_with_free_func(g_free),
        .seen_paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL),
        .visited_dirs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL),
        .cancel_flag = cancel_flag,
        .expected_generation = expected_generation,
    };

    for (int i = 0; i < n_paths; i++) {
        if (!paths[i] || !*paths[i]) continue;
        char *root = paths[i][0] == '~'
            ? g_build_filename(g_get_home_dir(), paths[i] + 1, NULL)
            : g_canonicalize_filename(paths[i], NULL);
        if (g_file_test(root, G_FILE_TEST_IS_DIR)) {
            collect_directory(&state, root, 0);
        } else if (file_exists_at(root)) {
            collect_file(&state, root);
        }
        g_free(root);
    }

    /* readdir() returns files in no useful order */
    g_ptr_array_sort(state.paths, compare_paths);
    g_hash_table_unref(state.seen_paths);
    g_hash_table_unref(state.visited_dirs);
    return state.paths;
}

/* Loads one discovered file, or its .dsl/.dsl.dz twin when that fails. */
static DictEntry *load_collected_file(const char *path, volatile gint *cancel_flag, gint expected_generation) {
    char *final_path = g_strdup(path);
    DictMmap *loaded = dict_load_any(path, dict_detect_format(path), cancel_flag, expected_generation);
    if (!loaded) {
        char *fallback = dsl_fallback_variant(path);
        if (fallback) {
            loaded = dict_load_any(fallback, dict_detect_format(fallback), cancel_flag, expected_generation);
            g_free(final_path);
            final_path = fallback;
        }
    }
    if (!loaded) {
        g_free(final_path);
        return NULL;
    }

    DictEntry *entry = g_new0(DictEntry, 1);
    entry->magic = 0xDEADC0DE;
    entry->ref_count = 1;
    entry->name = loaded->name && *loaded->name ? g_utf8_make_valid(loaded->name, -1)
                                                : basename_noext(final_path);
    entry->path = final_path;
    entry->dict_id = settings_make_dictionary_id(final_path);
    entry->format = dict_detect_format(final_path);
    entry->dict = loaded;
    if (loaded->icon_path) entry->icon_path = g_strdup(loaded->icon_path);
    return entry;
}

DictEntry* dict_loader_scan_directory(const char *dirpath, DictLoaderFilter filter, void *user_data) {
    char *roots[] = { (char *)dirpath };
    GPtrArray *paths = dict_loader_collect_files(roots, 1, NULL, 0);

    DictEntry *head = NULL, *tail = NULL;
    guint loaded_count = 0;
    for (guint i = 0; i < paths->len && loaded_count < MAX_DICTS; i++) {
        const char *path = g_ptr_array_index(paths, i);
        if (filter && !filter(path, user_data)) continue;

        DictEntry *entry = load_collected_file(path, NULL, 0);
        if (!entry) continue;
        if (tail) tail->next = entry;
        else head = entry;
        tail = entry;
        loaded_count++;
    }
    g_ptr_array_unref(paths);
    return head;
}

void dict_loader_scan_paths_streaming(char **paths, int n_paths, DictLoaderCallback callback, void *user_data, volatile gint *cancel_flag, gint expected_generation) {
    if (!paths || n_paths <= 0 || !callback) return;

    GPtrArray *found = dict_loader_collect_files(paths, n_paths, cancel_flag, expected_generation);

    /* Describes the file in events that have no loaded dictionary */
    DictEntry info = {0};
    info.magic = 0xDEADC0DE;
    info.ref_count = 9999;

    for (guint i = 0; i < found->len; i++) {
        info.path = g_ptr_array_index(found, i);
        info.format = dict_detect_format(info.path);
        info.name = g_path_get_basename(info.path);
        callback(&info, DICT_LOADER_EVENT_DISCOVERED, user_data);
        g_free(info.name);
    }

    guint loaded_count = 0;
    for (guint i = 0; i < found->len; i++) {
        if (cancel_flag && g_atomic_int_get(cancel_flag) != expected_generation) break;

        info.path = g_ptr_array_index(found, i);
        info.format = dict_detect_format(info.path);
        info.name = g_path_get_basename(info.path);
        callback(&info, DICT_LOADER_EVENT_STARTED, user_data);

        DictEntry *entry = loaded_count < MAX_DICTS
            ? load_collected_file(info.path, cancel_flag, expected_generation)
            : NULL;
        if (entry) {
            callback(entry, DICT_LOADER_EVENT_FINISHED, user_data);
            loaded_count++;
        } else {
            callback(&info, DICT_LOADER_EVENT_FAILED, user_data);
        }
        g_free(info.name);
    }
    g_ptr_array_unref(found);
}

void dict_entry_ref(DictEntry *entry) {
    if (!entry) return;
    if (entry->magic != 0xDEADC0DE) {
        fprintf(stderr, "[FATAL] dict_entry_ref: Invalid magic 0x%08X at %p\n", entry->magic, (void *)entry);
        return;
    }
    g_atomic_int_inc(&entry->ref_count);
}

void dict_entry_unref(DictEntry *entry) {
    if (!entry) return;
    if (entry->magic != 0xDEADC0DE) {
        fprintf(stderr, "[FATAL] dict_entry_unref: Invalid magic 0x%08X at %p\n", entry->magic, (void *)entry);
        return;
    }
    if (g_atomic_int_dec_and_test(&entry->ref_count)) {
        entry->magic = 0xD1EDD1ED;
        if (entry->dict) dict_mmap_close(entry->dict);
        g_free(entry->name);
        g_free(entry->path);
        g_free(entry->dict_id);
        g_free(entry->guessed_lang_group);
        g_free(entry->icon_path);
        g_free(entry);
    }
}

void dict_loader_free_list(DictEntry *head) {
    while (head) {
        DictEntry *next = head->next;
        dict_entry_unref(head);
        head = next;
    }
}
