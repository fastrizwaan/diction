#include "resource-reader.h"
#include <archive.h>
#include <archive_entry.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <zlib.h>
#include "dict-cache.h"

struct ResourceReader {
    char *extract_dir;
    void *backend_data;
    char* (*get_func)(ResourceReader *reader, const char *name);
    gboolean (*has_func)(ResourceReader *reader, const char *name);
    void (*close_func)(ResourceReader *reader);
};

typedef struct {
    char *name;             /* as stored in the archive */
    guint64 header_offset;  /* local file header */
    guint64 comp_size;
    guint64 size;
    guint16 method;
    gboolean direct;        /* the fields above are set and usable */
} ArchiveItem;

typedef struct {
    char *archive_path;
    GHashTable *entries; /* normalized name -> ArchiveItem, NULL until first used */
    GMutex mutex;
} ArchiveBackend;

static void archive_item_free(gpointer data) {
    ArchiveItem *item = data;
    g_free(item->name);
    g_free(item);
}

/* Normalize a resource name: lowercase, forward slashes, strip leading sep */
static char* normalize_resource_name(const char *name) {
    if (!name) return NULL;
    /* Skip leading path separators and ./ */
    while (*name == '/' || *name == '\\') name++;
    if (name[0] == '.' && (name[1] == '/' || name[1] == '\\')) name += 2;

    char *valid = g_utf8_make_valid(name, -1);
    char *result = g_utf8_strdown(valid, -1);
    g_free(valid);
    /* Normalize backslashes to forward slashes */
    for (char *p = result; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    return result;
}

static guint16 rd16(const unsigned char *p) { return (guint16)(p[0] | (p[1] << 8)); }
static guint32 rd32(const unsigned char *p) { return (guint32)rd16(p) | ((guint32)rd16(p + 2) << 16); }
static guint64 rd64(const unsigned char *p) { return (guint64)rd32(p) | ((guint64)rd32(p + 4) << 32); }

static gboolean read_at(FILE *f, guint64 offset, void *buf, size_t len) {
    return offset <= G_MAXINT64 && fseeko(f, (off_t)offset, SEEK_SET) == 0 && fread(buf, 1, len, f) == len;
}

/* Index a ZIP by its central directory. libarchive can only walk an archive from
 * the start, which takes a noticeable time per file with thousands of entries;
 * knowing the offsets makes extraction immediate. NULL if this is not a ZIP. */
static GHashTable *index_zip(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    GHashTable *entries = NULL;
    unsigned char *tail = NULL, *dir = NULL;
    if (fseeko(f, 0, SEEK_END) != 0) goto done;
    guint64 file_size = (guint64)ftello(f);

    /* End record: 22 bytes followed by a comment of at most 64 KiB. */
    size_t tail_len = (size_t)MIN(file_size, 22 + 65535);
    if (tail_len < 22) goto done;
    tail = g_malloc(tail_len);
    if (!read_at(f, file_size - tail_len, tail, tail_len)) goto done;
    gssize eocd = (gssize)tail_len - 22;
    while (eocd >= 0 && memcmp(tail + eocd, "PK\5\6", 4) != 0) eocd--;
    if (eocd < 0) goto done;

    guint64 count = rd16(tail + eocd + 10);
    guint64 dir_size = rd32(tail + eocd + 12);
    guint64 dir_offset = rd32(tail + eocd + 16);
    if ((count == 0xFFFF || dir_size == 0xFFFFFFFF || dir_offset == 0xFFFFFFFF) &&
        eocd >= 20 && memcmp(tail + eocd - 20, "PK\6\7", 4) == 0) {
        unsigned char end64[56];
        if (!read_at(f, rd64(tail + eocd - 20 + 8), end64, sizeof(end64)) ||
            memcmp(end64, "PK\6\6", 4) != 0) goto done;
        count = rd64(end64 + 32);
        dir_size = rd64(end64 + 40);
        dir_offset = rd64(end64 + 48);
    }
    if (dir_size > file_size || dir_offset > file_size - dir_size) goto done;

    dir = g_malloc(dir_size + 1);
    if (!read_at(f, dir_offset, dir, dir_size)) goto done;

    entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, archive_item_free);
    const unsigned char *p = dir, *end = dir + dir_size;
    guint64 seen = 0;
    while (end - p >= 46 && memcmp(p, "PK\1\2", 4) == 0) {
        size_t name_len = rd16(p + 28), extra_len = rd16(p + 30), comment_len = rd16(p + 32);
        if ((size_t)(end - p) < 46 + name_len + extra_len + comment_len) break;

        guint16 flags = rd16(p + 8), method = rd16(p + 10);
        guint64 comp_size = rd32(p + 20), size = rd32(p + 24), offset = rd32(p + 42);

        const unsigned char *x = p + 46 + name_len, *x_end = x + extra_len;
        while (x_end - x >= 4) {
            const unsigned char *v = x + 4;
            size_t v_len = rd16(x + 2);
            if (v_len > (size_t)(x_end - v)) break;
            const unsigned char *v_end = v + v_len;
            if (rd16(x) == 1) { /* ZIP64: only the fields that did not fit, in this order */
                if (size == 0xFFFFFFFF && v_end - v >= 8) { size = rd64(v); v += 8; }
                if (comp_size == 0xFFFFFFFF && v_end - v >= 8) { comp_size = rd64(v); v += 8; }
                if (offset == 0xFFFFFFFF && v_end - v >= 8) offset = rd64(v);
            }
            x = v_end;
        }

        if (name_len > 0 && p[46 + name_len - 1] != '/') {
            ArchiveItem *item = g_new0(ArchiveItem, 1);
            item->name = g_strndup((const char *)p + 46, name_len);
            item->header_offset = offset;
            item->comp_size = comp_size;
            item->size = size;
            item->method = method;
            item->direct = !(flags & 1) && (method == 0 || method == 8);
            g_hash_table_replace(entries, normalize_resource_name(item->name), item);
        }
        p += 46 + name_len + extra_len + comment_len;
        seen++;
    }
    /* Damaged directory: let libarchive try to recover the entries. */
    if (seen < count) g_clear_pointer(&entries, g_hash_table_destroy);

done:
    g_free(dir);
    g_free(tail);
    fclose(f);
    return entries;
}

static gboolean extract_zip_item(const char *archive_path, const ArchiveItem *item, FILE *out) {
    FILE *f = fopen(archive_path, "rb");
    if (!f) return FALSE;

    gboolean ok = FALSE;
    unsigned char header[30];
    if (!read_at(f, item->header_offset, header, sizeof(header)) || memcmp(header, "PK\3\4", 4) != 0 ||
        fseeko(f, (off_t)rd16(header + 26) + rd16(header + 28), SEEK_CUR) != 0) {
        fclose(f);
        return FALSE;
    }

    unsigned char in[32768], buf[65536];
    guint64 left = item->comp_size;
    if (item->method == 0) {
        while (left > 0) {
            size_t n = fread(in, 1, (size_t)MIN(left, sizeof(in)), f);
            if (n == 0 || fwrite(in, 1, n, out) != n) break;
            left -= n;
        }
        ok = left == 0;
    } else {
        z_stream strm = { 0 };
        int ret = inflateInit2(&strm, -MAX_WBITS);
        guint64 written = 0;
        while (ret == Z_OK && written <= item->size) {
            if (strm.avail_in == 0) {
                strm.avail_in = (uInt)fread(in, 1, (size_t)MIN(left, sizeof(in)), f);
                strm.next_in = in;
                left -= strm.avail_in;
                if (strm.avail_in == 0) break;
            }
            strm.next_out = buf;
            strm.avail_out = sizeof(buf);
            ret = inflate(&strm, Z_NO_FLUSH);
            size_t n = sizeof(buf) - strm.avail_out;
            if (fwrite(buf, 1, n, out) != n) break;
            written += n;
        }
        inflateEnd(&strm);
        ok = ret == Z_STREAM_END && written == item->size;
    }
    fclose(f);
    return ok;
}

static struct archive *open_archive(const char *path) {
    struct archive *a = archive_read_new();
    archive_read_support_format_all(a);
    archive_read_support_filter_all(a);
    if (archive_read_open_filename(a, path, 65536) != ARCHIVE_OK) {
        fprintf(stderr, "[ResourceReader] Failed to open archive: %s: %s\n", path, archive_error_string(a));
        archive_read_free(a);
        return NULL;
    }
    return a;
}

static GHashTable *index_with_libarchive(const char *path) {
    GHashTable *entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, archive_item_free);
    struct archive *a = open_archive(path);
    struct archive_entry *entry;
    while (a && archive_read_next_header(a, &entry) == ARCHIVE_OK) {
        const char *pathname = archive_entry_pathname(entry);
        if (!pathname || archive_entry_filetype(entry) == AE_IFDIR) continue;
        ArchiveItem *item = g_new0(ArchiveItem, 1);
        item->name = g_strdup(pathname);
        g_hash_table_replace(entries, normalize_resource_name(pathname), item);
    }
    if (a) archive_read_free(a);
    return entries;
}

static gboolean extract_with_libarchive(const char *path, const char *name, FILE *out) {
    struct archive *a = open_archive(path);
    if (!a) return FALSE;

    gboolean ok = FALSE;
    struct archive_entry *entry;
    while (archive_read_next_header(a, &entry) == ARCHIVE_OK) {
        const char *pathname = archive_entry_pathname(entry);
        if (!pathname || strcmp(pathname, name) != 0) continue;
        char buf[32768];
        la_ssize_t n;
        while ((n = archive_read_data(a, buf, sizeof(buf))) > 0) {
            if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) { n = -1; break; }
        }
        ok = n == 0;
        break;
    }
    archive_read_free(a);
    return ok;
}

static const ArchiveItem *archive_lookup(ArchiveBackend *backend, const char *normalized) {
    g_mutex_lock(&backend->mutex);
    if (!backend->entries) {
        backend->entries = index_zip(backend->archive_path);
        if (!backend->entries) backend->entries = index_with_libarchive(backend->archive_path);
        printf("[ResourceReader] Indexed %u entries from %s (lazy extraction)\n",
               g_hash_table_size(backend->entries), backend->archive_path);
    }
    const ArchiveItem *item = g_hash_table_lookup(backend->entries, normalized);
    g_mutex_unlock(&backend->mutex);
    return item; /* never changes once the table is built */
}

static char *archive_get(ResourceReader *reader, const char *name) {
    ArchiveBackend *backend = reader->backend_data;
    char *normalized = normalize_resource_name(name);
    char *dest_path = g_build_filename(reader->extract_dir, normalized, NULL);
    if (g_file_test(dest_path, G_FILE_TEST_IS_REGULAR)) {
        g_free(normalized);
        return dest_path;
    }

    const ArchiveItem *item = archive_lookup(backend, normalized);
    g_free(normalized);

    /* Write aside and rename, so an interrupted extraction is not reused. */
    gboolean ok = FALSE;
    char *tmp_path = dict_cache_temp_path_for(dest_path);
    if (item && dict_cache_prepare_target_path(dest_path, item->size)) {
        FILE *out = fopen(tmp_path, "wb");
        if (out) {
            ok = item->direct ? extract_zip_item(backend->archive_path, item, out)
                              : extract_with_libarchive(backend->archive_path, item->name, out);
            if (fclose(out) != 0) ok = FALSE;
            if (ok) ok = g_rename(tmp_path, dest_path) == 0;
            if (!ok) g_unlink(tmp_path);
        }
    }
    g_free(tmp_path);
    if (!ok) g_clear_pointer(&dest_path, g_free);
    return dest_path;
}

static gboolean archive_has(ResourceReader *reader, const char *name) {
    char *normalized = normalize_resource_name(name);
    gboolean found = archive_lookup(reader->backend_data, normalized) != NULL;
    g_free(normalized);
    return found;
}

static void archive_close(ResourceReader *reader) {
    ArchiveBackend *backend = reader->backend_data;
    g_free(backend->archive_path);
    if (backend->entries) g_hash_table_destroy(backend->entries);
    g_mutex_clear(&backend->mutex);
    g_free(backend);
}

ResourceReader* resource_reader_open_archive(const char *archive_path, const char *extract_dir) {
    if (!archive_path || !extract_dir) return NULL;
    g_mkdir_with_parents(extract_dir, 0755);

    ArchiveBackend *backend = g_new0(ArchiveBackend, 1);
    backend->archive_path = g_strdup(archive_path);
    g_mutex_init(&backend->mutex);
    return resource_reader_new(extract_dir, backend, archive_get, archive_has, archive_close);
}

/* Names come from dictionary content; one with a ".." component could make a
 * backend write outside the extraction directory. */
static gboolean resource_name_is_safe(const char *name) {
    char **parts = g_strsplit_set(name, "/\\", -1);
    gboolean safe = !g_strv_contains((const char * const *)parts, "..");
    g_strfreev(parts);
    return safe;
}

ResourceReader* resource_reader_new(const char *extract_dir, void *backend_data,
                                    char* (*get_func)(ResourceReader*, const char*),
                                    gboolean (*has_func)(ResourceReader*, const char*),
                                    void (*close_func)(ResourceReader*)) {
    ResourceReader *r = g_new0(ResourceReader, 1);
    r->extract_dir = g_strdup(extract_dir);
    r->backend_data = backend_data;
    r->get_func = get_func;
    r->has_func = has_func;
    r->close_func = close_func;
    return r;
}

void* resource_reader_get_backend(ResourceReader *reader) {
    if (!reader) return NULL;
    return reader->backend_data;
}

char* resource_reader_get(ResourceReader *reader, const char *name) {
    if (!reader || !name || !*name || !resource_name_is_safe(name)) return NULL;
    return reader->get_func ? reader->get_func(reader, name) : NULL;
}

gboolean resource_reader_has(ResourceReader *reader, const char *name) {
    if (!reader || !name || !*name || !resource_name_is_safe(name)) return FALSE;
    return reader->has_func ? reader->has_func(reader, name) : FALSE;
}

const char* resource_reader_get_dir(ResourceReader *reader) {
    if (!reader) return NULL;
    return reader->extract_dir;
}

void resource_reader_close(ResourceReader *reader) {
    if (!reader) return;
    if (reader->close_func) reader->close_func(reader);
    g_free(reader->extract_dir);
    g_free(reader);
}
