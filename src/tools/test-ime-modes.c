/* Check optional input-language selection independently of the system locale,
 * and rc.conf's key_ime_width_cn as the direct programs match it. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "base.h"
#define rc_get fixture_rc_get
#define rc_read_fields fixture_rc_read_fields
static int fixture_rc_read_fields(struct conf_field *fields, size_t count);
static int fixture_rc_get(const char *key, char *out, size_t size);
#include "../base/ime.c"
#undef rc_get
#undef rc_read_fields

uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
int keys_modifiers(void) { return 0; }

static int cn_enabled, en_enabled;
static const char *width_keys_rc; /* key_ime_width_cn; NULL: not in rc.conf */

static int fixture_rc_read_fields(struct conf_field *fields, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        int enabled = !strcmp(fields[i].name, "ime_chinese") ? cn_enabled : en_enabled;
        snprintf(fields[i].out, fields[i].size, "%d", enabled);
        fields[i].found = 1;
    }
    return 0;
}

static int fixture_rc_get(const char *key, char *out, size_t size)
{
    assert(strcmp(key, "key_ime_width_cn") == 0);
    if (!width_keys_rc) return 0;
    snprintf(out, size, "%s", width_keys_rc);
    return 1;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "enabled";
    cn_enabled = strcmp(mode, "enabled") == 0 || strcmp(mode, "cn-only") == 0;
    en_enabled = strcmp(mode, "enabled") == 0 || strcmp(mode, "disabled") == 0;
    load_mode_labels();
    assert(ime_mode() == IME_MODE_RAW);
    if (cn_enabled && en_enabled) {
        assert(ime_cycle_mode() == IME_MODE_CN);
        /* Native labels are UTF-8 resources, not the global system UI locale. */
        const char *notice = NULL;
        assert(ime_action(K_ACT_IME_CN, &notice) && notice && strstr(notice, "Pinyin") == NULL);
        printf("Chinese mode: %s\n", notice);
        assert(ime_cycle_mode() == IME_MODE_EN);
        assert(ime_cycle_mode() == IME_MODE_RAW);
    } else if (cn_enabled) {
        assert(ime_cycle_mode() == IME_MODE_CN);
        ime_set_mode(IME_MODE_EN);
        assert(ime_mode() == IME_MODE_CN);
        assert(ime_cycle_mode() == IME_MODE_RAW);
        puts("English mode disabled: skipped during mode cycling.");
    } else if (en_enabled) {
        assert(ime_cycle_mode() == IME_MODE_EN);
        ime_set_mode(IME_MODE_CN);
        assert(ime_mode() == IME_MODE_EN);
        assert(ime_cycle_mode() == IME_MODE_RAW);
        puts("Chinese mode disabled: skipped during mode cycling.");
    } else {
        assert(ime_cycle_mode() == IME_MODE_RAW);
        ime_set_mode(IME_MODE_CN);
        ime_set_mode(IME_MODE_EN);
        assert(ime_mode() == IME_MODE_RAW);
        puts("Both Chinese and English modes disabled: direct input kept.");
    }

    /* A change in the layered value takes effect without an explicit reload. */
    assert(ime_width_key('.', KEYS_CTRL) && ime_width_key(' ', KEYS_SHIFT));
    assert(!ime_width_key('.', 0) && !ime_width_key(' ', 0) && !ime_width_key('.', KEYS_CTRL | KEYS_SHIFT));
    width_keys_rc = "Alt+w, Ctrl+Shift+Space";
    assert(ime_width_key('w', KEYS_ALT) && ime_width_key('W', KEYS_ALT));
    assert(ime_width_key(' ', KEYS_CTRL | KEYS_SHIFT) && ime_width_key(' ', KEYS_CTRL | KEYS_SHIFT | KEYS_ALTGR));
    assert(!ime_width_key('.', KEYS_CTRL) && !ime_width_key(' ', KEYS_SHIFT));
    puts("PASS key_ime_width_cn: Ctrl+. and Shift+Space unless set; the keys rc.conf names instead");
    ime_done();
    return 0;
}
