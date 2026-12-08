/* Per-view folding, included after struct tab (which owns `folding`).
 * Geometry stays in edit.c: move_rows/draw_text consume fold_next/prev,
 * jumps call fold_reveal, and a gutter click calls fold_toggle. This is
 * deliberately not document-global: split views can fold independently.
 * No backend node pointer survives a syntax edit; snapshots own their data. */
struct fold_hidden {
    size_t first, last, header;
};

struct edit_folding {
    const struct syntax *source;
    uint64_t epoch;
    int lang, live;
    struct syntax_fold *ranges;
    uint8_t *closed;
    size_t count;
    struct fold_hidden *hidden;
    size_t nhidden;
};

static inline void fold_release(struct tab *t)
{
    if (!t || !t->folding) return;
    free(t->folding->ranges);
    free(t->folding->closed);
    free(t->folding->hidden);
    free(t->folding);
    t->folding = NULL;
}

/* Collapse never leaves the caret/top inside invisible text. Do not call
 * show_cursor here: a jump-reveal hook would immediately undo the action. */
static inline void fold_hidden_rebuild(struct edit_folding *f, struct tab *t)
{
    f->nhidden = 0;
    for (size_t i = 0; i < f->count; i++) {
        if (!f->closed[i]) continue;
        const struct syntax_fold *r = &f->ranges[i];
        size_t first = r->start_line + 1;
        if (f->nhidden && first <= f->hidden[f->nhidden - 1].last + 1) {
            if (r->end_line > f->hidden[f->nhidden - 1].last)
                f->hidden[f->nhidden - 1].last = r->end_line;
        } else {
            f->hidden[f->nhidden++] = (struct fold_hidden){ first, r->end_line, r->start_line };
        }
    }
    if (!t) return;
    size_t *fields[] = { &t->cursor, &t->anchor, &t->top };
    for (size_t k = 0; k < 3; k++) {
        size_t line = buffer_line_of(&t->doc->buf, *fields[k]);
        size_t lo = 0, hi = f->live ? f->nhidden : 0;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (f->hidden[mid].first <= line) lo = mid + 1;
            else hi = mid;
        }
        if (lo && line <= f->hidden[lo - 1].last) {
            *fields[k] = buffer_line_start(&t->doc->buf, f->hidden[lo - 1].header);
            if (k == 2) t->sub = 0;
        }
    }
    t->goal = -1;
}

/* const callers are geometry queries; the cache is logically mutable. A
 * dirty tree temporarily exposes all lines, never stale hidden endpoints.
 * Keep only the owned snapshot while parsing so unchanged regions can keep
 * their states when the completed tree arrives. */
static inline struct edit_folding *fold_sync(const struct tab *t)
{
    if (!t || !t->doc) return NULL;
    struct edit_folding *f = t->folding;
    struct syntax *s = t->doc->syntax;
    if (!s || syntax_off(s)) {
        if (f) f->live = 0;
        return f;
    }
    if (!f) {
        f = calloc(1, sizeof *f);
        if (!f) return NULL;
        ((struct tab *)t)->folding = f;
        f->lang = -1;
    }
    if (syntax_pending(s)) {
        f->live = 0;
        return f;
    }
    uint64_t epoch = syntax_epoch(s);
    if (f->source == s && f->lang == syntax_lang(s) && f->epoch == epoch && f->live) return f;
    const struct syntax_fold *ranges = NULL;
    size_t count = syntax_folds(s, &t->doc->buf, &ranges);
    struct syntax_fold *copy = count ? malloc(count * sizeof *copy) : NULL;
    uint8_t *closed = count ? calloc(count, sizeof *closed) : NULL;
    struct fold_hidden *hidden = count ? malloc(count * sizeof *hidden) : NULL;
    if (count && (!copy || !closed || !hidden)) {
        free(copy); free(closed); free(hidden);
        f->live = 0;
        return f;
    }
    if (count) memcpy(copy, ranges, count * sizeof *copy);
    if (f->source == s && f->lang == syntax_lang(s)) {
        size_t old = 0;
        for (size_t i = 0; i < count; i++) {
            while (old < f->count && f->ranges[old].start_byte < copy[i].start_byte) old++;
            if (old < f->count && f->ranges[old].start_byte == copy[i].start_byte &&
                f->ranges[old].end_byte == copy[i].end_byte) closed[i] = f->closed[old];
        }
    }
    free(f->ranges); free(f->closed); free(f->hidden);
    f->ranges = copy; f->closed = closed; f->hidden = hidden;
    f->count = count; f->nhidden = 0;
    f->source = s; f->epoch = epoch; f->lang = syntax_lang(s); f->live = 1;
    fold_hidden_rebuild(f, NULL);
    return f;
}

/* Binary search: by_start=0 finds the hidden span covering line; by_start=1
 * finds the fold range starting on line. Returns SIZE_MAX when absent. */
static inline size_t fold_find(const struct edit_folding *f, size_t line, int by_start)
{
    if (!f || !f->live) return SIZE_MAX;
    size_t lo = 0, hi = by_start ? f->count : f->nhidden;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (by_start ? f->ranges[mid].start_line < line : f->hidden[mid].first <= line) lo = mid + 1;
        else hi = mid;
    }
    if (by_start) return lo < f->count && f->ranges[lo].start_line == line ? lo : SIZE_MAX;
    return lo && line <= f->hidden[lo - 1].last ? lo - 1 : SIZE_MAX;
}

/* A hidden input maps to its VISIBLE containing header, not its child.
 * fold_next returns buf.lines at EOF; fold_prev stays at line zero. */
static inline size_t fold_line(const struct tab *t, size_t line)
{
    struct edit_folding *f = fold_sync(t);
    size_t i = fold_find(f, line, 0);
    return i != SIZE_MAX ? f->hidden[i].header : line;
}

static inline size_t fold_next(const struct tab *t, size_t line)
{
    size_t total = t->doc->buf.lines;
    if (line >= total) return total;
    struct edit_folding *f = fold_sync(t);
    size_t i = fold_find(f, line + 1, 0);
    return i != SIZE_MAX ? (f->hidden[i].last + 1 < total ? f->hidden[i].last + 1 : total) : line + 1;
}

static inline size_t fold_prev(const struct tab *t, size_t line)
{
    return line ? fold_line(t, line - 1) : 0;
}

/* Bidirectional DOCUMENT line <-> visible logical-line index, used by
 * scrollbar/overview consumers; wrapping remains move_rows' responsibility.
 * A hidden document line shares the visible index of its fold header. */
static inline size_t fold_visible_index(const struct tab *t, size_t line)
{
    struct edit_folding *f = fold_sync(t);
    size_t index = fold_line(t, line);
    if (f && f->live) {
        for (size_t i = 0; i < f->nhidden && f->hidden[i].last < line; i++)
            index -= f->hidden[i].last - f->hidden[i].first + 1;
    }
    return index;
}

static inline size_t fold_document_line(const struct tab *t, size_t index)
{
    struct edit_folding *f = fold_sync(t);
    size_t line = index;
    if (f && f->live) {
        for (size_t i = 0; i < f->nhidden && line >= f->hidden[i].first; i++)
            line += f->hidden[i].last - f->hidden[i].first + 1;
    }
    return line < t->doc->buf.lines ? line : t->doc->buf.lines - 1;
}

/* '+' collapsed, '-' expanded, 0 no region. Wrapped continuation rows must
 * not draw a second marker for the same document line. */
static inline int fold_marker(const struct tab *t, size_t line)
{
    struct edit_folding *f = fold_sync(t);
    size_t i = fold_find(f, line, 1);
    return i == SIZE_MAX ? 0 : f->closed[i] ? '+' : '-';
}

static inline int fold_apply(struct tab *t, size_t index, int collapse, int recursive, int all)
{
    struct edit_folding *f = fold_sync(t);
    if (!f || !f->live) return 0;
    int changed = 0;
    if (all) {
        for (size_t i = 0; i < f->count; i++) {
            if (recursive || f->ranges[i].parent == SIZE_MAX) {
                changed |= f->closed[i] != !!collapse;
                f->closed[i] = !!collapse;
            }
        }
    } else {
        if (index >= f->count) return 0;
        if (collapse < 0) collapse = !f->closed[index];
        changed = f->closed[index] != !!collapse;
        f->closed[index] = !!collapse;
        for (size_t i = index + 1; recursive && i < f->count && f->ranges[i].depth > f->ranges[index].depth; i++) {
            changed |= f->closed[i] != !!collapse;
            f->closed[i] = !!collapse;
        }
    }
    fold_hidden_rebuild(f, t);
    return changed;
}

static inline int fold_toggle(struct tab *t, size_t line, int recursive)
{
    return fold_apply(t, fold_find(fold_sync(t), line, 1), -1, recursive, 0);
}

static inline int fold_current(struct tab *t, int collapse, int recursive)
{
    struct edit_folding *f = fold_sync(t);
    size_t i = f && f->live ? syntax_fold_at(f->ranges, f->count, buffer_line_of(&t->doc->buf, t->cursor)) : SIZE_MAX;
    return fold_apply(t, i, collapse, recursive, 0);
}

static inline int fold_top_level(struct tab *t, int collapse, int recursive)
{
    return fold_apply(t, 0, collapse, recursive, 1);
}

/* Search/goto/direct cursor positioning reveals exactly the ancestors
 * hiding the target, leaving unrelated and visible-header child folds alone. */
static inline int fold_reveal(struct tab *t, size_t line)
{
    struct edit_folding *f = fold_sync(t);
    if (!f || !f->live) return 0;
    int changed = 0;
    for (size_t i = 0; i < f->count; i++) {
        if (f->closed[i] && f->ranges[i].start_line < line && line <= f->ranges[i].end_line) {
            f->closed[i] = 0;
            changed = 1;
        }
    }
    if (changed) fold_hidden_rebuild(f, NULL);
    return changed;
}
