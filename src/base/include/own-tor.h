/* A container's own bundled Tor (base/own-tor.c): whether its configuration
 * grants it, and its SOCKS port, as link/locachy-app's own_tor_supported and
 * own_tor_port take them. */
#ifndef LOCACHY_OWN_TOR_H
#define LOCACHY_OWN_TOR_H

#define OWN_TOR_DEFAULT_PORT 9150 /* own_tor_port empty or not there */

/* The port own_tor_port="value" names: empty, OWN_TOR_DEFAULT_PORT; else
 * 1-65535 written without a leading zero, never full-system Tor's SocksPort
 * 9050. 0 when value is no such port. */
int own_tor_port(const char *value);

/* 1 when the container configuration at path grants its own bundled Tor:
 * own_tor="1" beside network="1" and tor="1", an absolute command, and an
 * own_tor_port that is a port (own_tor_port); read with conf_read. 0 when it
 * does not, or the file cannot be read. No package or program name grants it. */
int own_tor_supported(const char *path);

/* 1 when rc.conf currently enables full-system Tor (non-empty service_tor). */
int own_tor_service_on(void);

/* 1 when container `name` (not yet populated at `events_path` when non-NULL,
 * configured at `conf_dir/name.conf`) grants own bundled Tor and full-system
 * Tor is currently off. */
int own_tor_needed(const char *conf_dir, const char *events_path, const char *name);

#endif
