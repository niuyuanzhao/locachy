/* Saved layouts are selected by the whole connected display set. */
#ifndef LOCACHY_MONITOR_PROFILE_H
#define LOCACHY_MONITOR_PROFILE_H
#include "base.h"
#ifndef MONITOR_PROFILES_CONF
#define MONITOR_PROFILES_CONF "/etc/locachy/monitor-profiles.conf"
#endif
#define MONITOR_PROFILE_MAX 32
struct monitor_identity {
    char connector[64];
    char fingerprint[65]; /* raw EDID hash, else connector identity */
};
struct monitor_profile_entry {
    struct monitor_identity identity;
    struct monitor_conf conf;
};
/* The same host sysfs identity is used by settings, KMS and the controller.
 * No EDID interpretation: only the kernel-provided bytes are hashed. */
void monitor_identity_sysfs(const char *connector, struct monitor_identity *out);
int monitor_profiles_select(const struct monitor_identity *connected, int n);
int monitor_profiles_select_sysfs(void);
int monitor_profiles_connected(struct monitor_identity *out, int max);
int monitor_profiles_save(const struct monitor_profile_entry *entries, int n);
int monitor_profiles_set_transform(const char *connector, int transform);
/* Cached sysfs attributes only; no DRM device opens or connector probing.
 * Visit receives the sysfs entry and unqualified connector name; nonzero
 * stops iteration. A NULL card visits all cards; NULL visit only counts.
 * Returns connected entries seen, or -1 if the directory could not be opened. */
int drm_connected_each(const char *root, const char *card,
                       int (*visit)(const char *entry, const char *name, void *arg), void *arg);
#endif
