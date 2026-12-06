/* Versioned session checkpoints, independent of edit's screen and buffers.
 * json-glib handles JSON; byte-counted recovery buffers use canonical base64.
 * The directory is locked for each operation, never by a background service;
 * the window recording a session holds its owner lock for as long as it does. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "edit-layout.h"
#include "edit-session.h"
#include <json-glib/json-glib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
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
#define SESSION_SUFFIX ".json"
#define SESSION_VERSION 1
/* ".NAME.owner": a name never starts with '.', so it is never a session. */
#define OWNER_PREFIX "."
#define OWNER_SUFFIX ".owner"
#define FILENAME_SIZE (EDIT_SESSION_MAX_NAME + sizeof OWNER_PREFIX OWNER_SUFFIX)

static int valid_name(const char *s)
{
    if (!s || !*s || *s == '.' || strlen(s) > EDIT_SESSION_MAX_NAME ||
        !g_utf8_validate(s, -1, NULL)) return 0;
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

/* Traverse from a directory fd without following any component symlinks.
 * Existing home/.local/state may have normal readable modes; the application
 * directories must be private. All opens/mkdirs run with the user's fsuid. */
static int descend(int fd, const char *part, int create, int private, int *out)
{
    int next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (next < 0 && errno == ENOENT && create) {
        if (mkdirat(fd, part, 0700) && errno != EEXIST) return errno;
        if (fsync(fd)) return errno;
        next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    }
    if (next < 0) return errno;
    struct stat st;
    int e = 0;
    if (fstat(next, &st)) e = errno;
    else if (st.st_uid != EDIT_USER || (st.st_mode & 0022) ||
             (private && (st.st_mode & 0777) != 0700)) e = EACCES;
    if (e) close(next); else *out = next;
    return e;
}

static int session_directory(int create, int *out)
{
    const char *home = NULL;
    if (getuid() == EDIT_USER) home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(EDIT_USER);
        if (!pw) return ENOENT;
        home = pw->pw_dir;
    }
    if (!home || home[0] != '/' || strlen(home) >= MAX_PATH) return EINVAL;
    char path[MAX_PATH];
    strcpy(path, home);
    /* Ancestors need only search permission (a 0711 parent is fine): walk
     * them with O_PATH, then open the home itself for reading. */
    int fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno;
    int e = 0;
    char *save = NULL;
    for (char *part = strtok_r(path, "/", &save); part; part = strtok_r(NULL, "/", &save)) {
        if (!strcmp(part, ".") || !strcmp(part, "..")) { e = EINVAL; break; }
        int next = openat(fd, part, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) { e = errno; break; }
        close(fd);
        fd = next;
    }
    if (!e) {
        int next = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (next < 0) e = errno;
        else { close(fd); fd = next; }
    }
    if (!e) {
        struct stat st;
        if (fstat(fd, &st)) e = errno;
        else if (st.st_uid != EDIT_USER || (st.st_mode & 0022)) e = EACCES;
    }
    const char *parts[] = {".local", "state", "locachy", "edit", "sessions"};
    for (size_t i = 0; !e && i < sizeof(parts) / sizeof(parts[0]); i++) {
        int next = -1;
        e = descend(fd, parts[i], create, i >= 2, &next);
        if (!e) { close(fd); fd = next; }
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
 * (its owner, edit_session_own), so the wait on its own lock is a reader's.
 * Files are accessed as the user (file_as_user) from here until unlock_file,
 * also when this fails. */
static int locked_file(int create, const char *file, int exclusive, int *dir, int *lock)
{
    char lockname[FILENAME_SIZE + 8];
    file_as_user(1);
    *lock = -1;
    if (snprintf(lockname, sizeof lockname, ".%s.lock", file) >= (int)sizeof lockname) return ENAMETOOLONG;
    int e = session_directory(create, dir);
    if (!e && (*lock = lock_file(*dir, lockname, exclusive ? LOCK_EX : LOCK_SH)) < 0) {
        e = errno;
        close(*dir);
        *dir = -1;
    }
    return e;
}

static void unlock_file(int dir, int lock)
{
    if (lock >= 0) close(lock);
    if (dir >= 0) close(dir);
    file_as_user(0);
}

static int regular_file(int fd, struct stat *st)
{
    if (fstat(fd, st)) return errno;
    if (!private_file(st)) return EACCES;
    if (st->st_size <= 0) return EINVAL;
    if ((uint64_t)st->st_size > EDIT_SESSION_MAX_FILE) return EFBIG;
    return 0;
}

static int read_checkpoint(int dir, const char *name, char **out, size_t *length, int writing)
{
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    struct stat st;
    int e = regular_file(fd, &st);
    if (!e && writing && !(st.st_mode & S_IWUSR)) e = EACCES;
    char *data = NULL;
    size_t n = 0;
    if (!e) {
        n = (size_t)st.st_size;
        data = malloc(n + 1);
        if (!data) e = ENOMEM;
    }
    size_t at = 0;
    while (!e && at < n) {
        ssize_t got = read(fd, data + at, n - at);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { e = got ? errno : EIO; break; }
        at += (size_t)got;
    }
    if (!e) {
        char extra;
        ssize_t got;
        do got = read(fd, &extra, 1); while (got < 0 && errno == EINTR);
        if (got) e = got < 0 ? errno : EFBIG;
    }
    if (close(fd) && !e) e = errno;
    if (e) free(data);
    else { data[n] = 0; *out = data; *length = n; }
    return e;
}

static int valid_layout(const char *s, size_t spaces)
{
    if (!s || !*s || strlen(s) > MAX_LAYOUT || !spaces || spaces > EDIT_SESSION_MAX_SPACES) return 0;
    struct edit_layout tmp = {0};
    int ok = edit_layout_decode(&tmp, s, (int)spaces) == 0;
    edit_layout_free(&tmp);
    return ok;
}

static int bit(int n) { return n == 0 || n == 1; }

static int validate(const struct edit_session_state *s)
{
    if (!s || (s->ndocuments && !s->documents) || s->ndocuments > EDIT_SESSION_MAX_DOCUMENTS ||
        !s->spaces || !s->nspaces || s->nspaces > EDIT_SESSION_MAX_SPACES ||
        s->active < 0 || (size_t)s->active >= s->nspaces || !bit(s->sidebar) ||
        s->sidebar_width < 0 || s->sidebar_width > MAX_SIDEBAR_WIDTH || !valid_layout(s->layout, s->nspaces)) return EINVAL;
    size_t total = 0, tabs = 0;
    unsigned char used[EDIT_SESSION_MAX_DOCUMENTS] = {0};
    for (size_t i = 0; i < s->ndocuments; i++) {
        const struct edit_session_document *d = s->documents + i;
        if (d->path && *d->path && (d->path[0] != '/' || strlen(d->path) >= MAX_PATH ||
            !g_utf8_validate(d->path, -1, NULL))) return EINVAL;
        if (!bit(d->modified) || !bit(d->readonly) || d->format.encoding < 0 || d->format.encoding >= ENC_COUNT ||
            !bit(d->format.bom) || d->format.eol < EOL_LF || d->format.eol > EOL_CR ||
            d->length > MAX_POSITION) return EINVAL;
        size_t base = strnlen(d->base, sizeof d->base);
        if (base == sizeof d->base || (base && (base != 2 * DIGEST_SIZE || !d->modified || !d->path || !*d->path)))
            return EINVAL;
        for (size_t k = 0; k < base; k++)
            if (!((d->base[k] >= '0' && d->base[k] <= '9') || (d->base[k] >= 'a' && d->base[k] <= 'f'))) return EINVAL;
        if (d->modified || !d->path || !*d->path) {
            if ((!d->text && d->length) || d->length > EDIT_SESSION_MAX_BUFFER ||
                d->length > EDIT_SESSION_MAX_TEXT - total) return EFBIG;
            total += d->length;
        }
    }
    for (size_t i = 0; i < s->nspaces; i++) {
        const struct edit_session_space *sp = s->spaces + i;
        if ((sp->ntabs && !sp->tabs) || sp->ntabs > EDIT_SESSION_MAX_TABS - tabs ||
            (sp->ntabs ? (sp->current < 0 || (size_t)sp->current >= sp->ntabs) : sp->current != -1)) return EINVAL;
        tabs += sp->ntabs;
        for (size_t j = 0; j < sp->ntabs; j++) {
            const struct edit_session_view *v = sp->tabs + j;
            if (v->document < 0 || (size_t)v->document >= s->ndocuments ||
                v->cursor > s->documents[v->document].length || v->anchor > s->documents[v->document].length ||
                v->top > MAX_POSITION || v->left < 0 || v->left > (int)MAX_POSITION ||
                v->sub < 0 || v->sub > (int)MAX_POSITION || !bit(v->wrap) || !bit(v->numbers) ||
                (v->font_px && (v->font_px < 12 || v->font_px > MAX_FONT_PX))) return EINVAL;
            for (size_t k = 0; k < j; k++)
                if (sp->tabs[k].document == v->document) return EINVAL;
            used[v->document] = 1;
        }
    }
    for (size_t i = 0; i < s->ndocuments; i++) if (!used[i]) return EINVAL;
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
#define OFF(type, member) offsetof(struct edit_session_##type, member)
static const struct session_field view_fields[] = {
    {.key = "document", .type = J_DOCUMENT, .offset = OFF(view, document)},
    {.key = "cursor", .type = J_SIZE, .offset = OFF(view, cursor), .max = MAX_POSITION},
    {.key = "anchor", .type = J_SIZE, .offset = OFF(view, anchor), .max = MAX_POSITION},
    {.key = "top", .type = J_SIZE, .offset = OFF(view, top), .max = MAX_POSITION},
    {.key = "left", .type = J_INT, .offset = OFF(view, left), .max = MAX_POSITION},
    {.key = "sub", .type = J_INT, .offset = OFF(view, sub), .max = MAX_POSITION},
    {.key = "wrap", .type = J_BOOL, .offset = OFF(view, wrap)},
    {.key = "numbers", .type = J_BOOL, .offset = OFF(view, numbers)},
    {.key = "font_px", .type = J_INT, .offset = OFF(view, font_px), .max = MAX_FONT_PX},
};
static const struct session_field space_fields[] = {
    {.key = "current", .type = J_INT, .offset = OFF(space, current), .min = -1, .max = EDIT_SESSION_MAX_TABS - 1},
    {.key = "tabs", .type = J_TABS, .offset = OFF(space, tabs), .max = EDIT_SESSION_MAX_TABS,
     .element = view_fields, .nfields = G_N_ELEMENTS(view_fields), .elem_size = sizeof(struct edit_session_view),
     .count_offset = OFF(space, ntabs)},
};
static const struct session_field document_fields[] = {
    {.key = "path", .type = J_PATH, .offset = OFF(document, path), .max = MAX_PATH - 1},
    {.key = "length", .type = J_SIZE, .offset = OFF(document, length), .max = MAX_POSITION},
    {.key = "encoding", .type = J_INT, .offset = OFF(document, format.encoding), .max = ENC_COUNT - 1},
    {.key = "bom", .type = J_BOOL, .offset = OFF(document, format.bom)},
    {.key = "eol", .type = J_INT, .offset = OFF(document, format.eol), .min = EOL_LF, .max = EOL_CR},
    {.key = "modified", .type = J_BOOL, .offset = OFF(document, modified)},
    {.key = "readonly", .type = J_BOOL, .offset = OFF(document, readonly)},
    {.key = "base", .type = J_HEX, .offset = OFF(document, base), .min = 2 * DIGEST_SIZE, .max = 2 * DIGEST_SIZE},
    {.key = "data", .type = J_DATA},
};
static const struct session_field root_fields[] = {
    {.key = "version", .type = J_VERSION, .min = SESSION_VERSION, .max = SESSION_VERSION},
    {.key = "clean", .type = J_CLEAN, .offset = OFF(state, recovered)},
    {.key = "active", .type = J_INT, .offset = OFF(state, active), .max = EDIT_SESSION_MAX_SPACES - 1},
    {.key = "sidebar", .type = J_BOOL, .offset = OFF(state, sidebar)},
    {.key = "sidebar_width", .type = J_INT, .offset = OFF(state, sidebar_width), .max = MAX_SIDEBAR_WIDTH},
    {.key = "layout", .type = J_STRING, .offset = OFF(state, layout), .max = MAX_LAYOUT},
    {.key = "documents", .type = J_DOCUMENTS, .offset = OFF(state, documents), .max = EDIT_SESSION_MAX_DOCUMENTS,
     .element = document_fields, .nfields = G_N_ELEMENTS(document_fields), .elem_size = sizeof(struct edit_session_document),
     .count_offset = OFF(state, ndocuments)},
    {.key = "spaces", .type = J_ARRAY, .offset = OFF(state, spaces), .max = EDIT_SESSION_MAX_SPACES,
     .element = space_fields, .nfields = G_N_ELEMENTS(space_fields), .elem_size = sizeof(struct edit_session_space),
     .count_offset = OFF(state, nspaces)},
};
static const struct session_field selection_fields[] = {
    {.key = "version", .type = J_VERSION, .min = SESSION_VERSION, .max = SESSION_VERSION},
    {.key = "name", .type = J_STRING, .max = EDIT_SESSION_MAX_NAME},
};
#undef OFF

struct session_json_budget { size_t text, tabs, documents; };

static int session_json_data(JsonObject *o, const char *key, JsonNode *n, struct edit_session_document *d,
                             enum session_json_direction direction, size_t *total)
{
    int stores_text = d->modified || !d->path || !*d->path;
    if (direction == SESSION_WRITE) {
        char *encoded = stores_text ? g_base64_encode((const guchar *)(d->text ? d->text : ""), d->length) : NULL;
        if (encoded) json_object_set_string_member(o, key, encoded);
        else json_object_set_null_member(o, key);
        g_free(encoded);
        return 0;
    }
    if (!stores_text) return JSON_NODE_HOLDS_NULL(n) ? 0 : EINVAL;
    if (d->length > EDIT_SESSION_MAX_BUFFER || d->length > EDIT_SESSION_MAX_TEXT - *total) return EFBIG;
    *total += d->length;
    const char *encoded = JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ?
                          json_node_get_string(n) : NULL;
    if (!encoded || strlen(encoded) != 4 * ((d->length + 2) / 3)) return EINVAL;
    gsize len;
    guchar *bytes = g_base64_decode(encoded, &len);
    char *canonical = g_base64_encode(bytes, len);
    int e = len == d->length && !strcmp(encoded, canonical) ? 0 : EINVAL;
    g_free(canonical);
    if (!e) {
        d->text = malloc(len + 1);
        if (!d->text) e = ENOMEM;
        else { memcpy(d->text, bytes, len); d->text[len] = 0; }
    }
    g_free(bytes);
    return e;
}

static int session_json_record(JsonObject *o, const struct session_field *fields, size_t count, void *record,
                               enum session_json_direction direction, struct session_json_budget *budget)
{
    int reading = direction == SESSION_READ;
    if (!o || (reading && json_object_get_size(o) != count)) return EINVAL;
    for (size_t i = 0; reading && i < count; i++)
        if (!json_object_has_member(o, fields[i].key)) return EINVAL;
    for (size_t i = 0; i < count; i++) {
        const struct session_field *f = fields + i;
        const char *key = f->key;
        void *p = (char *)record + f->offset;
        JsonNode *n = reading ? json_object_get_member(o, key) : NULL;
        if (f->element) {
            /* Check the whole record's array shapes before allocating any child records. */
            if (reading && (!JSON_NODE_HOLDS_ARRAY(n) || json_array_get_length(json_node_get_array(n)) > f->max))
                return EINVAL;
        } else if (f->type == J_DATA) {
            int e = session_json_data(o, key, n, record, direction, &budget->text);
            if (e) return e;
        } else if (f->type == J_BOOL || f->type == J_CLEAN) {
            int invert = f->type == J_CLEAN;
            if (reading) {
                if (!JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_BOOLEAN) return EINVAL;
                *(int *)p = json_node_get_boolean(n) ^ invert;
            } else json_object_set_boolean_member(o, key, *(int *)p ^ invert);
        } else if (f->type <= J_SIZE) {
            if (reading) {
                if (!JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_INT64) return EINVAL;
                gint64 v = json_node_get_int(n);
                gint64 max = f->type == J_DOCUMENT ? (gint64)budget->documents - 1 : f->max;
                if (v < f->min || v > max) return EINVAL;
                if (f->type == J_SIZE) *(size_t *)p = (size_t)v;
                else if (f->type != J_VERSION) *(int *)p = (int)v;
            } else json_object_set_int_member(o, key, f->type == J_VERSION ? f->min :
                                             f->type == J_SIZE ? (gint64)*(size_t *)p : *(int *)p);
        } else if (reading) {
            if (f->type != J_STRING && JSON_NODE_HOLDS_NULL(n)) continue;
            const char *s = JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ?
                            json_node_get_string(n) : NULL;
            if (!s || (f->type == J_PATH && s[0] != '/')) return EINVAL;
            size_t len = strlen(s);
            if (len < (size_t)f->min || len > (size_t)f->max) return EINVAL;
            if (f->type == J_HEX) memcpy(p, s, len + 1);
            else if (!(*(char **)p = strdup(s))) return ENOMEM;
        } else {
            const char *s = f->type == J_HEX ? p : *(char **)p;
            if (s && (*s || f->type == J_STRING)) json_object_set_string_member(o, key, s);
            else json_object_set_null_member(o, key);
        }
    }
    for (size_t i = 0; i < count; i++) {
        const struct session_field *f = fields + i;
        if (!f->element) continue;
        void *slot = (char *)record + f->offset;
        size_t *len = (size_t *)((char *)record + f->count_offset);
        JsonArray *a;
        void *items;
        if (reading) {
            a = json_object_get_array_member(o, f->key);
            size_t n = json_array_get_length(a);
            if (f->type == J_DOCUMENTS) budget->documents = n;
            if (f->type == J_TABS) {
                if (n > EDIT_SESSION_MAX_TABS - budget->tabs) return EINVAL;
                budget->tabs += n;
            }
            items = calloc(n ? n : 1, f->elem_size);
            if (!items) return ENOMEM;
            /* Array pointer slots have different C types; don't alias them as void **. */
            memcpy(slot, &items, sizeof items);
            *len = n;
        } else {
            memcpy(&items, slot, sizeof items);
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

static int session_json_fields(JsonObject *o, const struct session_field *fields, size_t count, void *record,
                               enum session_json_direction direction)
{
    struct session_json_budget budget = {0};
    return session_json_record(o, fields, count, record, direction, &budget);
}

/* Reject duplicate keys rather than accepting the last interpretation. */
struct parse_check { GHashTable *objects; int duplicate; };
static void member_seen(JsonParser *parser, JsonObject *object, const char *member, gpointer data)
{
    (void)parser;
    struct parse_check *check = data;
    GHashTable *names = g_hash_table_lookup(check->objects, object);
    if (!names) {
        names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_hash_table_insert(check->objects, object, names);
    }
    if (!g_hash_table_add(names, g_strdup(member))) check->duplicate = 1;
}

static int session_json_decode(const char *data, size_t length, const struct session_field *fields, size_t count,
                               void *record)
{
    /* json-glib's string API is NUL-terminated. This format never emits NUL
     * escapes (buffer bytes are base64), so reject them before parsing rather
     * than accidentally validating only a truncated path/member/string. */
    if (memchr(data, 0, length) || !g_utf8_validate(data, (gssize)length, NULL)) return EINVAL;
    for (size_t i = 0; i + 6 <= length; i++) {
        if (memcmp(data + i, "\\u0000", 6)) continue;
        size_t preceding = 0;
        while (i > preceding && data[i - preceding - 1] == '\\') preceding++;
        if (!(preceding & 1)) return EINVAL;
    }
    JsonParser *parser = json_parser_new();
    json_parser_set_strict(parser, TRUE);
    struct parse_check check = {g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_unref), 0};
    g_signal_connect(parser, "object-member", G_CALLBACK(member_seen), &check);
    int e = EINVAL;
    if (json_parser_load_from_data(parser, data, (gssize)length, NULL) && !check.duplicate) {
        JsonNode *root = json_parser_get_root(parser);
        if (root && JSON_NODE_HOLDS_OBJECT(root))
            e = session_json_fields(json_node_get_object(root), fields, count, record, SESSION_READ);
    }
    g_hash_table_unref(check.objects);
    g_object_unref(parser);
    return e;
}

static int decode(const char *data, size_t length, struct edit_session_state *s)
{
    int e = session_json_decode(data, length, root_fields, G_N_ELEMENTS(root_fields), s);
    if (!e) e = validate(s);
    if (e) edit_session_free(s);
    return e;
}

static int session_json_encode(const struct session_field *fields, size_t count, void *record,
                               char **data, size_t *length)
{
    JsonObject *o = json_object_new();
    JsonNode *root = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(root, o);
    int e = session_json_fields(o, fields, count, record, SESSION_WRITE);
    char *bytes = e ? NULL : json_to_string(root, FALSE);
    json_node_free(root);
    if (e || !bytes) return e ? e : ENOMEM;
    size_t n = strlen(bytes);
    if (n > EDIT_SESSION_MAX_FILE) { g_free(bytes); return EFBIG; }
    *data = bytes;
    *length = n;
    return 0;
}

static int encode(const struct edit_session_state *s, int clean, char **data, size_t *length)
{
    int e = validate(s);
    if (e || !bit(clean)) return e ? e : EINVAL;
    struct edit_session_state snapshot = *s;
    snapshot.recovered = !clean;
    return session_json_encode(root_fields, G_N_ELEMENTS(root_fields), &snapshot, data, length);
}

static void temporary_name(char out[80], const char *kind)
{
    snprintf(out, 80, ".%s-%lu-%08x%08x", kind, (unsigned long)getpid(), g_random_int(), g_random_int());
}

/* A new private file ".KIND-..." in DIR, its name in NAME: the descriptor,
 * or -1 with errno (EEXIST when 32 random names were all taken). */
static int create_temporary(int dir, const char *kind, char name[80])
{
    int fd = -1;
    for (int tries = 0; tries < 32; tries++) {
        temporary_name(name, kind);
        fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    return fd;
}

/* A new temporary (create_temporary) holding DATA, private and synced: 0 or
 * an errno. *CREATED is set once the file exists; the caller removes it. */
static int write_temporary(int dir, const char *kind, char name[80], const char *data, size_t length,
                           int *created)
{
    int fd = create_temporary(dir, kind, name);
    if (fd < 0) return errno;
    *created = 1;
    size_t at = 0;
    int e = 0;
    while (at < length) {
        ssize_t put = write(fd, data + at, length - at);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) { e = put ? errno : EIO; break; }
        at += (size_t)put;
    }
    if (!e && fchmod(fd, 0600)) e = errno;
    if (!e && fsync(fd)) e = errno;
    if (close(fd) && !e) e = errno;
    return e;
}

static int atomic_write(int dir, const char *name, const char *data, size_t length,
                        const char *previous, size_t previous_length)
{
    char temp[80] = "", backup[80] = "";
    int written = 0, have_backup = 0;
    int e = write_temporary(dir, "checkpoint", temp, data, length, &written);
    if (!written) return e;
    if (!e && previous) {
        e = write_temporary(dir, "previous", backup, previous, previous_length, &have_backup);
        if (!e && fsync(dir)) e = errno;
    }
    int renamed = 0;
    if (!e) {
        if (renameat(dir, temp, dir, name)) e = errno;
        else renamed = 1;
    }
    if (!e && fsync(dir)) e = errno;
    if (e && renamed) {
        /* A directory-sync error must not turn a reported failed save into
         * loss of the last valid checkpoint. Keep the backup if rollback
         * itself fails; never unlink the only remaining old copy. */
        if (have_backup) {
            if (!renameat(dir, backup, dir, name)) { have_backup = 0; (void)fsync(dir); }
            else return e;
        } else { (void)unlinkat(dir, name, 0); (void)fsync(dir); }
    }
    (void)unlinkat(dir, temp, 0);
    if (have_backup) { (void)unlinkat(dir, backup, 0); (void)fsync(dir); }
    return e;
}

static int save_session(const char *name, const struct edit_session_state *state, int clean, int create)
{
    char namebuf[FILENAME_SIZE];
    int e = filename(name, "", SESSION_SUFFIX, namebuf);
    char *data = NULL;
    size_t length;
    if (!e) e = encode(state, clean, &data, &length);
    if (e) return e;
    int dir = -1, lock = -1;
    e = locked_file(1, namebuf, 1, &dir, &lock);
    char *previous = NULL;
    size_t previous_length = 0;
    if (!e && create) {
        struct stat st;
        if (!fstatat(dir, namebuf, &st, AT_SYMLINK_NOFOLLOW)) e = EEXIST;
        else if (errno != ENOENT) e = errno;
    }
    if (!e) {
        e = read_checkpoint(dir, namebuf, &previous, &previous_length, 1);
        if (e == ENOENT) e = 0;
        else if (!e) {
            struct edit_session_state old = {0};
            e = decode(previous, previous_length, &old);
            edit_session_free(&old);
        }
    }
    if (!e) e = atomic_write(dir, namebuf, data, length, previous, previous_length);
    free(previous);
    unlock_file(dir, lock);
    g_free(data);
    return e;
}

int edit_session_save(const char *name, const struct edit_session_state *state, int clean)
{
    return save_session(name, state, clean, 0);
}

int edit_session_create(const char *name, const struct edit_session_state *state, int clean)
{
    return save_session(name, state, clean, 1);
}

int edit_session_load(const char *name, struct edit_session_state *state)
{
    if (!state) return EINVAL;
    char namebuf[FILENAME_SIZE];
    int e = filename(name, "", SESSION_SUFFIX, namebuf);
    if (e) return e;
    int dir = -1, lock = -1;
    char *data = NULL;
    size_t n = 0;
    e = locked_file(0, namebuf, 0, &dir, &lock);
    if (!e) e = read_checkpoint(dir, namebuf, &data, &n, 0);
    unlock_file(dir, lock);
    struct edit_session_state loaded = {0};
    if (!e) e = decode(data, n, &loaded);
    free(data);
    if (!e) { edit_session_free(state); *state = loaded; }
    return e;
}

int edit_session_remove(const char *name)
{
    char namebuf[FILENAME_SIZE];
    int e = filename(name, "", SESSION_SUFFIX, namebuf);
    if (e) return e;
    int dir = -1, lock = -1;
    e = locked_file(0, namebuf, 1, &dir, &lock);
    if (!e) {
        struct stat st;
        if (fstatat(dir, namebuf, &st, AT_SYMLINK_NOFOLLOW)) e = errno;
        else if (!private_file(&st)) e = EACCES;
        else {
            char removed[80];
            int fd = create_temporary(dir, "removed", removed);
            if (fd < 0) e = errno;
            else {
                close(fd);
                if (renameat(dir, namebuf, dir, removed)) e = errno;
                else if (fsync(dir)) {
                    e = errno;
                    if (renameat(dir, removed, dir, namebuf)) {
                        /* Keep the last copy if a failing filesystem also
                         * rejects rollback. Never unlink it on error. */
                        unlock_file(dir, lock);
                        return e;
                    }
                    (void)fsync(dir);
                }
                /* The synced rename already made the removal durable.
                 * Cleanup cannot turn a successful removal into failure. */
                (void)unlinkat(dir, removed, 0);
                (void)fsync(dir);
            }
        }
    }
    unlock_file(dir, lock);
    return e;
}

/* The owner's claim for the process's lifetime (lock_file, without waiting). */
int edit_session_own(const char *name, int *fd)
{
    if (!fd) return EINVAL;
    *fd = -1;
    char lockname[FILENAME_SIZE];
    int e = filename(name, OWNER_PREFIX, OWNER_SUFFIX, lockname);
    if (e) return e;
    file_as_user(1);
    int dir = -1, owner = -1;
    e = session_directory(1, &dir);
    if (!e && (owner = lock_file(dir, lockname, LOCK_EX | LOCK_NB)) < 0) e = errno == EWOULDBLOCK ? EBUSY : errno;
    if (dir >= 0) close(dir);
    file_as_user(0);
    if (!e) *fd = owner;
    return e;
}

void edit_session_disown(int fd)
{
    if (fd < 0) return;
    (void)flock(fd, LOCK_UN);
    close(fd);
}

static int decode_selection(const char *data, size_t length, char **out)
{
    if (length > 1024) return EINVAL;
    char *name = NULL;
    int e = session_json_decode(data, length, selection_fields, G_N_ELEMENTS(selection_fields), &name);
    if (!e && !valid_name(name)) e = EINVAL;
    if (e) free(name); else *out = name;
    return e;
}

int edit_session_selected(char **name)
{
    if (!name) return EINVAL;
    *name = NULL;
    int dir = -1, lock = -1;
    int e = locked_file(0, ".selected", 0, &dir, &lock);
    char *data = NULL;
    size_t length = 0;
    if (!e) e = read_checkpoint(dir, ".selected", &data, &length, 0);
    unlock_file(dir, lock);
    if (!e) e = decode_selection(data, length, name);
    free(data);
    return e;
}

int edit_session_select(const char *name)
{
    if (!name) name = "default";
    if (!valid_name(name)) return EINVAL;
    char *data, *selected = (char *)name;
    size_t length;
    int e = session_json_encode(selection_fields, G_N_ELEMENTS(selection_fields), &selected, &data, &length);
    if (e) return e;
    int dir = -1, lock = -1;
    e = locked_file(1, ".selected", 1, &dir, &lock);
    char *previous = NULL, *old_name = NULL;
    size_t old_length = 0;
    if (!e) {
        e = read_checkpoint(dir, ".selected", &previous, &old_length, 1);
        if (e == ENOENT) e = 0;
        else if (!e) e = decode_selection(previous, old_length, &old_name);
    }
    if (!e) e = atomic_write(dir, ".selected", data, length, previous, old_length);
    free(previous);
    free(old_name);
    unlock_file(dir, lock);
    g_free(data);
    return e;
}

void edit_session_list_free(char **names, size_t count)
{
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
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
    file_as_user(1);
    int dir = -1;
    int e = session_directory(0, &dir); /* reading the names takes no lock */
    if (e == ENOENT) { file_as_user(0); return 0; }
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
        char **grown = realloc(items, (n + 1) * sizeof(*items));
        if (!grown) { e = ENOMEM; break; }
        items = grown;
        items[n] = strdup(name);
        if (!items[n]) { e = ENOMEM; break; }
        n++;
    }
    if (stream) closedir(stream);
    if (dir >= 0) close(dir);
    file_as_user(0);
    if (e) edit_session_list_free(items, n);
    else { if (n > 1) qsort(items, n, sizeof(*items), compare_names); *names = items; *count = n; }
    return e;
}
