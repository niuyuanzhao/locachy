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
#include "net-util.h"

int own_tor_port(const char *value)
{
    if (!value || !*value) return OWN_TOR_DEFAULT_PORT;
    long long port = base_parse_uint(value, 1, 65535, 1);
    return port < 0 || port == 9050 ? 0 : (int)port;
}

int own_tor_supported(const char *path)
{
    struct base_container_conf c = { 0 };
    return base_container_conf_read(path, &c) == 0 && c.network && c.tor && c.own_tor &&
           c.command[0] == '/' && c.command[1] && !strchr(c.command, ' ') && own_tor_port(c.tor_port);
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
