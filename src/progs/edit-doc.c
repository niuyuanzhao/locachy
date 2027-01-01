/*
 * edit's documents (edit-doc.h). Undo follows KTextEditor's KateUndoManager
 * (src/undo/kateundomanager.cpp, kateundo.cpp): an edit (editStart ..
 * editEnd) is a group of items; a new group joins the last one unless that
 * one is at a safe point, and only when every item of both is of one kind
 * (typing text, removing text, a line break, joining lines), so typed
 * characters are one step, and typing after Backspace or Enter starts
 * another. A safe point is set when the cursor moves other than by an edit,
 * when the document is saved, around a paste, and when undo or redo comes
 * back to the saved text. Undo puts back the cursor and selection from
 * before the group, redo those after it. A new edit drops what could be
 * redone. The document is unmodified again when undo or redo reach the
 * state it was saved in.
 */
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "edit-doc.h"

/* The low bit of a single edit denotes removal. Only one-line edits and
 * single newlines can merge with another group of the same kind. */
enum { KIND_INSERT, KIND_REMOVE, KIND_WRAP, KIND_UNWRAP, KIND_PASTE, KIND_CUT, KIND_BATCH, KIND_MIXED };

struct undo_item {
    int kind;
    size_t at, len; /* for a batch, len is the number of replacements */
    union { char *text; struct replacement *batch; };
};

static void free_group(struct undo_group *g)
{
    for (size_t i = 0; i < g->n; i++) {
        struct undo_item *it = &g->items[i];
        if (it->kind != KIND_BATCH) free(it->text);
        else {
            for (size_t j = 0; j < it->len; j++) free((char *)it->batch[j].text);
            free(it->batch);
        }
    }
    free(g->items);
    memset(g, 0, sizeof *g);
}

int doc_init(struct doc *d)
{
    *d = (struct doc){.lang = -1, .watch = -1};
    return buffer_set(&d->buf, NULL, 0, 0);
}

static void drop_redo(struct doc *d)
{
    for (size_t i = d->done; i < d->count; i++) free_group(&d->groups[i]);
    if (d->saved > (long)d->done) d->saved = -1; /* the saved state can no longer be reached */
    d->count = d->done;
}

void doc_free(struct doc *d)
{
    d->done = 0; drop_redo(d); free(d->groups);
    free_group(&d->pending);
    syntax_free(d->syntax); buffer_free(&d->buf); memset(d, 0, sizeof *d);
}

/* The text replaced, undo history cleared, syntax reset and views told. */
int doc_set_text(struct doc *d, const char *text, size_t len, enum doc_text_ownership ownership)
{
    size_t old = buffer_length(&d->buf);
    if (buffer_set(&d->buf, text, len, ownership == DOC_TEXT_TAKE) < 0) return -1;
    d->done = 0; drop_redo(d); d->saved = 0;
    free_group(&d->pending); d->open = 0;
    syntax_edit(d->syntax, NULL);
    if (d->moved) d->moved(d, 0, old, len);
    return 0;
}

int doc_modified(const struct doc *d) { return d->saved != (long)d->done; }

void doc_detect_syntax(struct doc *d)
{
    int lang = syntax_detect(d->path[0] ? d->path : NULL, &d->buf);
    if (lang == d->lang && (d->syntax || lang < 0)) return;
    syntax_free(d->syntax); d->syntax = NULL; d->syntax_why[0] = '\0'; d->lang = lang;
    if (lang >= 0) d->syntax = syntax_new(lang, d->syntax_why, sizeof d->syntax_why);
}

void doc_begin(struct doc *d, size_t cursor, size_t anchor)
{
    if (d->open) return;
    d->open = 1;
    d->pending.cursor_before = cursor; d->pending.anchor_before = anchor;
}

/* The caller reserves space before touching the document. Coalesce adjacent
 * typing and backspaces; on allocation failure the reserved slot suffices. */
static void add_item(struct undo_group *g, struct undo_item it)
{
    struct undo_item *last = g->n ? &g->items[g->n - 1] : NULL;
    int prepend = it.kind == KIND_REMOVE;
    if (last && it.kind <= KIND_REMOVE && last->kind == it.kind &&
        (prepend ? it.at + it.len == last->at : last->at + last->len == it.at) &&
        last->len <= SIZE_MAX - it.len) {
        char *text = realloc(last->text, last->len + it.len);
        if (text) {
            if (prepend) { memmove(text + it.len, text, last->len); last->at = it.at; }
            memcpy(text + (prepend ? 0 : last->len), it.text, it.len);
            last->text = text; last->len += it.len;
            free(it.text);
            return;
        }
    }
    int kind = it.kind < KIND_PASTE ? it.kind : KIND_MIXED;
    g->kind = !g->n || g->kind == kind ? kind : KIND_MIXED;
    g->items[g->n++] = it;
}

void doc_end(struct doc *d, size_t cursor, size_t anchor)
{
    if (!d->open) return;
    d->open = 0;
    struct undo_group *g = &d->pending;
    if (!g->n) { free_group(g); return; }
    g->cursor_after = cursor; g->anchor_after = anchor;
    drop_redo(d);
    struct undo_group *last = d->done ? &d->groups[d->done - 1] : NULL;
    /* If merging fails, the reserved group slot still preserves undo. */
    if (last && !last->safe && g->kind != KIND_MIXED && last->kind == g->kind &&
        base_grow(&last->items, &last->size, last->n + g->n, sizeof *last->items)) {
        for (size_t i = 0; i < g->n; i++) add_item(last, g->items[i]);
        free(g->items);
        last->cursor_after = cursor; last->anchor_after = anchor; last->safe = g->safe;
    } else d->groups[d->done++] = *g;
    d->count = d->done;
    *g = (struct undo_group){0};
}

void doc_safe_point(struct doc *d)
{
    if (d->open) d->pending.safe = 1;
    else if (d->done > 0) d->groups[d->done - 1].safe = 1;
}

/* The text changes, without undo. */
static int splice(struct doc *d, size_t at, size_t removed, const char *text, size_t len)
{
    struct syntax_edit edit = { .start = at, .old_end = at + removed, .new_end = at + len };
    if (d->syntax) {
        buffer_line_col(&d->buf, at, &edit.start_line, &edit.start_col);
        buffer_line_col(&d->buf, at + removed, &edit.old_line, &edit.old_col);
    }
    if (buffer_splice(&d->buf, at, removed, text, len) < 0) return -1;
    if (d->syntax) {
        buffer_line_col(&d->buf, at + len, &edit.new_line, &edit.new_col);
        syntax_edit(d->syntax, &edit);
    }
    if (d->moved) d->moved(d, at, removed, len);
    return 0;
}

/* r applied: each r[i].at, len and text are of the text before; after it
 * they are made those of the text after, with the replaced text in text,
 * so that the same call undoes it. */
static int raw_many(struct doc *d, struct replacement *r, size_t n, int owns_text)
{
    char **old = reallocarray(NULL, n, sizeof *old);
    if (!old) return -1;
    size_t got = 0;
    while (got < n && (old[got] = buffer_dup(&d->buf, r[got].at, r[got].len)) != NULL) got++;
    if (got < n || buffer_replace_many(&d->buf, r, n) < 0) {
        while (got > 0) free(old[--got]);
        free(old); return -1;
    }
    size_t from = 0, to = 0;
    for (size_t i = 0; i < n; i++) {
        to += r[i].at - from;
        from = r[i].at + r[i].len;
        if (owns_text) free((char *)r[i].text);
        r[i] = (struct replacement){ to, r[i].new_len, old[i], r[i].len };
        to += r[i].len;
    }
    free(old);
    syntax_edit(d->syntax, NULL);
    for (size_t i = 0; d->moved && i < n; i++) d->moved(d, r[i].at, r[i].new_len, r[i].len);
    return 0;
}

/* Reserve undo storage before touching text for either kind of edit. */
static int record_edit(struct doc *d, struct replacement *r, size_t n, int batch)
{
    int alone = !d->open, rc = -1;
    size_t before = r->at + (batch ? 0 : r->len), after = before;
    if (alone) doc_begin(d, before, before);
    struct undo_group *g = &d->pending;
    if (!base_grow(&d->groups, &d->size, d->done + 1, sizeof *d->groups) ||
        !base_grow(&g->items, &g->size, g->n + 1, sizeof *g->items)) goto done;
    if (batch) {
        struct replacement *copy = reallocarray(NULL, n, sizeof *copy);
        if (!copy) goto done;
        memcpy(copy, r, n * sizeof *copy);
        if ((rc = raw_many(d, copy, n, 0)) < 0) free(copy);
        else {
            for (size_t i = 0; i < n; i++) { r[i].at = copy[i].at; r[i].len = copy[i].len; }
            add_item(g, (struct undo_item){.kind = KIND_BATCH, .len = n, .batch = copy});
            after = r[n - 1].at + r[n - 1].len;
        }
    } else {
        size_t len = r->len ? r->len : r->new_len;
        char *text = r->len ? buffer_dup(&d->buf, r->at, len) : malloc(len);
        if (!text) goto done;
        if (!r->len) memcpy(text, r->text, len);
        int kind = (r->len != 0) + (memchr(text, '\n', len) ? (len == 1 ? KIND_WRAP : KIND_PASTE) : KIND_INSERT);
        if ((rc = splice(d, r->at, r->len, r->len ? NULL : text, r->new_len)) < 0) free(text);
        else {
            add_item(g, (struct undo_item){.kind = kind, .at = r->at, .len = len, .text = text});
            after = r->at + r->new_len;
        }
    }
done:
    if (alone) doc_end(d, after, after);
    return rc;
}

int doc_edit(struct doc *d, size_t at, const char *text, size_t len)
{
    size_t total = buffer_length(&d->buf);
    if (at > total) at = total;
    if (!text && len > total - at) len = total - at;
    struct replacement r = {at, text ? 0 : len, text, text ? len : 0};
    return len ? record_edit(d, &r, 1, 0) : 0;
}

int doc_replace_many(struct doc *d, struct replacement *r, size_t n)
{
    return n ? record_edit(d, r, n, 1) : 0;
}

/* Undo (the group before done, its items last first, the cursor from before
 * it) or redo (the group at done, the cursor from after it). Back at the
 * saved state, the document is unmodified and the next edit does not join. */
int doc_history_step(struct doc *d, enum doc_history_direction direction, size_t *cursor, size_t *anchor)
{
    int undo = direction == DOC_UNDO;
    if (d->open || d->done == (undo ? 0 : d->count)) return 0;
    struct undo_group *g = &d->groups[undo ? --d->done : d->done++];
    for (size_t i = 0; i < g->n; i++) {
        struct undo_item *it = &g->items[undo ? g->n - 1 - i : i];
        int insert = (it->kind & 1) == undo;
        int rc = it->kind == KIND_BATCH ? raw_many(d, it->batch, it->len, 1) :
                 splice(d, it->at, insert ? 0 : it->len, insert ? it->text : NULL, insert ? it->len : 0);
        if (rc < 0) {
            d->done = undo ? d->done + 1 : d->done - 1;
            /* If earlier items already changed text, this group no longer
             * describes it; never mark this partial result as saved. */
            if (i) { d->done = 0; drop_redo(d); d->saved = -1; }
            return 0;
        }
    }
    *cursor = undo ? g->cursor_before : g->cursor_after;
    *anchor = undo ? g->anchor_before : g->anchor_after;
    if ((long)d->done == d->saved) doc_safe_point(d);
    return 1;
}
