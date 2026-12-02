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

static void session_error(const char *target, const char *operation, const char *fmt, int error)
{
    const char *name = target && *target ? target : session_name;
    char message[768];
    snprintf(message, sizeof message, fmt, name, strerror(error));
    say("edit: session %s: %s: %s", name, operation, strerror(error));
    error_box(message);
}

/* One edit window per session: claim NAME before recording it. A refusal
 * has been shown (BUSY, with the session's name, when another window
 * records it); *fd is -1 then. */
static int session_claim(const char *name, int *fd, const char *busy)
{
    int e = edit_session_own(name, fd);
    if (e) session_error(name, "claim", e == EBUSY ? busy :
        _("Could not claim session '%s' for this window: %s.\n"
          "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
    return e;
}

/* FD (a claim on the session about to become session_name, or -1) replaces
 * the window's claim on the old one. */
static void session_own(int fd)
{
    edit_session_disown(session_owner);
    session_owner = fd;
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
                .document = document, .cursor = min_z(t->cursor, lim), .anchor = min_z(t->anchor, lim),
                .top = min_z(t->top, lim), .left = t->left, .sub = t->sub, .wrap = t->wrap,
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
        struct doc *d = calloc(1, sizeof *d);
        struct docui *u = calloc(1, sizeof *u);
        if (!d || !u) { free(d); free(u); goto fail; }
        if (doc_init(d) < 0) { free(u); free(d); goto fail; }
        prepared[i] = d;
        d->ui = u;
        u->number = -1;
        u->limit = LINE_LIMIT;
        u->reopen_encoding = from->format.encoding + 1;
        if (from->path) snprintf(d->path, sizeof d->path, "%s", from->path);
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
        next[s].share = 1000 / (int)state->nspaces;
        for (size_t j = 0; j < from->ntabs; j++) {
            const struct edit_session_view *v = &from->tabs[j];
            struct doc *d = prepared[v->document];
            size_t length = doc_len(d);
            struct tab *t = &next[s].tabs[j];
            *t = (struct tab){ .doc = d, .cursor = min_z(v->cursor, length), .anchor = min_z(v->anchor, length),
                .top = line_start(d, line_of(d, min_z(v->top, length))), .left = v->left, .sub = v->sub,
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
    split_drag = NULL;
    sidebar_drag = tree_focus = tree_sel = tree_top = 0;
    drag.mode = DRAG_NONE;
    primary_pending = 0;
    bar_kind = BAR_NONE;
    bar.focus = FOCUS_VIEW;
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        update_name(d);
        watch(d);
        language_opened(d);
        if (doc_modified(d))
            /* TRANSLATORS: %1$s is the document's path or "Untitled", %2$s is the session name. */
            post(d, NOTE_INFO, 1, 0, _("Unsaved changes to %s were restored from session '%s'."),
                 display_path(d), session_name);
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
static void session_hash_layout(GChecksum *sum, const struct edit_split *split)
{
    if (!split) {
        const int missing = -2;
        g_checksum_update(sum, (const guchar *)&missing, sizeof missing);
        return;
    }
    g_checksum_update(sum, (const guchar *)&split->view, sizeof split->view);
    if (split->view >= 0) return;
    g_checksum_update(sum, (const guchar *)&split->vertical, sizeof split->vertical);
    g_checksum_update(sum, (const guchar *)&split->ratio, sizeof split->ratio);
    session_hash_layout(sum, split->first);
    session_hash_layout(sum, split->second);
}

static void session_fingerprint(char digest[65])
{
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
#define HASH(value) g_checksum_update(sum, (const guchar *)&(value), sizeof(value))
    HASH(ndocs); HASH(nspaces); HASH(active); HASH(sidebar); HASH(sidebar_width);
    session_hash_layout(sum, view_layout.root);
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        size_t length = doc_len(d);
        int modified = doc_modified(d);
        g_checksum_update(sum, (const guchar *)d->path, strlen(d->path) + 1);
        HASH(length); HASH(modified); HASH(d->readonly); HASH(d->format.encoding); HASH(d->format.bom); HASH(d->format.eol);
        if (modified || !d->path[0]) for (size_t at = 0; at < length;) {
            size_t n;
            const char *part = buffer_chunk(&d->buf, at, &n);
            g_checksum_update(sum, (const guchar *)part, n);
            at += n;
        }
    }
    for (int s = 0; s < nspaces; s++) {
        HASH(spaces[s].cur); HASH(spaces[s].ntabs);
        for (int j = 0; j < spaces[s].ntabs; j++) {
            struct tab *t = &spaces[s].tabs[j];
            HASH(t->doc); HASH(t->cursor); HASH(t->anchor); HASH(t->top); HASH(t->left); HASH(t->sub);
            HASH(t->wrap); HASH(t->numbers); HASH(t->font_px);
        }
    }
#undef HASH
    snprintf(digest, 65, "%s", g_checksum_get_string(sum));
    g_checksum_free(sum);
}

static int session_checkpoint_ex(int clean, int report, int discard_modified)
{
    if (session_blocked) {
        if (report) session_error(NULL, "save (recovery is protected)",
            _("Could not save (recovery is protected) session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), EBUSY);
        return EBUSY;
    }
    struct edit_session_state state = {0};
    int e = session_capture(&state, discard_modified);
    if (!e) e = edit_session_save(session_name, &state, clean);
    edit_session_free(&state);
    if (!e) { session_fingerprint(session_digest); session_last_error = 0; }
    else if (report || e != session_last_error) {
        session_last_error = e;
        session_error(NULL, "save",
            _("Could not save session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
    }
    return e;
}

static int session_checkpoint(int clean, int report)
{
    return session_checkpoint_ex(clean, report, 0);
}

/* Input resets the checkpoint's 2 s timer, so a checkpoint runs after 2 s of
 * idle; typing also caps the wait at 30 s (continuous typing). Scrolling only
 * defers it, so a scroll never runs the fingerprint and fsync mid-motion. */
static void session_bump_idle(int typing)
{
    if (!session_enabled || session_blocked) return;
    double t = now();
    if (typing && session_max_due <= 0.0) {
        session_max_due = t + 30.0;
    }
    double due = t + 2.0;
    if (session_max_due > 0.0 && session_max_due < due) due = session_max_due;
    session_next = due;
}

static void session_tick(void)
{
    if (!session_enabled || session_blocked || now() < session_next) return;
    double t = now();
    session_next = t + 2.0;
    session_max_due = 0.0;
    char digest[65];
    session_fingerprint(digest);
    if (strcmp(digest, session_digest)) (void)session_checkpoint(0, 0);
}

static int session_timeout(int timeout)
{
    if (!session_enabled || session_blocked) return timeout;
    int due = (int)((session_next - now()) * 1000);
    if (due < 0) due = 0;
    return timeout < 0 || timeout > due ? due : timeout;
}

static void session_startup(void)
{
    struct edit_session_state state = {0};
    char *selected = NULL;
    session_own(-1); /* a window starts with no claim */
    int e = edit_session_selected(&selected);
    if (!e) snprintf(session_name, sizeof session_name, "%s", selected);
    free(selected);
    if (e != 0 && e != ENOENT) {
        session_enabled = session_blocked = 1;
        session_error(NULL, "read selected",
            _("Could not read selected session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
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
    session_next = now() + 2.0;
    session_max_due = 0.0;
    if (e != 0 && e != ENOENT) {
        session_blocked = 1;
        session_error(NULL, "load",
            _("Could not load session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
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
            session_error(NULL, "restore",
                _("Could not restore session '%s': %s.\n"
                  "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
        } else if (state.recovered) say_toast(_("Recovered unsaved documents and views"));
    }
    edit_session_free(&state);
    if (!e || e == ENOENT) (void)session_checkpoint(0, 1);
}

/* A clean session retains modified buffers, as Kate's session recovery does;
 * closing an individual document still uses its existing Save/Discard dialog. */
static int session_quit(void)
{
    if (!session_enabled) return query_quit();
    if (session_blocked) {
        const char *const buttons[] = { _("&Quit Without Replacing Recovery"), _("&Cancel") };
        return ask(_("Protected Recovery"), _("This session's previous recovery is protected.\n"
                   "Use Save Session As to preserve current work in another session before quitting."),
                   buttons, 2, 1, 1) == 0;
    }
    return session_checkpoint(1, 1) == 0;
}

/* A document changed and not saved (an empty unnamed one is nothing). */
static int any_modified(void)
{
    for (int i = 0; i < ndocs; i++) {
        if (doc_modified(docs[i]) && !(doc_len(docs[i]) == 0 && !docs[i]->path[0])) return 1;
    }
    return 0;
}

/* Ctrl+Q, Alt+F4 and the window's close: with a modified document, Kate's
 * Save Documents question first, also with a session (Save, Discard,
 * Cancel). Discarded changes are dropped from the clean exit session so the
 * next launch does not offer to recover them; a crash still recovers from the
 * last periodic checkpoint. */
static int ask_quit(void)
{
    if (any_modified()) {
        if (!query_quit()) return 0;
        if (any_modified()) {
            /* Discard: keep protected crash recovery intact, else save a clean
             * session with discarded unsaved buffers stripped. */
            if (!session_enabled) return 1;
            if (session_blocked) return session_quit();
            return session_checkpoint_ex(1, 1, 1) == 0;
        }
    }
    return session_quit();
}

/* Paginate because ui_menu itself has no scrolling and names may exceed the
 * screen's height. The caller always receives an owned name or NULL. */
static char *session_choose(const char *title)
{
    char **names = NULL;
    size_t count = 0, page = 0;
    int e = edit_session_list(&names, &count);
    if (e) {
        session_error(NULL, "list",
            _("Could not list session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
        return NULL;
    }
    if (!count) { say_toast(_("No saved sessions")); edit_session_list_free(names, count); return NULL; }
    size_t per = screen_rows() > 8 ? (size_t)screen_rows() - 6 : 2;
    if (per > 18) per = 18;
    char *result = NULL;
    for (;;) {
        const char *lines[22];
        char text[18][EDIT_SESSION_MAX_NAME + 8];
        size_t base = page * per, shown = min_z(per, count - base), n = 0;
        lines[n++] = title;
        for (size_t i = 0; i < shown; i++) {
            snprintf(text[i], sizeof text[i], "%c %s",
                     session_enabled && !strcmp(names[base + i], session_name) ? '*' : ' ', names[base + i]);
            lines[n++] = text[i];
        }
        int previous = -1, next = -1;
        if (page) { previous = (int)n; lines[n++] = _("Previous page"); }
        if (base + shown < count) { next = (int)n; lines[n++] = _("Next page"); }
        lines[n] = NULL;
        int selected = edit_menu(2, 3, lines);
        if (selected < 0) break;
        if (selected == previous) { page--; continue; }
        if (selected == next) { page++; continue; }
        if (selected > 0 && (size_t)selected <= shown) { result = strdup(names[base + (size_t)selected - 1]); break; }
    }
    edit_session_list_free(names, count);
    return result;
}

static int session_unused_name(char name[EDIT_SESSION_MAX_NAME + 1])
{
    struct field field = {0};
    if (!prompt_line(_("Session name:"), &field)) return 0;
    if (field.len <= 0 || (size_t)field.len > EDIT_SESSION_MAX_NAME || (size_t)field.len != strlen(field.s)) {
        error_box(_("A session name must contain 1 to 128 UTF-8 bytes."));
        return 0;
    }
    memcpy(name, field.s, field.len + 1);
    char **names = NULL;
    size_t count = 0;
    int e = edit_session_list(&names, &count), exists = 0;
    for (size_t i = 0; !e && i < count; i++) if (!strcmp(names[i], name)) exists = 1;
    edit_session_list_free(names, count);
    if (e) {
        session_error(name, "list",
            _("Could not list session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
        return 0;
    }
    if (exists) { error_box(_("A session with that name already exists. Switch to it or choose another name.")); return 0; }
    return 1;
}

/* The window records NAME from now on, claimed as FD (session_own), and
 * remembers it for the next launch. With CHECKPOINT the restored state is
 * recorded at once; otherwise the next checkpoint follows the usual idle
 * delay. TOAST says what happened. */
static void session_adopt(int fd, const char *name, int checkpoint, const char *toast)
{
    session_own(fd);
    session_enabled = 1;
    session_last_error = 0;
    snprintf(session_name, sizeof session_name, "%s", name);
    session_next = now() + 2.0;
    session_max_due = 0.0;
    if (checkpoint) (void)session_checkpoint(0, 1);
    int e = edit_session_select(session_name);
    if (e) session_error(session_name, "remember selected",
        _("Could not remember selected session '%s': %s.\n"
          "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
    say_toast(toast);
}

static void session_save_as(void)
{
    char name[EDIT_SESSION_MAX_NAME + 1];
    int owner = -1;
    if (!session_unused_name(name) || session_claim(name, &owner, _(SESSION_BUSY_KEPT))) return;
    struct edit_session_state state = {0};
    int e = session_capture(&state, 0);
    if (!e) e = edit_session_create(name, &state, 0);
    edit_session_free(&state);
    if (e) {
        edit_session_disown(owner);
        session_error(name, "create",
            _("Could not create session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
        return;
    }
    if (!session_blocked && session_enabled && session_checkpoint(1, 1)) {
        edit_session_disown(owner);
        return;
    }
    session_blocked = 0;
    session_fingerprint(session_digest);
    session_adopt(owner, name, 0, _("Session saved under the new name"));
}

/* New and Switch replace the window's documents: they must be recorded in
 * the current session first, or have nothing unsaved to lose. */
static int session_may_replace(void)
{
    if (session_blocked) {
        error_box(_("The previous recovery is protected. Use Save Session As to preserve current work first."));
        return 0;
    }
    if (!session_enabled && any_modified()) {
        error_box(_("This window does not record a session, so its unsaved changes would be lost.\n"
                    "Use Save Session As to keep them in a new session first."));
        return 0;
    }
    return 1;
}

static void session_new(void)
{
    char name[EDIT_SESSION_MAX_NAME + 1];
    int owner = -1;
    if (!session_unused_name(name) || !session_may_replace() ||
        session_claim(name, &owner, _(SESSION_BUSY_KEPT))) return;
    struct edit_session_space empty = { .current = -1 };
    /* The new session's window as this one's: its tool views stay as they are. */
    struct edit_session_state state = { .spaces = &empty, .nspaces = 1, .sidebar = sidebar, .sidebar_width = SIDE_DEFAULT,
                                        .layout = "0" };
    int e = session_enabled ? session_checkpoint(1, 1) : 0;
    if (!e) e = edit_session_create(name, &state, 0);
    if (!e) e = session_apply(&state);
    if (e) {
        edit_session_disown(owner);
        session_error(name, "create",
            _("Could not create session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
        return;
    }
    session_fingerprint(session_digest);
    session_adopt(owner, name, 0, _("New session"));
}

static void session_switch(void)
{
    char *name = session_choose(_("Switch session"));
    if (!name) return;
    int owner = -1;
    if ((session_enabled && !strcmp(name, session_name)) || !session_may_replace() ||
        session_claim(name, &owner, _(SESSION_BUSY_KEPT))) {
        free(name);
        return;
    }
    struct edit_session_state target = {0};
    int e = edit_session_load(name, &target);
    if (!e && target.recovered) {
        const char *const buttons[] = { _("&Restore"), _("&Cancel") };
        if (ask(_("Recover Session"), _("This session has an unclean checkpoint. Restore all its unsaved documents?"),
                buttons, 2, 0, 1) != 0) {
            edit_session_free(&target);
            edit_session_disown(owner);
            free(name);
            return;
        }
    }
    if (!e && session_enabled) e = session_checkpoint(1, 1);
    if (!e) e = session_apply(&target);
    edit_session_free(&target);
    if (e) {
        edit_session_disown(owner);
        session_error(name, "switch",
            _("Could not switch session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
    } else {
        session_adopt(owner, name, 1, _("Session switched"));
    }
    free(name);
}

static void session_remove_ui(void)
{
    char *name = session_choose(_("Delete saved session"));
    if (!name) return;
    if (session_enabled && !strcmp(name, session_name)) {
        error_box(_("The active session cannot be deleted. Switch to another session first."));
        free(name);
        return;
    }
    /* Held until the removal: no window can start recording it meanwhile. */
    int owner = -1;
    if (session_claim(name, &owner, _("Session '%s' is open in another edit window and cannot be deleted.\n"
                                      "Close that window first."))) {
        free(name);
        return;
    }
    const char *const buttons[] = { _("&Delete Session"), _("&Cancel") };
    char text[512];
    snprintf(text, sizeof text, _("Delete session '%s', including its unsaved recovery buffers?\n"
             "This does not delete any document files."), name);
    if (ask(_("Delete Session"), text, buttons, 2, 1, 1) == 0) {
        int e = edit_session_remove(name);
        if (e) session_error(name, "delete",
            _("Could not delete session '%s': %s.\n"
              "The existing checkpoint has been kept. Use another session name to continue without replacing it."), e);
        else say_toast(_("Session deleted"));
    }
    edit_session_disown(owner);
    free(name);
}

static void session_menu(void)
{
    const char *const actions[] = {
        _("New Session..."), _("Switch Session..."), _("Save Session"), _("Save Session As..."), _("Delete Session..."), NULL
    };
    switch (edit_menu(2, 2, actions)) {
    case 0: session_new(); break;
    case 1: session_switch(); break;
    case 2: if (!session_checkpoint(0, 1)) say_toast(_("Session saved")); break;
    case 3: session_save_as(); break;
    case 4: session_remove_ui(); break;
    }
}
