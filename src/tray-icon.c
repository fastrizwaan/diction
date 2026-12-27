#include "tray-icon.h"
#include <gio/gio.h>
#include <string.h>

static GDBusConnection *dbus_conn = NULL;
static guint sni_id = 0;
static guint sni_legacy_id = 0;
static guint dbusmenu_id = 0;
static GtkApplication *app_ref = NULL;
static GtkWindow *main_win_ref = NULL;
static void (*show_app_callback)(void) = NULL;
static void (*scan_toggle_cb)(void) = NULL;
static void (*quit_app_cb)(void) = NULL;
static gboolean current_scan_active = FALSE;
static char *owned_bus_name = NULL;
static guint watcher_id = 0;
static guint menu_revision = 1;
static gulong visible_handler_id = 0;

#define MENU_ITEM_COUNT 4

static const char *tray_icon_name(void) {
    GdkDisplay *display = gdk_display_get_default();
    if (display) {
        GtkIconTheme *theme = gtk_icon_theme_get_for_display(display);
        if (theme && gtk_icon_theme_has_icon(theme, "io.github.fastrizwaan.diction")) {
            return "io.github.fastrizwaan.diction";
        }
    }

    return "accessories-dictionary";
}

/* SNI XML interface */
static const gchar sni_xml[] =
"<node>"
"  <interface name='org.kde.StatusNotifierItem'>"
"    <property name='Category' type='s' access='read'/>"
"    <property name='Id' type='s' access='read'/>"
"    <property name='Title' type='s' access='read'/>"
"    <property name='Status' type='s' access='read'/>"
"    <property name='WindowId' type='i' access='read'/>"
"    <property name='IconName' type='s' access='read'/>"
"    <property name='AttentionIconName' type='s' access='read'/>"
"    <property name='ItemIsMenu' type='b' access='read'/>"
"    <property name='Menu' type='o' access='read'/>"
"    <method name='ContextMenu'>"
"      <arg name='x' type='i' direction='in'/>"
"      <arg name='y' type='i' direction='in'/>"
"    </method>"
"    <method name='Activate'>"
"      <arg name='x' type='i' direction='in'/>"
"      <arg name='y' type='i' direction='in'/>"
"    </method>"
"    <method name='SecondaryActivate'>"
"      <arg name='x' type='i' direction='in'/>"
"      <arg name='y' type='i' direction='in'/>"
"    </method>"
"    <method name='Scroll'>"
"      <arg name='delta' type='i' direction='in'/>"
"      <arg name='orientation' type='s' direction='in'/>"
"    </method>"
"  </interface>"
"</node>";

/* DBusMenu XML interface */
static const gchar dbusmenu_xml[] =
"<node>"
"  <interface name='com.canonical.dbusmenu'>"
"    <property name='Version' type='u' access='read'/>"
"    <method name='GetLayout'>"
"      <arg name='parentId' type='i' direction='in'/>"
"      <arg name='recursionDepth' type='i' direction='in'/>"
"      <arg name='propertyNames' type='as' direction='in'/>"
"      <arg name='revision' type='u' direction='out'/>"
"      <arg name='layout' type='(ia{sv}av)' direction='out'/>"
"    </method>"
"    <method name='GetGroupProperties'>"
"      <arg name='ids' type='ai' direction='in'/>"
"      <arg name='propertyNames' type='as' direction='in'/>"
"      <arg name='properties' type='a(ia{sv})' direction='out'/>"
"    </method>"
"    <method name='GetProperty'>"
"      <arg name='id' type='i' direction='in'/>"
"      <arg name='name' type='s' direction='in'/>"
"      <arg name='value' type='v' direction='out'/>"
"    </method>"
"    <method name='AboutToShow'>"
"      <arg name='id' type='i' direction='in'/>"
"      <arg name='needUpdate' type='b' direction='out'/>"
"    </method>"
"    <method name='Event'>"
"      <arg name='id' type='i' direction='in'/>"
"      <arg name='eventId' type='s' direction='in'/>"
"      <arg name='data' type='v' direction='in'/>"
"      <arg name='timestamp' type='u' direction='in'/>"
"    </method>"
"    <signal name='LayoutUpdated'>"
"      <arg name='revision' type='u'/>"
"      <arg name='parent' type='i'/>"
"    </signal>"
"  </interface>"
"</node>";

/* Properties of one menu item: 0 root, 1 show/hide, 2 scan, 3 separator, 4 quit */
static GVariant *build_menu_item_properties(int id) {
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));

    if (id == 0) {
        g_variant_builder_add(&props, "{sv}", "children-display", g_variant_new_string("submenu"));
        return g_variant_builder_end(&props);
    }
    if (id == 3) {
        g_variant_builder_add(&props, "{sv}", "type", g_variant_new_string("separator"));
    } else {
        gboolean is_visible = main_win_ref && gtk_widget_get_visible(GTK_WIDGET(main_win_ref));
        const char *label = id == 1 ? (is_visible ? "Hide Diction" : "Show Diction")
                          : id == 2 ? "Scan Popup Enabled"
                          : "Quit";
        g_variant_builder_add(&props, "{sv}", "label", g_variant_new_string(label));
        g_variant_builder_add(&props, "{sv}", "enabled", g_variant_new_boolean(TRUE));
    }
    if (id == 2) {
        g_variant_builder_add(&props, "{sv}", "toggle-type", g_variant_new_string("checkmark"));
        g_variant_builder_add(&props, "{sv}", "toggle-state", g_variant_new_int32(current_scan_active ? 1 : 0));
    }
    g_variant_builder_add(&props, "{sv}", "visible", g_variant_new_boolean(TRUE));
    return g_variant_builder_end(&props);
}

static GVariant *build_dbusmenu_layout(int parent_id) {
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    if (parent_id == 0) {
        for (int id = 1; id <= MENU_ITEM_COUNT; id++) {
            g_variant_builder_add(&children, "v", build_dbusmenu_layout(id));
        }
    }
    return g_variant_new("(i@a{sv}av)", parent_id, build_menu_item_properties(parent_id), &children);
}

/* Menu hosts keep their copy until they see a higher revision. */
static void menu_changed(void) {
    menu_revision++;
    if (dbus_conn && dbusmenu_id) {
        g_dbus_connection_emit_signal(dbus_conn,
                                      NULL,
                                      "/StatusNotifierItem/Menu",
                                      "com.canonical.dbusmenu",
                                      "LayoutUpdated",
                                      g_variant_new("(ui)", menu_revision, 0),
                                      NULL);
    }
}

static void on_main_window_visible_changed(GObject *object, GParamSpec *pspec, gpointer user_data) {
    (void)object; (void)pspec; (void)user_data;
    menu_changed();
}

static void dbusmenu_handle_method(GDBusConnection *connection,
                                   const gchar *sender,
                                   const gchar *object_path,
                                   const gchar *interface_name,
                                   const gchar *method_name,
                                   GVariant *parameters,
                                   GDBusMethodInvocation *invocation,
                                   gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)user_data;
    
    if (g_strcmp0(method_name, "GetLayout") == 0) {
        gint32 parent_id = 0;
        g_variant_get_child(parameters, 0, "i", &parent_id);
        if (parent_id < 0 || parent_id > MENU_ITEM_COUNT) {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "Unknown menu item");
            return;
        }
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(u@(ia{sv}av))", menu_revision, build_dbusmenu_layout(parent_id)));
    } else if (g_strcmp0(method_name, "GetGroupProperties") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a(ia{sv})"));
        GVariant *ids = g_variant_get_child_value(parameters, 0);
        gsize n_ids = g_variant_n_children(ids);
        for (gsize i = 0; i < (n_ids ? n_ids : MENU_ITEM_COUNT + 1); i++) {
            gint32 id = (gint32)i; /* no ids means every item */
            if (n_ids) g_variant_get_child(ids, i, "i", &id);
            if (id >= 0 && id <= MENU_ITEM_COUNT) {
                g_variant_builder_add(&b, "(i@a{sv})", id, build_menu_item_properties(id));
            }
        }
        g_variant_unref(ids);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(a(ia{sv}))", &b));
    } else if (g_strcmp0(method_name, "GetProperty") == 0) {
        gint32 id = 0;
        const gchar *name = NULL;
        g_variant_get(parameters, "(i&s)", &id, &name);
        GVariant *props = id >= 0 && id <= MENU_ITEM_COUNT
            ? g_variant_ref_sink(build_menu_item_properties(id)) : NULL;
        GVariant *value = props ? g_variant_lookup_value(props, name, NULL) : NULL;
        if (value) {
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(v)", value));
            g_variant_unref(value);
        } else {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "Unknown property");
        }
        g_clear_pointer(&props, g_variant_unref);
    } else if (g_strcmp0(method_name, "AboutToShow") == 0) {
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", FALSE));
    } else if (g_strcmp0(method_name, "Event") == 0) {
        gint32 id;
        const gchar *event_id;
        g_variant_get(parameters, "(i&svu)", &id, &event_id, NULL, NULL);
        if (g_strcmp0(event_id, "clicked") == 0) {
            if (id == 1) {
                // Show/Hide
                if (main_win_ref) {
                    if (gtk_widget_get_visible(GTK_WIDGET(main_win_ref))) {
                        gtk_widget_set_visible(GTK_WIDGET(main_win_ref), FALSE);
                    } else {
                        if (show_app_callback) show_app_callback();
                        else gtk_window_present(main_win_ref);
                    }
                }
            } else if (id == 2) {
                // Toggle scan
                if (scan_toggle_cb) {
                    scan_toggle_cb();
                }
            } else if (id == 4) {
                // Quit
                if (quit_app_cb) {
                    quit_app_cb();
                }
            }
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
    }
}

static GVariant* dbusmenu_get_property(GDBusConnection *connection,
                                       const gchar *sender,
                                       const gchar *object_path,
                                       const gchar *interface_name,
                                       const gchar *property_name,
                                       GError **error,
                                       gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)user_data; (void)error;
    if (g_strcmp0(property_name, "Version") == 0) {
        return g_variant_new_uint32(3);
    }
    return NULL;
}

static const GDBusInterfaceVTable dbusmenu_vtable = {
    dbusmenu_handle_method,
    dbusmenu_get_property,
    NULL,
    {0}
};

/* SNI interface methods */
static void sni_handle_method(GDBusConnection *connection,
                              const gchar *sender,
                              const gchar *object_path,
                              const gchar *interface_name,
                              const gchar *method_name,
                              GVariant *parameters,
                              GDBusMethodInvocation *invocation,
                              gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)user_data; (void)parameters;

    if (g_strcmp0(method_name, "Activate") == 0) {
        if (main_win_ref) {
            if (gtk_widget_get_visible(GTK_WIDGET(main_win_ref))) {
                gtk_widget_set_visible(GTK_WIDGET(main_win_ref), FALSE);
            } else {
                if (show_app_callback) show_app_callback();
                else gtk_window_present(main_win_ref);
            }
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (g_strcmp0(method_name, "ContextMenu") == 0 ||
               g_strcmp0(method_name, "SecondaryActivate") == 0 ||
               g_strcmp0(method_name, "Scroll") == 0) {
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
    }
}

static GVariant* sni_get_property(GDBusConnection *connection,
                                  const gchar *sender,
                                  const gchar *object_path,
                                  const gchar *interface_name,
                                  const gchar *property_name,
                                  GError **error,
                                  gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)user_data; (void)error;
    if (g_strcmp0(property_name, "Category") == 0) return g_variant_new_string("ApplicationStatus");
    if (g_strcmp0(property_name, "Id") == 0) return g_variant_new_string("diction");
    if (g_strcmp0(property_name, "Title") == 0) return g_variant_new_string("Diction");
    if (g_strcmp0(property_name, "Status") == 0) return g_variant_new_string("Active");
    if (g_strcmp0(property_name, "WindowId") == 0) return g_variant_new_int32(0);
    if (g_strcmp0(property_name, "IconName") == 0) return g_variant_new_string(tray_icon_name());
    if (g_strcmp0(property_name, "AttentionIconName") == 0) return g_variant_new_string("");
    if (g_strcmp0(property_name, "ItemIsMenu") == 0) return g_variant_new_boolean(FALSE);
    if (g_strcmp0(property_name, "Menu") == 0) {
        char path[128];
        snprintf(path, sizeof(path), "/StatusNotifierItem/Menu");
        return g_variant_new_object_path(path);
    }
    return NULL;
}

static const GDBusInterfaceVTable sni_vtable = {
    sni_handle_method,
    sni_get_property,
    NULL,
    {0}
};

static void register_sni_cb(GObject *source_object, GAsyncResult *res, gpointer user_data) {
    (void)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), res, &err);
    if (err) {
        g_warning("Failed to register StatusNotifierItem: %s", err->message);
        g_error_free(err);
        return;
    }
    if (reply) {
        g_variant_unref(reply);
    }
}

/* The watcher belongs to the desktop shell and may start after us, or restart. */
static void on_watcher_appeared(GDBusConnection *connection, const gchar *name,
                                const gchar *name_owner, gpointer user_data) {
    (void)name_owner; (void)user_data;
    if (!owned_bus_name) return;
    g_dbus_connection_call(connection,
        name,
        "/StatusNotifierWatcher",
        "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem",
        g_variant_new("(s)", owned_bus_name),
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        NULL,
        register_sni_cb, NULL);
}

static void on_bus_acquired(GDBusConnection *connection, const gchar *name, gpointer user_data) {
    (void)name; (void)user_data;
    dbus_conn = g_object_ref(connection);

    GError *err = NULL;
    GDBusNodeInfo *sni_info = g_dbus_node_info_new_for_xml(sni_xml, &err);
    if (!sni_info) {
        g_warning("Failed to parse SNI XML: %s", err->message);
        g_clear_error(&err);
        return;
    }
    
    GDBusNodeInfo *dbusmenu_info = g_dbus_node_info_new_for_xml(dbusmenu_xml, &err);
    if (!dbusmenu_info) {
        g_warning("Failed to parse DBusMenu XML: %s", err->message);
        g_clear_error(&err);
        g_dbus_node_info_unref(sni_info);
        return;
    }

    char base_path[128];
    snprintf(base_path, sizeof(base_path), "/StatusNotifierItem");

    sni_id = g_dbus_connection_register_object(connection, base_path, sni_info->interfaces[0], &sni_vtable, NULL, NULL, &err);
    if (!sni_id) {
        g_warning("Failed to register SNI object: %s", err->message);
        g_clear_error(&err);
    }

    char legacy_path[128];
    snprintf(legacy_path, sizeof(legacy_path), "/org/ayatana/NotificationItem/diction");
    sni_legacy_id = g_dbus_connection_register_object(connection, legacy_path, sni_info->interfaces[0], &sni_vtable, NULL, NULL, &err);
    if (!sni_legacy_id) {
        g_warning("Failed to register legacy SNI object: %s", err->message);
        g_clear_error(&err);
    }

    char menu_path[160];
    snprintf(menu_path, sizeof(menu_path), "%s/Menu", base_path);
    dbusmenu_id = g_dbus_connection_register_object(connection, menu_path, dbusmenu_info->interfaces[0], &dbusmenu_vtable, NULL, NULL, &err);
    if (!dbusmenu_id) {
        g_warning("Failed to register DBusMenu object: %s", err->message);
        g_clear_error(&err);
    }

    g_dbus_node_info_unref(sni_info);
    g_dbus_node_info_unref(dbusmenu_info);
    
    watcher_id = g_bus_watch_name_on_connection(connection, "org.kde.StatusNotifierWatcher",
                                                G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                on_watcher_appeared, NULL, NULL, NULL);
}



void tray_icon_init(GtkApplication *app, GtkWindow *main_window,
                    void (*show_app_cb)(void),
                    void (*toggle_scan_cb)(void),
                    void (*quit_cb)(void)) {
    if (dbus_conn != NULL) return; // already init

    app_ref = app;
    main_win_ref = main_window;
    show_app_callback = show_app_cb;
    scan_toggle_cb = toggle_scan_cb;
    quit_app_cb = quit_cb;

    GDBusConnection *conn = g_application_get_dbus_connection(G_APPLICATION(app));
    if (!conn) {
        /* No DBus connection available (e.g. not running in a session or single-instance disabled) */
        return;
    }

    g_free(owned_bus_name);
    const char *app_id = g_application_get_application_id(G_APPLICATION(app));
    owned_bus_name = g_strdup(app_id ? app_id : "io.github.fastrizwaan.diction");

    if (main_window) {
        visible_handler_id = g_signal_connect(main_window, "notify::visible",
                                              G_CALLBACK(on_main_window_visible_changed), NULL);
        g_object_add_weak_pointer(G_OBJECT(main_window), (gpointer *)&main_win_ref);
    }

    on_bus_acquired(conn, owned_bus_name, NULL);
}

void tray_icon_destroy(void) {
    if (watcher_id != 0) {
        g_bus_unwatch_name(watcher_id);
        watcher_id = 0;
    }
    if (main_win_ref) {
        g_clear_signal_handler(&visible_handler_id, main_win_ref);
        g_object_remove_weak_pointer(G_OBJECT(main_win_ref), (gpointer *)&main_win_ref);
    }
    visible_handler_id = 0;
    if (dbus_conn) {
        if (dbusmenu_id != 0) {
            g_dbus_connection_unregister_object(dbus_conn, dbusmenu_id);
            dbusmenu_id = 0;
        }
        if (sni_legacy_id != 0) {
            g_dbus_connection_unregister_object(dbus_conn, sni_legacy_id);
            sni_legacy_id = 0;
        }
        if (sni_id != 0) {
            g_dbus_connection_unregister_object(dbus_conn, sni_id);
            sni_id = 0;
        }
    }
    if (dbus_conn) {
        g_object_unref(dbus_conn);
        dbus_conn = NULL;
    }
    sni_id = 0;
    sni_legacy_id = 0;
    dbusmenu_id = 0;
    app_ref = NULL;
    main_win_ref = NULL;
    show_app_callback = NULL;
    scan_toggle_cb = NULL;
    quit_app_cb = NULL;
    g_clear_pointer(&owned_bus_name, g_free);
}

void tray_icon_set_scan_active(gboolean active) {
    if (current_scan_active == active) return;
    current_scan_active = active;
    menu_changed();
}
