/* Test harness: starts extdisplay-broker as extdisplay does (a SOCK_SEQPACKET pair, the
 * broker's end as --control-fd 3, nothing else open) and relays for a test
 * script. stdin lines:
 *   > TEXT          send TEXT as one control message
 *   plain TEXT      write TEXT as a control frame to the stream received with "paired"
 *   plain-close     close that stream
 *   kill            SIGKILL the broker
 *   close           close the control channel (EOF for the broker)
 * stdout lines: "pid N", "< TEXT" (with " +fd" when a descriptor came),
 * "plain< TEXT", "plain-eof", "control-eof", "exit N" or "signal N". */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "file-io.h"
#include "sandbox.h"
#include "session.h"

int main(int argc, char **argv)
{
    int pair[2], control, plain = -1, input_open = 1;
    pid_t broker, driver = getpid();
    char line[1024];
    size_t have = 0;
    if (argc != 2) {
        fprintf(stderr, "usage: test-extdisplay-broker-ctl BROKER\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) return 1;
    control = pair[0];
    broker = fork();
    if (broker < 0) {
        perror("fork extdisplay-broker");
        return 1;
    }
    if (broker == 0) {
        /* stderr stays (the test reads the broker's log there). */
        if (dup2(pair[1], 3) < 0) _exit(127);
        int null = open("/dev/null", O_RDWR);
        if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0) _exit(127);
        const struct base_child_sandbox sandbox = { .flags = BASE_SANDBOX_PDEATHSIG };
        if (syscall(SYS_close_range, 4, ~0U, 0) < 0 ||
            base_child_apply_sandbox(&sandbox, driver) < 0) _exit(127);
        execl(argv[1], "extdisplay-broker", "--control-fd", "3", (char *)NULL);
        _exit(127);
    }
    close(pair[1]);
    printf("pid %d\n", (int)broker);
    fflush(stdout);
    for (;;) {
        struct pollfd p[3] = { { input_open ? 0 : -1, POLLIN, 0 }, { control, POLLIN, 0 }, { plain, POLLIN, 0 } };
        if (poll(p, 3, 100) < 0) {
            if (errno == EINTR) continue;
            perror("poll broker harness");
            return 1;
        }
        if (control >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            char text[600];
            int fd = -1;
            size_t fds = 0;
            ssize_t n = base_packet_recv(control, text, sizeof text - 1, &fd, 1, &fds, 0);
            if (n <= 0) {
                printf("control-eof\n");
                close(control);
                control = -1;
            } else {
                text[n] = 0;
                if (fds == 1) {
                    if (plain >= 0) close(plain);
                    plain = fd;
                    p[2].revents = 0; /* this poll result is for the old stream */
                }
                printf("< %s%s\n", text, fds ? " +fd" : "");
            }
            fflush(stdout);
        }
        if (plain >= 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            char data[600];
            ssize_t n = read(plain, data, sizeof data - 1);
            if (n <= 0) {
                printf("plain-eof\n");
                close(plain);
                plain = -1;
            } else {
                data[n] = 0;
                data[strcspn(data, "\n")] = 0;
                printf("plain< %s\n", data);
            }
            fflush(stdout);
        }
        if (input_open && (p[0].revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(0, line + have, sizeof line - 1 - have);
            if (n <= 0) {
                input_open = 0;
                if (control >= 0) close(control);
                control = -1;
                continue;
            }
            have += (size_t)n;
            char *nl;
            while ((nl = memchr(line, '\n', have))) {
                *nl = 0;
                if (!strncmp(line, "> ", 2) && control >= 0) {
                    (void)!send(control, line + 2, strlen(line + 2), MSG_NOSIGNAL);
                } else if (!strncmp(line, "plain ", 6) && plain >= 0) {
                    size_t size = strlen(line + 6);
                    unsigned char frame[sizeof(uint32_t) + sizeof line];
                    uint32_t length = htonl((uint32_t)size);
                    memcpy(frame, &length, sizeof length);
                    memcpy(frame + sizeof length, line + 6, size);
                    if (base_write_all(plain, frame, sizeof length + size, 1) < 0)
                        perror("write paired stream");
                } else if (!strcmp(line, "plain-close") && plain >= 0) {
                    close(plain);
                    plain = -1;
                } else if (!strcmp(line, "kill") && broker > 0) {
                    kill(broker, SIGKILL);
                } else if (!strcmp(line, "close") && control >= 0) {
                    close(control);
                    control = -1;
                }
                have -= (size_t)(nl + 1 - line);
                memmove(line, nl + 1, have);
            }
        }
        /* A child can exit while several control packets are still queued.
         * Report its status only after forwarding those packets. */
        int status;
        if (control < 0 && broker > 0 && waitpid(broker, &status, WNOHANG) == broker) {
            if (WIFEXITED(status)) printf("exit %d\n", WEXITSTATUS(status));
            else printf("signal %d\n", WTERMSIG(status));
            fflush(stdout);
            broker = -1;
        }
        if (!input_open && broker < 0 && control < 0) return 0;
    }
}
