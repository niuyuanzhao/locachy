/*
 * Input devices a program makes on this computer (uinput, the kernel's
 * Documentation/input/uinput.rst): a shared controller (progs/periph-hid.c),
 * the keyboard and pointer of who views this computer from another one
 * (progs/extdisplay-sender.c). Built in base/uinput.c.
 */
#ifndef LOCACHY_UINPUT_H
#define LOCACHY_UINPUT_H

#include <linux/input.h>
#include <stddef.h>
#include <sys/types.h>

/* An evdev or uinput node, or, in tests, a Unix packet socket in its place
 * that carries the same event records. fd is -1 without one. */
struct base_input_link {
    int fd, mock;
};

/* The node at path; with allow_mock a socket there is taken as a test's. 0 or -1. */
int base_input_link_open(struct base_input_link *link, const char *path, int allow_mock);
/* One record or several whole ones (uinput takes them in one write). 0 or -1. */
int base_input_link_write(const struct base_input_link *link, const void *buf, size_t len);
/* Bytes read, or -1 (EAGAIN: none waits; ENODEV: the device has gone). */
ssize_t base_input_link_read(const struct base_input_link *link, void *buf, size_t len);

/* What a device can do. bits: by event type (EV_KEY, EV_REL, EV_ABS, EV_MSC,
 * EV_LED, EV_FF), the codes it has as an evdev node's bitmap; a type with no
 * code is left out. bits[EV_REP] set: the kernel repeats its held keys. */
struct base_uinput_spec {
    const char *name;
    struct input_id id;
    const unsigned long *bits[EV_CNT];
    const struct input_absinfo *absinfo; /* by code, for each axis in bits[EV_ABS] */
    unsigned long props;                 /* INPUT_PROP_*, a bit each */
    unsigned effects;                    /* force feedback effects it can hold */
};

/* /dev/uinput, or the test's in LOCACHY_PERIPH_UINPUT_PATH. 0 or -1. */
int base_uinput_open(struct base_input_link *link);
/* The device is there from here on (a test gets no description of it). 0 or -1. */
int base_uinput_create(const struct base_input_link *link, const struct base_uinput_spec *spec);
/* The device goes; the kernel lets go what it still holds down. */
void base_uinput_close(struct base_input_link *link);

#endif
