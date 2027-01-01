/* KatePart multiple cursors and block selection. Included in edit.c, not a
 * separate editor/backend: the original editing and navigation functions run
 * once for each distinct caret, inside one document edit/undo transaction. */
struct mc_caret {
    size_t cursor, anchor;
    int goal, column, anchor_column;
};
enum mc_selection { MC_LINEAR, MC_BLOCK_IDLE, MC_RECTANGLE };
struct mc_rectangle { int acol, ccol; size_t aline, cline; };
struct mc_snapshot {
    struct mc_caret *carets;
    size_t n;
    enum mc_selection selection;
    struct mc_rectangle rect;
};
struct mc_history {
    size_t group;
    const struct undo_item *token;
    struct mc_snapshot before, after;
};
struct edit_multicursor {
    struct mc_caret *carets;
    size_t n, applying;          /* 0: idle, i+1: caret i, SIZE_MAX: temporary line selection */
    int capacity;
    enum mc_selection selection;
    struct mc_rectangle rect;
    struct mc_history *history;
    size_t nhistory;
    char *needle;
    size_t needle_len;
    int skip;
};

/* Existing or appended index, or SIZE_MAX if allocation failed.
 * Distinct selections compare by range, regardless of their direction. */
static size_t mc_append_caret(struct edit_multicursor *m, struct mc_caret c, int distinct)
{
    if (distinct) for (size_t i = 0; i < m->n; i++) {
        const struct mc_caret *p = &m->carets[i];
        if ((c.cursor == p->cursor && c.anchor == p->anchor) ||
            (c.cursor == p->anchor && c.anchor == p->cursor)) return i;
    }
    if (!base_grow(&m->carets, &m->capacity, m->n + 1, sizeof *m->carets)) return SIZE_MAX;
    m->carets[m->n] = c;
    return m->n++;
}

static struct edit_multicursor *mc_state(struct tab *t)
{
    if (!t->mc) {
        t->mc = calloc(1, sizeof *t->mc);
        if (!t->mc || mc_append_caret(t->mc, (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 }, 0) == SIZE_MAX) {
            free(t->mc); t->mc = NULL; return NULL;
        }
    }
    if (!t->mc->applying) {
        t->mc->carets[0].cursor = t->cursor; t->mc->carets[0].anchor = t->anchor; t->mc->carets[0].goal = t->goal;
    }
    return t->mc;
}
static size_t mc_count(const struct tab *t) { return t && t->mc ? t->mc->n : 1; }
static int mc_block(const struct tab *t) { return t && t->mc && t->mc->selection != MC_LINEAR; }
static void mc_promote(struct tab *t, struct edit_multicursor *m, size_t i)
{
    if (i) { struct mc_caret old = m->carets[0]; m->carets[0] = m->carets[i]; m->carets[i] = old; }
    t->cursor = m->carets[0].cursor; t->anchor = m->carets[0].anchor; t->goal = m->carets[0].goal;
}
static void mc_history_drop(struct edit_multicursor *m, size_t i)
{
    free(m->history[i].before.carets); free(m->history[i].after.carets);
    memmove(m->history + i, m->history + i + 1, (--m->nhistory - i) * sizeof *m->history);
}
static void mc_free(struct tab *t)
{
    struct edit_multicursor *m = t->mc;
    if (!m) return;
    while (m->nhistory) mc_history_drop(m, m->nhistory - 1);
    free(m->history); free(m->needle); free(m->carets); free(m);
    t->mc = NULL;
}
static void mc_clear(struct tab *t)
{
    if (!t || !t->mc) return;
    struct edit_multicursor *m = t->mc;
    if (m->selection == MC_RECTANGLE) m->selection = MC_BLOCK_IDLE;
    m->n = 1; m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 };
    free(m->needle); m->needle = NULL; m->needle_len = 0; m->skip = 0;
}
/* An empty rectangle at the cursor: what the next block motion extends. */
static void mc_rect_at_cursor(const struct tab *t, struct edit_multicursor *m)
{
    m->rect.aline = m->rect.cline = buffer_line_of(&t->doc->buf, t->cursor);
    m->rect.acol = m->rect.ccol = line_cells(t->doc, t->cursor);
}

static void mc_deselect(struct tab *t)
{
    if (!t) return;
    struct edit_multicursor *m = t->mc ? mc_state(t) : NULL;
    t->anchor = t->cursor;
    if (!m) return;
    for (size_t i = 0; i < m->n; i++) m->carets[i].anchor = m->carets[i].cursor;
    if (m->selection == MC_RECTANGLE) m->selection = MC_BLOCK_IDLE;
    mc_rect_at_cursor(t, m);
}
static void mc_remove_caret(struct edit_multicursor *m, size_t i)
{
    memmove(m->carets + i, m->carets + i + 1, (--m->n - i) * sizeof *m->carets);
}

/* Collapse duplicate carets and overlapping selections BEFORE applying edits.
 * Adjacent ranges stay separate: replacing adjacent selected words is valid. */
static void mc_normalize(struct tab *t)
{
    struct edit_multicursor *m = t->mc;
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
                mc_remove_caret(m, j);
            } else j++;
        }
    }
    mc_promote(t, m, 0);
}
static void mc_moved(struct tab *t, size_t at, size_t removed, size_t inserted)
{
    struct edit_multicursor *m = t->mc;
    if (!m) return;
    if (!t->doc->open && !t->doc->done && !t->doc->count) {
        /* Loading/reloading replaces the buffer and clears document undo. */
        while (m->nhistory) mc_history_drop(m, m->nhistory - 1);
        mc_clear(t);
    }
    for (size_t i = m->applying ? 0 : 1; i < m->n; i++) {
        if (i + 1 == m->applying) continue;
        struct mc_caret *c = &m->carets[i];
        int sel = c->cursor != c->anchor;
        c->cursor = moved_pos(c->cursor, at, removed, inserted, 1);
        c->anchor = sel ? moved_pos(c->anchor, at, removed, inserted, 0) : c->cursor;
    }
}
/* Project one logical span onto the rectangle. Keep strict edge tests for
 * cluster hit-testing, including zero-width clusters or rectangles. */
static int mc_rect_span(int x, int end, int lo, int hi, int *from, int *to)
{
    if (from) *from = MAX(x, lo);
    if (to) *to = MIN(end, hi);
    return x < hi && end > lo;
}

static void mc_rectangle(struct tab *t, struct edit_multicursor *m)
{
    size_t first = MIN(m->rect.aline, m->rect.cline), last = MAX(m->rect.aline, m->rect.cline);
    if (!base_grow(&m->carets, &m->capacity, last - first + 1, sizeof *m->carets)) return;
    m->n = last - first + 1;
    for (size_t line = first; line <= last; line++)
        m->carets[line - first] = (struct mc_caret){ line_at_cell(t->doc, line, m->rect.ccol),
            line_at_cell(t->doc, line, m->rect.acol), -1, m->rect.ccol, m->rect.acol };
    m->selection = MC_RECTANGLE;
    mc_promote(t, m, m->rect.cline - first);
}
static void mc_add_vertical(int s, struct tab *t, int dir)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    size_t edge = t->cursor;
    for (size_t i = 1; i < m->n; i++) {
        if ((dir < 0 && m->carets[i].cursor < edge) || (dir > 0 && m->carets[i].cursor > edge)) edge = m->carets[i].cursor;
    }
    size_t line = buffer_line_of(&t->doc->buf, edge);
    if ((dir < 0 && !line) || (dir > 0 && line + 1 >= t->doc->buf.lines)) return;
    int column = m->carets[0].column >= 0 ? m->carets[0].column : line_cells(t->doc, t->cursor);
    size_t at = line_at_cell(t->doc, dir < 0 ? line - 1 : line + 1, column);
    size_t i = mc_append_caret(m, (struct mc_caret){ at, at, -1, column, column }, 1);
    if (i != SIZE_MAX) mc_promote(t, m, i);
    doc_safe_point(t->doc);
    show_cursor(s, t, 0);
}

static void mc_command(int s, struct tab *t, enum editor_action action)
{
    struct edit_multicursor *m = mc_state(t);
    if (!m) return;
    struct buffer *b = &t->doc->buf;
    switch (action) {
    case EA_SKIP_OCCURRENCE: m->skip = 1; return;
    case EA_BLOCK:
        if (m->selection == MC_LINEAR) {
            m->selection = MC_BLOCK_IDLE;
            m->rect.aline = buffer_line_of(b, t->anchor); m->rect.cline = buffer_line_of(b, t->cursor);
            m->rect.acol = line_cells(t->doc, t->anchor); m->rect.ccol = line_cells(t->doc, t->cursor);
            mc_rectangle(t, m);
        } else { m->selection = MC_LINEAR; mc_clear(t); }
        doc_safe_point(t->doc);
        return;
    case EA_REMOVE_EMPTY:
        for (size_t i = m->n; i-- > 0 && m->n > 1;)
            if (!buffer_line_length(b, buffer_line_of(b, m->carets[i].cursor))) mc_remove_caret(m, i);
        mc_promote(t, m, 0);
        return;
    case EA_LINE_CARETS: {
        int selected = m->selection == MC_RECTANGLE;
        for (size_t i = 0; !selected && i < m->n; i++) selected = m->carets[i].cursor != m->carets[i].anchor;
        if (!selected) return;
        /* Build separately: an allocation failure keeps the original carets. */
        struct edit_multicursor ends = {0};
        size_t primary = buffer_line_of(b, t->cursor), current = 0;
        for (size_t i = 0; i < m->n; i++) {
            struct mc_caret c = m->carets[i];
            size_t first = buffer_line_of(b, MIN(c.cursor, c.anchor)), last = buffer_line_of(b, MAX(c.cursor, c.anchor));
            for (size_t line = first; line <= last; line++) {
                size_t at = buffer_line_end(b, line), slot = mc_append_caret(&ends, (struct mc_caret){ at, at, -1, -1, -1 }, 1);
                if (slot == SIZE_MAX) { free(ends.carets); return; }
                if (line == primary) current = slot;
            }
        }
        free(m->carets);
        m->carets = ends.carets; m->n = ends.n; m->capacity = ends.capacity;
        if (m->selection == MC_RECTANGLE) m->selection = MC_BLOCK_IDLE;
        mc_promote(t, m, current);
        doc_safe_point(t->doc); show_cursor(s, t, 0);
        return;
    }
    case EA_NEXT_OCCURRENCE: case EA_ALL_OCCURRENCES: {
        int all = action == EA_ALL_OCCURRENCES;
        if (m->needle && has_sel(t)) {
            size_t a, z; sel_range(t, &a, &z);
            char *selected = buffer_dup(b, a, z - a);
            if (z - a != m->needle_len || !selected || memcmp(selected, m->needle, m->needle_len)) {
                free(m->needle); m->needle = NULL; m->needle_len = 0; m->skip = 0;
            }
            free(selected);
        }
        if (!m->needle || (!has_sel(t) && m->n == 1)) {
            size_t a, z;
            if (has_sel(t)) sel_range(t, &a, &z); else word_nav(t->doc, t->cursor, 0, &a, &z);
            if (a == z) return;
            free(m->needle);
            m->needle = buffer_dup(b, a, z - a);
            if (!m->needle) return;
            m->needle_len = z - a;
            t->anchor = a; t->cursor = z;
            m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 };
            for (size_t i = 1; i < m->n; i++) if (m->carets[i].anchor == m->carets[i].cursor)
                word_nav(t->doc, m->carets[i].cursor, 0, &m->carets[i].anchor, &m->carets[i].cursor);
            if (!all) { copy_selection(t, 0, 1); return; }
        }
        const char *text = buffer_text(b);
        size_t length = buffer_length(b), start = t->cursor, search_at = start;
        if (all) { m->n = 1; search_at = 0; }
        else if (m->skip) { mc_remove_caret(m, 0); m->skip = 0; }
        int wrapped = 0;
        while (search_at <= length && m->needle_len <= length - search_at) {
            const char *found = memmem(text + search_at, length - search_at, m->needle, m->needle_len);
            if (!found) {
                if (!all && !wrapped) { search_at = 0; wrapped = 1; continue; }
                break;
            }
            size_t a = (size_t)(found - text), z = a + m->needle_len;
            if (wrapped && a >= start) break;
            search_at = z;
            size_t i = mc_append_caret(m, (struct mc_caret){ z, a, -1, -1, -1 }, 1);
            if (i == SIZE_MAX) break;
            if (!all) { mc_promote(t, m, i); break; }
        }
        if (!m->n) {
            t->anchor = t->cursor;
            mc_append_caret(m, (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 }, 0);
        }
        if (m->selection == MC_RECTANGLE) m->selection = MC_BLOCK_IDLE;
        doc_safe_point(t->doc); copy_selection(t, 0, 1); show_cursor(s, t, 0);
        return;
    }
    default: return;
    }
}
/* Operations are ordered from the end of the document towards its start.
 * moved() updates all dormant caret positions; only the currently installed
 * caret is updated by edit.c itself. This is the self-application guard. */
static void mc_caret_apply(struct tab *t, const struct mc_request *r)
{
    switch (r->operation) {
    case MC_TYPE: type_text(r->s, t, r->text, r->len); break;
    case MC_NEWLINE: newline(r->s, t, r->arg); break;
    case MC_WORD: if (t->mc && t->mc->applying && has_sel(t)) remove_selection(t); else delete_text(r->s, t, MC_WORD, r->arg); break;
    case MC_BACKSPACE: case MC_DELETE: case MC_LINES: delete_text(r->s, t, r->operation, 0); break;
    case MC_INDENT: change_indent(t, r->arg, 0); break;
    case MC_TAB: {
        struct doc *d = t->doc;
        size_t a, b, line = buffer_line_of(&d->buf, t->cursor);
        sel_range(t, &a, &b);
        long first = first_char(d, line);
        int multiline = a != b && buffer_line_of(&d->buf, a) != buffer_line_of(&d->buf, b);
        if (multiline || first < 0 || (long)(t->cursor - buffer_line_start(&d->buf, line)) <= first) {
            change_indent(t, 1, 0);
            if (!multiline) show_cursor(r->s, t, 0);
        } else type_text(r->s, t, "\t", 1);
        break;
    }
    case MC_COMMENT: (void)comment(r->s, t, r->arg); break;
    case MC_PASTE:
    case MC_CUT: {
        struct doc *d = t->doc;
        if (r->operation == MC_PASTE ? !r->len : d->readonly) break;
        if (r->operation == MC_PASTE) doc_safe_point(d);
        mc_transaction(d, t->cursor, t->anchor, MC_BEGIN);
        if (has_sel(t)) remove_selection(t);
        else if (r->operation == MC_CUT) {
            size_t line = buffer_line_of(&d->buf, t->cursor), a = buffer_line_start(&d->buf, line);
            doc_edit(d, a, NULL, buffer_line_start(&d->buf, line + 1) - a);
        }
        if (r->operation == MC_PASTE) doc_edit(d, t->cursor, r->text, r->len);
        t->anchor = t->cursor;
        mc_transaction(d, t->cursor, t->anchor, MC_END);
        if (r->operation == MC_PASTE) { doc_safe_point(d); show_edit(r->s, t); }
        else if (!d->path[0]) update_name(d);
        break;
    }
    case MC_MOVE: view_key(r->s, t, r->key, r->mods); break;
    case MC_BRACKET: {
        size_t a, b;
        if (bracket_pair(t, &a, &b)) move_to(r->s, t, b > a ? b + 1 : b, r->arg, 0);
        break;
    }
    }
}
struct mc_order { size_t i, at; };
struct mc_paste_row { size_t from, len; };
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
            if (v->doc == d && v->mc && !v->mc->applying && (v->mc->n > 1 || v->mc->selection == MC_RECTANGLE)) mc_edit.snapshots = 1;
        }
        if (mc_edit.snapshots) doc_safe_point(d);
    }
    for (int s = 0; s < nspaces; s++) for (int i = 0; i < spaces[s].ntabs; i++) {
        struct tab *v = &spaces[s].tabs[i];
        if (v->doc != d) continue;
        struct edit_multicursor *m = v->mc;
        if (!mc_edit.snapshots) {
            for (size_t j = 0; phase == MC_END && m && j < m->nhistory;) {
                struct mc_history *h = &m->history[j];
                if (h->group >= d->count || d->groups[h->group].items != h->token) mc_history_drop(m, j);
                else j++;
            }
            continue;
        }
        struct mc_snapshot *snap;
        if (phase != MC_END) {
            if (!(m = mc_state(v))) continue;
            for (size_t j = 0; j < m->nhistory;)
                if (m->history[j].group >= mc_edit.group) mc_history_drop(m, j); else j++;
            struct mc_history *more = reallocarray(m->history, m->nhistory + 1, sizeof *more);
            if (!more) continue;
            m->history = more;
            struct mc_history *h = &m->history[m->nhistory++];
            *h = (struct mc_history){ .group = mc_edit.group };
            snap = &h->before;
        } else {
            if (!m || !m->nhistory) continue;
            struct mc_history *h = &m->history[m->nhistory - 1];
            if (h->group != mc_edit.group) continue;
            if (d->done <= h->group) { mc_history_drop(m, m->nhistory - 1); continue; }
            h->token = d->groups[h->group].items;
            m = mc_state(v);
            snap = &h->after;
        }
        *snap = (struct mc_snapshot){ .selection = m->selection, .rect = m->rect };
        snap->carets = malloc(m->n * sizeof *snap->carets);
        if (snap->carets) { snap->n = m->n; memcpy(snap->carets, m->carets, m->n * sizeof *snap->carets); }
    }
    if (phase == MC_END) mc_edit.doc = NULL;
    else doc_begin(d, c, a);
}

static int mc_apply(struct tab *t, const struct mc_request *r)
{
    if (!t) return 0;
    if (!t->mc || t->mc->applying || (t->mc->n <= 1 && t->mc->selection != MC_RECTANGLE)) {
        mc_caret_apply(t, r);
        return 1;
    }
    int editing = r->operation != MC_MOVE && r->operation != MC_BRACKET;
    if (editing && t->doc->readonly) return 1;
    if ((r->operation == MC_TYPE || r->operation == MC_PASTE) && !r->len) return 1;
    struct edit_multicursor *m = mc_state(t);
    if (!m) return 1;
    struct mc_order *order = malloc(m->n * sizeof *order);
    if (!order) return 1;
    /* Kate multiPaste: one clipboard row per caret in document order, or
     * the full text when the counts differ. Record the slices before edits. */
    struct mc_paste_row *paste_row = NULL;
    if (r->operation == MC_PASTE) {
        size_t rows = 1;
        for (size_t p = 0; p < r->len; p++) rows += r->text[p] == '\n';
        if (rows == m->n) {
            paste_row = malloc(rows * sizeof *paste_row);
            if (!paste_row) { free(order); return 1; }
            mc_sort_carets(m, order, 1);
            for (size_t k = rows, from = 0; k-- > 0;) {
                size_t to = from;
                while (to < r->len && r->text[to] != '\n') to++;
                paste_row[order[k].i] = (struct mc_paste_row){ from, to - from };
                from = to + 1;
            }
        }
    }
    struct doc *d = t->doc;
    if (editing) {
        mc_transaction(d, t->cursor, t->anchor, MC_BATCH);
        if (m->selection != MC_RECTANGLE) {
            for (size_t i = 0; i < m->n; i++) {
                struct mc_caret *c = &m->carets[i];
                if (c->cursor != c->anchor) continue;
                size_t at = c->cursor, to = at;
                if (r->operation == MC_WORD) to = word_nav(d, at, r->arg ? 1 : -1, NULL, NULL);
                else if (r->operation == MC_DELETE) to = buffer_step(&d->buf, at, 1, 1);
                else if (r->operation == MC_BACKSPACE) {
                    size_t line = buffer_line_of(&d->buf, at), ls = buffer_line_start(&d->buf, line);
                    long first = first_char(d, line);
                    if (at > ls && (first < 0 || at <= ls + (size_t)first)) continue;
                    to = buffer_step(&d->buf, at, -1, 0);
                } else if (r->operation == MC_CUT) {
                    size_t line = buffer_line_of(&d->buf, at);
                    c->anchor = buffer_line_start(&d->buf, line); c->cursor = buffer_line_start(&d->buf, line + 1);
                    continue;
                } else continue;
                c->anchor = at; c->cursor = to;
            }
            mc_normalize(t);
        }
    }
    mc_sort_carets(m, order, 1);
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
            size_t first = buffer_line_of(&d->buf, a), last = buffer_line_of(&d->buf, b);
            if (b > a && last > first && b == buffer_line_start(&d->buf, last)) last--;
            for (size_t l = first; l <= last; l++) lines[l] = 1;
        }
        m->applying = SIZE_MAX; /* temporary line selections are not real carets */
        for (size_t end = nlines; end;) {
            if (!lines[--end]) continue;
            size_t first = end;
            while (first && lines[first - 1]) first--;
            t->anchor = buffer_line_start(&d->buf, first);
            t->cursor = buffer_line_end(&d->buf, end);
            if (r->operation == MC_INDENT) change_indent(t, r->arg, 1);
            else mc_caret_apply(t, r);
            end = first;
        }
    }
    for (size_t k = 0; !lines && k < m->n; k++) {
        size_t i = order[k].i;
        m->applying = i + 1;
        t->cursor = m->carets[i].cursor; t->anchor = m->carets[i].anchor; t->goal = m->carets[i].goal;
        if (indent_lines && !has_sel(t)) {
            size_t line = buffer_line_of(&d->buf, t->cursor), ls = buffer_line_start(&d->buf, line);
            long first = first_char(d, line);
            if ((first < 0 || t->cursor <= ls + (size_t)first) && (r->operation == MC_TAB || t->cursor > ls)) {
                if (indent_lines[line]) continue;
                indent_lines[line] = 1;
            }
        }
        if (m->selection == MC_RECTANGLE && editing && r->operation != MC_INDENT && r->operation != MC_COMMENT && r->operation != MC_LINES) {
            /* Expand only tabs crossed by rectangle edges; pad only for insert. */
            int insert = r->operation == MC_TYPE || r->operation == MC_TAB || r->operation == MC_NEWLINE || r->operation == MC_PASTE;
            struct mc_caret *c = &m->carets[i];
            size_t line = buffer_line_of(&d->buf, c->cursor), end = buffer_line_end(&d->buf, line);
            int lo = MIN(c->column, c->anchor_column), hi = MAX(c->column, c->anchor_column), x = 0;
            for (size_t p = buffer_line_start(&d->buf, line); p < end;) {
                int w; uint32_t cp; size_t next = cluster(d, p, end, x, &w, &cp);
                if (cp == '\t' && ((lo > x && lo < x + w) || (hi > x && hi < x + w))) {
                    char ws[TAB_WIDTH]; memset(ws, ' ', sizeof ws);
                    doc_edit(d, p, NULL, next - p); doc_edit(d, p, ws, (size_t)w);
                    end = buffer_line_end(&d->buf, line); next = p + (size_t)w;
                }
                x += w; p = next;
            }
            if (insert && x < lo) {
                char *ws = malloc((size_t)(lo - x));
                if (ws) { memset(ws, ' ', (size_t)(lo - x)); doc_edit(d, end, ws, (size_t)(lo - x)); free(ws); }
            }
            t->anchor = line_at_cell(d, line, c->anchor_column);
            t->cursor = line_at_cell(d, line, c->column);
            /* A nonempty rectangle can select only virtual cells on a short
             * row. Deleting/cutting that row must not Smart-Cut its real line
             * or join the following line through its newline. */
            if (!insert && m->rect.acol != m->rect.ccol && !has_sel(t)) goto store;
        }
        struct mc_request one = *r;
        if (paste_row) {
            one.text += paste_row[i].from; one.len = paste_row[i].len;
            if (!one.len && has_sel(t)) remove_selection(t);
        }
        mc_caret_apply(t, &one);
    store:
        m->carets[i].cursor = t->cursor; m->carets[i].anchor = t->anchor; m->carets[i].goal = t->goal;
        if (editing) m->carets[i].column = m->carets[i].anchor_column = -1;
    }
    free(paste_row); free(indent_lines); free(lines); free(order);
    m->applying = 0;
    if (m->selection == MC_RECTANGLE) m->selection = MC_BLOCK_IDLE;
    mc_normalize(t);
    if (editing) {
        mc_transaction(d, t->cursor, t->anchor, MC_END);
        if (!t->doc->path[0]) update_name(t->doc);
    }
    show_cursor(r->s, t, 0);
    if (m->selection != MC_LINEAR) mc_rect_at_cursor(t, m);
    return 1;
}
static void undo_redo(int s, struct tab *t, int redo)
{
    struct doc *d = t->doc;
    size_t group = redo ? d->done : d->done ? d->done - 1 : 0;
    if (group >= d->count) return;
    const struct undo_item *token = d->groups[group].items;
    size_t cursor, anchor;
    if (!doc_history_step(d, redo ? DOC_REDO : DOC_UNDO, &cursor, &anchor)) return;
    t->cursor = cursor; t->anchor = anchor;
    for (int sp = 0; sp < nspaces; sp++) for (int i = 0; i < spaces[sp].ntabs; i++) {
        struct tab *v = &spaces[sp].tabs[i];
        if (v->doc != d || !v->mc) continue;
        for (size_t j = 0; j < v->mc->nhistory; j++) {
            struct mc_history *h = &v->mc->history[j];
            if (h->group == group && h->token == token) {
                const struct mc_snapshot *snap = redo ? &h->after : &h->before;
                struct edit_multicursor *vm = mc_state(v);
                if (vm && snap->n && base_grow(&vm->carets, &vm->capacity, snap->n, sizeof *vm->carets)) {
                    memcpy(vm->carets, snap->carets, snap->n * sizeof *vm->carets);
                    vm->n = snap->n; vm->selection = snap->selection; vm->rect = snap->rect;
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
static int copy_bytes(struct conf_buf *out, const struct buffer *b, size_t from, size_t n)
{
    char chunk[1024];
    if (!b) memset(chunk, ' ', sizeof chunk);
    for (size_t k; n; from += k, n -= k) {
        k = MIN(n, sizeof chunk);
        if (b) buffer_copy(b, from, k, chunk);
        if (conf_buf_add(out, chunk, k) < 0) return -1;
    }
    return 0;
}
static void copy_selection(struct tab *t, int cut, int primary)
{
    if (!t) return;
    struct doc *d = t->doc;
    struct edit_multicursor *m = t->mc && !t->mc->applying && (t->mc->n > 1 || t->mc->selection == MC_RECTANGLE) ? mc_state(t) : NULL;
    struct conf_buf out = {0};
    size_t from = t->cursor, to = from;
    int smart = 0;
    if (m && m->selection == MC_RECTANGLE) {
        int lo = MIN(m->rect.acol, m->rect.ccol), hi = MAX(m->rect.acol, m->rect.ccol);
        if (lo == hi) return;
        size_t first = MIN(m->rect.aline, m->rect.cline), last = MAX(m->rect.aline, m->rect.cline);
        for (size_t line = first; line <= last; line++) {
            if (line > first && conf_buf_add(&out, "\n", 1) < 0) goto done;
            int x = 0; size_t end = buffer_line_end(&d->buf, line);
            for (size_t p = buffer_line_start(&d->buf, line); p < end && x < hi;) {
                int w; uint32_t cp; size_t next = cluster(d, p, end, x, &w, &cp);
                int from, to;
                if (mc_rect_span(x, x + w, lo, hi, &from, &to) && from < to) {
                    if (copy_bytes(&out, cp == '\t' ? NULL : &d->buf, p,
                                   cp == '\t' ? (size_t)(to - from) : next - p) < 0) goto done;
                }
                x += w; p = next;
            }
            if (x < hi && copy_bytes(&out, NULL, 0, (size_t)(hi - MAX(x, lo))) < 0) goto done;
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
                size_t line = buffer_line_of(&d->buf, from);
                if (line == previous_line) continue;
                previous_line = line; from = buffer_line_start(&d->buf, line); to = buffer_line_start(&d->buf, line + 1);
            }
            if ((out.len && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) ||
                copy_bytes(&out, &d->buf, from, to - from) < 0 ||
                (smart && (!out.len || out.data[out.len - 1] != '\n') && conf_buf_add(&out, "\n", 1) < 0)) {
                free(order); goto done;
            }
        }
        free(order);
    }
    if (out.data) clipboard_set(primary, out.data, out.len);
    if (cut && !primary) mc_apply(t, &(struct mc_request){ .operation = MC_CUT, .s = active });
    else if (!m && smart && !primary) t->cursor = t->anchor = from;
done:
    free(out.data);
}

static int mc_view_key(int s, struct tab *t, int key, int mods)
{
    if (t->mc && t->mc->applying) return 0;
    int ctrl = !!(mods & KEYS_CTRL), alt = !!(mods & KEYS_ALT), shift = !!(mods & KEYS_SHIFT);
    if (key == 27 && !ctrl && !alt && (mc_count(t) > 1 || (t->mc && t->mc->selection == MC_RECTANGLE))) {
        mc_clear(t); t->anchor = t->cursor; return 1;
    }
    if (key != K_LEFT && key != K_RIGHT && key != K_UP && key != K_DOWN &&
        key != K_BOL && key != K_EOL && key != K_PGUP && key != K_PGDN) return 0;
    if (mc_block(t) && shift && !alt) {
        struct edit_multicursor *m = t->mc;
        if (m->selection != MC_RECTANGLE) mc_rect_at_cursor(t, m);
        if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN) {
            int h = view_geometry(s, t).rows;
            long delta = (key == K_UP || key == K_PGUP ? -1 : 1) * (key == K_PGUP || key == K_PGDN ? MAX(h - 1, 1) : 1);
            long line = (long)m->rect.cline + delta;
            m->rect.cline = line < 0 ? 0 : (size_t)line >= t->doc->buf.lines ? t->doc->buf.lines - 1 : (size_t)line;
        } else if (key == K_BOL || key == K_EOL) {
            if (ctrl) m->rect.cline = key == K_BOL ? 0 : t->doc->buf.lines - 1;
            m->rect.ccol = key == K_BOL ? 0 : line_cells(t->doc, buffer_line_end(&t->doc->buf, m->rect.cline));
        } else if (ctrl) {
            size_t at = line_at_cell(t->doc, m->rect.cline, m->rect.ccol);
            at = word_nav(t->doc, at, key == K_RIGHT ? 1 : -1, NULL, NULL);
            m->rect.cline = buffer_line_of(&t->doc->buf, at); m->rect.ccol = line_cells(t->doc, at);
        } else if (key == K_LEFT) { if (m->rect.ccol > 0) m->rect.ccol--; }
        else m->rect.ccol++;
        mc_rectangle(t, m); doc_safe_point(t->doc); show_cursor(s, t, 0);
        primary_due = uptime() + 0.5; return 1;
    }
    /* Ctrl+Up/Down scroll the shared viewport once, not once per caret. */
    if (ctrl && !shift && (key == K_UP || key == K_DOWN)) return 0;
    if (t->mc) for (size_t i = 0; i < t->mc->n; i++) t->mc->carets[i].column = t->mc->carets[i].anchor_column = -1;
    return mc_apply(t, &(struct mc_request){ .operation = MC_MOVE, .s = s, .key = key, .mods = mods });
}
/* shift < 0 extends a drag; a press may establish a new anchor. */
static int mc_block_point(int s, struct tab *t, size_t at, int col, int shift)
{
    if (!mc_block(t)) return 0;
    struct edit_multicursor *m = t->mc;
    if (shift >= 0) { active = s; editor_focus_set(FOCUS_VIEW); }
    int column = col + t->left;
    if (t->wrap) {
        int row, px;
        place_of(t, MAX(view_geometry(s, t).width, 2), at, &row, &px);
        /* The wrapped position supplies the logical prefix; the distance
         * beyond EOL supplies the block's virtual trailing columns. */
        column = line_cells(t->doc, at) + MAX(0, col - px);
    }
    if (!shift) { m->rect.aline = buffer_line_of(&t->doc->buf, at); m->rect.acol = column; }
    else if (shift > 0 && m->selection != MC_RECTANGLE) { m->rect.aline = buffer_line_of(&t->doc->buf, t->anchor); m->rect.acol = line_cells(t->doc, t->anchor); }
    m->rect.cline = buffer_line_of(&t->doc->buf, at); m->rect.ccol = column;
    mc_rectangle(t, m);
    if (shift < 0) t->goal = -1;
    return 1;
}
static int mc_click(int s, struct tab *t, const struct pointer_event *e, size_t at, int col)
{
    int mods = keys_modifiers();
    if ((mods & KEYS_ALT) && !(mods & KEYS_CTRL)) {
        struct edit_multicursor *m = mc_state(t);
        if (!m) return 1;
        active = s; editor_focus_set(FOCUS_VIEW); capture = CAP_NONE;
        size_t found = m->n;
        for (size_t i = 0; i < m->n; i++) {
            size_t a = MIN(m->carets[i].cursor, m->carets[i].anchor), b = MAX(m->carets[i].cursor, m->carets[i].anchor);
            if (m->carets[i].cursor == at || (at >= a && at < b)) { found = i; break; }
        }
        if (found < m->n) {
            if (m->n > 1) { mc_remove_caret(m, found); mc_promote(t, m, 0); }
        } else {
            size_t i = mc_append_caret(m, (struct mc_caret){ at, at, -1, -1, -1 }, 0);
            if (i != SIZE_MAX) mc_promote(t, m, i);
            capture = CAP_CHARS;
            drag = (typeof(drag)){ s, at, at, e->row };
        }
        if (m->selection == MC_RECTANGLE) m->selection = MC_BLOCK_IDLE;
        doc_safe_point(t->doc); show_cursor(s, t, 0); return 1;
    }
    if (mc_block_point(s, t, at, col, !!(mods & KEYS_SHIFT))) {
        capture = CAP_CHARS;
        drag = (typeof(drag)){ s, t->anchor, t->anchor, e->row };
        doc_safe_point(t->doc); return 1;
    }
    mc_clear(t);
    return 0;
}
static int mc_selected(const struct tab *t, size_t at)
{
    const struct edit_multicursor *m = t->mc;
    if (m && m->selection == MC_RECTANGLE) {
        size_t line = buffer_line_of(&t->doc->buf, at);
        if (line < MIN(m->rect.aline, m->rect.cline) || line > MAX(m->rect.aline, m->rect.cline) || at == buffer_line_end(&t->doc->buf, line)) return 0;
        int x = line_cells(t->doc, at), w; uint32_t cp;
        cluster(t->doc, at, buffer_line_end(&t->doc->buf, line), x, &w, &cp);
        int lo = MIN(m->rect.acol, m->rect.ccol), hi = MAX(m->rect.acol, m->rect.ccol);
        /* Partial tabs are painted cell-by-cell with the rectangle. */
        return cp == '\t' ? x >= lo && x + w <= hi : mc_rect_span(x, x + w, lo, hi, NULL, NULL);
    }
    if (at >= MIN(t->cursor, t->anchor) && at < MAX(t->cursor, t->anchor)) return 1;
    for (size_t i = 1; m && i < m->n; i++) {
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
    int rectangle = m && m->selection == MC_RECTANGLE;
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
            int a = MIN(m->rect.acol, m->rect.ccol), b = MAX(m->rect.acol, m->rect.ccol);
            int logical = line_cells(d, v->from), visual = v->indent - t->left;
            /* Partial selection of a tab uses the logical stops of the
             * unwrapped line, but the screen cells of this visible row. */
            for (size_t q = v->from;;) {
                int tail = q == v->to, w = b - logical, shown, left, right;
                uint32_t cp = '\t';
                size_t next = q;
                if (tail) { if (!v->last || w <= 0) break; }
                else next = cluster(d, q, v->to, logical, &w, &cp);
                if (cp == '\t' && mc_rect_span(logical, logical + w, a, b, &left, &right) &&
                    (tail || left != logical || right != logical + w)) {
                    left = MAX(0, visual + (left - logical));
                    right = MIN(p->w, visual + (right - logical));
                    if (right > left) content_fill(p, p->x + left, v->y, right - left, 1, p->selected);
                }
                if (tail) break;
                if (cp == '\t') cluster(d, q, v->to, visual - v->indent + t->left, &shown, &cp);
                else shown = w;
                visual += shown;
                logical += w;
                q = next;
            }
            x += MAX(0, m->carets[i].column - line_cells(d, at));
        }
        if (focus && x >= 0 && x < p->w) {
            uint32_t bg = i || rectangle ? C_BG : C_LINE;
            if (i || rectangle ? mc_selected(t, at) : at < t->anchor) bg = p->selected;
            if (!d->overwrite && p->cw > 0)
                screen_fill_px(p->px + x * p->cw, p->py + (v->y - p->y) * p->ch,
                               MAX(2, p->cw / 6), p->ch, p->normal);
            else {
                char glyph[8] = " ";
                size_t bytes;
                uint32_t cp = buffer_char(&d->buf, at, &bytes);
                if (bytes && cp >= 0x20 && cp != 0x7F && at < buffer_line_end(&d->buf, v->line)) glyph[base_utf8_encode(cp, glyph)] = '\0';
                content_fill(p, p->x + x, v->y, 1, 1, p->normal);
                content_text(p, p->x + x, v->y, glyph, bg, p->normal, 0);
            }
        }
    }
}
