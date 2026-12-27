#include "dict-mmap.h"
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <glib.h>

/* The API omits members on errors and missing pages, so look before reading. */
static JsonObject *json_child_object(JsonObject *obj, const char *name) {
    JsonNode *node = obj ? json_object_get_member(obj, name) : NULL;
    return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *json_child_array(JsonObject *obj, const char *name) {
    JsonNode *node = obj ? json_object_get_member(obj, name) : NULL;
    return node && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static char* wiki_http_get(const char *url, GError **error) {
    SoupSession *session = soup_session_new();
    soup_session_set_timeout(session, 15);
    soup_session_set_user_agent(session, "Diction/" DICTION_VERSION " (https://github.com/fastrizwaan/diction)");

    SoupMessage *msg = soup_message_new("GET", url);
    if (!msg) {
        g_object_unref(session);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Failed to create SoupMessage");
        return NULL;
    }

    GBytes *bytes = soup_session_send_and_read(session, msg, NULL, error);
    g_object_unref(msg);
    g_object_unref(session);

    if (!bytes) {
        return NULL;
    }

    gsize size;
    const char *data = g_bytes_get_data(bytes, &size);
    char *res = g_strndup(data, size);
    g_bytes_unref(bytes);
    return res;
}

DictMmap* parse_wiki_file(const char *path, volatile gint *cancel_flag, gint expected) {
    (void)cancel_flag;
    (void)expected;

    GKeyFile *key_file = g_key_file_new();
    GError *error = NULL;
    if (!g_key_file_load_from_file(key_file, path, G_KEY_FILE_NONE, &error)) {
        g_printerr("Failed to load wiki file %s: %s\n", path, error->message);
        g_clear_error(&error);
        g_key_file_free(key_file);
        return NULL;
    }

    char *name = g_key_file_get_string(key_file, "Wiki", "Name", NULL);
    char *url = g_key_file_get_string(key_file, "Wiki", "Url", NULL);
    char *lang = g_key_file_get_string(key_file, "Wiki", "Lang", NULL);
    g_key_file_free(key_file);

    if (!url) {
        g_printerr("Wiki file %s is missing Url field\n", path);
        g_free(name);
        g_free(lang);
        return NULL;
    }

    DictMmap *dict = g_new0(DictMmap, 1);
    dict->name = name ? name : g_path_get_basename(path);
    dict->wiki_url = url;
    dict->wiki_lang = lang ? lang : g_strdup("en");
    dict->index = NULL;

    return dict;
}

static char *wiki_api_base(DictMmap *dict) {
    if (g_str_has_suffix(dict->wiki_url, "/api.php")) return g_strdup(dict->wiki_url);
    return g_strconcat(dict->wiki_url, g_str_has_suffix(dict->wiki_url, "/") ? "" : "/", "w/api.php", NULL);
}

GList* wiki_prefix_search(DictMmap *dict, const char *prefix, GError **error) {
    if (!dict || !dict->wiki_url || !prefix || !*prefix) return NULL;

    char *escaped_prefix = g_uri_escape_string(prefix, NULL, TRUE);
    
    char *api_base = wiki_api_base(dict);
    char *url = g_strdup_printf("%s?action=query&list=allpages&aplimit=40&format=json&apprefix=%s", api_base, escaped_prefix);
    g_free(api_base);
    g_free(escaped_prefix);

    char *response = wiki_http_get(url, error);
    g_free(url);

    if (!response) {
        return NULL;
    }

    GList *results = NULL;
    JsonParser *parser = json_parser_new();
    if (json_parser_load_from_data(parser, response, -1, NULL)) {
        JsonNode *root = json_parser_get_root(parser);
        if (root && JSON_NODE_HOLDS_OBJECT(root)) {
            JsonObject *root_obj = json_node_get_object(root);
            JsonObject *query_obj = json_child_object(root_obj, "query");
            if (query_obj) {
                JsonArray *ap_array = json_child_array(query_obj, "allpages");
                if (ap_array) {
                    for (guint i = 0; i < json_array_get_length(ap_array); i++) {
                        JsonObject *page_obj = json_array_get_object_element(ap_array, i);
                        const char *title = page_obj
                            ? json_object_get_string_member_with_default(page_obj, "title", NULL)
                            : NULL;
                        if (title) {
                            results = g_list_append(results, g_strdup(title));
                        }
                    }
                }
            }
        }
    }
    g_object_unref(parser);
    g_free(response);

    return results;
}

char* wiki_clean_html(const char *base_url, const char *raw_html) {
    if (!raw_html) return NULL;

    GRegex *regex = g_regex_new("<a\\s+[^>]*href=\"/wiki/(?!(?:File|Image|Special|Media|Fichier|Datei|Archivo|Ficheiro):)([^\"]+)\"", G_REGEX_CASELESS, 0, NULL);
    char *step1 = g_regex_replace(regex, raw_html, -1, 0, "<a href=\"dict://\\1\"", 0, NULL);
    g_regex_unref(regex);

    GRegex *redlink_regex = g_regex_new("<a\\s+[^>]*href=\"/w/index\\.php\\?title=([^&\"]+)([^&\"]*redlink=1[^\"]*)\"", G_REGEX_CASELESS, 0, NULL);
    char *step1b = g_regex_replace(redlink_regex, step1, -1, 0, "<a href=\"dict://\\1\\2\"", 0, NULL);
    g_regex_unref(redlink_regex);
    g_free(step1);

    GRegex *proto_regex = g_regex_new("(href|src|srcset)=\"//", G_REGEX_CASELESS, 0, NULL);
    char *step2 = g_regex_replace(proto_regex, step1b, -1, 0, "\\1=\"https://", 0, NULL);
    g_regex_unref(proto_regex);
    g_free(step1b);

    char *base_domain = g_strdup(base_url);
    char *proto_end = strstr(base_domain, "://");
    if (proto_end) {
        char *slash = strchr(proto_end + 3, '/');
        if (slash) *slash = '\0';
    }
    gsize bd_len = strlen(base_domain);
    if (bd_len > 0 && base_domain[bd_len-1] == '/') {
        base_domain[bd_len-1] = '\0';
    }

    char *domain_prefix = g_strdup_printf("\\1=\"%s/", base_domain);
    GRegex *rel_url_regex = g_regex_new("(href|src|srcset)=\"/(?!/)", G_REGEX_CASELESS, 0, NULL);
    char *step3 = g_regex_replace(rel_url_regex, step2, -1, 0, domain_prefix, 0, NULL);
    g_regex_unref(rel_url_regex);
    g_free(domain_prefix);
    g_free(base_domain);
    g_free(step2);

    char *wrapped = g_strdup_printf("<div class=\"mwiki\">%s</div>", step3);
    g_free(step3);

    return wrapped;
}

/* The article with exactly this title. *missing tells an absent page from a failed request. */
static char *wiki_fetch_title(DictMmap *dict, const char *api_base, const char *title, gboolean *missing, GError **error) {
    *missing = FALSE;
    char *escaped_page = g_uri_escape_string(title, NULL, TRUE);
    char *url = g_strdup_printf("%s?action=parse&prop=text&format=json&redirects=1&page=%s", api_base, escaped_page);
    g_free(escaped_page);
    char *response = wiki_http_get(url, error);
    g_free(url);
    if (!response) return NULL;

    char *html = NULL;
    JsonParser *parser = json_parser_new();
    if (json_parser_load_from_data(parser, response, -1, NULL)) {
        JsonNode *root = json_parser_get_root(parser);
        JsonObject *root_obj = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
        JsonObject *text_obj = json_child_object(json_child_object(root_obj, "parse"), "text");
        const char *raw_html = text_obj ? json_object_get_string_member_with_default(text_obj, "*", NULL) : NULL;
        if (raw_html) {
            html = wiki_clean_html(dict->wiki_url, raw_html);
        } else {
            JsonObject *error_obj = json_child_object(root_obj, "error");
            *missing = error_obj &&
                g_strcmp0(json_object_get_string_member_with_default(error_obj, "code", NULL), "missingtitle") == 0;
        }
    }
    g_object_unref(parser);
    g_free(response);
    return html;
}

/* A title that differs from the query only in case, such as "McDonald" for "MCDONALD" */
static char *wiki_find_title_ignoring_case(const char *api_base, const char *query) {
    char *escaped = g_uri_escape_string(query, NULL, TRUE);
    char *url = g_strdup_printf("%s?action=opensearch&limit=10&namespace=0&format=json&search=%s", api_base, escaped);
    g_free(escaped);
    char *response = wiki_http_get(url, NULL);
    g_free(url);
    if (!response) return NULL;

    char *found = NULL;
    char *folded_query = g_utf8_casefold(query, -1);
    JsonParser *parser = json_parser_new();
    if (json_parser_load_from_data(parser, response, -1, NULL)) {
        /* [query, [titles], [descriptions], [links]] */
        JsonNode *root = json_parser_get_root(parser);
        JsonArray *root_array = root && JSON_NODE_HOLDS_ARRAY(root) ? json_node_get_array(root) : NULL;
        JsonNode *titles_node = root_array && json_array_get_length(root_array) > 1
            ? json_array_get_element(root_array, 1) : NULL;
        JsonArray *titles = titles_node && JSON_NODE_HOLDS_ARRAY(titles_node) ? json_node_get_array(titles_node) : NULL;
        for (guint i = 0; titles && !found && i < json_array_get_length(titles); i++) {
            JsonNode *node = json_array_get_element(titles, i);
            const char *title = JSON_NODE_HOLDS_VALUE(node) ? json_node_get_string(node) : NULL;
            char *folded = title ? g_utf8_casefold(title, -1) : NULL;
            if (g_strcmp0(folded, folded_query) == 0) found = g_strdup(title);
            g_free(folded);
        }
    }
    g_object_unref(parser);
    g_free(folded_query);
    g_free(response);
    return found;
}

/* "MARIE CURIE" -> "Marie Curie" */
static char *title_case_dup(const char *text) {
    GString *out = g_string_new(NULL);
    gboolean word_start = TRUE;
    for (const char *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        g_string_append_unichar(out, word_start ? g_unichar_totitle(c) : g_unichar_tolower(c));
        word_start = g_unichar_isspace(c) || c == '_' || c == '-';
    }
    return g_string_free(out, FALSE);
}

/* Titles are case-sensitive except for the first letter, which the server
 * capitalizes: "cache" is an article and "CACHE" is not. */
char* wiki_fetch_article(DictMmap *dict, const char *query, GError **error) {
    if (!dict || !dict->wiki_url || !query || !*query || !g_utf8_validate(query, -1, NULL)) return NULL;

    char *api_base = wiki_api_base(dict);
    gboolean missing = FALSE;
    char *html = wiki_fetch_title(dict, api_base, query, &missing, error);

    if (missing) {
        char *lower = g_utf8_strdown(query, -1);
        char *title = title_case_dup(query);
        /* Past the first letter, which makes no difference */
        gboolean lower_differs = strcmp(g_utf8_next_char(lower), g_utf8_next_char(query)) != 0;
        gboolean title_differs = strcmp(title, query) != 0 &&
                                 strcmp(g_utf8_next_char(title), g_utf8_next_char(lower)) != 0;
        if (lower_differs) html = wiki_fetch_title(dict, api_base, lower, &missing, error);
        if (missing && title_differs) html = wiki_fetch_title(dict, api_base, title, &missing, error);
        if (missing) {
            char *found = wiki_find_title_ignoring_case(api_base, query);
            if (found) html = wiki_fetch_title(dict, api_base, found, &missing, error);
            g_free(found);
        }
        g_free(lower);
        g_free(title);
    }

    g_free(api_base);
    return html;
}
