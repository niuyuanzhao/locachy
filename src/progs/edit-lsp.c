/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "base.h"
#include "edit-lsp.h"
#include "file-io.h"
#include <json-glib/json-glib.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STDERR_LIMIT 16384
#define HEADER_LIMIT 8192
#define PENDING_LIMIT 256
#define EVENT_LIMIT 1024
#define INTERNAL_INITIALIZE (-1)
#define INTERNAL_SHUTDOWN (-2)
typedef struct { char *uri, *language, *text; int64_t version; gboolean sent; } Document;
typedef struct {
    uint64_t id, revision; int method; char *uri; int64_t version, deadline;
} Pending;
typedef struct { uint64_t token; JsonNode *id; int64_t deadline; } ApplyRequest;
struct EdLsp {
    GPid pid;
    int in_fd, out_fd, err_fd;
    EdLspState state;
    EdLspCapabilities caps;
    GHashTable *documents, *pending, *applies;
    GQueue events;
    GByteArray *input, *output;
    size_t written, content_length, max_message;
    GString *stderr_text;
    uint64_t next_id, revision;
    unsigned timeout_ms, shutdown_ms;
    int64_t stop_deadline;
    int kill_stage;
    gboolean have_header, save_supported, save_text, open_close, overflow;
    JsonNode *settings;
};

enum request_shape { DOCUMENT, POSITION, RANGE, RESOLVE, QUERY, EXECUTE };
enum result_family { RESULT_NONE, RESULT_COMPLETION, RESULT_SIGNATURE, RESULT_HOVER, RESULT_LOCATION,
    RESULT_SYMBOL, RESULT_HIGHLIGHT, RESULT_ACTION, RESULT_WORKSPACE, RESULT_PREPARE, RESULT_FORMAT, RESULT_TEXT };

static const struct lsp_method {
    const char *name;
    enum request_shape shape;
    enum result_family result;
    gboolean workspace_revision;
} methods[] = {
    [ED_LSP_COMPLETION] = { "textDocument/completion", POSITION, RESULT_COMPLETION, FALSE },
    [ED_LSP_COMPLETION_RESOLVE] = { "completionItem/resolve", RESOLVE, RESULT_COMPLETION, FALSE },
    [ED_LSP_SIGNATURE] = { "textDocument/signatureHelp", POSITION, RESULT_SIGNATURE, FALSE },
    [ED_LSP_HOVER] = { "textDocument/hover", POSITION, RESULT_HOVER, FALSE },
    [ED_LSP_DEFINITION] = { "textDocument/definition", POSITION, RESULT_LOCATION, FALSE },
    [ED_LSP_DECLARATION] = { "textDocument/declaration", POSITION, RESULT_LOCATION, FALSE },
    [ED_LSP_TYPE_DEFINITION] = { "textDocument/typeDefinition", POSITION, RESULT_LOCATION, FALSE },
    [ED_LSP_IMPLEMENTATION] = { "textDocument/implementation", POSITION, RESULT_LOCATION, FALSE },
    [ED_LSP_REFERENCES] = { "textDocument/references", POSITION, RESULT_LOCATION, FALSE },
    [ED_LSP_DOCUMENT_SYMBOLS] = { "textDocument/documentSymbol", DOCUMENT, RESULT_SYMBOL, FALSE },
    [ED_LSP_WORKSPACE_SYMBOLS] = { "workspace/symbol", QUERY, RESULT_SYMBOL, FALSE },
    [ED_LSP_HIGHLIGHT] = { "textDocument/documentHighlight", POSITION, RESULT_HIGHLIGHT, FALSE },
    [ED_LSP_CODE_ACTION] = { "textDocument/codeAction", RANGE, RESULT_ACTION, TRUE },
    [ED_LSP_CODE_ACTION_RESOLVE] = { "codeAction/resolve", RESOLVE, RESULT_ACTION, TRUE },
    [ED_LSP_RENAME] = { "textDocument/rename", POSITION, RESULT_WORKSPACE, TRUE },
    [ED_LSP_PREPARE_RENAME] = { "textDocument/prepareRename", POSITION, RESULT_PREPARE, FALSE },
    [ED_LSP_FORMAT] = { "textDocument/formatting", DOCUMENT, RESULT_FORMAT, FALSE },
    [ED_LSP_RANGE_FORMAT] = { "textDocument/rangeFormatting", RANGE, RESULT_FORMAT, FALSE },
    [ED_LSP_ON_TYPE_FORMAT] = { "textDocument/onTypeFormatting", POSITION, RESULT_FORMAT, FALSE },
    [ED_LSP_EXECUTE_COMMAND] = { "workspace/executeCommand", EXECUTE, RESULT_NONE, TRUE },
    [ED_LSP_SWITCH_SOURCE_HEADER] = { "textDocument/switchSourceHeader", DOCUMENT, RESULT_TEXT, FALSE },
};

static gboolean fail(GError **e, const char *message) { g_set_error_literal(e, g_quark_from_static_string("edit-lsp"), 1, message); return FALSE; }
static JsonNode *jobj(const char *fmt, ...) {
    JsonNode *n = json_node_new(JSON_NODE_OBJECT); JsonObject *o = json_object_new(); json_node_take_object(n, o);
    if (!fmt) return n;
    va_list ap; va_start(ap, fmt);
    for (const char *p = fmt; *p; p++) {
        const char *k = va_arg(ap, const char *);
        if (*p == 's') { const char *s = va_arg(ap, const char *); json_object_set_string_member(o, k, s ? s : ""); }
        else if (*p == 'i') json_object_set_int_member(o, k, va_arg(ap, int64_t));
        else if (*p == 'b') json_object_set_boolean_member(o, k, va_arg(ap, gboolean));
        else if (*p == 'n') { JsonNode *v = va_arg(ap, JsonNode *); if (v) json_object_set_member(o, k, v); }
        else if (*p == '0') json_object_set_null_member(o, k);
    }
    va_end(ap); return n;
}
JsonNode *ed_lsp_json_member(JsonNode *o, const char *key) { return o && JSON_NODE_HOLDS_OBJECT(o) ? json_object_get_member(json_node_get_object(o), key) : NULL; }
const char *ed_lsp_json_string(JsonNode *n) { return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : ""; }
static int64_t jint(JsonNode *n, int64_t fallback, gboolean *is_int) {
    gboolean ok = n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_INT64;
    if (is_int) *is_int = ok;
    return ok ? json_node_get_int(n) : fallback;
}
static gboolean truth(JsonNode *n) { return n && (JSON_NODE_HOLDS_OBJECT(n) || (JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_BOOLEAN && json_node_get_boolean(n))); }
static guint arr_len(JsonNode *a) { return a && JSON_NODE_HOLDS_ARRAY(a) ? json_array_get_length(json_node_get_array(a)) : 0; }
JsonNode *ed_lsp_json_parse(const char *text, gssize len, GError **error) {
    JsonParser *p = json_parser_new(); JsonNode *n = NULL;
    if (json_parser_load_from_data(p, text, len, error) && json_parser_get_root(p)) n = json_node_copy(json_parser_get_root(p));
    g_object_unref(p); return n;
}
static EdLspRange parse_range(JsonNode *n) {
    static const char *const ends[2] = {"start", "end"}; EdLspPosition ps[2];
    for (int i = 0; i < 2; i++) {
        JsonNode *p = ed_lsp_json_member(n, ends[i]); int64_t line = jint(ed_lsp_json_member(p, "line"), -1, NULL), ch = jint(ed_lsp_json_member(p, "character"), -1, NULL);
        ps[i] = (line >= 0 && line <= INT32_MAX && ch >= 0 && ch <= INT32_MAX) ? (EdLspPosition){ (uint32_t)line, (uint32_t)ch } : (EdLspPosition){ UINT32_MAX, UINT32_MAX };
    }
    EdLspRange r = {ps[0], ps[1]};
    if (r.end.line < r.start.line || (r.end.line == r.start.line && r.end.character < r.start.character)) r.start = r.end = (EdLspPosition){UINT32_MAX, UINT32_MAX};
    return r;
}

/* Walk UTF-8 boundaries once, with CRLF as one newline and non-BMP
 * characters as two UTF-16 code units. Neither representation may stop inside. */
static gboolean convert_position(const char *text, size_t *offset, EdLspPosition *target, gboolean from_byte) {
    if (!text || !offset || !target || !g_utf8_validate(text, -1, NULL)) return FALSE;
    EdLspPosition p = {0};
    for (size_t i = 0;;) {
        if (from_byte ? i == *offset : p.line == target->line && p.character == target->character) {
            if (from_byte) *target = p; else *offset = i;
            return TRUE;
        }
        if (!text[i] || (from_byte ? i > *offset :
            p.line > target->line || (p.line == target->line && p.character > target->character))) return FALSE;
        if (text[i] == '\r' || text[i] == '\n') {
            if (p.line == UINT32_MAX || (!from_byte && p.line == target->line)) return FALSE;
            i += text[i] == '\r' && text[i + 1] == '\n' ? 2 : 1;
            p.line++; p.character = 0;
        } else {
            unsigned units = g_utf8_get_char(text + i) > 0xffff ? 2 : 1;
            if (p.character > UINT32_MAX - units) return FALSE;
            p.character += units;
            i = (size_t)(g_utf8_next_char(text + i) - text);
        }
    }
}
gboolean ed_lsp_utf8_position(const char *text, size_t offset, EdLspPosition *out) {
    return convert_position(text, &offset, out, TRUE);
}
gboolean ed_lsp_position_utf8(const char *text, EdLspPosition target, size_t *out) {
    return convert_position(text, out, &target, FALSE);
}

static void free_symbol(EdLspSymbol *s) {
    g_free(s->name); g_free(s->detail); g_free(s->container_name); g_free(s->uri);
    for (guint i = 0; i < s->children->len; i++) free_symbol(g_ptr_array_index(s->children, i));
    g_ptr_array_unref(s->children); g_free(s);
}
static void free_owned(EdLspWorkspaceEdit *w, GPtrArray *diags, EdLspResult *r) {
    if (w) {
        for (guint i = 0; i < w->documents->len; i++) {
            EdLspDocumentEdit *d = g_ptr_array_index(w->documents, i);
            for (guint j = 0; j < d->edits->len; j++) { EdLspTextEdit *te = g_ptr_array_index(d->edits, j); g_free(te->new_text); g_free(te->annotation_id); g_free(te); }
            g_ptr_array_unref(d->edits); g_free(d->uri); g_free(d->old_uri); g_free(d->annotation_id); g_free(d);
        }
        for (guint i = 0; i < w->annotations->len; i++) { EdLspAnnotation *a = g_ptr_array_index(w->annotations, i); g_free(a->id); g_free(a->label); g_free(a->description); g_free(a); }
        g_ptr_array_unref(w->documents); g_ptr_array_unref(w->annotations); g_free(w);
    }
    if (diags) {
        for (guint i = 0; i < diags->len; i++) {
            EdLspDiagnostic *d = g_ptr_array_index(diags, i);
            g_free(d->message); g_free(d->source); g_free(d->code); g_free(d->code_uri); g_free(d->payload_json);
            for (guint j = 0; j < d->related->len; j++) { EdLspLocation *l = g_ptr_array_index(d->related, j); g_free(l->uri); g_free(l); }
            g_ptr_array_unref(d->related); g_ptr_array_unref(d->related_messages); g_free(d);
        }
        g_ptr_array_unref(diags);
    }
    if (!r) return;
    for (guint i = 0; r->items && i < r->items->len; i++) {
        gpointer p = g_ptr_array_index(r->items, i);
        switch (methods[r->method].result) {
        case RESULT_COMPLETION: {
            EdLspCompletion *c = p;
            g_free(c->label); g_free(c->detail); g_free(c->documentation); g_free(c->sort_text); g_free(c->filter_text);
            g_free(c->insert_text); g_free(c->command); g_free(c->command_arguments_json); g_free(c->payload_json);
            for (guint j = 0; j < c->additional_edits->len; j++) { EdLspTextEdit *te = g_ptr_array_index(c->additional_edits, j); g_free(te->new_text); g_free(te->annotation_id); g_free(te); }
            g_ptr_array_unref(c->additional_edits); g_free(c); break;
        }
        case RESULT_SIGNATURE: {
            EdLspSignature *s = p; g_free(s->label); g_free(s->documentation);
            for (guint j = 0; j < s->parameters->len; j++) { EdLspParameter *pr = g_ptr_array_index(s->parameters, j); g_free(pr->label); g_free(pr->documentation); g_free(pr); }
            g_ptr_array_unref(s->parameters); g_free(s); break;
        }
        case RESULT_LOCATION: g_free(((EdLspLocation *)p)->uri); g_free(p); break;
        case RESULT_SYMBOL: free_symbol(p); break;
        case RESULT_ACTION: {
            EdLspCodeAction *a = p; g_free(a->title); g_free(a->kind); g_free(a->disabled_reason);
            g_free(a->command); g_free(a->arguments_json); g_free(a->payload_json); free_owned(a->edit, a->diagnostics, NULL); g_free(a); break;
        }
        case RESULT_HIGHLIGHT: g_free(p); break;
        default: break;
        }
    }
    if (r->items) g_ptr_array_unref(r->items);
    g_free(r->text); free_owned(r->edit, NULL, NULL); g_free(r);
}
void ed_lsp_event_free(EdLspEvent *e) { if (e) { g_free(e->uri); g_free(e->message); free_owned(e->edit, e->diagnostics, e->result); g_free(e); } }

static GPtrArray *decode_text_edits(JsonNode *a) {
    GPtrArray *out = g_ptr_array_new();
    for (guint i = 0; i < arr_len(a); i++) {
        JsonNode *n = json_array_get_element(json_node_get_array(a), i), *text = ed_lsp_json_member(n, "newText");
        EdLspTextEdit *e = g_new0(EdLspTextEdit, 1); e->range = parse_range(ed_lsp_json_member(n, "range"));
        e->new_text = text && json_node_get_value_type(text) == G_TYPE_STRING ? g_strdup(ed_lsp_json_string(text)) : NULL;
        e->annotation_id = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "annotationId"))); g_ptr_array_add(out, e);
    }
    return out;
}
static EdLspWorkspaceEdit *workspace(JsonNode *n) {
    if (!n || !JSON_NODE_HOLDS_OBJECT(n)) return NULL;
    EdLspWorkspaceEdit *w = g_new0(EdLspWorkspaceEdit, 1);
    w->documents = g_ptr_array_new(); w->annotations = g_ptr_array_new();
    JsonNode *changes = ed_lsp_json_member(n, "changes");
    /* The specification gives documentChanges precedence when both occur. */
    if (!ed_lsp_json_member(n, "documentChanges") && changes && JSON_NODE_HOLDS_OBJECT(changes)) {
        GList *keys = json_object_get_members(json_node_get_object(changes));
        for (GList *k = keys; k; k = k->next) {
            EdLspDocumentEdit *d = g_new0(EdLspDocumentEdit, 1); d->uri = g_strdup(k->data); d->version = -1;
            JsonNode *edits = ed_lsp_json_member(changes, k->data);
            if (!JSON_NODE_HOLDS_ARRAY(edits)) d->kind = ED_LSP_EDIT_INVALID;
            d->edits = decode_text_edits(edits); g_ptr_array_add(w->documents, d);
        }
        g_list_free(keys);
    }
    JsonNode *a = ed_lsp_json_member(n, "documentChanges");
    for (guint i = 0; i < arr_len(a); i++) {
        JsonNode *v = json_array_get_element(json_node_get_array(a), i), *td = ed_lsp_json_member(v, "textDocument");
        EdLspDocumentEdit *d = g_new0(EdLspDocumentEdit, 1);
        d->uri = g_strdup(td ? ed_lsp_json_string(ed_lsp_json_member(td, "uri")) : ed_lsp_json_string(ed_lsp_json_member(v, "uri")));
        d->version = jint(ed_lsp_json_member(td, "version"), -1, NULL); d->annotation_id = g_strdup(ed_lsp_json_string(ed_lsp_json_member(v, "annotationId")));
        const char *kind = ed_lsp_json_string(ed_lsp_json_member(v, "kind"));
        if (!strcmp(kind, "create")) d->kind = ED_LSP_EDIT_CREATE;
        else if (!strcmp(kind, "rename")) d->kind = ED_LSP_EDIT_RENAME;
        else if (!strcmp(kind, "delete")) d->kind = ED_LSP_EDIT_DELETE;
        else if (*kind || !td || !JSON_NODE_HOLDS_ARRAY(ed_lsp_json_member(v, "edits"))) d->kind = ED_LSP_EDIT_INVALID;
        int resource = d->kind == ED_LSP_EDIT_CREATE || d->kind == ED_LSP_EDIT_RENAME || d->kind == ED_LSP_EDIT_DELETE;
        if (resource) {
            /* CreateFile, RenameFile, DeleteFile (LSP 3.17 "File Resource changes"):
             * create/rename take overwrite and ignoreIfExists, delete takes recursive and
             * ignoreIfNotExists. Missing URI or non-object/non-boolean option is malformed. */
            int del = d->kind == ED_LSP_EDIT_DELETE;
            d->version = -1; JsonNode *opts = ed_lsp_json_member(v, "options"); gboolean ok = !opts || JSON_NODE_HOLDS_OBJECT(opts);
            g_free(d->uri); d->uri = g_strdup(ed_lsp_json_string(ed_lsp_json_member(v, d->kind == ED_LSP_EDIT_RENAME ? "newUri" : "uri")));
            if (d->kind == ED_LSP_EDIT_RENAME) { d->old_uri = g_strdup(ed_lsp_json_string(ed_lsp_json_member(v, "oldUri"))); ok = ok && *d->old_uri; }
            const char *okeys[2] = { del ? "recursive" : "overwrite", del ? "ignoreIfNotExists" : "ignoreIfExists" };
            gboolean *odst[2] = { del ? &d->recursive : &d->overwrite, del ? &d->ignore_if_not_exists : &d->ignore_if_exists };
            for (int k = 0; k < 2 && ok; k++) {
                JsonNode *ov = ed_lsp_json_member(opts, okeys[k]); *odst[k] = FALSE;
                if (ov) { if (!JSON_NODE_HOLDS_VALUE(ov) || json_node_get_value_type(ov) != G_TYPE_BOOLEAN) ok = FALSE; else *odst[k] = json_node_get_boolean(ov); }
            }
            if (!ok || !*d->uri) d->kind = ED_LSP_EDIT_INVALID;
        } else {
            JsonNode *vn = ed_lsp_json_member(td, "version"); gboolean is_int = FALSE; jint(vn, -1, &is_int);
            if (vn && !JSON_NODE_HOLDS_NULL(vn) && (!is_int || d->version < 0 || d->version > INT32_MAX)) { d->kind = ED_LSP_EDIT_INVALID; d->version = -2; }
        }
        d->edits = decode_text_edits(resource ? NULL : ed_lsp_json_member(v, "edits")); g_ptr_array_add(w->documents, d);
    }
    JsonNode *annotations = ed_lsp_json_member(n, "changeAnnotations");
    if (annotations && JSON_NODE_HOLDS_OBJECT(annotations)) {
        GList *keys = json_object_get_members(json_node_get_object(annotations));
        for (GList *k = keys; k; k = k->next) {
            JsonNode *v = ed_lsp_json_member(annotations, k->data); EdLspAnnotation *x = g_new0(EdLspAnnotation, 1);
            x->id = g_strdup(k->data); x->label = g_strdup(ed_lsp_json_string(ed_lsp_json_member(v, "label"))); x->description = g_strdup(ed_lsp_json_string(ed_lsp_json_member(v, "description")));
            x->needs_confirmation = truth(ed_lsp_json_member(v, "needsConfirmation")); g_ptr_array_add(w->annotations, x);
        }
        g_list_free(keys);
    }
    return w;
}
typedef struct { size_t start, end; guint index; const char *text; } OffsetEdit;
static gint compare_edit(gconstpointer aa, gconstpointer bb) {
    const OffsetEdit *a = aa, *b = bb;
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    return a->index < b->index ? -1 : a->index != b->index;
}
char *ed_lsp_apply_text_edits(const char *text, int64_t version, const EdLspDocumentEdit *edit, GError **error) {
    if (!text || !g_utf8_validate(text, -1, NULL) || !edit || !edit->edits || edit->kind != ED_LSP_EDIT_TEXT || edit->version < -1 || (edit->version >= 0 && edit->version != version)) { fail(error, _("Invalid or stale text edit")); return NULL; }
    GArray *a = g_array_new(FALSE, FALSE, sizeof(OffsetEdit));
    for (guint i = 0; i < edit->edits->len; i++) {
        EdLspTextEdit *e = g_ptr_array_index(edit->edits, i); OffsetEdit o = {.index = i, .text = e->new_text};
        if (!e->new_text || !g_utf8_validate(e->new_text, -1, NULL) || !ed_lsp_position_utf8(text, e->range.start, &o.start) || !ed_lsp_position_utf8(text, e->range.end, &o.end) || o.end < o.start) { g_array_unref(a); fail(error, _("Invalid text edit range or UTF-8")); return NULL; }
        g_array_append_val(a, o);
    }
    g_array_sort(a, compare_edit); GString *out = g_string_new(NULL); size_t cursor = 0;
    for (guint i = 0; i < a->len; i++) {
        OffsetEdit *e = &g_array_index(a, OffsetEdit, i);
        if (e->start < cursor) { g_string_free(out, TRUE); g_array_unref(a); fail(error, _("Overlapping text edits")); return NULL; }
        g_string_append_len(out, text + cursor, e->start - cursor); g_string_append(out, e->text); cursor = e->end;
    }
    g_string_append(out, text + cursor); g_array_unref(a); return g_string_free(out, FALSE);
}

static EdLspSymbol *symbol(JsonNode *n, const char *uri, unsigned depth) {
    EdLspSymbol *s = g_new0(EdLspSymbol, 1); s->name = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "name"))); s->detail = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "detail")));
    s->container_name = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "containerName"))); s->kind = (int)jint(ed_lsp_json_member(n, "kind"), 0, NULL); s->deprecated = truth(ed_lsp_json_member(n, "deprecated"));
    JsonNode *loc = ed_lsp_json_member(n, "location"); s->uri = g_strdup(loc ? ed_lsp_json_string(ed_lsp_json_member(loc, "uri")) : uri);
    s->range = parse_range(ed_lsp_json_member(loc ? loc : n, "range")); s->selection_range = ed_lsp_json_member(n, "selectionRange") ? parse_range(ed_lsp_json_member(n, "selectionRange")) : s->range;
    s->children = g_ptr_array_new(); JsonNode *a = ed_lsp_json_member(n, "children");
    if (depth < 128) for (guint i = 0; i < arr_len(a); i++) g_ptr_array_add(s->children, symbol(json_array_get_element(json_node_get_array(a), i), uri, depth + 1));
    return s;
}
static GPtrArray *decode_diagnostics(JsonNode *a) {
    GPtrArray *out = g_ptr_array_new();
    for (guint i = 0; i < arr_len(a); i++) {
        JsonNode *n = json_array_get_element(json_node_get_array(a), i), *code = ed_lsp_json_member(n, "code"), *tags = ed_lsp_json_member(n, "tags"), *rel = ed_lsp_json_member(n, "relatedInformation");
        EdLspDiagnostic *d = g_new0(EdLspDiagnostic, 1); d->range = parse_range(ed_lsp_json_member(n, "range"));
        d->message = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "message"))); d->source = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "source"))); d->severity = (int)jint(ed_lsp_json_member(n, "severity"), 0, NULL);
        gboolean code_int = FALSE; int64_t code_num = jint(code, 0, &code_int);
        d->code = code_int ? g_strdup_printf("%" G_GINT64_FORMAT, code_num) : g_strdup(ed_lsp_json_string(code));
        d->code_uri = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ed_lsp_json_member(n, "codeDescription"), "href"))); d->payload_json = json_to_string(n, FALSE);
        for (guint j = 0; j < arr_len(tags); j++) { int64_t t = jint(json_array_get_element(json_node_get_array(tags), j), 0, NULL); d->unnecessary |= t == 1; d->deprecated |= t == 2; }
        d->related = g_ptr_array_new(); d->related_messages = g_ptr_array_new_with_free_func(g_free);
        for (guint j = 0; j < arr_len(rel); j++) {
            JsonNode *ri = json_array_get_element(json_node_get_array(rel), j), *ln = ed_lsp_json_member(ri, "location");
            EdLspLocation *l = g_new0(EdLspLocation, 1); l->uri = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ln, "uri"))); l->range = l->selection_range = parse_range(ed_lsp_json_member(ln, "range"));
            g_ptr_array_add(d->related, l); g_ptr_array_add(d->related_messages, g_strdup(ed_lsp_json_string(ed_lsp_json_member(ri, "message"))));
        }
        g_ptr_array_add(out, d);
    }
    return out;
}
static char *documentation(JsonNode *n, gboolean *markdown) {
    if (n && JSON_NODE_HOLDS_OBJECT(n)) { *markdown = !strcmp(ed_lsp_json_string(ed_lsp_json_member(n, "kind")), "markdown") || *ed_lsp_json_string(ed_lsp_json_member(n, "language")); return g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "value"))); }
    return g_strdup(ed_lsp_json_string(n));
}
static void document_free(gpointer p) { Document *d = p; g_free(d->uri); g_free(d->language); g_free(d->text); g_free(d); }
static void pending_free(gpointer p) { Pending *r = p; g_free(r->uri); g_free(r); }
static void apply_free(gpointer p) { ApplyRequest *a = p; json_node_free(a->id); g_free(a); }
static void queue_event(EdLsp *c, EdLspEvent *e) {
    /* A caller that never drains events must not exhaust memory indefinitely. */
    if (c->events.length >= EVENT_LIMIT) { ed_lsp_event_free(e); c->overflow = TRUE; return; }
    g_queue_push_tail(&c->events, e);
}
static void result_event(EdLsp *c, Pending *p, EdLspStatus status, const char *message, int code, JsonNode *n) {
    if (p->method < 0) return;
    EdLspEvent *e = g_new0(EdLspEvent, 1); e->kind = ED_LSP_EVENT_RESULT; e->id = p->id; e->status = status; e->uri = g_strdup(p->uri);
    e->version = p->version; e->revision = p->revision; e->message = g_strdup(message); e->error_code = code;
    EdLspResult *r = g_new0(EdLspResult, 1); r->method = (EdLspMethod)p->method; r->active_signature = r->active_parameter = -1;
    enum result_family fam = methods[r->method].result;
    gboolean is_resolve = methods[r->method].shape == RESOLVE;
    gboolean one = n && JSON_NODE_HOLDS_OBJECT(n) && (is_resolve || fam == RESULT_LOCATION);
    JsonNode *list = fam == RESULT_COMPLETION && !is_resolve && ed_lsp_json_member(n, "items") ? ed_lsp_json_member(n, "items") : n;
    guint cnt = one ? 1 : is_resolve ? 0 : arr_len(list);
    if (status == ED_LSP_OK) {
        if (fam == RESULT_COMPLETION || fam == RESULT_SIGNATURE || fam == RESULT_LOCATION ||
            fam == RESULT_SYMBOL || fam == RESULT_ACTION || fam == RESULT_HIGHLIGHT) r->items = g_ptr_array_new();
        switch (fam) {
        case RESULT_COMPLETION: {
            JsonNode *defaults = is_resolve ? NULL : ed_lsp_json_member(n, "itemDefaults");
            r->incomplete = truth(ed_lsp_json_member(n, "isIncomplete"));
            for (guint i = 0; i < cnt; i++) {
                JsonNode *ci = one ? n : json_array_get_element(json_node_get_array(list), i);
                EdLspCompletion *it = g_new0(EdLspCompletion, 1); it->label = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ci, "label"))); it->detail = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ci, "detail")));
                it->documentation = documentation(ed_lsp_json_member(ci, "documentation"), &it->documentation_markdown);
                it->sort_text = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ci, "sortText"))); it->filter_text = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ci, "filterText")));
                JsonNode *te = ed_lsp_json_member(ci, "textEdit"), *dr = ed_lsp_json_member(defaults, "editRange"), *er = te ? te : dr;
                it->insert_text = g_strdup(te ? ed_lsp_json_string(ed_lsp_json_member(te, "newText")) : ed_lsp_json_member(ci, "textEditText") ? ed_lsp_json_string(ed_lsp_json_member(ci, "textEditText")) : ed_lsp_json_member(ci, "insertText") ? ed_lsp_json_string(ed_lsp_json_member(ci, "insertText")) : it->label);
                it->kind = (int)jint(ed_lsp_json_member(ci, "kind"), 0, NULL); it->preselect = truth(ed_lsp_json_member(ci, "preselect")); it->deprecated = truth(ed_lsp_json_member(ci, "deprecated"));
                it->snippet = jint(ed_lsp_json_member(ci, "insertTextFormat"), jint(ed_lsp_json_member(defaults, "insertTextFormat"), 1, NULL), NULL) == 2;
                it->has_edit = er != NULL;
                if (er) {
                    it->has_insert_range = ed_lsp_json_member(er, "insert") != NULL;
                    it->edit_range = parse_range(it->has_insert_range ? ed_lsp_json_member(er, "replace") : te ? ed_lsp_json_member(te, "range") : dr);
                    it->insert_range = parse_range(ed_lsp_json_member(er, "insert"));
                }
                it->additional_edits = decode_text_edits(ed_lsp_json_member(ci, "additionalTextEdits"));
                JsonNode *cmd = ed_lsp_json_member(ci, "command"), *args = ed_lsp_json_member(cmd, "arguments");
                it->command = g_strdup(ed_lsp_json_string(ed_lsp_json_member(cmd, "command"))); it->command_arguments_json = args ? json_to_string(args, FALSE) : g_strdup("[]");
                JsonNode *payload = json_node_copy(ci);
                if (!ed_lsp_json_member(payload, "data") && ed_lsp_json_member(defaults, "data")) json_object_set_member(json_node_get_object(payload), "data", json_node_copy(ed_lsp_json_member(defaults, "data")));
                it->payload_json = json_to_string(payload, FALSE); json_node_free(payload); g_ptr_array_add(r->items, it);
            } break;
        }
        case RESULT_SIGNATURE: {
            JsonNode *sigs = ed_lsp_json_member(n, "signatures");
            for (guint i = 0; i < arr_len(sigs); i++) {
                JsonNode *sn = json_array_get_element(json_node_get_array(sigs), i), *pa = ed_lsp_json_member(sn, "parameters");
                EdLspSignature *s = g_new0(EdLspSignature, 1); s->label = g_strdup(ed_lsp_json_string(ed_lsp_json_member(sn, "label")));
                s->documentation = documentation(ed_lsp_json_member(sn, "documentation"), &s->documentation_markdown);
                s->active_parameter = (int)jint(ed_lsp_json_member(sn, "activeParameter"), -1, NULL); s->parameters = g_ptr_array_new();
                for (guint j = 0; j < arr_len(pa); j++) {
                    JsonNode *v = json_array_get_element(json_node_get_array(pa), j), *label = ed_lsp_json_member(v, "label"); EdLspParameter *pr = g_new0(EdLspParameter, 1);
                    pr->label = g_strdup(ed_lsp_json_string(label)); pr->has_label_offsets = arr_len(label) == 2;
                    if (pr->has_label_offsets) { JsonArray *la = json_node_get_array(label); pr->label_start = (uint32_t)jint(json_array_get_element(la, 0), 0, NULL); pr->label_end = (uint32_t)jint(json_array_get_element(la, 1), 0, NULL); }
                    pr->documentation = documentation(ed_lsp_json_member(v, "documentation"), &pr->documentation_markdown); g_ptr_array_add(s->parameters, pr);
                }
                g_ptr_array_add(r->items, s);
            }
            r->active_signature = (int)jint(ed_lsp_json_member(n, "activeSignature"), 0, NULL); r->active_parameter = (int)jint(ed_lsp_json_member(n, "activeParameter"), 0, NULL); break;
        }
        case RESULT_HOVER: {
            JsonNode *contents = ed_lsp_json_member(n, "contents"); GString *text = g_string_new(NULL);
            gboolean is_arr = contents && JSON_NODE_HOLDS_ARRAY(contents);
            for (guint i = 0, hc = is_arr ? arr_len(contents) : 1; i < hc; i++) {
                gboolean md = FALSE;
                char *s = documentation(is_arr ? json_array_get_element(json_node_get_array(contents), i) : contents, &md);
                if (i) g_string_append(text, "\n\n");
                g_string_append(text, s); g_free(s); r->markdown |= md;
            }
            r->text = g_string_free(text, FALSE); r->has_range = ed_lsp_json_member(n, "range") != NULL; r->range = parse_range(ed_lsp_json_member(n, "range")); break;
        }
        case RESULT_LOCATION:
            for (guint i = 0; i < cnt; i++) {
                JsonNode *ln = one ? n : json_array_get_element(json_node_get_array(list), i); gboolean link = ed_lsp_json_member(ln, "targetUri") != NULL;
                EdLspLocation *l = g_new0(EdLspLocation, 1); l->uri = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ln, link ? "targetUri" : "uri")));
                l->range = parse_range(ed_lsp_json_member(ln, link ? "targetRange" : "range"));
                l->selection_range = link ? parse_range(ed_lsp_json_member(ln, "targetSelectionRange")) : l->range;
                l->has_origin = ed_lsp_json_member(ln, "originSelectionRange") != NULL; l->origin_range = parse_range(ed_lsp_json_member(ln, "originSelectionRange"));
                g_ptr_array_add(r->items, l);
            } break;
        case RESULT_SYMBOL:
            for (guint i = 0; i < cnt; i++) g_ptr_array_add(r->items, symbol(json_array_get_element(json_node_get_array(list), i), p->uri, 0));
            break;
        case RESULT_ACTION:
            for (guint i = 0; i < cnt; i++) {
                JsonNode *an = one ? n : json_array_get_element(json_node_get_array(list), i);
                EdLspCodeAction *a = g_new0(EdLspCodeAction, 1); a->title = g_strdup(ed_lsp_json_string(ed_lsp_json_member(an, "title"))); a->kind = g_strdup(ed_lsp_json_string(ed_lsp_json_member(an, "kind")));
                a->disabled_reason = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ed_lsp_json_member(an, "disabled"), "reason"))); a->preferred = truth(ed_lsp_json_member(an, "isPreferred")); a->edit = workspace(ed_lsp_json_member(an, "edit"));
                JsonNode *cn = ed_lsp_json_member(an, "command"), *cmd = cn && JSON_NODE_HOLDS_OBJECT(cn) ? cn : an, *args = ed_lsp_json_member(cmd, "arguments");
                a->command = g_strdup(ed_lsp_json_string(ed_lsp_json_member(cmd, "command"))); a->arguments_json = args ? json_to_string(args, FALSE) : g_strdup("[]");
                a->payload_json = json_to_string(an, FALSE); a->diagnostics = decode_diagnostics(ed_lsp_json_member(an, "diagnostics")); g_ptr_array_add(r->items, a);
            } break;
        case RESULT_WORKSPACE: r->edit = workspace(n); break;
        case RESULT_FORMAT: {
            r->edit = g_new0(EdLspWorkspaceEdit, 1); r->edit->documents = g_ptr_array_new(); r->edit->annotations = g_ptr_array_new();
            EdLspDocumentEdit *d = g_new0(EdLspDocumentEdit, 1); d->uri = g_strdup(p->uri); d->version = p->version;
            d->edits = decode_text_edits(n); g_ptr_array_add(r->edit->documents, d); break;
        }
        case RESULT_PREPARE:
            r->has_range = n && JSON_NODE_HOLDS_OBJECT(n) && !truth(ed_lsp_json_member(n, "defaultBehavior"));
            r->range = parse_range(ed_lsp_json_member(n, "range") ? ed_lsp_json_member(n, "range") : n); r->text = g_strdup(ed_lsp_json_string(ed_lsp_json_member(n, "placeholder"))); break;
        case RESULT_HIGHLIGHT:
            for (guint i = 0; i < cnt; i++) {
                JsonNode *hi = json_array_get_element(json_node_get_array(list), i);
                EdLspHighlight *h = g_new0(EdLspHighlight, 1); h->range = parse_range(ed_lsp_json_member(hi, "range")); h->kind = (int)jint(ed_lsp_json_member(hi, "kind"), 1, NULL); g_ptr_array_add(r->items, h);
            } break;
        case RESULT_TEXT: r->text = g_strdup(ed_lsp_json_string(n)); break;
        case RESULT_NONE: break;
        }
    }
    e->result = r;
    queue_event(c, e);
}
/* Queued events of kind (only uri's, unless uri is NULL) dropped unread. */
static void drop_events(EdLsp *c, EdLspEventKind kind, const char *uri) {
    for (GList *l = c->events.head; l;) {
        GList *next = l->next; EdLspEvent *e = l->data;
        if (e->kind == kind && (!uri || !g_strcmp0(e->uri, uri))) { g_queue_delete_link(&c->events, l); ed_lsp_event_free(e); }
        l = next;
    }
}
static void close_pipes(EdLsp *c) {
    int *fds[] = { &c->in_fd, &c->out_fd, &c->err_fd };
    for (size_t i = 0; i < G_N_ELEMENTS(fds); i++) { if (*fds[i] >= 0) close(*fds[i]); *fds[i] = -1; }
}
static void state_event(EdLsp *c, EdLspState state, const char *message) {
    c->state = state;
    EdLspEvent *e = g_new0(EdLspEvent, 1); e->kind = ED_LSP_EVENT_STATE; e->state = state; e->message = g_strdup(message);
    queue_event(c, e);
}
static void abort_client(EdLsp *c, const char *message) {
    if (c->state == ED_LSP_FAILED || c->state == ED_LSP_EXITED) return;
    GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, c->pending);
    while (g_hash_table_iter_next(&it, NULL, &value)) { result_event(c, value, ED_LSP_TRANSPORT_ERROR, message, 0, NULL); g_hash_table_iter_remove(&it); }
    if (c->pid > 0) { kill(-c->pid, SIGKILL); kill(c->pid, SIGKILL); }
    g_hash_table_remove_all(c->applies); close_pipes(c);
    state_event(c, ED_LSP_FAILED, message);
}
static gboolean rpc(EdLsp *c, const char *method, JsonNode *id, const char *field, JsonNode *payload) {
    JsonNode *message = jobj("s", "jsonrpc", "2.0");
    JsonObject *o = json_node_get_object(message);
    if (method) json_object_set_string_member(o, "method", method);
    if (id) json_object_set_member(o, "id", id);
    if (field) json_object_set_member(o, field, payload ? payload : json_node_new(JSON_NODE_NULL));
    if (c->state == ED_LSP_FAILED || c->state == ED_LSP_EXITED) { json_node_free(message); return FALSE; }
    char *text = json_to_string(message, FALSE); size_t len = strlen(text); json_node_free(message);
    if (len > c->max_message || c->output->len - c->written + len > c->max_message * 2) { g_free(text); abort_client(c, _("LSP output queue limit exceeded")); return FALSE; }
    if (c->written) { g_byte_array_remove_range(c->output, 0, (guint)c->written); c->written = 0; }
    char header[80]; int h = g_snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", len);
    g_byte_array_append(c->output, (guint8 *)header, (guint)h); g_byte_array_append(c->output, (guint8 *)text, (guint)len); g_free(text); return TRUE;
}
static JsonNode *position_node(EdLspPosition p) {
    return jobj("ii", "line", (int64_t)p.line, "character", (int64_t)p.character);
}
static uint64_t request_node(EdLsp *c, int method, const char *name, JsonNode *params, Document *d) {
    Pending *p = g_new0(Pending, 1); p->id = ++c->next_id; p->method = method; p->deadline = base_monotonic_ms() + c->timeout_ms;
    p->uri = d ? g_strdup(d->uri) : NULL; p->version = d ? d->version : -1; p->revision = c->revision;
    uint64_t id = p->id;
    if (!rpc(c, name, json_node_init_int(json_node_alloc(), (int64_t)id), "params", params)) { pending_free(p); return 0; }
    g_hash_table_insert(c->pending, &p->id, p); return id;
}
static gboolean send_open(EdLsp *c, Document *d) {
    if (!c->open_close) { d->sent = TRUE; return TRUE; }
    JsonNode *td = jobj("siss", "uri", d->uri, "version", d->version, "languageId", d->language, "text", d->text);
    d->sent = rpc(c, "textDocument/didOpen", NULL, "params", jobj("n", "textDocument", td)); return d->sent;
}
static void dispatch(EdLsp *c, JsonNode *message) {
    if (!JSON_NODE_HOLDS_OBJECT(message) || strcmp(ed_lsp_json_string(ed_lsp_json_member(message, "jsonrpc")), "2.0")) { abort_client(c, _("Invalid JSON-RPC message")); return; }
    const char *method = ed_lsp_json_string(ed_lsp_json_member(message, "method")); JsonNode *id = ed_lsp_json_member(message, "id"), *params = ed_lsp_json_member(message, "params");
    if (*method && id) {
        JsonNode *res = NULL; int err_code = 0; const char *err_msg = NULL;
        if (!strcmp(method, "workspace/configuration")) {
            res = json_node_new(JSON_NODE_ARRAY); JsonArray *ja = json_array_new(); json_node_take_array(res, ja);
            JsonNode *items = ed_lsp_json_member(params, "items");
            for (guint i = 0; i < arr_len(items); i++) {
                JsonNode *v = c->settings; const char *section = ed_lsp_json_string(ed_lsp_json_member(json_array_get_element(json_node_get_array(items), i), "section"));
                char **parts = g_strsplit(section, ".", -1);
                if (*section) for (guint k = 0; parts[k] && v; k++) v = ed_lsp_json_member(v, parts[k]);
                json_array_add_element(ja, v ? json_node_copy(v) : json_node_new(JSON_NODE_NULL)); g_strfreev(parts);
            }
        } else if (!strcmp(method, "workspace/applyEdit")) {
            if (g_hash_table_size(c->applies) >= PENDING_LIMIT || c->state != ED_LSP_READY) { err_code = -32603; err_msg = "Editor is not accepting workspace edits"; }
            else {
                ApplyRequest *a = g_new0(ApplyRequest, 1); a->token = ++c->next_id; a->id = json_node_copy(id); a->deadline = base_monotonic_ms() + c->timeout_ms;
                g_hash_table_insert(c->applies, &a->token, a);
                EdLspEvent *e = g_new0(EdLspEvent, 1); e->kind = ED_LSP_EVENT_APPLY_EDIT; e->id = a->token; e->revision = c->revision;
                e->edit = workspace(ed_lsp_json_member(params, "edit")); e->message = g_strdup(ed_lsp_json_string(ed_lsp_json_member(params, "label"))); queue_event(c, e);
                return;
            }
        } else if (!strcmp(method, "workspace/workspaceFolders") || !strcmp(method, "window/workDoneProgress/create") ||
                   !strcmp(method, "window/showMessageRequest")) {
            res = json_node_new(JSON_NODE_NULL);
        } else { err_code = -32601; err_msg = "Client method is not supported"; }
        rpc(c, NULL, json_node_copy(id), err_code ? "error" : "result",
            err_code ? jobj("is", "code", (int64_t)err_code, "message", err_msg) : res);
        return;
    }
    if (*method) {
        if (!strcmp(method, "textDocument/publishDiagnostics")) {
            const char *uri = ed_lsp_json_string(ed_lsp_json_member(params, "uri")); Document *d = g_hash_table_lookup(c->documents, uri);
            int64_t version = jint(ed_lsp_json_member(params, "version"), -1, NULL);
            if (!d || (version >= 0 && version != d->version)) return;
            drop_events(c, ED_LSP_EVENT_DIAGNOSTICS, uri);
            EdLspEvent *e = g_new0(EdLspEvent, 1); e->kind = ED_LSP_EVENT_DIAGNOSTICS; e->uri = g_strdup(uri); e->version = version; e->revision = c->revision;
            e->diagnostics = decode_diagnostics(ed_lsp_json_member(params, "diagnostics")); queue_event(c, e);
        } else if (!strcmp(method, "window/logMessage") || !strcmp(method, "window/showMessage")) {
            EdLspEvent *e = g_new0(EdLspEvent, 1); e->kind = ED_LSP_EVENT_MESSAGE; e->message = g_strdup(ed_lsp_json_string(ed_lsp_json_member(params, "message"))); e->error_code = (int)jint(ed_lsp_json_member(params, "type"), 0, NULL); queue_event(c, e);
        }
        return;
    }
    gboolean id_int = FALSE; uint64_t key = (uint64_t)jint(id, 0, &id_int);
    if (!id_int) return;
    Pending *p = g_hash_table_lookup(c->pending, &key); if (!p) return;
    /* Steal before callbacks that can abort the client and clear the table. */
    g_hash_table_steal(c->pending, &key); JsonNode *err = ed_lsp_json_member(message, "error"), *result = ed_lsp_json_member(message, "result");
    if ((!err && !result) || (err && result)) { pending_free(p); abort_client(c, _("Invalid JSON-RPC response")); return; }
    if (p->method == INTERNAL_INITIALIZE) {
        if (err || !result) abort_client(c, _("Language server initialization failed"));
        else {
            JsonNode *caps = ed_lsp_json_member(result, "capabilities"), *encoding = ed_lsp_json_member(caps, "positionEncoding");
            if (!caps || (*ed_lsp_json_string(encoding) && strcmp(ed_lsp_json_string(encoding), "utf-16"))) { abort_client(c, _("Server did not negotiate UTF-16 positions")); pending_free(p); return; }
            static const struct { size_t off; const char *key, *sub; } cap_map[] = {
                { offsetof(EdLspCapabilities, completion), "completionProvider", NULL }, { offsetof(EdLspCapabilities, signature), "signatureHelpProvider", NULL }, { offsetof(EdLspCapabilities, hover), "hoverProvider", NULL }, { offsetof(EdLspCapabilities, definition), "definitionProvider", NULL },
                { offsetof(EdLspCapabilities, declaration), "declarationProvider", NULL }, { offsetof(EdLspCapabilities, type_definition), "typeDefinitionProvider", NULL }, { offsetof(EdLspCapabilities, implementation), "implementationProvider", NULL }, { offsetof(EdLspCapabilities, references), "referencesProvider", NULL },
                { offsetof(EdLspCapabilities, document_symbols), "documentSymbolProvider", NULL }, { offsetof(EdLspCapabilities, workspace_symbols), "workspaceSymbolProvider", NULL }, { offsetof(EdLspCapabilities, highlight), "documentHighlightProvider", NULL }, { offsetof(EdLspCapabilities, code_action), "codeActionProvider", NULL },
                { offsetof(EdLspCapabilities, rename), "renameProvider", NULL }, { offsetof(EdLspCapabilities, formatting), "documentFormattingProvider", NULL }, { offsetof(EdLspCapabilities, range_formatting), "documentRangeFormattingProvider", NULL }, { offsetof(EdLspCapabilities, on_type_formatting), "documentOnTypeFormattingProvider", NULL },
                { offsetof(EdLspCapabilities, prepare_rename), "renameProvider", "prepareProvider" }, { offsetof(EdLspCapabilities, completion_resolve), "completionProvider", "resolveProvider" }, { offsetof(EdLspCapabilities, action_resolve), "codeActionProvider", "resolveProvider" },
            };
            for (size_t i = 0; i < G_N_ELEMENTS(cap_map); i++) { JsonNode *v = ed_lsp_json_member(caps, cap_map[i].key); *(gboolean *)((char *)&c->caps + cap_map[i].off) = truth(cap_map[i].sub ? ed_lsp_json_member(v, cap_map[i].sub) : v); }
            static const struct { size_t off; const char *prov, *first, *list; } trig_map[] = {
                { offsetof(EdLspCapabilities, completion_triggers), "completionProvider", NULL, "triggerCharacters" },
                { offsetof(EdLspCapabilities, signature_triggers), "signatureHelpProvider", NULL, "triggerCharacters" },
                { offsetof(EdLspCapabilities, signature_retriggers), "signatureHelpProvider", NULL, "retriggerCharacters" },
                { offsetof(EdLspCapabilities, format_triggers), "documentOnTypeFormattingProvider", "firstTriggerCharacter", "moreTriggerCharacter" },
            };
            for (size_t i = 0; i < G_N_ELEMENTS(trig_map); i++) {
                JsonNode *pv = ed_lsp_json_member(caps, trig_map[i].prov), *la = ed_lsp_json_member(pv, trig_map[i].list);
                GString *s = g_string_new(trig_map[i].first ? ed_lsp_json_string(ed_lsp_json_member(pv, trig_map[i].first)) : NULL);
                for (guint j = 0; j < arr_len(la); j++) g_string_append(s, ed_lsp_json_string(json_array_get_element(json_node_get_array(la), j)));
                *(char **)((char *)&c->caps + trig_map[i].off) = g_string_free(s, FALSE);
            }
            c->caps.server_name = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ed_lsp_json_member(result, "serverInfo"), "name"))); c->caps.server_version = g_strdup(ed_lsp_json_string(ed_lsp_json_member(ed_lsp_json_member(result, "serverInfo"), "version")));
            JsonNode *sync = ed_lsp_json_member(caps, "textDocumentSync"); gboolean sync_int = FALSE;
            c->caps.sync_kind = (int)jint(sync, jint(ed_lsp_json_member(sync, "change"), 0, NULL), &sync_int);
            if (c->caps.sync_kind < 0 || c->caps.sync_kind > 2) { abort_client(c, _("Invalid text document synchronization capability")); pending_free(p); return; }
            c->open_close = sync_int ? c->caps.sync_kind != 0 : truth(ed_lsp_json_member(sync, "openClose"));
            JsonNode *save = ed_lsp_json_member(sync, "save"); c->save_supported = truth(save); c->save_text = truth(ed_lsp_json_member(save, "includeText"));
            gboolean ok = rpc(c, "initialized", NULL, "params", jobj(NULL)) &&
                          (!c->settings || rpc(c, "workspace/didChangeConfiguration", NULL, "params", jobj("n", "settings", json_node_copy(c->settings))));
            GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, c->documents);
            while (ok && g_hash_table_iter_next(&it, NULL, &value)) ok = send_open(c, value);
            if (ok) state_event(c, ED_LSP_READY, _("Language server initialized"));
        }
    } else if (p->method == INTERNAL_SHUTDOWN) {
        rpc(c, "exit", NULL, NULL, NULL); c->stop_deadline = base_monotonic_ms() + c->shutdown_ms;
    } else {
        Document *d = p->uri ? g_hash_table_lookup(c->documents, p->uri) : NULL;
        gboolean stale = (p->uri && (!d || d->version != p->version)) || (methods[p->method].workspace_revision && p->revision != c->revision);
        result_event(c, p, stale ? ED_LSP_STALE : err ? ED_LSP_SERVER_ERROR : ED_LSP_OK,
                     err ? ed_lsp_json_string(ed_lsp_json_member(err, "message")) : stale ? _("Document changed while request was pending") : NULL,
                     (int)jint(ed_lsp_json_member(err, "code"), 0, NULL), result);
    }
    pending_free(p);
}
static gboolean valid_wire_value(JsonNode *n, unsigned depth) {
    if (!n || depth > 128) return FALSE;
    if (JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING) return g_utf8_validate(json_node_get_string(n), -1, NULL);
    if (JSON_NODE_HOLDS_ARRAY(n)) {
        for (guint i = 0; i < arr_len(n); i++) if (!valid_wire_value(json_array_get_element(json_node_get_array(n), i), depth + 1)) return FALSE;
    } else if (JSON_NODE_HOLDS_OBJECT(n)) {
        GList *keys = json_object_get_members(json_node_get_object(n)); gboolean ok = TRUE;
        for (GList *k = keys; k && ok; k = k->next) ok = valid_wire_value(ed_lsp_json_member(n, k->data), depth + 1);
        g_list_free(keys); return ok;
    }
    return TRUE;
}
static void child_setup(gpointer unused) { (void)unused; setpgid(0, 0); }
EdLsp *ed_lsp_new(const EdLspConfig *config, GError **error) {
    if (!config || !config->argv || !config->argv[0] || !*config->argv[0]) { fail(error, _("Language server command is required")); return NULL; }
    EdLsp *c = g_new0(EdLsp, 1); c->in_fd = c->out_fd = c->err_fd = -1; c->state = ED_LSP_STARTING;
    c->documents = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, document_free);
    c->pending = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, pending_free);
    c->applies = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, apply_free);
    c->input = g_byte_array_new(); c->output = g_byte_array_new(); c->stderr_text = g_string_new(NULL);
    c->timeout_ms = config->request_timeout_ms ? MIN(config->request_timeout_ms, 600000U) : 10000;
    c->shutdown_ms = config->shutdown_timeout_ms ? MIN(config->shutdown_timeout_ms, 10000U) : 1500;
    c->max_message = config->max_message_bytes ? CLAMP(config->max_message_bytes, 1024, 64 * 1024 * 1024) : 16 * 1024 * 1024;
    JsonNode *options = NULL;
    if ((config->initialization_options_json && !(options = ed_lsp_json_parse(config->initialization_options_json, -1, error))) ||
        (config->settings_json && !(c->settings = ed_lsp_json_parse(config->settings_json, -1, error))) ||
        !g_spawn_async_with_pipes(config->cwd, (char **)config->argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                                  child_setup, NULL, &c->pid, &c->in_fd, &c->out_fd, &c->err_fd, error)) {
        if (options) json_node_free(options);
        ed_lsp_free(c); return NULL;
    }
    int fds[] = { c->in_fd, c->out_fd, c->err_fd };
    for (size_t i = 0; i < G_N_ELEMENTS(fds); i++) {
        int flags = fcntl(fds[i], F_GETFL); if (flags >= 0) fcntl(fds[i], F_SETFL, flags | O_NONBLOCK);
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    }
    /* Advertise only data we decode and policies the editor can enforce. */
    const char *cap_json = "{\"general\":{\"positionEncodings\":[\"utf-16\"]},\"workspace\":{\"applyEdit\":true,\"configuration\":true,\"workspaceEdit\":{\"documentChanges\":true,\"resourceOperations\":[\"create\",\"rename\",\"delete\"],\"failureHandling\":\"undo\",\"changeAnnotationSupport\":{}},\"symbol\":{}},\"textDocument\":{\"synchronization\":{\"didSave\":true},\"completion\":{\"completionItem\":{\"snippetSupport\":false,\"documentationFormat\":[\"markdown\",\"plaintext\"],\"deprecatedSupport\":true,\"preselectSupport\":true,\"insertReplaceSupport\":true,\"resolveSupport\":{\"properties\":[\"documentation\",\"detail\",\"additionalTextEdits\"]}}},\"hover\":{\"contentFormat\":[\"markdown\",\"plaintext\"]},\"signatureHelp\":{\"signatureInformation\":{\"documentationFormat\":[\"markdown\",\"plaintext\"],\"parameterInformation\":{\"labelOffsetSupport\":true},\"activeParameterSupport\":true},\"contextSupport\":true},\"definition\":{\"linkSupport\":true},\"declaration\":{\"linkSupport\":true},\"typeDefinition\":{\"linkSupport\":true},\"implementation\":{\"linkSupport\":true},\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true},\"publishDiagnostics\":{\"relatedInformation\":true,\"versionSupport\":true,\"tagSupport\":{\"valueSet\":[1,2]},\"codeDescriptionSupport\":true,\"dataSupport\":true},\"codeAction\":{\"codeActionLiteralSupport\":{\"codeActionKind\":{\"valueSet\":[\"\",\"quickfix\",\"refactor\",\"refactor.extract\",\"refactor.inline\",\"refactor.rewrite\",\"source\",\"source.organizeImports\"]}},\"isPreferredSupport\":true,\"disabledSupport\":true,\"dataSupport\":true,\"resolveSupport\":{\"properties\":[\"edit\"]}},\"rename\":{\"prepareSupport\":true}}}";
    JsonNode *p = jobj(config->root_uri ? "innns" : "innn0", "processId", (int64_t)getpid(),
                       "clientInfo", jobj("ss", "name", "LOCachy edit", "version", "1"),
                       "capabilities", ed_lsp_json_parse(cap_json, -1, NULL), "initializationOptions", options,
                       "rootUri", config->root_uri);
    request_node(c, INTERNAL_INITIALIZE, "initialize", p, NULL); return c;
}
EdLspState ed_lsp_state(const EdLsp *c) { return c->state; }
const EdLspCapabilities *ed_lsp_capabilities(const EdLsp *c) { return &c->caps; }
const char *ed_lsp_stderr(const EdLsp *c) { return c->stderr_text->str; }
uint64_t ed_lsp_revision(const EdLsp *c) { return c->revision; }
EdLspEvent *ed_lsp_next_event(EdLsp *c) { return g_queue_pop_head(&c->events); }
/* A caller's request still pending retired: the server told to cancel it,
 * the caller given status and message. Stolen first: sending can abort. */
static void retire(EdLsp *c, uint64_t id, EdLspStatus status, const char *message) {
    Pending *p = g_hash_table_lookup(c->pending, &id); if (!p || p->method < 0) return;
    g_hash_table_steal(c->pending, &id);
    rpc(c, "$/cancelRequest", NULL, "params", jobj("i", "id", (int64_t)id));
    result_event(c, p, status, message, 0, NULL); pending_free(p);
}
void ed_lsp_cancel(EdLsp *c, uint64_t id) { retire(c, id, ED_LSP_CANCELLED, _("Request cancelled")); }
static void invalidate(EdLsp *c, const char *uri) {
    c->revision++; GArray *ids = g_array_new(FALSE, FALSE, sizeof(uint64_t)); GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, c->pending);
    while (g_hash_table_iter_next(&it, NULL, &value)) { Pending *p = value; if (p->method >= 0 && (!g_strcmp0(p->uri, uri) || methods[p->method].workspace_revision)) g_array_append_val(ids, p->id); }
    for (guint i = 0; i < ids->len; i++) retire(c, g_array_index(ids, uint64_t, i), ED_LSP_STALE, _("Document changed while request was pending"));
    g_array_unref(ids);
    /* Drop already queued responses too: the UI may not have consumed them yet. */
    drop_events(c, ED_LSP_EVENT_DIAGNOSTICS, uri);
    for (GList *l = c->events.head; l; l = l->next) {
        EdLspEvent *e = l->data;
        if (e->kind == ED_LSP_EVENT_RESULT && e->status == ED_LSP_OK && (!g_strcmp0(e->uri, uri) || methods[e->result->method].workspace_revision)) {
            EdLspMethod m = e->result->method; free_owned(NULL, NULL, e->result);
            e->result = g_new0(EdLspResult, 1); e->result->method = m; e->status = ED_LSP_STALE;
        }
    }
    EdLspEvent *e = g_new0(EdLspEvent, 1); e->kind = ED_LSP_EVENT_DIAGNOSTICS; e->uri = g_strdup(uri); e->version = -1; e->revision = c->revision; e->diagnostics = g_ptr_array_new(); queue_event(c, e);
}
gboolean ed_lsp_open(EdLsp *c, const char *uri, const char *language, const char *text, int64_t version, GError **error) {
    if (c->state != ED_LSP_STARTING && c->state != ED_LSP_READY) return fail(error, _("Language server is not running"));
    char *host = NULL, *path = uri && g_utf8_validate(uri, -1, NULL) ? g_filename_from_uri(uri, &host, NULL) : NULL;
    gboolean valid_uri = path && g_path_is_absolute(path) && (!host || !*host || !strcmp(host, "localhost"));
    g_free(path); g_free(host);
    if (!valid_uri || !language || !g_utf8_validate(language, -1, NULL) || !text || !g_utf8_validate(text, -1, NULL) || version < 0 || version > INT32_MAX || strlen(text) > c->max_message / 2 || g_hash_table_contains(c->documents, uri)) return fail(error, _("Invalid or already open document"));
    Document *d = g_new0(Document, 1); d->uri = g_strdup(uri); d->language = g_strdup(language); d->text = g_strdup(text); d->version = version;
    g_hash_table_insert(c->documents, d->uri, d); invalidate(c, uri); return c->state == ED_LSP_STARTING || send_open(c, d);
}
const char *ed_lsp_document(EdLsp *c, const char *uri, int64_t *version) { Document *d = g_hash_table_lookup(c->documents, uri); if (!d) return NULL; if (version) *version = d->version; return d->text; }
gboolean ed_lsp_change(EdLsp *c, const char *uri, size_t start, size_t end, const char *replacement, int64_t version, GError **error) {
    if (c->state != ED_LSP_STARTING && c->state != ED_LSP_READY) return fail(error, _("Language server is not running"));
    Document *d = g_hash_table_lookup(c->documents, uri); EdLspRange r;
    if (!d || !replacement || !g_utf8_validate(replacement, -1, NULL) || version <= d->version || version > INT32_MAX || end < start || !ed_lsp_utf8_position(d->text, start, &r.start) || !ed_lsp_utf8_position(d->text, end, &r.end)) return fail(error, _("Invalid document change or version"));
    size_t size = strlen(d->text) - (end - start) + strlen(replacement); if (size > c->max_message / 2) return fail(error, _("Document exceeds message limit"));
    GString *s = g_string_new_len(d->text, start); g_string_append(s, replacement); g_string_append(s, d->text + end); g_free(d->text); d->text = g_string_free(s, FALSE); d->version = version; invalidate(c, uri);
    if (c->state != ED_LSP_READY || !d->sent || !c->caps.sync_kind) return TRUE;
    JsonNode *changes = json_node_new(JSON_NODE_ARRAY), *change = jobj("s", "text", c->caps.sync_kind == 2 ? replacement : d->text);
    json_node_take_array(changes, json_array_new());
    if (c->caps.sync_kind == 2) json_object_set_member(json_node_get_object(change), "range", jobj("nn", "start", position_node(r.start), "end", position_node(r.end)));
    json_array_add_element(json_node_get_array(changes), change);
    return rpc(c, "textDocument/didChange", NULL, "params", jobj("nn", "textDocument", jobj("si", "uri", d->uri, "version", d->version), "contentChanges", changes));
}
static gboolean document_notify(EdLsp *c, const char *uri, gboolean closing, GError **error) {
    if (c->state != ED_LSP_STARTING && c->state != ED_LSP_READY) return fail(error, _("Language server is not running"));
    Document *d = g_hash_table_lookup(c->documents, uri);
    if (!d) return fail(error, _("Document is not open"));
    gboolean ok = TRUE;
    if (c->state == ED_LSP_READY && d->sent && (closing ? c->open_close : c->save_supported)) {
        JsonNode *p = jobj("n", "textDocument", jobj("s", "uri", d->uri));
        if (!closing && c->save_text) json_object_set_string_member(json_node_get_object(p), "text", d->text);
        ok = rpc(c, closing ? "textDocument/didClose" : "textDocument/didSave", NULL, "params", p);
    }
    if (closing) {
        invalidate(c, uri);
        g_hash_table_remove(c->documents, uri);
    }
    return ok;
}
gboolean ed_lsp_save(EdLsp *c, const char *uri, GError **error) { return document_notify(c, uri, FALSE, error); }
gboolean ed_lsp_close(EdLsp *c, const char *uri, GError **error) { return document_notify(c, uri, TRUE, error); }
uint64_t ed_lsp_request(EdLsp *c, const EdLspRequest *r, GError **error) {
    if (!r || (unsigned)r->method >= G_N_ELEMENTS(methods) || c->state != ED_LSP_READY || g_hash_table_size(c->pending) >= PENDING_LIMIT) { fail(error, _("Server is not ready or request limit reached")); return 0; }
    const struct lsp_method *m = &methods[r->method];
    gboolean no_doc = m->shape == QUERY || m->shape == EXECUTE || m->shape == RESOLVE;
    Document *d = r->uri ? g_hash_table_lookup(c->documents, r->uri) : NULL; EdLspRange range_value = {0};
    if ((!no_doc && !d) || (r->uri && !d)) { fail(error, _("Document is not open")); return 0; }
    gboolean has_range = m->shape == RANGE, has_pos = has_range || m->shape == POSITION;
    if (has_pos && !ed_lsp_utf8_position(d->text, r->offset, &range_value.start)) { fail(error, _("Invalid UTF-8 request offset")); return 0; }
    if (has_range && (r->end_offset < r->offset || !ed_lsp_utf8_position(d->text, r->end_offset, &range_value.end))) { fail(error, _("Invalid UTF-8 request range")); return 0; }
    JsonNode *p = NULL;
    if (m->shape == RESOLVE) {
        p = r->payload_json ? ed_lsp_json_parse(r->payload_json, -1, error) : NULL;
        if (!p || !JSON_NODE_HOLDS_OBJECT(p)) { if (p) json_node_free(p); if (!error || !*error) fail(error, _("Resolve requires an object payload")); return 0; }
    } else if (m->shape == QUERY) p = jobj("s", "query", r->text);
    else if (m->shape == EXECUTE) {
        if (!r->command || !*r->command) { fail(error, _("Command is required")); return 0; }
        JsonNode *a = ed_lsp_json_parse(r->arguments_json ? r->arguments_json : "[]", -1, error);
        if (!a || !JSON_NODE_HOLDS_ARRAY(a)) { if (a) json_node_free(a); if (!error || !*error) fail(error, _("Command arguments must be an array")); return 0; }
        p = jobj("sn", "command", r->command, "arguments", a);
    } else {
        if (r->method == ED_LSP_RENAME && (!r->text || !*r->text)) { fail(error, _("Rename requires a new name")); return 0; }
        p = jobj("n", "textDocument", jobj("s", "uri", d->uri));
        JsonObject *po = json_node_get_object(p);
        if (has_range) json_object_set_member(po, "range", jobj("nn", "start", position_node(range_value.start), "end", position_node(range_value.end)));
        else if (has_pos) json_object_set_member(po, "position", position_node(range_value.start));
        if (r->method == ED_LSP_COMPLETION || r->method == ED_LSP_SIGNATURE) {
            JsonNode *ctx = jobj("i", "triggerKind", (int64_t)(r->trigger && *r->trigger ? 2 : r->retrigger ? 3 : 1));
            if (r->trigger && *r->trigger) json_object_set_string_member(json_node_get_object(ctx), "triggerCharacter", r->trigger);
            if (r->method == ED_LSP_SIGNATURE) json_object_set_boolean_member(json_node_get_object(ctx), "isRetrigger", r->retrigger);
            json_object_set_member(po, "context", ctx);
        }
        if (r->method == ED_LSP_REFERENCES) json_object_set_member(po, "context", jobj("b", "includeDeclaration", r->include_declaration));
        if (r->method == ED_LSP_RENAME) json_object_set_string_member(po, "newName", r->text);
        if (r->method == ED_LSP_CODE_ACTION) {
            JsonNode *a = json_node_new(JSON_NODE_ARRAY); JsonArray *ja = json_array_new(); json_node_take_array(a, ja);
            for (guint i = 0; r->diagnostics && i < r->diagnostics->len; i++) {
                EdLspDiagnostic *diag = g_ptr_array_index(r->diagnostics, i); JsonNode *v = diag->payload_json ? ed_lsp_json_parse(diag->payload_json, -1, NULL) : NULL; if (v) json_array_add_element(ja, v);
            }
            JsonNode *ctx = jobj("ni", "diagnostics", a, "triggerKind", (int64_t)1);
            if (r->only_kind) {
                JsonNode *only = json_node_new(JSON_NODE_ARRAY); JsonArray *oa = json_array_new(); json_node_take_array(only, oa);
                json_array_add_string_element(oa, r->only_kind); json_object_set_member(json_node_get_object(ctx), "only", only);
            }
            json_object_set_member(po, "context", ctx);
        }
        if (m->result == RESULT_FORMAT) {
            json_object_set_member(po, "options", jobj("ib", "tabSize", (int64_t)(r->tab_size ? r->tab_size : 4), "insertSpaces", r->insert_spaces));
            if (r->method == ED_LSP_ON_TYPE_FORMAT) json_object_set_string_member(po, "ch", r->text ? r->text : "");
        }
    }
    return request_node(c, r->method, m->name, p, d);
}
gboolean ed_lsp_reply_apply_edit(EdLsp *c, uint64_t token, gboolean applied, const char *reason, GError **error) {
    ApplyRequest *a = g_hash_table_lookup(c->applies, &token); if (!a) return fail(error, _("Workspace edit request has expired"));
    JsonNode *result = jobj("b", "applied", applied); if (!applied && reason) json_object_set_string_member(json_node_get_object(result), "failureReason", reason);
    gboolean ok = rpc(c, NULL, json_node_copy(a->id), "result", result);
    g_hash_table_remove(c->applies, &token); return ok;
}
void ed_lsp_shutdown(EdLsp *c) {
    if (c->state == ED_LSP_EXITED || c->state == ED_LSP_FAILED || c->state == ED_LSP_STOPPING) return;
    if (c->state == ED_LSP_STARTING) { abort_client(c, _("Stopped before initialization completed")); return; }
    /* Retire every request before asking the server to shut down. */
    GArray *tokens = g_array_new(FALSE, FALSE, sizeof(uint64_t)); GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, c->applies); while (g_hash_table_iter_next(&it, NULL, &value)) g_array_append_val(tokens, ((ApplyRequest *)value)->token);
    for (guint i = 0; i < tokens->len; i++) ed_lsp_reply_apply_edit(c, g_array_index(tokens, uint64_t, i), FALSE, "Editor is shutting down", NULL);
    g_array_unref(tokens); drop_events(c, ED_LSP_EVENT_APPLY_EDIT, NULL);
    g_hash_table_iter_init(&it, c->pending);
    while (g_hash_table_iter_next(&it, NULL, &value)) { result_event(c, value, ED_LSP_CANCELLED, _("Server shutting down"), 0, NULL); g_hash_table_iter_remove(&it); }
    state_event(c, ED_LSP_STOPPING, _("Language server shutting down"));
    c->stop_deadline = base_monotonic_ms() + c->shutdown_ms;
    request_node(c, INTERNAL_SHUTDOWN, "shutdown", json_node_new(JSON_NODE_NULL), NULL);
}
static void deadlines(EdLsp *c) {
    int64_t now = base_monotonic_ms(); GArray *expired = g_array_new(FALSE, FALSE, sizeof(uint64_t)); GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, c->pending); while (g_hash_table_iter_next(&it, NULL, &value)) { Pending *p = value; if (now >= p->deadline) g_array_append_val(expired, p->id); }
    for (guint i = 0; i < expired->len; i++) {
        uint64_t id = g_array_index(expired, uint64_t, i); Pending *p = g_hash_table_lookup(c->pending, &id);
        if (p && p->method >= 0) retire(c, id, ED_LSP_TIMEOUT, _("Language server request timed out"));
        else if (p) { g_hash_table_steal(c->pending, &id); if (p->method == INTERNAL_INITIALIZE) abort_client(c, _("Language server initialization timed out")); pending_free(p); }
    }
    g_array_set_size(expired, 0);
    g_hash_table_iter_init(&it, c->applies); while (g_hash_table_iter_next(&it, NULL, &value)) { ApplyRequest *a = value; if (now >= a->deadline) g_array_append_val(expired, a->token); }
    for (guint i = 0; i < expired->len; i++) ed_lsp_reply_apply_edit(c, g_array_index(expired, uint64_t, i), FALSE, "Editor did not accept the edit before timeout", NULL);
    g_array_unref(expired);
    if (c->state == ED_LSP_STOPPING && now >= c->stop_deadline && c->pid > 0) {
        int sig = c->kill_stage ? SIGKILL : SIGTERM; kill(-c->pid, sig); kill(c->pid, sig);
        c->kill_stage = c->kill_stage ? 2 : 1; c->stop_deadline = now + 250;
    }
}
void ed_lsp_step(EdLsp *c, unsigned wait_ms) {
    if (!c) return;
    if (c->overflow) { g_queue_clear_full(&c->events, (GDestroyNotify)ed_lsp_event_free); abort_client(c, _("LSP event queue limit exceeded")); c->overflow = FALSE; }
    deadlines(c);
    int timeout = (int)MIN(wait_ms, 1000U); int64_t now = base_monotonic_ms(); GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, c->pending); while (g_hash_table_iter_next(&it, NULL, &value)) timeout = MIN(timeout, (int)MAX(0, ((Pending *)value)->deadline - now));
    g_hash_table_iter_init(&it, c->applies); while (g_hash_table_iter_next(&it, NULL, &value)) timeout = MIN(timeout, (int)MAX(0, ((ApplyRequest *)value)->deadline - now));
    if (c->state == ED_LSP_STOPPING) timeout = MIN(timeout, (int)MAX(0, c->stop_deadline - now));
    if (!g_queue_is_empty(&c->events) || c->state == ED_LSP_FAILED || c->state == ED_LSP_EXITED) timeout = 0;
    struct pollfd fds[3] = {{c->out_fd, POLLIN, 0}, {c->err_fd, POLLIN, 0}, {c->in_fd, c->output->len > c->written ? POLLOUT : 0, 0}};
    int ready = poll(fds, 3, timeout); if (ready < 0 && errno != EINTR) abort_client(c, _("Polling language server failed"));
    for (int channel = 0; channel < 2; channel++) {
        int *fd = channel ? &c->err_fd : &c->out_fd;
        if (*fd < 0 || !(fds[channel].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        /* A noisy server cannot monopolize the UI thread; continue next step. */
        size_t budget = 256 * 1024;
        while (budget && *fd >= 0) {
            guint8 buffer[8192]; ssize_t n = read(*fd, buffer, sizeof(buffer));
            if (n > 0) {
                budget -= MIN(budget, (size_t)n);
                if (channel) {
                    g_string_append_len(c->stderr_text, (char *)buffer, n);
                    if (c->stderr_text->len > STDERR_LIMIT) g_string_erase(c->stderr_text, 0, c->stderr_text->len - STDERR_LIMIT);
                } else {
                    g_byte_array_append(c->input, buffer, (guint)n);
                    while (c->input->len && c->state != ED_LSP_FAILED) {
                        if (!c->have_header) {
                            guint boundary = 0; gboolean found = FALSE;
                            for (guint i = 0; i + 3 < c->input->len; i++) if (!memcmp(c->input->data + i, "\r\n\r\n", 4)) { boundary = i; found = TRUE; break; }
                            if (!found) { if (c->input->len > HEADER_LIMIT) abort_client(c, _("LSP header exceeds limit")); break; }
                            if (boundary > HEADER_LIMIT || memchr(c->input->data, 0, boundary)) { abort_client(c, _("Invalid LSP header")); break; }
                            char *header = g_strndup((char *)c->input->data, boundary); char **lines = g_strsplit(header, "\r\n", -1); gboolean have_length = FALSE; size_t size = 0;
                            for (guint i = 0; lines[i]; i++) {
                                char *colon = strchr(lines[i], ':'); if (!colon) { size = c->max_message + 1; break; }
                                *colon++ = 0;
                                if (!g_ascii_strcasecmp(lines[i], "Content-Length")) {
                                    char *val = g_strstrip(colon), *end = NULL; errno = 0; guint64 len = g_ascii_strtoull(val, &end, 10);
                                    if (have_length || !g_ascii_isdigit(*val) || errno || *end || !len || len > c->max_message) { size = c->max_message + 1; break; }
                                    have_length = TRUE; size = (size_t)len;
                                }
                            }
                            g_strfreev(lines); g_free(header);
                            if (!have_length || size > c->max_message) { abort_client(c, _("Invalid or oversized Content-Length")); break; }
                            c->content_length = size; c->have_header = TRUE; g_byte_array_remove_range(c->input, 0, boundary + 4);
                        }
                        if (c->input->len < c->content_length) break;
                        /* Reject U+0000 before the mature JSON parser normalizes it to a C string.
                         * Even preceding backslashes ("\\\\u0000") are literal backslashes. */
                        gboolean nul_esc = FALSE; size_t slashes = 0;
                        for (size_t i = 0; i < c->content_length; i++) {
                            if (c->input->data[i] == '\\') { slashes++; continue; }
                            if (c->input->data[i] == 'u' && (slashes & 1) && i + 4 < c->content_length && !memcmp(c->input->data + i + 1, "0000", 4)) { nul_esc = TRUE; break; }
                            slashes = 0;
                        }
                        if (memchr(c->input->data, 0, c->content_length) || nul_esc) { abort_client(c, _("NUL in JSON-RPC body")); break; }
                        GError *error = NULL;
                        JsonNode *msg = ed_lsp_json_parse((char *)c->input->data, (gssize)c->content_length, &error);
                        g_byte_array_remove_range(c->input, 0, (guint)c->content_length); c->have_header = FALSE;
                        if (!msg) { g_clear_error(&error); abort_client(c, _("Malformed JSON-RPC body")); break; }
                        if (!valid_wire_value(msg, 0)) { json_node_free(msg); abort_client(c, _("Invalid or excessively nested JSON-RPC value")); break; }
                        dispatch(c, msg); json_node_free(msg);
                    }
                }
            } else if (!n || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { close(*fd); *fd = -1; break; }
            else if (errno != EINTR) break;
        }
    }
    if (c->in_fd >= 0 && (fds[2].revents & (POLLOUT | POLLERR | POLLHUP)) && c->output->len > c->written) {
        /* Block SIGPIPE only during a pipe write, preserving the caller's signal policy. */
        sigset_t block, previous, pending; sigemptyset(&block); sigaddset(&block, SIGPIPE);
        ssize_t n = -1; int saved = errno;
        if (sigprocmask(SIG_BLOCK, &block, &previous) == 0) {
            sigpending(&pending); gboolean was_pending = sigismember(&pending, SIGPIPE);
            n = write(c->in_fd, c->output->data + c->written, MIN(c->output->len - c->written, 256 * 1024));
            saved = errno;
            if (n < 0 && saved == EPIPE && !was_pending) { struct timespec zero = {0, 0}; while (sigtimedwait(&block, NULL, &zero) < 0 && errno == EINTR) {} }
            sigprocmask(SIG_SETMASK, &previous, NULL); errno = saved;
        }
        if (n > 0) c->written += (size_t)n;
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) abort_client(c, _("Language server stdin closed"));
        if (c->written == c->output->len) { g_byte_array_set_size(c->output, 0); c->written = 0; }
    }
    if (c->pid > 0) {
        int status; pid_t pid = waitpid(c->pid, &status, WNOHANG);
        if (pid > 0 || (pid < 0 && errno == ECHILD)) {
            gboolean normal = c->state == ED_LSP_STOPPING; g_spawn_close_pid(c->pid); c->pid = 0;
            if (normal) { close_pipes(c); state_event(c, ED_LSP_EXITED, _("Language server exited")); }
            else abort_client(c, _("Language server exited unexpectedly"));
        }
    }
    if (c->out_fd < 0 && c->pid > 0 && c->state != ED_LSP_STOPPING) abort_client(c, _("Language server stdout closed"));
    deadlines(c);
}
static gpointer reap_child(gpointer data) {
    GPid pid = GPOINTER_TO_INT(data); int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    g_spawn_close_pid(pid); return NULL;
}
void ed_lsp_free(EdLsp *c) {
    if (!c) return;
    close_pipes(c);
    if (c->pid > 0) {
        kill(-c->pid, SIGKILL); kill(c->pid, SIGKILL);
        int status;
        if (!waitpid(c->pid, &status, WNOHANG)) {
            /* Even SIGKILL can wait on kernel I/O. Reap off the UI thread, with
             * no references back to the destroyed client. Normal shutdown is
             * reaped synchronously by step(), so this is the failure path only. */
            g_thread_unref(g_thread_new("edit-lsp-reap", reap_child, GINT_TO_POINTER(c->pid)));
        } else g_spawn_close_pid(c->pid);
    }
    g_hash_table_unref(c->documents); g_hash_table_unref(c->pending); g_hash_table_unref(c->applies);
    g_queue_clear_full(&c->events, (GDestroyNotify)ed_lsp_event_free); g_byte_array_unref(c->input); g_byte_array_unref(c->output); g_string_free(c->stderr_text, TRUE);
    if (c->settings) json_node_free(c->settings);
    g_free(c->caps.completion_triggers); g_free(c->caps.signature_triggers); g_free(c->caps.signature_retriggers); g_free(c->caps.format_triggers); g_free(c->caps.server_name); g_free(c->caps.server_version); g_free(c);
}
