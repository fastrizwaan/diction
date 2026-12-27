#include "flat-index.h"
#include "dict-cache.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <glib.h>
#include <sqlite3.h>
#include <stdio.h>

/* ── Path helper ─────────────────────────────────────────── */

char* dict_hw_index_path_for(const char *dict_path)
{
    if (!dict_path) return NULL;
    char *hash = dict_cache_key_for(dict_path);
    const char *base = dict_cache_base_dir();
    char *path = g_build_filename(base, "diction", "hw", hash, NULL);
    g_free(hash);
    return path;
}


/* ── Headword normalisation helpers ──────────────────────── */

static gboolean is_escapable_char(char c) {
    return c != '\0' && strchr(" {}~\\@#()[]<>;", c) != NULL;
}

static size_t brace_tag_len(const char *s, size_t max_len) {
    static const char *pats[] = {"{*}","{·}","{ˈ}","{ˌ}","{[']}","{[/']}"};
    if (!s || max_len == 0 || s[0] != '{') return 0;
    for (guint i = 0; i < G_N_ELEMENTS(pats); i++) {
        size_t l = strlen(pats[i]);
        if (l <= max_len && memcmp(s, pats[i], l) == 0) return l;
    }
    return 0;
}

static size_t skip_dsl_noise(const char *s, size_t max_len, bool raw) {
    if (max_len == 0) return 0;
    gunichar ch = g_utf8_get_char_validated(s, max_len);
    if (ch == (gunichar)-1 || ch == (gunichar)-2) return 1;
    size_t cl = g_utf8_skip[*(unsigned char*)s];

    if (ch == '{') { size_t t = brace_tag_len(s, max_len); if (t) return t; if (raw) return 1; }
    if (raw && ch == '}') return 1;

    if (ch == '<') {
        const char *end_tag = memchr(s, '>', max_len);
        if (end_tag) return (end_tag - s) + 1;
    }

    if (g_unichar_isspace(ch) || ch == '*' ||
        ch == 0x00B7 || ch == 0x02C8 || ch == 0x02CC ||
        ch == 0x2018 || ch == 0x2019 || ch == 0x201C || ch == 0x201D ||
        ch == '(' || ch == ')' || ch == '[' || ch == ']' ||
        ch == '-' || ch == '\'' || ch == '`' || ch == '"' ||
        ch == ';' || ch == ':' || ch == '.' || ch == ',' ||
        ch == '!' || ch == '?' || ch == '_' || ch == '/' ||
        ch == '|' || ch == '~' ||
        ch == 0x00B9 || ch == 0x00B2 || ch == 0x00B3 || /* Superscript 1, 2, 3 */
        (ch >= 0x2070 && ch <= 0x2079) ||               /* Superscript 0, 4-9 */
        g_unichar_type(ch) == G_UNICODE_NON_SPACING_MARK)
        return cl;
    return 0;
}

static gunichar base_unichar(gunichar ch) {
    gunichar d[8];
    if (g_unichar_fully_decompose(ch, FALSE, d, 8) > 0)
        return g_unichar_tolower(d[0]);
    return g_unichar_tolower(ch);
}

int compare_dsl_internal(const char *a, size_t la, bool a_raw,
                         const char *b, size_t lb, bool b_raw)
{
    size_t i = 0, j = 0, sk;
    while (i < la || j < lb) {
        while (i < la && (sk = skip_dsl_noise(a+i, la-i, a_raw)) > 0) i += sk;
        while (j < lb && (sk = skip_dsl_noise(b+j, lb-j, b_raw)) > 0) j += sk;
        if (i == la || j == lb) break;

        gunichar ca, cb; size_t laa, lbb;
        if (a[i]=='\\' && i+1<la && is_escapable_char(a[i+1])) { i++; }
        ca = g_utf8_get_char_validated(a+i, la-i);
        laa = (ca!=(gunichar)-1 && ca!=(gunichar)-2) ? g_utf8_skip[*(unsigned char*)(a+i)] : 1; i += laa;

        if (b[j]=='\\' && j+1<lb && is_escapable_char(b[j+1])) { j++; }
        cb = g_utf8_get_char_validated(b+j, lb-j);
        lbb = (cb!=(gunichar)-1 && cb!=(gunichar)-2) ? g_utf8_skip[*(unsigned char*)(b+j)] : 1; j += lbb;

        int d = (int)base_unichar(ca) - (int)base_unichar(cb);
        if (d != 0) return d;
    }
    while (i < la && (sk = skip_dsl_noise(a+i, la-i, a_raw)) > 0) i += sk;
    while (j < lb && (sk = skip_dsl_noise(b+j, lb-j, b_raw)) > 0) j += sk;
    if (i == la && j == lb) return 0;
    return (i == la) ? -1 : 1;
}

int compare_dsl_agnostic(const char *raw, size_t raw_len,
                         const char *clean, size_t clean_len)
{
    return compare_dsl_internal(raw, raw_len, true, clean, clean_len, false);
}

int compare_headword(const char *data, const FlatTreeEntry *e,
                     const char *query, size_t qlen)
{
    return compare_dsl_agnostic(data + e->h_off, e->h_len, query, qlen);
}

void build_norm_key_gstring(const char *raw, size_t raw_len, GString *o)
{
    g_string_truncate(o, 0);
    size_t i = 0, sk;
    while (i < raw_len) {
        sk = skip_dsl_noise(raw+i, raw_len-i, true);
        if (sk > 0) { i += sk; continue; }
        if (raw[i]=='\\' && i+1<raw_len && is_escapable_char(raw[i+1])) i++;
        gunichar ch = g_utf8_get_char_validated(raw+i, raw_len-i);
        size_t cl;
        if (ch == (gunichar)-1 || ch == (gunichar)-2) { cl=1; i+=cl; continue; }
        cl = g_utf8_skip[*(unsigned char*)(raw+i)]; i += cl;
        gunichar base = base_unichar(ch);
        char utf[6]; int l = g_unichar_to_utf8(base, utf);
        g_string_append_len(o, utf, l);
    }
}

char* build_norm_key(const char *raw, size_t raw_len, size_t *out_len)
{
    GString *o = g_string_sized_new(raw_len);
    build_norm_key_gstring(raw, raw_len, o);
    *out_len = o->len;
    return g_string_free(o, FALSE);
}


bool flat_index_key_has_prefix(const char *raw, size_t raw_len, const char *prefix)
{
    size_t key_len = 0, prefix_len = 0;
    char *key = build_norm_key(raw, raw_len, &key_len);
    char *norm_prefix = build_norm_key(prefix, strlen(prefix), &prefix_len);
    /* Without letters nothing is left to compare; only equal keys belong together */
    bool match = (prefix_len > 0 || key_len == 0) && key_len >= prefix_len && memcmp(key, norm_prefix, prefix_len) == 0;
    g_free(key);
    g_free(norm_prefix);
    return match;
}


/* ── Alias matching ──────────────────────────────────────── */

static bool has_alias_sep(const char *raw, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (raw[i]==';' && (i==0 || raw[i-1]!='\\')) return true;
    return false;
}

static int compare_prefix_raw_segment(const char *raw, size_t raw_len,
                                       const char *prefix, size_t plen)
{
    size_t r = 0, p = 0, sk;
    while (r < raw_len && p < plen) {
        while (r < raw_len && (sk = skip_dsl_noise(raw+r, raw_len-r, true)) > 0) r += sk;
        while (p < plen && (sk = skip_dsl_noise(prefix+p, plen-p, false)) > 0) p += sk;
        if (r == raw_len || p == plen) break;

        gunichar cr, cp; size_t lr, lp;
        if (raw[r]=='\\' && r+1<raw_len && is_escapable_char(raw[r+1])) { r++; }
        cr = g_utf8_get_char_validated(raw+r, raw_len-r);
        lr = (cr!=(gunichar)-1 && cr!=(gunichar)-2) ? g_utf8_skip[*(unsigned char*)(raw+r)] : 1; r += lr;

        cp = g_utf8_get_char_validated(prefix+p, plen-p);
        lp = (cp!=(gunichar)-1 && cp!=(gunichar)-2) ? g_utf8_skip[*(unsigned char*)(prefix+p)] : 1; p += lp;

        int d = (int)base_unichar(cr) - (int)base_unichar(cp);
        if (d != 0) return d;
    }
    if (p == plen) return 0;
    return (r == raw_len) ? -1 : 1;
}

static bool raw_headword_matches_alias_segment(const char *raw, size_t raw_len,
                                                const char *query, size_t qlen,
                                                bool prefix_mode)
{
    if (!raw || !query || qlen == 0 || !has_alias_sep(raw, raw_len))
        return false;

    size_t seg_start = 0;
    for (size_t i = 0; i <= raw_len; i++) {
        bool at_end = (i == raw_len);
        bool at_sep = (!at_end && raw[i] == ';' && (i == 0 || raw[i-1] != '\\'));
        if (!at_end && !at_sep) continue;
        size_t seg_len = i - seg_start;
        if (seg_len > 0) {
            bool matched = prefix_mode
                ? (compare_prefix_raw_segment(raw + seg_start, seg_len, query, qlen) == 0)
                : (compare_dsl_agnostic(raw + seg_start, seg_len, query, qlen) == 0);
            if (matched) return true;
        }
        seg_start = i + 1;
    }
    return false;
}

bool flat_index_entry_matches_query(const char *data, const FlatTreeEntry *e,
                                    const char *query, size_t qlen)
{
    if (!data || !e || !query) return false;
    if (compare_dsl_agnostic(data+e->h_off, e->h_len, query, qlen) == 0) return true;
    return raw_headword_matches_alias_segment(data+e->h_off, e->h_len, query, qlen, false);
}

bool flat_index_entry_matches_prefix(const char *data, const FlatTreeEntry *e,
                                     const char *prefix, size_t plen)
{
    if (!data || !e || !prefix) return false;
    return compare_prefix_raw_segment(data+e->h_off, e->h_len, prefix, plen) == 0 ||
           raw_headword_matches_alias_segment(data+e->h_off, e->h_len, prefix, plen, true);
}


/* ── SQLite setup ────────────────────────────────────────── */

static void apply_pragmas(sqlite3 *db)
{
    sqlite3_exec(db,
        "PRAGMA journal_mode = WAL;"
        "PRAGMA synchronous  = OFF;"
        "PRAGMA cache_size   = -2048;" /* 2MB cache per dict */
        "PRAGMA temp_store   = MEMORY;"
        "PRAGMA mmap_size    = 268435456;" /* 256MB mmap */
        "PRAGMA query_only   = ON;",
        NULL, NULL, NULL);
}

/* ── Public API ──────────────────────────────────────────── */


FlatIndex* flat_index_open(const char *db_path)
{
    if (!db_path) return NULL;

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return NULL;
    }
    apply_pragmas(db);

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM entries;", -1, &st, NULL) != SQLITE_OK || !st) {
        if (st) sqlite3_finalize(st);
        sqlite3_close(db);
        return NULL;
    }
    if (sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st); sqlite3_close(db); return NULL;
    }
    size_t n = (size_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    FlatIndex *idx = g_new0(FlatIndex, 1);
    idx->count   = n;
    idx->db_path = g_strdup(db_path);
    idx->db      = db;
    g_mutex_init(&idx->mutex);
    idx->metadata = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_bytes_unref);

    /* Read metadata */
    {
        sqlite3_stmt *mst = NULL;
        if (sqlite3_prepare_v2(db, "SELECT key, value FROM metadata;", -1, &mst, NULL) == SQLITE_OK) {
            while (sqlite3_step(mst) == SQLITE_ROW) {
                const char *key = (const char*)sqlite3_column_text(mst, 0);
                const void *val = sqlite3_column_blob(mst, 1);
                int len = sqlite3_column_bytes(mst, 1);
                if (key && val) {
                    /* Ensure string metadata is null-terminated by copying to a temporary buffer */
                    char *tmp = g_malloc(len + 1);
                    memcpy(tmp, val, len);
                    tmp[len] = '\0';
                    g_hash_table_insert(idx->metadata, g_strdup(key), g_bytes_new_take(tmp, (size_t)len + 1));
                }
            }
            sqlite3_finalize(mst);
        }
    }

    if (sqlite3_prepare_v2(db, "SELECT rowid-1 FROM entries WHERE normalized = ? ORDER BY rowid ASC LIMIT 1;", -1, (sqlite3_stmt**)&idx->stmt_search, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT headword, d_off, d_len FROM entries WHERE rowid = ?+1;", -1, (sqlite3_stmt**)&idx->stmt_get, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT rowid-1 FROM entries WHERE normalized >= ? ORDER BY normalized, rowid LIMIT 1;", -1, (sqlite3_stmt**)&idx->stmt_prefix, NULL) != SQLITE_OK) {
        flat_index_close(idx);
        return NULL;
    }

    return idx;
}

const char* flat_index_get_metadata(const FlatIndex *idx, const char *key) {
    if (!idx || !idx->metadata || !key) return NULL;
    GBytes *b = g_hash_table_lookup(idx->metadata, key);
    if (!b) return NULL;
    return g_bytes_get_data(b, NULL);
}

void flat_index_set_source_path(FlatIndex *idx, const char *path) {
    if (!idx || !idx->metadata || !path) return;
    g_hash_table_insert(idx->metadata, g_strdup("source_path"), g_bytes_new(path, strlen(path) + 1));
}

const void* flat_index_get_metadata_blob(const FlatIndex *idx, const char *key, size_t *out_len) {
    if (!idx || !idx->metadata || !key) return NULL;
    GBytes *b = g_hash_table_lookup(idx->metadata, key);
    if (!b) return NULL;
    return g_bytes_get_data(b, out_len);
}

void flat_index_close(FlatIndex *idx)
{
    if (!idx) return;
    if (idx->db) {
        sqlite3_finalize((sqlite3_stmt*)idx->stmt_search);
        sqlite3_finalize((sqlite3_stmt*)idx->stmt_get);
        sqlite3_finalize((sqlite3_stmt*)idx->stmt_prefix);
        sqlite3_close((sqlite3*)idx->db);
    }
    g_mutex_clear(&idx->mutex);
    if (idx->metadata) g_hash_table_unref(idx->metadata);
    g_free(idx->entries);
    g_free(idx->sorted_ids);
    g_free(idx->norm_keys);
    g_free(idx->norm_buf);
    g_free(idx->headword_buf);
    g_free(idx->db_path);
    g_free(idx);
}

static inline const char* entry_norm(const FlatIndex *idx, size_t i, size_t *len) {
    *len = idx->norm_keys[i].len;
    return idx->norm_buf + idx->norm_keys[i].off;
}

static int cmp_norm(const FlatIndex *idx, size_t i,
                    const char *q, size_t ql) {
    size_t el; const char *e = entry_norm(idx, i, &el);
    size_t ml = el < ql ? el : ql;
    int d = memcmp(e, q, ml);
    if (d) return d;
    if (el < ql) return -1;
    if (el > ql) return  1;
    return 0;
}

static int cmp_norm_prefix(const FlatIndex *idx, size_t i,
                           const char *p, size_t pl) {
    size_t el; const char *e = entry_norm(idx, i, &el);
    size_t ml = el < pl ? el : pl;
    int d = memcmp(e, p, ml);
    if (d) return d;
    if (el < pl) return -1;
    return 0;
}

static size_t search_exact(const FlatIndex *idx, const char *query)
{
    size_t ql = strlen(query);
    size_t nml = 0;
    char *nm = build_norm_key(query, ql, &nml);

    if (idx->is_loaded) {
        size_t lo = 0, hi = idx->count, res = (size_t)-1;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            int c = cmp_norm(idx, mid, nm, nml);
            if (c < 0)      lo = mid + 1;
            else if (c > 0) hi = mid;
            else            { res = mid; hi = mid; }
        }
        g_free(nm);
        return res;
    } else {
        size_t res = (size_t)-1;
        sqlite3_stmt *st = (sqlite3_stmt*)idx->stmt_search;
        g_mutex_lock((GMutex*)&idx->mutex);
        sqlite3_reset(st);
        sqlite3_bind_text(st, 1, nm, (int)nml, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            res = (size_t)sqlite3_column_int64(st, 0);
        }
        g_mutex_unlock((GMutex*)&idx->mutex);
        g_free(nm);
        return res;
    }
}

static size_t search_prefix(const FlatIndex *idx, const char *prefix)
{
    size_t pl = strlen(prefix);
    if (pl == 0) return 0;
    size_t nml = 0;
    char *nm = build_norm_key(prefix, pl, &nml);

    if (idx->is_loaded) {
        size_t lo = 0, hi = idx->count, res = (size_t)-1;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            int c = cmp_norm_prefix(idx, mid, nm, nml);
            if (c < 0)      lo = mid + 1;
            else if (c > 0) hi = mid;
            else            { res = mid; hi = mid; }
        }
        g_free(nm);
        return res;
    } else {
        size_t res = (size_t)-1;
        sqlite3_stmt *st = (sqlite3_stmt*)idx->stmt_prefix;
        g_mutex_lock((GMutex*)&idx->mutex);
        sqlite3_reset(st);
        sqlite3_bind_text(st, 1, nm, (int)nml, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            res = (size_t)sqlite3_column_int64(st, 0);
        }
        g_mutex_unlock((GMutex*)&idx->mutex);
        g_free(nm);
        return res;
    }
}

size_t flat_index_search(const FlatIndex *idx, const char *query)
{
    if (!idx || idx->count == 0 || !query)
        return (size_t)-1;
    
    /* First try exact match (fast) */
    size_t r = search_exact(idx, query);
    if (r != (size_t)-1) return r;

    /* If not found, try a linear scan for aliases if the index headwords are loaded in memory. */
    if (idx->is_loaded && idx->headword_buf) {
        size_t ql = strlen(query);
        for (size_t i = 0; i < idx->count; i++) {
            const FlatTreeEntry *e = flat_index_get(idx, i);
            if (flat_index_entry_matches_query(idx->headword_buf, e, query, ql)) {
                return i;
            }
        }
    }

    return (size_t)-1;
}

size_t flat_index_search_fast(const FlatIndex *idx, const char *query)
{
    if (!idx || idx->count == 0 || !query)
        return (size_t)-1;
    return search_exact(idx, query);
}

size_t flat_index_search_prefix(const FlatIndex *idx, const char *prefix)
{
    if (!idx || idx->count == 0 || !prefix)
        return (size_t)-1;

    size_t r = search_prefix(idx, prefix);
    if (r != (size_t)-1) return r;

    /* Linear scan for prefix alias matching if headwords are loaded in memory */
    if (idx->is_loaded && idx->headword_buf) {
        size_t pl = strlen(prefix);
        for (size_t i = 0; i < idx->count; i++) {
            const FlatTreeEntry *e = flat_index_get(idx, i);
            if (flat_index_entry_matches_prefix(idx->headword_buf, e, prefix, pl)) {
                return i;
            }
        }
    }

    return (size_t)-1;
}

size_t flat_index_search_prefix_fast(const FlatIndex *idx, const char *prefix)
{
    if (!idx || idx->count == 0 || !prefix)
        return (size_t)-1;
    return search_prefix(idx, prefix);
}

bool flat_index_get_entry(const FlatIndex *idx, size_t pos, FlatTreeEntry *out_entry)
{
    if (!idx || !out_entry || pos >= idx->count) return false;
    if (idx->is_loaded) {
        *out_entry = idx->entries[pos];
        return true;
    }

    sqlite3_stmt *st = (sqlite3_stmt*)idx->stmt_get;
    if (!st) return false;
    g_mutex_lock((GMutex*)&idx->mutex);
    sqlite3_reset(st);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)pos);
    if (sqlite3_step(st) == SQLITE_ROW) {
        out_entry->d_off = (uint64_t)sqlite3_column_int64(st, 1);
        out_entry->d_len = (uint32_t)sqlite3_column_int64(st, 2);
        out_entry->h_off = 0;
        out_entry->h_len = (uint32_t)sqlite3_column_bytes(st, 0);
        g_mutex_unlock((GMutex*)&idx->mutex);
        return true;
    }
    g_mutex_unlock((GMutex*)&idx->mutex);
    return false;
}

#define FLAT_INDEX_TL_RING_SIZE 16
typedef struct {
    FlatTreeEntry entries[FLAT_INDEX_TL_RING_SIZE];
    uint32_t next_idx;
} FlatIndexThreadRing;

const FlatTreeEntry* flat_index_get(const FlatIndex *idx, size_t pos)
{
    if (!idx || pos >= idx->count) return NULL;
    if (idx->is_loaded) return &idx->entries[pos];

    /* Fetch on demand from SQLite using a thread-local ring buffer.
     * A ring buffer ensures that multiple entries retrieved concurrently
     * within the same thread (e.g., in qsort comparators or pairwise operations)
     * remain independent and valid without memory corruption. */
    static GPrivate ring_private = G_PRIVATE_INIT(g_free);
    FlatIndexThreadRing *ring = g_private_get(&ring_private);
    if (!ring) {
        ring = g_new0(FlatIndexThreadRing, 1);
        g_private_set(&ring_private, ring);
    }

    FlatTreeEntry *te = &ring->entries[ring->next_idx++ % FLAT_INDEX_TL_RING_SIZE];
    if (flat_index_get_entry(idx, pos, te)) {
        return te;
    }
    return NULL;
}

char* flat_index_get_headword(const FlatIndex *idx, size_t pos, size_t *out_len)
{
    if (!idx || pos >= idx->count) return NULL;
    if (idx->is_loaded) {
        if (out_len) *out_len = idx->entries[pos].h_len;
        return g_strndup(idx->headword_buf + idx->entries[pos].h_off, idx->entries[pos].h_len);
    }

    sqlite3_stmt *st = (sqlite3_stmt*)idx->stmt_get;
    g_mutex_lock((GMutex*)&idx->mutex);
    sqlite3_reset(st);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)pos);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *hw = (const char*)sqlite3_column_text(st, 0);
        int hw_len = sqlite3_column_bytes(st, 0);
        if (out_len) *out_len = (size_t)hw_len;
        char *res = g_strndup(hw, (size_t)hw_len);
        g_mutex_unlock((GMutex*)&idx->mutex);
        return res;
    }
    g_mutex_unlock((GMutex*)&idx->mutex);
    return NULL;
}

const FlatTreeEntry* flat_index_successor(const FlatIndex *idx, size_t pos)
{
    return flat_index_get(idx, pos + 1);
}

const FlatTreeEntry* flat_index_random(const FlatIndex *idx)
{
    if (!idx || idx->count == 0) return NULL;
    return flat_index_get(idx, (size_t)rand() % idx->count);
}

size_t flat_index_count(const FlatIndex *idx)
{
    return idx ? idx->count : 0;
}

bool flat_index_validate(const FlatIndex *idx)
{
    if (!idx) return false;
    return true;
}
