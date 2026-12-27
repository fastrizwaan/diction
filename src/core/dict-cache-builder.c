#include "dict-cache-builder.h"
#include "dict-cache.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sqlite3.h>
#include <errno.h>
#include <glib/gstdio.h>

struct DictCacheBuilder {
    char *cache_path; /* final destination */
    char *tmp_path;   /* written here, renamed by finalize */
    FILE *file;
    FILE *defs_file;
    DictCacheHeader header;
    DictCacheHeader defs_header;
    DictChunkWriter *writer;
    uint64_t headwords_len;
};

DictCacheBuilder* dict_cache_builder_new(const char *cache_path, uint64_t entry_count) {
    char *tmp_path = dict_cache_temp_path_for(cache_path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        g_free(tmp_path);
        return NULL;
    }

    DictCacheBuilder *b = g_new0(DictCacheBuilder, 1);
    b->cache_path = g_strdup(cache_path);
    b->tmp_path = tmp_path;
    b->file = f;
    /* Next to the cache rather than in /tmp, which is often held in memory. */
    char *defs_path = g_strconcat(tmp_path, ".defs", NULL);
    b->defs_file = fopen(defs_path, "w+b");
    g_unlink(defs_path);
    g_free(defs_path);
    if (!b->defs_file) {
        fclose(f);
        g_unlink(tmp_path);
        g_free(tmp_path);
        g_free(b->cache_path);
        g_free(b);
        return NULL;
    }

    b->header.magic[0] = 'D'; b->header.magic[1] = 'C'; b->header.magic[2] = 'M'; b->header.magic[3] = 'P';
    b->header.version = DICT_CACHE_VERSION;
    b->header.entry_count = entry_count;
    b->header.headwords_off = sizeof(DictCacheHeader);
    b->defs_header = b->header;
    
    /* Placeholder for header */
    fwrite(&b->header, sizeof(DictCacheHeader), 1, f);
    fwrite(&b->defs_header, sizeof(DictCacheHeader), 1, b->defs_file);
    
    b->writer = dict_chunk_writer_new(b->defs_file, &b->defs_header);
    
    return b;
}

void dict_cache_builder_add_headword(DictCacheBuilder *b, const char *word, size_t len, uint64_t *out_off) {
    *out_off = b->header.headwords_off + b->headwords_len;
    fwrite(word, 1, len, b->file);
    fwrite("\n", 1, 1, b->file);
    b->headwords_len += (len + 1);
}

void dict_cache_builder_add_definition(DictCacheBuilder *b, const char *data, size_t len, uint64_t *out_off) {
    dict_chunk_writer_append_definition(b->writer, data, len, out_off);
}

void dict_cache_builder_flush(DictCacheBuilder *b) {
    if (b && b->file) fflush(b->file);
}

/* Publish the finished file. Until this point nothing exists at cache_path, so an
 * interrupted build or a full disk cannot leave a truncated cache behind, and a
 * process that has the previous cache mapped keeps its own copy. */
static void dict_cache_builder_publish(DictCacheBuilder *b) {
    if (fflush(b->file) != 0 || ferror(b->file) || ferror(b->defs_file) ||
        g_rename(b->tmp_path, b->cache_path) != 0) {
        fprintf(stderr, "[CACHE] Failed to write %s: %s\n", b->cache_path, g_strerror(errno));
        return;
    }
    g_clear_pointer(&b->tmp_path, g_free);
}

void dict_cache_builder_finalize(DictCacheBuilder *b, FlatTreeEntry *entries, uint64_t actual_count) {
    if (!b || !b->file) return;

    b->header.entry_count = actual_count;
    b->header.headwords_len = b->headwords_len;

    dict_chunk_writer_finalize(b->writer);
    b->header.total_uncompressed_size = b->defs_header.total_uncompressed_size;
    b->header.chunk_count = b->defs_header.chunk_count;

    uint64_t chunk_base = (uint64_t)ftell(b->file);

    if (b->defs_header.chunk_table_off > sizeof(DictCacheHeader)) {
        char buf[65536];
        uint64_t remaining = b->defs_header.chunk_table_off - sizeof(DictCacheHeader);
        fseek(b->defs_file, sizeof(DictCacheHeader), SEEK_SET);
        while (remaining > 0) {
            size_t want = (remaining < sizeof(buf)) ? (size_t)remaining : sizeof(buf);
            size_t got = fread(buf, 1, want, b->defs_file);
            if (got == 0) break;
            fwrite(buf, 1, got, b->file);
            remaining -= got;
        }
    }
    
    b->header.chunk_table_off = (uint64_t)ftell(b->file);

    if (b->defs_header.chunk_count > 0) {
        uint64_t *chunk_offsets = g_new0(uint64_t, (size_t)b->defs_header.chunk_count);
        fseek(b->defs_file, (long)b->defs_header.chunk_table_off, SEEK_SET);
        if (fread(chunk_offsets, sizeof(uint64_t), (size_t)b->defs_header.chunk_count, b->defs_file) == (size_t)b->defs_header.chunk_count) {
            for (uint64_t i = 0; i < b->defs_header.chunk_count; i++) {
                if (chunk_offsets[i] >= sizeof(DictCacheHeader)) {
                    chunk_offsets[i] = chunk_base + (chunk_offsets[i] - sizeof(DictCacheHeader));
                }
            }
            fwrite(chunk_offsets, sizeof(uint64_t), (size_t)b->defs_header.chunk_count, b->file);
        }
        g_free(chunk_offsets);
    }

    uint64_t index_off = (uint64_t)ftell(b->file);
    fwrite(entries, sizeof(FlatTreeEntry), b->header.entry_count, b->file);
    
    b->header.index_off = index_off;
    
    fseek(b->file, 0, SEEK_SET);
    fwrite(&b->header, sizeof(DictCacheHeader), 1, b->file);
    dict_cache_builder_publish(b);
}

void dict_cache_builder_finalize_index_only(DictCacheBuilder *b, FlatTreeEntry *entries, uint64_t actual_count, uint32_t source_encoding, const char *stardict_sts) {
    if (!b || !b->file) return;

    b->header.entry_count = actual_count;
    b->header.headwords_len = b->headwords_len;
    b->header.source_encoding = source_encoding;

    if (stardict_sts) {
        strncpy(b->header.stardict_sts, stardict_sts, sizeof(b->header.stardict_sts) - 1);
        b->header.stardict_sts[sizeof(b->header.stardict_sts) - 1] = '\0';
    } else {
        memset(b->header.stardict_sts, 0, sizeof(b->header.stardict_sts));
    }

    /* No compressed definition chunks. */
    b->header.total_uncompressed_size = 0;
    b->header.chunk_count = 0;
    b->header.chunk_table_off = 0;

    /* Write the sorted flat tree entries directly after the headwords */
    uint64_t index_off = (uint64_t)ftell(b->file);
    fwrite(entries, sizeof(FlatTreeEntry), b->header.entry_count, b->file);
    
    b->header.index_off = index_off;
    
    /* Rewrite header */
    fseek(b->file, 0, SEEK_SET);
    fwrite(&b->header, sizeof(DictCacheHeader), 1, b->file);
    dict_cache_builder_publish(b);
}

void dict_cache_builder_free(DictCacheBuilder *b) {
    if (b) {
        dict_chunk_writer_free(b->writer);
        if (b->file) fclose(b->file);
        if (b->defs_file) fclose(b->defs_file);
        if (b->tmp_path) g_unlink(b->tmp_path);
        g_free(b->tmp_path);
        g_free(b->cache_path);
        g_free(b);
    }
}

/* ── SQLite headword index builder ───────────────────────── */

#define HW_BATCH_SIZE 50000

struct DictHwBuilder {
    char         *tmp_path;  /* written here, renamed by finalize */
    gboolean      failed;
    sqlite3      *db;
    sqlite3_stmt *insert_stmt;
    sqlite3_stmt *meta_stmt;
    sqlite3_stmt *meta_blob_stmt;
    char         *db_path;
    int           batch_count;
    gboolean      in_txn;
    GString      *norm_str;
};

static gboolean hw_begin(DictHwBuilder *b) {
    if (b->in_txn) return TRUE;
    if (sqlite3_exec(b->db, "BEGIN;", NULL, NULL, NULL) != SQLITE_OK) return FALSE;
    b->in_txn = TRUE;
    return TRUE;
}

static void hw_close_db(DictHwBuilder *b) {
    if (!b->db) return;
    if (b->in_txn) sqlite3_exec(b->db, "ROLLBACK;", NULL, NULL, NULL);
    b->in_txn = FALSE;
    g_clear_pointer(&b->insert_stmt, sqlite3_finalize);
    g_clear_pointer(&b->meta_stmt, sqlite3_finalize);
    g_clear_pointer(&b->meta_blob_stmt, sqlite3_finalize);
    sqlite3_close(b->db);
    b->db = NULL;
}

DictHwBuilder* dict_hw_builder_new(const char *db_path) {
    char *dir = g_path_get_dirname(db_path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    
    DictHwBuilder *b = g_new0(DictHwBuilder, 1);
    b->db_path  = g_strdup(db_path);
    b->tmp_path = dict_cache_temp_path_for(db_path);
    b->norm_str = g_string_sized_new(128);
    g_unlink(b->tmp_path);

    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(b->tmp_path, &db,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                             NULL);
    b->db = db;
    if (rc != SQLITE_OK) goto fail;

    sqlite3_exec(db,
        "PRAGMA journal_mode = OFF;"
        "PRAGMA synchronous  = OFF;"
        "PRAGMA cache_size   = -65536;" /* 64MB cache for building */
        "PRAGMA locking_mode = EXCLUSIVE;",
        NULL, NULL, NULL);

    const char *schema =
        "CREATE TEMP TABLE staged ("
        "  id INTEGER PRIMARY KEY,"
        "  headword TEXT NOT NULL,"
        "  normalized TEXT NOT NULL,"
        "  d_off INTEGER NOT NULL,"
        "  d_len INTEGER NOT NULL"
        ");"
        "CREATE TABLE entries ("
        "  id INTEGER PRIMARY KEY,"
        "  headword TEXT NOT NULL,"
        "  normalized TEXT NOT NULL,"
        "  d_off INTEGER NOT NULL,"
        "  d_len INTEGER NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS metadata ("
        "  key TEXT PRIMARY KEY,"
        "  value TEXT NOT NULL"
        ");";
    if (sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK) goto fail;

    if (sqlite3_prepare_v2(db,
            "INSERT INTO staged(headword, normalized, d_off, d_len) "
            "VALUES (?, ?, ?, ?);",
            -1, &b->insert_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO metadata(key, value) VALUES (?, ?);",
            -1, &b->meta_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO metadata(key, value) VALUES (?, ?);",
            -1, &b->meta_blob_stmt, NULL) != SQLITE_OK) {
        goto fail;
    }

    hw_begin(b);
    return b;

fail:
    fprintf(stderr, "[HW] cannot create %s: %s\n", b->tmp_path, db ? sqlite3_errmsg(db) : "out of memory");
    dict_hw_builder_free(b);
    return NULL;
}

void dict_hw_builder_add(DictHwBuilder *b,
                         const char *headword, size_t hw_len,
                         uint64_t d_off, uint32_t d_len)
{
    if (!b || !b->insert_stmt) return;

    build_norm_key_gstring(headword, hw_len, b->norm_str);

    sqlite3_reset(b->insert_stmt);
    sqlite3_bind_text(b->insert_stmt, 1, headword, (int)hw_len, SQLITE_TRANSIENT);
    sqlite3_bind_text(b->insert_stmt, 2, b->norm_str->str, (int)b->norm_str->len, SQLITE_TRANSIENT);
    sqlite3_bind_int64(b->insert_stmt, 3, (sqlite3_int64)d_off);
    sqlite3_bind_int64(b->insert_stmt, 4, (sqlite3_int64)d_len);

    if (sqlite3_step(b->insert_stmt) != SQLITE_DONE) {
        fprintf(stderr, "[HW] insert error: %s\n", sqlite3_errmsg(b->db));
        b->failed = TRUE;
    }

    b->batch_count++;
    if (b->batch_count >= HW_BATCH_SIZE) {
        if (sqlite3_exec(b->db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
            fprintf(stderr, "[HW] commit error: %s\n", sqlite3_errmsg(b->db));
            b->failed = TRUE;
        }
        b->in_txn = FALSE;
        b->batch_count = 0;
        hw_begin(b);
    }
}

void dict_hw_builder_set_metadata(DictHwBuilder *b,
                                  const char *key, const char *value)
{
    if (!b || !b->meta_stmt || !key || !value) return;
    sqlite3_reset(b->meta_stmt);
    sqlite3_bind_text(b->meta_stmt, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_text(b->meta_stmt, 2, value, -1, SQLITE_STATIC);
    if (sqlite3_step(b->meta_stmt) != SQLITE_DONE) {
        fprintf(stderr, "[HW] metadata error: %s\n", sqlite3_errmsg(b->db));
    }
}

void dict_hw_builder_set_metadata_blob(DictHwBuilder *b,
                                       const char *key, const void *data, size_t len)
{
    if (!b || !b->meta_blob_stmt || !key || !data) return;
    sqlite3_reset(b->meta_blob_stmt);
    sqlite3_bind_text(b->meta_blob_stmt, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_blob(b->meta_blob_stmt, 2, data, (int)len, SQLITE_STATIC);
    if (sqlite3_step(b->meta_blob_stmt) != SQLITE_DONE) {
        fprintf(stderr, "[HW] metadata blob error: %s\n", sqlite3_errmsg(b->db));
    }
}

gboolean dict_hw_builder_finalize(DictHwBuilder *b) {
    if (!b) return FALSE;

    /* Lookups walk positions upwards from the first hit, so ids must follow the
     * normalized order; entries sharing a key keep their source order. */
    if (!b->failed) {
        hw_begin(b);
        if (sqlite3_exec(b->db,
                "INSERT INTO entries(headword, normalized, d_off, d_len) "
                "SELECT headword, normalized, d_off, d_len FROM staged ORDER BY normalized, id;"
                "CREATE INDEX idx_norm ON entries(normalized);"
                "COMMIT;",
                NULL, NULL, NULL) != SQLITE_OK) {
            fprintf(stderr, "[HW] finalize error: %s\n", sqlite3_errmsg(b->db));
            b->failed = TRUE;
        } else {
            b->in_txn = FALSE;
        }
    }

    hw_close_db(b);
    gboolean ok = !b->failed && g_rename(b->tmp_path, b->db_path) == 0;
    dict_hw_builder_free(b);
    return ok;
}

void dict_hw_builder_free(DictHwBuilder *b) {
    if (!b) return;
    hw_close_db(b);
    g_unlink(b->tmp_path); /* already gone after a successful finalize */
    if (b->norm_str) g_string_free(b->norm_str, TRUE);
    g_free(b->tmp_path);
    g_free(b->db_path);
    g_free(b);
}

gboolean dict_hw_index_build_from_cache(const char *source_path,
                                        const FlatTreeEntry *entries, size_t count,
                                        const char *dict_name) {
    char *cache_path = dict_cache_path_for(source_path);
    char *hw_path = dict_hw_index_path_for(source_path);
    gboolean ok = FALSE;

    GMappedFile *cache = g_mapped_file_new(cache_path, FALSE, NULL);
    DictHwBuilder *hw = cache && count > 0 ? dict_hw_builder_new(hw_path) : NULL;
    if (hw) {
        const char *data = g_mapped_file_get_contents(cache);
        for (size_t i = 0; i < count; i++) {
            dict_hw_builder_add(hw, data + entries[i].h_off, entries[i].h_len,
                                entries[i].d_off, entries[i].d_len);
        }
        dict_hw_builder_set_metadata(hw, "source_path", source_path);
        if (dict_name && *dict_name) dict_hw_builder_set_metadata(hw, "dict_name", dict_name);
        ok = dict_hw_builder_finalize(hw);
    }
    if (cache) g_mapped_file_unref(cache);

    if (ok) {
        dict_cache_sync_mtime(cache_path, &source_path, 1);
        dict_cache_sync_mtime(hw_path, &source_path, 1);
    }
    g_free(cache_path);
    g_free(hw_path);
    return ok;
}
