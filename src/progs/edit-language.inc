/* SPDX-License-Identifier: GPL-3.0-or-later
 * Language server UI/controller. Included immediately before edit-actions.inc.
 * Hooks in edit.c: language_changed at the end of moved; language_closed before
 * freeing a document; language_saved after a successful save; language_tick at
 * the start of step; cap input polling while servers are attached;
 * language_done before program cleanup. Editor commands dispatch LSP requests.
 * All results come from the configured real stdio server. No heuristic engine.
 *
 * Which LSP language id a document has, which server type serves it and that
 * server's default command and initializationOptions come from the language
 * catalog (EDIT_LANGUAGES, a JSON file installed beside the queries). The
 * user's ~/.config/locachy/edit-lsp.json overrides a server's command,
 * settings and initializationOptions; it is written one changed member at a
 * time through the shared locked transaction (conf_transaction). Without a
 * readable catalog no language server is offered, and the reason is shown.
 */
#include "edit-lsp.h"
#include <json-glib/json-glib.h>
#include <dirent.h>

#ifndef EDIT_LANGUAGES
#define EDIT_LANGUAGES "/usr/local/share/locachy/edit/languages.json"
#endif

struct language_server {
    char *language, *root;
    EdLsp *client;
};
struct language_document {
    struct doc *doc;
    struct language_server *server;
    char *uri;
    EdLspEvent *diagnostics;
    int saving;
};
struct language_request_ui {
    struct language_server *server;
    uint64_t id;
    struct doc *doc;
    size_t cursor;
    int automatic, pointer_hover;
    EdLspMethod method;
};
static GPtrArray *language_servers, *language_documents, *language_requests;
static JsonNode *language_settings;
/* The catalog, read once and kept for the process (ids returned point into
 * it), or NULL with the reason in language_catalog_error. */
static JsonNode *language_catalog;
static char *language_catalog_error, *language_config_error;
static int language_busy, language_presenting, language_auto_completion = 1;
static int language_save_resume;
static int language_auto_signature = 1, language_auto_hover = 1, language_format_save;
static int language_show_diagnostics = 1, language_format_typing;
/* The Language Server menu's toggles, in its order: edit-lsp.json's
 * options.<key>, its label, the value in use. */
static const struct { const char *key, *label; int *value; } language_options[] = {
    {"completion", N_("Automatic Completion"), &language_auto_completion},
    {"signature", N_("Automatic Signature Help"), &language_auto_signature},
    {"hover", N_("Hover Information"), &language_auto_hover},
    {"formatOnSave", N_("Format on Save"), &language_format_save},
    {"diagnostics", N_("Diagnostic Notifications"), &language_show_diagnostics},
    {"formatOnTyping", N_("Format on Typing"), &language_format_typing},
};
static double language_hover_due;
static struct doc *language_hover_doc;
static size_t language_hover_offset;
static struct doc *language_trigger_doc;
static char *language_trigger;
static int language_tick_changed;
static const void *language_picker_arg;

static int language_config_path(char path[PATH_MAX])
{
    struct base_user user;
    uid_t uid = geteuid();
    if (base_user(uid ? uid : EDIT_USER, &user) < 0) { if (errno == ENOENT) errno = EACCES; return -1; }
    return base_path_join(path, PATH_MAX, user.home, ".config/locachy/edit-lsp.json");
}
enum { LANGUAGE_CONFIG_MAX = (1u << 20) - 1 };
static JsonNode *language_read_settings(const char *path, GError **error)
{
    int fd = base_user_open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) return NULL;
    struct stat st;
    int e = fstat(fd, &st) < 0 ? errno : !S_ISREG(st.st_mode) ? EINVAL :
            st.st_size < 0 || st.st_size > LANGUAGE_CONFIG_MAX ? EFBIG : 0;
    g_autofree char *buf = e ? NULL : malloc((size_t)st.st_size + 1);
    if (!e && !buf) e = ENOMEM;
    ssize_t n = e ? -1 : base_read_regular_fd(fd, buf, (size_t)st.st_size + 1);
    if (n < 0 && !e) e = errno == ENOENT ? EIO : errno;
    base_close(fd);
    if (e) { errno = e; return NULL; }
    JsonNode *root = ed_lsp_json_parse(buf, (gssize)n, error);
    if (root && JSON_NODE_HOLDS_OBJECT(root)) return root;
    if (root) {
        json_node_free(root);
        g_set_error_literal(error, g_quark_from_static_string("edit-lsp"), 1, _("it is not a JSON object"));
    }
    errno = EINVAL;
    return NULL;
}
static void language_init(void)
{
    if (language_servers) return;
    language_servers = g_ptr_array_new(); language_documents = g_ptr_array_new(); language_requests = g_ptr_array_new_with_free_func(g_free);
    /* The catalog read once: an object with a "languages" array and a "servers"
     * object. A missing or malformed one is kept as its reason. */
    if (!language_catalog && !language_catalog_error) {
        g_autofree char *text = NULL;
        g_autoptr(GError) error = NULL;
        gsize length = 0;
        JsonNode *root = NULL;
        if (g_file_get_contents(EDIT_LANGUAGES, &text, &length, &error)) root = ed_lsp_json_parse(text, (gssize)length, &error);
        JsonNode *languages = ed_lsp_json_member(root, "languages"), *servers = ed_lsp_json_member(root, "servers");
        if (root && !(languages && JSON_NODE_HOLDS_ARRAY(languages) && servers && JSON_NODE_HOLDS_OBJECT(servers))) {
            json_node_free(root); root = NULL;
            language_catalog_error = g_strdup_printf(_("Language catalog %s is not an object with \"languages\" and \"servers\"; no language server is offered."), EDIT_LANGUAGES);
        } else if (!root) {
            language_catalog_error = g_strdup_printf(_("Language catalog %s cannot be read (%s); no language server is offered."), EDIT_LANGUAGES,
                                                     error ? error->message : _("it is empty"));
        }
        language_catalog = root;
    }
    struct doc *note = cur_tab() ? cur_tab()->doc : NULL;
    if (language_catalog_error && note) post(note, NOTE_ERROR, 0, 8, "%s", language_catalog_error);
    char path[PATH_MAX] = "";
    g_autoptr(GError) error = NULL;
    if (language_config_path(path) == 0) language_settings = language_read_settings(path, &error);
    int e = errno;
    if (!language_settings && e != ENOENT) {
        language_config_error = g_strdup_printf(_("Cannot use language settings from %s: %s. Fix or move it."),
                                                path, error ? error->message : strerror(e));
        if (note) post(note, NOTE_ERROR, 0, 8, "%s", language_config_error);
        return;
    }
    if (!language_settings) language_settings = json_node_init_object(json_node_alloc(), json_object_new());
    JsonNode *options = ed_lsp_json_member(language_settings, "options");
    for (size_t i = 0; i < G_N_ELEMENTS(language_options); i++) {
        JsonNode *v = ed_lsp_json_member(options, language_options[i].key);
        if (v && JSON_NODE_HOLDS_VALUE(v) && json_node_get_value_type(v) == G_TYPE_BOOLEAN) *language_options[i].value = json_node_get_boolean(v);
    }
}
/* One change to edit-lsp.json: the member at path (two or three object keys,
 * the objects on the way made where missing) set to value. Merged into what
 * the file holds when it is written, never a copy of what this window read. */
struct language_change {
    const char *path[3];
    JsonNode *value;
    int invalid;            /* the file is not a JSON object */
    const char *not_object; /* a key on the way holds something else */
};
static int language_change_apply(JsonNode *root, struct language_change *c)
{
    JsonObject *at = json_node_get_object(root);
    int n = c->path[2] ? 3 : 2;
    for (int i = 0; i < n - 1; i++) {
        JsonNode *next = json_object_get_member(at, c->path[i]);
        if (!next) { json_object_set_object_member(at, c->path[i], json_object_new()); next = json_object_get_member(at, c->path[i]); }
        else if (!JSON_NODE_HOLDS_OBJECT(next)) { c->not_object = c->path[i]; return -1; }
        at = json_node_get_object(next);
    }
    json_object_set_member(at, c->path[n - 1], json_node_copy(c->value));
    return 0;
}
/* conf_transaction's transform: runs under the file's lock, on its bytes. */
static int language_merge(const char *original, size_t length, int exists, char **replacement, size_t *replacement_length, void *arg)
{
    struct language_change *c = arg;
    if (length > LANGUAGE_CONFIG_MAX) { errno = EFBIG; return -1; }
    JsonNode *root = exists ? ed_lsp_json_parse(original, (gssize)length, NULL) : json_node_init_object(json_node_alloc(), json_object_new());
    if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
        if (root) json_node_free(root);
        c->invalid = 1; errno = EINVAL; return -1;
    }
    if (language_change_apply(root, c) < 0) { json_node_free(root); errno = EINVAL; return -1; }
    g_autofree char *text = json_to_string(root, TRUE);
    json_node_free(root);
    size_t n = strlen(text);
    if (n >= LANGUAGE_CONFIG_MAX) { errno = EFBIG; return -1; }
    if (exists && length == n + 1 && !memcmp(original, text, n) && original[n] == '\n') return 1;
    char *out = malloc(n + 1);
    if (!out) return -1;
    memcpy(out, text, n); out[n] = '\n'; *replacement = out; *replacement_length = n + 1;
    return 0;
}
/* The change written through the shared locked transaction, as the user; the
 * in-memory settings follow only when it was written. 0, or -1 with the reason
 * shown. */
static int language_store(const char *a, const char *b, const char *c, JsonNode *value)
{
    struct language_change change = {{a, b, c}, value, 0, NULL};
    char path[PATH_MAX] = "", dir[PATH_MAX];
    int result = language_config_path(path);
    if (result == 0) result = base_path_parent(path, dir, sizeof dir);
    int entered = result == 0 ? base_user_enter() : -1;
    if (entered >= 0) {
        result = base_mkdir_p(dir, 0700);
        if (result == 0) result = conf_transaction(path, language_merge, &change);
        result = base_user_leave(entered, result);
    } else result = -1;
    int e = errno, written = result == 0;
    if (written) {
        /* The written change in memory too; if this window read the file
         * before it took its present shape, the file just written counts. */
        if (!language_settings || language_change_apply(language_settings, &change) < 0) {
            JsonNode *fresh = language_read_settings(path, NULL);
            if (fresh) {
                g_clear_pointer(&language_settings, json_node_free);
                g_clear_pointer(&language_config_error, g_free);
                language_settings = fresh;
            } else {
                e = errno; result = -1;
                g_clear_pointer(&language_settings, json_node_free);
                g_free(language_config_error);
                language_config_error = g_strdup_printf(_("Language settings were written to %s, but could not be read back: %s"), path, strerror(e));
            }
        }
    }
    if (result < 0) {
        char text[PATH_MAX + 256];
        if (written) base_copy_z(text, sizeof text, language_config_error);
        else if (change.invalid) snprintf(text, sizeof text, _("%s is not valid JSON; fix or move it; nothing was changed."), path);
        else if (change.not_object) snprintf(text, sizeof text, _("%s: \"%s\" is not a JSON object; fix or move it; nothing was changed."), path, change.not_object);
        else snprintf(text, sizeof text, _("Cannot save language settings to %s: %s"), path, strerror(e));
        struct doc *note = cur_tab() ? cur_tab()->doc : NULL;
        if (note) post(note, NOTE_ERROR, 0, 8, "%s", text);
        else error_box(text);
    }
    return result;
}
/* The LSP language id of d (syntax name, else extension, else "text"), and
 * when server_type is non-NULL, the catalog's server type (else id). */
static const char *language_id(struct doc *d, const char **server_type)
{
    JsonNode *ln = ed_lsp_json_member(language_catalog, "languages");
    JsonArray *languages = ln && JSON_NODE_HOLDS_ARRAY(ln) ? json_node_get_array(ln) : NULL;
    const char *name = syntax_name(d->lang), *suffix = strrchr(d->path, '.');
    for (int pass = 0; pass < 2; pass++) {
        const char *want = pass ? suffix : name;
        if (!want) break;
        for (guint i = 0; languages && i < json_array_get_length(languages); i++) {
            JsonNode *entry = json_array_get_element(languages, i);
            const char *eid = ed_lsp_json_string(ed_lsp_json_member(entry, "id"));
            JsonNode *an = ed_lsp_json_member(entry, pass ? "extensions" : "syntax");
            JsonArray *list = an && JSON_NODE_HOLDS_ARRAY(an) ? json_node_get_array(an) : NULL;
            if (!*eid || !list) continue;
            for (guint j = 0; j < json_array_get_length(list); j++) {
                if (!strcmp(ed_lsp_json_string(json_array_get_element(list, j)), want)) {
                    const char *srv = ed_lsp_json_string(ed_lsp_json_member(entry, "server"));
                    if (server_type) *server_type = *srv ? srv : eid;
                    return eid;
                }
            }
        }
    }
    if (server_type) *server_type = "text";
    return "text";
}
/* The user's command (an argv array, or a non-empty string), else the catalog's. */
static char **language_command(const char *type)
{
    if (language_config_error) return NULL;
    JsonNode *user = ed_lsp_json_member(ed_lsp_json_member(ed_lsp_json_member(language_settings, "servers"), type), "command");
    JsonNode *cmd = (user && (JSON_NODE_HOLDS_ARRAY(user) || *ed_lsp_json_string(user)))
                    ? user : ed_lsp_json_member(ed_lsp_json_member(ed_lsp_json_member(language_catalog, "servers"), type), "command");
    if (cmd && JSON_NODE_HOLDS_ARRAY(cmd)) {
        JsonArray *a = json_node_get_array(cmd); guint n = json_array_get_length(a); char **argv = g_new0(char *, n + 1);
        for (guint i = 0; i < n; i++) argv[i] = g_strdup(ed_lsp_json_string(json_array_get_element(a, i)));
        return argv;
    }
    char **argv = NULL; if (*ed_lsp_json_string(cmd)) g_shell_parse_argv(ed_lsp_json_string(cmd), NULL, &argv, NULL); return argv;
}
static struct language_document *language_binding(struct doc *d)
{
    for (guint i = 0; language_documents && i < language_documents->len; i++) {
        struct language_document *b = g_ptr_array_index(language_documents, i); if (b->doc == d) return b;
    }
    return NULL;
}
static char *language_root(struct doc *d, JsonNode *config)
{
    const char *configured = ed_lsp_json_string(ed_lsp_json_member(config, "root"));
    if (g_path_is_absolute(configured)) return g_strdup(configured);
    struct project *p = project_for(d->path);
    g_autofree char *folder = p ? g_strdup(p->root) : g_path_get_dirname(d->path);
    return *configured ? g_build_filename(folder, configured, NULL) : g_steal_pointer(&folder);
}
static struct language_server *language_find_server(const char *type, const char *root)
{
    for (guint i = 0; language_servers && i < language_servers->len; i++) {
        struct language_server *s = g_ptr_array_index(language_servers, i);
        if (!strcmp(s->language, type) && !strcmp(s->root, root)) return s;
    }
    return NULL;
}
/* A background sync follows renames; a manual request may start a new server. */
static struct language_document *language_attach(struct doc *d, int explicit_request)
{
    if (!d || (!explicit_request && (language_busy || !language_servers || !language_servers->len))) return NULL;
    language_init();
    if (language_config_error) {
        if (explicit_request) post(d, NOTE_ERROR, 0, 8, "%s", language_config_error);
        return NULL;
    }
    struct language_document *b = language_binding(d);
    if (b) {
        if (explicit_request) return b;
        g_autofree char *uri = g_filename_to_uri(d->path, NULL, NULL);
        if (!g_strcmp0(uri, b->uri)) return b;
        language_closed(d);
    }
    if (!d->path[0]) { if (explicit_request) post(d, NOTE_INFO, 0, 4, "%s", _("Save this document before starting its language server.")); return NULL; }
    if (!language_catalog) { if (explicit_request) post(d, NOTE_ERROR, 0, 8, "%s", language_catalog_error); return NULL; }
    const char *type = NULL, *id = language_id(d, &type);
    JsonNode *config = ed_lsp_json_member(ed_lsp_json_member(language_settings, "servers"), type);
    g_auto(GStrv) argv = language_command(type);
    if (!argv || !argv[0] || !*argv[0]) { if (explicit_request) post(d, NOTE_INFO, 0, 5, _("No language server configured for %s. Use Configure Server Command."), id); return NULL; }
    g_autofree char *root = language_root(d, config);
    struct language_server *s = language_find_server(type, root);
    if (!s) {
        if (!explicit_request) return NULL;
        s = g_new0(struct language_server, 1); s->language = g_strdup(type); s->root = g_strdup(root);
        g_autofree char *binary = NULL;
        int fs_error = 0;
        if (file_as_user(1) < 0) fs_error = errno;
        else {
            binary = g_find_program_in_path(argv[0]);
            if (file_as_user(0) < 0) fs_error = errno;
        }
        if (fs_error) post(d, NOTE_WARNING, 0, 5, _("Cannot start %s: %s"), argv[0], strerror(fs_error));
        else if (binary) {
            g_autofree char *root_uri = g_filename_to_uri(root, NULL, NULL);
            JsonNode *cat_srv = ed_lsp_json_member(ed_lsp_json_member(language_catalog, "servers"), type), *v;
            g_autofree char *settings = (v = ed_lsp_json_member(config, "settings")) || (v = ed_lsp_json_member(cat_srv, "settings")) ? json_to_string(v, FALSE) : NULL;
            g_autofree char *initialization = (v = ed_lsp_json_member(config, "initializationOptions")) || (v = ed_lsp_json_member(cat_srv, "initializationOptions")) ? json_to_string(v, FALSE) : NULL;
            struct base_child_sandbox sandbox = { .cwd = root };
            g_auto(GStrv) envp = NULL;
            int sandbox_ok = 1;
            if (geteuid() == 0) {
                struct base_user user;
                if (base_user(EDIT_USER, &user) < 0 || !user.uid || !user.gid) {
                    sandbox_ok = 0;
                    post(d, NOTE_WARNING, 0, 5, _("Cannot start %s: %s"), argv[0], strerror(errno ? errno : EPERM));
                } else {
                    sandbox.uid = user.uid;
                    sandbox.gid = user.gid;
                    sandbox.flags = BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_CLEAR_CAPS |
                                    BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NNP | BASE_SANDBOX_NO_ROOT;
                    const char *path_env = getenv("PATH"), *lang_env = getenv("LANG"), *term_env = getenv("TERM");
                    envp = g_environ_setenv(NULL, "HOME", user.home, TRUE);
                    envp = g_environ_setenv(envp, "USER", user.name, TRUE);
                    envp = g_environ_setenv(envp, "LOGNAME", user.name, TRUE);
                    envp = g_environ_setenv(envp, "PATH", path_env && *path_env ? path_env : "/usr/local/bin:/usr/bin", TRUE);
                    envp = g_environ_setenv(envp, "LANG", lang_env && *lang_env ? lang_env : "C.UTF-8", TRUE);
                    if (term_env && *term_env) envp = g_environ_setenv(envp, "TERM", term_env, TRUE);
                }
            } else {
                sandbox.flags = BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NNP;
            }
            if (sandbox_ok) {
                EdLspConfig c = { .argv = (const char *const *)argv, .sandbox = &sandbox, .envp = envp,
                    .root_uri = root_uri, .settings_json = settings, .initialization_options_json = initialization };
                GError *error = NULL; s->client = ed_lsp_start(&c, &error);
                if (!s->client) post(d, NOTE_WARNING, 0, 5, _("Cannot start %s: %s"), argv[0], error ? error->message : _("unknown error"));
                g_clear_error(&error);
            }
        } else if (explicit_request) post(d, NOTE_INFO, 0, 5, _("Language server '%s' is not installed."), argv[0]);
        g_ptr_array_add(language_servers, s);
        if (s->client) {
            for (int i = 0; i < ndocs; i++) if (docs[i] != d) language_attach(docs[i], 0);
        }
    }
    if (!s->client) { if (explicit_request) post(d, NOTE_INFO, 0, 5, _("Language server unavailable for %s. Configure a command or restart after installing it."), id); return NULL; }
    if (ed_lsp_status(s->client).state == ED_LSP_FAILED || ed_lsp_status(s->client).state == ED_LSP_EXITED) { if (explicit_request) post(d, NOTE_WARNING, 0, 5, "%s", _("Language server stopped. Use Restart Current Server.")); return NULL; }
    char *text = buffer_dup(&d->buf, 0, buffer_length(&d->buf));
    if (!text || strlen(text) != buffer_length(&d->buf) || !g_utf8_validate(text, -1, NULL)) { free(text); if (explicit_request) post(d, NOTE_WARNING, 0, 5, "%s", _("Language server requires valid UTF-8 text without NUL bytes.")); return NULL; }
    b = g_new0(struct language_document, 1); b->doc = d; b->server = s; b->uri = g_filename_to_uri(d->path, NULL, NULL);
    GError *error = NULL;
    if (!b->uri || !ed_lsp_open(s->client, b->uri, id, text, 1, &error)) {
        if (explicit_request) post(d, NOTE_WARNING, 0, 5, _("Cannot open language document: %s"), error ? error->message : _("invalid URI"));
        g_clear_error(&error); g_free(b->uri); g_free(b); free(text); return NULL;
    }
    free(text); g_ptr_array_add(language_documents, b); return b;
}
/* Closing cancels all requests for a document; rerunning cancels one automatic
 * method on its binding; leaving the text cancels just pointer hover. */
static void language_cancel(struct doc *d, const struct language_server *s, int method)
{
    for (guint i = 0; language_requests && i < language_requests->len;) {
        struct language_request_ui *r = g_ptr_array_index(language_requests, i);
        if ((!d ? r->pointer_hover : r->doc == d) &&
            (!s || (r->server == s && r->automatic && r->method == (EdLspMethod)method))) {
            ed_lsp_cancel(r->server->client, r->id);
            g_ptr_array_remove_index(language_requests, i);
        } else i++;
    }
}

static void language_closed(struct doc *d)
{
    struct language_document *b = language_binding(d);
    if (!language_documents) return;
    if (b) { g_ptr_array_remove(language_documents, b); ed_lsp_document_notify(b->server->client, b->uri, ED_LSP_DOCUMENT_CLOSE, NULL); ed_lsp_event_free(b->diagnostics); g_free(b->uri); g_free(b); }
    language_cancel(d, NULL, -1);
    if (language_hover_doc == d) language_hover_doc = NULL;
    if (language_trigger_doc == d) language_trigger_doc = NULL;
}
static void language_changed(struct doc *d)
{
    if (language_busy) return;
    struct language_document *b = language_binding(d); if (!b) return;
    int64_t version;
    const char *old = ed_lsp_document(b->server->client, b->uri, &version);
    char *text = buffer_dup(&d->buf, 0, buffer_length(&d->buf));
    if (!old || !text || strlen(text) != buffer_length(&d->buf) || !g_utf8_validate(text, -1, NULL)) { free(text); language_closed(d); return; }
    size_t old_len = strlen(old), new_len = buffer_length(&d->buf), start = 0, tail = 0;
    while (start < old_len && start < new_len && old[start] == text[start]) start++;
    while (start && (((unsigned char)text[start] & 0xc0) == 0x80)) start--;
    while (tail < old_len - start && tail < new_len - start && old[old_len - tail - 1] == text[new_len - tail - 1]) tail++;
    while (tail && (((unsigned char)text[new_len - tail] & 0xc0) == 0x80)) tail--;
    if (start == old_len && start == new_len) { free(text); return; }
    char *replacement = g_strndup(text + start, new_len - start - tail);
    if (ed_lsp_change(b->server->client, b->uri, start, old_len - tail, replacement, version + 1, NULL)) {
        ed_lsp_event_free(b->diagnostics); b->diagnostics = NULL;
        g_free(language_trigger); language_trigger = g_strdup(replacement); language_trigger_doc = d;
    }
    free(text);
    g_free(replacement); language_hover_doc = NULL;
}
enum { LANGUAGE_MANUAL, LANGUAGE_AUTOMATIC, LANGUAGE_POINTER_REQUEST };

static uint64_t language_send(struct language_document *b, EdLspRequest *request, int automatic)
{
    int pointer_hover = automatic == LANGUAGE_POINTER_REQUEST;
    if (!b || ed_lsp_status(b->server->client).state != ED_LSP_READY) {
        if (b && !automatic) post(b->doc, NOTE_INFO, 0, 3, "%s", _("Language server is initializing; try again shortly."));
        return 0;
    }
    if (automatic) language_cancel(b->doc, b->server, request->method);
    struct tab *t = cur_tab(); request->uri = b->uri;
    if (!pointer_hover && t && t->doc == b->doc) { request->offset = t->cursor; if (request->method == ED_LSP_CODE_ACTION || request->method == ED_LSP_RANGE_FORMAT) sel_range(t, &request->offset, &request->end_offset); }
    GError *error = NULL; uint64_t id = ed_lsp_request(b->server->client, request, &error);
    if (!id) { if (!automatic) post(b->doc, NOTE_WARNING, 0, 4, "%s", error ? error->message : _("Language request failed")); g_clear_error(&error); return 0; }
    struct language_request_ui *r = g_new0(struct language_request_ui, 1); r->server = b->server; r->id = id; r->doc = b->doc;
    r->cursor = pointer_hover ? request->offset : t && t->doc == b->doc ? t->cursor : 0;
    r->pointer_hover = pointer_hover; r->automatic = automatic != 0; r->method = request->method;
    g_ptr_array_add(language_requests, r); return id;
}

enum language_rows { LANG_TEXT, LANG_COMPLETION, LANG_LOCATION, LANG_ACTION, LANG_DIAGNOSTIC };
struct language_picker {
    const GPtrArray *items;
    enum language_rows rows;
    int selected, *help;
    char *label;
};

static const char *language_pick_label(int i, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size;
    struct language_picker *p = arg;
    const void *item = g_ptr_array_index(p->items, i);
    g_clear_pointer(&p->label, g_free);
    switch (p->rows) {
    case LANG_TEXT: return item;
    case LANG_COMPLETION: {
        const EdLspCompletion *c = item;
        return p->label = g_strdup_printf("%s  %s", c->label, c->detail);
    }
    case LANG_LOCATION: {
        const EdLspLocation *l = item;
        g_autofree char *path = g_filename_from_uri(l->uri, NULL, NULL);
        return p->label = g_strdup_printf("%s:%u:%u", path ? path : l->uri, l->selection_range.start.line + 1,
                                         l->selection_range.start.character + 1);
    }
    case LANG_ACTION: {
        const EdLspCodeAction *a = item;
        const char *mark = a->preferred ? "* " : "";
        return p->label = *a->disabled_reason ? g_strdup_printf(_("%s%s (disabled: %s)"), mark, a->title, a->disabled_reason) :
                                               g_strdup_printf("%s%s", mark, a->title);
    }
    case LANG_DIAGNOSTIC: {
        const EdLspDiagnostic *d = item;
        return p->label = g_strdup_printf("%u:%u  %s: %s", d->range.start.line + 1, d->range.start.character + 1,
                                         d->severity == 1 ? _("Error") : d->severity == 2 ? _("Warning") : _("Info"), d->message);
    }
    }
    return p->label;
}

static int language_pick_event(const struct ui_input *in, int item, void *arg)
{
    struct language_picker *p = arg;
    if (in->action == ACT_NEXT_FIELD || (in->action == ACT_HELP && p->help)) {
        p->selected = item;
        if (p->help) *p->help = in->action == ACT_HELP;
        return -1;
    }
    if (in->key == K_CTRL_SPACE && !(in->mods & KEYS_ALT)) ime_cycle_mode();
    return 0;
}

static int language_pick(const char *title, const GPtrArray *items, enum language_rows rows, int *help)
{
    if (!items || !items->len || items->len > INT_MAX) return -1;
    if (screen_cols() - 6 < 8 || screen_rows() - 6 < 3) return -1;
    struct language_picker args = { .items = items, .rows = rows, .selected = -1, .help = help };
    struct ui_pick p = { .title = title, .count = (int)items->len, .label = language_pick_label,
        .bounds = { 3, 3, -3, -3 }, .arg = &args, .on_event = language_pick_event,
        .click_selected = 1, .compact_overlay = 1, .wheel_rows = 1,
        .flags = UI_PICK_WRAP_ARROWS | UI_PICK_LIMIT_POINTER,
        /* TRANSLATORS: Keep key names as is. */
        .footer = help ? _("Enter/Tab: insert   F1: selected documentation   Esc: cancel") :
            _("Enter: choose   Esc: cancel   Up/Down/PgUp/PgDn: select"),
        .modal = { .wait = edit_modal_wait, .underlay = modal_underlay } };
    const void *parent = language_picker_arg;
    language_picker_arg = &args;
    int picked = -1, result = ui_pick_run(&p, &picked);
    language_picker_arg = parent;
    g_free(args.label);
    return result == UI_FORM_QUIT ? (edit_modal_result(result), -1) : picked >= 0 ? picked : args.selected;
}

static void language_text(const char *title, const char *text)
{
    int cols = screen_cols() - 12; /* picker width minus its row margins */
    if (cols < 2) return;
    GPtrArray *lines = g_ptr_array_new_with_free_func(g_free);
    const char *p = text ? text : "";
    for (;;) {
        size_t line = strcspn(p, "\n");
        if (!line) g_ptr_array_add(lines, g_strdup(""));
        while (line) {
            /* The picker also limits the byte length of each label. */
            size_t n = ui_cut(p, cols, MIN(line, (size_t)319));
            if (!n) n = MIN((size_t)(g_utf8_next_char(p) - p), line);
            g_ptr_array_add(lines, g_strndup(p, n));
            p += n; line -= n;
        }
        if (!*p) break;
        p++;
    }
    language_pick(title, lines, LANG_TEXT, NULL);
    g_ptr_array_unref(lines);
}
static void language_jump(const char *uri, EdLspRange range)
{
    char *path = ed_lsp_uri_path(uri);
    struct doc *d = path ? open_file(path) : NULL;
    g_free(path);
    if (!d) return;
    size_t start, end; char *text = buffer_dup(&d->buf, 0, buffer_length(&d->buf));
    if (!text) return;
    if (!ed_lsp_convert_range(text, &range, &start, &end, FALSE)) { free(text); post(d, NOTE_WARNING, 0, 4, "%s", _("The server location no longer matches this document.")); return; }
    free(text);
    struct tab *t = show_doc(active, d); if (t) { t->cursor = start; t->anchor = end; show_cursor(active, t, 1); }
}

/* Workspace edits. Kate's client applies the text edits of `changes` and of
 * `documentChanges` (applyWorkspaceEdit, one transaction and so one undo step
 * per document) and ignores CreateFile/RenameFile/DeleteFile ("resourceOperations
 * not supported for now", parseWorkSpaceEdit). Those follow the LSP 3.17
 * specification here: in the order sent, as the user (file_as_user), refused
 * where the user may not. A file that an operation replaces or deletes is first
 * moved into a private directory beside it (".edit-lsp-XXXXXX") and removed only when
 * the whole edit succeeded. On failure, undo in reverse order and tell the
 * server applied=false; report any step that could not be reversed. An empty
 * directory is removed only at commit with rmdir. Text edits are staged and
 * applied last, each document's as one
 * undo step; open documents follow renames, and documents of deleted files are
 * asked about (query_close) and closed when the edit succeeded. */
struct language_staged { struct doc *doc; char *after; size_t cursor, anchor; int applied; };
struct language_op {
    EdLspEditKind kind;
    char *path, *old_path;      /* rename: old_path -> path */
    char *backup, *holding;     /* original entry and its private staging directory */
    int made, backup_dir, recursive;
    struct stat created;        /* create: the file written */
    GPtrArray *followed;        /* rename: the open documents that moved with it */
    struct doc *reloaded;       /* an unmodified document read again from the new file */
};
struct language_edit {
    struct doc *origin;
    GPtrArray *staged;          /* struct language_staged* */
    GPtrArray *ops;             /* struct language_op*, in the order done */
    GPtrArray *closing;         /* struct doc*: closed once the edit succeeded */
    GPtrArray *opened;          /* struct doc*: opened for it; closed again if it fails */
};
static char language_failure[768];

static void language_fail(struct doc *origin, int kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void language_fail(struct doc *origin, int kind, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vsnprintf(language_failure, sizeof language_failure, fmt, ap); va_end(ap);
    struct doc *note = live_document(origin) ? origin : cur_tab() ? cur_tab()->doc : NULL;
    if (note) post(note, kind, 0, 6, "%s", language_failure);
}
static int language_realpath(const char *path, char real[PATH_MAX])
{
    int entered = base_user_enter();
    return entered < 0 ? -1 : base_user_leave(entered, realpath(path, real) ? 0 : -1);
}
/* A resource operation moves the directory entry, even if it is a link.
 * Text operations use language_realpath() on the whole filename instead. */
static int language_canon(const char *path, char out[PATH_MAX])
{
    g_autofree char *dir = g_path_get_dirname(path), *name = g_path_get_basename(path);
    char real[PATH_MAX];
    if (language_realpath(dir, real) < 0) return -1;
    return base_path_join(out, PATH_MAX, real, name);
}
static struct doc *language_doc_at(struct language_edit *x, const char *path)
{
    struct doc *d = doc_for_path(path);
    return d && !g_ptr_array_find(x->closing, d, NULL) ? d : NULL;
}
/* Publish without clobbering. A drive without RENAME_NOREPLACE may still
 * link a non-directory into the new name; linkat(0) moves links as entries. */
static int language_rename(const char *from, const char *to)
{
    int entered = base_user_enter();
    if (entered < 0) return -1;
    int r = renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE);
    if (r < 0 && (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)) {
        struct stat st;
        if (lstat(from, &st) == 0) {
            if (S_ISDIR(st.st_mode)) errno = EOPNOTSUPP;
            else if (linkat(AT_FDCWD, from, AT_FDCWD, to, 0) == 0) {
                struct stat src, dst;
                /* Do not remove a replacement at either name. If rechecking
                 * or unlinking fails, report that a destination was linked. */
                r = lstat(from, &src) == 0 && lstat(to, &dst) == 0 &&
                    src.st_dev == st.st_dev && src.st_ino == st.st_ino &&
                    dst.st_dev == st.st_dev && dst.st_ino == st.st_ino && unlink(from) == 0 ? 0 : 1;
            } else if (errno == EPERM || errno == ENOSYS || errno == EINVAL) errno = EOPNOTSUPP;
        }
    }
    return base_user_leave(entered, r);
}
/* No public name is replaced: only this transaction can name the fresh,
 * empty destination in the private directory. */
static int language_move_aside(struct language_op *op)
{
    g_autofree char *dir = g_path_get_dirname(op->path);
    g_autofree char *holding = g_build_filename(dir, ".edit-lsp-XXXXXX", NULL);
    if (strlen(holding) + sizeof "/entry" > PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    int entered = base_user_enter();
    if (entered < 0) return -1;
    if (!mkdtemp(holding)) return base_user_leave(entered, -1);
    g_autofree char *backup = g_build_filename(holding, "entry", NULL);
    if (rename(op->path, backup) < 0) {
        int error = errno;
        if (rmdir(holding) < 0) say("edit: cannot remove %s: %s", holding, strerror(errno));
        errno = error;
        return base_user_leave(entered, -1);
    }
    op->holding = g_steal_pointer(&holding); op->backup = g_steal_pointer(&backup);
    return base_user_leave(entered, 0);
}
/* A document's file renamed or moved back: its name, watch and syntax follow;
 * the language binding follows at the next tick (didClose, then didOpen). */
static void language_move_doc(struct doc *d, const char *path)
{
    watch_doc(d, 0); base_copy_z(d->path, sizeof d->path, path);
    update_name(d); watch_doc(d, 1); doc_detect_syntax(d); invalidate_syntax_caches(d); d->ui->project = NULL;
    language_attach(d, 0);
}
/* An exact attached URI names its buffer even after a disk-side removal. */
static int language_text_path(struct language_edit *x, EdLspDocumentEdit *change, const char *path, char out[PATH_MAX])
{
    struct language_document *b = language_binding(language_doc_at(x, path));
    if (b && !strcmp(b->uri, change->uri)) { base_copy_z(out, PATH_MAX, b->doc->path); return 0; }
    return language_realpath(path, out);
}
static int language_stage_text(struct language_edit *x, EdLspDocumentEdit *change, const char *path)
{
    struct doc *d = language_doc_at(x, path);
    if (!d) {
        struct stat st;
        if (base_user_stat(path, &st, 1) < 0) {
            language_fail(x->origin, NOTE_ERROR, _("Cannot edit %s: %s."), path, errno == ENOENT ? _("it does not exist") : strerror(errno)); return 0;
        }
        if (S_ISREG(st.st_mode)) {
            char now[PATH_MAX];
            if (language_realpath(path, now) < 0 || strcmp(now, path)) {
                language_fail(x->origin, NOTE_ERROR, _("Stale edit for %s; no changes applied."), path); return 0;
            }
            struct doc *before = ndocs ? docs[ndocs - 1] : NULL;
            d = open_file(path);
            if (d && ndocs && d != before && docs[ndocs - 1] == d) g_ptr_array_add(x->opened, d);
            if (d && (strcmp(d->path, path) || d->st.st_dev != st.st_dev || d->st.st_ino != st.st_ino)) {
                language_fail(x->origin, NOTE_ERROR, _("Stale edit for %s; no changes applied."), path); return 0;
            }
        }
    }
    if (!d || g_ptr_array_find(x->closing, d, NULL) || d->readonly || d->flags & (FILE_BROKEN | FILE_WRAPPED)) { language_fail(x->origin, NOTE_ERROR, _("Cannot edit %s: unavailable or read-only."), change->uri); return 0; }
    struct language_document *binding = language_binding(d);
    int64_t version = -1;
    if (binding) ed_lsp_document(binding->server->client, binding->uri, &version);
    if (change->version >= 0 && (!binding || strcmp(binding->uri, change->uri) || version != change->version)) {
        language_fail(x->origin, NOTE_WARNING, _("Stale edit for %s; no changes applied."), d->path); return 0;
    }
    struct language_staged *p = NULL;
    for (guint j = 0; j < x->staged->len; j++) { struct language_staged *candidate = g_ptr_array_index(x->staged, j); if (candidate->doc == d) p = candidate; }
    if (!p) {
        size_t length = buffer_length(&d->buf);
        char *snapshot = buffer_dup(&d->buf, 0, length);
        if (!snapshot || strlen(snapshot) != length) {
            language_fail(x->origin, NOTE_ERROR, _("Cannot edit %s: %s."), path,
                          snapshot ? _("Language server requires valid UTF-8 text without NUL bytes.") : strerror(ENOMEM));
            free(snapshot); return 0;
        }
        p = g_new0(struct language_staged, 1); p->doc = d; p->after = snapshot;
        struct tab *t = cur_tab(); if (t && t->doc == d) { p->cursor = t->cursor; p->anchor = t->anchor; }
        g_ptr_array_add(x->staged, p);
    }
    GError *error = NULL; char *next = ed_lsp_apply_text_edits(p->after, change->version >= 0 ? version : -1, change, &error);
    if (!next) { language_fail(x->origin, NOTE_ERROR, _("Invalid workspace edit: %s"), error ? error->message : _("invalid edit")); g_clear_error(&error); return 0; }
    g_free(p->after); p->after = next; return 1;
}
static struct language_op *language_record_op(struct language_edit *x, EdLspEditKind kind, const char *path)
{
    struct language_op *op = g_new0(struct language_op, 1);
    op->kind = kind; op->path = g_strdup(path);
    g_ptr_array_add(x->ops, op);
    return op;
}
static int language_remove_backup(const struct language_op *op)
{
    int entered = base_user_enter();
    if (entered < 0) return -1;
    int r = !op->backup_dir ? unlink(op->backup) : op->recursive ? base_remove_tree(op->backup) : rmdir(op->backup);
    return base_user_leave(entered, r == 0 ? rmdir(op->holding) : -1);
}
/* Preflight all nonrecursive deletes while every backup can be restored.
 * Cleanup still uses rmdir: the directory may gain an entry after this read. */
static int language_check_empty(const char *path)
{
    int fd = base_user_open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { base_close(fd); return -1; }
    int error = 0;
    for (;;) {
        errno = 0;
        const struct dirent *e = readdir(dir);
        if (!e) { error = errno; break; }
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) { error = ENOTEMPTY; break; }
    }
    if (closedir(dir) < 0 && !error) error = errno;
    errno = error; return error ? -1 : 0;
}
static int language_resource_op(struct language_edit *x, EdLspDocumentEdit *change, const char *from, const char *path)
{
    struct stat st;
    if (change->kind == ED_LSP_EDIT_DELETE) {
        if (base_user_stat(path, &st, 1) < 0) {
            if (errno == ENOENT && change->ignore_if_not_exists) return 1;
            language_fail(x->origin, NOTE_ERROR, _("Cannot delete %s: %s."), path, errno == ENOENT ? _("it does not exist") : strerror(errno)); return 0;
        }
        int dir = S_ISDIR(st.st_mode);
        for (int i = 0; i < ndocs; i++) {
            struct doc *d = docs[i];
            if (!d->path[0] || g_ptr_array_find(x->closing, d, NULL) ||
                (dir ? !base_path_has_prefix(d->path, path) : strcmp(d->path, path))) continue;
            show_doc(active, d);
            if (!query_close(d)) { snprintf(language_failure, sizeof language_failure, _("Deleting %s was cancelled; no changes were applied."), path); return 0; }
            g_ptr_array_add(x->closing, d);
        }
        struct language_op *op = language_record_op(x, ED_LSP_EDIT_DELETE, path);
        op->backup_dir = dir; op->recursive = change->recursive;
        if (language_move_aside(op) < 0) { language_fail(x->origin, NOTE_ERROR, _("Cannot delete %s: %s."), path, strerror(errno)); return 0; }
        return 1;
    }
    int is_rename = change->kind == ED_LSP_EDIT_RENAME;
    static const struct { const char *folder, *modified, *backup; } refusal[] = {
        { N_("Cannot overwrite %s: it is a folder."), N_("Cannot overwrite %s: it is open with unsaved changes."), N_("Cannot overwrite %s: %s.") },
        { N_("Cannot rename onto %s: it is a folder."), N_("Cannot replace %s: it is open with unsaved changes."), N_("Cannot replace %s: %s.") },
    };
    if (is_rename) {
        if (!strcmp(from, path)) return 1;
        if (base_user_stat(from, &st, 1) < 0) { language_fail(x->origin, NOTE_ERROR, _("Cannot rename %s: %s."), from, errno == ENOENT ? _("it does not exist") : strerror(errno)); return 0; }
        if (S_ISDIR(st.st_mode) && base_path_has_prefix(path, from)) { language_fail(x->origin, NOTE_ERROR, _("Cannot move the folder %s into itself."), from); return 0; }
    }
    int found = base_user_stat(path, &st, 1) == 0;
    if (!found && errno != ENOENT) {
        if (is_rename) language_fail(x->origin, NOTE_ERROR, _("Cannot rename %s to %s: %s."), from, path, strerror(errno));
        else language_fail(x->origin, NOTE_ERROR, _("Cannot create %s: %s."), path, strerror(errno));
        return 0;
    }
    if (found && !change->overwrite) {
        if (!change->ignore_if_exists) {
            if (is_rename) language_fail(x->origin, NOTE_ERROR, _("Cannot rename %s to %s: the target already exists."), from, path);
            else language_fail(x->origin, NOTE_ERROR, _("Cannot create %s: it already exists."), path);
        }
        return change->ignore_if_exists;
    }
    if (found && S_ISDIR(st.st_mode)) {
        language_fail(x->origin, NOTE_ERROR, _(refusal[is_rename].folder), path); return 0;
    }
    struct doc *tdoc = language_doc_at(x, path);
    if (tdoc && doc_modified(tdoc)) {
        language_fail(x->origin, NOTE_ERROR, is_rename || found ? _(refusal[is_rename].modified) : _("Cannot create %s: it is open with unsaved changes."), path);
        return 0;
    }
    struct language_op *op = language_record_op(x, change->kind, path);
    if (found && language_move_aside(op) < 0) {
        language_fail(x->origin, NOTE_ERROR, _(refusal[is_rename].backup), path, strerror(errno)); return 0;
    }
    if (!is_rename) {
        struct file_format format = { ENC_UTF8, 0, EOL_LF }; char final[PATH_MAX]; uint8_t digest[DIGEST_SIZE];
        int err = file_save(path, "", 0, &format, 1, &op->created, final, sizeof final, digest);
        if (err) { language_fail(x->origin, NOTE_ERROR, _("Cannot create %s: %s."), path, strerror(err)); return 0; }
        op->made = 1;
        if (tdoc) { op->reloaded = tdoc; reload(tdoc); }
        return 1;
    }
    op->old_path = g_strdup(from); op->followed = g_ptr_array_new();
    int moved = language_rename(from, path);
    if (moved) {
        const char *why = moved > 0 ? _("the new name was linked, but the original could not be removed") :
            errno == EOPNOTSUPP ? _("this drive cannot rename without overwriting another file") : strerror(errno);
        language_fail(x->origin, NOTE_ERROR, _("Cannot rename %s to %s: %s."), from, path, why); return 0;
    }
    op->made = 1;
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i]; char moved[PATH_MAX];
        if (d == tdoc || g_ptr_array_find(x->closing, d, NULL) || !base_path_has_prefix(d->path, from)) continue;
        if (snprintf(moved, sizeof moved, "%s%s", path, d->path + strlen(from)) >= (int)sizeof moved) { language_fail(x->origin, NOTE_ERROR, _("Cannot rename %s: the new name of %s is too long."), from, d->path); return 0; }
        language_move_doc(d, moved); g_ptr_array_add(op->followed, d);
    }
    /* The target's own unmodified document: closed when a document took its
     * place (as Save As closes the other document), else read again. */
    if (tdoc && op->followed->len) g_ptr_array_add(x->closing, tdoc);
    else if (tdoc) { op->reloaded = tdoc; reload(tdoc); }
    return 1;
}
static int language_apply(struct language_server *server, EdLspWorkspaceEdit *edit, uint64_t revision,
                               struct doc *origin, int unsolicited)
{
    language_failure[0] = '\0';
    if (!edit) return 1;
    if (revision != ed_lsp_status(server->client).revision) { language_fail(origin, NOTE_WARNING, "%s", _("Workspace changed; request this edit again.")); return 0; }
    struct language_edit x = { origin, g_ptr_array_new(), g_ptr_array_new(), g_ptr_array_new(), g_ptr_array_new() };
    g_autoptr(GString) summary = g_string_new(NULL);
    g_autoptr(GPtrArray) touched = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GHashTable) text_paths = g_hash_table_new(g_str_hash, g_str_equal);
    struct edit_target {
        char *uri_path, *uri_source, *shown;
        const char *shown_source; /* owned by touched */
        enum { TEXT_PENDING, TEXT_STAGED, TEXT_DEFERRED } text;
    };
    g_autofree struct edit_target *targets = g_new0(struct edit_target, edit->documents->len);
    int ok = 1, has_resource = 0, outside_root = 0;
    char root_canon[PATH_MAX] = "";
    if (server->root && language_realpath(server->root, root_canon) < 0) root_canon[0] = '\0';
    for (guint i = 0; edit->annotations && i < edit->annotations->len; i++) {
        EdLspAnnotation *annotation = g_ptr_array_index(edit->annotations, i);
        g_string_append_printf(summary, annotation->needs_confirmation ? _("Confirmation required: %s\n%s\n") : "%s\n%s\n", annotation->label, annotation->description);
    }
    struct doc *previous = cur_tab() ? cur_tab()->doc : NULL;
    /* Describe each local entry and resolve text targets for the question.
     * A preceding resource operation can change a text target's referent. */
    for (guint i = 0; i < edit->documents->len && ok; i++) {
        EdLspDocumentEdit *change = g_ptr_array_index(edit->documents, i);
        char *path = change->kind == ED_LSP_EDIT_INVALID ? NULL : ed_lsp_uri_path(change->uri), *old = change->kind == ED_LSP_EDIT_RENAME ? ed_lsp_uri_path(change->old_uri) : NULL;
        struct edit_target *t = &targets[i];
        t->uri_path = path; t->uri_source = old;
        if (!path || (change->kind == ED_LSP_EDIT_RENAME && !old)) {
            language_fail(origin, NOTE_ERROR, _("Invalid workspace edit: change %u is malformed or not a local file; no changes were applied."), i + 1); ok = 0;
        } else {
            char canon[PATH_MAX];
            if (language_canon(path, canon) < 0) base_copy_z(canon, sizeof canon, path);
            if (change->kind == ED_LSP_EDIT_TEXT) {
                char resolved[PATH_MAX];
                int found = language_text_path(&x, change, path, resolved) == 0, error = errno;
                for (guint k = 0; k < touched->len; k++) {
                    const char *earlier = g_ptr_array_index(touched, k);
                    if (base_path_has_prefix(canon, earlier) || (found && base_path_has_prefix(resolved, earlier))) {
                        t->text = TEXT_DEFERRED; break;
                    }
                }
                if (!found && t->text != TEXT_DEFERRED) {
                    language_fail(origin, NOTE_ERROR, _("Cannot edit %s: %s."), path, error == ENOENT ? _("it does not exist") : strerror(error)); ok = 0;
                }
                t->shown = g_strdup(found && t->text != TEXT_DEFERRED ? resolved : canon);
                if (!root_canon[0] || !base_path_has_prefix(t->shown, root_canon)) outside_root = 1;
                if (g_hash_table_add(text_paths, t->shown)) g_string_append_printf(summary, "%s\n", t->shown);
            } else {
                has_resource = 1;
                t->shown = g_strdup(canon);
                g_ptr_array_add(touched, g_strdup(canon));
                g_ptr_array_add(touched, g_strdup(path));
                if (old) {
                    if (language_canon(old, canon) < 0) base_copy_z(canon, sizeof canon, old);
                    t->shown_source = g_strdup(canon);
                    g_ptr_array_add(touched, (gpointer)t->shown_source);
                    g_ptr_array_add(touched, g_strdup(old));
                }
                if (change->kind == ED_LSP_EDIT_CREATE) g_string_append_printf(summary, _("Create %s\n"), t->shown);
                else if (old) g_string_append_printf(summary, _("Rename %s to %s\n"), t->shown_source, t->shown);
                else g_string_append_printf(summary, change->recursive ? _("Delete %s (with its contents)\n") : _("Delete %s\n"), t->shown);
            }
        }
    }
    /* Validate open targets before the question, without opening more files. */
    for (guint i = 0; i < edit->documents->len && ok; i++) {
        EdLspDocumentEdit *change = g_ptr_array_index(edit->documents, i);
        struct edit_target *t = &targets[i];
        if (change->kind == ED_LSP_EDIT_TEXT && t->text == TEXT_PENDING && language_doc_at(&x, t->shown)) {
            ok = language_stage_text(&x, change, t->shown);
            t->text = TEXT_STAGED;
        }
    }
    if (ok && (unsolicited || has_resource || outside_root || g_hash_table_size(text_paths) > 1 || (edit->annotations && edit->annotations->len))) {
        ok = confirm(_("Apply Workspace Edit"), summary->str, _("&Apply"), 0);
        if (!ok) base_copy_z(language_failure, sizeof language_failure, _("The user did not apply the edit."));
    }
    for (guint i = 0; i < edit->documents->len && ok; i++) {
        EdLspDocumentEdit *change = g_ptr_array_index(edit->documents, i);
        struct edit_target *t = &targets[i];
        if (change->kind == ED_LSP_EDIT_TEXT) {
            if (t->text == TEXT_STAGED) continue;
            char resolved[PATH_MAX];
            const char *path = t->shown;
            if (t->text == TEXT_DEFERRED) {
                if (language_text_path(&x, change, t->uri_path, resolved) < 0) {
                    language_fail(origin, NOTE_ERROR, _("Cannot edit %s: %s."), t->uri_path, strerror(errno)); ok = 0; break;
                }
                /* A preceding resource operation may introduce a link with
                 * a different referent. The original question named its entry. */
                if (strcmp(path, resolved)) {
                    ok = confirm(_("Apply Workspace Edit"), resolved, _("&Apply"), 0);
                    if (!ok) { base_copy_z(language_failure, sizeof language_failure, _("The user did not apply the edit.")); break; }
                }
                path = resolved;
            }
            ok = language_stage_text(&x, change, path);
        } else {
            char path[PATH_MAX], old[PATH_MAX];
            const char *src = t->uri_source;
            if (language_canon(t->uri_path, path) < 0 || (src && language_canon(src, old) < 0)) {
                int error = errno;
                if (error == ENOENT && change->kind == ED_LSP_EDIT_DELETE && change->ignore_if_not_exists) continue;
                language_fail(origin, NOTE_ERROR, _("Cannot resolve workspace change %u: %s."), i + 1, strerror(error));
                ok = 0;
            } else if (strcmp(path, t->shown) || (src && strcmp(old, t->shown_source))) {
                language_fail(origin, NOTE_WARNING, _("Workspace change %u no longer names the file shown; request the edit again."), i + 1);
                ok = 0;
            } else ok = language_resource_op(&x, change, src ? old : NULL, path);
        }
    }
    if (ok) {
        language_busy++;
        for (guint i = 0; i < x.staged->len; i++) {
            struct language_staged *p = g_ptr_array_index(x.staged, i);
            if (g_ptr_array_find(x.closing, p->doc, NULL)) continue; /* its file is deleted or replaced */
            doc_safe_point(p->doc);
            struct replacement replacement = {0, buffer_length(&p->doc->buf), p->after, strlen(p->after)};
            mc_transaction(p->doc, p->cursor, p->anchor, MC_BEGIN);
            int result = doc_replace_many(p->doc, &replacement, 1); mc_transaction(p->doc, MIN(p->cursor, buffer_length(&p->doc->buf)), MIN(p->anchor, buffer_length(&p->doc->buf)), MC_END); doc_safe_point(p->doc);
            if (result < 0) { ok = 0; break; } p->applied = 1;
        }
        for (guint i = 0; i < x.ops->len && ok; i++) {
            struct language_op *op = g_ptr_array_index(x.ops, i);
            if (!op->backup || !op->backup_dir || op->recursive) continue;
            if (language_check_empty(op->backup) < 0) {
                language_fail(origin, NOTE_ERROR, _("Cannot delete %s: %s."), op->path,
                              errno == ENOTEMPTY || errno == EEXIST ? _("the folder is not empty") : strerror(errno));
                ok = 0;
            }
        }
        if (!ok) {
            for (guint i = x.staged->len; i > 0; i--) { struct language_staged *p = g_ptr_array_index(x.staged, i - 1); if (p->applied) { size_t c, a; doc_history_step(p->doc, DOC_UNDO, &c, &a); } }
            if (!language_failure[0]) language_fail(origin, NOTE_ERROR, "%s", _("Workspace edit failed; all changed documents were rolled back."));
        }
        language_busy--;
        for (guint i = 0; i < x.staged->len; i++) { struct language_staged *p = g_ptr_array_index(x.staged, i); if (!g_ptr_array_find(x.closing, p->doc, NULL)) { language_changed(p->doc); update_name(p->doc); } }
    }
    if (ok) {
        /* The edit succeeded: documents of deleted or replaced files closed,
         * and what was moved aside removed for good. */
        for (guint i = 0; i < x.closing->len; i++) {
            struct doc *d = g_ptr_array_index(x.closing, i); if (live_document(d)) close_doc_views(d);
        }
        for (guint i = 0; i < x.ops->len; i++) {
            struct language_op *op = g_ptr_array_index(x.ops, i);
            if (!op->backup) continue;
            if (language_remove_backup(op) < 0) {
                char text[sizeof language_failure];
                snprintf(text, sizeof text, _("Applied, but %s could not be removed: %s"), op->holding, strerror(errno));
                struct doc *note = live_document(origin) ? origin : cur_tab() ? cur_tab()->doc : NULL;
                if (note) post(note, NOTE_WARNING, 1, 0, "%s", text);
                else say_toast(text);
            }
        }
    } else {
        /* Everything done undone, last first. */
        GString *lost = g_string_new(NULL);
        for (guint i = x.ops->len; i > 0; i--) {
            struct language_op *op = g_ptr_array_index(x.ops, i - 1); struct stat st;
            if (op->made && op->kind == ED_LSP_EDIT_CREATE) {
                int same = base_user_stat(op->path, &st, 1) == 0 && st.st_ino == op->created.st_ino && st.st_dev == op->created.st_dev;
                if (!same || base_user_unlink(op->path) < 0) g_string_append_printf(lost, _(" %s was not removed."), op->path);
            } else if (op->made && op->kind == ED_LSP_EDIT_RENAME) {
                if (language_rename(op->path, op->old_path) != 0) g_string_append_printf(lost, _(" %s was not renamed back to %s."), op->path, op->old_path);
                else for (guint k = 0; k < op->followed->len; k++) {
                    struct doc *d = g_ptr_array_index(op->followed, k); char back[PATH_MAX];
                    snprintf(back, sizeof back, "%s%s", op->old_path, d->path + strlen(op->path)); language_move_doc(d, back);
                }
            }
            if (op->backup) {
                if (language_rename(op->backup, op->path) != 0)
                    g_string_append_printf(lost, _(" %s is kept as %s."), op->path, op->backup);
                else {
                    int entered = base_user_enter();
                    if (entered < 0 || base_user_leave(entered, rmdir(op->holding)) < 0)
                        g_string_append_printf(lost, _(" Temporary folder %s could not be removed: %s."), op->holding, strerror(errno));
                }
            }
            if (op->reloaded && live_document(op->reloaded)) reload(op->reloaded);
        }
        for (guint i = 0; i < x.opened->len; i++) {
            struct doc *d = g_ptr_array_index(x.opened, i);
            if (live_document(d) && !doc_modified(d)) close_doc_views(d);
        }
        if (lost->len) {
            size_t n = strlen(language_failure);
            snprintf(language_failure + n, sizeof language_failure - n, _(" Could not undo everything:%s"), lost->str);
            struct doc *note = live_document(x.origin) ? x.origin : cur_tab() ? cur_tab()->doc : NULL;
            if (note) post(note, NOTE_ERROR, 1, 0, "%s", language_failure);
        }
        g_string_free(lost, TRUE);
    }
    if (previous && live_document(previous) && tab_index(active, previous) >= 0) show_doc(active, previous);
    if (x.ops->len) follow_project();
    if (cur_tab()) show_cursor(active, cur_tab(), 0);
    if (!ok && !language_failure[0]) base_copy_z(language_failure, sizeof language_failure, _("The editor rejected the edit."));
    for (guint i = 0; i < x.staged->len; i++) { struct language_staged *p = g_ptr_array_index(x.staged, i); g_free(p->after); g_free(p); }
    for (guint i = 0; i < x.ops->len; i++) { struct language_op *op = g_ptr_array_index(x.ops, i); g_free(op->path); g_free(op->old_path); g_free(op->backup); g_free(op->holding); if (op->followed) g_ptr_array_unref(op->followed); g_free(op); }
    for (guint i = 0; i < edit->documents->len; i++) {
        g_free(targets[i].uri_path); g_free(targets[i].uri_source); g_free(targets[i].shown);
    }
    g_ptr_array_unref(x.staged); g_ptr_array_unref(x.ops); g_ptr_array_unref(x.closing); g_ptr_array_unref(x.opened); return ok;
}
static void language_symbol_rows(GPtrArray *symbols, GPtrArray *labels, GPtrArray *flat, unsigned depth)
{
    for (guint i = 0; symbols && i < symbols->len; i++) {
        EdLspSymbol *s = g_ptr_array_index(symbols, i);
        g_ptr_array_add(labels, g_strdup_printf("%*s%s  %s  :%u", (int)MIN(depth, 32U) * 2, "", s->name, s->detail, s->selection_range.start.line + 1)); g_ptr_array_add(flat, s);
        language_symbol_rows(s->children, labels, flat, depth + 1);
    }
}
static void language_result(struct language_server *s, EdLspEvent *e, struct language_request_ui *request)
{
    struct language_document *b = language_binding(request->doc);
    if (!b || b->server != s) return;
    if (e->status != ED_LSP_OK) {
        if (!request->automatic && e->status != ED_LSP_CANCELLED && e->status != ED_LSP_STALE) post(b->doc, NOTE_WARNING, 0, 5, _("Language server: %s"), e->message ? e->message : _("request failed"));
        if (request->method == ED_LSP_FORMAT) b->saving = 0; /* Format on Save failed: the file stays written unformatted */
        return;
    }
    EdLspResult *r = e->result;
    if (request->automatic && (!cur_tab() || cur_tab()->doc != b->doc || (!request->pointer_hover && cur_tab()->cursor != request->cursor))) return;
    switch (r->method) {
    case ED_LSP_COMPLETION: {
        if (!r->items || !r->items->len) { if (!request->automatic) post(b->doc, NOTE_INFO, 0, 3, "%s", _("No completions.")); break; }
        struct tab *t = cur_tab(); if (!t || t->doc != b->doc || t->cursor != request->cursor) break;
        int help = 0;
        int selected = language_pick(r->incomplete ? _("Completion (more results after typing)") : _("Completion"), r->items, LANG_COMPLETION, &help);
        if (selected < 0) break;
        EdLspCompletion *c = g_ptr_array_index(r->items, selected);
        if (help) {
            if (ed_lsp_status(b->server->client).capabilities->completion_resolve) { EdLspRequest resolve = {.method = ED_LSP_COMPLETION_RESOLVE, .completion = c}; language_send(b, &resolve, LANGUAGE_MANUAL); }
            else language_text(c->label, c->documentation && *c->documentation ? c->documentation : _("No documentation."));
            break;
        }
        if (c->snippet) { post(b->doc, NOTE_WARNING, 0, 4, "%s", _("Server returned an unrequested snippet; no text inserted.")); break; }
        const char *snapshot = ed_lsp_document(s->client, b->uri, NULL);
        size_t a = request->cursor, end = request->cursor, word_end; /* without an edit: the word's start to the cursor */
        if (c->has_edit) {
            if (!ed_lsp_convert_range(snapshot, &c->edit_range, &a, &end, FALSE)) break;
        } else word_at(b->doc, request->cursor, &a, &word_end);
        if ((c->kind == 2 || c->kind == 3) && !strchr(c->insert_text, '(') && (end >= buffer_length(&b->doc->buf) || buffer_byte(&b->doc->buf, end) != '(')) {
            /* Kate's default inserts parentheses for function/method completions. */
            char *with_parentheses = g_strconcat(c->insert_text, "()", NULL); g_free(c->insert_text); c->insert_text = with_parentheses;
        }
        EdLspTextEdit main_edit = { .new_text = c->insert_text };
        if (!ed_lsp_convert_range(snapshot, &main_edit.range, &a, &end, TRUE)) break;
        GPtrArray *edits = g_ptr_array_new(); g_ptr_array_add(edits, &main_edit);
        for (guint i = 0; i < c->additional_edits->len; i++) g_ptr_array_add(edits, g_ptr_array_index(c->additional_edits, i));
        EdLspDocumentEdit document = {.kind = ED_LSP_EDIT_TEXT, .uri = b->uri, .version = e->version, .edits = edits};
        GPtrArray *documents = g_ptr_array_new(); g_ptr_array_add(documents, &document);
        EdLspWorkspaceEdit workspace = {.documents = documents};
        if (language_apply(b->server, &workspace, e->revision, b->doc, 0)) {
            size_t cursor = a + strlen(c->insert_text); if (g_str_has_suffix(c->insert_text, "()")) cursor--;
            t->cursor = t->anchor = MIN(cursor, buffer_length(&b->doc->buf)); show_cursor(active, t, 0);
            if (c->command && *c->command) language_send(b, &(EdLspRequest){.method = ED_LSP_EXECUTE_COMMAND, .command = c->command, .arguments_json = c->command_arguments_json}, LANGUAGE_MANUAL);
        }
        g_ptr_array_unref(edits); g_ptr_array_unref(documents); break;
    }
    case ED_LSP_COMPLETION_RESOLVE:
        if (r->items && r->items->len) { EdLspCompletion *c = g_ptr_array_index(r->items, 0); language_text(c->label, c->documentation); } break;
    case ED_LSP_SIGNATURE: {
        GString *text = g_string_new(NULL);
        for (guint i = 0; r->items && i < r->items->len; i++) {
            EdLspSignature *signature = g_ptr_array_index(r->items, i); int parameter = signature->active_parameter >= 0 ? signature->active_parameter : r->active_parameter;
            g_string_append_printf(text, "%s%s\n%s\n", (int)i == r->active_signature ? "> " : "  ", signature->label, signature->documentation);
            if (parameter >= 0 && parameter < (int)signature->parameters->len) { EdLspParameter *p = g_ptr_array_index(signature->parameters, parameter); g_string_append_printf(text, _("Parameter %d: %s\n%s\n"), parameter + 1, p->label, p->documentation); }
        }
        if (request->automatic) { if (text->len) post(b->doc, NOTE_INFO, 0, 5, "%s", text->str); }
        else language_text(_("Signature Help"), text->len ? text->str : _("No signature information."));
        g_string_free(text, TRUE); break;
    }
    case ED_LSP_HOVER:
        if (request->automatic) { if (r->text && *r->text) post(b->doc, NOTE_INFO, 0, 5, "%s", r->text); }
        else language_text(r->markdown ? _("Hover (Markdown)") : _("Hover"), r->text && *r->text ? r->text : _("No hover information."));
        break;
    case ED_LSP_DEFINITION: case ED_LSP_DECLARATION: case ED_LSP_TYPE_DEFINITION: case ED_LSP_IMPLEMENTATION: case ED_LSP_REFERENCES: {
        if (!r->items || !r->items->len) { post(b->doc, NOTE_INFO, 0, 3, "%s", _("No locations found.")); break; }
        int selected = r->items->len == 1 ? 0 : language_pick(_("Locations"), r->items, LANG_LOCATION, NULL);
        if (selected >= 0) { EdLspLocation *l = g_ptr_array_index(r->items, selected); language_jump(l->uri, l->selection_range); }
        break;
    }
    case ED_LSP_DOCUMENT_SYMBOLS: case ED_LSP_WORKSPACE_SYMBOLS: {
        GPtrArray *labels = g_ptr_array_new_with_free_func(g_free), *flat = g_ptr_array_new(); language_symbol_rows(r->items, labels, flat, 0);
        int selected = language_pick(r->method == ED_LSP_DOCUMENT_SYMBOLS ? _("Symbol Outline") : _("Project Symbols"), labels, LANG_TEXT, NULL);
        if (selected >= 0) { EdLspSymbol *symbol = g_ptr_array_index(flat, selected); language_jump(symbol->uri && *symbol->uri ? symbol->uri : b->uri, symbol->selection_range); }
        g_ptr_array_unref(labels); g_ptr_array_unref(flat); break;
    }
    case ED_LSP_CODE_ACTION: case ED_LSP_CODE_ACTION_RESOLVE: {
        int selected = r->method == ED_LSP_CODE_ACTION_RESOLVE && r->items && r->items->len == 1 ? 0 :
                       language_pick(_("Code Actions / Quick Fix"), r->items, LANG_ACTION, NULL);
        if (selected < 0) break;
        EdLspCodeAction *a = g_ptr_array_index(r->items, selected);
        if (*a->disabled_reason) { post(b->doc, NOTE_INFO, 0, 5, "%s", a->disabled_reason); break; }
        if (!a->edit && (!a->command || !*a->command) && ed_lsp_status(s->client).capabilities->action_resolve && r->method != ED_LSP_CODE_ACTION_RESOLVE) {
            EdLspRequest resolve = {.method = ED_LSP_CODE_ACTION_RESOLVE, .payload_json = a->payload_json}; language_send(b, &resolve, LANGUAGE_MANUAL); break;
        }
        /* A DeleteFile may have closed the document: its binding looked up again. */
        struct doc *doc = b->doc;
        if (language_apply(s, a->edit, e->revision, doc, 0) && (b = language_binding(doc)) && a->command && *a->command) {
            EdLspRequest cmd = {.method = ED_LSP_EXECUTE_COMMAND, .command = a->command, .arguments_json = a->arguments_json}; language_send(b, &cmd, LANGUAGE_MANUAL);
        }
        break;
    }
    case ED_LSP_RENAME: case ED_LSP_FORMAT: case ED_LSP_RANGE_FORMAT: case ED_LSP_ON_TYPE_FORMAT: {
        struct doc *doc = b->doc; int applied = language_apply(s, r->edit, e->revision, doc, 0);
        if (r->method == ED_LSP_FORMAT && live_document(doc)) {
            /* Format on Save: write formatted text again without reformatting. */
            struct language_document *fb = language_binding(doc);
            if (fb && fb->saving) {
                fb->saving = 0;
                if (applied && doc_modified(doc) && !doc->readonly) { language_save_resume++; save(doc, 0); language_save_resume--; }
            }
        }
        break;
    }
    case ED_LSP_HIGHLIGHT: {
        const char *snapshot = ed_lsp_document(s->client, b->uri, NULL);
        clear_highlights(b->doc);
        struct docui *u = b->doc->ui; u->hl = calloc(r->items ? r->items->len * 2 : 0, sizeof *u->hl);
        for (guint i = 0; u->hl && r->items && i < r->items->len; i++) { EdLspHighlight *h = g_ptr_array_index(r->items, i); size_t a, end; if (ed_lsp_convert_range(snapshot, &h->range, &a, &end, FALSE)) { u->hl[2 * u->nhl] = a; u->hl[2 * u->nhl++ + 1] = end; } } break;
    }
    case ED_LSP_SWITCH_SOURCE_HEADER:
        if (r->text && *r->text) { char *path = ed_lsp_uri_path(r->text); if (path) { open_file(path); g_free(path); } } break;
    case ED_LSP_PREPARE_RENAME: case ED_LSP_EXECUTE_COMMAND: break;
    }
}
static void language_tick(void)
{
    language_tick_changed = 0;
    if (language_busy) return;
    if (!language_servers) {
        if (!language_hover_doc) return;
        language_init();
    }
    if (language_servers->len == 0 && !language_hover_doc) {
        if (language_trigger) g_clear_pointer(&language_trigger, g_free);
        language_trigger_doc = NULL;
        return;
    }
    for (guint i = 0; i < language_servers->len; i++) {
        struct language_server *s = g_ptr_array_index(language_servers, i); if (!s->client) continue; ed_lsp_step(s->client, 0);
        if (language_presenting) continue;
        EdLspEvent *e;
        while ((e = ed_lsp_next_event(s->client))) {
            language_tick_changed = 1;
            if (e->kind == ED_LSP_EVENT_DIAGNOSTICS) {
                struct language_document *b = NULL;
                for (guint k = 0; language_documents && k < language_documents->len; k++) {
                    struct language_document *cand = g_ptr_array_index(language_documents, k);
                    if (cand->server == s && !g_strcmp0(cand->uri, e->uri)) { b = cand; break; }
                }
                if (b) {
                    ed_lsp_event_free(b->diagnostics); b->diagnostics = e;
                    if (language_show_diagnostics && e->diagnostics->len && cur_tab() && cur_tab()->doc == b->doc) {
                        EdLspDiagnostic *d = g_ptr_array_index(e->diagnostics, 0);
                        post(b->doc, d->severity == 1 ? NOTE_ERROR : NOTE_WARNING, 0, 5,
                             P_("%u:%u: %s (%u diagnostic)", "%u:%u: %s (%u diagnostics)", e->diagnostics->len),
                             d->range.start.line + 1, d->range.start.character + 1, d->message, e->diagnostics->len);
                    }
                    continue;
                }
            } else if (e->kind == ED_LSP_EVENT_RESULT) {
                for (guint j = 0; j < language_requests->len; j++) {
                    struct language_request_ui *r = g_ptr_array_index(language_requests, j);
                    if (r->server == s && r->id == e->id) {
                        struct language_request_ui copy = *r; g_ptr_array_remove_index(language_requests, j);
                        language_presenting++; language_result(s, e, &copy); language_presenting--; break;
                    }
                }
            } else if (e->kind == ED_LSP_EVENT_APPLY_EDIT) {
                /* Unsolicited server-initiated workspace/applyEdit always requires
                 * user confirmation before modifying files. */
                struct doc *origin = cur_tab() ? cur_tab()->doc : NULL;
                language_presenting++; int applied = language_apply(s, e->edit, e->revision, origin, 1); language_presenting--;
                ed_lsp_reply_apply_edit(s->client, e->id, applied, applied ? NULL : language_failure, NULL);
            } else if (e->kind == ED_LSP_EVENT_STATE && e->state == ED_LSP_FAILED) {
                if (cur_tab()) post(cur_tab()->doc, NOTE_WARNING, 1, 0, _("%s server stopped: %s. Use Restart Current Server. %s"), s->language, e->message ? e->message : _("process exited"), ed_lsp_status(s->client).stderr_text);
            }
            ed_lsp_event_free(e);
        }
    }
    if (language_presenting) return;
    struct tab *t = cur_tab(); struct language_document *b = t ? language_binding(t->doc) : NULL;
    if (b && language_trigger_doc == b->doc && language_trigger && *language_trigger && ed_lsp_status(b->server->client).state == ED_LSP_READY) {
        const EdLspCapabilities *caps = ed_lsp_status(b->server->client).capabilities; const char *last = g_utf8_find_prev_char(language_trigger, language_trigger + strlen(language_trigger));
        if (last && g_utf8_strlen(last, -1) == 1) {
            if (language_auto_completion && caps->completion && caps->completion_triggers && strstr(caps->completion_triggers, last)) { EdLspRequest r = {.method = ED_LSP_COMPLETION, .trigger = last}; language_send(b, &r, LANGUAGE_AUTOMATIC); }
            if (language_auto_signature && caps->signature && ((caps->signature_triggers && strstr(caps->signature_triggers, last)) || (caps->signature_retriggers && strstr(caps->signature_retriggers, last)))) { EdLspRequest r = {.method = ED_LSP_SIGNATURE, .trigger = last, .retrigger = TRUE}; language_send(b, &r, LANGUAGE_AUTOMATIC); }
            if (language_format_typing && caps->on_type_formatting && caps->format_triggers && strstr(caps->format_triggers, last)) { EdLspRequest r = {.method = ED_LSP_ON_TYPE_FORMAT, .text = last, .insert_spaces = TRUE}; language_send(b, &r, LANGUAGE_AUTOMATIC); }
        }
    }
    language_trigger_doc = NULL; g_clear_pointer(&language_trigger, g_free);
    if (language_hover_doc && uptime() >= language_hover_due) {
        struct language_document *hover = language_binding(language_hover_doc);
        if (hover && t && t->doc == hover->doc && ed_lsp_status(hover->server->client).state == ED_LSP_READY) {
            EdLspRequest r = {.method = ED_LSP_HOVER, .offset = language_hover_offset};
            if (language_send(hover, &r, LANGUAGE_POINTER_REQUEST)) language_tick_changed = 1;
        }
        language_hover_doc = NULL;
    }
}
static void language_hover_set(struct doc *d, size_t at)
{
    if (!d) {
        language_hover_doc = NULL;
        language_cancel(NULL, NULL, -1);
        return;
    }
    if (!language_auto_hover || !(language_servers && language_servers->len) || (language_hover_doc == d && language_hover_offset == at)) return;
    language_hover_doc = d; language_hover_offset = at; language_hover_due = uptime() + 0.6;
}
static void language_saved(struct doc *d)
{
    language_init();
    struct language_document *b = language_attach(d, 0);
    if (!b) return;
    language_changed(d); ed_lsp_document_notify(b->server->client, b->uri, ED_LSP_DOCUMENT_SAVE, NULL);
    /* Format on Save as Kate's LSP client does it (lspclientpluginview.cpp:
     * formatOnSave on documentSavedOrUploaded, Save As included): after the
     * file is written, for the active document only, the document is formatted
     * and saved again when the server answers; that second save does not
     * format. A document closed meanwhile cancels the request (language_closed),
     * so close and quit never wait for the formatter. */
    if (!language_format_save || language_save_resume || b->saving || !cur_tab() || cur_tab()->doc != d) return;
    if (ed_lsp_status(b->server->client).state != ED_LSP_READY || !ed_lsp_status(b->server->client).capabilities->formatting) return;
    EdLspRequest r = {.method = ED_LSP_FORMAT, .insert_spaces = TRUE};
    if (language_send(b, &r, LANGUAGE_MANUAL)) b->saving = 1;
}
static void language_restart(struct doc *d, int all)
{
    struct language_document *b = all ? NULL : language_binding(d);
    struct language_server *target = b ? b->server : NULL;
    if (!all && !target) {
        if (!d || !d->path[0]) {
            if (d) post(d, NOTE_INFO, 0, 4, "%s", _("No language server is attached to this document."));
            else error_box(_("No language server is attached to this document."));
            return;
        }
        language_init();
        const char *type;
        language_id(d, &type);
        JsonNode *config = ed_lsp_json_member(ed_lsp_json_member(language_settings, "servers"), type);
        g_autofree char *root = language_root(d, config);
        target = language_find_server(type, root);
    }
    for (guint i = 0; language_servers && i < language_servers->len;) {
        struct language_server *s = g_ptr_array_index(language_servers, i);
        if (!all && s != target) { i++; continue; }
        for (guint j = 0; j < language_documents->len;) {
            struct language_document *binding = g_ptr_array_index(language_documents, j);
            if (binding->server == s) language_closed(binding->doc); else j++;
        }
        for (guint j = 0; j < language_requests->len;) {
            struct language_request_ui *request = g_ptr_array_index(language_requests, j);
            if (request->server == s) g_ptr_array_remove_index(language_requests, j); else j++;
        }
        g_ptr_array_remove_index(language_servers, i);
        ed_lsp_free(s->client); g_free(s->language); g_free(s->root); g_free(s);
    }
    if (d) language_attach(d, 1);
}
static void language_request_action(EdLspMethod method)
{
    struct tab *t = cur_tab(); if (!t) return; struct language_document *b = language_attach(t->doc, 1); if (!b) return;
    EdLspRequest r = {.method = method, .include_declaration = TRUE, .insert_spaces = TRUE}; char input[FIELD_SIZE] = "";
    if (method == ED_LSP_RENAME || method == ED_LSP_WORKSPACE_SYMBOLS) {
        int rename = method == ED_LSP_RENAME;
        if (rename) {
            size_t a, end; word_at(t->doc, t->cursor, &a, &end);
            g_autofree char *word = buffer_dup(&t->doc->buf, a, end - a);
            base_copy_z(input, sizeof input, word ? word : "");
        }
        if (!prompt_line(rename ? _("New symbol name:") : _("Project symbol:"), input, sizeof input, rename) || (rename && !*input)) return;
        r.text = input;
    } else if (method == ED_LSP_CODE_ACTION) {
        r.diagnostics = b->diagnostics ? b->diagnostics->diagnostics : NULL;
    } else if (method == ED_LSP_FORMAT && has_sel(t)) r.method = ED_LSP_RANGE_FORMAT;
    language_send(b, &r, LANGUAGE_MANUAL);
}
enum { LANGUAGE_DIAGNOSTICS = 1, LANGUAGE_CONFIGURE, LANGUAGE_RESTART, LANGUAGE_RESTART_ALL, LANGUAGE_OPTION = EA_TAB_NUMBER + 10 };

static unsigned editor_command_state(int id, void *arg);

static int language_invoke(int id, void *arg)
{
    struct tab *t = cur_tab();
    (void)arg;
    if (id >= EA_LSP_METHOD && id < LANGUAGE_OPTION) return editor_dispatch(id, active, EDITOR_MENU);
    if (id == LANGUAGE_DIAGNOSTICS) {
        struct language_document *b = t ? language_binding(t->doc) : NULL;
        if (t && (!b || !b->diagnostics || !b->diagnostics->diagnostics->len))
            post(t->doc, NOTE_INFO, 0, 3, "%s", _("No diagnostics."));
        else if (t) {
            language_presenting++;
            int pick = language_pick(_("Diagnostics"), b->diagnostics->diagnostics, LANG_DIAGNOSTIC, NULL);
            language_presenting--;
            if (pick >= 0) {
                EdLspDiagnostic *d = g_ptr_array_index(b->diagnostics->diagnostics, pick);
                language_jump(b->uri, d->range);
            }
        }
    } else if (id == LANGUAGE_CONFIGURE) {
        if (t) {
            const char *type = NULL; language_id(t->doc, &type); char **current = language_command(type);
            GString *command = g_string_new(NULL);
            for (guint i = 0; current && current[i]; i++) {
                char *quoted = g_shell_quote(current[i]);
                if (i) g_string_append_c(command, ' ');
                g_string_append(command, quoted); g_free(quoted);
            }
            g_strfreev(current); char input[FIELD_SIZE] = ""; base_copy_z(input, sizeof input, command->str);
            g_string_free(command, TRUE);
            if (prompt_line(_("Language server command (argv, no shell):"), input, sizeof input, 1)) {
                char **argv = NULL; GError *error = NULL;
                if (!g_shell_parse_argv(input, NULL, &argv, &error)) {
                    post(t->doc, NOTE_WARNING, 0, 5, "%s", error ? error->message : _("Invalid command"));
                    g_clear_error(&error);
                } else {
                    JsonArray *array = json_array_new();
                    for (guint i = 0; argv[i]; i++) json_array_add_string_element(array, argv[i]);
                    g_strfreev(argv);
                    JsonNode *value = json_node_init_array(json_node_alloc(), array); json_array_unref(array);
                    int stored = language_store("servers", type, "command", value);
                    json_node_free(value);
                    if (stored == 0) language_restart(t->doc, 1);
                }
            }
        }
    } else if (id == LANGUAGE_RESTART || id == LANGUAGE_RESTART_ALL) {
        language_restart(t ? t->doc : NULL, id == LANGUAGE_RESTART_ALL);
    } else if (id >= LANGUAGE_OPTION && id < LANGUAGE_OPTION + (int)G_N_ELEMENTS(language_options)) {
        int *option = language_options[id - LANGUAGE_OPTION].value, next = !*option;
        JsonNode *value = json_node_init_boolean(json_node_alloc(), next);
        if (language_store("options", language_options[id - LANGUAGE_OPTION].key, NULL, value) == 0) *option = next;
        json_node_free(value);
    }
    return 1;
}

static void language_menu(void)
{
    language_init();
    static const struct ui_command fixed[] = {
        { .id = EA_LSP_METHOD + ED_LSP_COMPLETION, .projections = UI_CMD_MENU, .name = N_("Complete") },
        { .id = EA_LSP_METHOD + ED_LSP_SIGNATURE, .projections = UI_CMD_MENU, .name = N_("Signature Help") },
        { .id = EA_LSP_METHOD + ED_LSP_HOVER, .projections = UI_CMD_MENU, .name = N_("Hover") },
        { .id = EA_LSP_METHOD + ED_LSP_DEFINITION, .projections = UI_CMD_MENU, .name = N_("Go to Definition") },
        { .id = EA_LSP_METHOD + ED_LSP_DECLARATION, .projections = UI_CMD_MENU, .name = N_("Go to Declaration") },
        { .id = EA_LSP_METHOD + ED_LSP_TYPE_DEFINITION, .projections = UI_CMD_MENU, .name = N_("Go to Type Definition") },
        { .id = EA_LSP_METHOD + ED_LSP_IMPLEMENTATION, .projections = UI_CMD_MENU, .name = N_("Find Implementations") },
        { .id = EA_LSP_METHOD + ED_LSP_REFERENCES, .projections = UI_CMD_MENU, .name = N_("Find References (including declaration)") },
        { .id = EA_LSP_METHOD + ED_LSP_DOCUMENT_SYMBOLS, .projections = UI_CMD_MENU, .name = N_("Symbol Outline") },
        { .id = EA_LSP_METHOD + ED_LSP_WORKSPACE_SYMBOLS, .projections = UI_CMD_MENU, .name = N_("Project Symbols...") },
        { .id = EA_LSP_METHOD + ED_LSP_HIGHLIGHT, .projections = UI_CMD_MENU, .name = N_("Highlight References") },
        { .id = EA_LSP_METHOD + ED_LSP_CODE_ACTION, .projections = UI_CMD_MENU, .name = N_("Quick Fix / Code Actions") },
        { .id = EA_LSP_METHOD + ED_LSP_RENAME, .projections = UI_CMD_MENU, .name = N_("Rename Symbol...") },
        { .id = EA_LSP_METHOD + ED_LSP_FORMAT, .projections = UI_CMD_MENU, .name = N_("Format Document / Selection") },
        { .id = EA_LSP_METHOD + ED_LSP_SWITCH_SOURCE_HEADER, .projections = UI_CMD_MENU, .name = N_("Switch Source / Header") },
        { .id = LANGUAGE_DIAGNOSTICS, .projections = UI_CMD_MENU, .name = N_("Show Diagnostics") },
        { .id = LANGUAGE_CONFIGURE, .projections = UI_CMD_MENU, .name = N_("Configure Server Command...") },
        { .id = LANGUAGE_RESTART, .projections = UI_CMD_MENU, .name = N_("Restart Current Server") },
        { .id = LANGUAGE_RESTART_ALL, .projections = UI_CMD_MENU, .name = N_("Restart All Servers") },
    };
    struct ui_command rows[G_N_ELEMENTS(fixed) + G_N_ELEMENTS(language_options)];
    memcpy(rows, fixed, sizeof fixed);
    for (size_t i = 0; i < G_N_ELEMENTS(language_options); i++)
        rows[G_N_ELEMENTS(fixed) + i] = (struct ui_command){ .id = LANGUAGE_OPTION + (int)i,
            .name = language_options[i].label, .projections = UI_CMD_MENU, .state = editor_command_state };
    struct ui_command_set set = { rows, G_N_ELEMENTS(rows), language_invoke, rows };
    edit_modal_result(ui_command_menu(&set, 3, 3));
    draw();
}
static void language_done(void)
{
    if (!language_servers) return;
    for (guint i = 0; i < language_servers->len; i++) { struct language_server *s = g_ptr_array_index(language_servers, i); if (s->client) ed_lsp_shutdown(s->client); }
    int64_t until = base_monotonic_ms() + 2000;
    while (base_monotonic_ms() < until) {
        int running = 0;
        for (guint i = 0; i < language_servers->len; i++) { struct language_server *s = g_ptr_array_index(language_servers, i); if (!s->client) continue; ed_lsp_step(s->client, 0); EdLspState state = ed_lsp_status(s->client).state; running |= state != ED_LSP_EXITED && state != ED_LSP_FAILED; }
        if (!running) break;
        poll(NULL, 0, 5);
    }
    language_restart(NULL, 1); /* every document closed, every server freed */
    g_ptr_array_unref(language_servers); g_ptr_array_unref(language_documents); g_ptr_array_unref(language_requests);
    language_servers = language_documents = language_requests = NULL;
    g_clear_pointer(&language_settings, json_node_free); g_clear_pointer(&language_config_error, g_free);
    g_clear_pointer(&language_trigger, g_free);
}
