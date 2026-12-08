/* Unit tests for base/input-match.c: parsing internal_input="BUS:VVVV:PPPP ..."
 * tokens (bus names, hex vendor/product, malformed token logging, deduplication,
 * capacity limit) and matching against struct input_id values. No hardware. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define say test_say
#include <assert.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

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

int main(void)
{
    test_parse_and_match_buses();
    test_case_hex_and_dedup();
    test_malformed_tokens();
    test_capacity_limit();
    puts("PASS tablet input matcher");
    return 0;
}
