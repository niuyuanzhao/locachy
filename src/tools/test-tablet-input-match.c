/* Unit tests for base/input-match.c: parsing internal_input="BUS:VVVV:PPPP ..."
 * tokens (bus names, hex vendor/product, malformed token logging, deduplication,
 * capacity limit) and matching against struct input_id values. No hardware. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define say test_say
#include <assert.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char fixture_input_dir[256] = "/dev/input";
#define INPUT_DEV_DIR fixture_input_dir
#include "../base/input-match.c"

static char said[4096];

void say(const char *fmt, ...)
{
    size_t n = strlen(said);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
    n = strlen(said);
    if (n + 1 < sizeof said) {
        said[n] = '\n';
        said[n + 1] = '\0';
    }
}

static void test_parse_and_match_buses(void)
{
    struct input_match_list list;
    said[0] = '\0';
    int n = input_match_parse("usb:258a:000c ps2:0001:0001 i8042:0002:000a i2c:06cb:ce26 "
                              "spi:1234:abcd rmi:0006:0007 bluetooth:05ac:024f", &list);
    assert(n == 7 && list.count == 7 && said[0] == '\0');

    struct input_id usb = { .bustype = BUS_USB, .vendor = 0x258a, .product = 0x000c };
    struct input_id ps2 = { .bustype = BUS_I8042, .vendor = 0x0001, .product = 0x0001 };
    struct input_id i8042 = { .bustype = BUS_I8042, .vendor = 0x0002, .product = 0x000a };
    struct input_id i2c = { .bustype = BUS_I2C, .vendor = 0x06cb, .product = 0xce26 };
    struct input_id spi = { .bustype = BUS_SPI, .vendor = 0x1234, .product = 0xabcd };
    struct input_id rmi = { .bustype = BUS_RMI, .vendor = 0x0006, .product = 0x0007 };
    struct input_id bt = { .bustype = BUS_BLUETOOTH, .vendor = 0x05ac, .product = 0x024f };
    struct input_id touch = { .bustype = BUS_I2C, .vendor = 0x27c6, .product = 0x0113 };
    struct input_id wrong_bus = { .bustype = BUS_I2C, .vendor = 0x258a, .product = 0x000c };
    struct input_id power = { .bustype = BUS_HOST, .vendor = 0x0000, .product = 0x0001 };

    assert(input_match_id(&list, &usb) == 1);
    assert(input_match_id(&list, &ps2) == 1);
    assert(input_match_id(&list, &i8042) == 1);
    assert(input_match_id(&list, &i2c) == 1);
    assert(input_match_id(&list, &spi) == 1);
    assert(input_match_id(&list, &rmi) == 1);
    assert(input_match_id(&list, &bt) == 1);
    assert(input_match_id(&list, &touch) == 0);
    assert(input_match_id(&list, &wrong_bus) == 0);
    assert(input_match_id(&list, &power) == 0);
    puts("PASS input-match: all supported buses (usb, ps2/i8042, i2c, spi, rmi, bluetooth) parse and match");
}

static void test_case_hex_and_dedup(void)
{
    struct input_match_list list;
    said[0] = '\0';
    int n = input_match_parse("USB:258A:C, usb:258a:000c  I8042:0001:0002 ps2:1:2", &list);
    assert(n == 2 && list.count == 2 && said[0] == '\0');
    struct input_id a = { .bustype = BUS_USB, .vendor = 0x258a, .product = 0x000c };
    struct input_id b = { .bustype = BUS_I8042, .vendor = 0x0001, .product = 0x0002 };
    assert(input_match_id(&list, &a) == 1);
    assert(input_match_id(&list, &b) == 1);
    puts("PASS input-match: case-insensitive buses, short/upper hex, commas, and deduplication");
}

static void test_malformed_tokens(void)
{
    struct input_match_list list;
    said[0] = '\0';
    int n = input_match_parse("badbus:1234:5678 usb:1234 usb:1234:5678:9999 usb:zzzz:0001 "
                              "usb:12345:0001 usb::0001 usb:0x258a:000c usb:258a:000c", &list);
    assert(n == 1 && list.count == 1);
    assert(strstr(said, "badbus:1234:5678") != NULL);
    assert(strstr(said, "usb:1234\"") != NULL);
    assert(strstr(said, "usb:1234:5678:9999") != NULL);
    assert(strstr(said, "usb:zzzz:0001") != NULL);
    assert(strstr(said, "usb:12345:0001") != NULL);
    assert(strstr(said, "usb::0001") != NULL);
    assert(strstr(said, "usb:0x258a:000c") != NULL);
    struct input_id good = { .bustype = BUS_USB, .vendor = 0x258a, .product = 0x000c };
    assert(input_match_id(&list, &good) == 1);
    assert(input_match_parse("", &list) == 0 && list.count == 0);
    assert(input_match_parse(NULL, &list) == 0 && list.count == 0);
    puts("PASS input-match: malformed tokens rejected with logged reasons, valid tokens kept");
}

static void test_capacity_limit(void)
{
    char spec[512] = "";
    for (int i = 0; i < INPUT_MATCH_MAX + 3; i++) {
        char tok[24];
        snprintf(tok, sizeof tok, "%susb:0001:%04x", i ? " " : "", (unsigned)(i + 1));
        strcat(spec, tok);
    }
    struct input_match_list list;
    said[0] = '\0';
    int n = input_match_parse(spec, &list);
    assert(n == INPUT_MATCH_MAX && list.count == INPUT_MATCH_MAX);
    assert(strstr(said, "exceeds") != NULL);
    struct input_id last_kept = { .bustype = BUS_USB, .vendor = 1, .product = INPUT_MATCH_MAX };
    struct input_id dropped = { .bustype = BUS_USB, .vendor = 1, .product = INPUT_MATCH_MAX + 1 };
    assert(input_match_id(&list, &last_kept) == 1);
    assert(input_match_id(&list, &dropped) == 0);
    puts("PASS input-match: capacity limit enforced and overflow logged");
}

struct event_seen {
    char names[8][32];
    int count;
    int stop_after;
};

static int record_event(const char *path, void *arg)
{
    struct event_seen *s = arg;
    const char *base = strrchr(path, '/');
    assert(base && s->count < 8);
    snprintf(s->names[s->count++], sizeof s->names[0], "%s", base + 1);
    return s->stop_after && s->count >= s->stop_after ? 42 : 0;
}

static void test_event_each_order(void)
{
    char dir[] = "/tmp/locachy-input-order-XXXXXX";
    assert(mkdtemp(dir));
    const char *files[] = { "event64", "event10", "mice", "event2", "event0", "event", "event2a", "mouse0" };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
        assert(fd >= 0 && close(fd) == 0);
    }
    snprintf(fixture_input_dir, sizeof fixture_input_dir, "%s", dir);
    struct event_seen seen = { 0 };
    assert(base_input_event_each(record_event, &seen) == 0);
    assert(seen.count == 4);
    assert(!strcmp(seen.names[0], "event0") && !strcmp(seen.names[1], "event2") &&
           !strcmp(seen.names[2], "event10") && !strcmp(seen.names[3], "event64"));
    struct event_seen stopped = { .stop_after = 2 };
    assert(base_input_event_each(record_event, &stopped) == 42);
    assert(stopped.count == 2 && !strcmp(stopped.names[0], "event0") && !strcmp(stopped.names[1], "event2"));
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, files[i]);
        assert(unlink(path) == 0);
    }
    assert(rmdir(dir) == 0);
    snprintf(fixture_input_dir, sizeof fixture_input_dir, "%s/missing", dir);
    struct event_seen empty = { 0 };
    assert(base_input_event_each(record_event, &empty) == 0 && empty.count == 0);
    puts("PASS input-match: base_input_event_each visits eventN in numeric order and stops on non-zero");
}

int main(void)
{
    test_parse_and_match_buses();
    test_case_hex_and_dedup();
    test_malformed_tokens();
    test_capacity_limit();
    test_event_each_order();
    puts("PASS tablet input matcher");
    return 0;
}
