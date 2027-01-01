/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base.h"
#include "edit-lsp.h"
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#include <json-glib/json-glib.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STDERR_LIMIT 16384
#define HEADER_LIMIT 8192
#define PENDING_LIMIT 256
#define EVENT_LIMIT 1024
#define INTERNAL_INITIALIZE (-1)
#define INTERNAL_SHUTDOWN (-2)
typedef struct { char *uri, *language, *text; int64_t version; gboolean sent; } Document;
typedef struct {
    uint64_t id;
    int64_t deadline;
} Ticket;
typedef struct {
    Ticket ticket;
    uint64_t revision; int method; char *uri; int64_t version;
} Pending;
typedef struct { Ticket ticket; JsonNode *id; size_t cost; } ApplyRequest;
struct EdLsp {
    struct base_child child;
    int in_fd, out_fd;
    char stderr_text[STDERR_LIMIT + 1];
    EdLspState state;
    EdLspCapabilities caps;
    GHashTable *documents, *pending, *applies;
    GQueue events;
    GByteArray *input, *output;
    size_t written, content_length, max_message, message_cost, queued_cost;
    uint64_t next_id, revision;
    unsigned timeout_ms, shutdown_ms;
    int64_t stop_deadline;
    gboolean save_supported, save_text, open_close, overflow;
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

static int utf8_ok(const char *s) { return s && base_utf8_valid(s, strlen(s)); }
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
static char *copy_string(JsonNode *object, const char *key) {
    return g_strdup(ed_lsp_json_string(ed_lsp_json_member(object, key)));
}
static int64_t jint(JsonNode *n, int64_t fallback, gboolean *is_int) {
    gboolean ok = n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_INT64;
    if (is_int) *is_int = ok;
    return ok ? json_node_get_int(n) : fallback;
}
static gboolean truth(JsonNode *n) { return n && (JSON_NODE_HOLDS_OBJECT(n) || (JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_BOOLEAN && json_node_get_boolean(n))); }
static guint arr_len(JsonNode *a) { return a && JSON_NODE_HOLDS_ARRAY(a) ? json_array_get_length(json_node_get_array(a)) : 0; }
struct parse_check { GHashTable *objects; gboolean duplicate; };
static void json_member_seen(JsonParser *parser, JsonObject *object, const char *member, gpointer data) {
    (void)parser;
    struct parse_check *check = data;
    GHashTable *names = g_hash_table_lookup(check->objects, object);
    if (!names) {
        names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_hash_table_insert(check->objects, object, names);
    }
    if (!g_hash_table_add(names, g_strdup(member))) check->duplicate = TRUE;
}
static void json_object_seen(JsonParser *parser, JsonObject *object, gpointer data) {
    (void)parser;
    struct parse_check *check = data;
    g_hash_table_remove(check->objects, object);
}
JsonNode *ed_lsp_json_parse(const char *text, gssize len, GError **error) {
    if (!text) return NULL;
    if (len < 0) len = (gssize)strlen(text);
    /* JSON-GLib's strings terminate at NUL. Reject an actual NUL or an
     * unescaped U+0000, not the literal text of a second backslash. */
    size_t slashes = 0;
    for (gssize i = 0; i < len; i++) {
        if (text[i] == '\\') { slashes++; continue; }
        if (!text[i] || (text[i] == 'u' && (slashes & 1) && len - i > 4 && !memcmp(text + i + 1, "0000", 4))) {
            fail(error, _("NUL in JSON-RPC body")); return NULL;
        }
        slashes = 0;
    }
    if (!base_utf8_valid(text, (size_t)len)) { fail(error, _("JSON must be valid UTF-8")); return NULL; }
    JsonParser *p = json_parser_new(); JsonNode *n = NULL;
    json_parser_set_strict(p, TRUE);
    struct parse_check check = {g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_unref), FALSE};
    g_signal_connect(p, "object-member", G_CALLBACK(json_member_seen), &check);
    g_signal_connect(p, "object-end", G_CALLBACK(json_object_seen), &check);
    if (json_parser_load_from_data(p, text, len, error)) {
        if (check.duplicate) fail(error, _("Duplicate JSON object key"));
        else if (json_parser_get_root(p)) n = json_node_copy(json_parser_get_root(p));
    }
    g_object_unref(p); g_hash_table_unref(check.objects); return n;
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

char *ed_lsp_uri_path(const char *uri) {
    char *host = NULL, *path = utf8_ok(uri) ? g_filename_from_uri(uri, &host, NULL) : NULL;
    if (path && (!g_path_is_absolute(path) || (host && *host && strcmp(host, "localhost")) || strlen(path) >= PATH_MAX)) g_clear_pointer(&path, g_free);
    g_free(host);
    return path;
}

/* Walk each boundary once. Return the number of valid endpoints so the
 * request path can distinguish a bad start offset from a bad end offset. */
static unsigned convert_range(const char *text, size_t length, size_t offsets[2], EdLspRange *range, gboolean from_byte) {
    const unsigned char *p = (const unsigned char *)text, *end = p + length;
    EdLspPosition pos = {0}, *positions[] = {&range->start, &range->end};
    unsigned n = 0;
    for (;;) {
        size_t i = (size_t)(p - (const unsigned char *)text);
        while (n < 2) {
            EdLspPosition *at = positions[n];
            if (from_byte ? i > offsets[n] : pos.line > at->line || (pos.line == at->line && pos.character > at->character)) return n;
            if (from_byte ? i != offsets[n] : pos.line != at->line || pos.character != at->character) break;
            if (from_byte) *at = pos; else offsets[n] = i;
            n++;
        }
        if (n == 2 || p >= end) return n;
        if (*p == '\r' || *p == '\n') {
            if (pos.line == UINT32_MAX) return n;
            p += *p == '\r' && p + 1 < end && p[1] == '\n' ? 2 : 1;
            pos.line++; pos.character = 0;
        } else {
            unsigned units = base_utf8_next(&p, end, BASE_UTF8_STRICT) > 0xffff ? 2 : 1;
            if (pos.character > UINT32_MAX - units) return n;
            pos.character += units;
        }
    }
}
gboolean ed_lsp_convert_range(const char *text, EdLspRange *range, size_t *start, size_t *end, gboolean from_byte) {
    if (!text || !range || !start || !end) return FALSE;
    size_t length = strlen(text);
    if (!base_utf8_valid(text, length)) return FALSE;
    if (from_byte) {
        size_t offsets[] = {*start, *end}; EdLspRange result = {0};
        if (convert_range(text, length, offsets, &result, TRUE) != 2) return FALSE;
        *range = result;
    } else {
        size_t offsets[2];
        if (convert_range(text, length, offsets, range, FALSE) != 2) return FALSE;
        *start = offsets[0]; *end = offsets[1];
    }
    return TRUE;
}

/* GLib containers take a destructor without a context. Tag the private
 * allocation (not the public value) so every container can use lsp_free. */
enum lsp_value {
    LSP_TEXT_EDIT, LSP_DOCUMENT_EDIT, LSP_ANNOTATION, LSP_WORKSPACE, LSP_LOCATION,
    LSP_DIAGNOSTIC, LSP_SYMBOL, LSP_COMPLETION, LSP_PARAMETER, LSP_SIGNATURE,
    LSP_ACTION, LSP_EVENT, LSP_DOCUMENT, LSP_PENDING, LSP_APPLY, LSP_HIGHLIGHT,
};
static const struct lsp_owned {
    size_t size;
    /* Offsets plus one: zero is the end, including when a field starts at 0. */
    size_t strings[5], arrays[2], children[2], json[3];
} owned[] = {
    [LSP_TEXT_EDIT] = { .size = sizeof(EdLspTextEdit),
        .strings = { offsetof(EdLspTextEdit, new_text) + 1 } },
    [LSP_DOCUMENT_EDIT] = { .size = sizeof(EdLspDocumentEdit),
        .strings = { offsetof(EdLspDocumentEdit, uri) + 1, offsetof(EdLspDocumentEdit, old_uri) + 1, offsetof(EdLspDocumentEdit, annotation_id) + 1 },
        .arrays = { offsetof(EdLspDocumentEdit, edits) + 1 } },
    [LSP_ANNOTATION] = { .size = sizeof(EdLspAnnotation),
        .strings = { offsetof(EdLspAnnotation, id) + 1, offsetof(EdLspAnnotation, label) + 1, offsetof(EdLspAnnotation, description) + 1 } },
    [LSP_WORKSPACE] = { .size = sizeof(EdLspWorkspaceEdit),
        .arrays = { offsetof(EdLspWorkspaceEdit, documents) + 1, offsetof(EdLspWorkspaceEdit, annotations) + 1 } },
    [LSP_LOCATION] = { .size = sizeof(EdLspLocation),
        .strings = { offsetof(EdLspLocation, uri) + 1 } },
    [LSP_DIAGNOSTIC] = { .size = sizeof(EdLspDiagnostic),
        .strings = { offsetof(EdLspDiagnostic, message) + 1 },
        .arrays = { offsetof(EdLspDiagnostic, related) + 1 },
        .json = { offsetof(EdLspDiagnostic, payload) + 1 } },
    [LSP_SYMBOL] = { .size = sizeof(EdLspSymbol),
        .strings = { offsetof(EdLspSymbol, name) + 1, offsetof(EdLspSymbol, detail) + 1, offsetof(EdLspSymbol, uri) + 1 },
        .arrays = { offsetof(EdLspSymbol, children) + 1 } },
    [LSP_COMPLETION] = { .size = sizeof(EdLspCompletion),
        .strings = { offsetof(EdLspCompletion, label) + 1, offsetof(EdLspCompletion, detail) + 1, offsetof(EdLspCompletion, documentation) + 1, offsetof(EdLspCompletion, insert_text) + 1, offsetof(EdLspCompletion, command) + 1 },
        .arrays = { offsetof(EdLspCompletion, additional_edits) + 1 },
        .json = { offsetof(EdLspCompletion, resolve_default_data) + 1, offsetof(EdLspCompletion, arguments) + 1, offsetof(EdLspCompletion, payload) + 1 } },
    [LSP_PARAMETER] = { .size = sizeof(EdLspParameter),
        .strings = { offsetof(EdLspParameter, label) + 1, offsetof(EdLspParameter, documentation) + 1 } },
    [LSP_SIGNATURE] = { .size = sizeof(EdLspSignature),
        .strings = { offsetof(EdLspSignature, label) + 1, offsetof(EdLspSignature, documentation) + 1 },
        .arrays = { offsetof(EdLspSignature, parameters) + 1 } },
    [LSP_ACTION] = { .size = sizeof(EdLspCodeAction),
        .strings = { offsetof(EdLspCodeAction, title) + 1, offsetof(EdLspCodeAction, disabled_reason) + 1, offsetof(EdLspCodeAction, command) + 1 },
        .children = { offsetof(EdLspCodeAction, edit) + 1 },
        .json = { offsetof(EdLspCodeAction, arguments) + 1, offsetof(EdLspCodeAction, payload) + 1 } },
    [LSP_EVENT] = { .size = sizeof(EdLspEvent),
        .strings = { offsetof(EdLspEvent, uri) + 1, offsetof(EdLspEvent, message) + 1, offsetof(EdLspEvent, result.text) + 1 },
        .arrays = { offsetof(EdLspEvent, diagnostics) + 1, offsetof(EdLspEvent, result.items) + 1 },
        .children = { offsetof(EdLspEvent, edit) + 1, offsetof(EdLspEvent, result.edit) + 1 } },
    [LSP_DOCUMENT] = { .size = sizeof(Document),
        .strings = { offsetof(Document, uri) + 1, offsetof(Document, language) + 1, offsetof(Document, text) + 1 } },
    [LSP_PENDING] = { .size = sizeof(Pending),
        .strings = { offsetof(Pending, uri) + 1 } },
    [LSP_APPLY] = { .size = sizeof(ApplyRequest), .json = { offsetof(ApplyRequest, id) + 1 } },
    [LSP_HIGHLIGHT] = { .size = sizeof(EdLspHighlight) },
};
union lsp_allocation {
    max_align_t alignment;
    struct { enum lsp_value kind; size_t cost; } meta;
};
static void *lsp_new(enum lsp_value kind) {
    union lsp_allocation *a = g_malloc0(sizeof *a + owned[kind].size);
    a->meta.kind = kind;
    return a + 1;
}
static void lsp_free(gpointer p) {
    if (!p) return;
    union lsp_allocation *a = (union lsp_allocation *)p - 1;
    const struct lsp_owned *d = &owned[a->meta.kind];
    for (size_t i = 0; i < G_N_ELEMENTS(d->strings) && d->strings[i]; i++)
        g_free(*(char **)((char *)p + d->strings[i] - 1));
    for (size_t i = 0; i < G_N_ELEMENTS(d->arrays) && d->arrays[i]; i++) {
        GPtrArray *arr = *(GPtrArray **)((char *)p + d->arrays[i] - 1);
        if (arr) g_ptr_array_unref(arr);
    }
    /* Copy out the pointer without accessing its field through an alias. */
    for (size_t i = 0; i < G_N_ELEMENTS(d->children) && d->children[i]; i++) {
        void *child;
        memcpy(&child, (char *)p + d->children[i] - 1, sizeof child);
        lsp_free(child);
    }
    for (size_t i = 0; i < G_N_ELEMENTS(d->json) && d->json[i]; i++) {
        JsonNode *node = *(JsonNode **)((char *)p + d->json[i] - 1);
        if (node) json_node_unref(node);
    }
    g_free(a);
}
void ed_lsp_event_free(EdLspEvent *e) { lsp_free(e); }

static GPtrArray *decode_text_edits(JsonNode *a) {
    GPtrArray *out = g_ptr_array_new_with_free_func(lsp_free);
    for (guint i = 0; i < arr_len(a); i++) {
        JsonNode *n = json_array_get_element(json_node_get_array(a), i), *text = ed_lsp_json_member(n, "newText");
        EdLspTextEdit *e = lsp_new(LSP_TEXT_EDIT); e->range = parse_range(ed_lsp_json_member(n, "range"));
        e->new_text = text && json_node_get_value_type(text) == G_TYPE_STRING ? g_strdup(ed_lsp_json_string(text)) : NULL;
        g_ptr_array_add(out, e);
    }
    return out;
}
static EdLspWorkspaceEdit *workspace(JsonNode *n, const Pending *format) {
    if (!format && (!n || !JSON_NODE_HOLDS_OBJECT(n))) return NULL;
    EdLspWorkspaceEdit *w = lsp_new(LSP_WORKSPACE);
    w->documents = g_ptr_array_new_with_free_func(lsp_free);
    w->annotations = g_ptr_array_new_with_free_func(lsp_free);
    if (format) {
        EdLspDocumentEdit *d = lsp_new(LSP_DOCUMENT_EDIT); d->uri = g_strdup(format->uri); d->version = format->version;
        d->edits = decode_text_edits(n); g_ptr_array_add(w->documents, d); return w;
    }
    JsonNode *changes = ed_lsp_json_member(n, "changes");
    /* The specification gives documentChanges precedence when both occur. */
    if (!ed_lsp_json_member(n, "documentChanges") && changes && JSON_NODE_HOLDS_OBJECT(changes)) {
        GList *keys = json_object_get_members(json_node_get_object(changes));
        for (GList *k = keys; k; k = k->next) {
            EdLspDocumentEdit *d = lsp_new(LSP_DOCUMENT_EDIT); d->uri = g_strdup(k->data); d->version = -1;
            JsonNode *edits = ed_lsp_json_member(changes, k->data);
            if (!JSON_NODE_HOLDS_ARRAY(edits)) d->kind = ED_LSP_EDIT_INVALID;
            d->edits = decode_text_edits(edits); g_ptr_array_add(w->documents, d);
        }
        g_list_free(keys);
    }
    JsonNode *a = ed_lsp_json_member(n, "documentChanges");
    for (guint i = 0; i < arr_len(a); i++) {
        JsonNode *v = json_array_get_element(json_node_get_array(a), i), *td = ed_lsp_json_member(v, "textDocument");
        EdLspDocumentEdit *d = lsp_new(LSP_DOCUMENT_EDIT);
        d->annotation_id = copy_string(v, "annotationId");
        const char *kind = ed_lsp_json_string(ed_lsp_json_member(v, "kind"));
        static const struct { const char *name; EdLspEditKind kind; } resources[] = {
            { "create", ED_LSP_EDIT_CREATE }, { "rename", ED_LSP_EDIT_RENAME }, { "delete", ED_LSP_EDIT_DELETE },
        };
        size_t op = 0;
        while (op < G_N_ELEMENTS(resources) && strcmp(kind, resources[op].name)) op++;
        gboolean resource = op < G_N_ELEMENTS(resources);
        JsonNode *edits = resource ? NULL : ed_lsp_json_member(v, "edits");
        if (resource) {
            /* CreateFile, RenameFile, DeleteFile (LSP 3.17 "File Resource changes"):
             * create/rename take overwrite and ignoreIfExists, delete takes recursive and
             * ignoreIfNotExists. Missing URI or non-object/non-boolean option is malformed. */
            d->kind = resources[op].kind;
            int del = d->kind == ED_LSP_EDIT_DELETE;
            d->version = -1; JsonNode *opts = ed_lsp_json_member(v, "options"); gboolean ok = !opts || JSON_NODE_HOLDS_OBJECT(opts);
            d->uri = copy_string(v, d->kind == ED_LSP_EDIT_RENAME ? "newUri" : "uri");
            if (d->kind == ED_LSP_EDIT_RENAME) { d->old_uri = copy_string(v, "oldUri"); ok = ok && *d->old_uri; }
            const char *okeys[2] = { del ? "recursive" : "overwrite", del ? "ignoreIfNotExists" : "ignoreIfExists" };
            gboolean *odst[2] = { del ? &d->recursive : &d->overwrite, del ? &d->ignore_if_not_exists : &d->ignore_if_exists };
            for (int k = 0; k < 2 && ok; k++) {
                JsonNode *ov = ed_lsp_json_member(opts, okeys[k]); *odst[k] = FALSE;
                if (ov) { if (!JSON_NODE_HOLDS_VALUE(ov) || json_node_get_value_type(ov) != G_TYPE_BOOLEAN) ok = FALSE; else *odst[k] = json_node_get_boolean(ov); }
            }
            if (!ok || !*d->uri) d->kind = ED_LSP_EDIT_INVALID;
        } else {
            d->uri = copy_string(td ? td : v, "uri");
            if (*kind || !td || !JSON_NODE_HOLDS_ARRAY(edits)) d->kind = ED_LSP_EDIT_INVALID;
            JsonNode *vn = ed_lsp_json_member(td, "version"); gboolean is_int = FALSE;
            d->version = jint(vn, -1, &is_int);
            if (vn && !JSON_NODE_HOLDS_NULL(vn) && (!is_int || d->version < 0 || d->version > INT32_MAX)) { d->kind = ED_LSP_EDIT_INVALID; d->version = -2; }
        }
        d->edits = decode_text_edits(edits); g_ptr_array_add(w->documents, d);
    }
    JsonNode *annotations = ed_lsp_json_member(n, "changeAnnotations");
    if (annotations && JSON_NODE_HOLDS_OBJECT(annotations)) {
        GList *keys = json_object_get_members(json_node_get_object(annotations));
        for (GList *k = keys; k; k = k->next) {
            JsonNode *v = ed_lsp_json_member(annotations, k->data); EdLspAnnotation *x = lsp_new(LSP_ANNOTATION);
            x->id = g_strdup(k->data); x->label = copy_string(v, "label"); x->description = copy_string(v, "description");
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
    if (!utf8_ok(text) || !edit || !edit->edits || edit->kind != ED_LSP_EDIT_TEXT || edit->version < -1 || (edit->version >= 0 && edit->version != version)) { fail(error, _("Invalid or stale text edit")); return NULL; }
    g_autoptr(GArray) a = g_array_new(FALSE, FALSE, sizeof(OffsetEdit));
    size_t length = strlen(text);
    for (guint i = 0; i < edit->edits->len; i++) {
        EdLspTextEdit *e = g_ptr_array_index(edit->edits, i);
        size_t offsets[2];
        if (!utf8_ok(e->new_text) || convert_range(text, length, offsets, &e->range, FALSE) != 2) {
            fail(error, _("Invalid text edit range or UTF-8")); return NULL;
        }
        OffsetEdit o = { offsets[0], offsets[1], i, e->new_text };
        g_array_append_val(a, o);
    }
    g_array_sort(a, compare_edit); GString *out = g_string_new(NULL); size_t cursor = 0;
    for (guint i = 0; i < a->len; i++) {
        OffsetEdit *e = &g_array_index(a, OffsetEdit, i);
        if (e->start < cursor) { g_string_free(out, TRUE); fail(error, _("Overlapping text edits")); return NULL; }
        g_string_append_len(out, text + cursor, e->start - cursor); g_string_append(out, e->text); cursor = e->end;
    }
    g_string_append(out, text + cursor); return g_string_free(out, FALSE);
}

static EdLspSymbol *symbol(JsonNode *n, const char *uri, unsigned depth) {
    EdLspSymbol *s = lsp_new(LSP_SYMBOL); s->name = copy_string(n, "name"); s->detail = copy_string(n, "detail");
    JsonNode *loc = ed_lsp_json_member(n, "location"); s->uri = g_strdup(loc ? ed_lsp_json_string(ed_lsp_json_member(loc, "uri")) : uri);
    s->range = parse_range(ed_lsp_json_member(loc ? loc : n, "range")); s->selection_range = ed_lsp_json_member(n, "selectionRange") ? parse_range(ed_lsp_json_member(n, "selectionRange")) : s->range;
    s->children = g_ptr_array_new_with_free_func(lsp_free); JsonNode *a = ed_lsp_json_member(n, "children");
    if (depth < 128) for (guint i = 0; i < arr_len(a); i++) g_ptr_array_add(s->children, symbol(json_array_get_element(json_node_get_array(a), i), uri, depth + 1));
    return s;
}
static GPtrArray *decode_diagnostics(JsonNode *a) {
    GPtrArray *out = g_ptr_array_new_with_free_func(lsp_free);
    for (guint i = 0; i < arr_len(a); i++) {
        JsonNode *n = json_array_get_element(json_node_get_array(a), i), *tags = ed_lsp_json_member(n, "tags"), *rel = ed_lsp_json_member(n, "relatedInformation");
        EdLspDiagnostic *d = lsp_new(LSP_DIAGNOSTIC); d->range = parse_range(ed_lsp_json_member(n, "range"));
        d->message = copy_string(n, "message");
        d->severity = (int)jint(ed_lsp_json_member(n, "severity"), 0, NULL);
        d->payload = json_node_ref(n);
        for (guint j = 0; j < arr_len(tags); j++) d->unnecessary |= jint(json_array_get_element(json_node_get_array(tags), j), 0, NULL) == 1;
        d->related = g_ptr_array_new_with_free_func(lsp_free);
        for (guint j = 0; j < arr_len(rel); j++) {
            JsonNode *ri = json_array_get_element(json_node_get_array(rel), j), *ln = ed_lsp_json_member(ri, "location");
            EdLspLocation *l = lsp_new(LSP_LOCATION); l->uri = copy_string(ln, "uri"); l->selection_range = parse_range(ed_lsp_json_member(ln, "range"));
            g_ptr_array_add(d->related, l);
        }
        g_ptr_array_add(out, d);
    }
    return out;
}
static char *documentation(JsonNode *n, gboolean *markdown) {
    if (n && JSON_NODE_HOLDS_OBJECT(n)) {
        if (markdown) *markdown = !strcmp(ed_lsp_json_string(ed_lsp_json_member(n, "kind")), "markdown") ||
                                  *ed_lsp_json_string(ed_lsp_json_member(n, "language"));
        n = ed_lsp_json_member(n, "value");
    }
    return g_strdup(ed_lsp_json_string(n));
}
static void queue_event(EdLsp *c, EdLspEvent *e) {
    /* Include structural expansion, not just the size of the wire text. */
    if (c->events.length >= EVENT_LIMIT || c->message_cost > 8 * c->max_message - c->queued_cost) {
        ed_lsp_event_free(e); c->overflow = TRUE; return;
    }
    ((union lsp_allocation *)e - 1)->meta.cost = c->message_cost;
    c->queued_cost += c->message_cost;
    g_queue_push_tail(&c->events, e);
}
/* Removal always updates the queue budget before ownership leaves the client. */
static EdLspEvent *dequeue(EdLsp *c, GList *link) {
    if (!link) return NULL;
    EdLspEvent *e = link->data;
    g_queue_delete_link(&c->events, link);
    c->queued_cost -= ((union lsp_allocation *)e - 1)->meta.cost;
    return e;
}
static void result_event(EdLsp *c, Pending *p, EdLspStatus status, const char *message, int code, JsonNode *n) {
    if (p->method < 0) return;
    EdLspEvent *e = lsp_new(LSP_EVENT); e->kind = ED_LSP_EVENT_RESULT; e->id = p->ticket.id; e->status = status; e->uri = g_strdup(p->uri);
    e->version = p->version; e->revision = p->revision; e->message = g_strdup(message); e->error_code = code;
    EdLspResult *r = &e->result; r->method = (EdLspMethod)p->method; r->active_signature = r->active_parameter = -1;
    enum result_family fam = methods[r->method].result;
    gboolean is_resolve = methods[r->method].shape == RESOLVE;
    JsonNode *defaults = NULL, *list = n;
    if (fam == RESULT_COMPLETION && !is_resolve) {
        defaults = ed_lsp_json_member(n, "itemDefaults");
        JsonNode *items = ed_lsp_json_member(n, "items");
        if (items) list = items;
    } else if (fam == RESULT_SIGNATURE) list = ed_lsp_json_member(n, "signatures");
    gboolean one = n && JSON_NODE_HOLDS_OBJECT(n) && (is_resolve || fam == RESULT_LOCATION);
    guint cnt = one ? 1 : is_resolve ? 0 : arr_len(list);
    if (status == ED_LSP_OK) {
        JsonNode *data = ed_lsp_json_member(defaults, "data");
        JsonNode *shared_data = data ? json_node_copy(data) : NULL;
        if (fam >= RESULT_COMPLETION && fam <= RESULT_ACTION && fam != RESULT_HOVER)
            r->items = g_ptr_array_new_with_free_func(lsp_free);
        if (fam == RESULT_COMPLETION) r->incomplete = truth(ed_lsp_json_member(n, "isIncomplete"));
        if (fam == RESULT_SIGNATURE) {
            r->active_signature = (int)jint(ed_lsp_json_member(n, "activeSignature"), 0, NULL);
            r->active_parameter = (int)jint(ed_lsp_json_member(n, "activeParameter"), 0, NULL);
        }
        for (guint i = 0; r->items && i < cnt; i++) {
            JsonNode *item = one ? n : json_array_get_element(json_node_get_array(list), i);
            void *decoded;
            switch (fam) {
            case RESULT_COMPLETION: {
                JsonNode *ci = item;
                EdLspCompletion *it = lsp_new(LSP_COMPLETION); it->label = copy_string(ci, "label"); it->detail = copy_string(ci, "detail");
                it->documentation = documentation(ed_lsp_json_member(ci, "documentation"), NULL);
                JsonNode *te = ed_lsp_json_member(ci, "textEdit"), *dr = ed_lsp_json_member(defaults, "editRange"), *er = te ? te : dr;
                it->insert_text = g_strdup(te ? ed_lsp_json_string(ed_lsp_json_member(te, "newText")) : ed_lsp_json_member(ci, "textEditText") ? ed_lsp_json_string(ed_lsp_json_member(ci, "textEditText")) : ed_lsp_json_member(ci, "insertText") ? ed_lsp_json_string(ed_lsp_json_member(ci, "insertText")) : it->label);
                it->kind = (int)jint(ed_lsp_json_member(ci, "kind"), 0, NULL);
                it->snippet = jint(ed_lsp_json_member(ci, "insertTextFormat"), jint(ed_lsp_json_member(defaults, "insertTextFormat"), 1, NULL), NULL) == 2;
                it->has_edit = er != NULL;
                if (er) {
                    it->has_insert_range = ed_lsp_json_member(er, "insert") != NULL;
                    it->edit_range = parse_range(it->has_insert_range ? ed_lsp_json_member(er, "replace") : te ? ed_lsp_json_member(te, "range") : dr);
                }
                it->additional_edits = decode_text_edits(ed_lsp_json_member(ci, "additionalTextEdits"));
                JsonNode *cmd = ed_lsp_json_member(ci, "command"), *args = ed_lsp_json_member(cmd, "arguments");
                it->command = copy_string(cmd, "command"); it->arguments = args ? json_node_ref(args) : NULL;
                if (shared_data && JSON_NODE_HOLDS_OBJECT(ci) && !ed_lsp_json_member(ci, "data"))
                    it->resolve_default_data = json_node_ref(shared_data);
                it->payload = json_node_ref(ci);
                decoded = it; break;
            }
            case RESULT_SIGNATURE: {
                JsonNode *sn = item, *pa = ed_lsp_json_member(sn, "parameters");
                EdLspSignature *s = lsp_new(LSP_SIGNATURE); s->label = copy_string(sn, "label");
                s->documentation = documentation(ed_lsp_json_member(sn, "documentation"), NULL);
                s->active_parameter = (int)jint(ed_lsp_json_member(sn, "activeParameter"), -1, NULL); s->parameters = g_ptr_array_new_with_free_func(lsp_free);
                for (guint j = 0; j < arr_len(pa); j++) {
                    JsonNode *v = json_array_get_element(json_node_get_array(pa), j), *label = ed_lsp_json_member(v, "label"); EdLspParameter *pr = lsp_new(LSP_PARAMETER);
                    pr->label = g_strdup(ed_lsp_json_string(label)); pr->has_label_offsets = arr_len(label) == 2;
                    if (pr->has_label_offsets) pr->label_end = (uint32_t)jint(json_array_get_element(json_node_get_array(label), 1), 0, NULL);
                    pr->documentation = documentation(ed_lsp_json_member(v, "documentation"), NULL); g_ptr_array_add(s->parameters, pr);
                }
                decoded = s; break;
            }
            case RESULT_LOCATION: {
                gboolean link = ed_lsp_json_member(item, "targetUri") != NULL;
                EdLspLocation *l = lsp_new(LSP_LOCATION);
                l->uri = copy_string(item, link ? "targetUri" : "uri");
                l->selection_range = parse_range(ed_lsp_json_member(item, link ? "targetSelectionRange" : "range"));
                decoded = l; break;
            }
            case RESULT_SYMBOL: decoded = symbol(item, p->uri, 0); break;
            case RESULT_ACTION: {
                EdLspCodeAction *a = lsp_new(LSP_ACTION); a->title = copy_string(item, "title");
                a->disabled_reason = copy_string(ed_lsp_json_member(item, "disabled"), "reason");
                a->preferred = truth(ed_lsp_json_member(item, "isPreferred")); a->edit = workspace(ed_lsp_json_member(item, "edit"), NULL);
                JsonNode *cn = ed_lsp_json_member(item, "command"), *cmd = cn && JSON_NODE_HOLDS_OBJECT(cn) ? cn : item, *args = ed_lsp_json_member(cmd, "arguments");
                a->command = copy_string(cmd, "command"); a->arguments = args ? json_node_ref(args) : NULL;
                a->payload = json_node_ref(item); decoded = a; break;
            }
            case RESULT_HIGHLIGHT: {
                EdLspHighlight *h = lsp_new(LSP_HIGHLIGHT);
                h->range = parse_range(ed_lsp_json_member(item, "range")); decoded = h; break;
            }
            default: continue;
            }
            g_ptr_array_add(r->items, decoded);
        }
        if (shared_data) json_node_unref(shared_data);
        switch (fam) {
        case RESULT_HOVER: {
            JsonNode *contents = ed_lsp_json_member(n, "contents"); GString *text = g_string_new(NULL);
            gboolean is_arr = contents && JSON_NODE_HOLDS_ARRAY(contents);
            for (guint i = 0, hc = is_arr ? arr_len(contents) : 1; i < hc; i++) {
                gboolean md = FALSE;
                char *s = documentation(is_arr ? json_array_get_element(json_node_get_array(contents), i) : contents, &md);
                if (i) g_string_append(text, "\n\n");
                g_string_append(text, s); g_free(s); r->markdown |= md;
            }
            r->text = g_string_free(text, FALSE); break;
        }
        case RESULT_WORKSPACE: case RESULT_FORMAT:
            r->edit = workspace(n, fam == RESULT_FORMAT ? p : NULL); break;
        case RESULT_PREPARE:
            r->text = copy_string(n, "placeholder"); break;
        case RESULT_TEXT: r->text = g_strdup(ed_lsp_json_string(n)); break;
        default: break;
        }
    }
    queue_event(c, e);
}
/* Queued events of kind (only uri's, unless uri is NULL) dropped unread. */
static void drop_events(EdLsp *c, EdLspEventKind kind, const char *uri) {
    for (GList *l = c->events.head; l;) {
        GList *next = l->next; EdLspEvent *e = l->data;
        if (e->kind == kind && (!uri || !g_strcmp0(e->uri, uri))) ed_lsp_event_free(dequeue(c, l));
        l = next;
    }
}
static void state_event(EdLsp *c, EdLspState state, const char *message) {
    c->state = state;
    EdLspEvent *e = lsp_new(LSP_EVENT); e->kind = ED_LSP_EVENT_STATE; e->state = state; e->message = g_strdup(message);
    queue_event(c, e);
}
static void finish_pending(EdLsp *c, EdLspStatus status, const char *message) {
    GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, c->pending);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        result_event(c, value, status, message, 0, NULL);
        g_hash_table_iter_remove(&it);
    }
}
static void abort_client(EdLsp *c, const char *message) {
    if (c->state == ED_LSP_FAILED || c->state == ED_LSP_EXITED) return;
    finish_pending(c, ED_LSP_TRANSPORT_ERROR, message);
    /* Stop sending immediately. step() disposes the child after its capture
     * callback returns; do not close the shared child's fds from the callback. */
    base_close(c->in_fd); c->in_fd = -1;
    GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, c->applies);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        c->queued_cost -= ((ApplyRequest *)value)->cost;
        g_hash_table_iter_remove(&it);
    }
    state_event(c, ED_LSP_FAILED, message);
}
static gboolean rpc(EdLsp *c, const char *method, JsonNode *id, const char *field, JsonNode *payload) {
    JsonNode *message = jobj("s", "jsonrpc", "2.0");
    JsonObject *o = json_node_get_object(message);
    if (method) json_object_set_string_member(o, "method", method);
    if (id) json_object_set_member(o, "id", id);
    if (field) json_object_set_member(o, field, payload ? payload : json_node_new(JSON_NODE_NULL));
    if (c->state == ED_LSP_FAILED || c->state == ED_LSP_EXITED) { json_node_unref(message); return FALSE; }
    char *text = json_to_string(message, FALSE); size_t len = strlen(text); json_node_unref(message);
    if (len > c->max_message || c->output->len - c->written + len > c->max_message * 2) { g_free(text); abort_client(c, _("LSP output queue limit exceeded")); return FALSE; }
    if (c->written) { g_byte_array_remove_range(c->output, 0, (guint)c->written); c->written = 0; }
    char header[80]; int h = g_snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", len);
    g_byte_array_append(c->output, (guint8 *)header, (guint)h); g_byte_array_append(c->output, (guint8 *)text, (guint)len); g_free(text); return TRUE;
}
static JsonNode *position_node(EdLspPosition p) {
    return jobj("ii", "line", (int64_t)p.line, "character", (int64_t)p.character);
}
static uint64_t request_node(EdLsp *c, int method, const char *name, JsonNode *params, Document *d) {
    Pending *p = lsp_new(LSP_PENDING); p->ticket.id = ++c->next_id; p->method = method; p->ticket.deadline = base_monotonic_ms() + c->timeout_ms;
    p->uri = d ? g_strdup(d->uri) : NULL; p->version = d ? d->version : -1; p->revision = c->revision;
    uint64_t id = p->ticket.id;
    if (!rpc(c, name, json_node_init_int(json_node_alloc(), (int64_t)id), "params", params)) { lsp_free(p); return 0; }
    g_hash_table_insert(c->pending, &p->ticket.id, p); return id;
}
static gboolean send_open(EdLsp *c, Document *d) {
    if (!c->open_close) { d->sent = TRUE; return TRUE; }
    JsonNode *td = jobj("siss", "uri", d->uri, "version", d->version, "languageId", d->language, "text", d->text);
    d->sent = rpc(c, "textDocument/didOpen", NULL, "params", jobj("n", "textDocument", td)); return d->sent;
}
static void dispatch(EdLsp *c, JsonNode *message) {
    if (!JSON_NODE_HOLDS_OBJECT(message) || strcmp(ed_lsp_json_string(ed_lsp_json_member(message, "jsonrpc")), "2.0")) { abort_client(c, _("Invalid JSON-RPC message")); return; }
    const char *method = ed_lsp_json_string(ed_lsp_json_member(message, "method")); JsonNode *id = ed_lsp_json_member(message, "id"), *params = ed_lsp_json_member(message, "params");
    enum incoming { UNKNOWN, CONFIGURATION, APPLY_EDIT, ACKNOWLEDGE, DIAGNOSTICS, MESSAGE };
    static const struct { const char *name; enum incoming kind; } incoming[] = {
        { "workspace/configuration", CONFIGURATION }, { "workspace/applyEdit", APPLY_EDIT },
        { "workspace/workspaceFolders", ACKNOWLEDGE }, { "window/workDoneProgress/create", ACKNOWLEDGE },
        { "window/showMessageRequest", ACKNOWLEDGE }, { "textDocument/publishDiagnostics", DIAGNOSTICS },
        { "window/logMessage", MESSAGE }, { "window/showMessage", MESSAGE },
    };
    enum incoming kind = UNKNOWN;
    for (size_t i = 0; *method && i < G_N_ELEMENTS(incoming); i++)
        if (!strcmp(method, incoming[i].name)) { kind = incoming[i].kind; break; }
    if (*method && id) {
        GType id_type = JSON_NODE_HOLDS_VALUE(id) ? json_node_get_value_type(id) : G_TYPE_INVALID;
        gboolean valid_id = JSON_NODE_HOLDS_NULL(id) || id_type == G_TYPE_STRING || id_type == G_TYPE_INT64;
        JsonNode *res = NULL;
        int err_code = 0;
        const char *err_msg = NULL;
        if (!valid_id) { err_code = -32600; err_msg = "Invalid request ID"; }
        else switch (kind) {
        case CONFIGURATION: {
            res = json_node_new(JSON_NODE_ARRAY); JsonArray *ja = json_array_new(); json_node_take_array(res, ja);
            JsonNode *items = ed_lsp_json_member(params, "items");
            for (guint i = 0; i < arr_len(items); i++) {
                JsonNode *v = c->settings; const char *section = ed_lsp_json_string(ed_lsp_json_member(json_array_get_element(json_node_get_array(items), i), "section"));
                char **parts = g_strsplit(section, ".", -1);
                if (*section) for (guint k = 0; parts[k] && v; k++) v = ed_lsp_json_member(v, parts[k]);
                json_array_add_element(ja, v ? json_node_copy(v) : json_node_new(JSON_NODE_NULL)); g_strfreev(parts);
            }
            break;
        }
        case APPLY_EDIT: {
            size_t id_bytes = strlen(ed_lsp_json_string(id));
            size_t id_cost = sizeof(ApplyRequest) + 128 + id_bytes;
            if (g_hash_table_size(c->applies) >= PENDING_LIMIT || c->state != ED_LSP_READY ||
                c->message_cost + id_cost > 8 * c->max_message - c->queued_cost) {
                err_code = -32603; err_msg = "Editor is not accepting workspace edits";
            }
            else {
                ApplyRequest *a = lsp_new(LSP_APPLY); a->ticket.id = ++c->next_id; a->id = json_node_copy(id); a->ticket.deadline = base_monotonic_ms() + c->timeout_ms;
                a->cost = id_cost;
                g_hash_table_insert(c->applies, &a->ticket.id, a);
                c->queued_cost += a->cost;
                EdLspEvent *e = lsp_new(LSP_EVENT); e->kind = ED_LSP_EVENT_APPLY_EDIT; e->id = a->ticket.id; e->revision = c->revision;
                e->edit = workspace(ed_lsp_json_member(params, "edit"), NULL); e->message = copy_string(params, "label"); queue_event(c, e);
                return;
            }
            break;
        }
        case ACKNOWLEDGE: break; /* rpc() supplies a JSON null result. */
        default: err_code = -32601; err_msg = "Client method is not supported"; break;
        }
        rpc(c, NULL, valid_id ? json_node_copy(id) : json_node_new(JSON_NODE_NULL), err_code ? "error" : "result",
            err_code ? jobj("is", "code", (int64_t)err_code, "message", err_msg) : res);
        return;
    }
    if (*method) {
        if (kind == DIAGNOSTICS) {
            const char *uri = ed_lsp_json_string(ed_lsp_json_member(params, "uri")); Document *d = g_hash_table_lookup(c->documents, uri);
            int64_t version = jint(ed_lsp_json_member(params, "version"), -1, NULL);
            if (!d || (version >= 0 && version != d->version)) return;
            drop_events(c, ED_LSP_EVENT_DIAGNOSTICS, uri);
            EdLspEvent *e = lsp_new(LSP_EVENT); e->kind = ED_LSP_EVENT_DIAGNOSTICS; e->uri = g_strdup(uri); e->version = version; e->revision = c->revision;
            e->diagnostics = decode_diagnostics(ed_lsp_json_member(params, "diagnostics")); queue_event(c, e);
        } else if (kind == MESSAGE) {
            EdLspEvent *e = lsp_new(LSP_EVENT); e->kind = ED_LSP_EVENT_MESSAGE; e->message = copy_string(params, "message"); e->error_code = (int)jint(ed_lsp_json_member(params, "type"), 0, NULL); queue_event(c, e);
        }
        return;
    }
    gboolean id_int = FALSE; uint64_t key = (uint64_t)jint(id, 0, &id_int);
    if (!id_int) return;
    Pending *p = g_hash_table_lookup(c->pending, &key); if (!p) return;
    /* Steal before callbacks that can abort the client and clear the table. */
    g_hash_table_steal(c->pending, &key); JsonNode *err = ed_lsp_json_member(message, "error"), *result = ed_lsp_json_member(message, "result");
    if ((!err && !result) || (err && result)) { lsp_free(p); abort_client(c, _("Invalid JSON-RPC response")); return; }
    if (p->method == INTERNAL_INITIALIZE) {
        if (err || !result) abort_client(c, _("Language server initialization failed"));
        else {
            JsonNode *caps = ed_lsp_json_member(result, "capabilities"), *encoding = ed_lsp_json_member(caps, "positionEncoding");
            if (!caps || (*ed_lsp_json_string(encoding) && strcmp(ed_lsp_json_string(encoding), "utf-16"))) { abort_client(c, _("Server did not negotiate UTF-16 positions")); lsp_free(p); return; }
            static const struct { size_t off; const char *key, *sub; } cap_map[] = {
                { offsetof(EdLspCapabilities, completion), "completionProvider", NULL },
                { offsetof(EdLspCapabilities, signature), "signatureHelpProvider", NULL },
                { offsetof(EdLspCapabilities, formatting), "documentFormattingProvider", NULL },
                { offsetof(EdLspCapabilities, on_type_formatting), "documentOnTypeFormattingProvider", NULL },
                { offsetof(EdLspCapabilities, prepare_rename), "renameProvider", "prepareProvider" },
                { offsetof(EdLspCapabilities, completion_resolve), "completionProvider", "resolveProvider" },
                { offsetof(EdLspCapabilities, action_resolve), "codeActionProvider", "resolveProvider" },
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
            JsonNode *sync = ed_lsp_json_member(caps, "textDocumentSync"); gboolean sync_int = FALSE;
            c->caps.sync_kind = (int)jint(sync, jint(ed_lsp_json_member(sync, "change"), 0, NULL), &sync_int);
            if (c->caps.sync_kind < 0 || c->caps.sync_kind > 2) { abort_client(c, _("Invalid text document synchronization capability")); lsp_free(p); return; }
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
    lsp_free(p);
}
static gboolean valid_wire_value(JsonNode *n, unsigned depth, size_t *left) {
    /* Each structured value can produce an owned result record, a handful of
     * decoded copies and container slots. Large arrays of tiny values count. */
    const size_t slot_cost = 128;
    if (!n || depth > 128 || *left < slot_cost) return FALSE;
    *left -= slot_cost;
    if (JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING) return utf8_ok(json_node_get_string(n));
    if (JSON_NODE_HOLDS_ARRAY(n)) {
        JsonArray *a = json_node_get_array(n);
        for (guint i = 0; i < json_array_get_length(a); i++)
            if (!valid_wire_value(json_array_get_element(a, i), depth + 1, left)) return FALSE;
    } else if (JSON_NODE_HOLDS_OBJECT(n)) {
        JsonObjectIter it; const char *key; JsonNode *value;
        /* The ordered pair: json-c, which the base library links, has its own json_object_iter_next. */
        json_object_iter_init_ordered(&it, json_node_get_object(n));
        while (json_object_iter_next_ordered(&it, &key, &value))
            if (!utf8_ok(key) || !valid_wire_value(value, depth + 1, left)) return FALSE;
    }
    return TRUE;
}
static int feed_server(const void *data, size_t len, void *arg);
EdLsp *ed_lsp_start(const EdLspConfig *config, GError **error) {
    if (!config || !config->argv || !config->argv[0] || !*config->argv[0]) { fail(error, _("Language server command is required")); return NULL; }
    EdLsp *c = g_new0(EdLsp, 1); c->in_fd = -1; c->child.phase = BC_DONE; c->state = ED_LSP_STARTING;
    c->documents = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, lsp_free);
    c->pending = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, lsp_free);
    c->applies = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, lsp_free);
    c->input = g_byte_array_new(); c->output = g_byte_array_new();
    c->timeout_ms = config->request_timeout_ms ? MIN(config->request_timeout_ms, 600000U) : 10000;
    c->shutdown_ms = config->shutdown_timeout_ms ? MIN(config->shutdown_timeout_ms, 10000U) : 1500;
    c->max_message = config->max_message_bytes ? CLAMP(config->max_message_bytes, 1024, 64 * 1024 * 1024) : 16 * 1024 * 1024;
    JsonNode *options = NULL;
    if ((config->initialization_options_json && !(options = ed_lsp_json_parse(config->initialization_options_json, -1, error))) ||
        (config->settings_json && !(c->settings = ed_lsp_json_parse(config->settings_json, -1, error)))) goto failed;
    /* LSP queues stdin throughout the session; base's built-in input is a
     * fixed buffer. Map our pipe and use the shared capture/lifecycle for the rest. */
    int in[2] = {-1, -1};
    struct base_fd_map map = { .dst = STDIN_FILENO };
    const struct base_child_spec spec = {
        .argv = (char *const *)config->argv, .envp = config->envp, .sandbox = config->sandbox,
        .map = &map, .nmaps = 1, .flags = BASE_CHILD_GROUP | BASE_CHILD_CLOSE_FDS, .grace_ms = 250,
        .out = {.feed = feed_server, .arg = c},
        .err = {.buf = c->stderr_text, .cap = sizeof c->stderr_text, .keep = BASE_RUN_TAIL},
    };
    if (pipe2(in, O_CLOEXEC | O_NONBLOCK) < 0 || (map.src = in[0], fcntl(in[0], F_SETFL, 0) < 0) || base_child_start(&c->child, &spec) < 0) {
        int saved = errno;
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        fail(error, g_strerror(saved)); goto failed;
    }
    close(in[0]); c->in_fd = in[1];
    /* With stdin externally mapped, stdout is the first capture descriptor. */
    struct pollfd fds[BASE_CHILD_POLL_MAX]; base_child_pollfds(&c->child, fds, NULL); c->out_fd = fds[0].fd;
    /* Advertise only data we decode and policies the editor can enforce. */
    const char *cap_json = "{\"general\":{\"positionEncodings\":[\"utf-16\"]},\"workspace\":{\"applyEdit\":true,\"configuration\":true,\"workspaceEdit\":{\"documentChanges\":true,\"resourceOperations\":[\"create\",\"rename\",\"delete\"],\"failureHandling\":\"undo\",\"changeAnnotationSupport\":{}},\"symbol\":{}},\"textDocument\":{\"synchronization\":{\"didSave\":true},\"completion\":{\"completionItem\":{\"snippetSupport\":false,\"documentationFormat\":[\"markdown\",\"plaintext\"],\"deprecatedSupport\":true,\"preselectSupport\":true,\"insertReplaceSupport\":true,\"resolveSupport\":{\"properties\":[\"documentation\",\"detail\",\"additionalTextEdits\"]}}},\"hover\":{\"contentFormat\":[\"markdown\",\"plaintext\"]},\"signatureHelp\":{\"signatureInformation\":{\"documentationFormat\":[\"markdown\",\"plaintext\"],\"parameterInformation\":{\"labelOffsetSupport\":true},\"activeParameterSupport\":true},\"contextSupport\":true},\"definition\":{\"linkSupport\":true},\"declaration\":{\"linkSupport\":true},\"typeDefinition\":{\"linkSupport\":true},\"implementation\":{\"linkSupport\":true},\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true},\"publishDiagnostics\":{\"relatedInformation\":true,\"versionSupport\":true,\"tagSupport\":{\"valueSet\":[1,2]},\"codeDescriptionSupport\":true,\"dataSupport\":true},\"codeAction\":{\"codeActionLiteralSupport\":{\"codeActionKind\":{\"valueSet\":[\"\",\"quickfix\",\"refactor\",\"refactor.extract\",\"refactor.inline\",\"refactor.rewrite\",\"source\",\"source.organizeImports\"]}},\"isPreferredSupport\":true,\"disabledSupport\":true,\"dataSupport\":true,\"resolveSupport\":{\"properties\":[\"edit\"]}},\"rename\":{\"prepareSupport\":true}}}";
    JsonNode *p = jobj(config->root_uri ? "innns" : "innn0", "processId", (int64_t)getpid(),
                       "clientInfo", jobj("ss", "name", "LOCachy edit", "version", "1"),
                       "capabilities", ed_lsp_json_parse(cap_json, -1, NULL), "initializationOptions", options,
                       "rootUri", config->root_uri);
    request_node(c, INTERNAL_INITIALIZE, "initialize", p, NULL); return c;
failed:
    if (options) json_node_free(options);
    ed_lsp_free(c); return NULL;
}
EdLspStatusView ed_lsp_status(const EdLsp *c) { return (EdLspStatusView){c->state, &c->caps, c->stderr_text, c->revision}; }
EdLspEvent *ed_lsp_next_event(EdLsp *c) { return c ? dequeue(c, c->events.head) : NULL; }
/* A caller's request still pending retired: the server told to cancel it,
 * the caller given status and message. Stolen first: sending can abort. */
static void retire(EdLsp *c, uint64_t id, EdLspStatus status, const char *message) {
    Pending *p = g_hash_table_lookup(c->pending, &id); if (!p || p->method < 0) return;
    g_hash_table_steal(c->pending, &id);
    rpc(c, "$/cancelRequest", NULL, "params", jobj("i", "id", (int64_t)id));
    result_event(c, p, status, message, 0, NULL); lsp_free(p);
}
void ed_lsp_cancel(EdLsp *c, uint64_t id) { retire(c, id, ED_LSP_CANCELLED, _("Request cancelled")); }
/* Snapshot IDs, not borrowed values: publishing can abort and clear a table. */
static size_t ticket_ids(GHashTable *table, uint64_t ids[PENDING_LIMIT], int64_t until, const char *uri) {
    GHashTableIter it; gpointer value; size_t n = 0;
    g_hash_table_iter_init(&it, table);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        const Ticket *ticket = value;
        if (uri) {
            const Pending *p = value;
            if (p->method < 0 || (g_strcmp0(p->uri, uri) && !methods[p->method].workspace_revision)) continue;
        }
        if (ticket->deadline <= until) ids[n++] = ticket->id;
    }
    return n;
}
static void invalidate(EdLsp *c, const char *uri) {
    c->revision++;
    uint64_t ids[PENDING_LIMIT]; size_t n = ticket_ids(c->pending, ids, INT64_MAX, uri);
    for (size_t i = 0; i < n; i++) retire(c, ids[i], ED_LSP_STALE, _("Document changed while request was pending"));
    /* Drop already queued responses too: the UI may not have consumed them yet. */
    drop_events(c, ED_LSP_EVENT_DIAGNOSTICS, uri);
    for (GList *l = c->events.head; l; l = l->next) {
        EdLspEvent *e = l->data;
        if (e->kind == ED_LSP_EVENT_RESULT && e->status == ED_LSP_OK && (!g_strcmp0(e->uri, uri) || methods[e->result.method].workspace_revision)) e->status = ED_LSP_STALE;
    }
    EdLspEvent *e = lsp_new(LSP_EVENT); e->kind = ED_LSP_EVENT_DIAGNOSTICS; e->uri = g_strdup(uri); e->version = -1; e->revision = c->revision; e->diagnostics = decode_diagnostics(NULL); queue_event(c, e);
}
gboolean ed_lsp_open(EdLsp *c, const char *uri, const char *language, const char *text, int64_t version, GError **error) {
    if (c->state != ED_LSP_STARTING && c->state != ED_LSP_READY) return fail(error, _("Language server is not running"));
    char *path = ed_lsp_uri_path(uri); gboolean valid_uri = path != NULL; g_free(path);
    if (!valid_uri || !utf8_ok(language) || !utf8_ok(text) || version < 0 || version > INT32_MAX || strlen(text) > c->max_message / 2 || g_hash_table_contains(c->documents, uri)) return fail(error, _("Invalid or already open document"));
    Document *d = lsp_new(LSP_DOCUMENT); d->uri = g_strdup(uri); d->language = g_strdup(language); d->text = g_strdup(text); d->version = version;
    g_hash_table_insert(c->documents, d->uri, d); invalidate(c, uri); return c->state == ED_LSP_STARTING || send_open(c, d);
}
const char *ed_lsp_document(EdLsp *c, const char *uri, int64_t *version) { Document *d = g_hash_table_lookup(c->documents, uri); if (!d) return NULL; if (version) *version = d->version; return d->text; }
gboolean ed_lsp_change(EdLsp *c, const char *uri, size_t start, size_t end, const char *replacement, int64_t version, GError **error) {
    if (c->state != ED_LSP_STARTING && c->state != ED_LSP_READY) return fail(error, _("Language server is not running"));
    Document *d = g_hash_table_lookup(c->documents, uri); EdLspRange r;
    size_t length = d ? strlen(d->text) : 0, offsets[] = {start, end};
    if (!d || !utf8_ok(replacement) || version <= d->version || version > INT32_MAX ||
        convert_range(d->text, length, offsets, &r, TRUE) != 2) return fail(error, _("Invalid document change or version"));
    size_t size = length - (end - start) + strlen(replacement); if (size > c->max_message / 2) return fail(error, _("Document exceeds message limit"));
    GString *s = g_string_new_len(d->text, start); g_string_append(s, replacement); g_string_append(s, d->text + end); g_free(d->text); d->text = g_string_free(s, FALSE); d->version = version; invalidate(c, uri);
    if (c->state != ED_LSP_READY || !d->sent || !c->caps.sync_kind) return TRUE;
    JsonNode *changes = json_node_new(JSON_NODE_ARRAY), *change = jobj("s", "text", c->caps.sync_kind == 2 ? replacement : d->text);
    json_node_take_array(changes, json_array_new());
    if (c->caps.sync_kind == 2) json_object_set_member(json_node_get_object(change), "range", jobj("nn", "start", position_node(r.start), "end", position_node(r.end)));
    json_array_add_element(json_node_get_array(changes), change);
    return rpc(c, "textDocument/didChange", NULL, "params", jobj("nn", "textDocument", jobj("si", "uri", d->uri, "version", d->version), "contentChanges", changes));
}
gboolean ed_lsp_document_notify(EdLsp *c, const char *uri, EdLspDocumentEvent event, GError **error) {
    gboolean closing = event == ED_LSP_DOCUMENT_CLOSE;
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
uint64_t ed_lsp_request(EdLsp *c, const EdLspRequest *r, GError **error) {
    if (!r || (unsigned)r->method >= G_N_ELEMENTS(methods) || c->state != ED_LSP_READY || g_hash_table_size(c->pending) >= PENDING_LIMIT) { fail(error, _("Server is not ready or request limit reached")); return 0; }
    const struct lsp_method *m = &methods[r->method];
    gboolean no_doc = m->shape == QUERY || m->shape == EXECUTE || m->shape == RESOLVE;
    Document *d = r->uri ? g_hash_table_lookup(c->documents, r->uri) : NULL; EdLspRange range_value = {0};
    if ((!no_doc && !d) || (r->uri && !d)) { fail(error, _("Document is not open")); return 0; }
    gboolean has_range = m->shape == RANGE, has_pos = has_range || m->shape == POSITION;
    if (has_pos) {
        size_t offsets[] = {r->offset, has_range ? r->end_offset : r->offset};
        unsigned valid = convert_range(d->text, strlen(d->text), offsets, &range_value, TRUE);
        if (!valid) { fail(error, _("Invalid UTF-8 request offset")); return 0; }
        if (valid != 2) { fail(error, _("Invalid UTF-8 request range")); return 0; }
    }
    JsonNode *p = NULL;
    if (m->shape == RESOLVE) {
        const EdLspCompletion *completion = r->method == ED_LSP_COMPLETION_RESOLVE ? r->completion : NULL;
        JsonNode *node = completion ? completion->payload : r->payload;
        if (!node || !JSON_NODE_HOLDS_OBJECT(node)) { fail(error, _("Resolve requires an object payload")); return 0; }
        if (completion && completion->resolve_default_data) {
            /* Copy the outer object only; don't modify the event's original item
             * or expand the shared default for every completion in the list. */
            p = jobj("n", "data", json_node_ref(completion->resolve_default_data));
            JsonObjectIter it; const char *key; JsonNode *value;
            json_object_iter_init_ordered(&it, json_node_get_object(node));
            while (json_object_iter_next_ordered(&it, &key, &value))
                json_object_set_member(json_node_get_object(p), key, json_node_ref(value));
        } else p = json_node_ref(node);
    } else if (m->shape == EXECUTE) {
        if (!r->command || !*r->command) { fail(error, _("Command is required")); return 0; }
        if (r->arguments && !JSON_NODE_HOLDS_ARRAY(r->arguments)) { fail(error, _("Command arguments must be an array")); return 0; }
        JsonNode *args = r->arguments ? json_node_ref(r->arguments) : json_node_new(JSON_NODE_ARRAY);
        if (!r->arguments) json_node_take_array(args, json_array_new());
        p = jobj("sn", "command", r->command, "arguments", args);
    } else if (m->shape == QUERY) p = jobj("s", "query", r->text);
    else {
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
                const EdLspDiagnostic *diag = g_ptr_array_index(r->diagnostics, i);
                if (diag->payload) json_array_add_element(ja, json_node_ref(diag->payload));
            }
            json_object_set_member(po, "context", jobj("ni", "diagnostics", a, "triggerKind", (int64_t)1));
        }
        if (m->result == RESULT_FORMAT) {
            json_object_set_member(po, "options", jobj("ib", "tabSize", (int64_t)4, "insertSpaces", r->insert_spaces));
            if (r->method == ED_LSP_ON_TYPE_FORMAT) json_object_set_string_member(po, "ch", r->text ? r->text : "");
        }
    }
    return request_node(c, r->method, m->name, p, d);
}
gboolean ed_lsp_reply_apply_edit(EdLsp *c, uint64_t token, gboolean applied, const char *reason, GError **error) {
    ApplyRequest *a = g_hash_table_lookup(c->applies, &token); if (!a) return fail(error, _("Workspace edit request has expired"));
    JsonNode *result = jobj("b", "applied", applied); if (!applied && reason) json_object_set_string_member(json_node_get_object(result), "failureReason", reason);
    JsonNode *id = json_node_copy(a->id);
    c->queued_cost -= a->cost;
    g_hash_table_remove(c->applies, &token);
    return rpc(c, NULL, id, "result", result);
}
static void finish_applies(EdLsp *c, int64_t until, const char *message) {
    uint64_t ids[PENDING_LIMIT]; size_t n = ticket_ids(c->applies, ids, until, NULL);
    for (size_t i = 0; i < n; i++) ed_lsp_reply_apply_edit(c, ids[i], FALSE, message, NULL);
}
void ed_lsp_shutdown(EdLsp *c) {
    if (c->state == ED_LSP_EXITED || c->state == ED_LSP_FAILED || c->state == ED_LSP_STOPPING) return;
    if (c->state == ED_LSP_STARTING) { abort_client(c, _("Stopped before initialization completed")); return; }
    /* Retire every request before asking the server to shut down. */
    finish_applies(c, INT64_MAX, "Editor is shutting down");
    drop_events(c, ED_LSP_EVENT_APPLY_EDIT, NULL);
    if (c->state == ED_LSP_FAILED) return;
    finish_pending(c, ED_LSP_CANCELLED, _("Server shutting down"));
    state_event(c, ED_LSP_STOPPING, _("Language server shutting down"));
    c->stop_deadline = base_monotonic_ms() + c->shutdown_ms;
    request_node(c, INTERNAL_SHUTDOWN, "shutdown", json_node_new(JSON_NODE_NULL), NULL);
}
static void deadlines(EdLsp *c) {
    int64_t now = base_monotonic_ms(); uint64_t ids[PENDING_LIMIT];
    size_t n = ticket_ids(c->pending, ids, now, NULL);
    for (size_t i = 0; i < n; i++) {
        Pending *p = g_hash_table_lookup(c->pending, &ids[i]);
        if (!p) continue;
        if (p->method >= 0) retire(c, ids[i], ED_LSP_TIMEOUT, _("Language server request timed out"));
        else if (p->method == INTERNAL_INITIALIZE) abort_client(c, _("Language server initialization timed out"));
        else g_hash_table_remove(c->pending, &ids[i]);
    }
    finish_applies(c, now, "Editor did not accept the edit before timeout");
    if (c->state == ED_LSP_STOPPING && c->stop_deadline && now >= c->stop_deadline) {
        base_child_terminate(&c->child); c->stop_deadline = 0;
    }
}
static int feed_server(const void *data, size_t len, void *arg) {
    EdLsp *c = arg;
    if (c->state == ED_LSP_FAILED) return -1;
    if (c->overflow) return 0; /* The next step reports this queue failure. */
    g_byte_array_append(c->input, data, (guint)len);
    while (c->input->len && c->state != ED_LSP_FAILED) {
        if (!c->content_length) {
            guint boundary = 0; gboolean found = FALSE;
            for (guint i = 0; i + 3 < c->input->len; i++) if (!memcmp(c->input->data + i, "\r\n\r\n", 4)) { boundary = i; found = TRUE; break; }
            if (!found) { if (c->input->len > HEADER_LIMIT) abort_client(c, _("LSP header exceeds limit")); break; }
            if (boundary > HEADER_LIMIT || memchr(c->input->data, 0, boundary)) { abort_client(c, _("Invalid LSP header")); break; }
            char *header = g_strndup((char *)c->input->data, boundary); char **lines = g_strsplit(header, "\r\n", -1); size_t size = 0;
            for (guint i = 0; lines[i]; i++) {
                char *colon = strchr(lines[i], ':'); if (!colon) { size = 0; break; }
                *colon++ = 0;
                if (!g_ascii_strcasecmp(lines[i], "Content-Length")) {
                    char *val = g_strstrip(colon), *end = NULL; errno = 0; guint64 len = g_ascii_strtoull(val, &end, 10);
                    if (size || !g_ascii_isdigit(*val) || errno || *end || !len || len > c->max_message) { size = 0; break; }
                    size = (size_t)len;
                }
            }
            g_strfreev(lines); g_free(header);
            if (!size) { abort_client(c, _("Invalid or oversized Content-Length")); break; }
            c->content_length = size; g_byte_array_remove_range(c->input, 0, boundary + 4);
        }
        if (c->input->len < c->content_length) break;
        size_t body_size = c->content_length;
        c->content_length = 0;
        g_autoptr(GError) error = NULL;
        JsonNode *msg = ed_lsp_json_parse((char *)c->input->data, (gssize)body_size, &error);
        g_byte_array_remove_range(c->input, 0, (guint)body_size);
        if (!msg) { abort_client(c, error ? error->message : _("Malformed JSON-RPC body")); break; }
        size_t budget = 8 * c->max_message, left = budget - 4 * body_size;
        if (!valid_wire_value(msg, 0, &left)) {
            json_node_free(msg); abort_client(c, _("Invalid or excessively nested JSON-RPC value")); break;
        }
        c->message_cost = budget - left;
        dispatch(c, msg); json_node_unref(msg);
        c->message_cost = 0;
        if (c->overflow) break;
    }
    return c->state == ED_LSP_FAILED ? -1 : 0;
}
void ed_lsp_step(EdLsp *c, unsigned wait_ms) {
    if (!c) return;
    if (c->overflow) {
        EdLspEvent *e;
        while ((e = ed_lsp_next_event(c))) ed_lsp_event_free(e);
        abort_client(c, _("LSP event queue limit exceeded")); c->overflow = FALSE;
    }
    deadlines(c);
    if (c->state == ED_LSP_FAILED) { if (c->child.pid > 0) base_child_dispose(&c->child); return; }
    if (c->child.phase == BC_DONE) return;
    struct pollfd fds[BASE_CHILD_POLL_MAX + 1]; int child_wait;
    size_t count = base_child_pollfds(&c->child, fds, &child_wait);
    int timeout = MIN((int)MIN(wait_ms, 1000U), child_wait); int64_t now = base_monotonic_ms(); GHashTableIter it; gpointer value;
    GHashTable *tables[] = {c->pending, c->applies};
    for (size_t i = 0; i < G_N_ELEMENTS(tables); i++) {
        g_hash_table_iter_init(&it, tables[i]);
        while (g_hash_table_iter_next(&it, NULL, &value)) timeout = MIN(timeout, (int)MAX(0, ((Ticket *)value)->deadline - now));
    }
    if (c->stop_deadline) timeout = MIN(timeout, (int)MAX(0, c->stop_deadline - now));
    if (!g_queue_is_empty(&c->events) || c->state == ED_LSP_FAILED) timeout = 0;
    fds[count] = (struct pollfd){ .fd = c->child.phase == BC_RUNNING && c->output->len > c->written ? c->in_fd : -1, .events = POLLOUT };
    int ready = poll(fds, count + 1, timeout);
    if (ready < 0 && errno != EINTR) abort_client(c, _("Polling language server failed"));
    int rc = base_child_step(&c->child, fds, ready > 0 ? count : 0);
    if (rc < 0) abort_client(c, g_strerror(errno));
    else if (rc > 0 && c->state == ED_LSP_STOPPING) { base_close(c->in_fd); c->in_fd = -1; state_event(c, ED_LSP_EXITED, _("Language server exited")); }
    else if ((rc > 0 || c->child.phase == BC_DRAINING) && c->state != ED_LSP_STOPPING) abort_client(c, _("Language server exited unexpectedly"));
    if (ready > 0 && c->in_fd >= 0 && fds[count].revents && c->child.phase == BC_RUNNING) {
        ssize_t n = base_write_no_sigpipe(c->in_fd, c->output->data + c->written, MIN(c->output->len - c->written, 256 * 1024));
        if (n > 0) c->written += (size_t)n;
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) abort_client(c, _("Language server stdin closed"));
        if (c->written == c->output->len) { g_byte_array_set_size(c->output, 0); c->written = 0; }
    }
    /* A shared setup/I/O failure enters termination before step() returns
     * its errno. Don't replace that reason with a secondary stdout EOF. */
    if (c->child.phase == BC_RUNNING && (c->state == ED_LSP_READY || c->state == ED_LSP_STARTING)) {
        count = base_child_pollfds(&c->child, fds, NULL);
        size_t i = 0; while (i < count && fds[i].fd != c->out_fd) i++;
        if (i == count) abort_client(c, _("Language server stdout closed"));
    }
    deadlines(c);
    if (c->state == ED_LSP_FAILED) base_child_dispose(&c->child);
}
void ed_lsp_free(EdLsp *c) {
    if (!c) return;
    base_close(c->in_fd); c->in_fd = -1;
    if (c->child.pid > 0) base_child_dispose(&c->child);
    g_hash_table_unref(c->documents); g_hash_table_unref(c->pending); g_hash_table_unref(c->applies);
    g_queue_clear_full(&c->events, lsp_free); g_byte_array_unref(c->input); g_byte_array_unref(c->output);
    if (c->settings) json_node_free(c->settings);
    g_free(c->caps.completion_triggers); g_free(c->caps.signature_triggers); g_free(c->caps.signature_retriggers); g_free(c->caps.format_triggers); g_free(c);
}
