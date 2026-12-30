#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "file-io.h"
#include "peers.h"

int base_peer_open(int parent, const char *name, int directory)
{
    int fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (directory ? O_DIRECTORY : 0));
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0 && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
        st.st_uid == geteuid() && !(st.st_mode & 077)) return fd;
    close(fd);
    errno = EACCES;
    return -1;
}

int base_peer_mkdir(int parent, const char *name)
{
    if (mkdirat(parent, name, 0700) < 0 && errno != EEXIST) return -1;
    return base_peer_open(parent, name, 1);
}

int base_peer_records_open(const char *store)
{
    int root = base_peer_open(AT_FDCWD, store, 1);
    if (root < 0) return -1;
    int dir = base_peer_open(root, "peers", 1);
    base_close(root);
    return dir;
}

static int peer_records_watch(int dir)
{
    char path[sizeof "/proc/self/fd/" + 3 * sizeof dir];
    snprintf(path, sizeof path, "/proc/self/fd/%d", dir);
    const struct base_watch_spec spec = { path, IN_ONLYDIR | IN_ATTRIB | IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_TO |
        IN_MOVED_FROM | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF };
    return base_inotify_open(&spec, 1, NULL);
}

int base_peer_watch_update(int dir, int *records, int *watch)
{
    struct stat old, current;
    if (dir >= 0 && *watch >= 0 && fstat(*records, &old) == 0 && fstat(dir, &current) == 0 &&
        old.st_dev == current.st_dev && old.st_ino == current.st_ino) {
        close(dir);
        return 0;
    }
    base_close(*records);
    base_close(*watch);
    *watch = dir < 0 ? -1 : peer_records_watch(dir);
    if (*watch < 0) base_close(dir);
    *records = *watch < 0 ? -1 : dir;
    return *watch < 0 ? -1 : 1;
}

static const char lower_hex[] = "0123456789abcdef";

int base_peer_id_valid(const char *id)
{
    size_t n = id ? strspn(id, lower_hex) : 0;
    return n >= 16 && n < BASE_PEER_ID_SIZE && !id[n];
}

int base_peer_file_id(const char *file, char id[BASE_PEER_ID_SIZE])
{
    size_t n = strspn(file, lower_hex);
    if (n < 16 || n >= BASE_PEER_ID_SIZE || strcmp(file + n, ".json")) return -1;
    memcpy(id, file, n);
    id[n] = '\0';
    return 0;
}

int base_inotify_watch_lost(const struct inotify_event *ev, const char *filename, int *changed)
{
    int lost = !!(ev->mask & (IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF | IN_Q_OVERFLOW));
    if (changed && (lost || !filename || (ev->len && !strcmp(ev->name, filename)))) *changed = 1;
    return lost;
}

#ifdef CONFIG_JSONC
#include "json-helpers.h"

int base_peer_record_read(int dir, const char *file, const char *id,
                         enum base_peer_credential kind, struct base_peer_record *out,
                         uint8_t *key, size_t key_size)
{
    static const struct { const char *name; unsigned bit; } known_scopes[] = {
        { "extdisplay", BASE_PEER_EXTDISPLAY }, { "hid", BASE_PEER_HID },
        { "camera", BASE_PEER_CAMERA }, { "compute", BASE_PEER_COMPUTE },
        { "update", BASE_PEER_UPDATE },
    };
    static const char *const fields[] = { [BASE_PEER_PSK] = "extdisplay_psk_hex",
        [BASE_PEER_CLIENT_PIN] = "client_cert_sha256", [BASE_PEER_HOST_PIN] = "host_cert_sha256" };
    char text[32768 + 1];
    if (!base_peer_id_valid(id) || !key || (unsigned)kind >= sizeof fields / sizeof *fields ||
        key_size != (kind == BASE_PEER_PSK ? BASE_PEER_PSK_SIZE : 32)) { errno = EINVAL; return -1; }
    int fd = base_peer_open(dir, file, 0);
    if (fd < 0) return -1;
    ssize_t n = base_read_regular_fd(fd, text, sizeof text);
    base_close(fd);
    struct json_object *rec = n > 0 && !memchr(text, '\0', (size_t)n) ?
        jobj_parse_strict(text, (size_t)n, 16, 1) : NULL;
    explicit_bzero(text, sizeof text);
    if (!rec) { if (n >= 0) errno = EINVAL; return -1; }
    int ok = 0;
    struct base_peer_record data = {0};
    struct json_object *scopes = jobj_arr(rec, "scopes");
    const char *peer = jobj_str_strict(rec, "peer_id"), *name = jobj_str_strict(rec, "name");
    const char *secret = jobj_str_strict(rec, fields[kind]);
    size_t name_len = name ? strlen(name) : 0;
    if (!peer || strcmp(peer, id) || jobj_int_range(rec, "version", 1, 1, NULL) < 0 ||
        !name_len || name_len >= sizeof data.name || !base_utf8_valid(name, name_len) ||
        !secret || strspn(secret, lower_hex) != 2 * key_size || !scopes || !json_object_array_length(scopes)) goto done;
    for (size_t i = 0; i < name_len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || (kind == BASE_PEER_PSK && (c > 0x7e || name_len > 64))) goto done;
    }
    for (size_t i = 0; i < json_object_array_length(scopes); i++) {
        const char *scope = jobj_str_strict(json_object_array_get_idx(scopes, i), NULL);
        if (!scope) goto done;
        size_t k = 0;
        while (k < sizeof known_scopes / sizeof *known_scopes && strcmp(scope, known_scopes[k].name)) k++;
        if (k == sizeof known_scopes / sizeof *known_scopes) goto done;
        data.scopes |= known_scopes[k].bit;
    }
    if (kind == BASE_PEER_PSK) {
        static const char prefix[] = "locachy-peer-";
        const char *identity = jobj_str_strict(rec, "extdisplay_identity");
        if (!(data.scopes & BASE_PEER_EXTDISPLAY) || !identity ||
            strncmp(identity, prefix, sizeof prefix - 1) || strcmp(identity + sizeof prefix - 1, id)) goto done;
    }
    ok = base_hex_decode(secret, key, key_size) == 0;
    if (ok && out) {
        memcpy(data.name, name, name_len + 1);
        strcpy(data.id, id);
        *out = data;
    }
done:
    /* mTLS records may also contain the display PSK. Erase it for every reader. */
    jobj_cleanse_keys(rec, fields, sizeof fields / sizeof *fields);
    json_object_put(rec);
    if (!ok) errno = EINVAL;
    return ok ? 0 : -1;
}

static int peer_read_layout(int root, const char *id, enum base_peer_credential kind,
                            int client, struct base_peer_record *out, uint8_t *key, size_t key_size)
{
    char file[BASE_PEER_ID_SIZE + sizeof ".json"];
    int dir = base_peer_open(root, client ? "client" : "peers", 1);
    if (dir < 0) return -1;
    if (client) {
        int bundle = base_peer_open(dir, id, 1);
        base_close(dir);
        if (bundle < 0) return -1;
        dir = bundle;
        strcpy(file, "peer.json");
    } else snprintf(file, sizeof file, "%s.json", id);
    int rc = base_peer_record_read(dir, file, id, kind, out, key, key_size);
    base_close(dir);
    return rc;
}

int base_peer_lookup_store(const char *store, const char *peer_id, enum base_peer_credential kind,
                           int client_first, struct base_peer_record *out, uint8_t *key,
                           size_t key_size, int *from_client_dir)
{
    if (!base_peer_id_valid(peer_id)) { errno = EINVAL; return -1; }
    int root = base_peer_open(AT_FDCWD, store, 1), client = !!client_first;
    if (root < 0) return -1;
    int rc = peer_read_layout(root, peer_id, kind, client, out, key, key_size);
    if (rc < 0 && errno == ENOENT) {
        client = !client;
        rc = peer_read_layout(root, peer_id, kind, client, out, key, key_size);
    }
    base_close(root);
    if (rc == 0 && from_client_dir) *from_client_dir = client;
    return rc;
}

int base_peer_verify_record(int records, const char *id, enum base_peer_credential kind,
                            const uint8_t *expected_key, size_t key_size, struct base_peer_record *out)
{
    if (records < 0 || !base_peer_id_valid(id)) { errno = EINVAL; return -1; }
    char file[BASE_PEER_ID_SIZE + sizeof ".json"];
    snprintf(file, sizeof file, "%s.json", id);
    struct base_peer_record record;
    uint8_t key[32];
    int rc = base_peer_record_read(records, file, id, kind, &record, key, key_size);
    if (!rc && expected_key) {
        const volatile uint8_t *a = expected_key, *b = key;
        unsigned diff = 0;
        for (size_t i = 0; i < key_size; i++) diff |= a[i] ^ b[i];
        if (diff) { errno = EACCES; rc = -1; }
    }
    explicit_bzero(key, sizeof key);
    if (!rc && out) *out = record;
    return rc;
}
#endif
