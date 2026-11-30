#include <glib.h>
#include <gio/gio.h>
#include "sni-exporter.h"

/* ── bus setup ─────────────────────────────────────── */

static GTestDBus *test_bus = NULL;

static void setup_bus(void) {
    test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
}

static void teardown_bus(void) {
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
    test_bus = NULL;
}

/* ── helpers ───────────────────────────────────────── */

static void drain(void) {
    /* Drain pending GLib main context events (D-Bus registration is async) */
    for (int i = 0; i < 10; i++) {
        g_main_context_iteration(NULL, FALSE);
    }
}

static SniExporter *make_tray(const char *item_id) {
    SniExporter *t = sni_exporter_new_with_menu_path(item_id, "/TestMenu");
    sni_exporter_start(t, NULL);
    drain();
    return t;
}

typedef struct {
    GVariant *result;
    GError *error;
    gboolean done;
} MenuCallState;

static void on_menu_call_done(GObject *source_object,
                              GAsyncResult *res,
                              gpointer user_data) {
    MenuCallState *state = user_data;
    state->result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), res, &state->error);
    state->done = TRUE;
}

static GVariant *call_menu(SniExporter *tray, const char *method, GVariant *params) {
    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    g_assert_no_error(err);

    MenuCallState state = {0};
    g_dbus_connection_call(
        conn,
        sni_exporter_get_bus_name(tray),
        sni_exporter_get_menu_path(tray),
        "com.canonical.dbusmenu",
        method,
        params,
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        3000,
        NULL,
        on_menu_call_done,
        &state);

    while (!state.done) {
        g_main_context_iteration(NULL, TRUE);
    }

    g_assert_no_error(state.error);
    g_object_unref(conn);
    return state.result;
}

static GVariant *empty_group_properties_params(void) {
    GVariant *children[] = {
        g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0),
        g_variant_new_strv(NULL, 0),
    };

    return g_variant_new_tuple(children, 2);
}

/* ── test 1: toggle item emits toggle-type (string) and toggle-state (int32) ── */

static void test_toggle_item_properties(void) {
    SniExporter *tray = make_tray("toggle-test");

    sni_exporter_menu_begin(tray);
    sni_exporter_menu_add_toggle_item(tray, "opt", "Option", NULL, TRUE);
    sni_exporter_menu_end(tray);
    drain();

    /* GetGroupProperties with empty ids list → returns all items */
    GVariant *reply = call_menu(tray, "GetGroupProperties",
                                 empty_group_properties_params());
    g_assert_nonnull(reply);

    GVariant *arr = g_variant_get_child_value(reply, 0);

    gboolean found_toggle = FALSE;
    for (gsize i = 0; i < g_variant_n_children(arr); i++) {
        GVariant *entry = g_variant_get_child_value(arr, i);
        gint32 id;
        GVariant *dict;
        g_variant_get(entry, "(i@a{sv})", &id, &dict);

        if (id == 0) { /* root node, skip */
            g_variant_unref(dict);
            g_variant_unref(entry);
            continue;
        }

        GVariant *tt = g_variant_lookup_value(dict, "toggle-type", G_VARIANT_TYPE_STRING);
        g_assert_nonnull(tt);
        g_assert_cmpstr(g_variant_get_string(tt, NULL), ==, "checkmark");
        g_variant_unref(tt);

        /* toggle-state MUST be int32, not boolean */
        GVariant *ts = g_variant_lookup_value(dict, "toggle-state", G_VARIANT_TYPE_INT32);
        g_assert_nonnull(ts);
        g_assert_cmpint(g_variant_get_int32(ts), ==, 1);
        g_variant_unref(ts);

        found_toggle = TRUE;
        g_variant_unref(dict);
        g_variant_unref(entry);
    }
    g_assert_true(found_toggle);

    g_variant_unref(arr);
    g_variant_unref(reply);
    sni_exporter_free(tray);
}

/* ── test: submenu nesting and radio items in GetLayout ── */

static void test_submenu_and_radio(void) {
    SniExporter *tray = make_tray("submenu-test");

    sni_exporter_menu_begin(tray);
    sni_exporter_menu_add_action_item(tray, "top", "Top", NULL);
    sni_exporter_menu_begin_submenu(tray, "Outputs", NULL);
    sni_exporter_menu_add_radio_item(tray, "out-a", "A", NULL, TRUE);
    sni_exporter_menu_add_radio_item(tray, "out-b", "B", NULL, FALSE);
    sni_exporter_menu_end_submenu(tray);
    sni_exporter_menu_add_action_item(tray, "after", "After", NULL);
    sni_exporter_menu_end(tray);
    drain();

    GVariant *reply = call_menu(tray, "GetLayout",
                                g_variant_new("(ii@as)", 0, -1, g_variant_new_strv(NULL, 0)));
    GVariant *root = g_variant_get_child_value(reply, 1);
    GVariant *top_children = g_variant_get_child_value(root, 2);
    /* Top, Outputs, After at the top level; the radio items live inside Outputs */
    g_assert_cmpuint(g_variant_n_children(top_children), ==, 3);

    GVariant *sub = g_variant_get_variant(g_variant_get_child_value(top_children, 1));
    GVariant *sub_props = g_variant_get_child_value(sub, 1);
    GVariant *display = g_variant_lookup_value(sub_props, "children-display", G_VARIANT_TYPE_STRING);
    g_assert_nonnull(display);
    g_assert_cmpstr(g_variant_get_string(display, NULL), ==, "submenu");

    GVariant *sub_children = g_variant_get_child_value(sub, 2);
    g_assert_cmpuint(g_variant_n_children(sub_children), ==, 2);
    GVariant *radio = g_variant_get_variant(g_variant_get_child_value(sub_children, 0));
    GVariant *radio_props = g_variant_get_child_value(radio, 1);
    GVariant *tt = g_variant_lookup_value(radio_props, "toggle-type", G_VARIANT_TYPE_STRING);
    g_assert_cmpstr(g_variant_get_string(tt, NULL), ==, "radio");
    GVariant *ts = g_variant_lookup_value(radio_props, "toggle-state", G_VARIANT_TYPE_INT32);
    g_assert_cmpint(g_variant_get_int32(ts), ==, 1);

    /* GetLayout for the submenu id alone returns only its two children */
    gint32 sub_id = 0;
    g_variant_get_child(sub, 0, "i", &sub_id);
    GVariant *sub_reply = call_menu(tray, "GetLayout",
                                    g_variant_new("(ii@as)", sub_id, -1, g_variant_new_strv(NULL, 0)));
    GVariant *sub_root = g_variant_get_child_value(sub_reply, 1);
    g_assert_cmpuint(g_variant_n_children(g_variant_get_child_value(sub_root, 2)), ==, 2);

    sni_exporter_free(tray);
}

/* ── test 2: action item has NO toggle-type property ── */

static void test_action_item_no_toggle(void) {
    SniExporter *tray = make_tray("action-test");

    sni_exporter_menu_begin(tray);
    sni_exporter_menu_add_action_item(tray, "act", "Action", NULL);
    sni_exporter_menu_end(tray);
    drain();

    GVariant *reply = call_menu(tray, "GetGroupProperties",
                                 empty_group_properties_params());
    g_assert_nonnull(reply);

    GVariant *arr = g_variant_get_child_value(reply, 0);
    for (gsize i = 0; i < g_variant_n_children(arr); i++) {
        GVariant *entry = g_variant_get_child_value(arr, i);
        gint32 id;
        GVariant *dict;
        g_variant_get(entry, "(i@a{sv})", &id, &dict);
        if (id != 0) {
            GVariant *tt = g_variant_lookup_value(dict, "toggle-type", NULL);
            g_assert_null(tt);
        }
        g_variant_unref(dict);
        g_variant_unref(entry);
    }

    g_variant_unref(arr);
    g_variant_unref(reply);
    sni_exporter_free(tray);
}

/* ── test 3: event dispatch calls callback for action, not for separator ── */

static int g_callback_count = 0;

static void on_test_action(const char *id, void *data) {
    (void)id; (void)data;
    g_callback_count++;
}

static void test_event_dispatch(void) {
    SniExporter *tray = make_tray("event-test");
    g_callback_count = 0;

    sni_exporter_menu_begin(tray);
    sni_exporter_menu_add_action_item(tray, "act", "Action", NULL);
    sni_exporter_menu_add_separator(tray);
    sni_exporter_menu_end(tray);
    sni_exporter_set_action_callback(tray, on_test_action, NULL, NULL);
    drain();

    /* GetLayout to find the action item id (should be 1, root is 0) */
    /* Fire Event on item id=1 with type "clicked" */
    GVariant *reply = call_menu(tray, "Event",
        g_variant_new("(isvu)", 1, "clicked",
                      g_variant_new_int32(0), (guint32)0));
    drain();

    g_assert_cmpint(g_callback_count, ==, 1);

    if (reply) g_variant_unref(reply);
    sni_exporter_free(tray);
}

/* ── main ──────────────────────────────────────────── */

static void build_menu(SniExporter *tray, gboolean with_b) {
    sni_exporter_menu_begin(tray);
    sni_exporter_menu_add_radio_item(tray, "out-a", "A", NULL, TRUE);
    if (with_b) {
        sni_exporter_menu_add_radio_item(tray, "out-b", "B", NULL, FALSE);
    }
    sni_exporter_menu_add_separator(tray);
    sni_exporter_menu_add_action_item(tray, "quit", "Quit", NULL);
    sni_exporter_menu_end(tray);
    drain();
}

/* revision and id of the last top-level item */
static void layout_info(SniExporter *tray, guint32 *revision, gint32 *last_id) {
    GVariant *reply = call_menu(tray, "GetLayout",
                                g_variant_new("(ii@as)", 0, -1, g_variant_new_strv(NULL, 0)));
    g_variant_get_child(reply, 0, "u", revision);
    GVariant *children = g_variant_get_child_value(g_variant_get_child_value(reply, 1), 2);
    GVariant *last = g_variant_get_variant(g_variant_get_child_value(children, g_variant_n_children(children) - 1));
    g_variant_get_child(last, 0, "i", last_id);
    g_variant_unref(last);
    g_variant_unref(children);
    g_variant_unref(reply);
}

static void test_rebuild_ids(void) {
    SniExporter *tray = make_tray("rebuild-test");
    guint32 rev1, rev2, rev3;
    gint32 id1, id2, id3;

    build_menu(tray, FALSE);
    layout_info(tray, &rev1, &id1);
    /* identical rebuild: same ids, no new revision */
    build_menu(tray, FALSE);
    layout_info(tray, &rev2, &id2);
    g_assert_cmpuint(rev2, ==, rev1);
    g_assert_cmpint(id2, ==, id1);
    /* changed menu: new revision and ids never used before */
    build_menu(tray, TRUE);
    layout_info(tray, &rev3, &id3);
    g_assert_cmpuint(rev3, >, rev1);
    g_assert_cmpint(id3, >, id1);

    sni_exporter_free(tray);
}

static char *item_id_property(SniExporter *tray) {
    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    g_assert_no_error(err);
    /* async + main loop: the item is served from this thread */
    MenuCallState state = {0};
    g_dbus_connection_call(conn, sni_exporter_get_bus_name(tray), "/StatusNotifierItem",
                           "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", "org.kde.StatusNotifierItem", "Id"),
                           G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, on_menu_call_done, &state);
    while (!state.done) {
        g_main_context_iteration(NULL, TRUE);
    }
    g_assert_no_error(state.error);
    GVariant *reply = state.result;
    GVariant *value = NULL;
    g_variant_get(reply, "(v)", &value);
    char *id = g_variant_dup_string(value, NULL);
    g_variant_unref(value);
    g_variant_unref(reply);
    g_object_unref(conn);
    return id;
}

/* several items in one process: each one is served at /StatusNotifierItem of its own connection */
static void test_two_items(void) {
    SniExporter *a = make_tray("multi-a");
    SniExporter *b = make_tray("multi-b");
    drain();

    char *id_a = item_id_property(a);
    char *id_b = item_id_property(b);
    g_assert_cmpstr(id_a, ==, "multi-a");
    g_assert_cmpstr(id_b, ==, "multi-b");
    g_free(id_a);
    g_free(id_b);

    sni_exporter_free(a);
    sni_exporter_free(b);
}

/* IconPixmap returns the bytes given to set_icon_argb, with the size */
static void test_pixmap(void) {
    SniExporter *tray = make_tray("pixmap-test");
    guint8 argb[2 * 3 * 4];
    for (gsize i = 0; i < sizeof argb; i++)
        argb[i] = (guint8) (i * 7);
    sni_exporter_set_icon_argb(tray, 2, 3, argb, sizeof argb);
    drain();

    GError *err = NULL;
    GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    g_assert_no_error(err);
    MenuCallState state = {0};
    g_dbus_connection_call(conn, sni_exporter_get_bus_name(tray), "/StatusNotifierItem",
                           "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", "org.kde.StatusNotifierItem", "IconPixmap"),
                           G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, on_menu_call_done, &state);
    while (!state.done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_no_error(state.error);
    GVariant *value = NULL;
    g_variant_get(state.result, "(v)", &value);
    g_assert_cmpuint(g_variant_n_children(value), ==, 1);
    gint32 w, h;
    GVariant *bytes = NULL;
    g_variant_get_child(value, 0, "(ii@ay)", &w, &h, &bytes);
    g_assert_cmpint(w, ==, 2);
    g_assert_cmpint(h, ==, 3);
    gsize len = 0;
    const guint8 *data = g_variant_get_fixed_array(bytes, &len, sizeof(guint8));
    g_assert_cmpmem(data, len, argb, sizeof argb);
    g_variant_unref(bytes);
    g_variant_unref(value);
    g_variant_unref(state.result);
    g_object_unref(conn);
    sni_exporter_free(tray);
}

int main(int argc, char **argv) {
    setup_bus();
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/menu/toggle_item_properties", test_toggle_item_properties);
    g_test_add_func("/menu/action_item_no_toggle",  test_action_item_no_toggle);
    g_test_add_func("/menu/event_dispatch",         test_event_dispatch);
    g_test_add_func("/menu/submenu_and_radio",      test_submenu_and_radio);
    g_test_add_func("/menu/rebuild_ids",            test_rebuild_ids);
    g_test_add_func("/item/two_items",              test_two_items);
    g_test_add_func("/item/pixmap",                 test_pixmap);

    int result = g_test_run();
    teardown_bus();
    return result;
}
