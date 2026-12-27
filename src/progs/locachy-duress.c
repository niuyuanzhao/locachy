/*
 * locachy-duress (/usr/local/bin): the duress password's verifier, for
 * settings (tools/DURESS.md). Root only.
 *   locachy-duress status   "set" or "not set", and whether the disk can be
 *                           wiped ("luks" or "no-luks"); exit 0
 *   locachy-duress set      asks for it twice on the terminal; refuses one
 *                           shorter than DURESS_MIN_LENGTH, the login
 *                           password of the primary user, or one that opens
 *                           the disk (cryptsetup --test-passphrase), and a
 *                           system without LOCachy's LUKS2 partitions or
 *                           without its primary user (nothing is asked)
 *   locachy-duress clear    removes it
 * Arming it (rc.conf duress_enabled) and putting the verifier in the boot
 * image (locachy-boot) are settings' and locachy-boot's.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <termios.h>
#include <unistd.h>

#include "duress.h"
#include "exec.h"
#include "file-io.h"

#ifndef DURESS_USER_UID
#define DURESS_USER_UID 1000 /* the primary user's uid, as locachy-setup makes it */
#endif

static int read_hidden(const char *prompt, char *out, size_t size)
{
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
    struct termios was, quiet;
    if (tty < 0 || tcgetattr(tty, &was) < 0) {
        if (tty >= 0) close(tty);
        return -1;
    }
    quiet = was;
    quiet.c_lflag &= (tcflag_t)~ECHO;
    tcsetattr(tty, TCSAFLUSH, &quiet);
    dprintf(tty, "%s", prompt);
    size_t len = 0;
    char c;
    while (len < size - 1 && read(tty, &c, 1) == 1 && c != '\n' && c != '\r') {
        out[len++] = c;
    }
    out[len] = '\0';
    tcsetattr(tty, TCSAFLUSH, &was);
    dprintf(tty, "\n");
    close(tty);
    return 0;
}

/* Check whether pw opens a LOCachy LUKS2 partition (the boot passphrase),
 * tested with cryptsetup on the same partitions the wipe destroys.
 * Returns:
 *   1  pw unlocked a LUKS2 partition
 *   0  cryptsetup explicitly rejected pw on every partition (exit 2)
 *  -1  verification failed (cannot confirm pw does not open the disk) */
static int opens_disk(const char *pw)
{
    char paths[4][160];
    int n = duress_luks_paths(paths, 4);
    if (n <= 0) return -1;
    size_t length = strlen(pw);
    if (length > PIPE_BUF) return -1;
    for (int i = 0; i < n; i++) {
        /* Stage the entire short password before exec. base_run_io ignores
         * EPIPE, which cannot count as a verified rejection here. */
        int in[2];
        if (pipe2(in, O_CLOEXEC) < 0) return -1;
        int written = base_write_all(in[1], pw, length, 0);
        if (close(in[1]) < 0) written = -1;
        char *const argv[] = { "/usr/bin/cryptsetup", "open", "--test-passphrase",
                              "--disable-external-tokens", "--key-file=-", paths[i], NULL };
        const struct base_fd_map map = { in[0], STDIN_FILENO };
        const struct base_child_spec child = {
            .argv = argv, .map = &map, .nmaps = 1, .flags = BASE_CHILD_DEFAULT_NULL,
        };
        int rc = written == 0 ? base_child_run(&child) : -1;
        close(in[0]);
        if (rc != 2) return rc == 0 ? 1 : -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) < 0)
        fprintf(stderr, "locachy-duress: cannot disable process dumps: %s\n", strerror(errno));
    if (argc != 2) {
        fprintf(stderr, "usage: locachy-duress status | set | clear\n");
        return 2;
    }
    if (strcmp(argv[1], "status") == 0) {
        printf("%s %s\n", duress_configured() ? "set" : "not-set", duress_has_luks() ? "luks" : "no-luks");
        return 0;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "locachy-duress: root only\n");
        return 1;
    }
    if (strcmp(argv[1], "clear") == 0) {
        if (duress_clear() < 0) {
            fprintf(stderr, "locachy-duress: cannot remove %s: %s\n", DURESS_FILE, strerror(errno));
            return 1;
        }
        printf("The duress password is removed.\n");
        return 0;
    }
    if (strcmp(argv[1], "set") != 0) {
        fprintf(stderr, "usage: locachy-duress status | set | clear\n");
        return 2;
    }
    if (!duress_has_luks()) {
        fprintf(stderr, "No encrypted disk (LUKS2 locachy-crypt): a duress password could not wipe anything. "
                        "Not set.\n");
        return 1;
    }
    /* The user the lock screen unlocks for: the system's primary user, the
     * passwd entry of uid DURESS_USER_UID (made by locachy-setup), as lock and
     * settings look it up. Without it the login password cannot be ruled out,
     * so nothing is asked and nothing is set (fail closed). */
    struct base_user user;
    if (base_user(DURESS_USER_UID, &user) < 0 || !user.name[0]) {
        fprintf(stderr, "locachy-duress: there is no primary user (uid %d) whose login password a duress password "
                        "must differ from; create it with locachy-setup first. Not set.\n", DURESS_USER_UID);
        return 1;
    }
    char first[256], second[256];
    int result = 1, login;
    if (read_hidden("Duress password: ", first, sizeof first) < 0 ||
        read_hidden("Again: ", second, sizeof second) < 0) {
        fprintf(stderr, "locachy-duress: no terminal to ask on\n");
    } else if (strcmp(first, second) != 0) {
        fprintf(stderr, "They differ. Not set.\n");
    } else if (strlen(first) < DURESS_MIN_LENGTH) {
        fprintf(stderr, "Shorter than %d characters. Not set.\n", DURESS_MIN_LENGTH);
    } else if ((login = duress_login_check(user.name, first)) != 0) {
        fputs(login < 0 ? "locachy-duress: cannot verify against the login password. Not set.\n" :
                         "That is the login password: it would unlock, never wipe. Not set.\n", stderr);
    } else {
        int disk = opens_disk(first);
        if (disk > 0) {
            fprintf(stderr, "That opens the disk: at power-on it would unlock, never wipe. Not set.\n");
        } else if (disk < 0) {
            fprintf(stderr, "locachy-duress: cannot verify against LUKS2 partitions (cryptsetup check failed). Not set.\n");
        } else if (duress_set(first) < 0) {
            fprintf(stderr, "locachy-duress: cannot write %s: %s\n", DURESS_FILE, strerror(errno));
        } else {
            printf("The duress password is set.\n");
            result = 0;
        }
    }
    explicit_bzero(first, sizeof first);
    explicit_bzero(second, sizeof second);
    return result;
}
