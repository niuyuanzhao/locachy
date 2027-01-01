/* MuPDF PDF editing backend, independent of the renderer.
 * All fallible calls throw MuPDF exceptions. Arrays/strings are owned by the
 * caller and released by the matching drop call (using the same fz_context).
 * Page numbers are zero-based; geometry is MuPDF unscaled page/document space,
 * not PDF bottom-up coordinates and not screen pixels. No GLib/JSON dependency.
 *
 * Attach only after authentication. The session keeps the document, borrows ctx,
 * enables the PDF journal and standard MuPDF JavaScript form validation, and
 * must be its sole editor. Serialize calls with rendering on that context.
 * Drop/reload cached renderer pages after edits/undo/redo (revision changes).
 * The caller remains responsible for opening files as VIEW_USER and for sandboxing
 * document actions; no application/document event callback is installed here.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "view-proto.h"
#include "file-io.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct view_pdf view_pdf;
typedef struct { int page, object, generation; } view_pdf_id;

/* Only fields selected in mask are used on update. Creation always uses rect,
 * contents/author, color/opacity/width/flags and type-specific geometry. Use
 * view_pdf_default_annotation() for defaults. FreeText = Okular typewriter;
 * Text = popup note, Square/Circle = rectangle/ellipse, Squiggly = squiggle.
 * Stamps use standard PDF icon names. */
enum {
    VIEW_PDF_FLAGS = 1u << 6, VIEW_PDF_GEOMETRY = 1u << 7, VIEW_PDF_TEXT_STYLE = 1u << 8,
    VIEW_SET_ALL = VIEW_SET_CONTENTS | VIEW_SET_AUTHOR | VIEW_SET_COLOR | VIEW_SET_OPACITY | VIEW_SET_WIDTH | VIEW_SET_ICON,
    VIEW_PDF_ALL = VIEW_SET_ALL | VIEW_PDF_FLAGS | VIEW_PDF_GEOMETRY | VIEW_PDF_TEXT_STYLE
};
typedef struct {
    enum pdf_annot_type type;
    fz_rect rect;
    const char *contents, *author, *icon;
    int flags, color_n;
    float color[4], opacity, width;
    int quad_count;
    const fz_quad *quads;
    int vertex_count;
    const fz_point *vertices;
    int stroke_count, point_count;
    const int *stroke_sizes;
    const fz_point *points;
    fz_point line[2];
    const char *font; /* Standard MuPDF PDF font name, default Helv. */
    float font_size;
} view_pdf_annotation_spec;

/* The standard libmupdf package has no signature verifier (no PKCS7
 * implementation): nothing is verified. A signed field's digest and
 * certificate are UNAVAILABLE, never OKAY; an unsigned one's are
 * PDF_SIGNATURE_ERROR_NOT_SIGNED. Name/reason/location/date are PDF metadata,
 * NOT authenticated signer identity. */
#define VIEW_PDF_SIGNATURE_UNAVAILABLE (-1)
#define VIEW_PDF_SIGNATURE_FAILED (-2)
typedef struct view_pdf_signature {
    struct view_pdf_signature *same; /* internal: repeated references to one widget */
    view_pdf_id id; /* page == -1 for non-visible signature fields. */
    char *field, *name, *reason, *location, *date, *error;
    int signed_value, digest_status, certificate_status;
    int document_modified; /* Session has unsaved edits. */
    /* MuPDF pdf_validate_signature result, NOT cryptographic verification:
     * 0 = no disallowed PDF changes found, -1 = disallowed unsaved change,
     * >0 = invalidated this many saved revisions ago, -2 = unavailable. */
    int change_status;
} view_pdf_signature;
typedef struct { view_pdf_signature *items; int count, more; } view_pdf_signatures;

typedef struct {
    int dirty, can_undo, can_redo, position;
    int javascript, can_annotate, can_fill_forms, has_xfa;
    uint64_t revision;
} view_pdf_status;

enum view_pdf_edit_kind {
    VIEW_PDF_EDIT_CREATE, VIEW_PDF_EDIT_UPDATE, VIEW_PDF_EDIT_TRANSFORM,
    VIEW_PDF_EDIT_DELETE, VIEW_PDF_EDIT_FORM, VIEW_PDF_EDIT_UNDO, VIEW_PDF_EDIT_REDO
};
union view_pdf_edit_args {
    struct { const view_pdf_annotation_spec *spec; unsigned mask; };
    fz_rect target;
    struct { const char *const *values; int count; };
};

struct view_pdf {
    fz_context *ctx;
    pdf_document *doc;
    uint64_t revision;
    uint64_t written_revision;
    int clean_position, initial_dirty, signature_changes, wrote_snapshot;
};

static void view_pdf_drop(view_pdf *p) { if (p) { fz_context *ctx = p->ctx; pdf_drop_document(ctx, p->doc); fz_free(ctx, p); } }

static view_pdf *view_pdf_attach(fz_context *ctx, fz_document *document)
{
    pdf_document *doc = pdf_specifics(ctx, document);
    view_pdf *p = NULL;
    if (!doc) return NULL;
    fz_var(p);
    fz_try(ctx) {
        p = fz_malloc_struct(ctx, view_pdf);
        p->ctx = ctx;
        p->doc = pdf_keep_document(ctx, doc);
        p->initial_dirty = p->signature_changes = pdf_has_unsaved_changes(ctx, doc);
        pdf_enable_js(ctx, doc);
        pdf_enable_journal(ctx, doc);
        int steps;
        p->clean_position = pdf_undoredo_state(ctx, doc, &steps);
    }
    fz_catch(ctx) { view_pdf_drop(p); fz_rethrow(ctx); }
    return p;
}
static view_pdf_status view_pdf_get_status(view_pdf *p)
{
    view_pdf_status s = {0};
    fz_context *ctx = p->ctx;
    int steps;
    s.position = pdf_undoredo_state(ctx, p->doc, &steps);
    s.dirty = p->initial_dirty || s.position != p->clean_position;
    s.can_undo = pdf_can_undo(ctx, p->doc); s.can_redo = pdf_can_redo(ctx, p->doc);
    s.javascript = pdf_js_supported(ctx, p->doc);
    s.can_annotate = pdf_has_permission(ctx, p->doc, FZ_PERMISSION_ANNOTATE);
    s.can_fill_forms = pdf_has_permission(ctx, p->doc, FZ_PERMISSION_FORM);
    s.has_xfa = !!pdf_dict_getp(ctx, pdf_trailer(ctx, p->doc), "Root/AcroForm/XFA");
    s.revision = p->revision;
    return s;
}
static const enum pdf_annot_type annotation_types[VIEW_ANNOT_OTHER] = {
    [VIEW_ANNOT_TEXT] = PDF_ANNOT_TEXT, [VIEW_ANNOT_FREE_TEXT] = PDF_ANNOT_FREE_TEXT,
    [VIEW_ANNOT_LINE] = PDF_ANNOT_LINE, [VIEW_ANNOT_SQUARE] = PDF_ANNOT_SQUARE,
    [VIEW_ANNOT_CIRCLE] = PDF_ANNOT_CIRCLE, [VIEW_ANNOT_POLYGON] = PDF_ANNOT_POLYGON,
    [VIEW_ANNOT_POLY_LINE] = PDF_ANNOT_POLY_LINE, [VIEW_ANNOT_HIGHLIGHT] = PDF_ANNOT_HIGHLIGHT,
    [VIEW_ANNOT_UNDERLINE] = PDF_ANNOT_UNDERLINE, [VIEW_ANNOT_SQUIGGLY] = PDF_ANNOT_SQUIGGLY,
    [VIEW_ANNOT_STRIKE_OUT] = PDF_ANNOT_STRIKE_OUT, [VIEW_ANNOT_STAMP] = PDF_ANNOT_STAMP,
    [VIEW_ANNOT_INK] = PDF_ANNOT_INK,
};
/* Keep the lookup loop outside callers' MuPDF exception frames. */
__attribute__((noinline))
static int view_pdf_annotation_wire(enum pdf_annot_type type)
{
    for (int i = 0; i < VIEW_ANNOT_OTHER; i++) if (annotation_types[i] == type) return i;
    return VIEW_ANNOT_OTHER;
}
static view_pdf_annotation_spec view_pdf_default_annotation(enum pdf_annot_type type, fz_rect rect)
{
    view_pdf_annotation_spec s = {0};
    s.type = type; s.rect = rect; s.color_n = 3;
    s.color[0] = s.color[1] = 1; s.opacity = 1;
    s.width = type == PDF_ANNOT_FREE_TEXT ? 0 : 1;
    s.flags = PDF_ANNOT_IS_PRINT; s.font = "Helv"; s.font_size = 12;
    s.icon = type == PDF_ANNOT_STAMP ? "Draft" : "Note";
    s.line[0] = fz_make_point(rect.x0, rect.y0); s.line[1] = fz_make_point(rect.x1, rect.y1);
    return s;
}

static void require_annotation_rect(fz_context *ctx, fz_rect r, const char *error)
{
    if (!isfinite(r.x0) || !isfinite(r.y0) || !isfinite(r.x1) || !isfinite(r.y1) || r.x1 <= r.x0 || r.y1 <= r.y0)
        fz_throw(ctx, FZ_ERROR_ARGUMENT, "%s", error);
}
static void validate_spec(fz_context *ctx, unsigned mask, const view_pdf_annotation_spec *s)
{
    if (!s || mask & ~VIEW_PDF_ALL) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid annotation update");
    if (mask & (VIEW_SET_COLOR | VIEW_PDF_TEXT_STYLE)) {
        if (s->color_n != 0 && s->color_n != 1 && s->color_n != 3 && s->color_n != 4) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid color components");
        for (int i = 0; i < s->color_n; ++i)
            if (!isfinite(s->color[i]) || s->color[i] < 0 || s->color[i] > 1) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid annotation color");
    }
    if ((mask & VIEW_SET_OPACITY) && (!isfinite(s->opacity) || s->opacity < 0 || s->opacity > 1)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid opacity");
    if ((mask & VIEW_SET_WIDTH) && (!isfinite(s->width) || s->width < 0 || s->width > 100)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid border width");
    if ((mask & VIEW_PDF_TEXT_STYLE) && (!isfinite(s->font_size) || s->font_size <= 0)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid font size");
    if (!(mask & VIEW_PDF_GEOMETRY)) return;
    require_annotation_rect(ctx, s->rect, "invalid annotation rectangle");
    if (s->quad_count < 0 || (s->quad_count && !s->quads) || s->vertex_count < 0 || (s->vertex_count && !s->vertices) ||
        s->stroke_count < 0 || s->point_count < 0 || (s->stroke_count && !s->stroke_sizes) || (s->point_count && !s->points))
        fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid annotation geometry arrays");
    for (int i = 0; i < s->quad_count; ++i) {
        fz_quad q = s->quads[i];
        const fz_point corners[] = { q.ul, q.ur, q.ll, q.lr };
        for (int j = 0; j < 4; ++j)
            if (!isfinite(corners[j].x) || !isfinite(corners[j].y)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "non-finite annotation point");
    }
    int total = 0;
    for (int i = 0; i < s->stroke_count; ++i) {
        if (s->stroke_sizes[i] < 1 || s->stroke_sizes[i] > INT_MAX - total) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid ink stroke");
        total += s->stroke_sizes[i];
    }
    if (total != s->point_count) fz_throw(ctx, FZ_ERROR_ARGUMENT, "ink point count mismatch");
    const struct { const fz_point *points; int count; } paths[] = {
        { s->vertices, s->vertex_count }, { s->points, s->point_count }, { s->line, 2 }
    };
    for (size_t i = 0; i < sizeof paths / sizeof *paths; ++i)
        for (int j = 0; j < paths[i].count; ++j) {
            fz_point pt = paths[i].points[j];
            if (!isfinite(pt.x) || !isfinite(pt.y)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "non-finite annotation point");
        }
}
static void apply_spec(fz_context *ctx, pdf_annot *a, unsigned mask, const view_pdf_annotation_spec *s,
                       enum view_pdf_edit_kind kind, void **geometry, int **sizes)
{
    int creating = kind == VIEW_PDF_EDIT_CREATE, transform = kind == VIEW_PDF_EDIT_TRANSFORM;
    if (mask & VIEW_SET_CONTENTS) pdf_set_annot_contents(ctx, a, s->contents ? s->contents : "");
    if (mask & VIEW_SET_AUTHOR) {
        if (pdf_annot_has_author(ctx, a)) pdf_set_annot_author(ctx, a, s->author ? s->author : "");
        else if (!creating) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation has no author property");
    }
    if (mask & VIEW_SET_COLOR) pdf_set_annot_color(ctx, a, s->color_n, s->color);
    if (mask & VIEW_SET_OPACITY) pdf_set_annot_opacity(ctx, a, s->opacity);
    if (mask & VIEW_PDF_FLAGS) pdf_set_annot_flags(ctx, a, s->flags);
    if (mask & VIEW_SET_WIDTH) {
        if (pdf_annot_has_border(ctx, a)) pdf_set_annot_border_width(ctx, a, s->width);
        else if (!creating) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation has no border property");
    }
    if (mask & VIEW_SET_ICON) {
        if (pdf_annot_has_icon_name(ctx, a)) pdf_set_annot_icon_name(ctx, a, s->icon ? s->icon : "");
        else if (!creating) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation has no icon property");
    }
    if (mask & VIEW_PDF_TEXT_STYLE) {
        if (pdf_annot_has_default_appearance(ctx, a))
            pdf_set_annot_default_appearance(ctx, a, s->font ? s->font : "Helv", s->font_size, s->color_n, s->color);
        else if (!creating) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation has no text style");
    }
    if (!(mask & VIEW_PDF_GEOMETRY)) return;
    fz_matrix m = fz_identity;
    if (transform) {
        fz_rect rect = pdf_annot_has_rect(ctx, a) ? pdf_annot_rect(ctx, a) : pdf_bound_annot(ctx, a);
        require_annotation_rect(ctx, rect, "cannot transform degenerate annotation");
        float sx = (s->rect.x1 - s->rect.x0) / (rect.x1 - rect.x0);
        float sy = (s->rect.y1 - s->rect.y0) / (rect.y1 - rect.y0);
        m = (fz_matrix){ sx, 0, 0, sy, s->rect.x0 - rect.x0 * sx, s->rect.y0 - rect.y0 * sy };
    }
    /* A transform supplies new points to the same subtype setters and
     * minimum-count checks as a create or geometry update. */
    if (pdf_annot_has_quad_points(ctx, a)) {
        int n = transform ? pdf_annot_quad_point_count(ctx, a) : s->quad_count;
        if (n < 1) fz_throw(ctx, FZ_ERROR_ARGUMENT, "markup requires text quads");
        const fz_quad *quads = s->quads;
        if (transform) {
            fz_quad *q = *geometry = fz_calloc(ctx, n, sizeof *q);
            for (int i = 0; i < n; i++) q[i] = fz_transform_quad(pdf_annot_quad_point(ctx, a, i), m);
            quads = q;
        }
        pdf_set_annot_quad_points(ctx, a, n, quads);
    } else if (pdf_annot_has_ink_list(ctx, a) || pdf_annot_has_vertices(ctx, a)) {
        int ink = pdf_annot_has_ink_list(ctx, a);
        int n = ink ? s->stroke_count : s->vertex_count;
        const int *counts = s->stroke_sizes;
        const fz_point *points = ink ? s->points : s->vertices;
        if (transform) n = ink ? pdf_annot_ink_list_count(ctx, a) : pdf_annot_vertex_count(ctx, a);
        if (ink && n < 1) fz_throw(ctx, FZ_ERROR_ARGUMENT, "ink requires strokes");
        if (!ink && n < (pdf_annot_type(ctx, a) == PDF_ANNOT_POLYGON ? 3 : 2)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "polygon/polyline requires vertices");
        if (transform) {
            int total = n;
            if (ink) {
                int *counts_in = *sizes = fz_calloc(ctx, n, sizeof *counts_in);
                total = 0; counts = counts_in;
                for (int i = 0; i < n; i++) {
                    int count = pdf_annot_ink_list_stroke_count(ctx, a, i);
                    if (count < 0 || count > INT_MAX - total) fz_throw(ctx, FZ_ERROR_LIMIT, "invalid ink point count");
                    counts_in[i] = count; total += count;
                }
            }
            fz_point *v = *geometry = fz_calloc(ctx, total, sizeof *v);
            for (int i = 0, k = 0; i < n; i++)
                for (int j = 0, count = ink ? counts[i] : 1; j < count; j++)
                    v[k++] = fz_transform_point(ink ? pdf_annot_ink_list_stroke_vertex(ctx, a, i, j) : pdf_annot_vertex(ctx, a, i), m);
            points = v;
        }
        if (ink) pdf_set_annot_ink_list(ctx, a, n, counts, points);
        else pdf_set_annot_vertices(ctx, a, n, points);
    } else if (pdf_annot_has_line(ctx, a)) {
        fz_point from = s->line[0], to = s->line[1];
        if (transform) {
            pdf_annot_line(ctx, a, &from, &to);
            from = fz_transform_point(from, m); to = fz_transform_point(to, m);
        }
        pdf_set_annot_line(ctx, a, from, to);
    } else if (pdf_annot_has_rect(ctx, a)) pdf_set_annot_rect(ctx, a, s->rect);
    else fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation geometry is not editable");
}
static view_pdf_id view_pdf_edit(view_pdf *p, enum view_pdf_edit_kind kind, view_pdf_id id, union view_pdf_edit_args args)
{
    static const char *const titles[] = { "Create annotation", "Edit annotation", "Move/resize annotation",
                                         "Delete annotation", "Fill form field" };
    fz_context *ctx = p->ctx;
    pdf_page *page = NULL; pdf_annot *a = NULL;
    void *geometry = NULL; int *sizes = NULL;
    if (kind == VIEW_PDF_EDIT_UNDO || kind == VIEW_PDF_EDIT_REDO) {
        int redo = kind == VIEW_PDF_EDIT_REDO;
        if (!(redo ? pdf_can_redo(ctx, p->doc) : pdf_can_undo(ctx, p->doc)))
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "There is nothing to %s", redo ? "redo" : "undo");
        if (redo) pdf_redo(ctx, p->doc);
        else pdf_undo(ctx, p->doc);
        p->signature_changes = 1;
        ++p->revision;
        return id;
    }
    if ((unsigned)kind >= sizeof titles / sizeof *titles) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid edit operation");
    int steps, begun = 0, before = pdf_undoredo_state(ctx, p->doc, &steps);
    fz_var(page); fz_var(a); fz_var(geometry); fz_var(sizes); fz_var(begun); fz_var(id);
    int creating = kind == VIEW_PDF_EDIT_CREATE, form = kind == VIEW_PDF_EDIT_FORM;
    if (creating) {
        validate_spec(ctx, VIEW_PDF_ALL, args.spec);
        if (view_pdf_annotation_wire(args.spec->type) == VIEW_ANNOT_OTHER) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation creation type unsupported");
    } else if (kind == VIEW_PDF_EDIT_UPDATE) {
        validate_spec(ctx, args.mask, args.spec);
    } else if (kind == VIEW_PDF_EDIT_TRANSFORM) {
        require_annotation_rect(ctx, args.target, "invalid target rectangle");
    } else if (form) {
        if (args.count < 0 || (args.count && !args.values)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid widget values");
        for (int i = 0; i < args.count; ++i) if (!args.values[i]) fz_throw(ctx, FZ_ERROR_ARGUMENT, "NULL widget value");
    }
    if (!pdf_has_permission(ctx, p->doc, form ? FZ_PERMISSION_FORM : FZ_PERMISSION_ANNOTATE))
        fz_throw(ctx, FZ_ERROR_ARGUMENT, "%s", form ? "PDF forbids filling forms" : "PDF forbids annotation editing");
    fz_try(ctx) {
        page = pdf_load_page(ctx, p->doc, id.page);
        if (!creating) {
            for (pdf_annot *it = form ? pdf_first_widget(ctx, page) : pdf_first_annot(ctx, page); it && !a;
                 it = form ? pdf_next_widget(ctx, it) : pdf_next_annot(ctx, it)) {
                pdf_obj *obj = pdf_annot_obj(ctx, it);
                if (pdf_to_num(ctx, obj) == id.object && pdf_to_gen(ctx, obj) == id.generation) a = it;
            }
            if (!a) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation/widget no longer exists on this page");
        }
        pdf_obj *field = form ? pdf_annot_obj(ctx, a) : NULL;
        enum pdf_widget_type type = form ? pdf_widget_type(ctx, a) : 0;
        int choice = type == PDF_WIDGET_TYPE_COMBOBOX || type == PDF_WIDGET_TYPE_LISTBOX;
        int flags = 0;
        if (form) {
            const char *const *values = args.values;
            int count = args.count, field_flags = pdf_field_flags(ctx, field);
            if (pdf_widget_is_readonly(ctx, a)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "widget is read-only");
            if (!choice && type != PDF_WIDGET_TYPE_TEXT && type != PDF_WIDGET_TYPE_CHECKBOX && type != PDF_WIDGET_TYPE_RADIOBUTTON)
                fz_throw(ctx, FZ_ERROR_ARGUMENT, "widget type is not value-editable");
            if (!pdf_choice_widget_is_multiselect(ctx, a) && count != 1) fz_throw(ctx, FZ_ERROR_ARGUMENT, "widget requires one value");
            if (choice) {
                int nopt = pdf_choice_field_option_count(ctx, field);
                for (int i = 0; i < count; ++i) {
                    if (type != PDF_WIDGET_TYPE_COMBOBOX || !(field_flags & PDF_CH_FIELD_IS_EDIT)) {
                        int k = 0;
                        while (k < nopt && strcmp(values[i], pdf_choice_field_option(ctx, field, 1, k))) ++k;
                        if (k >= nopt) fz_throw(ctx, FZ_ERROR_ARGUMENT, "choice export value is not an option");
                    }
                    for (int j = 0; j < i; ++j) if (!strcmp(values[j], values[i])) fz_throw(ctx, FZ_ERROR_ARGUMENT, "duplicate selected option");
                }
                if (count != 1) {
                    pdf_obj *aa = pdf_dict_get_inheritable(ctx, field, PDF_NAME(AA));
                    if (pdf_dict_get(ctx, aa, PDF_NAME(K)) || pdf_dict_get(ctx, aa, PDF_NAME(V)))
                        fz_throw(ctx, FZ_ERROR_ARGUMENT, "MuPDF cannot validate array-valued choice events");
                }
            } else if (type == PDF_WIDGET_TYPE_TEXT) {
                int max = pdf_text_widget_max_len(ctx, a);
                if (max && fz_utflen(values[0]) > max) fz_throw(ctx, FZ_ERROR_ARGUMENT, "text exceeds widget MaxLen");
            } else {
                const char *on = pdf_to_name(ctx, pdf_button_field_on_state(ctx, field));
                if (strcmp(values[0], "Off") && strcmp(values[0], on)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid button export value");
                if (type == PDF_WIDGET_TYPE_RADIOBUTTON && !strcmp(values[0], "Off") && (field_flags & PDF_BTN_FIELD_IS_NO_TOGGLE_TO_OFF))
                    fz_throw(ctx, FZ_ERROR_ARGUMENT, "radio disallows toggle to Off");
            }
        } else if (!creating) {
            flags = pdf_annot_flags(ctx, a);
            if (flags & (PDF_ANNOT_IS_READ_ONLY | PDF_ANNOT_IS_LOCKED)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation is locked/read-only");
            if (view_pdf_annotation_wire(pdf_annot_type(ctx, a)) == VIEW_ANNOT_OTHER) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation editing type unsupported");
        }
        pdf_begin_operation(ctx, p->doc, titles[kind]); begun = 1;
        switch (kind) {
        default: fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid edit operation"); break;
        case VIEW_PDF_EDIT_CREATE:
        case VIEW_PDF_EDIT_UPDATE:
            if (creating) a = pdf_create_annot(ctx, page, args.spec->type);
            else if ((args.mask & VIEW_SET_CONTENTS) && (flags & PDF_ANNOT_IS_LOCKED_CONTENTS)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "annotation contents are locked");
            apply_spec(ctx, a, creating ? VIEW_PDF_ALL : args.mask, args.spec, kind, &geometry, &sizes);
            if (creating) {
                pdf_obj *obj = pdf_annot_obj(ctx, a);
                id.object = pdf_to_num(ctx, obj); id.generation = pdf_to_gen(ctx, obj);
                char name[64]; snprintf(name, sizeof(name), "locachy-%d-%llu", id.object, (unsigned long long)p->revision);
                pdf_set_annot_name(ctx, a, name);
            }
            break;
        case VIEW_PDF_EDIT_TRANSFORM:
            apply_spec(ctx, a, VIEW_PDF_GEOMETRY, &(view_pdf_annotation_spec){ .rect = args.target }, kind, &geometry, &sizes);
            break;
        case VIEW_PDF_EDIT_DELETE:
            pdf_delete_annot(ctx, page, a);
            break;
        case VIEW_PDF_EDIT_FORM: {
            const char *const *values = args.values;
            int count = args.count, accepted = 1;
            pdf_annot_event_focus(ctx, a);
            if (type == PDF_WIDGET_TYPE_TEXT) accepted = pdf_set_text_field_value(ctx, a, values[0]);
            else if (choice) {
                if (count == 1) accepted = pdf_set_choice_field_value(ctx, a, values[0]);
                else pdf_choice_widget_set_value(ctx, a, count, (const char **)values);
            } else if (strcmp(pdf_dict_get_name(ctx, field, PDF_NAME(AS)), values[0])) {
                pdf_annot_event_down(ctx, a);
                accepted = pdf_toggle_widget(ctx, a);
                pdf_annot_event_up(ctx, a);
            }
            if (!accepted) fz_throw(ctx, FZ_ERROR_ARGUMENT, "widget event validation rejected the value");
            pdf_annot_event_blur(ctx, a);
            pdf_calculate_form(ctx, p->doc);
            break;
        }
        }
        pdf_update_page(ctx, page);
        if (form) pdf_update_open_pages(ctx, p->doc);
        pdf_end_operation(ctx, p->doc); begun = 0;
        if (pdf_undoredo_state(ctx, p->doc, &steps) != before) {
            p->signature_changes = 1;
            if (before < p->clean_position) p->clean_position = -1;
        }
        ++p->revision;
    }
    fz_always(ctx) {
        fz_free(ctx, geometry); fz_free(ctx, sizes);
        if (begun) pdf_abandon_operation(ctx, p->doc);
        if (creating) pdf_drop_annot(ctx, a);
        fz_drop_page(ctx, (fz_page *)page);
    }
    fz_catch(ctx) { fz_rethrow(ctx); }
    return id;
}
static void view_pdf_drop_signatures(fz_context *ctx, view_pdf_signatures *list)
{
    for (int i = 0; i < list->count; ++i) {
        view_pdf_signature *s = &list->items[i];
        fz_free(ctx, s->field); fz_free(ctx, s->name); fz_free(ctx, s->reason); fz_free(ctx, s->location);
        fz_free(ctx, s->date); fz_free(ctx, s->error);
    }
    fz_free(ctx, list->items); *list = (view_pdf_signatures){0};
}
struct sig_walk {
    view_pdf *p;
    view_pdf_signatures *list;
    int count, signed_count, nodes, depth, cap, dirty;
    uint64_t history_left;
};

static char *signature_text(fz_context *ctx, const char *text, size_t size)
{
    if (!text) text = "";
    size_t n = strnlen(text, size - 1);
    while (n && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
    char *copy = fz_malloc(ctx, n + 1);
    memcpy(copy, text, n); copy[n] = 0;
    return copy;
}

static void signature_field(fz_context *ctx, pdf_obj *o, void *arg, pdf_obj **inherited)
{
    (void)inherited;
    struct sig_walk *w = arg;
    if (++w->nodes > 100000 || ++w->depth > 64) fz_throw(ctx, FZ_ERROR_LIMIT, "PDF form tree exceeds the signature scan limit");
    if (pdf_array_len(ctx, pdf_dict_get(ctx, o, PDF_NAME(Kids))) ||
        !pdf_name_eq(ctx, pdf_dict_get_inheritable(ctx, o, PDF_NAME(FT)), PDF_NAME(Sig))) return;
    ++w->count;
    int is_signed = pdf_signature_is_signed(ctx, w->p->doc, o);
    w->signed_count += !!is_signed;
    if (!w->list) return;
    int n = w->list->count;
    if (n == VIEW_PDF_ITEMS) { w->list->more = 1; return; }
    if (n == w->cap) {
        int cap = n ? n * 2 : 16;
        w->list->items = fz_realloc_array(ctx, w->list->items, cap, view_pdf_signature);
        w->cap = cap;
    }
    view_pdf_signature *s = &w->list->items[n];
    *s = (view_pdf_signature){ .id = { -1, pdf_to_num(ctx, o), pdf_to_gen(ctx, o) }, .signed_value = is_signed,
        .document_modified = w->dirty, .change_status = VIEW_PDF_SIGNATURE_FAILED };
    ++w->list->count;
    /* MuPDF already caps concatenated field names at 16 KiB. Bound the raw
     * strings too, before converting PDF text strings to UTF-8. */
    int parents = 0;
    for (pdf_obj *node = o; node; node = pdf_dict_get(ctx, node, PDF_NAME(Parent))) {
        if (++parents > 64 || pdf_to_str_len(ctx, pdf_dict_get(ctx, node, PDF_NAME(T))) > (16 << 10))
            fz_throw(ctx, FZ_ERROR_LIMIT, "PDF signature field name exceeds the scan limit");
    }
    s->field = pdf_load_field_name(ctx, o);
    pdf_obj *v = pdf_dict_get_inheritable(ctx, o, PDF_NAME(V));
    const struct { pdf_obj *key; char **field; size_t size; } properties[] = {
        { PDF_NAME(Name), &s->name, sizeof ((struct view_signature *)0)->name },
        { PDF_NAME(Reason), &s->reason, sizeof ((struct view_signature *)0)->reason },
        { PDF_NAME(Location), &s->location, sizeof ((struct view_signature *)0)->location },
        { PDF_NAME(M), &s->date, sizeof ((struct view_signature *)0)->date },
    };
    for (size_t i = 0; i < sizeof properties / sizeof *properties; ++i) {
        pdf_obj *obj = pdf_dict_get(ctx, v, properties[i].key);
        if (pdf_to_str_len(ctx, obj) > (16 << 10)) fz_throw(ctx, FZ_ERROR_LIMIT, "PDF signature metadata is too large");
        *properties[i].field = signature_text(ctx, pdf_to_text_string(ctx, obj), properties[i].size);
    }
    s->digest_status = s->certificate_status = is_signed ? VIEW_PDF_SIGNATURE_UNAVAILABLE : PDF_SIGNATURE_ERROR_NOT_SIGNED;
    if (is_signed) {
        /* Revision validation can inspect the entire object table for each
         * saved revision. Do not repeat that work without an aggregate cap. */
        uint64_t work = (1ull + pdf_count_versions(ctx, w->p->doc)) * (1ull + pdf_xref_len(ctx, w->p->doc));
        if (work > w->history_left) s->error = fz_strdup(ctx, "PDF signature revision scan exceeds its work limit");
        else {
            w->history_left -= work;
            fz_try(ctx) { s->change_status = pdf_validate_signature(ctx, w->p->doc, o); }
            fz_catch(ctx) { s->error = signature_text(ctx, fz_convert_error(ctx, NULL), sizeof ((struct view_signature *)0)->error); }
        }
    }
}

static void signature_leave(fz_context *ctx, pdf_obj *o, void *arg)
{
    (void)ctx; (void)o;
    --((struct sig_walk *)arg)->depth;
}

static int view_pdf_signature_count(view_pdf *p, int *has_signed)
{
    struct sig_walk w = { .p = p };
    pdf_walk_tree(p->ctx, pdf_dict_getp(p->ctx, pdf_trailer(p->ctx, p->doc), "Root/AcroForm/Fields"),
                  PDF_NAME(Kids), signature_field, signature_leave, &w, NULL, NULL);
    *has_signed = w.signed_count != 0;
    return w.count;
}

static view_pdf_signatures view_pdf_list_signatures(view_pdf *p)
{
    fz_context *ctx = p->ctx;
    view_pdf_signatures list = {0};
    struct sig_walk w = { .p = p, .list = &list, .dirty = view_pdf_get_status(p).dirty, .history_left = 32 << 20 };
    fz_tree *index = NULL;
    fz_var(list); fz_var(index);
    fz_try(ctx) {
        pdf_walk_tree(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, p->doc), "Root/AcroForm/Fields"),
                      PDF_NAME(Kids), signature_field, signature_leave, &w, NULL, NULL);
        char key[32];
        for (int i = 0; i < list.count; i++) {
            view_pdf_signature *item = &list.items[i];
            if (!item->id.object) continue;
            snprintf(key, sizeof key, "%d:%d", item->id.object, item->id.generation);
            /* Preserve the order of the field tree, including repeated references. */
            item->same = fz_tree_lookup(ctx, index, key);
            if (!item->same) index = fz_tree_insert(ctx, index, key, item);
        }
        int pages = index ? pdf_count_pages(ctx, p->doc) : 0;
        if (pages > VIEW_MAX_PAGES) fz_throw(ctx, FZ_ERROR_LIMIT, "Too many PDF pages to locate signature widgets");
        for (int i = 0, widgets = 0; i < pages; ++i) {
            pdf_obj *annots = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, p->doc, i), PDF_NAME(Annots));
            int n = pdf_array_len(ctx, annots);
            if (n > 1000000 - widgets) fz_throw(ctx, FZ_ERROR_LIMIT, "PDF widget scan exceeds its work limit");
            widgets += n;
            for (int j = 0; j < n; j++) {
                pdf_obj *obj = pdf_array_get(ctx, annots, j);
                snprintf(key, sizeof key, "%d:%d", pdf_to_num(ctx, obj), pdf_to_gen(ctx, obj));
                view_pdf_signature *s = fz_tree_lookup(ctx, index, key);
                if (s && pdf_dict_get(ctx, obj, PDF_NAME(Subtype)) == PDF_NAME(Widget)) s->id.page = i;
            }
        }
        for (int i = 0; i < list.count; i++)
            if (list.items[i].same) list.items[i].id.page = list.items[i].same->id.page;
    }
    fz_always(ctx) fz_drop_tree(ctx, index, NULL);
    fz_catch(ctx) { view_pdf_drop_signatures(ctx, &list); fz_rethrow(ctx); }
    return list;
}

static int view_save_fd_check(int fd)
{
    struct stat st;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fstat(fd, &st) < 0) return -1;
    if ((flags & (O_ACCMODE | O_APPEND)) != O_RDWR || !S_ISREG(st.st_mode) || st.st_size || lseek(fd, 0, SEEK_SET) != 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static void view_pdf_save(view_pdf *p, int fd, unsigned flags)
{
    fz_context *ctx = p->ctx;
    if (getuid() != VIEW_USER || geteuid() != VIEW_USER || getgid() == 0 || getegid() == 0)
        fz_throw(ctx, FZ_ERROR_ARGUMENT, "PDF save requires the desktop user (view-proto.h VIEW_USER), never root");
    if (flags & ~(VIEW_PDF_INVALIDATE_SIGNATURES | VIEW_PDF_PREVIOUS_PUBLISHED)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "invalid save request");
    if (view_save_fd_check(fd) < 0) fz_throw(ctx, FZ_ERROR_SYSTEM, "invalid save destination: %s", strerror(errno));
    if ((flags & VIEW_PDF_PREVIOUS_PUBLISHED) && p->wrote_snapshot && p->written_revision == p->revision)
        p->signature_changes = 0;
    if (p->signature_changes && !(flags & VIEW_PDF_INVALIDATE_SIGNATURES)) {
        int has_signed;
        view_pdf_signature_count(p, &has_signed);
        if (has_signed) {
            errno = EPERM;
            fz_throw(ctx, FZ_ERROR_SYSTEM, "saving signatures requires explicit invalidation consent");
        }
    }
    if (pdf_has_unsaved_sigs(ctx, p->doc)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "pending signature creation is not supported by snapshot saving");
    if (!pdf_can_be_saved_incrementally(ctx, p->doc)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "repaired/redacted PDF cannot be saved with undo-preserving snapshots");
    int steps, position = pdf_undoredo_state(ctx, p->doc, &steps);
    int stream_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (stream_fd < 0) fz_throw(ctx, FZ_ERROR_SYSTEM, "duplicate PDF save stream: %s", strerror(errno));
    FILE *file = fdopen(stream_fd, "w+b");
    if (!file) { base_close(stream_fd); fz_throw(ctx, FZ_ERROR_SYSTEM, "open PDF save stream: %s", strerror(errno)); }
    /* MuPDF owns FILE, including on failure to construct its output. */
    fz_output *out = fz_new_output_with_file_ptr(ctx, file);
    fz_try(ctx) {
        if (p->doc->file) pdf_write_snapshot(ctx, p->doc, out);
        else {
            pdf_write_options opts = pdf_default_write_options;
            opts.do_encrypt = PDF_ENCRYPT_KEEP; opts.dont_regenerate_id = 1;
            pdf_write_document(ctx, p->doc, out, &opts);
        }
        fz_close_output(ctx, out);
        if (fflush(file) || ferror(file)) fz_throw(ctx, FZ_ERROR_SYSTEM, "flush PDF save stream: %s", strerror(errno));
    }
    fz_always(ctx) fz_drop_output(ctx, out);
    fz_catch(ctx) fz_rethrow(ctx);
    p->initial_dirty = 0;
    p->clean_position = position;
    p->wrote_snapshot = 1;
    p->written_revision = p->revision;
}
