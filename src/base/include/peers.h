#ifndef LOCACHY_PEERS_H
#define LOCACHY_PEERS_H

#include <stddef.h>
#include <stdint.h>

/* Store components must be private directories or regular files owned by euid.
 * Pass AT_FDCWD for the store root; all children are opened relative to their parent. */
int base_peer_open(int parent, const char *name, int directory);
int base_peer_mkdir(int parent, const char *name); /* Return an opened private directory. */
int base_peer_records_open(const char *store);
/* Watch a verified directory by fd, not a replacement path. */
/* Consume dir (freshly opened, or -1 with errno); replace the owned records fd
 * and watch together if the directory changed. Return 1 on replacement,
 * 0 if unchanged, or -1 with both fds closed. */
int base_peer_watch_update(int dir, int *records, int *watch);

#define BASE_PEER_ID_SIZE 33
#define BASE_PEER_PSK_SIZE 16
int base_peer_id_valid(const char *id);
int base_peer_file_id(const char *file, char id[BASE_PEER_ID_SIZE]);

enum base_peer_scope {
    BASE_PEER_EXTDISPLAY = 1u << 0, BASE_PEER_HID = 1u << 1,
    BASE_PEER_CAMERA = 1u << 2, BASE_PEER_COMPUTE = 1u << 3,
    BASE_PEER_UPDATE = 1u << 4
};
enum base_peer_credential { BASE_PEER_PSK, BASE_PEER_CLIENT_PIN, BASE_PEER_HOST_PIN };
struct base_peer_record {
    char id[BASE_PEER_ID_SIZE], name[128];
    unsigned scopes;
};
/* With json-c: bounded record read, exact id/version, scope and credential
 * checks. The caller owns the decoded key (16-byte PSK or 32-byte pin). */
int base_peer_record_read(int dir, const char *file, const char *id,
                         enum base_peer_credential kind, struct base_peer_record *out,
                         uint8_t *key, size_t key_size);
/* Try the preferred layout, then the other only for ENOENT. Return 0/-1. */
int base_peer_lookup_store(const char *store, const char *peer_id, enum base_peer_credential kind,
                           int client_first, struct base_peer_record *out, uint8_t *key,
                           size_t key_size, int *from_client_dir);
/* Recheck the authoritative record in the pinned peers directory only. An
 * absent, invalid or changed record fails (-1); on success returns 0. */
int base_peer_verify_record(int records, const char *id, enum base_peer_credential kind,
                            const uint8_t *expected_key, size_t key_size, struct base_peer_record *out);

struct inotify_event;
/* Return 1 on watch loss or overflow. Set *changed on loss or a matching
 * event (filename NULL means any event); never clear a previous change. */
int base_inotify_watch_lost(const struct inotify_event *ev, const char *filename, int *changed);

#endif
