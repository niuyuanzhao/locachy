/* keys.c's name of the last key (settings saves the terminal key under it):
 * the modifiers held and the key as rc.conf names keys; programs still get
 * the key itself. Key events through a pipe; no device. Build with
 * -ffunction-sections -fdata-sections -Wl,--gc-sections. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* the doubles below stand in for the base library's own (it is linked too) */
#define rc_read test_rc_read
#define say test_say
#define ime_caps_key test_ime_caps_key
#define ime_set_caps test_ime_set_caps
#define KEYS_TABLE "/nonexistent/keymap.table" /* US: no system's table */
#include "../base/keys.c"
#include <assert.h>
#include <stdarg.h>

static const char *rc[5]; /* rc.conf's NAME, VALUE pairs; none: the defaults */
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    for (int i = 0; rc[i]; i += 2) fn(rc[i], rc[i + 1], arg);
    return 0;
}
static char said[512]; /* what keys.c reported (say) */
void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(said);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
}

static int pipe_fds[2];

/* The input method's side (ime.c): what Caps Lock told it. */
static char caps_log[128];
void ime_caps_key(int pressed, int locked)
{
    size_t n = strlen(caps_log);
    snprintf(caps_log + n, sizeof caps_log - n, "%s%d ", pressed ? "press" : "release", locked);
}
void ime_set_caps(int locked)
{
    size_t n = strlen(caps_log);
    snprintf(caps_log + n, sizeof caps_log - n, "now%d ", locked);
}

static int key(int code, int value)
{
    struct input_event ev = { .type = EV_KEY, .code = (unsigned short)code, .value = value };
    assert(write(pipe_fds[1], &ev, sizeof ev) == (ssize_t)sizeof ev);
    return keys_event(pipe_fds[0]);
}

int main(void)
{
    char name[64];
    assert(pipe(pipe_fds) == 0);
    assert(key(KEY_LEFTCTRL, 1) == 0 && key(KEY_LEFTALT, 1) == 0);
    assert(key(KEY_T, 1) == ('t' & 0x1F));
    assert(keys_last_name(name, sizeof name) == 0 && strcmp(name, "Ctrl+Alt+T") == 0);
    assert(key(KEY_T, 0) == 0 && key(KEY_LEFTALT, 0) == 0);
    assert(key(KEY_LEFTBRACE, 1) == 27 && keys_last_name(name, sizeof name) < 0); /* Ctrl+[: no name */
    assert(key(KEY_LEFTBRACE, 0) == 0 && key(KEY_LEFTCTRL, 0) == 0);
    assert(key(KEY_LEFTSHIFT, 1) == 0 && key(KEY_LEFTMETA, 1) == 0);
    assert(key(KEY_ENTER, 1) == '\n');
    assert(keys_last_name(name, sizeof name) == 0 && strcmp(name, "Shift+Super+Enter") == 0);
    assert(key(KEY_ENTER, 0) == 0 && key(KEY_LEFTSHIFT, 0) == 0);
    assert(key(KEY_7, 1) == '7' && keys_last_name(name, sizeof name) == 0 && strcmp(name, "Super+7") == 0);
    assert(key(KEY_7, 0) == 0 && key(KEY_LEFTMETA, 0) == 0);
    assert(key(KEY_SPACE, 1) == ' ' && keys_last_name(name, sizeof name) == 0 && strcmp(name, "Space") == 0);
    puts("PASS a key with its modifiers named as rc.conf names keys (Ctrl+Alt+T); others have none");
    assert(key(KEY_SPACE, 0) == 0 && key(KEY_LEFTMETA, 1) == 0);
    assert(key(KEY_L, 1) == K_ACT_LOCK && key(KEY_L, 2) == 0); /* held: once */
    assert(key(KEY_L, 0) == 0 && key(KEY_LEFTMETA, 0) == 0);
    puts("PASS key_lock is Super+L unless rc.conf says otherwise, once however long it is held");
    /* Caps Lock: letters in capitals (with Shift small), not digits or
     * punctuation, Ctrl+letter as ever; the input method told the key with
     * the lock before it, then the lock after. */
    assert(key(KEY_CAPSLOCK, 1) == 0 && key(KEY_CAPSLOCK, 2) == 0 && key(KEY_CAPSLOCK, 0) == 0);
    assert(strcmp(caps_log, "press0 now1 release1 ") == 0);
    assert(key(KEY_A, 1) == 'A' && key(KEY_A, 0) == 0 && key(KEY_1, 1) == '1' && key(KEY_1, 0) == 0);
    assert(key(KEY_SEMICOLON, 1) == ';' && key(KEY_SEMICOLON, 0) == 0);
    assert(key(KEY_LEFTSHIFT, 1) == 0 && key(KEY_A, 1) == 'a' && key(KEY_1, 1) == '!');
    assert(key(KEY_A, 0) == 0 && key(KEY_1, 0) == 0 && key(KEY_LEFTSHIFT, 0) == 0);
    assert(key(KEY_LEFTCTRL, 1) == 0 && key(KEY_C, 1) == ('c' & 0x1F) && key(KEY_C, 0) == 0 && key(KEY_LEFTCTRL, 0) == 0);
    caps_log[0] = '\0';
    assert(key(KEY_CAPSLOCK, 1) == 0 && key(KEY_CAPSLOCK, 0) == 0);
    assert(strcmp(caps_log, "press1 now0 release0 ") == 0);
    assert(key(KEY_A, 1) == 'a' && key(KEY_A, 0) == 0);
    puts("PASS Caps Lock: letters in capitals (Shift small), digits and Ctrl as ever; the input method told");
    /* key_home's default names no vendor key: KEY_VENDOR and KEY_PROG1 do
     * nothing; the media keys are bound alone by their keysym names. */
    assert(key(KEY_VENDOR, 1) == 0 && key(KEY_VENDOR, 0) == 0 && keys_action_for(-1, KEY_PROG1, 0) == 0);
    assert(keys_action_for(-1, KEY_MICMUTE, 0) == K_MIC_MUTE && keys_action_for(-1, KEY_ESC, 0) == 0);
    assert(keys_action_for(-1, KEY_VOLUMEUP, 0) == K_VOL_UP && keys_action_for(-1, KEY_BRIGHTNESSDOWN, 0) == K_BRI_DOWN);
    puts("PASS key_home's default binds no vendor key; XF86AudioMicMute, XF86AudioRaiseVolume, "
         "XF86MonBrightnessDown alone by default");
    /* A machine's profile (or rc.conf) adds a key by its keysym name:
     * XF86Launch1 is KEY_PROG1 (the US table), bound whatever is held; the
     * older names (MicMute) still stand for their keysyms. */
    rc[0] = "key_home", rc[1] = "Super+Esc XF86Launch1 MicMute", rc[2] = "key_mic_mute", rc[3] = "";
    keys_reload();
    assert(key(KEY_PROG1, 1) == K_ACT_HOME && key(KEY_PROG1, 0) == 0 && keys_action_for(-1, KEY_PROG1, 0) == K_ACT_HOME);
    assert(key(KEY_VENDOR, 1) == 0 && key(KEY_VENDOR, 0) == 0);
    assert(key(KEY_LEFTCTRL, 1) == 0 && key(KEY_MICMUTE, 1) == K_ACT_HOME && key(KEY_MICMUTE, 0) == 0);
    assert(key(KEY_LEFTCTRL, 0) == 0 && keys_action_for(-1, KEY_MICMUTE, 0) == K_ACT_HOME);
    assert(key(KEY_LEFTMETA, 1) == 0 && key(KEY_ESC, 1) == K_ACT_HOME && key(KEY_ESC, 0) == 0 && key(KEY_LEFTMETA, 0) == 0);
    puts("PASS key_home=\"Super+Esc XF86Launch1 MicMute\": XF86Launch1 and MicMute go home (with Ctrl held too), "
         "Super+Esc still");
    /* A key that is not one is reported and skipped; the others still bind. */
    rc[1] = "Ctrl++ Super+Esc";
    keys_reload();
    assert(key(KEY_LEFTMETA, 1) == 0 && key(KEY_ESC, 1) == K_ACT_HOME && key(KEY_ESC, 0) == 0 && key(KEY_LEFTMETA, 0) == 0);
    assert(strstr(said, "Ctrl++") != NULL);
    puts("PASS a malformed key in key_home is reported (say) and skipped; the rest bind");
    rc[0] = NULL;
    keys_reload();

    /* keys_parse: modifiers and a character or keysym name, the older names resolved */
    struct keys_spec k;
    assert(keys_parse("Super+L", &k) == 0 && k.mods == KEYS_META && k.ch == 'l' && k.sym == 'l' && !k.name[0]);
    assert(keys_parse("Ctrl+Alt+Super", &k) == 0 && k.mods == (KEYS_CTRL | KEYS_ALT | KEYS_META) && !k.ch && !k.name[0]);
    assert(keys_parse("Shift+Space", &k) == 0 && k.mods == KEYS_SHIFT && k.ch == ' ' && strcmp(k.name, "space") == 0);
    assert(keys_parse("Esc", &k) == 0 && strcmp(k.name, "Escape") == 0 && k.sym == 0xff1b);
    assert(keys_parse("VolumeUp", &k) == 0 && strcmp(k.name, "XF86AudioRaiseVolume") == 0 && k.sym == 0x1008ff13);
    assert(keys_parse("Ctrl+.", &k) == 0 && k.ch == '.' && k.mods == KEYS_CTRL);
    assert(keys_parse("Henkan_Mode", &k) == 0 && strcmp(k.name, "Henkan_Mode") == 0 && k.sym == 0);
    assert(keys_parse("Ctrl++", &k) < 0 && keys_parse("", &k) < 0 && keys_parse("A+B", &k) < 0 &&
           keys_parse("Super+Esc Ctrl", &k) < 0);
    puts("PASS keys_parse: modifiers, one character or keysym name (Esc, VolumeUp resolved), malformed keys refused");
    /* keys_to_labwc: labwc's key= spelling */
    char lab[64];
    assert(keys_to_labwc("Super+Esc", lab, sizeof lab) == 0 && strcmp(lab, "W-Escape") == 0);
    assert(keys_to_labwc("Ctrl+Alt+Esc", lab, sizeof lab) == 0 && strcmp(lab, "C-A-Escape") == 0);
    assert(keys_to_labwc("Ctrl+Alt+Super", lab, sizeof lab) == 0 && strcmp(lab, "C-A-Super_L") == 0);
    assert(keys_to_labwc("Super+L", lab, sizeof lab) == 0 && strcmp(lab, "W-l") == 0);
    assert(keys_to_labwc("Super+Space", lab, sizeof lab) == 0 && strcmp(lab, "W-space") == 0);
    assert(keys_to_labwc("Ctrl+Alt+T", lab, sizeof lab) == 0 && strcmp(lab, "C-A-t") == 0);
    assert(keys_to_labwc("XF86AudioMicMute", lab, sizeof lab) == 0 && strcmp(lab, "XF86AudioMicMute") == 0);
    assert(keys_to_labwc("Ctrl+.", lab, sizeof lab) == 0 && strcmp(lab, "C-U002E") == 0);
    assert(keys_to_labwc("Alt+F13", lab, sizeof lab) == 0 && strcmp(lab, "A-F13") == 0);
    assert(keys_to_labwc("Ctrl++", lab, sizeof lab) < 0);
    puts("PASS keys_to_labwc: W-Escape, C-A-Super_L, C-A-t, keysym names as they are, other characters as U+hex");
    /* keys_default: the one table of defaults rc.conf is written with */
    assert(strcmp(keys_default("key_home"), "Super+Esc Ctrl+Alt+Esc Ctrl+Alt+Super") == 0);
    assert(strcmp(keys_default("key_terminal"), "Ctrl+Alt+T") == 0 && keys_default("key_nothing") == NULL);
    puts("PASS keys_default: key_home without a vendor key, key_terminal, unknown names NULL");
    puts("ALL PASSED");
    return 0;
}
