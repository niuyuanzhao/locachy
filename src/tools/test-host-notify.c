/* The actual notification server over private D-Bus buses, without a display.
 * The stand-ins below take test_ names so the base library linked beside
 * them keeps its own. */
#define say test_say
#define uptime test_uptime
#define text_px test_text_px
#define panel_font test_panel_font
#define panel_fonts_reload test_panel_fonts_reload
#define panel_font_size test_panel_font_size
#define panel_fill test_panel_fill
#define panel_text test_panel_text
#define panel_text_width test_panel_text_width
#define panel_text_cut test_panel_text_cut
#define panel_text_fit test_panel_text_fit
#define main locachy_bar_main
#include "../progs/bar.c"
#undef main
#include "i18n-stub.h"
#include <assert.h>

void say(const char *fmt, ...) { (void)fmt; }
double uptime(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
int text_px(double scale) { (void)scale; return 18; }
const struct panel_font *panel_font(int height, int bold) { (void)height; (void)bold; return NULL; }
int panel_fonts_reload(void) { return 0; }
void panel_font_size(const struct panel_font *font, int *w, int *h) { (void)font; *w = 9; *h = 18; }
void panel_fill(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh, uint32_t color)
{ (void)px;(void)w;(void)h;(void)stride;(void)x;(void)y;(void)bw;(void)bh;(void)color; }
void panel_text(uint32_t *px, int w, int h, int stride, int x, int y, const char *text,
                uint32_t fg, uint32_t bg, const struct panel_font *font)
{ (void)px;(void)w;(void)h;(void)stride;(void)x;(void)y;(void)text;(void)fg;(void)bg;(void)font; }
int panel_text_width(const char *text, const struct panel_font *font) { (void)font; return (int)strlen(text) * 9; }
size_t panel_text_cut(const char *text, int width, const struct panel_font *font)
{ (void)font; size_t n = (size_t)(width > 0 ? width / 9 : 0); return strlen(text) < n ? strlen(text) : n; }
void panel_text_fit(char *out, size_t size, const char *text, int width, const struct panel_font *font)
{ (void)width;(void)font;snprintf(out,size,"%.*s",(int)(size ? size-1 : 0),text); }

static int finished;
static GVariant *reply;
static GError *call_error;
static unsigned int closed_id, closed_reason, action_id;
static char action_name[64];
static void replied(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &call_error);
    finished = 1;
}
static void pump(void)
{
    while (g_main_context_iteration(NULL, FALSE)) {}
    usleep(1000);
}
static GVariant *call(GDBusConnection *client, const char *method, GVariant *params, const GVariantType *type)
{
    finished = 0;
    reply = NULL;
    call_error = NULL;
    g_dbus_connection_call(client, NOTES_NAME, NOTES_PATH, NOTES_NAME, method, params, type,
                           G_DBUS_CALL_FLAGS_NONE, 2000, NULL, replied, NULL);
    for (int i = 0; !finished && i < 4000; i++) pump();
    if (call_error) fprintf(stderr, "%s: %s\n", method, call_error->message);
    assert(finished && reply && !call_error);
    return reply;
}
static void signalled(GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                      const gchar *signal, GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)data;
    if (strcmp(signal, "NotificationClosed") == 0) {
        g_variant_get(params, "(uu)", &closed_id, &closed_reason);
    } else if (strcmp(signal, "ActionInvoked") == 0) {
        const char *name;
        g_variant_get(params, "(u&s)", &action_id, &name);
        snprintf(action_name, sizeof action_name, "%s", name);
    }
}
static GDBusConnection *connect_bus(const char *address)
{
    GError *error = NULL;
    GDBusConnection *conn = g_dbus_connection_new_for_address_sync(
        address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    if (error) fprintf(stderr, "%s\n", error->message);
    assert(conn && !error);
    return conn;
}
static unsigned int notify(GDBusConnection *client, unsigned int replaces, int timeout, int action, const char *summary)
{
    const gchar *actions[] = { "default", "Open", NULL }, *none[] = { NULL };
    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    GVariant *result = call(client, "Notify", g_variant_new("(susss^asa{sv}i)", "Cloud drives", replaces, "",
        summary, "Cloud: authentication rejected. Open Settings > Cloud drives.", action ? actions : none,
        &hints, timeout), G_VARIANT_TYPE("(u)"));
    unsigned int id;
    g_variant_get(result, "(u)", &id);
    g_variant_unref(result);
    return id;
}
int main(void)
{
    assert(getenv("DBUS_SESSION_BUS_ADDRESS"));
    active = 0; /* queue and standard protocol are real; overlays have no display */
    dbus_connect(&host_notes, NULL);
    for (int i = 0; !host_notes.exports[EXPORT_NOTES].own && i < 4000; i++) pump();
    assert(host_notes.conn && host_notes.exports[EXPORT_NOTES].object && host_notes.exports[EXPORT_NOTES].own && !trays);
    GDBusConnection *client = connect_bus(getenv("DBUS_SESSION_BUS_ADDRESS"));
    g_dbus_connection_signal_subscribe(client, NULL, NOTES_NAME, NULL, NOTES_PATH, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, signalled, NULL, NULL);
    for (int i = 0; i < 50; i++) pump();
    GVariant *result = call(client, "GetCapabilities", NULL, G_VARIANT_TYPE("(as)"));
    gchar **caps = NULL;
    g_variant_get(result, "(^as)", &caps);
    assert(g_strv_length(caps) == 4 && strcmp(caps[0], "body") == 0 && strcmp(caps[1], "body-markup") == 0 &&
           strcmp(caps[2], "actions") == 0 && strcmp(caps[3], "persistence") == 0);
    g_strfreev(caps);
    g_variant_unref(result);
    unsigned int id = notify(client, 0, 0, 1, "Authentication required");
    assert(id && nnotes == 1 && notes_stats(NULL, NULL, 0) == 1 && !notes[0].container[0] && notes[0].has_default);
    assert(strcmp(notes[0].summary, "Authentication required") == 0);
    puts("PASS host notification uses the standard session-bus interface with no container identity");

    assert(notify(client, id, 0, 1, "Still requires authentication") == id && nnotes == 1);
    assert(strcmp(notes[0].summary, "Still requires authentication") == 0);
    puts("PASS standard replaces_id updates the host notification instead of adding a popup");

    popup_hits = (struct note_hit_list){ .hover = -1, .height = 64 }; /* as notes_draw lays them out */
    note_hit_add(&popup_hits, 0, 0, 320, 64, NOTE_HIT_CARD, 0, 0);
    notes_ovl.scale120 = 120;
    notes_pointer(&notes_ovl, OVERLAY_TAP, 10, 10, BTN_LEFT);
    for (int i = 0; (!closed_id || !action_id) && i < 2000; i++) pump();
    assert(nnotes == 0 && closed_id == id && closed_reason == 2 && action_id == id && strcmp(action_name, "default") == 0);
    assert(!again.pending && !activation.name[0]);
    puts("PASS host click sends ActionInvoked and dismissed without opening an application tray");

    closed_id = closed_reason = action_id = 0;
    id = notify(client, 0, 0, 0, "Recovered");
    result = call(client, "CloseNotification", g_variant_new("(u)", id), NULL);
    g_variant_unref(result);
    for (int i = 0; !closed_id && i < 2000; i++) pump();
    assert(!nnotes && closed_id == id && closed_reason == 3 && !action_id);
    puts("PASS recovery can close the standard host notification");

    /* Pause semantics across inactive->active transition, and history retention on expiry. */
    closed_id = closed_reason = 0;
    id = notify(client, 0, 100, 0, "Short notification");
    notes[0].shown_at = uptime() - 1.0;
    notes_tick();
    assert(notes_stats(NULL, NULL, 0) == 1 && nnotes == 1); /* paused while home is visible */
    active = 1;
    notes_tick(); /* first tick after returning from Home must NOT charge inactive elapsed time */
    assert(notes_stats(NULL, NULL, 0) == 1 && nnotes == 1);
    notes[0].shown_at = uptime() - 1.0;
    notes_tick(); /* now active time elapsed: popup expires into Notification Center history */
    active = 0;
    notes_tick();
    for (int i = 0; !closed_id && i < 2000; i++) pump();
    assert(notes_stats(NULL, NULL, 0) == 0 && nnotes == 1 && !notes[0].popup && closed_id == id && closed_reason == 1);
    puts("PASS host notification expiry pauses across resume and retains history in Notification Center");

    /* The seat released, the desktop in a view of another computer: its time runs from the view's beginning. */
    struct bar view = { .l.watch.snapshot.name = "EXTD-1" };
    closed_id = closed_reason = 0;
    id = notify(client, 0, 100, 0, "Seen in a view");
    notes[0].shown_at = uptime() - 1.0;
    bars = &view;
    notes_tick();
    assert(notes_stats(NULL, NULL, 0) == 1);
    notes[0].shown_at = uptime() - 1.0;
    notes_tick();
    bars = NULL;
    for (int i = 0; !closed_id && i < 2000; i++) pump();
    assert(!active && notes_stats(NULL, NULL, 0) == 0 && closed_id == id && closed_reason == 1);
    puts("PASS a notification's time runs in a view while the seat is released");

    /* Markup sanitizer preserves non-HTML angle brackets and strips real notification tags. */
    char clean[128];
    note_plain_body(clean, sizeof clean, "<b>Hi</b> <Alice> a < b &amp; c > d<br/>line2");
    assert(strcmp(clean, "Hi <Alice> a < b & c > d\nline2") == 0);
    puts("PASS markup sanitizer strips notification tags while keeping plain angle-bracket text");

    /* Do Not Disturb suppresses normal popups while retaining history, and still shows critical. */
    notes_dnd = 1;
    unsigned int dnd_id = notify(client, 0, 5000, 0, "Muted normal");
    assert(dnd_id && notes_stats(NULL, NULL, 0) == 0 && notes[0].id == dnd_id && notes[0].unread);
    GVariantBuilder chints;
    g_variant_builder_init(&chints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&chints, "{sv}", "urgency", g_variant_new_byte(2));
    const gchar *act_pair[] = { "reply", "Reply", "default", "Open", NULL };
    GVariant *cres = call(client, "Notify", g_variant_new("(susss^asa{sv}i)", "Battery", 0u, "",
        "Critical alert", "Plug in now", act_pair, &chints, 5000), G_VARIANT_TYPE("(u)"));
    unsigned int crit_id = 0;
    g_variant_get(cres, "(u)", &crit_id);
    g_variant_unref(cres);
    assert(crit_id && notes_stats(NULL, NULL, 0) == 1 && notes[0].id == crit_id && notes[0].urgency == 2);
    assert(notes[0].nactions == 1 && strcmp(notes[0].actions[0].key, "reply") == 0 && strcmp(notes[0].actions[0].label, "Reply") == 0);
    notes_dnd = 0;
    /* Bursting 3 finite popups must NOT demote/evict the critical popup. */
    for (int k = 0; k < 3; k++) assert(notify(client, 0, 5000, 0, "Burst finite"));
    int crit_still_popup = 0;
    for (int k = 0; k < nnotes; k++) if (notes[k].id == crit_id && notes[k].popup) crit_still_popup = 1;
    assert(notes_stats(NULL, NULL, 0) == NOTES && crit_still_popup);
    /* Clear All from Notification Center clears history and live popups. */
    center_hits = (struct note_hit_list){ .hover = -1, .height = 24 };
    note_hit_add(&center_hits, 0, 0, 80, 24, NOTE_HIT_CLEAR, -1, 0);
    notes_center_ovl.scale120 = 120;
    notes_pointer(&notes_center_ovl, OVERLAY_TAP, 10, 10, BTN_LEFT);
    assert(nnotes == 0 && notes_stats(NULL, NULL, 0) == 0);
    puts("PASS DND, critical non-eviction, named actions, and Notification Center Clear All work");

    id = notify(client, 0, 0, 0, "Before reconnect");
    assert(id && nnotes == 1 && notes_stats(NULL, NULL, 0) == 1);
    g_dbus_connection_close_sync(host_notes.conn, NULL, NULL);
    for (int i = 0; host_notes.conn && i < 2000; i++) pump();
    assert(!host_notes.conn && notes_stats(NULL, NULL, 0) == 0 && !host_notes.exports[EXPORT_NOTES].own && !host_notes.exports[EXPORT_NOTES].object);
    assert(nnotes == 1 && !notes[0].live);
    host_notes.retry_at = 0;
    dbus_connect(&host_notes, NULL);
    for (int i = 0; !host_notes.exports[EXPORT_NOTES].own && i < 4000; i++) pump();
    assert(host_notes.conn && host_notes.exports[EXPORT_NOTES].own);
    for (int i = 0; i < 50; i++) pump();
    id = notify(client, 0, 0, 0, "After reconnect");
    assert(id && notes_stats(NULL, NULL, 0) == 1);
    puts("PASS a closed host bus connection clears live popups, keeps history non-live, and reconnects");

    dbus_closed(host_notes.conn, FALSE, NULL, &host_notes);
    nnotes = 0;
    g_object_unref(client);

    GTestDBus *private_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(private_bus);
    struct tray app = { .name = "demo" };
    trays = &app;
    app.conn = connect_bus(g_test_dbus_get_bus_address(private_bus));
    dbus_exports(&app, 1);
    client = connect_bus(g_test_dbus_get_bus_address(private_bus));
    for (int i = 0; i < 50; i++) pump();
    id = notify(client, 0, 0, 1, "Container notification");
    assert(id && nnotes == 1 && strcmp(notes[0].container, "demo") == 0 && app.notified);
    assert(notify(client, id, 0, 1, "Container replacement") == id && nnotes == 1);
    result = call(client, "CloseNotification", g_variant_new("(u)", id), NULL);
    g_variant_unref(result);
    assert(nnotes == 0);
    puts("PASS container-private notification ownership, replacement and close remain unchanged");

    /* Security hardening regressions: SNI validation, item cap, host non-eviction,
     * container rate limit, symlinked bus rejection, and program:* isolation gate. */
    finished = 0; reply = NULL; call_error = NULL;
    g_dbus_connection_call(client, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
                           g_variant_new("(s)", "not a valid bus name!"), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, replied, NULL);
    for (int i = 0; !finished && i < 4000; i++) pump();
    assert(finished && !reply && call_error);
    g_clear_error(&call_error);
    finished = 0; reply = NULL; call_error = NULL;
    g_dbus_connection_call(client, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
                           g_variant_new("(s)", "/bad//path"), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, replied, NULL);
    for (int i = 0; !finished && i < 4000; i++) pump();
    assert(finished && !reply && call_error);
    g_clear_error(&call_error);
    for (int k = 0; k < MAX_TRAY_ITEMS_PER_APP; k++) {
        char item_path[64];
        snprintf(item_path, sizeof item_path, "/Item%d", k);
        finished = 0; reply = NULL; call_error = NULL;
        g_dbus_connection_call(client, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
                               g_variant_new("(s)", item_path), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, replied, NULL);
        for (int i = 0; !finished && i < 4000; i++) pump();
        assert(finished && reply && !call_error);
        g_variant_unref(reply);
    }
    finished = 0; reply = NULL; call_error = NULL;
    g_dbus_connection_call(client, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
                           g_variant_new("(s)", "/ItemOverflow"), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, replied, NULL);
    for (int i = 0; !finished && i < 4000; i++) pump();
    assert(finished && !reply && call_error);
    g_clear_error(&call_error);
    puts("PASS SNI registration validates bus/path names and enforces per-app item limit");

    /* Container notifications cannot evict host popups and are rate-limited. */
    nnotes = 0;
    for (int k = 0; k < NOTES; k++) {
        notes[k] = (struct note){ .id = (uint32_t)(100 + k), .popup = 1, .live = 1, .urgency = 1, .time = 5000 };
        nnotes++;
    }
    app.note_window_start = 0;
    app.note_window_count = 0;
    unsigned int cid = notify(client, 0, 5000, 0, "Container burst");
    assert(cid && notes_stats(NULL, NULL, 0) == NOTES && notes_stats(NULL, NULL, 1) == NOTES);
    assert(strcmp(notes[0].container, "demo") == 0 && !notes[0].popup);
    /* Burst past NOTE_RATE_BURST is rejected with an error. */
    for (int k = 1; k < NOTE_RATE_BURST; k++) assert(notify(client, 0, 5000, 0, "Rate fill"));
    finished = 0; reply = NULL; call_error = NULL;
    {
        const gchar *none[] = { NULL };
        GVariantBuilder hints;
        g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
        g_dbus_connection_call(client, NOTES_NAME, NOTES_PATH, NOTES_NAME, "Notify",
                               g_variant_new("(susss^asa{sv}i)", "Spam", 0u, "", "Rate limited", "Body", none, &hints, 5000),
                               G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, replied, NULL);
        for (int i = 0; !finished && i < 4000; i++) pump();
        assert(finished && !reply && call_error);
        g_clear_error(&call_error);
    }
    /* Control characters are stripped before logging. */
    char sanitized[32];
    log_sanitize(sanitized, sizeof sanitized, "ok\x1b[31m\n\r\x7f");
    assert(strcmp(sanitized, "ok?[31m???") == 0);
    puts("PASS container notifications cannot evict host popups, enforce rate limits, and sanitize log text");

    /* Symlinked container bus directories/sockets and group/world-writable dirs are rejected. */
    char bus_root[] = "/tmp/bar-bus-trust-XXXXXX";
    assert(mkdtemp(bus_root));
    char dir_a[256], dir_bus[256], sock_real[256], sock_link[256];
    snprintf(dir_a, sizeof dir_a, "%s/demo", bus_root);
    snprintf(dir_bus, sizeof dir_bus, "%s/bus", dir_a);
    snprintf(sock_real, sizeof sock_real, "%s/real.sock", bus_root);
    snprintf(sock_link, sizeof sock_link, "%s/bus", dir_bus);
    assert(mkdir(dir_a, 0700) == 0 && mkdir(dir_bus, 0700) == 0);
    int sfd = base_unix_listen(sock_real, SOCK_STREAM, 0600);
    assert(sfd >= 0);
    assert(symlink(sock_real, sock_link) == 0);
    assert(!tray_bus_trusted(bus_root, "demo"));
    assert(unlink(sock_link) == 0);
    int sfd2 = base_unix_listen(sock_link, SOCK_STREAM, 0600);
    assert(sfd2 >= 0);
    assert(tray_bus_trusted(bus_root, "demo"));
    assert(chmod(dir_bus, 0770) == 0 && !tray_bus_trusted(bus_root, "demo"));
    assert(chmod(dir_bus, 0700) == 0 && tray_bus_trusted(bus_root, "demo"));
    assert(!tray_bus_trusted(bus_root, "../demo"));
    close(sfd); close(sfd2);
    unlink(sock_link); unlink(sock_real); rmdir(dir_bus); rmdir(dir_a); rmdir(bus_root);
    /* program:* targets require the same isolated-caller confirmation as host programs. */
    assert(is_host_or_program("program:edit") && is_host_or_program("program:view") &&
           is_host_or_program("program:archive") && !is_host_or_program("box"));
    puts("PASS symlinked/writable container bus paths are rejected and program:* requires isolated confirmation");

    dbus_closed(app.conn, FALSE, NULL, &app);
    g_object_unref(client);
    trays = NULL;
    for (int i = 0; i < 50; i++) pump();
    g_test_dbus_down(private_bus);
    g_object_unref(private_bus);
    return 0;
}
