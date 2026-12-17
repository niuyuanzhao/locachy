/* Session actions and the live editor adapter. Included after edit's document,
 * tab, dialog and split helpers, before edit-actions.inc. The storage module
 * deliberately knows nothing about these screen/editor globals. */
#include "edit-session.h"
#include <glib.h>

static char session_name[EDIT_SESSION_MAX_NAME + 1] = "default";
static int session_enabled, session_blocked, session_last_error;
static int session_owner = -1; /* edit_session_own's claim on session_name */
static double session_next, session_max_due;
static char session_digest[65];

static void session_error(const char *target, const char *operation, const char *fmt, int error, int keep_hint)
{
    const char *name = target && *target ? target : session_name;
    char message[768];
    int n = snprintf(message, sizeof message, fmt, name, strerror(error));
    if (n >= 0 && (size_t)n < sizeof message && keep_hint)
        snprintf(message + n, sizeof message - (size_t)n, "\n%s",
                 _("The existing checkpoint has been kept. Use another session name to continue without replacing it."));
    say("edit: session %s: %s: %s", name, operation, strerror(error));
    error_box(message);
}

/* One edit window per session: claim NAME before recording it. A refusal
 * has been shown (BUSY, with the session's name, when another window
 * records it); *fd is -1 then. */
static int session_claim(const char *name, int *fd, const char *busy)
{
    int e = edit_session_own(name, fd);
    if (e) session_error(name, "claim", e == EBUSY ? busy : _("Could not claim session '%s' for this window: %s."), e, e != EBUSY);
    return e;
}

#define SESSION_BUSY_KEPT N_("Session '%s' is open in another edit window.\n" \
    "Close it there or choose another session. Nothing in this window was changed.")

static int session_capture(struct edit_session_state *out, int discard_modified)
{
    memset(out, 0, sizeof *out);
    if (ndocs < 0 || (unsigned)ndocs > EDIT_SESSION_MAX_DOCUMENTS || nspaces < 1 ||
        (unsigned)nspaces > EDIT_SESSION_MAX_SPACES) return EFBIG;
    int *doc_map = calloc(ndocs ? (size_t)ndocs : 1, sizeof *doc_map);
    out->documents = calloc(ndocs ? (size_t)ndocs : 1, sizeof *out->documents);
    out->spaces = calloc((size_t)nspaces, sizeof *out->spaces);
    out->layout = edit_layout_encode(&view_layout);
    if (!doc_map || !out->documents || !out->spaces || !out->layout) goto memory;
    out->nspaces = (size_t)nspaces;
    out->active = active;
    out->sidebar = sidebar;
    out->sidebar_width = sidebar_width;
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        int mod = doc_modified(d);
        if (discard_modified && mod && (!d->path[0] || !d->st.st_ino || d->disk == DISK_DELETED)) {
            doc_map[i] = -1;
            continue;
        }
        int ni = (int)out->ndocuments++;
        doc_map[i] = ni;
        struct edit_session_document *to = &out->documents[ni];
        to->format = d->format;
        to->readonly = d->readonly;
        if (d->path[0] && !(to->path = strdup(d->path))) goto memory;
        if (discard_modified && mod) {
            /* Keep the open file tab in the session without its discarded unsaved edits. */
            to->modified = 0;
            to->length = 0;
        } else {
            to->length = doc_len(d);
            to->modified = mod;
            if (to->modified && d->path[0] && d->st.st_ino) file_digest_hex(d->digest, to->base);
            if ((to->modified || !d->path[0]) && !(to->text = buffer_dup(&d->buf, 0, to->length))) goto memory;
        }
    }
    for (int s = 0; s < nspaces; s++) {
        struct edit_session_space *to = &out->spaces[s];
        int raw = spaces[s].ntabs;
        to->tabs = calloc(raw ? (size_t)raw : 1, sizeof *to->tabs);
        if (!to->tabs) goto memory;
        int kept = 0, cur = -1;
        for (int j = 0; j < raw; j++) {
            struct tab *t = &spaces[s].tabs[j];
            int document = -1;
            for (int i = 0; i < ndocs; i++) if (docs[i] == t->doc) { document = doc_map[i]; break; }
            if (document < 0) {
                if (!discard_modified) { free(doc_map); edit_session_free(out); return EINVAL; }
                continue;
            }
            if (j == spaces[s].cur) cur = kept;
            size_t lim = out->documents[document].length;
            to->tabs[kept++] = (struct edit_session_view){
                .document = document, .cursor = MIN(t->cursor, lim), .anchor = MIN(t->anchor, lim),
                .top = MIN(t->top, lim), .left = t->left, .sub = t->sub, .wrap = t->wrap,
                .numbers = t->numbers, .font_px = t->font_px
            };
        }
        to->ntabs = (size_t)kept;
        if (kept == 0) to->current = -1;
        else if (cur >= 0) to->current = cur;
        else to->current = kept - 1;
    }
    free(doc_map);
    return 0;
memory:
    free(doc_map);
    edit_session_free(out);
    return ENOMEM;
}

/* Build every replacement document, tab and splitter before touching the live
 * editor. A corrupt/missing/unreadable target never discards the current work. */
static int session_apply(const struct edit_session_state *state)
{
    if (state->nspaces < 1 || state->nspaces > MAX_SPACES || state->ndocuments > INT_MAX) return EFBIG;
    struct doc **prepared = calloc(state->ndocuments ? state->ndocuments : 1, sizeof *prepared);
    struct space next[MAX_SPACES] = {0};
    struct edit_layout next_layout = {0};
    int e = ENOMEM;
    if (!prepared) return e;
    if (edit_layout_decode(&next_layout, state->layout, (int)state->nspaces) < 0) { e = EINVAL; goto fail; }
    for (size_t i = 0; i < state->ndocuments; i++) {
        const struct edit_session_document *from = &state->documents[i];
        struct doc *d = new_doc(0);
        if (!d) goto fail;
        prepared[i] = d;
        struct docui *u = ui_of(d);
        u->reopen_encoding = from->format.encoding + 1;
        if (from->path) base_copy_z(d->path, sizeof d->path, from->path);
        if (from->text) {
            if (doc_set_text(d, from->text, from->length) < 0) goto fail;
            if (d->path[0] && from->modified) {
                /* The recovered edits are relative to the bytes recorded at
                 * checkpoint time, never to whatever the disk holds now. */
                char target[PATH_MAX], now_hex[2 * DIGEST_SIZE + 1] = "";
                uint8_t now_digest[DIGEST_SIZE];
                struct stat st;
                file_as_user(1);
                file_resolve(d->path, target, sizeof target);
                int there = stat(target, &st) == 0;
                file_as_user(0);
                if (there && !file_digest(target, now_digest)) file_digest_hex(now_digest, now_hex);
                if (from->base[0]) {
                    for (int k = 0; k < DIGEST_SIZE; k++) {
                        unsigned byte;
                        sscanf(from->base + 2 * k, "%2x", &byte);
                        d->digest[k] = (uint8_t)byte;
                    }
                }
                if (there) d->st = st;
                if (!there) d->disk = from->base[0] ? DISK_DELETED : DISK_NONE;
                else if (!from->base[0]) d->disk = DISK_CREATED;
                else if (strcmp(now_hex, from->base)) d->disk = DISK_MODIFIED;
            }
            d->format = from->format;
            d->saved = from->modified ? -1 : 0;
            doc_detect_syntax(d);
        } else {
            if (!d->path[0] || load(d) < 0) { e = EIO; goto fail; }
            d->format = from->format;
        }
        d->readonly |= from->readonly;
        d->moved = moved;
    }
    for (size_t s = 0; s < state->nspaces; s++) {
        const struct edit_session_space *from = &state->spaces[s];
        next[s].tabs = calloc(from->ntabs ? from->ntabs : 1, sizeof *next[s].tabs);
        if (!next[s].tabs) goto fail;
        next[s].ntabs = next[s].size = (int)from->ntabs;
        next[s].cur = from->current;
        for (size_t j = 0; j < from->ntabs; j++) {
            const struct edit_session_view *v = &from->tabs[j];
            struct doc *d = prepared[v->document];
            size_t length = doc_len(d);
            struct tab *t = &next[s].tabs[j];
            *t = (struct tab){ .doc = d, .cursor = MIN(v->cursor, length), .anchor = MIN(v->anchor, length),
                .top = line_start(d, line_of(d, MIN(v->top, length))), .left = v->left, .sub = v->sub,
                .wrap = v->wrap, .numbers = v->numbers, .font_px = v->font_px, .goal = -1, .used = ++use_clock,
                .scrollbar = view_scrollbar_default, .minimap = view_minimap_default, .marks = view_marks_default,
                .icons = view_icons_default };
        }
    }
    while (ndocs) free_doc(docs[0]);
    free(docs);
    for (int s = 0; s < MAX_SPACES; s++) {
        for (int i = 0; i < spaces[s].ntabs; i++) {
            mc_free(&spaces[s].tabs[i]);
            fold_release(&spaces[s].tabs[i]);
        }
        free(spaces[s].tabs);
    }
    edit_layout_free(&view_layout);
    projects_free();
    project = NULL;
    docs = prepared;
    ndocs = (int)state->ndocuments;
    memcpy(spaces, next, sizeof spaces);
    nspaces = (int)state->nspaces;
    active = state->active;
    sidebar = state->sidebar;
    sidebar_width = state->sidebar_width;
    view_layout = next_layout;
    capture = CAP_NONE;
    tree_focus = tree_sel = tree_top = 0;
    primary_pending = 0;
    bar_kind = BAR_NONE;
    bar.focus = FOCUS_VIEW;
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        update_name(d);
        watch_doc(d, 1);
        language_opened(d);
        if (doc_modified(d))
            /* TRANSLATORS: %1$s is the document's path or "Untitled", %2$s is the session name. */
            post(d, NOTE_INFO, 1, 0, _("Unsaved changes to %s were restored from session '%s'."),
                 d->path[0] ? d->path : _("Untitled"), session_name);
        if (d->disk != DISK_NONE) {
            /* As check_disk's prompt: Save then asks Save Nevertheless. */
            d->disk_shown = d->disk;
            struct note *n = post(d, NOTE_WARNING, 1, 0, d->disk == DISK_DELETED ?
                _("The file '%s' was deleted or moved on disk after these unsaved changes were recorded.") :
                _("The file '%s' was changed on disk after these unsaved changes were recorded."), d->path);
            /* No one-click Reload here: it would drop the recovered edits.
             * File > Reload asks Save/Discard first; Save asks Save
             * Nevertheless while d->disk is set. */
            if (d->disk == DISK_DELETED) {
                n->actions[n->nactions++] = MSG_CLOSE_FILE;
                n->actions[n->nactions++] = MSG_SAVE_AS;
            }
            n->actions[n->nactions++] = MSG_IGNORE;
        }
    }
    follow_project();
    return 0;
fail:
    for (size_t i = 0; i < state->ndocuments; i++) if (prepared[i]) {
        struct docui *u = ui_of(prepared[i]);
        free(u->hl);
        free(u);
        doc_free(prepared[i]);
        free(prepared[i]);
    }
    free(prepared);
    for (int s = 0; s < MAX_SPACES; s++) free(next[s].tabs);
    edit_layout_free(&next_layout);
    return e;
}

/* Hash the live state without allocating another full set of buffer copies.
 * This also catches merged edits, mouse scroll, splitter drags and view-only
 * changes, not just key presses or the undo group's count. */
static void session_fingerprint(char digest[65])
{
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    const int workspace[] = { ndocs, nspaces, active, sidebar, sidebar_width };
    g_checksum_update(sum, (const guchar *)workspace, sizeof workspace);
    char *layout = edit_layout_encode(&view_layout);
    if (layout) { g_checksum_update(sum, (const guchar *)layout, strlen(layout) + 1); free(layout); }
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        size_t length = doc_len(d);
        int modified = doc_modified(d);
        g_checksum_update(sum, (const guchar *)d->path, strlen(d->path) + 1);
        const int options[] = { modified, d->readonly, d->format.encoding, d->format.bom, d->format.eol };
        g_checksum_update(sum, (const guchar *)&length, sizeof length);
        g_checksum_update(sum, (const guchar *)options, sizeof options);
        if (modified || !d->path[0]) for (size_t at = 0; at < length;) {
            size_t n;
            const char *part = buffer_chunk(&d->buf, at, &n);
            g_checksum_update(sum, (const guchar *)part, n);
            at += n;
        }
    }
    for (int s = 0; s < nspaces; s++) {
        const int space[] = { spaces[s].cur, spaces[s].ntabs };
        g_checksum_update(sum, (const guchar *)space, sizeof space);
        for (int j = 0; j < spaces[s].ntabs; j++) {
            struct tab *t = &spaces[s].tabs[j];
            const size_t positions[] = { t->cursor, t->anchor, t->top };
            const int options[] = { t->left, t->sub, t->wrap, t->numbers, t->font_px };
            g_checksum_update(sum, (const guchar *)&t->doc, sizeof t->doc);
            g_checksum_update(sum, (const guchar *)positions, sizeof positions);
            g_checksum_update(sum, (const guchar *)options, sizeof options);
        }
    }
    base_copy_z(digest, 65, g_checksum_get_string(sum));
    g_checksum_free(sum);
}

/* report: bit 0 reports errors, bit 1 discards unsaved edits from the snapshot. */
static int session_checkpoint(int clean, int report)
{
    if (session_blocked) {
        if (report & 1) session_error(NULL, "save (recovery is protected)",
            _("Could not save (recovery is protected) session '%s': %s."), EBUSY, 1);
        return EBUSY;
    }
    struct edit_session_state state = {0};
    int e = session_capture(&state, (report & 2) != 0);
    if (!e) e = edit_session_save(session_name, &state, clean);
    edit_session_free(&state);
    if (!e) { session_fingerprint(session_digest); session_last_error = 0; }
    else if ((report & 1) || e != session_last_error) {
        session_last_error = e;
        session_error(NULL, "save", _("Could not save session '%s': %s."), e, 1);
    }
    return e;
}

/* Input resets the checkpoint's 2 s timer, so a checkpoint runs after 2 s of
 * idle; typing also caps the wait at 30 s (continuous typing). Scrolling only
 * defers it, so a scroll never runs the fingerprint and fsync mid-motion. */
static void session_bump_idle(int typing)
{
    if (!session_enabled || session_blocked) return;
    double t = uptime();
    if (typing && session_max_due <= 0.0) {
        session_max_due = t + 30.0;
    }
    double due = t + 2.0;
    if (session_max_due > 0.0 && session_max_due < due) due = session_max_due;
    session_next = due;
}

static void session_tick(void)
{
    if (!session_enabled || session_blocked || uptime() < session_next) return;
    double t = uptime();
    session_next = t + 2.0;
    session_max_due = 0.0;
    char digest[65];
    session_fingerprint(digest);
    if (strcmp(digest, session_digest)) (void)session_checkpoint(0, 0);
}

static int session_timeout(int timeout)
{
    if (!session_enabled || session_blocked) return timeout;
    int due = (int)((session_next - uptime()) * 1000);
    if (due < 0) due = 0;
    return timeout < 0 || timeout > due ? due : timeout;
}

static void session_startup(void)
{
    struct edit_session_state state = {0};
    char *selected = NULL;
    edit_session_disown(session_owner);
    session_owner = -1; /* a window starts with no claim */
    int e = edit_session_selected(&selected);
    if (!e) base_copy_z(session_name, sizeof session_name, selected);
    free(selected);
    if (e != 0 && e != ENOENT) {
        session_enabled = session_blocked = 1;
        session_error(NULL, "read selected", _("Could not read selected session '%s': %s."), e, 1);
        return;
    }
    /* Another window records this session: this one records none rather
     * than overwrite that window's checkpoints with its own. */
    e = session_claim(session_name, &session_owner,
        _("Session '%s' is open in another edit window.\n"
          "This window does not record a session; close the other window or switch to another session."));
    if (e == EBUSY) {
        session_enabled = session_blocked = 0;
        return;
    }
    if (e) {
        session_enabled = session_blocked = 1;
        return;
    }
    e = edit_session_load(session_name, &state);
    session_enabled = 1;
    session_next = uptime() + 2.0;
    session_max_due = 0.0;
    if (e != 0 && e != ENOENT) {
        session_blocked = 1;
        session_error(NULL, "load", _("Could not load session '%s': %s."), e, 1);
        return;
    }
    if (!e && state.recovered) {
        const char *const buttons[] = { _("&Restore"), _("&Keep Recovery and Start Empty") };
        if (ask(_("Recover Session"), _("The editor did not finish its last session cleanly.\n"
                "Restore its documents, unsaved changes and views?\n"
                "Starting empty keeps the recovery checkpoint protected until another session is chosen."),
                buttons, 2, 0, 1) != 0) {
            session_blocked = 1;
            edit_session_free(&state);
            return;
        }
    }
    if (!e) {
        e = session_apply(&state);
        if (e) {
            session_blocked = 1;
            session_error(NULL, "restore", _("Could not restore session '%s': %s."), e, 1);
        } else if (state.recovered) say_toast(_("Recovered unsaved documents and views"));
    }
    edit_session_free(&state);
    if (!e || e == ENOENT) (void)session_checkpoint(0, 1);
}

/* Ctrl+Q, Alt+F4 and the window's close: with a modified document, Kate's
 * Save Documents question first, also with a session (Save, Discard,
 * Cancel). Discarded changes are dropped from the clean exit session so the
 * next launch does not offer to recover them; a crash still recovers from the
 * last periodic checkpoint. */
static int ask_quit(int confirm_modified)
{
    int mod = 0;
    if (confirm_modified) for (int i = 0; i < ndocs; i++) mod |= doc_unsaved(docs[i]);
    if ((mod || !session_enabled) && !query_quit()) return 0;
    if (!session_enabled) return 1;
    if (session_blocked) {
        const char *const buttons[] = { _("&Quit Without Replacing Recovery"), _("&Cancel") };
        return ask(_("Protected Recovery"), _("This session's previous recovery is protected.\n"
                   "Use Save Session As to preserve current work in another session before quitting."),
                   buttons, 2, 1, 1) == 0;
    }
    int discarded = 0;
    if (mod) for (int i = 0; i < ndocs; i++) discarded |= doc_unsaved(docs[i]);
    return session_checkpoint(1, discarded ? 3 : 1) == 0;
}

struct session_picker { const char *title; char **names; };

static const char *session_pick_label(int i, char *buf, size_t size, void *arg)
{
    const struct session_picker *rows = arg;
    if (!i) return rows->title;
    const char *name = rows->names[i - 1];
    snprintf(buf, size, "%c %s", session_enabled && !strcmp(name, session_name) ? '*' : ' ', name);
    return buf;
}

enum session_action { SESSION_NEW, SESSION_SWITCH, SESSION_SAVE, SESSION_COPY, SESSION_DELETE };

static int session_invoke(int id, void *arg)
{
    (void)arg;
    if (id == SESSION_SAVE) {
        if (!session_checkpoint(0, 1)) say_toast(_("Session saved"));
        return 1;
    }
    int create = id == SESSION_NEW || id == SESSION_COPY, remove = id == SESSION_DELETE;
    char name[FIELD_SIZE] = "";
    if (create) {
        if (!prompt_line(_("Session name:"), name, sizeof name, 0)) return 1;
        size_t len = strlen(name);
        if (!len || len > EDIT_SESSION_MAX_NAME) {
            error_box(_("A session name must contain 1 to 128 UTF-8 bytes."));
            return 1;
        }
    }
    struct session_picker rows = { .title = remove ? _("Delete saved session") : _("Switch session") };
    size_t count = 0;
    int e = edit_session_list(&rows.names, &count), exists = 0;
    if (e) { session_error(create ? name : NULL, "list", _("Could not list session '%s': %s."), e, 1); return 1; }
    if (create) {
        for (size_t i = 0; i < count; i++) if (!strcmp(rows.names[i], name)) exists = 1;
    } else if (!count) say_toast(_("No saved sessions"));
    else if (count >= INT_MAX / 2) session_error(NULL, "list", _("Could not list session '%s': %s."), EOVERFLOW, 1);
    else {
        /* Row zero retains the title; Down reaches the first saved session. */
        int picked = 0;
        struct ui_pick picker = { .count = (int)count + 1, .label = session_pick_label, .arg = &rows,
            .single_click = 1, .modal.wait = edit_modal_wait, .bounds = { 2, 1, -2, -1 } };
        if (edit_modal_result(ui_pick_run(&picker, &picked)) && picked) base_copy_z(name, sizeof name, rows.names[picked - 1]);
    }
    edit_session_list_free(rows.names, count);
    if (!*name) return 1;
    if (exists) { error_box(_("A session with that name already exists. Switch to it or choose another name.")); return 1; }
    if (!create && session_enabled && !strcmp(name, session_name)) {
        if (remove) error_box(_("The active session cannot be deleted. Switch to another session first."));
        return 1;
    }
    if (id == SESSION_NEW || id == SESSION_SWITCH) {
        int mod = 0;
        for (int i = 0; i < ndocs; i++) mod |= doc_unsaved(docs[i]);
        if (session_blocked || (!session_enabled && mod)) {
            error_box(session_blocked
                ? _("The previous recovery is protected. Use Save Session As to preserve current work first.")
                : _("This window does not record a session, so its unsaved changes would be lost.\n"
                    "Use Save Session As to keep them in a new session first."));
            return 1;
        }
    }
    const char *busy = remove
        ? _("Session '%s' is open in another edit window and cannot be deleted.\nClose that window first.")
        : _(SESSION_BUSY_KEPT);
    int owner = -1;
    if (session_claim(name, &owner, busy)) return 1;
    if (remove) {
        const char *const buttons[] = { _("&Delete Session"), _("&Cancel") };
        char text[512];
        snprintf(text, sizeof text, _("Delete session '%s', including its unsaved recovery buffers?\n"
                 "This does not delete any document files."), name);
        if (ask(_("Delete Session"), text, buttons, 2, 1, 1) == 0) {
            e = edit_session_remove(name);
            if (e) session_error(name, "delete", _("Could not delete session '%s': %s."), e, 1);
            else say_toast(_("Session deleted"));
        }
    } else {
        struct edit_session_space first = { .current = -1 };
        struct edit_session_state state = {0};
        int confirmed = 1;
        if (id == SESSION_NEW)
            state = (struct edit_session_state){ .spaces = &first, .nspaces = 1, .sidebar = sidebar,
                                                .sidebar_width = SIDE_DEFAULT, .layout = "0" };
        else if (id == SESSION_COPY) e = session_capture(&state, 0);
        else if (!(e = edit_session_load(name, &state)) && state.recovered) {
            const char *const buttons[] = { _("&Restore"), _("&Cancel") };
            confirmed = ask(_("Recover Session"), _("This session has an unclean checkpoint. Restore all its unsaved documents?"),
                            buttons, 2, 0, 1) == 0;
        }
        if (confirmed && !e) {
            if (id != SESSION_COPY && session_enabled) e = session_checkpoint(1, 1);
            if (!e && create) e = edit_session_create(name, &state, 0);
            if (!e && id != SESSION_COPY) e = session_apply(&state);
        }
        if (id != SESSION_NEW) edit_session_free(&state);
        if (e) session_error(name, create ? "create" : "switch",
            create ? _("Could not create session '%s': %s.") : _("Could not switch session '%s': %s."), e, 1);
        else if (confirmed && (id != SESSION_COPY || session_blocked || !session_enabled || !session_checkpoint(1, 1))) {
            if (create) { session_blocked = 0; session_fingerprint(session_digest); }
            edit_session_disown(session_owner);
            session_owner = owner; owner = -1;
            session_enabled = 1; session_last_error = 0;
            base_copy_z(session_name, sizeof session_name, name);
            session_next = uptime() + 2.0; session_max_due = 0.0;
            if (!create) (void)session_checkpoint(0, 1);
            if ((e = edit_session_select(session_name)))
                session_error(session_name, "remember selected", _("Could not remember selected session '%s': %s."), e, 1);
            say_toast(id == SESSION_NEW ? _("New session") :
                      create ? _("Session saved under the new name") : _("Session switched"));
        }
    }
    edit_session_disown(owner);
    return 1;
}

static void session_menu(void)
{
    static const struct ui_command actions[] = {
        { .id = SESSION_NEW, .projections = UI_CMD_MENU, .name = N_("New Session...") },
        { .id = SESSION_SWITCH, .projections = UI_CMD_MENU, .name = N_("Switch Session...") },
        { .id = SESSION_SAVE, .projections = UI_CMD_MENU, .name = N_("Save Session") },
        { .id = SESSION_COPY, .projections = UI_CMD_MENU, .name = N_("Save Session As...") },
        { .id = SESSION_DELETE, .projections = UI_CMD_MENU, .name = N_("Delete Session...") },
    };
    edit_modal_result(ui_command_menu(&(struct ui_command_set){ actions, 5, session_invoke, NULL }, 2, 2));
}
