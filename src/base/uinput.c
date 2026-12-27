/* Input devices a program makes, and the event records of input nodes (uinput.h). */
#include "uinput.h"
#include "internal.h"
#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

int base_input_link_open(struct base_input_link *link, const char *path, int allow_mock)
{
    struct stat st;
    link->mock = allow_mock && stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
    link->fd = link->mock ? base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL) :
                            open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    return link->fd < 0 ? -1 : 0;
}

int base_input_link_write(const struct base_input_link *link, const void *buf, size_t len)
{
    if (link->mock) return base_packet_send(link->fd, buf, len, NULL, 0, MSG_DONTWAIT);
    ssize_t n;
    do n = write(link->fd, buf, len); while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    if ((size_t)n != len) { errno = EIO; return -1; }
    return 0;
}

ssize_t base_input_link_read(const struct base_input_link *link, void *buf, size_t len)
{
    ssize_t n;
    if (link->mock) n = base_packet_recv(link->fd, buf, len, NULL, 0, NULL, MSG_DONTWAIT);
    else do n = read(link->fd, buf, len); while (n < 0 && errno == EINTR);
    if (!n) { errno = ENODEV; return -1; }
    return n;
}

int base_uinput_open(struct base_input_link *link)
{
    const char *path = getenv("LOCACHY_PERIPH_UINPUT_PATH");
    const int test = path && *path;
    return base_input_link_open(link, test ? path : "/dev/uinput", test);
}

int base_uinput_create(const struct base_input_link *link, const struct base_uinput_spec *spec)
{
    static const struct { unsigned type, codes; unsigned long set; } types[] = {
        { EV_KEY, KEY_CNT, UI_SET_KEYBIT }, { EV_REL, REL_CNT, UI_SET_RELBIT }, { EV_ABS, ABS_CNT, UI_SET_ABSBIT },
        { EV_MSC, MSC_CNT, UI_SET_MSCBIT }, { EV_LED, LED_CNT, UI_SET_LEDBIT }, { EV_FF, FF_CNT, UI_SET_FFBIT },
    };
    const int fd = link->fd;
    if (link->mock) return 0;
    for (size_t i = 0; i < sizeof types / sizeof *types; i++) {
        const unsigned long *bits = spec->bits[types[i].type];
        int any = 0;
        for (unsigned code = 0; bits && code < types[i].codes; code++) {
            if (!base_input_bit(bits, code)) continue;
            if ((!any && ioctl(fd, UI_SET_EVBIT, types[i].type) < 0) || ioctl(fd, types[i].set, code) < 0) return -1;
            any = 1;
            if (types[i].type != EV_ABS) continue;
            const struct uinput_abs_setup abs = { .code = (uint16_t)code, .absinfo = spec->absinfo[code] };
            if (ioctl(fd, UI_ABS_SETUP, &abs) < 0) return -1;
        }
    }
    if (spec->bits[EV_REP] && ioctl(fd, UI_SET_EVBIT, EV_REP) < 0) return -1;
    for (unsigned prop = 0; prop < INPUT_PROP_CNT; prop++)
        if (base_input_bit(&spec->props, prop) && ioctl(fd, UI_SET_PROPBIT, prop) < 0) return -1;
    struct uinput_setup setup = { .id = spec->id, .ff_effects_max = spec->effects };
    base_copy_z(setup.name, sizeof setup.name, spec->name);
    return ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0 ? -1 : 0;
}

/* Unregistering the device (also done by close) releases what is held: see
 * input_disconnect_device in drivers/input/input.c. */
void base_uinput_close(struct base_input_link *link)
{
    if (link->fd < 0) return;
    if (!link->mock && ioctl(link->fd, UI_DEV_DESTROY) < 0 && errno != EINVAL)
        say("uinput: removing an input device: %s", strerror(errno));
    close(link->fd);
    link->fd = -1;
}
