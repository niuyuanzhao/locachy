/* VM preset detection, URI handling, and local I/O; no compositor needed. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../base/include/base.h"
#undef CONTAINERS_CONF
#define CONTAINERS_CONF FIXTURE_CONF
#include "../base/open.c"
#include <assert.h>
#include <sys/socket.h>
#include <sys/stat.h>

extern int base_screenshot_save_rgb(const char *path, const uint32_t *pixels, size_t stride_px,
                                    uint32_t w, uint32_t h, char *saved_path, size_t saved_size);

static void put(const char *name, const char *text)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s.conf", CONTAINERS_CONF, name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

int main(void)
{
    assert(mkdir(CONTAINERS_CONF, 0755) == 0 || errno == EEXIST);
    put("vmbox", "vm=\"1\"\nvm_kind=\"custom\"\nvm_base=\"/var/tmp/base.qcow2\"\n");
    put("debian", "vm=\"1\"\nvm_kind=\"custom\"\n");
    put("debian-12", "vm=\"1\"\nvm_kind=\"custom\"\n");
    put("vmcomp", "vm=\"1\"\nvm_kind=\"compute\"\nvm_name=\"ubuntu-dev\"\n");
    put("vmcomp2", "vm=\"1\"\nvm_kind=\"compute\"\n");
    put("vmwin", "vm=\"1\"\nvm_kind=\"winmaint\"\n");
    put("vmcmd", "vm=\"1\"\nvm_kind=\"custom\"\ncommand=\"/usr/bin/vmlauncher\"\n");
    put("vmqemu", "vm=\"1\"\nvm_kind=\"custom\"\ncommand=\"/usr/bin/qemu-system-x86_64\"\n");
    put("plain", "command=\"/usr/bin/plainapp\"\n");
    put("qemuapp", "command=\"/usr/bin/qemu\"\n");
    assert(open_vm("vmbox") && open_vm("vmcomp") && open_vm("vmwin") && open_vm("vmcmd"));
    assert(!open_vm("plain") && !open_vm("none") && !open_vm("../vmbox"));
    puts("PASS open_vm reads the managed VM preset flag");

    /* URI normalization and scheme filtering (open_normalize, open_type). */
    char norm[256], type[OPEN_TYPE];
    assert(open_normalize("file:///tmp/a", norm, sizeof norm) == 0 && !strcmp(norm, "/tmp/a"));
    assert(open_normalize("FILE:///tmp/a%20b", norm, sizeof norm) == 0 && !strcmp(norm, "/tmp/a b"));
    assert(open_normalize("file://localhost/tmp/a", norm, sizeof norm) == 0 && !strcmp(norm, "/tmp/a"));
    assert(open_normalize("FILE://LOCALHOST/tmp/a", norm, sizeof norm) == 0 && !strcmp(norm, "/tmp/a"));
    assert(open_normalize("file:/etc/shadow", norm, sizeof norm) < 0);
    assert(open_normalize("FILE:/etc/passwd", norm, sizeof norm) < 0);
    assert(open_normalize("file://otherhost/tmp/a", norm, sizeof norm) < 0);
    assert(open_normalize("file:///tmp/a%00b", norm, sizeof norm) < 0);
    assert(open_type("https://example.org/x", type, sizeof type) == 0 &&
           !strcmp(type, "x-scheme-handler/https"));
    assert(open_type("javascript:alert(1)", type, sizeof type) < 0);
    assert(open_type("JavaScript:alert(1)", type, sizeof type) < 0);
    assert(open_type("data:text/html,hi", type, sizeof type) < 0);
    assert(open_type("vbscript:msgbox(1)", type, sizeof type) < 0);
    assert(open_type("file:/etc/shadow", type, sizeof type) < 0);
    assert(open_type("FILE:/etc/passwd", type, sizeof type) < 0);
    puts("PASS open_normalize rejects malformed file: URIs and open_type rejects dangerous schemes");

    /* base_unix_listen creates a 0600 socket without group/other bits. */
    char sock_dir[] = "/tmp/locachy-listen-test.XXXXXX";
    assert(mkdtemp(sock_dir));
    char sock_path[108];
    struct stat st;
    assert(snprintf(sock_path, sizeof sock_path, "%s/s", sock_dir) < (int)sizeof sock_path);
    int lfd = base_unix_listen(sock_path, SOCK_SEQPACKET, 0600);
    assert(lfd >= 0 && lstat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    close(lfd);
    assert(unlink(sock_path) == 0 && rmdir(sock_dir) == 0);
    puts("PASS base_unix_listen creates a 0600 socket without group or other bits");

    /* base_screenshot_save_rgb refuses a symlink target (ELOOP) and preserves the target file. */
    char victim[512], linkp[512];
    snprintf(victim, sizeof victim, "%s/shot-victim", CONTAINERS_CONF);
    snprintf(linkp, sizeof linkp, "%s/shot-link.png", CONTAINERS_CONF);
    FILE *vf = fopen(victim, "wb");
    assert(vf && fwrite("KEEP", 1, 4, vf) == 4 && fclose(vf) == 0);
    struct stat vbefore, vafter;
    assert(lstat(victim, &vbefore) == 0);
    unlink(linkp);
    assert(symlink(victim, linkp) == 0);
    const uint32_t px[4] = { 0x00ff0000u, 0x0000ff00u, 0x000000ffu, 0x00ffffffu };
    errno = 0;
    assert(base_screenshot_save_rgb(linkp, px, 2, 2, 2, NULL, 0) < 0 && errno == ELOOP);
    char got[8] = "";
    vf = fopen(victim, "rb");
    assert(vf && fread(got, 1, sizeof got, vf) == 4 && fclose(vf) == 0 && !memcmp(got, "KEEP", 4));
    assert(lstat(victim, &vafter) == 0 && vafter.st_uid == vbefore.st_uid && vafter.st_gid == vbefore.st_gid);
    unlink(linkp);
    unlink(victim);
    puts("PASS base_screenshot_save_rgb refuses a symlink target (ELOOP) without modifying or chowning the target");
    return 0;
}
