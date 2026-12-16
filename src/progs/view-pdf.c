/* Standard MuPDF 1.28 PDF annotation/form/journal backend. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "view-pdf.h"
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
    int clean_position, initial_dirty, signature_changes;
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
int view_pdf_annotation_supported(enum pdf_annot_type type) { return view_pdf_annotation_wire(type) != VIEW_ANNOT_OTHER; }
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
static pdf_annot *find_annot(view_pdf *p, pdf_page *page, view_pdf_id id, int widget)
{
    fz_context *ctx = p->ctx;
    for (pdf_annot *a = widget ? pdf_first_widget(ctx, page) : pdf_first_annot(ctx, page); a;
         a = widget ? pdf_next_widget(ctx, a) : pdf_next_annot(ctx, a)) {
        pdf_obj *obj = pdf_annot_obj(ctx, a);
        if (pdf_to_num(ctx, obj) == id.object && pdf_to_gen(ctx, obj) == id.generation) return a;
    }
    argument(ctx, "annotation/widget no longer exists on this page"); return NULL;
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
    if ((mask & VIEW_PDF_WIDTH) && (!isfinite(s->width) || s->width < 0)) argument(ctx, "invalid border width");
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
    for (int i = 0; i < s->vertex_count; ++i)
        if (!isfinite(s->vertices[i].x) || !isfinite(s->vertices[i].y)) argument(ctx, "non-finite annotation point");
    int total = 0;
    for (int i = 0; i < s->stroke_count; ++i) {
        if (s->stroke_sizes[i] < 1 || s->stroke_sizes[i] > INT_MAX - total) argument(ctx, "invalid ink stroke");
        total += s->stroke_sizes[i];
    }
    if (total != s->point_count) argument(ctx, "ink point count mismatch");
    const struct { const fz_point *points; int count; } paths[] = { { s->points, s->point_count }, { s->line, 2 } };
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
enum pdf_edit_kind { EDIT_CREATE, EDIT_UPDATE, EDIT_TRANSFORM, EDIT_DELETE, EDIT_FORM };
union pdf_edit_args {
    struct { const view_pdf_annotation_spec *spec; unsigned mask; };
    fz_rect target;
    struct { const char *const *values; int count; };
};
static view_pdf_id mutate_pdf(view_pdf *p, enum pdf_edit_kind kind, view_pdf_id id, union pdf_edit_args args)
{
    static const char *const titles[] = { "Create annotation", "Edit annotation", "Move/resize annotation",
                                         "Delete annotation", "Fill form field" };
    fz_context *ctx = p->ctx;
    pdf_page *page = NULL; pdf_annot *a = NULL;
    void *geometry = NULL; int *sizes = NULL;
    int steps, begun = 0, before = pdf_undoredo_state(ctx, p->doc, &steps);
    fz_var(page); fz_var(a); fz_var(geometry); fz_var(sizes); fz_var(begun); fz_var(id);
    int creating = kind == EDIT_CREATE, form = kind == EDIT_FORM;
    if (creating) {
        validate_spec(ctx, VIEW_PDF_ALL, args.spec);
        if (!view_pdf_annotation_supported(args.spec->type)) argument(ctx, "annotation creation type unsupported");
    } else if (form) {
        if (args.count < 0 || (args.count && !args.values)) argument(ctx, "invalid widget values");
        for (int i = 0; i < args.count; ++i) if (!args.values[i]) argument(ctx, "NULL widget value");
    }
    if (!pdf_has_permission(ctx, p->doc, form ? FZ_PERMISSION_FORM : FZ_PERMISSION_ANNOTATE))
        argument(ctx, form ? "PDF forbids filling forms" : "PDF forbids annotation editing");
    fz_try(ctx) {
        page = pdf_load_page(ctx, p->doc, id.page);
        if (!creating) a = find_annot(p, page, id, form);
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
            if (!view_pdf_annotation_supported(pdf_annot_type(ctx, a))) argument(ctx, "annotation editing type unsupported");
        }
        pdf_begin_operation(ctx, p->doc, titles[kind]); begun = 1;
        switch (kind) {
        case EDIT_CREATE:
        case EDIT_UPDATE:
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
        case EDIT_TRANSFORM: {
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
        case EDIT_DELETE:
            pdf_delete_annot(ctx, page, a);
            break;
        case EDIT_FORM: {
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
view_pdf_id view_pdf_create_annotation(view_pdf *p, int number, const view_pdf_annotation_spec *s)
{
    return mutate_pdf(p, EDIT_CREATE, (view_pdf_id){ .page = number }, (union pdf_edit_args){ .spec = s });
}
void view_pdf_update_annotation(view_pdf *p, view_pdf_id id, unsigned mask, const view_pdf_annotation_spec *s)
{
    validate_spec(p->ctx, mask, s);
    mutate_pdf(p, EDIT_UPDATE, id, (union pdf_edit_args){ .spec = s, .mask = mask });
}
void view_pdf_transform_annotation(view_pdf *p, view_pdf_id id, fz_rect target)
{
    require_annotation_rect(p->ctx, target, "invalid target rectangle");
    mutate_pdf(p, EDIT_TRANSFORM, id, (union pdf_edit_args){ .target = target });
}
void view_pdf_delete_annotation(view_pdf *p, view_pdf_id id) { mutate_pdf(p, EDIT_DELETE, id, (union pdf_edit_args){0}); }
void view_pdf_undo(view_pdf *p) { pdf_undo(p->ctx, p->doc); p->signature_changes = 1; ++p->revision; }
void view_pdf_redo(view_pdf *p) { pdf_redo(p->ctx, p->doc); p->signature_changes = 1; ++p->revision; }

void view_pdf_set_widget(view_pdf *p, view_pdf_id id, int count, const char *const *values)
{
    mutate_pdf(p, EDIT_FORM, id, (union pdf_edit_args){ .count = count, .values = values });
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
struct sig_walk { view_pdf *p; view_pdf_signatures *list; int signed_count; };
static void signature_field(fz_context *ctx, pdf_obj *o, void *arg, pdf_obj **inherited)
{
    (void)inherited;
    struct sig_walk *w = arg;
    if (pdf_array_len(ctx, pdf_dict_get(ctx, o, PDF_NAME(Kids)))) return;
    if (!w->list) {
        if (pdf_signature_is_signed(ctx, w->p->doc, o)) ++w->signed_count;
        return;
    }
    if (pdf_field_type(ctx, o) != PDF_WIDGET_TYPE_SIGNATURE) return;
    int n = w->list->count;
    w->list->items = fz_realloc_array(ctx, w->list->items, n+1, view_pdf_signature);
    view_pdf_signature *s = &w->list->items[n]; memset(s, 0, sizeof(*s)); ++w->list->count;
    s->id = (view_pdf_id){ -1, pdf_to_num(ctx, o), pdf_to_gen(ctx, o) }; s->field = pdf_load_field_name(ctx, o);
    s->signed_value = pdf_signature_is_signed(ctx, w->p->doc, o);
    s->document_modified = view_pdf_get_status(w->p).dirty;
    pdf_obj *v = pdf_dict_get_inheritable(ctx, o, PDF_NAME(V));
    const struct { pdf_obj *key; char **field; } properties[] = {
        { PDF_NAME(Name), &s->name }, { PDF_NAME(Reason), &s->reason }, { PDF_NAME(Location), &s->location }, { PDF_NAME(M), &s->date },
    };
    for (size_t i = 0; i < sizeof properties / sizeof *properties; ++i) {
        const char *text = pdf_dict_get_text_string(ctx, v, properties[i].key);
        *properties[i].field = fz_strdup(ctx, text ? text : "");
    }
    s->digest_status = s->certificate_status = s->signed_value ? VIEW_PDF_SIGNATURE_UNAVAILABLE : PDF_SIGNATURE_ERROR_NOT_SIGNED;
    s->change_status = VIEW_PDF_SIGNATURE_FAILED;
    if (s->signed_value) {
        fz_try(ctx) { s->change_status = pdf_validate_signature(ctx, w->p->doc, o); }
        fz_catch(ctx) { const char *error = fz_convert_error(ctx, NULL); s->error = fz_strdup(ctx, error ? error : ""); }
    }
}
view_pdf_signatures view_pdf_list_signatures(view_pdf *p)
{
    fz_context *ctx = p->ctx; view_pdf_signatures list = {0};
    struct sig_walk w = {p, &list, 0};
    pdf_page *page = NULL;
    fz_var(list); fz_var(page);
    fz_try(ctx) {
        pdf_walk_tree(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, p->doc), "Root/AcroForm/Fields"),
                      PDF_NAME(Kids), signature_field, NULL, &w, NULL, NULL);
        int pages = pdf_count_pages(ctx, p->doc);
        for (int i = 0; i < pages; ++i) {
            page = pdf_load_page(ctx, p->doc, i);
            for (pdf_annot *a = pdf_first_widget(ctx, page); a; a = pdf_next_widget(ctx, a)) {
                pdf_obj *obj = pdf_annot_obj(ctx, a);
                int num = pdf_to_num(ctx, obj), gen = pdf_to_gen(ctx, obj);
                for (int j = 0; j < list.count; ++j)
                    if (num == list.items[j].id.object && gen == list.items[j].id.generation) list.items[j].id.page = i;
            }
            fz_drop_page(ctx, (fz_page *)page); page = NULL;
        }
    }
    fz_always(ctx) { fz_drop_page(ctx, (fz_page *)page); }
    fz_catch(ctx) { view_pdf_drop_signatures(ctx, &list); fz_rethrow(ctx); }
    return list;
}

void view_pdf_save(view_pdf *p, const char *path, unsigned flags)
{
    fz_context *ctx = p->ctx;
    fz_output *out = NULL;
    FILE *file = NULL;
    char *resolved = NULL, *parent = NULL, *base = NULL;
    int dirfd = -1, fd = -1, temp_exists = 0, existed = 0;
    char temp[80] = {0}; struct stat old = {0};
    fz_var(out); fz_var(file); fz_var(resolved); fz_var(parent); fz_var(base);
    fz_var(dirfd); fz_var(fd); fz_var(temp_exists); fz_var(existed);
    if (getuid() != VIEW_USER || geteuid() != VIEW_USER || getgid() == 0 || getegid() == 0)
        argument(ctx, "PDF save requires the desktop user (view-proto.h VIEW_USER), never root");
    if (!path || !*path || flags & ~VIEW_PDF_ALLOW_SIGNATURE_INVALIDATION) argument(ctx, "invalid save request");
    struct sig_walk sw = { p, NULL, 0 };
    if (p->signature_changes && !(flags & VIEW_PDF_ALLOW_SIGNATURE_INVALIDATION)) {
        pdf_walk_tree(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, p->doc), "Root/AcroForm/Fields"),
                      PDF_NAME(Kids), signature_field, NULL, &sw, NULL, NULL);
        if (sw.signed_count) argument(ctx, "saving signatures requires explicit invalidation consent");
    }
    if (pdf_has_unsaved_sigs(ctx, p->doc)) argument(ctx, "pending signature creation is not supported by snapshot saving");
    if (!pdf_can_be_saved_incrementally(ctx, p->doc)) argument(ctx, "repaired/redacted PDF cannot be saved with undo-preserving snapshots");
    fz_try(ctx) {
        /* Resolve an existing symlink as a user-visible save target. The
         * directory descriptor pins the destination through rename. */
        resolved = realpath(path, NULL);
        if (!resolved) {
            if (errno != ENOENT) system_error(ctx, "resolve save target");
            struct stat link_st;
            if (!lstat(path, &link_st) && S_ISLNK(link_st.st_mode)) argument(ctx, "dangling save symlink");
            resolved = strdup(path); if (!resolved) system_error(ctx, "allocate save path");
        }
        char *slash = strrchr(resolved, '/');
        base = strdup(slash ? slash+1 : resolved);
        if (!base) system_error(ctx, "allocate save filename");
        if (!*base || !strcmp(base, ".") || !strcmp(base, "..")) argument(ctx, "invalid save filename");
        if (slash) { *slash = 0; parent = realpath(*resolved ? resolved : "/", NULL); }
        else parent = realpath(".", NULL);
        if (!parent) system_error(ctx, "resolve save directory");
        dirfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (dirfd < 0) system_error(ctx, "open save directory");
        int original = openat(dirfd, base, O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (original >= 0) {
            existed = 1;
            int r = fstat(original, &old); int e = errno; close(original); errno = e;
            if (r < 0) system_error(ctx, "stat save target");
            if (!S_ISREG(old.st_mode)) argument(ctx, "save target is not a regular file");
        } else if (errno != ENOENT) system_error(ctx, "open writable save target");
        /* mkstemp cannot use dirfd. A /proc/self/fd path pins this directory
         * and never follows a substituted parent between creation and rename. */
        char template[128]; snprintf(template, sizeof(template), "/proc/self/fd/%d/.locachy-pdf-XXXXXX", dirfd);
        fd = mkstemp(template); if (fd < 0) system_error(ctx, "create PDF save temporary");
        snprintf(temp, sizeof(temp), "%s", strrchr(template, '/')+1); temp_exists = 1;
        int stream_fd = dup(fd); if (stream_fd < 0) system_error(ctx, "duplicate PDF save stream");
        file = fdopen(stream_fd, "w+b");
        if (!file) { int e = errno; close(stream_fd); errno = e; system_error(ctx, "open PDF save stream"); }
        FILE *owned = file; file = NULL; /* MuPDF owns/closes FILE, even on constructor failure. */
        out = fz_new_output_with_file_ptr(ctx, owned);
        if (p->doc->file) pdf_write_snapshot(ctx, p->doc, out);
        else {
            pdf_write_options opts = pdf_default_write_options;
            opts.do_encrypt = PDF_ENCRYPT_KEEP; opts.dont_regenerate_id = 1;
            pdf_write_document(ctx, p->doc, out, &opts);
        }
        fz_close_output(ctx, out); fz_drop_output(ctx, out); out = NULL;
        if (fchmod(fd, existed ? old.st_mode & 0777 : 0600) < 0) system_error(ctx, "set PDF save permissions");
        if (fsync(fd)) system_error(ctx, "sync PDF save temporary");
        if (close(fd)) { fd = -1; system_error(ctx, "close PDF save temporary"); } fd = -1;
        struct stat now;
        if (existed) {
            if (fstatat(dirfd, base, &now, AT_SYMLINK_NOFOLLOW) < 0) system_error(ctx, "recheck PDF save target");
            if (old.st_dev != now.st_dev || old.st_ino != now.st_ino || old.st_size != now.st_size ||
                old.st_mtim.tv_sec != now.st_mtim.tv_sec || old.st_mtim.tv_nsec != now.st_mtim.tv_nsec ||
                old.st_ctim.tv_sec != now.st_ctim.tv_sec || old.st_ctim.tv_nsec != now.st_ctim.tv_nsec)
                argument(ctx, "save target changed during save");
        } else if (fstatat(dirfd, base, &now, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
            argument(ctx, "save target appeared during save");
        if (renameat(dirfd, temp, dirfd, base) < 0) system_error(ctx, "commit PDF save");
        temp_exists = 0;
        /* Rename is the commit point. A directory-fsync failure cannot be
         * rolled back safely and must not be presented as an uncommitted save. */
        if (fsync(dirfd) < 0) fz_warn(ctx, "PDF saved, but directory sync failed: %s", strerror(errno));
        int steps;
        p->initial_dirty = p->signature_changes = 0;
        p->clean_position = pdf_undoredo_state(ctx, p->doc, &steps);
    }
    fz_always(ctx) {
        fz_drop_output(ctx, out); if (file) fclose(file); if (fd >= 0) close(fd);
        if (temp_exists && dirfd >= 0) unlinkat(dirfd, temp, 0);
        if (dirfd >= 0) close(dirfd);
        free(resolved); free(parent); free(base);
    }
    fz_catch(ctx) { fz_rethrow(ctx); }
}
