/* Standard MuPDF 1.28 PDF annotation/form/journal backend. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "view-pdf.h"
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

struct view_pdf {
    fz_context *ctx;
    pdf_document *doc;
    uint64_t revision;
    uint64_t written_revision;
    int clean_position, initial_dirty, signature_changes, wrote_snapshot;
};

static void argument(fz_context *ctx, const char *s) { fz_throw(ctx, FZ_ERROR_ARGUMENT, "%s", s); }
static void system_error(fz_context *ctx, const char *s) { fz_throw(ctx, FZ_ERROR_SYSTEM, "%s: %s", s, strerror(errno)); }

view_pdf *view_pdf_attach(fz_context *ctx, fz_document *document)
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
void view_pdf_drop(view_pdf *p) { if (p) { fz_context *ctx = p->ctx; pdf_drop_document(ctx, p->doc); fz_free(ctx, p); } }
view_pdf_status view_pdf_get_status(view_pdf *p)
{
    view_pdf_status s = {0};
    fz_context *ctx = p->ctx;
    s.position = pdf_undoredo_state(ctx, p->doc, &s.steps);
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
int view_pdf_annotation_wire(enum pdf_annot_type type)
{
    for (int i = 0; i < VIEW_ANNOT_OTHER; i++) if (annotation_types[i] == type) return i;
    return VIEW_ANNOT_OTHER;
}
enum pdf_annot_type view_pdf_annotation_mupdf(int wire_type) { return (unsigned)wire_type < VIEW_ANNOT_OTHER ? annotation_types[wire_type] : (enum pdf_annot_type)-1; }
view_pdf_annotation_spec view_pdf_default_annotation(enum pdf_annot_type type, fz_rect rect)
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
        argument(ctx, error);
}
static void validate_spec(fz_context *ctx, unsigned mask, const view_pdf_annotation_spec *s)
{
    if (!s || mask & ~VIEW_PDF_ALL) argument(ctx, "invalid annotation update");
    if (mask & (VIEW_PDF_COLOR | VIEW_PDF_TEXT_STYLE)) {
        if (s->color_n != 0 && s->color_n != 1 && s->color_n != 3 && s->color_n != 4) argument(ctx, "invalid color components");
        for (int i = 0; i < s->color_n; ++i)
            if (!isfinite(s->color[i]) || s->color[i] < 0 || s->color[i] > 1) argument(ctx, "invalid annotation color");
    }
    if ((mask & VIEW_PDF_OPACITY) && (!isfinite(s->opacity) || s->opacity < 0 || s->opacity > 1)) argument(ctx, "invalid opacity");
    if ((mask & VIEW_PDF_WIDTH) && (!isfinite(s->width) || s->width < 0 || s->width > 100)) argument(ctx, "invalid border width");
    if ((mask & VIEW_PDF_TEXT_STYLE) && (!isfinite(s->font_size) || s->font_size <= 0)) argument(ctx, "invalid font size");
    if (!(mask & VIEW_PDF_GEOMETRY)) return;
    require_annotation_rect(ctx, s->rect, "invalid annotation rectangle");
    if (s->quad_count < 0 || (s->quad_count && !s->quads) || s->vertex_count < 0 || (s->vertex_count && !s->vertices) ||
        s->stroke_count < 0 || s->point_count < 0 || (s->stroke_count && !s->stroke_sizes) || (s->point_count && !s->points))
        argument(ctx, "invalid annotation geometry arrays");
    for (int i = 0; i < s->quad_count; ++i) {
        fz_quad q = s->quads[i];
        const fz_point corners[] = { q.ul, q.ur, q.ll, q.lr };
        for (int j = 0; j < 4; ++j)
            if (!isfinite(corners[j].x) || !isfinite(corners[j].y)) argument(ctx, "non-finite annotation point");
    }
    int total = 0;
    for (int i = 0; i < s->stroke_count; ++i) {
        if (s->stroke_sizes[i] < 1 || s->stroke_sizes[i] > INT_MAX - total) argument(ctx, "invalid ink stroke");
        total += s->stroke_sizes[i];
    }
    if (total != s->point_count) argument(ctx, "ink point count mismatch");
    const struct { const fz_point *points; int count; } paths[] = {
        { s->vertices, s->vertex_count }, { s->points, s->point_count }, { s->line, 2 }
    };
    for (size_t i = 0; i < sizeof paths / sizeof *paths; ++i)
        for (int j = 0; j < paths[i].count; ++j) {
            fz_point pt = paths[i].points[j];
            if (!isfinite(pt.x) || !isfinite(pt.y)) argument(ctx, "non-finite annotation point");
        }
}
static void apply_spec(view_pdf *p, pdf_annot *a, unsigned mask, const view_pdf_annotation_spec *s, int creating)
{
    fz_context *ctx = p->ctx;
    if (mask & VIEW_PDF_CONTENTS) pdf_set_annot_contents(ctx, a, s->contents ? s->contents : "");
    if (mask & VIEW_PDF_AUTHOR) {
        if (pdf_annot_has_author(ctx, a)) pdf_set_annot_author(ctx, a, s->author ? s->author : "");
        else if (!creating) argument(ctx, "annotation has no author property");
    }
    if (mask & VIEW_PDF_COLOR) pdf_set_annot_color(ctx, a, s->color_n, s->color);
    if (mask & VIEW_PDF_OPACITY) pdf_set_annot_opacity(ctx, a, s->opacity);
    if (mask & VIEW_PDF_FLAGS) pdf_set_annot_flags(ctx, a, s->flags);
    if (mask & VIEW_PDF_WIDTH) {
        if (pdf_annot_has_border(ctx, a)) pdf_set_annot_border_width(ctx, a, s->width);
        else if (!creating) argument(ctx, "annotation has no border property");
    }
    if (mask & VIEW_PDF_ICON) {
        if (pdf_annot_has_icon_name(ctx, a)) pdf_set_annot_icon_name(ctx, a, s->icon ? s->icon : "");
        else if (!creating) argument(ctx, "annotation has no icon property");
    }
    if (mask & VIEW_PDF_TEXT_STYLE) {
        if (pdf_annot_has_default_appearance(ctx, a))
            pdf_set_annot_default_appearance(ctx, a, s->font ? s->font : "Helv", s->font_size, s->color_n, s->color);
        else if (!creating) argument(ctx, "annotation has no text style");
    }
    if (!(mask & VIEW_PDF_GEOMETRY)) return;
    if (pdf_annot_has_quad_points(ctx, a)) {
        if (s->quad_count < 1) argument(ctx, "markup requires text quads");
        pdf_set_annot_quad_points(ctx, a, s->quad_count, s->quads);
    } else if (pdf_annot_has_ink_list(ctx, a)) {
        if (s->stroke_count < 1) argument(ctx, "ink requires strokes");
        pdf_set_annot_ink_list(ctx, a, s->stroke_count, s->stroke_sizes, s->points);
    } else if (pdf_annot_has_vertices(ctx, a)) {
        int min = pdf_annot_type(ctx, a) == PDF_ANNOT_POLYGON ? 3 : 2;
        if (s->vertex_count < min) argument(ctx, "polygon/polyline requires vertices");
        pdf_set_annot_vertices(ctx, a, s->vertex_count, s->vertices);
    } else if (pdf_annot_has_line(ctx, a)) pdf_set_annot_line(ctx, a, s->line[0], s->line[1]);
    else if (pdf_annot_has_rect(ctx, a)) pdf_set_annot_rect(ctx, a, s->rect);
    else argument(ctx, "annotation geometry is not editable");
}
view_pdf_id view_pdf_edit(view_pdf *p, enum view_pdf_edit_kind kind, view_pdf_id id, union view_pdf_edit_args args)
{
    static const char *const titles[] = { "Create annotation", "Edit annotation", "Move/resize annotation",
                                         "Delete annotation", "Fill form field" };
    fz_context *ctx = p->ctx;
    pdf_page *page = NULL; pdf_annot *a = NULL;
    void *geometry = NULL; int *sizes = NULL;
    int steps, begun = 0, before = pdf_undoredo_state(ctx, p->doc, &steps);
    fz_var(page); fz_var(a); fz_var(geometry); fz_var(sizes); fz_var(begun); fz_var(id);
    int creating = kind == VIEW_PDF_EDIT_CREATE, form = kind == VIEW_PDF_EDIT_FORM;
    if (creating) {
        validate_spec(ctx, VIEW_PDF_ALL, args.spec);
        if (view_pdf_annotation_wire(args.spec->type) == VIEW_ANNOT_OTHER) argument(ctx, "annotation creation type unsupported");
    } else if (kind == VIEW_PDF_EDIT_UPDATE) {
        validate_spec(ctx, args.mask, args.spec);
    } else if (kind == VIEW_PDF_EDIT_TRANSFORM) {
        require_annotation_rect(ctx, args.target, "invalid target rectangle");
    } else if (form) {
        if (args.count < 0 || (args.count && !args.values)) argument(ctx, "invalid widget values");
        for (int i = 0; i < args.count; ++i) if (!args.values[i]) argument(ctx, "NULL widget value");
    }
    if (!pdf_has_permission(ctx, p->doc, form ? FZ_PERMISSION_FORM : FZ_PERMISSION_ANNOTATE))
        argument(ctx, form ? "PDF forbids filling forms" : "PDF forbids annotation editing");
    fz_try(ctx) {
        page = pdf_load_page(ctx, p->doc, id.page);
        if (!creating) {
            for (pdf_annot *it = form ? pdf_first_widget(ctx, page) : pdf_first_annot(ctx, page); it && !a;
                 it = form ? pdf_next_widget(ctx, it) : pdf_next_annot(ctx, it)) {
                pdf_obj *obj = pdf_annot_obj(ctx, it);
                if (pdf_to_num(ctx, obj) == id.object && pdf_to_gen(ctx, obj) == id.generation) a = it;
            }
            if (!a) argument(ctx, "annotation/widget no longer exists on this page");
        }
        pdf_obj *field = form ? pdf_annot_obj(ctx, a) : NULL;
        enum pdf_widget_type type = form ? pdf_widget_type(ctx, a) : 0;
        int choice = type == PDF_WIDGET_TYPE_COMBOBOX || type == PDF_WIDGET_TYPE_LISTBOX;
        int flags = 0;
        if (form) {
            const char *const *values = args.values;
            int count = args.count, field_flags = pdf_field_flags(ctx, field);
            if (pdf_widget_is_readonly(ctx, a)) argument(ctx, "widget is read-only");
            if (!choice && type != PDF_WIDGET_TYPE_TEXT && type != PDF_WIDGET_TYPE_CHECKBOX && type != PDF_WIDGET_TYPE_RADIOBUTTON)
                argument(ctx, "widget type is not value-editable");
            if (!pdf_choice_widget_is_multiselect(ctx, a) && count != 1) argument(ctx, "widget requires one value");
            if (choice) {
                int nopt = pdf_choice_field_option_count(ctx, field);
                for (int i = 0; i < count; ++i) {
                    if (type != PDF_WIDGET_TYPE_COMBOBOX || !(field_flags & PDF_CH_FIELD_IS_EDIT)) {
                        int k = 0;
                        while (k < nopt && strcmp(values[i], pdf_choice_field_option(ctx, field, 1, k))) ++k;
                        if (k >= nopt) argument(ctx, "choice export value is not an option");
                    }
                    for (int j = 0; j < i; ++j) if (!strcmp(values[j], values[i])) argument(ctx, "duplicate selected option");
                }
                if (count != 1) {
                    pdf_obj *aa = pdf_dict_get_inheritable(ctx, field, PDF_NAME(AA));
                    if (pdf_dict_get(ctx, aa, PDF_NAME(K)) || pdf_dict_get(ctx, aa, PDF_NAME(V)))
                        argument(ctx, "MuPDF cannot validate array-valued choice events");
                }
            } else if (type == PDF_WIDGET_TYPE_TEXT) {
                int max = pdf_text_widget_max_len(ctx, a);
                if (max && fz_utflen(values[0]) > max) argument(ctx, "text exceeds widget MaxLen");
            } else {
                const char *on = pdf_to_name(ctx, pdf_button_field_on_state(ctx, field));
                if (strcmp(values[0], "Off") && strcmp(values[0], on)) argument(ctx, "invalid button export value");
                if (type == PDF_WIDGET_TYPE_RADIOBUTTON && !strcmp(values[0], "Off") && (field_flags & PDF_BTN_FIELD_IS_NO_TOGGLE_TO_OFF))
                    argument(ctx, "radio disallows toggle to Off");
            }
        } else if (!creating) {
            flags = pdf_annot_flags(ctx, a);
            if (flags & (PDF_ANNOT_IS_READ_ONLY | PDF_ANNOT_IS_LOCKED)) argument(ctx, "annotation is locked/read-only");
            if (view_pdf_annotation_wire(pdf_annot_type(ctx, a)) == VIEW_ANNOT_OTHER) argument(ctx, "annotation editing type unsupported");
        }
        pdf_begin_operation(ctx, p->doc, titles[kind]); begun = 1;
        switch (kind) {
        case VIEW_PDF_EDIT_CREATE:
        case VIEW_PDF_EDIT_UPDATE:
            if (creating) a = pdf_create_annot(ctx, page, args.spec->type);
            else if ((args.mask & VIEW_PDF_CONTENTS) && (flags & PDF_ANNOT_IS_LOCKED_CONTENTS)) argument(ctx, "annotation contents are locked");
            apply_spec(p, a, creating ? VIEW_PDF_ALL : args.mask, args.spec, creating);
            if (creating) {
                pdf_obj *obj = pdf_annot_obj(ctx, a);
                id.object = pdf_to_num(ctx, obj); id.generation = pdf_to_gen(ctx, obj);
                char name[64]; snprintf(name, sizeof(name), "locachy-%d-%llu", id.object, (unsigned long long)p->revision);
                pdf_set_annot_name(ctx, a, name);
            }
            break;
        case VIEW_PDF_EDIT_TRANSFORM: {
            fz_rect target = args.target;
            fz_rect rect = pdf_annot_has_rect(ctx, a) ? pdf_annot_rect(ctx, a) : pdf_bound_annot(ctx, a);
            require_annotation_rect(ctx, rect, "cannot transform degenerate annotation");
            float sx = (target.x1 - target.x0) / (rect.x1 - rect.x0), sy = (target.y1 - target.y0) / (rect.y1 - rect.y0);
            fz_matrix m = { sx, 0, 0, sy, target.x0 - rect.x0 * sx, target.y0 - rect.y0 * sy };
            view_pdf_annotation_spec s = { .rect = target };
            if (pdf_annot_has_quad_points(ctx, a)) {
                s.quad_count = pdf_annot_quad_point_count(ctx, a);
                fz_quad *quads = geometry = fz_calloc(ctx, s.quad_count, sizeof *quads);
                for (int i = 0; i < s.quad_count; i++) quads[i] = fz_transform_quad(pdf_annot_quad_point(ctx, a, i), m);
                s.quads = quads;
            } else if (pdf_annot_has_ink_list(ctx, a)) {
                s.stroke_count = pdf_annot_ink_list_count(ctx, a);
                s.stroke_sizes = sizes = fz_calloc(ctx, s.stroke_count, sizeof *sizes);
                for (int i = 0; i < s.stroke_count; i++) {
                    int n = pdf_annot_ink_list_stroke_count(ctx, a, i);
                    if (n < 0 || n > INT_MAX - s.point_count) fz_throw(ctx, FZ_ERROR_LIMIT, "invalid ink point count");
                    sizes[i] = n;
                    s.point_count += n;
                }
                fz_point *points = geometry = fz_calloc(ctx, s.point_count, sizeof *points);
                for (int i = 0, k = 0; i < s.stroke_count; i++)
                    for (int j = 0; j < sizes[i]; j++) points[k++] = fz_transform_point(pdf_annot_ink_list_stroke_vertex(ctx, a, i, j), m);
                s.points = points;
            } else if (pdf_annot_has_vertices(ctx, a)) {
                s.vertex_count = pdf_annot_vertex_count(ctx, a);
                fz_point *vertices = geometry = fz_calloc(ctx, s.vertex_count, sizeof *vertices);
                for (int i = 0; i < s.vertex_count; i++) vertices[i] = fz_transform_point(pdf_annot_vertex(ctx, a, i), m);
                s.vertices = vertices;
            } else if (pdf_annot_has_line(ctx, a)) {
                pdf_annot_line(ctx, a, &s.line[0], &s.line[1]);
                s.line[0] = fz_transform_point(s.line[0], m);
                s.line[1] = fz_transform_point(s.line[1], m);
            }
            apply_spec(p, a, VIEW_PDF_GEOMETRY, &s, 0);
            break;
        }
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
            if (!accepted) argument(ctx, "widget event validation rejected the value");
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
void view_pdf_journal_step(view_pdf *p, int redo)
{
    if (redo) pdf_redo(p->ctx, p->doc);
    else pdf_undo(p->ctx, p->doc);
    p->signature_changes = 1;
    ++p->revision;
}

void view_pdf_drop_signatures(fz_context *ctx, view_pdf_signatures *list)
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

static void signature_walk(struct sig_walk *w)
{
    fz_context *ctx = w->p->ctx;
    pdf_walk_tree(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, w->p->doc), "Root/AcroForm/Fields"),
                  PDF_NAME(Kids), signature_field, signature_leave, w, NULL, NULL);
}

int view_pdf_signature_count(view_pdf *p, int *has_signed)
{
    struct sig_walk w = { .p = p };
    signature_walk(&w);
    *has_signed = w.signed_count != 0;
    return w.count;
}

view_pdf_signatures view_pdf_list_signatures(view_pdf *p)
{
    fz_context *ctx = p->ctx;
    view_pdf_signatures list = {0};
    struct sig_walk w = { .p = p, .list = &list, .dirty = view_pdf_get_status(p).dirty, .history_left = 32 << 20 };
    fz_tree *index = NULL;
    fz_var(list); fz_var(index);
    fz_try(ctx) {
        signature_walk(&w);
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

int view_save_fd_check(int fd)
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

void view_pdf_save(view_pdf *p, int fd, unsigned flags)
{
    fz_context *ctx = p->ctx;
    if (getuid() != VIEW_USER || geteuid() != VIEW_USER || getgid() == 0 || getegid() == 0)
        argument(ctx, "PDF save requires the desktop user (view-proto.h VIEW_USER), never root");
    if (flags & ~(VIEW_PDF_INVALIDATE_SIGNATURES | VIEW_PDF_PREVIOUS_PUBLISHED)) argument(ctx, "invalid save request");
    if (view_save_fd_check(fd) < 0) system_error(ctx, "invalid save destination");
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
    if (pdf_has_unsaved_sigs(ctx, p->doc)) argument(ctx, "pending signature creation is not supported by snapshot saving");
    if (!pdf_can_be_saved_incrementally(ctx, p->doc)) argument(ctx, "repaired/redacted PDF cannot be saved with undo-preserving snapshots");
    int steps, position = pdf_undoredo_state(ctx, p->doc, &steps);
    int stream_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (stream_fd < 0) system_error(ctx, "duplicate PDF save stream");
    FILE *file = fdopen(stream_fd, "w+b");
    if (!file) { base_close(stream_fd); system_error(ctx, "open PDF save stream"); }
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
        if (fflush(file) || ferror(file)) system_error(ctx, "flush PDF save stream");
    }
    fz_always(ctx) fz_drop_output(ctx, out);
    fz_catch(ctx) fz_rethrow(ctx);
    p->initial_dirty = 0;
    p->clean_position = position;
    p->wrote_snapshot = 1;
    p->written_revision = p->revision;
}
