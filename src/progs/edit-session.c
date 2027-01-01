/* Versioned session checkpoints, independent of edit's screen and buffers.
 * json-glib handles JSON; byte-counted recovery buffers use canonical base64.
 * The directory is locked for each operation, never by a background service;
 * the window recording a session holds its owner lock for as long as it does. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "config.h"
#include "edit-layout.h"
#include "edit-lsp.h"
#include "edit-session.h"
#include "file-io.h"
#include <json-glib/json-glib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_PATH 4096u
#define MAX_LAYOUT 8192u
#define MAX_POSITION (1u << 30)
#define MAX_SIDEBAR_WIDTH 65536
#define MAX_FONT_PX 96
#define MAX_NAMES 4096u
#define MAX_SELECTION 1024u
#define SESSION_SUFFIX ".json"
#define SESSION_VERSION 1
/* ".NAME.owner": a name never starts with '.', so it is never a session. */
#define OWNER_PREFIX "."
#define OWNER_SUFFIX ".owner"
#define FILENAME_SIZE (EDIT_SESSION_MAX_NAME + sizeof OWNER_PREFIX OWNER_SUFFIX)

static int valid_name(const char *s)
{
    size_t len = s ? strlen(s) : 0;
    if (!len || *s == '.' || len > EDIT_SESSION_MAX_NAME || !base_utf8_valid(s, len)) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 32 || *p == 127 || *p == '/' || *p == '\\') return 0;
    return 1;
}

static int filename(const char *name, const char *prefix, const char *suffix, char out[FILENAME_SIZE])
{
    if (!name) name = "default";
    if (!valid_name(name)) return EINVAL;
    snprintf(out, FILENAME_SIZE, "%s%s%s", prefix, name, suffix);
    return 0;
}

static int session_directory(int create, int *out)
{
    const char *home = NULL;
    struct base_user user;
    if (getuid() == EDIT_USER) home = getenv("HOME");
    if (!home || !*home) {
        if (base_user(EDIT_USER, &user) < 0) return errno;
        home = user.home;
    }
    if (!home || home[0] != '/' || strlen(home) >= MAX_PATH) return EINVAL;
    char path[MAX_PATH];
    size_t length = strlen(home);
    while (length > 1 && home[length - 1] == '/') length--;
    memcpy(path, home, length);
    path[length] = '\0';
    /* No link and no dot component on the way; the ancestors need only search
     * permission (a 0711 parent is fine). */
    int fd = base_open_regular_nofollow(path);
    if (fd < 0) return errno;
    struct stat st;
    int e = fstat(fd, &st) ? errno : st.st_uid != EDIT_USER || (st.st_mode & 0022) ? EACCES : 0;
    /* Traverse without following symlinks; existing ~/.local/state may have
     * normal readable modes, while application directories must be 0700. */
    const char *parts[] = {".local", "state", "locachy", "edit", "sessions"};
    for (size_t i = 0; !e && i < sizeof(parts) / sizeof(parts[0]); i++) {
        int next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create) {
            if (mkdirat(fd, parts[i], 0700) && errno != EEXIST) { e = errno; break; }
            if (fsync(fd)) { e = errno; break; }
            next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) { e = errno; break; }
        e = fstat(next, &st) ? errno :
            st.st_uid != EDIT_USER || (st.st_mode & 0022) || (i >= 2 && (st.st_mode & 0777) != 0700) ? EACCES : 0;
        if (e) close(next);
        else { close(fd); fd = next; }
    }
    if (e) close(fd); else *out = fd;
    return e;
}

/* A session's file: regular, the user's, one link, private. */
static int private_file(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_uid == EDIT_USER && st->st_nlink == 1 && !(st->st_mode & 0077);
}

/* A private lock file in dir, locked as how (LOCK_EX or LOCK_SH, maybe
 * LOCK_NB): its descriptor, or -1 with errno. The file stays: unlinking it
 * would let a later locker take a new inode while an older one still holds
 * the old. O_CLOEXEC keeps programs that edit starts from inheriting it. */
static int lock_file(int dir, const char *lockname, int how)
{
    int fd = openat(dir, lockname, O_RDONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    struct stat st;
    int e = 0;
    if (fstat(fd, &st)) e = errno;
    else if (!private_file(&st)) e = EACCES;
    else while (flock(fd, how)) { if (errno != EINTR) { e = errno; break; } }
    if (e) { close(fd); errno = e; return -1; }
    return fd;
}

/* The sessions directory and the lock of one of its files (".FILE.lock"),
 * held for one read or write. Each checkpoint has its own lock, so windows of
 * different sessions never wait for each other; one session has one writer
 * (its owner, edit_session_lock), so the wait on its own lock is a reader's.
 * The caller has already entered the user's credentials. */
static int locked_file(int create, const char *file, int exclusive, int *dir, int *lock)
{
    char lockname[FILENAME_SIZE + 8];
    if (snprintf(lockname, sizeof lockname, ".%s.lock", file) >= (int)sizeof lockname) return ENAMETOOLONG;
    int e = session_directory(create, dir);
    if (!e && (*lock = lock_file(*dir, lockname, exclusive ? LOCK_EX : LOCK_SH)) < 0) {
        e = errno;
        close(*dir);
        *dir = -1;
    }
    return e;
}

static int finish_session_io(int entered, int dir, int lock, int error)
{
    base_close(lock);
    base_close(dir);
    return base_user_leave(entered, error);
}

static int read_checkpoint(int dir, const char *name, size_t limit, char **out, size_t *length, int writing)
{
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    struct stat st;
    int e = fstat(fd, &st) ? errno :
            !private_file(&st) || (writing && !(st.st_mode & S_IWUSR)) ? EACCES :
            st.st_size <= 0 ? EINVAL :
            (uint64_t)st.st_size > limit ? EFBIG : 0;
    size_t n = e ? 0 : (size_t)st.st_size, got = 0;
    char *data = e ? NULL : base_read_regular_alloc(fd, &st, n, &got);
    if (!e && (!data || got != n)) e = data ? EIO : errno;
    if (close(fd) && !e) e = errno;
    if (e) free(data);
    else { *out = data; *length = n; }
    return e;
}

/* Checks between fields after their shapes and bounds have been established. */
static int validate(const struct edit_session_state *s)
{
    if (!s->nspaces || (size_t)s->active >= s->nspaces || !s->layout || !*s->layout) return EINVAL;
    struct edit_layout tmp = {0};
    int layout_ok = edit_layout_decode(&tmp, s->layout, (int)s->nspaces) == 0;
    edit_layout_free(&tmp);
    if (!layout_ok) return EINVAL;
    unsigned char used[EDIT_SESSION_MAX_DOCUMENTS] = {0};
    for (size_t i = 0; i < s->nspaces; i++) {
        const struct edit_session_space *sp = s->spaces + i;
        if (sp->ntabs ? (sp->current < 0 || (size_t)sp->current >= sp->ntabs) : sp->current != -1) return EINVAL;
        unsigned char seen[EDIT_SESSION_MAX_DOCUMENTS] = {0};
        for (size_t j = 0; j < sp->ntabs; j++) {
            const struct edit_session_view *v = sp->tabs + j;
            size_t len = s->documents[v->document].length;
            if (v->cursor > len || v->anchor > len || seen[v->document] || (v->font_px && v->font_px < 12)) return EINVAL;
            seen[v->document] = used[v->document] = 1;
        }
    }
    for (size_t i = 0; i < s->ndocuments; i++) {
        const struct edit_session_document *d = s->documents + i;
        if (!used[i] || (d->base[0] && (!d->modified || !d->path || !*d->path))) return EINVAL;
    }
    return 0;
}

void edit_session_free(struct edit_session_state *s)
{
    if (!s) return;
    for (size_t i = 0; i < s->ndocuments; i++) {
        free(s->documents[i].path);
        free(s->documents[i].text);
    }
    free(s->documents);
    for (size_t i = 0; i < s->nspaces; i++) free(s->spaces[i].tabs);
    free(s->spaces);
    free(s->layout);
    memset(s, 0, sizeof(*s));
}

enum session_json_direction { SESSION_READ, SESSION_WRITE };
enum session_json_type {
    J_VERSION, J_INT, J_DOCUMENT, J_SIZE, J_BOOL, J_CLEAN, J_STRING, J_PATH, J_HEX, J_DATA, J_ARRAY, J_DOCUMENTS, J_TABS
};
struct session_field {
    const char *key;
    enum session_json_type type;
    size_t offset;
    gint64 min, max;
    const struct session_field *element;
    size_t nfields, elem_size, count_offset;
};

/* Every member is required, including the nullable path, base and data. */
static const struct session_field view_fields[] = {
    {.key = "document", .type = J_DOCUMENT, .offset = offsetof(struct edit_session_view, document)},
    {.key = "cursor", .type = J_SIZE, .offset = offsetof(struct edit_session_view, cursor), .max = MAX_POSITION},
    {.key = "anchor", .type = J_SIZE, .offset = offsetof(struct edit_session_view, anchor), .max = MAX_POSITION},
    {.key = "top", .type = J_SIZE, .offset = offsetof(struct edit_session_view, top), .max = MAX_POSITION},
    {.key = "left", .type = J_INT, .offset = offsetof(struct edit_session_view, left), .max = MAX_POSITION},
    {.key = "sub", .type = J_INT, .offset = offsetof(struct edit_session_view, sub), .max = MAX_POSITION},
    {.key = "wrap", .type = J_BOOL, .offset = offsetof(struct edit_session_view, wrap)},
    {.key = "numbers", .type = J_BOOL, .offset = offsetof(struct edit_session_view, numbers)},
    {.key = "font_px", .type = J_INT, .offset = offsetof(struct edit_session_view, font_px), .max = MAX_FONT_PX},
};
static const struct session_field space_fields[] = {
    {.key = "current", .type = J_INT, .offset = offsetof(struct edit_session_space, current), .min = -1, .max = EDIT_SESSION_MAX_TABS - 1},
    {.key = "tabs", .type = J_TABS, .offset = offsetof(struct edit_session_space, tabs), .max = EDIT_SESSION_MAX_TABS,
     .element = view_fields, .nfields = G_N_ELEMENTS(view_fields), .elem_size = sizeof(struct edit_session_view),
     .count_offset = offsetof(struct edit_session_space, ntabs)},
};
static const struct session_field document_fields[] = {
    {.key = "path", .type = J_PATH, .offset = offsetof(struct edit_session_document, path), .max = MAX_PATH - 1},
    {.key = "length", .type = J_SIZE, .offset = offsetof(struct edit_session_document, length), .max = MAX_POSITION},
    {.key = "encoding", .type = J_INT, .offset = offsetof(struct edit_session_document, format.encoding), .max = ENC_COUNT - 1},
    {.key = "bom", .type = J_BOOL, .offset = offsetof(struct edit_session_document, format.bom)},
    {.key = "eol", .type = J_INT, .offset = offsetof(struct edit_session_document, format.eol), .min = EOL_LF, .max = EOL_CR},
    {.key = "modified", .type = J_BOOL, .offset = offsetof(struct edit_session_document, modified)},
    {.key = "readonly", .type = J_BOOL, .offset = offsetof(struct edit_session_document, readonly)},
    {.key = "base", .type = J_HEX, .offset = offsetof(struct edit_session_document, base), .min = 2 * DIGEST_SIZE, .max = 2 * DIGEST_SIZE},
    {.key = "data", .type = J_DATA},
};
static const struct session_field root_fields[] = {
    {.key = "version", .type = J_VERSION, .min = SESSION_VERSION, .max = SESSION_VERSION},
    {.key = "clean", .type = J_CLEAN, .offset = offsetof(struct edit_session_state, recovered)},
    {.key = "active", .type = J_INT, .offset = offsetof(struct edit_session_state, active), .max = EDIT_SESSION_MAX_SPACES - 1},
    {.key = "sidebar", .type = J_BOOL, .offset = offsetof(struct edit_session_state, sidebar)},
    {.key = "sidebar_width", .type = J_INT, .offset = offsetof(struct edit_session_state, sidebar_width), .max = MAX_SIDEBAR_WIDTH},
    {.key = "layout", .type = J_STRING, .offset = offsetof(struct edit_session_state, layout), .max = MAX_LAYOUT},
    {.key = "documents", .type = J_DOCUMENTS, .offset = offsetof(struct edit_session_state, documents), .max = EDIT_SESSION_MAX_DOCUMENTS,
     .element = document_fields, .nfields = G_N_ELEMENTS(document_fields), .elem_size = sizeof(struct edit_session_document),
     .count_offset = offsetof(struct edit_session_state, ndocuments)},
    {.key = "spaces", .type = J_ARRAY, .offset = offsetof(struct edit_session_state, spaces), .max = EDIT_SESSION_MAX_SPACES,
     .element = space_fields, .nfields = G_N_ELEMENTS(space_fields), .elem_size = sizeof(struct edit_session_space),
     .count_offset = offsetof(struct edit_session_state, nspaces)},
};
static const struct session_field selection_fields[] = {
    {.key = "version", .type = J_VERSION, .min = SESSION_VERSION, .max = SESSION_VERSION},
    {.key = "name", .type = J_STRING, .max = EDIT_SESSION_MAX_NAME},
};

struct session_json_budget { size_t text, tabs, documents; };

static int session_json_record(JsonObject *o, const struct session_field *fields, size_t count, void *record,
                               enum session_json_direction direction, struct session_json_budget *budget)
{
    int reading = direction == SESSION_READ;
    if (!o || (reading && json_object_get_size(o) != count)) return EINVAL;
    for (size_t i = 0; i < count; i++) {
        const struct session_field *f = fields + i;
        const char *key = f->key;
        void *p = (char *)record + f->offset;
        JsonNode *n = reading ? json_object_get_member(o, key) : NULL;
        if (reading && !n) return EINVAL;
        if (f->element) {
            /* Check all array shapes before allocating or visiting child records. */
            if (reading && (!JSON_NODE_HOLDS_ARRAY(n) || json_array_get_length(json_node_get_array(n)) > f->max))
                return EINVAL;
        } else if (f->type == J_DATA) {
            struct edit_session_document *d = record;
            int stores_text = d->modified || !d->path || !*d->path;
            if (stores_text) {
                if (d->length > EDIT_SESSION_MAX_BUFFER || d->length > EDIT_SESSION_MAX_TEXT - budget->text ||
                    (!reading && !d->text && d->length)) return EFBIG;
                budget->text += d->length;
            }
            if (!reading) {
                char *encoded = stores_text ? g_base64_encode((const guchar *)(d->text ? d->text : ""), d->length) : NULL;
                if (encoded) json_object_set_string_member(o, key, encoded);
                else json_object_set_null_member(o, key);
                g_free(encoded);
            } else if (!stores_text) {
                if (!JSON_NODE_HOLDS_NULL(n)) return EINVAL;
            } else {
                const char *encoded = JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : NULL;
                if (!encoded || strlen(encoded) != 4 * ((d->length + 2) / 3)) return EINVAL;
                gsize len;
                g_autofree guchar *bytes = g_base64_decode(encoded, &len);
                g_autofree char *canonical = g_base64_encode(bytes, len);
                if (len != d->length || strcmp(encoded, canonical)) return EINVAL;
                d->text = malloc(len + 1);
                if (!d->text) return ENOMEM;
                memcpy(d->text, bytes, len); d->text[len] = 0;
            }
        } else if (f->type <= J_CLEAN) {
            int boolean = f->type == J_BOOL || f->type == J_CLEAN, invert = f->type == J_CLEAN;
            if (reading && (!JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != (boolean ? G_TYPE_BOOLEAN : G_TYPE_INT64))) return EINVAL;
            if (!reading && f->type == J_SIZE && *(size_t *)p > (size_t)f->max) return EINVAL;
            gint64 v = reading ? (boolean ? json_node_get_boolean(n) : json_node_get_int(n)) :
                f->type == J_VERSION ? f->min : f->type == J_SIZE ? (gint64)*(size_t *)p : *(int *)p;
            gint64 max = boolean ? 1 : f->type == J_DOCUMENT ? (gint64)budget->documents - 1 : f->max;
            if (v < f->min || v > max) return EINVAL;
            if (reading) {
                if (f->type == J_SIZE) *(size_t *)p = (size_t)v;
                else if (f->type != J_VERSION) *(int *)p = (int)v ^ invert;
            } else if (boolean) json_object_set_boolean_member(o, key, (int)v ^ invert);
            else json_object_set_int_member(o, key, v);
        } else {
            const char *str = reading ? (JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : NULL) :
                              f->type == J_HEX ? p : *(char **)p;
            if (f->type != J_STRING && (reading ? JSON_NODE_HOLDS_NULL(n) : !str || !*str)) {
                if (!reading) json_object_set_null_member(o, key);
                continue;
            }
            if (!str) return EINVAL;
            size_t len = strnlen(str, (size_t)f->max + 1);
            if (len < (size_t)f->min || len > (size_t)f->max) return EINVAL;
            uint8_t bytes[DIGEST_SIZE];
            if ((f->type == J_PATH && (str[0] != '/' || !base_utf8_valid(str, len))) ||
                (f->type == J_HEX && base_hex_decode_lower(str, bytes, DIGEST_SIZE) < 0)) return EINVAL;
            if (!reading) json_object_set_string_member(o, key, str);
            else if (f->type == J_HEX) memcpy(p, str, len + 1);
            else if (!(*(char **)p = strdup(str))) return ENOMEM;
        }
    }
    for (size_t i = 0; i < count; i++) {
        const struct session_field *f = fields + i;
        if (!f->element) continue;
        void *slot = (char *)record + f->offset;
        size_t *len = (size_t *)((char *)record + f->count_offset);
        JsonArray *a = reading ? json_object_get_array_member(o, f->key) : NULL;
        size_t n = reading ? json_array_get_length(a) : *len;
        if (n > (size_t)f->max) return EINVAL;
        if (f->type == J_DOCUMENTS) budget->documents = n;
        if (f->type == J_TABS) {
            if (n > EDIT_SESSION_MAX_TABS - budget->tabs) return EINVAL;
            budget->tabs += n;
        }
        void *items;
        if (reading) {
            items = calloc(n ? n : 1, f->elem_size);
            if (!items) return ENOMEM;
            /* Array pointer slots have different C types; don't alias them as void **. */
            memcpy(slot, &items, sizeof items);
            *len = n;
        } else {
            memcpy(&items, slot, sizeof items);
            if (n && !items) return EINVAL;
            a = json_array_new();
            json_object_set_array_member(o, f->key, a);
        }
        for (size_t j = 0; j < *len; j++) {
            JsonObject *child;
            if (reading) {
                JsonNode *n = json_array_get_element(a, (guint)j);
                if (!JSON_NODE_HOLDS_OBJECT(n)) return EINVAL;
                child = json_node_get_object(n);
            } else {
                child = json_object_new();
                json_array_add_object_element(a, child);
            }
            int e = session_json_record(child, f->element, f->nfields, (char *)items + j * f->elem_size, direction, budget);
            if (e) return e;
        }
    }
    return 0;
}

/* A private synced temporary: 0 or an errno; caller cleans up a nonempty name. */
static int write_temporary(int dir, const char *kind, char name[80], const char *data, size_t length)
{
    int fd = base_temp_open(dir, kind, name, 80, O_WRONLY, 0600);
    if (fd < 0) return errno;
    int e = base_write_all(fd, data, length, 0) < 0 ? errno : 0;
    if (!e && (fchmod(fd, 0600) || fsync(fd))) e = errno;
    if (close(fd) && !e) e = errno;
    return e;
}

/* The name selection and checkpoints use the same strict object decoder.
 * Keep ownership local when a decoded record is only being validated. */
static int decode_record(const char *data, size_t length, int selection, void *out)
{
    JsonNode *root = ed_lsp_json_parse(data, (gssize)length, NULL);
    struct session_json_budget budget = {0};
    struct edit_session_state state = {0};
    char *name = NULL;
    int e = !root || !JSON_NODE_HOLDS_OBJECT(root) ? EINVAL :
        session_json_record(json_node_get_object(root), selection ? selection_fields : root_fields,
                            selection ? G_N_ELEMENTS(selection_fields) : G_N_ELEMENTS(root_fields),
                            selection ? (void *)&name : &state, SESSION_READ, &budget);
    if (root) json_node_unref(root);
    if (selection) {
        if (!e && !valid_name(name)) e = EINVAL;
        if (e || !out) free(name); else *(char **)out = name;
        return e;
    }
    if (!e) e = validate(&state);
    if (e || !out) edit_session_free(&state);
    else {
        edit_session_free(out);
        *(struct edit_session_state *)out = state;
    }
    return e;
}

static int load_record(const char *file, int selection, void *out)
{
    int dir = -1, lock = -1;
    char *data = NULL;
    size_t length = 0;
    int entered = base_user_enter();
    if (entered < 0) return errno;
    int e = locked_file(0, file, 0, &dir, &lock);
    if (!e) e = read_checkpoint(dir, file, selection ? MAX_SELECTION : EDIT_SESSION_MAX_FILE, &data, &length, 0);
    e = finish_session_io(entered, dir, lock, e);
    if (!e) e = decode_record(data, length, selection, out);
    free(data);
    return e;
}

/* Rename and sync under the record lock. For removal, the destination itself
 * holds the previous record. For replacement it is the separate backup.
 * Clear the cleanup name on a sync failure: rollback either consumed it or
 * failed, in which case it is still the only copy of the previous record. */
static int publish(int dir, const char *from, const char *to, const char *original, char *backup)
{
    if (renameat(dir, from, dir, to)) return errno;
    if (!fsync(dir)) return 0;
    int error = errno;
    if ((*backup ? renameat(dir, backup, dir, original) : unlinkat(dir, to, 0)) == 0) (void)fsync(dir);
    *backup = '\0';
    return error;
}

static int edit_session_write_record(const char *file, void *record, int selection, int create)
{
    JsonNode *root = json_node_new(JSON_NODE_OBJECT);
    JsonObject *o = json_object_new();
    json_node_take_object(root, o);
    struct session_json_budget budget = {0};
    int e = session_json_record(o, selection ? selection_fields : root_fields,
        selection ? G_N_ELEMENTS(selection_fields) : G_N_ELEMENTS(root_fields), record, SESSION_WRITE, &budget);
    if (!e && !selection) e = validate(record);
    char *data = e ? NULL : json_to_string(root, FALSE);
    json_node_free(root);
    if (e || !data) return e ? e : ENOMEM;
    size_t length = strlen(data), limit = selection ? MAX_SELECTION : EDIT_SESSION_MAX_FILE;
    if (length > limit) { g_free(data); return EFBIG; }
    int dir = -1, lock = -1;
    int entered = base_user_enter();
    if (entered < 0) { e = errno; g_free(data); return e; }
    e = locked_file(1, file, 1, &dir, &lock);
    char *previous = NULL;
    size_t previous_length = 0;
    if (!e && create) {
        struct stat st;
        if (!fstatat(dir, file, &st, AT_SYMLINK_NOFOLLOW)) e = EEXIST;
        else if (errno != ENOENT) e = errno;
    }
    if (!e) {
        e = read_checkpoint(dir, file, limit, &previous, &previous_length, 1);
        if (e == ENOENT) e = 0;
        else if (!e) e = decode_record(previous, previous_length, selection, NULL);
    }
    if (!e) {
        char temp[80] = "", backup[80] = "";
        e = write_temporary(dir, ".checkpoint-", temp, data, length);
        if (!e && previous) {
            e = write_temporary(dir, ".previous-", backup, previous, previous_length);
            if (!e && fsync(dir)) e = errno;
        }
        if (!e) e = publish(dir, temp, file, file, backup);
        if (*temp) (void)unlinkat(dir, temp, 0);
        if (*backup) { (void)unlinkat(dir, backup, 0); (void)fsync(dir); }
    }
    free(previous);
    g_free(data);
    return finish_session_io(entered, dir, lock, e);
}

int edit_session_save(const char *name, const struct edit_session_state *state, int clean, int create)
{
    char namebuf[FILENAME_SIZE];
    int e = filename(name, "", SESSION_SUFFIX, namebuf);
    if (e) return e;
    if (!state || (unsigned)clean > 1u) return EINVAL;
    struct edit_session_state snapshot = *state;
    snapshot.recovered = !clean;
    return edit_session_write_record(namebuf, &snapshot, 0, create);
}

int edit_session_load(const char *name, struct edit_session_state *state)
{
    if (!state) return EINVAL;
    char namebuf[FILENAME_SIZE];
    int e = filename(name, "", SESSION_SUFFIX, namebuf);
    if (e) return e;
    return load_record(namebuf, 0, state);
}

int edit_session_remove(const char *name)
{
    char namebuf[FILENAME_SIZE];
    int e = filename(name, "", SESSION_SUFFIX, namebuf);
    if (e) return e;
    int entered = base_user_enter();
    if (entered < 0) return errno;
    int dir = -1, lock = -1;
    e = locked_file(0, namebuf, 1, &dir, &lock);
    if (!e) {
        struct stat st;
        if (fstatat(dir, namebuf, &st, AT_SYMLINK_NOFOLLOW)) e = errno;
        else if (!private_file(&st)) e = EACCES;
        else {
            char removed[80];
            e = write_temporary(dir, ".removed-", removed, "", 0);
            if (!e) e = publish(dir, namebuf, removed, namebuf, removed);
            if (*removed) { (void)unlinkat(dir, removed, 0); (void)fsync(dir); }
        }
    }
    return finish_session_io(entered, dir, lock, e);
}

/* Claim (claim != 0) or release (claim == 0) the process's exclusive lock on a session. */
int edit_session_lock(const char *name, int claim, int *fd)
{
    if (!fd) return EINVAL;
    if (!claim) {
        if (*fd >= 0) { (void)flock(*fd, LOCK_UN); close(*fd); *fd = -1; }
        return 0;
    }
    *fd = -1;
    char lockname[FILENAME_SIZE];
    int e = filename(name, OWNER_PREFIX, OWNER_SUFFIX, lockname);
    if (e) return e;
    int entered = base_user_enter();
    if (entered < 0) return errno;
    int dir = -1, owner = -1;
    e = session_directory(1, &dir);
    if (!e && (owner = lock_file(dir, lockname, LOCK_EX | LOCK_NB)) < 0) e = errno == EWOULDBLOCK ? EBUSY : errno;
    e = finish_session_io(entered, dir, -1, e);
    if (!e) *fd = owner;
    else base_close(owner);
    return e;
}

int edit_session_selection(const char *set_name, char **out)
{
    if (out) { *out = NULL; return load_record(".selected", 1, out); }
    if (!set_name) set_name = "default";
    if (!valid_name(set_name)) return EINVAL;
    char *selected = (char *)set_name;
    return edit_session_write_record(".selected", &selected, 1, 0);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int edit_session_list(char ***names, size_t *count)
{
    if (!names || !count) return EINVAL;
    *names = NULL;
    *count = 0;
    int entered = base_user_enter();
    if (entered < 0) return errno;
    int dir = -1;
    int e = session_directory(0, &dir); /* reading the names takes no lock */
    if (e == ENOENT) return finish_session_io(entered, dir, -1, 0);
    DIR *stream = NULL;
    char **items = NULL;
    size_t n = 0;
    if (!e) {
        stream = fdopendir(dir);
        if (!stream) e = errno;
        else dir = -1;
    }
    while (!e) {
        errno = 0;
        struct dirent *entry = readdir(stream);
        if (!entry) { if (errno) e = errno; break; }
        size_t len = strlen(entry->d_name);
        if (len <= 5 || len > EDIT_SESSION_MAX_NAME + 5 || strcmp(entry->d_name + len - 5, SESSION_SUFFIX)) continue;
        char name[EDIT_SESSION_MAX_NAME + 1];
        memcpy(name, entry->d_name, len - 5);
        name[len - 5] = 0;
        if (!valid_name(name)) continue;
        struct stat st;
        if (fstatat(dirfd(stream), entry->d_name, &st, AT_SYMLINK_NOFOLLOW)) { e = errno; break; }
        if (!private_file(&st)) { e = EACCES; break; }
        if (n == MAX_NAMES) { e = EFBIG; break; }
        char **grown = g_try_realloc_n(items, n + 2, sizeof *items);
        if (!grown) { e = ENOMEM; break; }
        items = grown;
        items[n] = g_try_malloc(len - 4);
        if (!items[n]) { items[n] = NULL; e = ENOMEM; break; }
        memcpy(items[n], name, len - 4);
        items[++n] = NULL;
    }
    if (stream) closedir(stream);
    e = finish_session_io(entered, dir, -1, e);
    if (e) g_strfreev(items);
    else { if (n > 1) qsort(items, n, sizeof(*items), compare_names); *names = items; *count = n; }
    return e;
}
