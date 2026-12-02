/*
 * A container's own bundled Tor (own-tor.h): own_tor_supported, whether its
 * configuration grants it (own_tor="1"), read with the one NAME="VALUE"
 * reader, conf_read, never by package or program name; own_tor_port, the
 * SOCKS port its own_tor_port names, for that check and for the form that
 * sets it (packages).
 */
#include <stdio.h>
#include <string.h>

#include "base.h"
#include "own-tor.h"

struct own_tor {
    int network, tor, own_tor, command, port_ok;
};

int own_tor_port(const char *value)
{
    unsigned long port = 0;
    if (!value || value[0] == '\0') return OWN_TOR_DEFAULT_PORT;
    if (value[0] == '0') return 0;
    for (const char *p = value; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        port = port * 10 + (unsigned long)(*p - '0');
        if (port > 65535) return 0;
    }
    return port == 9050 ? 0 : (int)port;
}

static void own_tor_key(const char *name, const char *value, void *arg)
{
    struct own_tor *o = arg;
    if (strcmp(name, "network") == 0) {
        o->network = strcmp(value, "1") == 0;
    } else if (strcmp(name, "tor") == 0) {
        o->tor = strcmp(value, "1") == 0;
    } else if (strcmp(name, "own_tor") == 0) {
        o->own_tor = strcmp(value, "1") == 0;
    } else if (strcmp(name, "command") == 0) {
        o->command = value[0] == '/' && value[1] != '\0' && strchr(value, ' ') == NULL;
    } else if (strcmp(name, "own_tor_port") == 0) {
        o->port_ok = own_tor_port(value) != 0;
    }
}

int own_tor_supported(const char *path)
{
    struct own_tor o = { 0, 0, 0, 0, 1 };
    if (conf_read(path, own_tor_key, &o) < 0) {
        return 0;
    }
    return o.network && o.tor && o.own_tor && o.command && o.port_ok;
}

int own_tor_service_on(void)
{
    return rc_has("service_tor");
}

int own_tor_needed(const char *conf_dir, const char *events_path, const char *name)
{
    char path[512];
    if (!name || !name[0]) return 0;
    if (events_path && events_path[0] && cgroup_populated(events_path)) return 0;
    if (!conf_dir || !conf_dir[0]) return 0;
    int n = snprintf(path, sizeof path, "%s/%.63s.conf", conf_dir, name);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    if (!own_tor_supported(path)) return 0;
    return !own_tor_service_on();
}
