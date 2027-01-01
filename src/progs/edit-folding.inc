/* Per-view folding, included after struct tab (which owns `folding`).
 * Geometry stays in edit.c: move_rows/draw_text consume fold_step,
 * jumps and gutter clicks use fold_action. This is
 * deliberately not document-global: split views can fold independently.
 * No backend node pointer survives a syntax edit; snapshots own their data. */
struct fold_hidden {
    size_t first, last, skipped; /* hidden lines before this span */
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
    uint64_t hidden_key;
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

enum fold_mapping { FOLD_TO_HEADER, FOLD_TO_INDEX, FOLD_TO_DOCUMENT, FOLD_AFTER, FOLD_MARKER };

/* Last fold start or hidden span at or before the requested coordinate.
 * In visible coordinates, each hidden span starts where it was skipped. */
static inline size_t fold_find(const struct edit_folding *f, size_t line, enum fold_mapping map)
{
    if (!f || !f->live) return SIZE_MAX;
    size_t lo = 0, hi = map == FOLD_MARKER ? f->count : f->nhidden;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        size_t first = map == FOLD_MARKER ? f->ranges[mid].start_line : f->hidden[mid].first;
        if (map == FOLD_TO_DOCUMENT) first -= f->hidden[mid].skipped;
        if (first <= line) lo = mid + 1; else hi = mid;
    }
    return lo && (map != FOLD_MARKER || f->ranges[lo - 1].start_line == line) ? lo - 1 : SIZE_MAX;
}

/* Collapse never leaves the caret/top inside invisible text. Do not call
 * show_cursor here: a jump-reveal hook would immediately undo the action. */
static inline void fold_hidden_rebuild(struct edit_folding *f, struct tab *t)
{
    f->nhidden = 0;
    for (size_t i = 0; i < f->count; i++) {
        if (!f->closed[i]) continue;
        const struct syntax_fold *r = &f->ranges[i];
        size_t first = r->start_line + 1, skipped = 0;
        if (f->nhidden) {
            struct fold_hidden *prev = &f->hidden[f->nhidden - 1];
            if (first <= prev->last + 1) { prev->last = MAX(prev->last, r->end_line); continue; }
            skipped = prev->skipped + (prev->last + 1 - prev->first);
        }
        f->hidden[f->nhidden++] = (struct fold_hidden){ first, r->end_line, skipped };
    }
    f->hidden_key = f->nhidden ? base_fnv1a(0, f->hidden, f->nhidden * sizeof *f->hidden) : 0;
    if (!t) return;
    size_t *fields[] = { &t->cursor, &t->anchor, &t->top };
    for (size_t k = 0; k < G_N_ELEMENTS(fields); k++) {
        size_t line = buffer_line_of(&t->doc->buf, *fields[k]), i = fold_find(f, line, FOLD_TO_HEADER);
        if (i != SIZE_MAX && line <= f->hidden[i].last) {
            *fields[k] = buffer_line_start(&t->doc->buf, f->hidden[i].first - 1);
            if (fields[k] == &t->top) t->sub = 0;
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
    struct syntax_status status = syntax_status(s);
    if (!s || status.off || status.pending) {
        if (f) f->live = 0;
        return f;
    }
    if (!f) {
        f = calloc(1, sizeof *f);
        if (!f) return NULL;
        ((struct tab *)t)->folding = f;
        f->lang = -1;
    }
    uint64_t epoch = status.epoch;
    if (f->source == s && f->lang == t->doc->lang && f->epoch == epoch && f->live) return f;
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
    if (f->source == s && f->lang == t->doc->lang) {
        size_t old = 0;
        for (size_t i = 0; i < count; i++) {
            while (old < f->count && f->ranges[old].start_byte < copy[i].start_byte) old++;
            if (old < f->count && f->ranges[old].start_byte == copy[i].start_byte &&
                f->ranges[old].end_byte == copy[i].end_byte) closed[i] = f->closed[old];
        }
    }
    free(f->ranges); free(f->closed); free(f->hidden);
    f->ranges = copy; f->closed = closed; f->hidden = hidden;
    f->count = count;
    f->source = s; f->epoch = epoch; f->lang = t->doc->lang; f->live = 1;
    fold_hidden_rebuild(f, NULL);
    return f;
}

/* A hidden line shares its header's visible index. All directions use the
 * same span lookup, including the inverse (wrapping is handled separately). */
static inline size_t fold_map_line(const struct tab *t, size_t line, enum fold_mapping map)
{
    const struct edit_folding *f = fold_sync(t);
    size_t i = fold_find(f, line, map), skipped = 0;
    if (i != SIZE_MAX) {
        const struct fold_hidden *h = &f->hidden[i];
        if (map != FOLD_TO_DOCUMENT && line <= h->last) {
            if (map == FOLD_AFTER) return h->last + 1;
            line = h->first - 1;
            skipped = h->skipped;
        } else skipped = h->skipped + (h->last + 1 - h->first);
    }
    if (map == FOLD_TO_DOCUMENT) {
        size_t last = t->doc->buf.lines - 1;
        return MIN(line, last - skipped) + skipped;
    }
    return map == FOLD_TO_INDEX ? line - skipped : line;
}

/* Forward returns buf.lines at EOF; backward stays at line zero. */
static inline size_t fold_step(const struct tab *t, size_t line, int dir)
{
    if (dir < 0) return line ? fold_map_line(t, line - 1, FOLD_TO_HEADER) : 0;
    return line < t->doc->buf.lines ? fold_map_line(t, line + 1, FOLD_AFTER) : t->doc->buf.lines;
}

/* '+' collapsed, '-' expanded, 0 no region. Wrapped continuation rows must
 * not draw a second marker for the same document line. */
static inline int fold_marker(const struct tab *t, size_t line)
{
    struct edit_folding *f = fold_sync(t);
    size_t i = fold_find(f, line, FOLD_MARKER);
    return i == SIZE_MAX ? 0 : f->closed[i] ? '+' : '-';
}

enum fold_target { FOLD_HEADER, FOLD_CARET, FOLD_TOP, FOLD_REVEAL };
enum fold_change { FOLD_TOGGLE = -1, FOLD_OPEN, FOLD_CLOSE };

static inline int fold_action(struct tab *t, enum fold_target target, size_t line,
                              enum fold_change collapse, int recursive)
{
    struct edit_folding *f = fold_sync(t);
    if (!f || !f->live) return 0;
    int reveal = target == FOLD_REVEAL;
    size_t first = target == FOLD_HEADER ? fold_find(f, line, FOLD_MARKER) : target == FOLD_CARET ?
        syntax_fold_at(f->ranges, f->count, buffer_line_of(&t->doc->buf, t->cursor)) : 0;
    if (first >= f->count) return 0;
    if (reveal) {
        size_t span = fold_find(f, line, FOLD_TO_HEADER);
        if (span == SIZE_MAX || line > f->hidden[span].last) return 0;
        collapse = FOLD_OPEN;
    } else if (collapse == FOLD_TOGGLE) collapse = !f->closed[first];
    int changed = 0;
    for (size_t i = first; i < f->count; i++) {
        const struct syntax_fold *r = &f->ranges[i];
        if (reveal) {
            if (r->start_line >= line) break;
            if (line > r->end_line) continue;
        } else if (target == FOLD_TOP) { if (!recursive && r->parent != SIZE_MAX) continue; }
        else if (i != first && (!recursive || r->depth <= f->ranges[first].depth)) break;
        changed |= f->closed[i] != collapse;
        f->closed[i] = collapse;
    }
    /* Reveal only the folds hiding the target; never snap the view. */
    fold_hidden_rebuild(f, reveal ? NULL : t);
    return changed;
}
