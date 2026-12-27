#include "scan-popup.h"
#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <string.h>
#include <ctype.h>

static AppSettings *settings_ref = NULL;
static void (*scan_word_callback)(const char *word) = NULL;

static gboolean scan_enabled = FALSE;
static GdkClipboard *primary_clipboard = NULL;
static GdkClipboard *regular_clipboard = NULL;
static char *last_primary_text = NULL;
static char *last_clipboard_text = NULL;
/* The first text read is what was selected before scanning began: remember it,
 * but do not pop up for it. */
static gboolean primary_primed = FALSE;
static gboolean clipboard_primed = FALSE;
static guint poll_source_id = 0;

typedef enum {
    SCAN_READ_AUTO_PRIMARY = 0,
    SCAN_READ_AUTO_CLIPBOARD = 1,
    SCAN_READ_MANUAL_PRIMARY = 2,
    SCAN_READ_MANUAL_CLIPBOARD = 3
} ScanReadMode;

static void on_clipboard_read(GObject *source_object, GAsyncResult *res, gpointer user_data);

/* Trim leading/trailing whitespace */
static char *trim_whitespace(char *str) {
    char *end;
    while(isspace((unsigned char)*str)) str++;
    if(*str == 0)
        return str;
    end = str + strlen(str) - 1;
    while(end > str && isspace((unsigned char)*end)) end--;
    end[1] = '\0';
    return str;
}

static gboolean scan_popup_try_show_for_word(const char *word) {
    g_debug("scan_popup_try_show_for_word() called with: '%s'", word ? word : "(null)");
    if (!word || !*word || !scan_word_callback) return FALSE;

    char *word_copy = g_strdup(word);
    char *clean_word = trim_whitespace(word_copy);
    if (!*clean_word) {
        g_free(word_copy);
        g_debug("clean_word was empty after trimming.");
        return FALSE;
    }

    g_debug("Calling scan_word_callback with: '%s'", clean_word);
    scan_word_callback(clean_word);
    g_free(word_copy);

    return TRUE;
}

void scan_popup_show_for_word(const char *word) {
    (void)scan_popup_try_show_for_word(word);
}

static gboolean scan_modifier_satisfied(void) {
    const char *modifier = settings_ref && settings_ref->scan_modifier_key
        ? settings_ref->scan_modifier_key
        : "none";

    if (!*modifier || g_strcmp0(modifier, "none") == 0) {
        return TRUE;
    }

    GdkDisplay *display = gdk_display_get_default();
    if (!display) {
        return FALSE;
    }

    GdkSeat *seat = gdk_display_get_default_seat(display);
    if (!seat) {
        return FALSE;
    }

    GdkModifierType state = 0;
    GdkDevice *keyboard = gdk_seat_get_keyboard(seat);
    if (keyboard) {
        state |= gdk_device_get_modifier_state(keyboard);
    }
    GdkDevice *pointer = gdk_seat_get_pointer(seat);
    if (pointer) {
        state |= gdk_device_get_modifier_state(pointer);
    }

    if (g_strcmp0(modifier, "ctrl") == 0) {
        return (state & GDK_CONTROL_MASK) != 0;
    }
    if (g_strcmp0(modifier, "alt") == 0) {
        return (state & GDK_ALT_MASK) != 0;
    }
    if (g_strcmp0(modifier, "meta") == 0) {
        return (state & (GDK_META_MASK | GDK_SUPER_MASK)) != 0;
    }

    return TRUE;
}

static gboolean scan_source_enabled(ScanReadMode mode) {
    if (!scan_enabled) {
        return FALSE;
    }

    if (mode == SCAN_READ_AUTO_PRIMARY) {
        return !settings_ref || settings_ref->scan_selection_enabled;
    }
    if (mode == SCAN_READ_AUTO_CLIPBOARD) {
        return settings_ref && settings_ref->scan_clipboard_enabled;
    }

    return TRUE;
}

static void read_clipboard_auto(GdkClipboard *clipboard, ScanReadMode mode) {
    /* Text selected or copied inside of our own window is not looked up */
    if (clipboard && scan_word_callback && !gdk_clipboard_get_content(clipboard) &&
        scan_source_enabled(mode) && scan_modifier_satisfied()) {
        gdk_clipboard_read_text_async(clipboard, NULL,
                                      on_clipboard_read,
                                      GINT_TO_POINTER(mode));
    }
}

static void read_regular_clipboard_manual(void) {
    g_debug("read_regular_clipboard_manual() called.");
    if (regular_clipboard && scan_word_callback) {
        g_debug("Triggering regular clipboard read...");
        gdk_clipboard_read_text_async(regular_clipboard, NULL,
                                      on_clipboard_read, GINT_TO_POINTER(SCAN_READ_MANUAL_CLIPBOARD));
    } else {
        g_debug("Regular clipboard or callback NULL.");
    }
}

static void on_clipboard_read(GObject *source_object, GAsyncResult *res, gpointer user_data) {
    ScanReadMode mode = GPOINTER_TO_INT(user_data);
    GdkClipboard *clip = GDK_CLIPBOARD(source_object);
    char *text = gdk_clipboard_read_text_finish(clip, res, NULL);
    
    g_debug("on_clipboard_read() completed. Mode: %d. Text: '%s'", mode, text ? text : "(null)");
    
    if (text && *text) {
        if ((mode == SCAN_READ_AUTO_PRIMARY || mode == SCAN_READ_AUTO_CLIPBOARD) &&
            !scan_source_enabled(mode)) {
            g_free(text);
            return;
        }

        if (mode == SCAN_READ_AUTO_PRIMARY || mode == SCAN_READ_AUTO_CLIPBOARD) {
            gboolean is_primary = mode == SCAN_READ_AUTO_PRIMARY;
            char **last_text = is_primary ? &last_primary_text : &last_clipboard_text;
            gboolean *primed = is_primary ? &primary_primed : &clipboard_primed;
            /* Holding the modifier key is a request in itself */
            gboolean show = *primed || (settings_ref &&
                                        g_strcmp0(settings_ref->scan_modifier_key, "none") != 0);
            *primed = TRUE;
            if (g_strcmp0(*last_text, text) != 0) {
                g_free(*last_text);
                *last_text = g_strdup(text);
                if (show) {
                    (void)scan_popup_try_show_for_word(text);
                }
            }
        } else if (mode == SCAN_READ_MANUAL_PRIMARY) {
            if (!scan_popup_try_show_for_word(text)) {
                read_regular_clipboard_manual();
            }
        } else if (mode == SCAN_READ_MANUAL_CLIPBOARD) {
            (void)scan_popup_try_show_for_word(text);
        }
    } else if (mode == SCAN_READ_MANUAL_PRIMARY) {
        read_regular_clipboard_manual();
    } else if (mode == SCAN_READ_AUTO_PRIMARY) {
        primary_primed = TRUE;
    } else if (mode == SCAN_READ_AUTO_CLIPBOARD) {
        clipboard_primed = TRUE;
    }
    g_free(text);
}

static gboolean poll_primary_clipboard(gpointer user_data) {
    (void)user_data;
    read_clipboard_auto(primary_clipboard, SCAN_READ_AUTO_PRIMARY);
    read_clipboard_auto(regular_clipboard, SCAN_READ_AUTO_CLIPBOARD);
    return G_SOURCE_CONTINUE;
}

static void on_primary_clipboard_changed(GdkClipboard *clipboard, gpointer user_data) {
    (void)user_data;
    read_clipboard_auto(clipboard, SCAN_READ_AUTO_PRIMARY);
}

static void on_regular_clipboard_changed(GdkClipboard *clipboard, gpointer user_data) {
    (void)user_data;
    read_clipboard_auto(clipboard, SCAN_READ_AUTO_CLIPBOARD);
}

void scan_popup_init(GtkApplication *app, AppSettings *settings,
                     void (*scan_word_cb)(const char *word)) {
    (void)app;
    settings_ref = settings;
    scan_word_callback = scan_word_cb;
    scan_enabled = settings ? settings->scan_popup_enabled : FALSE;

    GdkDisplay *display = gdk_display_get_default();
    if (display) {
        primary_clipboard = gdk_display_get_primary_clipboard(display);
        regular_clipboard = gdk_display_get_clipboard(display);
        if (primary_clipboard) {
            g_signal_connect(primary_clipboard, "changed",
                             G_CALLBACK(on_primary_clipboard_changed), NULL);
        }
        if (regular_clipboard) {
            g_signal_connect(regular_clipboard, "changed",
                             G_CALLBACK(on_regular_clipboard_changed), NULL);
        }
    }

    // Polling is kept because GdkClipboard doesn't reliably emit "changed" for PRIMARY on all backends.
    int delay = settings ? settings->scan_popup_delay_ms : 500;
    if (delay < 100) delay = 100;
    poll_source_id = g_timeout_add(delay, poll_primary_clipboard, NULL);
}

void scan_popup_destroy(void) {
    if (poll_source_id != 0) {
        g_source_remove(poll_source_id);
        poll_source_id = 0;
    }
    if (primary_clipboard) {
        g_signal_handlers_disconnect_by_func(primary_clipboard, on_primary_clipboard_changed, NULL);
    }
    if (regular_clipboard) {
        g_signal_handlers_disconnect_by_func(regular_clipboard, on_regular_clipboard_changed, NULL);
    }
    g_free(last_primary_text);
    last_primary_text = NULL;
    g_free(last_clipboard_text);
    last_clipboard_text = NULL;
    primary_clipboard = NULL;
    regular_clipboard = NULL;
    scan_word_callback = NULL;
    settings_ref = NULL;
}

void scan_popup_set_enabled(gboolean enabled) {
    if (enabled && !scan_enabled) {
        primary_primed = FALSE;
        clipboard_primed = FALSE;
    }
    scan_enabled = enabled;
}

gboolean scan_popup_is_enabled(void) {
    return scan_enabled;
}

static gboolean delayed_clipboard_read_cb(gpointer data) {
    GApplication *app = g_application_get_default();
    GtkWindow *win = app ? gtk_application_get_active_window(GTK_APPLICATION(app)) : NULL;

    if (win && gtk_window_is_active(win)) {
        g_debug("Window is now active, triggering GTK clipboard read...");
        if (primary_clipboard && scan_word_callback) {
            gdk_clipboard_read_text_async(primary_clipboard, NULL,
                                          on_clipboard_read,
                                          GINT_TO_POINTER(SCAN_READ_MANUAL_PRIMARY));
        } else {
            read_regular_clipboard_manual();
        }
        return G_SOURCE_REMOVE;
    }
    
    // Check timeout to prevent infinite loop (try for 2 seconds)
    gint *attempts = (gint *)data;
    if (++(*attempts) > 20) {
        g_debug("Timeout waiting for window focus. Forcing read anyway.");
        if (primary_clipboard && scan_word_callback) {
            gdk_clipboard_read_text_async(primary_clipboard, NULL,
                                          on_clipboard_read,
                                          GINT_TO_POINTER(SCAN_READ_MANUAL_PRIMARY));
        } else {
            read_regular_clipboard_manual();
        }
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_CONTINUE;
}

/* Only Wayland keeps the selection from windows without focus. On X11 GTK can
 * always read it, so neither wl-paste nor a wait for focus is needed. */
static gboolean display_is_x11(GdkDisplay *display) {
    return display && g_str_has_prefix(G_OBJECT_TYPE_NAME(display), "GdkX11");
}

static gboolean clipboard_has_text(GdkClipboard *clipboard) {
    GdkContentFormats *formats = gdk_clipboard_get_formats(clipboard);
    return gdk_content_formats_contain_gtype(formats, G_TYPE_STRING) ||
           gdk_content_formats_contain_mime_type(formats, "text/plain;charset=utf-8") ||
           gdk_content_formats_contain_mime_type(formats, "text/plain");
}

/* Right after the start GTK doesn't know yet what the clipboards hold, and
 * reading fails: wait up to a second for it. */
static gboolean x11_read_poll(gpointer data) {
    gint *attempts = data;
    gboolean last = attempts && ++(*attempts) >= 20;
    if (!primary_clipboard || !regular_clipboard) return G_SOURCE_REMOVE;
    if (clipboard_has_text(primary_clipboard)) {
        gdk_clipboard_read_text_async(primary_clipboard, NULL, on_clipboard_read,
                                      GINT_TO_POINTER(SCAN_READ_MANUAL_PRIMARY));
        return G_SOURCE_REMOVE;
    }
    /* Copied text is only used when nothing is selected, so first give the
     * selection some time to show up. */
    if (clipboard_has_text(regular_clipboard) && attempts && *attempts >= 4) {
        read_regular_clipboard_manual();
        return G_SOURCE_REMOVE;
    }
    return last ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}

typedef struct {
    char *text;
    gboolean done;
} SelectionRead;

static void on_selection_read(GObject *source, GAsyncResult *res, gpointer user_data) {
    SelectionRead *read = user_data;
    read->text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), res, NULL);
    read->done = TRUE;
}

char *scan_popup_read_selection_x11(void) {
    if (!gtk_init_check() || !display_is_x11(gdk_display_get_default())) return NULL;

    GdkDisplay *display = gdk_display_get_default();
    GdkClipboard *clipboards[] = { gdk_display_get_primary_clipboard(display),
                                   gdk_display_get_clipboard(display) };
    char *text = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(clipboards) && !text; i++) {
        gint64 end = g_get_monotonic_time() + 300 * 1000;
        while (!clipboard_has_text(clipboards[i]) && g_get_monotonic_time() < end) {
            if (!g_main_context_iteration(NULL, FALSE)) g_usleep(5000);
        }
        if (!clipboard_has_text(clipboards[i])) continue;
        SelectionRead read = {0};
        gdk_clipboard_read_text_async(clipboards[i], NULL, on_selection_read, &read);
        while (!read.done) g_main_context_iteration(NULL, TRUE);
        if (read.text && *read.text) text = read.text;
        else g_free(read.text);
    }
    return text;
}

void scan_popup_trigger_manual(void) {
    g_debug("scan_popup_trigger_manual() called.");
    
    char *text = NULL;
    /* Not gdk_clipboard_is_local(): it is also TRUE before the first offer
     * arrives, i.e. until one of our windows gets focus. */
    gboolean we_own_primary = primary_clipboard && gdk_clipboard_get_content(primary_clipboard);
    gboolean we_own_clipboard = regular_clipboard && gdk_clipboard_get_content(regular_clipboard);

    if (display_is_x11(gdk_display_get_default())) {
        if (x11_read_poll(NULL)) {
            g_timeout_add_full(G_PRIORITY_DEFAULT, 50, x11_read_poll, g_new0(gint, 1), g_free);
        }
        return;
    }

    if (!we_own_primary && !we_own_clipboard) {
        /* Without a data-control protocol wl-paste waits for keyboard focus,
         * which may never come, so bound each attempt. */
        static const char *const commands[] = {
            "timeout 1 wl-paste -n -p",
            "timeout 1 wl-paste -n",
        };
        for (gsize i = 0; i < G_N_ELEMENTS(commands) && !text; i++) {
            gchar *std_out = NULL;
            gint status = 0;
            if (g_spawn_command_line_sync(commands[i], &std_out, NULL, &status, NULL) &&
                g_spawn_check_wait_status(status, NULL) && std_out && *std_out) {
                text = g_steal_pointer(&std_out);
            }
            g_free(std_out);
        }
    } else {
        g_debug("We own the clipboard locally. Skipping wl-paste to avoid deadlock.");
    }

    if (text) {
        g_debug("Got text from wl-paste: '%s'", text);
        (void)scan_popup_try_show_for_word(text);
        g_free(text);
        return;
    }

    g_debug("Falling back to GTK clipboard. Waiting for window focus...");
    gint *attempts = g_new0(gint, 1);
    g_timeout_add_full(G_PRIORITY_DEFAULT, 100, delayed_clipboard_read_cb, attempts, g_free);
}
