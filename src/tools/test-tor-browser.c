/* The UI's bundled-Tor eligibility (own_tor_supported, base/own-tor.c): the
 * configuration's granted own_tor="1" (with network="1", tor="1", a command
 * and an own_tor_port that is a port), parsed as base/rc.c conf_read reads
 * it; never a package or program name. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "own-tor.h"

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

#define COMMON "network=\"1\"\ntor=\"1\"\ncommand=\"/usr/bin/some-browser\"\n"
int main(void)
{
    char path[] = "/tmp/own-tor-conf-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0);
    put(path, COMMON "own_tor=\"1\"\n");
    assert(own_tor_supported(path));
    put(path, "network=1\ntor=1 # comment\ncommand=/opt/other/launcher\nown_tor=1\nown_tor_port=9151\n");
    assert(own_tor_supported(path));
    put(path, COMMON "own_tor=\"0\"\nown_tor=\"1\"\n");
    assert(own_tor_supported(path));
    puts("PASS own Tor is offered for any app granted own_tor=\"1\", quoted or not, last key winning, any port but 9050");

    put(path, COMMON "package=\"tor-browser-bin\"\n");
    assert(!own_tor_supported(path));
    put(path, COMMON "own_tor=\"1\"\nown_tor=\"0\"\n");
    assert(!own_tor_supported(path));
    put(path, COMMON "own_tor=\"1\"\nnetwork=\"0\"\n");
    assert(!own_tor_supported(path));
    put(path, COMMON "own_tor=\"1\"\ntor=\"0\"\n");
    assert(!own_tor_supported(path));
    put(path, "network=\"1\"\ntor=\"1\"\nown_tor=\"1\"\n");
    assert(!own_tor_supported(path));
    static const char *const bad_ports[] = { "9050", "0", "09150", "65536", "abc", "123456789012345678901" };
    for (size_t i = 0; i < sizeof bad_ports / sizeof bad_ports[0]; i++) {
        char text[256];
        snprintf(text, sizeof text, COMMON "own_tor=\"1\"\nown_tor_port=\"%s\"\n", bad_ports[i]);
        put(path, text);
        assert(!own_tor_supported(path));
    }
    assert(unlink(path) == 0);
    assert(!own_tor_supported(path));
    puts("PASS no grant by package name; revoked, offline, system-Tor-only, commandless or bad-port configurations cannot offer own Tor");
    return 0;
}
