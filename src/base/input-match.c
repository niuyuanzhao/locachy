/* Built-in input device matching (internal.h): parse rc.conf / machine profile
 * internal_input="BUS:VENDOR:PRODUCT ..." (hexadecimal vendor and product) and
 * match against Linux evdev struct input_id values. Bus names follow settings.c
 * and libinput quirks: usb, ps2 (alias i8042), i2c, spi, rmi, bluetooth. */
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <errno.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>

#include "input-match.h"
#include "internal.h"

#ifndef INPUT_DEV_DIR
#define INPUT_DEV_DIR "/dev/input"
#endif

int base_input_bit(const unsigned long *bits, unsigned code)
{
    const unsigned width = CHAR_BIT * sizeof *bits;
    return (bits[code / width] >> (code % width)) & 1;
}

int base_evdev_sync_released(int fd, const uint8_t *held, size_t max_code, uint16_t *out_codes, size_t out_cap)
{
    unsigned long down[KEY_MAX / (CHAR_BIT * sizeof(long)) + 1] = {0};
    if (ioctl(fd, EVIOCGKEY(sizeof down), down) < 0) return -1;
    size_t count = 0;
    for (size_t code = 0; code < max_code && code <= KEY_MAX && count < out_cap; code++)
        if (held[code] && !base_input_bit(down, (unsigned)code)) out_codes[count++] = (uint16_t)code;
    return (int)count;
}

static int event_entry_filter(const struct dirent *de)
{
    const char *name = de->d_name;
    return !strncmp(name, "event", 5) && name[5] && !name[5 + strspn(name + 5, "0123456789")];
}

static int event_entry_order(const struct dirent **a, const struct dirent **b)
{
    const char *sa = (*a)->d_name + 5, *sb = (*b)->d_name + 5;
    size_t la = strlen(sa), lb = strlen(sb);
    if (la != lb) return la < lb ? -1 : 1;
    return strcmp(sa, sb);
}

int base_input_event_each(int (*fn)(const char *path, void *arg), void *arg)
{
    const char *dir = INPUT_DEV_DIR;
    struct dirent **entries = NULL;
    int n = scandir(dir, &entries, event_entry_filter, event_entry_order);
    if (n < 0) return errno == ENOENT ? 0 : -1;
    int rc = 0;
    for (int i = 0; i < n; i++) {
        if (!rc) {
            char path[PATH_MAX];
            int len = snprintf(path, sizeof path, "%s/%s", dir, entries[i]->d_name);
            if (len > 0 && (size_t)len < sizeof path) rc = fn(path, arg);
        }
        free(entries[i]);
    }
    free(entries);
    return rc;
}

static const struct { const char *name; uint16_t bus; } input_buses[] = {
    { "usb", BUS_USB }, { "ps2", BUS_I8042 }, { "i8042", BUS_I8042 },
    { "i2c", BUS_I2C }, { "spi", BUS_SPI }, { "rmi", BUS_RMI }, { "bluetooth", BUS_BLUETOOTH },
};

static int parse_bus(const char *s, size_t len, uint16_t *out)
{
    for (size_t i = 0; i < sizeof input_buses / sizeof *input_buses; i++)
        if (strlen(input_buses[i].name) == len && strncasecmp(s, input_buses[i].name, len) == 0)
            return *out = input_buses[i].bus, 0;
    return -1;
}

static int parse_hex16(const char *s, size_t len, uint16_t *out)
{
    if (len == 0 || len > 4) return -1;
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        int d = base_hex_nibble(s[i]);
        if (d < 0) return -1;
        v = (v << 4) | (unsigned)d;
    }
    *out = (uint16_t)v;
    return 0;
}

int input_match_parse(const char *spec, struct input_match_list *out)
{
    memset(out, 0, sizeof *out);
    if (!spec) return 0;
    const char *sep = " \t\r\n,";
    const char *p = spec;
    while (*p) {
        p += strspn(p, sep);
        if (!*p) break;
        size_t len = strcspn(p, sep);
        const char *tok = p;
        p += len;
        const char *c1 = memchr(tok, ':', len);
        const char *c2 = c1 ? memchr(c1 + 1, ':', (size_t)(tok + len - (c1 + 1))) : NULL;
        const char *c3 = c2 ? memchr(c2 + 1, ':', (size_t)(tok + len - (c2 + 1))) : NULL;
        struct input_match_rule rule = { 0 };
        if (!c1 || !c2 || c3 ||
            parse_bus(tok, (size_t)(c1 - tok), &rule.bustype) < 0 ||
            parse_hex16(c1 + 1, (size_t)(c2 - (c1 + 1)), &rule.vendor) < 0 ||
            parse_hex16(c2 + 1, (size_t)(tok + len - (c2 + 1)), &rule.product) < 0) {
            say("input-match: ignoring malformed internal_input token \"%.*s\" "
                "(expected BUS:VVVV:PPPP in hex; bus: usb, ps2/i8042, i2c, spi, rmi, bluetooth)",
                (int)len, tok);
            continue;
        }
        if (input_match_id(out, &(struct input_id){ .bustype = rule.bustype, .vendor = rule.vendor,
                                                    .product = rule.product })) continue;
        if (out->count >= INPUT_MATCH_MAX) {
            say("input-match: internal_input exceeds %d rules; ignoring \"%.*s\"",
                INPUT_MATCH_MAX, (int)len, tok);
            continue;
        }
        out->rules[out->count++] = rule;
    }
    return out->count;
}

int input_match_id(const struct input_match_list *list, const struct input_id *id)
{
    if (!list || !id) return 0;
    for (int i = 0; i < list->count; i++) {
        if (list->rules[i].bustype == id->bustype &&
            list->rules[i].vendor == id->vendor &&
            list->rules[i].product == id->product) {
            return 1;
        }
    }
    return 0;
}

int input_match_fd(const struct input_match_list *list, int fd)
{
    if (!list || list->count == 0 || fd < 0) return 0;
    struct input_id id;
    if (ioctl(fd, EVIOCGID, &id) < 0) return 0;
    return input_match_id(list, &id);
}

static struct input_match_list suppressed_rules;

void input_suppress_set(const struct input_match_list *list)
{
    if (list) suppressed_rules = *list;
    else memset(&suppressed_rules, 0, sizeof suppressed_rules);
}

int input_suppressed_fd(int fd)
{
    return input_match_fd(&suppressed_rules, fd);
}
