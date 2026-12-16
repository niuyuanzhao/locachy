/* KatePart multiple cursors and block selection. Included in edit.c, not a
 * separate editor/backend: the original editing and navigation functions run
 * once for each distinct caret, inside one document edit/undo transaction. */
struct mc_caret {
    size_t cursor, anchor;
    int goal, column, anchor_column;
};
struct mc_snapshot {
    struct mc_caret *carets;
    size_t n;
    int block, rectangle, acol, ccol;
    size_t aline, cline;
};
struct mc_history {
    size_t group;
    const struct undo_item *token;
    struct mc_snapshot before, after;
};
struct edit_multicursor {
    struct mc_caret *carets;
    size_t n, capacity, current;
    int busy, block, rectangle, acol, ccol;
    size_t aline, cline;
    struct mc_history *history;
    size_t nhistory;
    char *needle;
    size_t needle_len;
    int skip;
};

static int mc_reserve(struct edit_multicursor *m, size_t n)
{
    if (n <= m->capacity) return 1;
    size_t cap = m->capacity ? m->capacity : 4;
    while (cap < n && cap <= SIZE_MAX / 2) cap *= 2;
    if (cap < n || cap > SIZE_MAX / sizeof *m->carets) return 0;
    struct mc_caret *p = realloc(m->carets, cap * sizeof *p);
    if (!p) return 0;
    m->carets = p; m->capacity = cap;
    return 1;
}
static struct edit_multicursor *mc_state(struct tab *t)
{
    if (!t->mc) {
        t->mc = calloc(1, sizeof *t->mc);
        if (!t->mc || !mc_reserve(t->mc, 1)) { free(t->mc); t->mc = NULL; return NULL; }
        t->mc->n = 1;
        t->mc->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 };
    }
    if (!t->mc->busy) {
        t->mc->carets[0].cursor = t->cursor; t->mc->carets[0].anchor = t->anchor; t->mc->carets[0].goal = t->goal;
    }
    return t->mc;
}
static size_t mc_count(const struct tab *t) { return t && t->mc ? t->mc->n : 1; }
static int mc_block(const struct tab *t) { return t && t->mc && t->mc->block; }
static void mc_promote(struct tab *t, struct edit_multicursor *m, size_t i)
{
    if (i) { struct mc_caret old = m->carets[0]; m->carets[0] = m->carets[i]; m->carets[i] = old; }
    t->cursor = m->carets[0].cursor; t->anchor = m->carets[0].anchor; t->goal = m->carets[0].goal;
}
static void mc_history_drop(struct edit_multicursor *m, size_t from, int all)
{
    if (all) {
        for (size_t i = 0; i < m->nhistory; i++) { free(m->history[i].before.carets); free(m->history[i].after.carets); }
        free(m->history); m->history = NULL; m->nhistory = 0;
        return;
    }
    free(m->history[from].before.carets); free(m->history[from].after.carets);
    memmove(m->history + from, m->history + from + 1, (--m->nhistory - from) * sizeof *m->history);
}
static void mc_free(struct tab *t)
{
    struct edit_multicursor *m = t->mc;
    if (!m) return;
    mc_history_drop(m, 0, 1);
    free(m->needle); free(m->carets); free(m);
    t->mc = NULL;
}
static void mc_clear(struct tab *t)
{
    if (!t || !t->mc) return;
    struct edit_multicursor *m = t->mc;
    m->n = 1; m->rectangle = 0; m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 };
    free(m->needle); m->needle = NULL; m->needle_len = 0; m->skip = 0;
}
static void mc_deselect(struct tab *t)
{
    if (!t) return;
    struct edit_multicursor *m = mc_state(t);
    t->anchor = t->cursor;
    if (!m) return;
    for (size_t i = 0; i < m->n; i++) m->carets[i].anchor = m->carets[i].cursor;
    m->rectangle = 0;
    m->aline = m->cline = line_of(t->doc, t->cursor);
    m->acol = m->ccol = line_cells(t->doc, t->cursor);
}
/* Collapse duplicate carets and overlapping selections BEFORE applying edits.
 * Adjacent ranges stay separate: replacing adjacent selected words is valid. */
static void mc_normalize(struct tab *t)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    for (size_t i = 0; i < m->n; i++) {
        size_t a = MIN(m->carets[i].cursor, m->carets[i].anchor), b = MAX(m->carets[i].cursor, m->carets[i].anchor);
        for (size_t j = i + 1; j < m->n;) {
            size_t c = MIN(m->carets[j].cursor, m->carets[j].anchor), d = MAX(m->carets[j].cursor, m->carets[j].anchor);
            if ((a == c && b == d) || (a < d && c < b) ||
                (a == b && c <= a && a < d) || (c == d && a <= c && c < b)) {
                a = MIN(a, c); b = MAX(b, d);
                int forward = m->carets[i].cursor >= m->carets[i].anchor;
                m->carets[i].anchor = forward ? a : b;
                m->carets[i].cursor = forward ? b : a;
                memmove(m->carets + j, m->carets + j + 1, (--m->n - j) * sizeof *m->carets);
            } else j++;
        }
    }
    mc_promote(t, m, 0);
}
static int mc_add(struct tab *t, struct mc_caret c, int make_primary)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return 0;
    for (size_t i = 0; i < m->n; i++) {
        if (m->carets[i].cursor == c.cursor && m->carets[i].anchor == c.anchor) {
            if (make_primary) mc_promote(t, m, i);
            return 0;
        }
    }
    if (!mc_reserve(m, m->n + 1)) return 0;
    m->carets[m->n++] = c;
    if (make_primary) mc_promote(t, m, m->n - 1);
    return 1;
}
static void mc_moved(struct tab *t, size_t at, size_t removed, size_t inserted)
{
    struct edit_multicursor *m = t->mc;
    if (!m) return;
    if (!t->doc->open && !t->doc->done && !t->doc->count) {
        /* Loading/reloading replaces the buffer and clears document undo. */
        mc_history_drop(m, 0, 1); m->n = 1; m->rectangle = 0;
        m->carets[0].column = m->carets[0].anchor_column = -1;
        free(m->needle); m->needle = NULL; m->needle_len = 0; m->skip = 0;
    }
    for (size_t i = m->busy ? 0 : 1; i < m->n; i++) {
        if (m->busy && i == m->current) continue;
        struct mc_caret *c = &m->carets[i];
        int sel = c->cursor != c->anchor;
        c->cursor = moved_pos(c->cursor, at, removed, inserted, 1);
        c->anchor = sel ? moved_pos(c->anchor, at, removed, inserted, 0) : c->cursor;
    }
}
static int mc_snapshot_take(struct tab *t, struct mc_snapshot *out)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return 0;
    *out = (struct mc_snapshot){ .n = m->n, .block = m->block, .rectangle = m->rectangle,
        .acol = m->acol, .ccol = m->ccol, .aline = m->aline, .cline = m->cline };
    out->carets = malloc(m->n * sizeof *out->carets);
    if (!out->carets) return 0;
    memcpy(out->carets, m->carets, m->n * sizeof *out->carets);
    return 1;
}
static void mc_rectangle(struct tab *t)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    size_t first = MIN(m->aline, m->cline), last = MAX(m->aline, m->cline);
    if (!mc_reserve(m, last - first + 1)) return;
    m->n = 0;
    for (size_t line = first; line <= last; line++) {
        m->carets[m->n] = (struct mc_caret){ line_at_cell(t->doc, line, m->ccol), line_at_cell(t->doc, line, m->acol),
                                             -1, m->ccol, m->acol };
        if (line == m->cline) mc_promote(t, m, m->n);
        m->n++;
    }
    m->rectangle = 1;
    mc_promote(t, m, 0);
}
static void mc_add_vertical(int s, struct tab *t, int dir)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    size_t edge = t->cursor;
    for (size_t i = 1; i < m->n; i++) {
        if ((dir < 0 && m->carets[i].cursor < edge) || (dir > 0 && m->carets[i].cursor > edge)) edge = m->carets[i].cursor;
    }
    size_t line = line_of(t->doc, edge);
    if ((dir < 0 && !line) || (dir > 0 && line + 1 >= t->doc->buf.lines)) return;
    int column = m->carets[0].column >= 0 ? m->carets[0].column : line_cells(t->doc, t->cursor);
    size_t at = line_at_cell(t->doc, dir < 0 ? line - 1 : line + 1, column);
    mc_add(t, (struct mc_caret){ at, at, -1, column, column }, 1);
    doc_safe_point(t->doc);
    show_cursor(s, t, 0);
}
static void mc_line_ends(int s, struct tab *t)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    int selection = m->rectangle;
    for (size_t i = 0; !selection && i < m->n; i++) selection = m->carets[i].cursor != m->carets[i].anchor;
    if (!selection) return;
    size_t primary_line = line_of(t->doc, t->cursor), n = m->n;
    struct mc_caret *original = malloc(n * sizeof *original);
    if (!original) return;
    memcpy(original, m->carets, n * sizeof *original);
    m->n = 0; m->rectangle = 0;
    for (size_t i = 0; i < n; i++) {
        size_t a = MIN(original[i].cursor, original[i].anchor), b = MAX(original[i].cursor, original[i].anchor);
        for (size_t line = line_of(t->doc, a), last = line_of(t->doc, b); line <= last; line++) {
            size_t at = line_end(t->doc, line);
            if (!mc_reserve(m, m->n + 1)) break;
            m->carets[m->n++] = (struct mc_caret){ at, at, -1, -1, -1 };
        }
    }
    free(original);
    if (!m->n) { m->n = 1; m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 }; }
    for (size_t i = 0; i < m->n; i++) if (line_of(t->doc, m->carets[i].cursor) == primary_line) { mc_promote(t, m, i); break; }
    mc_promote(t, m, 0);
    mc_normalize(t);
    doc_safe_point(t->doc); show_cursor(s, t, 0);
}
static void mc_remove_empty(struct tab *t)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    for (size_t i = m->n; i-- > 0;)
        if (m->n > 1 && !buffer_line_length(&t->doc->buf, line_of(t->doc, m->carets[i].cursor)))
            memmove(m->carets + i, m->carets + i + 1, (--m->n - i) * sizeof *m->carets);
    mc_promote(t, m, 0);
}
static void mc_occurrence(int s, struct tab *t, int all)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    if (m->needle && has_sel(t)) {
        size_t a, b; sel_range(t, &a, &b);
        char *selected = buffer_dup(&t->doc->buf, a, b - a);
        if (b - a != m->needle_len || !selected || memcmp(selected, m->needle, m->needle_len)) {
            free(m->needle); m->needle = NULL; m->needle_len = 0; m->skip = 0;
        }
        free(selected);
    }
    if (!m->needle || (!has_sel(t) && m->n == 1)) {
        size_t a, b;
        if (has_sel(t)) sel_range(t, &a, &b); else word_at(t->doc, t->cursor, &a, &b);
        if (a == b) return;
        free(m->needle);
        m->needle = buffer_dup(&t->doc->buf, a, b - a);
        if (!m->needle) return;
        m->needle_len = b - a;
        t->anchor = a; t->cursor = b;
        m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 };
        for (size_t i = 1; i < m->n; i++) if (m->carets[i].anchor == m->carets[i].cursor)
            word_at(t->doc, m->carets[i].cursor, &m->carets[i].anchor, &m->carets[i].cursor);
        if (!all) { set_primary(t); return; }
    }
    const char *text = buffer_text(&t->doc->buf);
    size_t length = doc_len(t->doc), start = t->cursor, search_at = start;
    if (all) { m->n = 1; search_at = 0; }
    else if (m->skip) { if (m->n > 1) memmove(m->carets, m->carets + 1, (--m->n) * sizeof *m->carets); else m->n = 0; m->skip = 0; }
    int wrapped = 0;
    while (search_at <= length && m->needle_len <= length - search_at) {
        const char *found = memmem(text + search_at, length - search_at, m->needle, m->needle_len);
        if (!found) {
            if (!all && !wrapped) { search_at = 0; wrapped = 1; continue; }
            break;
        }
        size_t a = (size_t)(found - text), b = a + m->needle_len;
        if (wrapped && a >= start) break;
        search_at = b;
        size_t existing = m->n;
        for (size_t i = 0; i < m->n; i++) {
            if (MIN(m->carets[i].cursor, m->carets[i].anchor) == a &&
                MAX(m->carets[i].cursor, m->carets[i].anchor) == b) { existing = i; break; }
        }
        if (existing < m->n) {
            if (!all) { mc_promote(t, m, existing); break; }
            continue;
        }
        if (!mc_reserve(m, m->n + 1)) break;
        m->carets[m->n++] = (struct mc_caret){ b, a, -1, -1, -1 };
        if (!all) { mc_promote(t, m, m->n - 1); break; }
    }
    if (!m->n) { t->anchor = t->cursor; m->n = 1; m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 }; }
    m->rectangle = 0;
    doc_safe_point(t->doc); set_primary(t); show_cursor(s, t, 0);
}
/* Operations are ordered from the end of the document towards its start.
 * moved() updates all dormant caret positions; only the currently installed
 * caret is updated by edit.c itself. This is the self-application guard. */
static void mc_one(struct tab *t, const struct mc_request *r)
{
    switch (r->operation) {
    case MC_TYPE: type_text(r->s, t, r->text, r->len); break;
    case MC_NEWLINE: newline(r->s, t, r->arg); break;
    case MC_WORD: if (has_sel(t)) remove_selection(t); else delete_text(r->s, t, MC_WORD, r->arg); break;
    case MC_BACKSPACE: case MC_DELETE: case MC_LINES: delete_text(r->s, t, r->operation, 0); break;
    case MC_INDENT: indent_selection(t, r->arg); break;
    case MC_TAB: key_tab(r->s, t); break;
    case MC_COMMENT: (void)comment(r->s, t, r->arg); break;
    case MC_PASTE: paste_normalized(r->s, t, r->text, r->len); break;
    case MC_CUT:
        if (has_sel(t)) remove_selection(t);
        else {
            size_t line = line_of(t->doc, t->cursor), a = line_start(t->doc, line);
            doc_remove(t->doc, a, line_next_start(t->doc, line) - a); t->anchor = t->cursor;
        }
        break;
    case MC_MOVE: view_key(r->s, t, r->key, r->mods); break;
    case MC_BRACKET: to_bracket(r->s, t, r->arg); break;
    }
}
struct mc_order { size_t i, at; };
static int mc_order_desc(const void *a, const void *b)
{
    const struct mc_order *x = a, *y = b;
    return x->at < y->at ? 1 : x->at > y->at ? -1 : x->i > y->i ? 1 : x->i < y->i ? -1 : 0;
}
static void mc_sort_carets(const struct edit_multicursor *m, struct mc_order *order, int by_end)
{
    for (size_t i = 0; i < m->n; i++)
        order[i] = (struct mc_order){ i, by_end ? MAX(m->carets[i].cursor, m->carets[i].anchor)
                                                : MIN(m->carets[i].cursor, m->carets[i].anchor) };
    qsort(order, m->n, sizeof *order, mc_order_desc);
}
static struct {
    struct doc *doc;
    size_t group;
    unsigned depth;
    int snapshots;
} mc_edit;

/* Ordinary edits may merge until a safe point. If any split has extra
 * carets, snapshot all of this document's views as one undoable operation. */
static void mc_transaction(struct doc *d, size_t c, size_t a, enum mc_phase phase)
{
    if (phase == MC_END) {
        if (d != mc_edit.doc || --mc_edit.depth) return;
        doc_end(d, c, a);
        if (mc_edit.snapshots) doc_safe_point(d);
    } else {
        if (d == mc_edit.doc) { mc_edit.depth++; return; }
        mc_edit.doc = d; mc_edit.depth = 1; mc_edit.group = d->done;
        mc_edit.snapshots = phase == MC_BATCH;
        for (int s = 0; s < nspaces && !mc_edit.snapshots; s++) for (int i = 0; i < spaces[s].ntabs; i++) {
            struct tab *v = &spaces[s].tabs[i];
            if (v->doc == d && v->mc && !v->mc->busy && (v->mc->n > 1 || v->mc->rectangle)) mc_edit.snapshots = 1;
        }
        if (mc_edit.snapshots) doc_safe_point(d);
    }
    for (int s = 0; s < nspaces; s++) for (int i = 0; i < spaces[s].ntabs; i++) {
        struct tab *v = &spaces[s].tabs[i];
        if (v->doc != d) continue;
        if (phase != MC_END) {
            if (!mc_edit.snapshots) continue;
            struct edit_multicursor *m = mc_state(v);
            if (!m) continue;
            for (size_t j = 0; j < m->nhistory;)
                if (m->history[j].group >= mc_edit.group) mc_history_drop(m, j, 0); else j++;
            struct mc_history *h = reallocarray(m->history, m->nhistory + 1, sizeof *h);
            if (!h) continue;
            m->history = h;
            h = &m->history[m->nhistory++];
            *h = (struct mc_history){ .group = mc_edit.group };
            mc_snapshot_take(v, &h->before);
        } else if (mc_edit.snapshots) {
            struct edit_multicursor *m = v->mc;
            if (!m || !m->nhistory) continue;
            struct mc_history *h = &m->history[m->nhistory - 1];
            if (h->group != mc_edit.group) continue;
            if (d->done > h->group) { h->token = d->groups[h->group].items; mc_snapshot_take(v, &h->after); }
            else mc_history_drop(m, m->nhistory - 1, 0);
        } else {
            struct edit_multicursor *m = v->mc;
            for (size_t j = 0; m && j < m->nhistory;) {
                struct mc_history *h = &m->history[j];
                if (h->group >= d->count || d->groups[h->group].items != h->token) mc_history_drop(m, j, 0);
                else j++;
            }
        }
    }
    if (phase == MC_END) mc_edit.doc = NULL;
    else doc_begin(d, c, a);
}

static int mc_run(struct tab *t, const struct mc_request *r)
{
    if (!t || !t->mc || t->mc->busy || (t->mc->n <= 1 && !t->mc->rectangle)) return 0;
    int editing = r->operation != MC_MOVE && r->operation != MC_BRACKET;
    if (editing && t->doc->readonly) return 1;
    if ((r->operation == MC_TYPE || r->operation == MC_PASTE) && !r->len) return 1;
    struct edit_multicursor *m = mc_state(t);
    if (!m) return 1;
    struct mc_order *order = malloc(m->n * sizeof *order);
    if (!order) return 1;
    mc_sort_carets(m, order, 1);
    size_t clipboard_rows = 1;
    if (r->operation == MC_PASTE) for (size_t p = 0; p < r->len; p++) clipboard_rows += r->text[p] == '\n';
    size_t *paste_row = NULL;
    if (r->operation == MC_PASTE && clipboard_rows == m->n) {
        paste_row = malloc(m->n * sizeof *paste_row);
        if (!paste_row) { free(order); return 1; }
        for (size_t k = 0; k < m->n; k++) paste_row[order[k].i] = m->n - k - 1;
    }
    struct doc *d = t->doc;
    if (editing) {
        mc_transaction(d, t->cursor, t->anchor, MC_BATCH);
        if (!m->rectangle) {
            for (size_t i = 0; i < m->n; i++) {
                struct mc_caret *c = &m->carets[i];
                if (c->cursor != c->anchor) continue;
                size_t at = c->cursor, to = at;
                if (r->operation == MC_WORD) to = word_step(d, at, r->arg ? 1 : -1);
                else if (r->operation == MC_DELETE) to = buffer_next_cluster(&d->buf, at);
                else if (r->operation == MC_BACKSPACE) {
                    size_t line = line_of(d, at), ls = line_start(d, line);
                    long first = first_char(d, line);
                    if (at > ls && (first < 0 || at <= ls + (size_t)first)) continue;
                    to = buffer_prev_char(&d->buf, at);
                } else if (r->operation == MC_CUT) {
                    size_t line = line_of(d, at);
                    c->anchor = line_start(d, line); c->cursor = line_next_start(d, line);
                    continue;
                } else continue;
                c->anchor = at; c->cursor = to;
            }
            mc_promote(t, m, 0);
            mc_normalize(t);
        }
        mc_sort_carets(m, order, 1);
    }
    m->busy = 1;
    /* Indentation/comment/line removal are line operations: process each
     * touched line just once even when several carets share that line. */
    unsigned char *lines = (r->operation == MC_INDENT || r->operation == MC_COMMENT || r->operation == MC_LINES)
                           ? calloc(d->buf.lines, 1) : NULL;
    unsigned char *indent_lines = (r->operation == MC_TAB || r->operation == MC_BACKSPACE)
                                  ? calloc(d->buf.lines, 1) : NULL;
    if (lines) {
        size_t nlines = d->buf.lines;
        for (size_t i = 0; i < m->n; i++) {
            size_t a = MIN(m->carets[i].cursor, m->carets[i].anchor), b = MAX(m->carets[i].cursor, m->carets[i].anchor);
            size_t first = line_of(d, a), last = line_of(d, b);
            if (b > a && last > first && b == line_start(d, last)) last--;
            for (size_t l = first; l <= last; l++) lines[l] = 1;
        }
        m->current = SIZE_MAX; /* temporary line selections are not real carets */
        for (size_t end = nlines; end;) {
            if (!lines[--end]) continue;
            size_t first = end;
            while (first && lines[first - 1]) first--;
            t->anchor = line_start(d, first);
            t->cursor = line_end(d, end);
            if (r->operation == MC_INDENT) change_indent(t, t->anchor, t->cursor, r->arg);
            else mc_one(t, r);
            end = first;
        }
    }
    for (size_t k = 0; !lines && k < m->n; k++) {
        size_t i = order[k].i;
        m->current = i;
        t->cursor = m->carets[i].cursor; t->anchor = m->carets[i].anchor; t->goal = m->carets[i].goal;
        if (indent_lines && !has_sel(t)) {
            size_t line = line_of(d, t->cursor), ls = line_start(d, line);
            long first = first_char(d, line);
            if ((first < 0 || t->cursor <= ls + (size_t)first) && (r->operation == MC_TAB || t->cursor > ls)) {
                if (indent_lines[line]) continue;
                indent_lines[line] = 1;
            }
        }
        if (m->rectangle && editing && r->operation != MC_INDENT && r->operation != MC_COMMENT && r->operation != MC_LINES) {
            /* Expand only tabs crossed by rectangle edges; pad only for insert. */
            int insert = r->operation == MC_TYPE || r->operation == MC_TAB || r->operation == MC_NEWLINE || r->operation == MC_PASTE;
            struct mc_caret *c = &m->carets[i];
            size_t line = line_of(d, c->cursor), end = line_end(d, line);
            int lo = MIN(c->column, c->anchor_column), hi = MAX(c->column, c->anchor_column), x = 0;
            for (size_t p = line_start(d, line); p < end;) {
                int w; uint32_t cp; size_t next = cluster(d, p, end, x, &w, &cp);
                if (cp == '\t' && ((lo > x && lo < x + w) || (hi > x && hi < x + w))) {
                    char ws[TAB_WIDTH]; memset(ws, ' ', sizeof ws);
                    doc_remove(d, p, next - p); doc_insert(d, p, ws, (size_t)w);
                    end = line_end(d, line); next = p + (size_t)w;
                }
                x += w; p = next;
            }
            if (insert && x < lo) {
                char *ws = malloc((size_t)(lo - x));
                if (ws) { memset(ws, ' ', (size_t)(lo - x)); doc_insert(d, end, ws, (size_t)(lo - x)); free(ws); }
            }
            t->anchor = line_at_cell(d, line, c->anchor_column);
            t->cursor = line_at_cell(d, line, c->column);
            /* A nonempty rectangle can select only virtual cells on a short
             * row. Deleting/cutting that row must not Smart-Cut its real line
             * or join the following line through its newline. */
            if (!insert && m->acol != m->ccol && !has_sel(t)) { m->carets[i] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 }; continue; }
        }
        if (r->operation == MC_PASTE && paste_row) {
            /* Kate multiPaste: one clipboard row per caret, in document
             * order, when row and caret counts match; full text otherwise. */
            size_t row = paste_row[i], from = 0, to;
            for (size_t l = 0; l < row && from < r->len; l++) {
                while (from < r->len && r->text[from] != '\n') from++;
                if (from < r->len) from++;
            }
            to = from; while (to < r->len && r->text[to] != '\n') to++;
            struct mc_request one = *r; one.text += from; one.len = to - from;
            if (has_sel(t)) remove_selection(t);
            mc_one(t, &one);
        } else mc_one(t, r);
        int col = m->carets[i].column, anchor_col = m->carets[i].anchor_column;
        m->carets[i] = (struct mc_caret){ t->cursor, t->anchor, t->goal, editing ? -1 : col, editing ? -1 : anchor_col };
    }
    free(paste_row); free(indent_lines); free(lines); free(order);
    m->busy = 0; m->rectangle = 0;
    mc_promote(t, m, 0);
    mc_normalize(t);
    if (editing) {
        mc_transaction(d, t->cursor, t->anchor, MC_END);
        if (!t->doc->path[0]) update_name(t->doc);
    }
    mc_normalize(t);
    show_cursor(r->s, t, 0);
    if (m->block) { m->aline = m->cline = line_of(d, t->cursor); m->acol = m->ccol = line_cells(d, t->cursor); }
    return 1;
}
static void undo_redo(int s, struct tab *t, int redo)
{
    struct doc *d = t->doc;
    size_t group = redo ? d->done : d->done ? d->done - 1 : 0;
    if (group >= d->count) return;
    const struct undo_item *token = d->groups[group].items;
    size_t cursor, anchor;
    if (!(redo ? doc_redo : doc_undo)(d, &cursor, &anchor)) return;
    t->cursor = cursor; t->anchor = anchor;
    for (int sp = 0; sp < nspaces; sp++) for (int i = 0; i < spaces[sp].ntabs; i++) {
        struct tab *v = &spaces[sp].tabs[i];
        if (v->doc != d || !v->mc) continue;
        for (size_t j = 0; j < v->mc->nhistory; j++) {
            struct mc_history *h = &v->mc->history[j];
            if (h->group == group && h->token == token) {
                const struct mc_snapshot *snap = redo ? &h->after : &h->before;
                struct edit_multicursor *vm = mc_state(v);
                if (vm && snap->n && mc_reserve(vm, snap->n)) {
                    memcpy(vm->carets, snap->carets, snap->n * sizeof *vm->carets);
                    vm->n = snap->n; vm->block = snap->block; vm->rectangle = snap->rectangle;
                    vm->acol = snap->acol; vm->ccol = snap->ccol; vm->aline = snap->aline; vm->cline = snap->cline;
                    mc_promote(v, vm, 0);
                }
                break;
            }
        }
    }
    show_edit(s, t);
}

/* Clipboard text in document order. Empty selections use Smart Copy Cut's
 * whole-line behavior, once per line. Block copy has fixed-width rows and
 * includes selected portions of tabs and virtual spaces past short lines. */
struct mc_string { char *s; size_t n, cap; };
static int mc_append(struct mc_string *s, const struct buffer *b, size_t from, size_t n, int fill)
{
    /* Keep room for Smart Copy's trailing newline in the same allocation. */
    size_t extra = 1 + !!b;
    if (n > SIZE_MAX - extra || s->n > SIZE_MAX - extra - n) return 0;
    size_t cap = s->n + n + extra;
    if (cap > s->cap) {
        char *p = realloc(s->s, cap);
        if (!p) return 0;
        s->s = p; s->cap = cap;
    }
    if (b) buffer_copy(b, from, n, s->s + s->n);
    else memset(s->s + s->n, fill, n);
    s->n += n; s->s[s->n] = '\0'; return 1;
}
static void copy_selection(struct tab *t, int cut, int primary)
{
    if (!t) return;
    struct doc *d = t->doc;
    struct edit_multicursor *m = t->mc && !t->mc->busy && (t->mc->n > 1 || t->mc->rectangle) ? mc_state(t) : NULL;
    struct mc_string out = {0};
    size_t from = t->cursor, to = from;
    int smart = 0;
    if (m && m->rectangle) {
        int lo = MIN(m->acol, m->ccol), hi = MAX(m->acol, m->ccol);
        if (lo == hi) return;
        size_t first = MIN(m->aline, m->cline), last = MAX(m->aline, m->cline);
        for (size_t line = first; line <= last; line++) {
            if (line > first && !mc_append(&out, NULL, 0, 1, '\n')) goto done;
            int x = 0; size_t end = line_end(d, line);
            for (size_t p = line_start(d, line); p < end && x < hi;) {
                int w; uint32_t cp; size_t next = cluster(d, p, end, x, &w, &cp);
                int from = MAX(x, lo), to = MIN(x + w, hi);
                if (from < to) {
                    int ok = cp == '\t' ? mc_append(&out, NULL, 0, (size_t)(to - from), ' ') :
                        mc_append(&out, &d->buf, p, next - p, 0);
                    if (!ok) goto done;
                }
                x += w; p = next;
            }
            if (x < hi && !mc_append(&out, NULL, 0, (size_t)(hi - MAX(x, lo)), ' ')) goto done;
        }
    } else {
        size_t count = m ? m->n : 1;
        struct mc_order *order = m ? malloc(count * sizeof *order) : NULL;
        if (m && !order) return;
        if (m) mc_sort_carets(m, order, 0);
        size_t previous_line = SIZE_MAX;
        for (size_t k = count; k-- > 0;) {
            if (m) {
                const struct mc_caret *c = &m->carets[order[k].i];
                from = MIN(c->cursor, c->anchor); to = MAX(c->cursor, c->anchor);
            } else sel_range(t, &from, &to);
            smart = from == to;
            if (smart) {
                if (primary) continue;
                size_t line = line_of(d, from);
                if (line == previous_line) continue;
                previous_line = line; from = line_start(d, line); to = line_next_start(d, line);
            }
            if ((out.n && out.s[out.n - 1] != '\n' && !mc_append(&out, NULL, 0, 1, '\n')) ||
                !mc_append(&out, &d->buf, from, to - from, 0)) { free(order); goto done; }
            if (smart && (!out.n || out.s[out.n - 1] != '\n')) {
                out.s[out.n++] = '\n'; /* mc_append reserved this byte. */
                out.s[out.n] = '\0';
            }
        }
        free(order);
    }
    if (out.s) clipboard_set(primary, out.s, out.n);
    if (cut && !primary) {
        if (m) mc_run(t, &(struct mc_request){ .operation = MC_CUT, .s = active });
        else if (!d->readonly) {
            mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
            doc_remove(d, from, to - from);
            t->anchor = t->cursor;
            mc_transaction(d, t->cursor, t->anchor, MC_END);
            if (!d->path[0]) update_name(d);
        }
    } else if (!m && smart && !primary) t->cursor = t->anchor = from;
done:
    free(out.s);
}

static int mc_view_key(int s, struct tab *t, int key, int mods)
{
    if (t->mc && t->mc->busy) return 0;
    int ctrl = !!(mods & KEYS_CTRL), alt = !!(mods & KEYS_ALT), shift = !!(mods & KEYS_SHIFT);
    if (key == 27 && !ctrl && !alt && (mc_count(t) > 1 || (t->mc && t->mc->rectangle))) {
        mc_clear(t); t->anchor = t->cursor; return 1;
    }
    if (key != K_LEFT && key != K_RIGHT && key != K_UP && key != K_DOWN &&
        key != K_BOL && key != K_EOL && key != K_PGUP && key != K_PGDN) return 0;
    if (mc_block(t) && shift && !alt) {
        struct edit_multicursor *m = mc_state(t);
        if (!m->rectangle) { m->aline = m->cline = line_of(t->doc, t->cursor); m->acol = m->ccol = line_cells(t->doc, t->cursor); }
        if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN) {
            int y, h; text_rows(s, &y, &h);
            long delta = (key == K_UP || key == K_PGUP ? -1 : 1) * (key == K_PGUP || key == K_PGDN ? MAX(h - 1, 1) : 1);
            long line = (long)m->cline + delta;
            m->cline = line < 0 ? 0 : (size_t)line >= t->doc->buf.lines ? t->doc->buf.lines - 1 : (size_t)line;
        } else if (key == K_BOL || key == K_EOL) {
            if (ctrl) m->cline = key == K_BOL ? 0 : t->doc->buf.lines - 1;
            m->ccol = key == K_BOL ? 0 : line_cells(t->doc, line_end(t->doc, m->cline));
        } else if (ctrl) {
            size_t at = line_at_cell(t->doc, m->cline, m->ccol);
            at = word_step(t->doc, at, key == K_RIGHT ? 1 : -1);
            m->cline = line_of(t->doc, at); m->ccol = line_cells(t->doc, at);
        } else if (key == K_LEFT) { if (m->ccol > 0) m->ccol--; }
        else m->ccol++;
        mc_rectangle(t); doc_safe_point(t->doc); show_cursor(s, t, 0);
        primary_pending = 1; primary_since = uptime(); return 1;
    }
    /* Ctrl+Up/Down scroll the shared viewport once, not once per caret. */
    if (ctrl && !shift && (key == K_UP || key == K_DOWN)) return 0;
    if (t->mc) for (size_t i = 0; i < t->mc->n; i++) t->mc->carets[i].column = t->mc->carets[i].anchor_column = -1;
    return mc_run(t, &(struct mc_request){ .operation = MC_MOVE, .s = s, .key = key, .mods = mods });
}
static int mc_pointer_column(int s, const struct pointer_event *e, size_t at)
{
    struct tab *t = tab_of(s);
    int x, w, bw, bh, top, cw, ch;
    space_cols(s, &x, &w); screen_cells(&bw, &bh, &top);
    if (!content_metrics(s, &cw, &ch, &top)) cw = bw;
    int col = MAX(0, cw > 0 ? (e->x - x * bw - gutter(t) * cw + cw / 2) / cw : e->col - x - gutter(t));
    int row, px;
    place_of(t, text_width(s, t), at, &row, &px);
    /* A wrapped row's hit position supplies the logical prefix; pointer
     * distance beyond EOL supplies the block's virtual trailing columns. */
    return t->wrap ? line_cells(t->doc, at) + MAX(0, col - px) : col + t->left;
}
static int mc_click(int s, struct tab *t, const struct pointer_event *e, size_t at)
{
    int mods = keys_modifiers();
    if ((mods & KEYS_ALT) && !(mods & KEYS_CTRL)) {
        struct edit_multicursor *m = mc_state(t);
        if (!m) return 1;
        active = s; bar.focus = FOCUS_VIEW; tree_focus = 0; drag.mode = DRAG_NONE;
        size_t found = m->n;
        for (size_t i = 0; i < m->n; i++) {
            size_t a = MIN(m->carets[i].cursor, m->carets[i].anchor), b = MAX(m->carets[i].cursor, m->carets[i].anchor);
            if (m->carets[i].cursor == at || (at >= a && at < b)) { found = i; break; }
        }
        if (found < m->n) {
            if (m->n > 1) { memmove(m->carets + found, m->carets + found + 1, (--m->n - found) * sizeof *m->carets); mc_promote(t, m, 0); }
        } else {
            mc_add(t, (struct mc_caret){ at, at, -1, -1, -1 }, 1);
            drag = (typeof(drag)){ DRAG_CHARS, s, at, at, e->row };
        }
        m->rectangle = 0; doc_safe_point(t->doc); show_cursor(s, t, 0); return 1;
    }
    if (mc_block(t)) {
        struct edit_multicursor *m = mc_state(t);
        active = s; bar.focus = FOCUS_VIEW; tree_focus = 0;
        if (!(mods & KEYS_SHIFT)) { m->aline = line_of(t->doc, at); m->acol = mc_pointer_column(s, e, at); }
        else if (!m->rectangle) { m->aline = line_of(t->doc, t->anchor); m->acol = line_cells(t->doc, t->anchor); }
        m->cline = line_of(t->doc, at); m->ccol = mc_pointer_column(s, e, at);
        mc_rectangle(t);
        drag = (typeof(drag)){ DRAG_CHARS, s, t->anchor, t->anchor, e->row };
        doc_safe_point(t->doc); return 1;
    }
    mc_clear(t);
    return 0;
}
static int mc_drag(struct tab *t, size_t at)
{
    if (!mc_block(t)) return 0;
    struct edit_multicursor *m = mc_state(t);
    m->cline = line_of(t->doc, at);
    m->ccol = mc_pointer_column(drag.space, pointer_last(), at);
    mc_rectangle(t); t->goal = -1; return 1;
}
static int mc_selected(const struct tab *t, size_t at)
{
    if (!t->mc) return at >= MIN(t->cursor, t->anchor) && at < MAX(t->cursor, t->anchor);
    const struct edit_multicursor *m = t->mc;
    if (m->rectangle) {
        size_t line = line_of(t->doc, at);
        if (line < MIN(m->aline, m->cline) || line > MAX(m->aline, m->cline) || at == line_end(t->doc, line)) return 0;
        int x = line_cells(t->doc, at), w; uint32_t cp;
        cluster(t->doc, at, line_end(t->doc, line), x, &w, &cp);
        int lo = MIN(m->acol, m->ccol), hi = MAX(m->acol, m->ccol);
        /* Partial tabs are painted cell-by-cell with the rectangle. */
        return cp == '\t' ? x >= lo && x + w <= hi : x < hi && x + w > lo;
    }
    if (at >= MIN(t->cursor, t->anchor) && at < MAX(t->cursor, t->anchor)) return 1;
    for (size_t i = 1; i < m->n; i++) {
        const struct mc_caret *c = &m->carets[i];
        if (at >= MIN(c->cursor, c->anchor) && at < MAX(c->cursor, c->anchor)) return 1;
    }
    return 0;
}
static void mc_draw_carets(const struct edit_paint_context *p, const struct edit_visual_row *rows, int n, int focus)
{
    struct tab *t = p->tab;
    struct doc *d = t->doc;
    const struct edit_multicursor *m = t->mc;
    int rectangle = m && m->rectangle;
    if (!focus && !rectangle) return;
    size_t count = mc_count(t);
    for (size_t i = 0; i < count; i++) {
        size_t at = i ? m->carets[i].cursor : t->cursor;
        int lo = 0, hi = n;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (rows[mid].from <= at) lo = mid + 1;
            else hi = mid;
        }
        if (!lo) continue;
        const struct edit_visual_row *v = &rows[lo - 1];
        if (at > v->to || (at == v->to && !v->last)) continue;
        int x = v->indent + cells_between(d, v->from, at) - t->left;
        if (rectangle) {
            int a = MIN(m->acol, m->ccol), b = MAX(m->acol, m->ccol);
            int logical = line_cells(d, v->from), visual = v->indent - t->left;
            /* Partial selection of a tab uses the logical stops of the
             * unwrapped line, but the screen cells of this visible row. */
            for (size_t q = v->from; q < v->to;) {
                int w, shown; uint32_t cp;
                size_t next = cluster(d, q, v->to, logical, &w, &cp);
                if (cp == '\t' && logical < b && logical + w > a && !(logical >= a && logical + w <= b)) {
                    int left = MAX(0, visual + MAX(0, a - logical));
                    int right = MIN(p->w, visual + MIN(w, b - logical));
                    if (right > left) content_fill(p, p->x + left, v->y, right - left, 1, p->selected);
                }
                if (cp == '\t') cluster(d, q, v->to, visual - v->indent + t->left, &shown, &cp);
                else shown = w;
                visual += shown;
                logical += w;
                q = next;
            }
            if (v->last && b > logical) {
                int left = MAX(0, visual + MAX(0, a - logical));
                int right = MIN(p->w, visual + b - logical);
                if (right > left) content_fill(p, p->x + left, v->y, right - left, 1, p->selected);
            }
            x += MAX(0, m->carets[i].column - line_cells(d, at));
        }
        if (focus && x >= 0 && x < p->w) {
            uint32_t bg = i || rectangle ? C_BG : C_LINE;
            if (i || rectangle ? mc_selected(t, at) : at < t->anchor) bg = p->selected;
            char glyph[8] = " ";
            if (d->overwrite || p->cw <= 0) {
                size_t bytes;
                uint32_t cp = buffer_char(&d->buf, at, &bytes);
                if (bytes && cp >= 0x20 && cp != 0x7F && at < line_end(d, v->line)) glyph[text_put(glyph, cp)] = '\0';
            }
            content_caret(p, p->x + x, v->y, d->overwrite, glyph, bg);
        }
    }
}
