/* locachy-duress set without the primary user: it refuses before asking,
 * says why, and never sets a duress password whose collision with the login
 * password was not checked. No root, terminal, disk or passwd entry: geteuid,
 * base_user and base/duress.c are doubles; progs/locachy-duress.c is the real
 * code. With a user that has an entry, it goes on to ask (no terminal here:
 * it says so) and still sets nothing.
 * test-duress-user (no arguments). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "file-io.h"

static uid_t fixture_geteuid(void) { return 0; }
static int fixture_base_user(uid_t uid, struct base_user *out);
#define geteuid fixture_geteuid
#define base_user(uid, out) fixture_base_user((uid), (out))
#define main duress_main
#include "../progs/locachy-duress.c"
#undef main
#undef base_user
#undef geteuid

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static int user_present, asked_uid = -1, login_checks, sets;
static int fixture_base_user(uid_t uid, struct base_user *out)
{
    asked_uid = (int)uid;
    if (!user_present) {
        errno = ENOENT;
        return -1;
    }
    memset(out, 0, sizeof *out);
    out->uid = uid;
    out->gid = uid;
    strcpy(out->name, "example");
    strcpy(out->home, "/home/example");
    return 0;
}

int duress_configured(void) { return 0; }
int duress_has_luks(void) { return 1; }
int duress_luks_paths(char paths[][160], int max) { (void)paths; (void)max; return 0; }
int duress_set(const char *secret) { (void)secret; sets++; return 0; }
int duress_clear(void) { return 0; }
int duress_login_check(const char *user, const char *pw) { (void)user; (void)pw; login_checks++; return 0; }

/* Run "locachy-duress set" with standard error and standard input caught. */
static int run_set(char *err, size_t size)
{
    char *argv[] = { (char *)"locachy-duress", (char *)"set", NULL };
    FILE *cap = tmpfile();
    assert(cap);
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(cap), STDERR_FILENO) >= 0);
    int rc = duress_main(2, argv);
    fflush(stderr);
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    rewind(cap);
    size_t n = fread(err, 1, size - 1, cap);
    err[n] = '\0';
    fclose(cap);
    return rc;
}

static int cases(void);

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* No terminal for read_hidden: a child in a session of its own has no
     * controlling terminal, so /dev/tty cannot be opened there. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(setsid() >= 0);
        _exit(cases());
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        puts("FAIL locachy-duress missing-user cases");
        return 1;
    }
    puts("ALL PASSED");
    return 0;
}

static int cases(void)
{
    char err[1024];
    user_present = 0;
    int rc = run_set(err, sizeof err);
    assert(rc == 1);
    assert(asked_uid == DURESS_USER_UID);
    assert(strstr(err, "no primary user") && strstr(err, "Not set."));
    assert(!strstr(err, "no terminal")); /* refused before asking */
    assert(login_checks == 0 && sets == 0);
    puts("PASS no primary user: locachy-duress set refuses before asking, says why, and sets nothing");

    user_present = 1;
    rc = run_set(err, sizeof err);
    assert(rc == 1 && sets == 0 && !strstr(err, "no primary user"));
    puts("PASS with the primary user it goes on to ask (no terminal here: refused) and sets nothing");
    return 0;
}
