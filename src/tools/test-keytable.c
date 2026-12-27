/* The key tables keytable writes (libxkbcommon, systemd's kbd-model-map) as
 * keys.c types with them: US as before, JIS (jp106) with its own symbols and
 * the input method's keys by keysym name (and one bound to nothing for
 * settings to record), German letters where they are, an unknown keymap
 * refused, a missing table US; two keyboards, one with a keymap of its own
 * (keyboards.conf), also as a program reads them that does not give them to
 * keys.c (the shared display's bar). Key events through pipes, the keyboards' names and ids
 * as the doubles of ioctl give them; no device. Build with
 * -ffunction-sections -fdata-sections -Wl,--gc-sections:
 *   test-keytable KEYTABLE NEW_DIR */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* the doubles below stand in for the base library's own (it is linked too) */
#define rc_read test_rc_read
#define say test_say
#define conf_transaction test_conf_transaction
#include <stdarg.h>
#include <sys/ioctl.h>
#define KEYS_TABLE table_path
#define KEYS_DEVICES devices_path
#define KEYS_TABLES tables_dir
static char table_path[512], devices_path[512], tables_dir[512];
static int fixture_ioctl(int fd, unsigned long request, ...);
#define ioctl fixture_ioctl
#include "../base/keys.c"
#undef ioctl
#include <assert.h>
#include <sys/stat.h>
#include <sys/wait.h>

static const char *rc_width = NULL; /* rc.conf's key_ime_width, when it has one */
static const char *rc_home = NULL;  /* key_home, as a machine profile gives it */
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    if (rc_width) fn("key_ime_width", rc_width, arg);
    if (rc_home) fn("key_home", rc_home, arg);
    return 0;
}

/* Fixture conf_transaction for keys_set_keyboard (test-keytable provides its
 * own rc_read stub and does not link base/rc.c). Runs the real transform
 * callback against the fixture path and atomically replaces it via temp+rename. */
int conf_transaction(const char *path, conf_transform transform, void *arg)
{
    if (!path || !transform) { errno = EINVAL; return -1; }
    char *orig = NULL;
    size_t len = 0;
    int exists = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        exists = 1;
        size_t cap = 256;
        orig = malloc(cap);
        if (!orig) { fclose(f); return -1; }
        for (;;) {
            if (len + 1 >= cap) {
                cap *= 2;
                char *p = realloc(orig, cap);
                if (!p) { free(orig); fclose(f); return -1; }
                orig = p;
            }
            size_t n = fread(orig + len, 1, cap - len - 1, f);
            len += n;
            if (n == 0) break;
        }
        int ferr = ferror(f);
        fclose(f);
        if (ferr) { free(orig); errno = EIO; return -1; }
        orig[len] = '\0';
    } else if (errno != ENOENT) {
        return -1;
    }
    char *rep = NULL;
    size_t rlen = 0;
    int action = transform(orig ? orig : "", len, exists, &rep, &rlen, arg);
    free(orig);
    if (action < 0) { free(rep); return -1; }
    if (action == 1) { free(rep); return 0; }
    char tmp[1024];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) {
        free(rep);
        errno = ENAMETOOLONG;
        return -1;
    }
    FILE *w = fopen(tmp, "wb");
    if (!w) { free(rep); return -1; }
    int err = 0;
    if (rlen > 0 && fwrite(rep, 1, rlen, w) != rlen) err = EIO;
    if (fclose(w) != 0 && !err) err = errno ? errno : EIO;
    free(rep);
    if (err) { unlink(tmp); errno = err; return -1; }
    if (rename(tmp, path) < 0) {
        int saved = errno;
        unlink(tmp);
        errno = saved;
        return -1;
    }
    return 0;
}

static char said[2048]; /* what keys.c reported */
void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(said);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
}

/* Two keyboards, as evdev names them: the built-in one, and a USB one with
 * white space around its name. */
static int fake_fd[2] = { -1, -1 };
static const char *const fake_name[2] = { "AT Translated Set 2 keyboard", "  USB Keyboard " };
static const struct input_id fake_id[2] = { { .bustype = BUS_I8042, .vendor = 1, .product = 1 },
                                            { .bustype = BUS_USB, .vendor = 1133, .product = 49948 } };
static int fixture_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    for (int i = 0; i < 2; i++) {
        if (fd != fake_fd[i]) continue;
        if (request == EVIOCGID) {
            memcpy(arg, &fake_id[i], sizeof fake_id[i]);
            return 0;
        }
        if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) == _IOC_NR(EVIOCGNAME(0))) {
            snprintf(arg, _IOC_SIZE(request), "%s", fake_name[i]);
            return (int)strlen(arg) + 1;
        }
        if (_IOC_TYPE(request) == 'E' && _IOC_NR(request) == _IOC_NR(EVIOCGBIT(EV_KEY, 0))) {
            unsigned long *bits = arg;
            memset(arg, 0, _IOC_SIZE(request));
            bits[KEY_A / (8 * sizeof *bits)] |= 1ul << (KEY_A % (8 * sizeof *bits));
            bits[KEY_ENTER / (8 * sizeof *bits)] |= 1ul << (KEY_ENTER % (8 * sizeof *bits));
            return (int)_IOC_SIZE(request);
        }
        errno = EINVAL;
        return -1;
    }
    return ioctl(fd, request, arg);
}

static int pipe_fds[2], board[2][2];
static int key(int code, int value)
{
    struct input_event ev = { .type = EV_KEY, .code = (unsigned short)code, .value = value };
    assert(write(pipe_fds[1], &ev, sizeof ev) == (ssize_t)sizeof ev);
    return keys_event(pipe_fds[0]);
}
static int tap(int code)
{
    int k = key(code, 1);
    assert(key(code, 0) == 0);
    return k;
}
/* A key with a modifier held (AltGr, Shift: pressed, the key, released). */
static int with(int modifier, int code)
{
    assert(key(modifier, 1) == 0);
    int k = tap(code);
    assert(key(modifier, 0) == 0);
    return k;
}
/* The key typed this text (K_TEXT, or the one ASCII character). */
static int types(int k, const char *text)
{
    const char *t = keys_typed(k);
    return t && strcmp(t, text) == 0 && (strlen(text) == 1 ? k == text[0] : k == K_TEXT);
}

static const char *keytable;
static char dir[256];
static int run_keytable(const char *keymap, const char *out)
{
    pid_t pid = fork();
    if (pid == 0) {
        execl(keytable, keytable, keymap, out, (char *)NULL);
        _exit(127);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int make(const char *keymap)
{
    snprintf(table_path, sizeof table_path, "%s/%s.table", dir, keymap);
    int status = run_keytable(keymap, table_path);
    keys_reload(); /* the table and rc.conf's keys again, as after settings */
    return status;
}

/* A key of keyboard i (of fake_fd). */
static int on(int i, int code, int value)
{
    struct input_event ev = { .type = EV_KEY, .code = (unsigned short)code, .value = value };
    assert(write(i == 0 ? board[0][1] : board[1][1], &ev, sizeof ev) == (ssize_t)sizeof ev);
    return keys_event(fake_fd[i]);
}

static int on_tap(int i, int code)
{
    int k = on(i, code, 1);
    assert(on(i, code, 0) == 0);
    return k;
}

static int has_line(const char *path, const char *text)
{
    char buf[1024] = "";
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);
    return strstr(buf, text) != NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    keytable = argv[1];
    snprintf(dir, sizeof dir, "%s", argv[2]);
    assert(mkdir(dir, 0700) == 0);
    assert(pipe(pipe_fds) == 0);
    char name[64];

    /* US, by evdev code from KEY_RESERVED to KEY_SPACE; no character where a NUL is. */
    static const char normal[] = "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
    static const char shifted[] = "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
    assert(make("us") == 0);
    for (int code = 1; code < (int)sizeof normal - 1; code++) {
        assert(tap(code) == (unsigned char)normal[code]);
        assert(with(KEY_RIGHTSHIFT, code) == (unsigned char)shifted[code]);
    }
    assert(!strcmp(keys_layout_name("layout"), "us") && !strcmp(keys_layout_name("console"), "us"));
    assert(tap(KEY_KP1) == K_EOL && tap(KEY_KP2) == K_DOWN);
    assert(tap(KEY_NUMLOCK) == 0 && tap(KEY_KP1) == '1' && tap(KEY_KP2) == '2');
    assert(tap(KEY_NUMLOCK) == 0 && tap(KEY_KP1) == K_EOL);
    puts("PASS generated US Num Lock: keypad digits when locked and navigation when unlocked");
    assert(keys_layout_name("options") == NULL); /* terminate:ctrl_alt_bksp dropped */
    /* A JIS keyboard with the US layout: Henkan keeps its name, the key
     * left of 1 types ` (Zenkaku_Hankaku is jp's). */
    assert(tap(KEY_GRAVE) == '`' && tap(KEY_HENKAN) == K_ACT_IME_CN);
    puts("PASS us: every key of the old table the same; kbd-model-map's model, terminate: dropped");
    /* Keys past code 255 are in the table by keysym name: KEY_VENDOR is
     * xkeyboard-config's XF86VendorLogo. Bound by that name (a machine
     * profile's key_home), it goes home alone; the default binds it to
     * nothing; with names on, it is named for settings to record. */
    struct keys_spec spec;
    assert(keys_parse("XF86VendorLogo", &spec) == 0 && spec.sym == 0x10081168);
    assert(tap(KEY_VENDOR) == 0 && keys_action_for(-1, KEY_VENDOR, 0) == 0);
    keys_name_any(1);
    assert(tap(KEY_VENDOR) == K_NAMED && keys_last_name(name, sizeof name) == 0 && !strcmp(name, "XF86VendorLogo"));
    keys_name_any(0);
    rc_home = "Super+Esc Ctrl+Alt+Esc Ctrl+Alt+Super XF86VendorLogo";
    keys_reload();
    assert(make("us") == 0);
    assert(key(KEY_VENDOR, 1) == K_ACT_HOME && key(KEY_VENDOR, 2) == 0 && key(KEY_VENDOR, 0) == 0);
    assert(keys_action_for(-1, KEY_VENDOR, 0) == K_ACT_HOME && keys_action_for(-1, KEY_PROG1, 0) == 0);
    rc_home = NULL;
    keys_reload();
    assert(make("us") == 0);
    puts("PASS a key past code 255 by its keysym name: XF86VendorLogo (KEY_VENDOR) home only where key_home names it");
    /* A name that is no keysym name is reported once at load; a valid name
     * the keyboard has no key for (Zenkaku_Hankaku on us) is not. */
    rc_home = "Super+Esc NoSuchKey Ctrl+NoSuchKey Zenkaku_Hankaku";
    said[0] = '\0';
    assert(make("us") == 0);
    assert(key(KEY_LEFTMETA, 1) == 0 && tap(KEY_ESC) == K_ACT_HOME && key(KEY_LEFTMETA, 0) == 0);
    const char *first = strstr(said, "unknown key name NoSuchKey (misspelled, or not a key name)");
    assert(first && !strstr(first + 1, "unknown key name NoSuchKey") && !strstr(said, "Zenkaku_Hankaku"));
    rc_home = NULL;
    assert(make("us") == 0);
    puts("PASS an unknown key name is reported once at load (misspelled, or not a key name); a valid name "
         "without a key here (Zenkaku_Hankaku on us) is not; the other keys still bind");

    /* JIS: its symbols where its keys print them, the keys of its own. */
    assert(make("jp106") == 0);
    assert(!strcmp(keys_layout_name("layout"), "jp") && !strcmp(keys_layout_name("model"), "jp106"));
    assert(key(KEY_LEFTSHIFT, 1) == 0);
    assert(tap(KEY_2) == '"' && tap(KEY_7) == '\'' && tap(KEY_APOSTROPHE) == '*' && tap(KEY_RO) == '_');
    assert(key(KEY_LEFTSHIFT, 0) == 0);
    assert(tap(KEY_LEFTBRACE) == '@' && tap(KEY_APOSTROPHE) == ':' && tap(KEY_EQUAL) == '^' &&
           tap(KEY_YEN) == '\\' && tap(KEY_RO) == '\\' && tap(KEY_A) == 'a');
    /* Its Caps Lock key is Caps Lock alone (caps:capslock, not jp's Eisu), and
     * with Shift as jp has it. */
    const char *jp_options = keys_layout_name("options");
    assert(jp_options && !strcmp(jp_options, "caps:capslock"));
    caps = 0;
    assert(tap(KEY_CAPSLOCK) == 0 && caps && tap(KEY_A) == 'A' && tap(KEY_CAPSLOCK) == 0 && !caps && tap(KEY_A) == 'a');
    assert(with(KEY_LEFTSHIFT, KEY_CAPSLOCK) == 0 && caps && tap(KEY_A) == 'A');
    assert(key(KEY_LEFTSHIFT, 1) == 0 && key(KEY_CAPSLOCK, 1) == 0 && key(KEY_LEFTSHIFT, 0) == 0);
    assert(key(KEY_CAPSLOCK, 0) == 0 && !caps && !caps_code && tap(KEY_A) == 'a'); /* Shift let go first */
    /* Num Lock as in US: keypad navigation, digits while it is locked. */
    num = 0;
    assert(tap(KEY_KP1) == K_EOL && tap(KEY_KP2) == K_DOWN);
    assert(tap(KEY_NUMLOCK) == 0 && num && tap(KEY_KP1) == '1' && tap(KEY_KP2) == '2');
    assert(tap(KEY_NUMLOCK) == 0 && !num && tap(KEY_KP1) == K_EOL);
    puts("PASS jp106: its Caps Lock key locks alone and with Shift (caps:capslock in the table); Num Lock as US");
    /* Henkan right of the space bar Chinese, Muhenkan left of it direct
     * input, Zenkaku_Hankaku (KEY_GRAVE on a JIS keyboard) the width: once
     * however long each is held. */
    assert(key(KEY_HENKAN, 1) == K_ACT_IME_CN && key(KEY_HENKAN, 2) == 0 && key(KEY_HENKAN, 0) == 0);
    assert(keys_last_name(name, sizeof name) == 0 && !strcmp(name, "Henkan_Mode"));
    assert(tap(KEY_MUHENKAN) == K_ACT_IME_RAW && keys_last_name(name, sizeof name) == 0 && !strcmp(name, "Muhenkan"));
    assert(tap(KEY_GRAVE) == K_ACT_IME_WIDTH && keys_last_name(name, sizeof name) == 0 &&
           !strcmp(name, "Zenkaku_Hankaku"));
    assert(tap(KEY_KATAKANAHIRAGANA) == 0 && keys_last_name(name, sizeof name) == 0 &&
           !strcmp(name, "Hiragana_Katakana")); /* nothing bound: free for settings */
    /* settings, waiting for a key to record: that one comes too; the bound
     * ones as they are, letters as letters, modifiers alone not at all. */
    keys_name_any(1);
    assert(tap(KEY_KATAKANAHIRAGANA) == K_NAMED && keys_last_name(name, sizeof name) == 0 &&
           !strcmp(name, "Hiragana_Katakana"));
    assert(tap(KEY_HENKAN) == K_ACT_IME_CN && tap(KEY_A) == 'a' && tap(KEY_LEFTSHIFT) == 0);
    keys_name_any(0);
    assert(tap(KEY_KATAKANAHIRAGANA) == 0);
    assert(key(KEY_LEFTMETA, 1) == 0 && tap(KEY_L) == K_ACT_LOCK && key(KEY_LEFTMETA, 0) == 0);
    assert(key(KEY_LEFTCTRL, 1) == 0 && tap(KEY_SPACE) == K_CTRL_SPACE && key(KEY_LEFTCTRL, 0) == 0);
    rc_width = "Shift+Space Hiragana_Katakana";
    keys_reload();
    assert(tap(KEY_KATAKANAHIRAGANA) == K_ACT_IME_WIDTH && tap(KEY_GRAVE) == 0);
    assert(key(KEY_LEFTSHIFT, 1) == 0 && tap(KEY_SPACE) == K_ACT_IME_WIDTH && key(KEY_LEFTSHIFT, 0) == 0);
    rc_width = NULL;
    puts("PASS jp106: JIS symbols (Shift+2 \", @, :, ^, \\ twice), "
         "Henkan_Mode/Muhenkan/Zenkaku_Hankaku for the input method by keysym name, rc.conf's own keys instead");

    /* German: letters where its keys print them; bindings name letters. */
    assert(make("de") == 0);
    assert(tap(KEY_Y) == 'z' && tap(KEY_Z) == 'y');
    assert(key(KEY_LEFTMETA, 1) == 0 && tap(KEY_L) == K_ACT_LOCK && key(KEY_LEFTMETA, 0) == 0);
    /* Its characters beyond ASCII, with Shift and Caps Lock as xkb has them. */
    assert(types(tap(KEY_SEMICOLON), "ö") && types(with(KEY_LEFTSHIFT, KEY_APOSTROPHE), "Ä"));
    assert(types(tap(KEY_MINUS), "ß") && types(with(KEY_LEFTSHIFT, KEY_3), "§"));
    assert(tap(KEY_CAPSLOCK) == 0);
    assert(types(tap(KEY_APOSTROPHE), "Ä") && types(with(KEY_LEFTSHIFT, KEY_APOSTROPHE), "ä") && tap(KEY_Q) == 'Q');
    assert(tap(KEY_1) == '1' && tap(KEY_CAPSLOCK) == 0 && tap(KEY_Q) == 'q');
    /* AltGr (right Alt here): @ [ ] { } \ | ~ and €, and no Alt. */
    assert(with(KEY_RIGHTALT, KEY_Q) == '@' && with(KEY_RIGHTALT, KEY_8) == '[' && with(KEY_RIGHTALT, KEY_9) == ']');
    assert(with(KEY_RIGHTALT, KEY_7) == '{' && with(KEY_RIGHTALT, KEY_0) == '}' &&
           with(KEY_RIGHTALT, KEY_MINUS) == '\\' && with(KEY_RIGHTALT, KEY_102ND) == '|' &&
           with(KEY_RIGHTALT, KEY_RIGHTBRACE) == '~' && types(with(KEY_RIGHTALT, KEY_E), "€"));
    assert(key(KEY_RIGHTALT, 1) == 0 && !(keys_modifiers() & KEYS_ALT) && key(KEY_RIGHTALT, 0) == 0);
    assert(key(KEY_LEFTALT, 1) == 0 && tap(KEY_Q) == 'q' && (keys_modifiers() & KEYS_ALT) && key(KEY_LEFTALT, 0) == 0);
    /* Dead keys, as the compose table has them: ^ then a is â, then space
     * ^, twice ^; ´ then e é, Shift+´ (`) then a à; one that goes nowhere is
     * dropped with the key after it (libxkbcommon's cancel). */
    assert(tap(KEY_GRAVE) == 0 && types(tap(KEY_A), "â"));
    assert(tap(KEY_GRAVE) == 0 && tap(KEY_SPACE) == '^');
    assert(tap(KEY_GRAVE) == 0 && tap(KEY_GRAVE) == '^');
    assert(tap(KEY_EQUAL) == 0 && types(tap(KEY_E), "é"));
    assert(with(KEY_LEFTSHIFT, KEY_EQUAL) == 0 && types(tap(KEY_A), "à"));
    assert(tap(KEY_GRAVE) == 0 && tap(KEY_Q) == 0 && tap(KEY_Q) == 'q');
    assert(key(KEY_LEFTCTRL, 1) == 0 && tap(KEY_GRAVE) == 0 && tap(KEY_A) == 1 && key(KEY_LEFTCTRL, 0) == 0);
    assert(key(KEY_LEFTCTRL, 1) == 0 && tap(KEY_SEMICOLON) == 0 && key(KEY_LEFTCTRL, 0) == 0); /* Ctrl+ö: none */
    /* A keyboard of its own (per-device modifiers): AltGr the same. */
    int dev[2];
    assert(pipe(dev) == 0);
    keys_take(&dev[0], 1);
    struct input_event ev = { .type = EV_KEY, .code = KEY_RIGHTALT, .value = 1 };
    assert(write(dev[1], &ev, sizeof ev) == (ssize_t)sizeof ev && keys_event(dev[0]) == 0);
    ev.code = KEY_Q;
    assert(write(dev[1], &ev, sizeof ev) == (ssize_t)sizeof ev && keys_event(dev[0]) == '@');
    assert(!(keys_modifiers() & KEYS_ALT));
    keys_release(); /* closes dev[0] */
    close(dev[1]);
    puts("PASS de: QWERTZ letters; Super+L the key that types l; ä ö ß § with Shift and Caps Lock; AltGr's "
         "@ [ ] { } \\ | ~ € and no Alt; dead keys ^ ´ ` composed, cancelled as libxkbcommon does");

    /* British: £ on Shift+3 and € on AltGr+4, typed as they are (no $). */
    assert(make("uk") == 0);
    assert(types(with(KEY_LEFTSHIFT, KEY_3), "£") && with(KEY_LEFTSHIFT, KEY_4) == '$' &&
           types(with(KEY_RIGHTALT, KEY_4), "€"));
    /* French: é on 2, AltGr+0 @, ^ (its own dead key) then e ê. */
    assert(make("fr") == 0);
    assert(types(tap(KEY_2), "é") && with(KEY_LEFTSHIFT, KEY_2) == '2' && with(KEY_RIGHTALT, KEY_0) == '@');
    assert(tap(KEY_LEFTBRACE) == 0 && types(tap(KEY_E), "ê") && tap(KEY_RIGHTBRACE) == '$');
    /* US and JIS have no AltGr: right Alt is Alt. */
    assert(make("jp106") == 0);
    assert(key(KEY_RIGHTALT, 1) == 0 && (keys_modifiers() & KEYS_ALT) && tap(KEY_Q) == 'q' && key(KEY_RIGHTALT, 0) == 0);
    puts("PASS uk: £ and € as typed; fr: é, AltGr's @, its dead ^; jp106: right Alt is Alt");

    /* Modifier positions are the keymap's, including a Ctrl/Caps swap. */
    char model_map[512];
    snprintf(model_map, sizeof model_map, "%s/kbd-model-map", dir);
    FILE *map = fopen(model_map, "w");
    assert(map && fputs("jp-swap jp jp106 - ctrl:swapcaps\n", map) >= 0 && fclose(map) == 0);
    assert(setenv("LOCACHY_KBD_MODEL_MAP", model_map, 1) == 0);
    assert(make("jp-swap") == 0);
    caps = 0;
    assert(with(KEY_CAPSLOCK, KEY_C) == 3 && !caps && keys_modifiers() == 0);
    assert(tap(KEY_LEFTCTRL) == 0 && caps && tap(KEY_A) == 'A');
    assert(tap(KEY_LEFTCTRL) == 0 && !caps && tap(KEY_A) == 'a');
    assert(key(KEY_CAPSLOCK, 1) == 0 && key(KEY_RIGHTCTRL, 1) == 0);
    assert(key(KEY_CAPSLOCK, 0) == 0 && (keys_modifiers() & KEYS_CTRL) && tap(KEY_C) == 3);
    assert(key(KEY_RIGHTCTRL, 0) == 0 && keys_modifiers() == 0);
    assert(unsetenv("LOCACHY_KBD_MODEL_MAP") == 0);
    puts("PASS layout modifiers: swapped Ctrl/Caps and independent simultaneous Control keys");

    /* No layout: refused, the table there (German) kept; no table at all: US. */
    assert(make("de") == 0);
    char kept[512];
    snprintf(kept, sizeof kept, "%s", table_path);
    assert(make("no-such-keymap") == 1);
    assert(access(table_path, F_OK) != 0);
    snprintf(table_path, sizeof table_path, "%s", kept);
    keys_reload();
    assert(tap(KEY_Y) == 'z');
    snprintf(table_path, sizeof table_path, "%s/missing.table", dir);
    keys_reload();
    assert(tap(KEY_Y) == 'y' && tap(KEY_HENKAN) == 0 && keys_layout_name("layout") == NULL);
    assert(keys_layout_load(kept) == 0 && tap(KEY_Y) == 'z'); /* the installer's own */
    puts("PASS an unknown keymap is refused (exit 1, nothing written); without a table, US");

    /* JIS built in (the system's keymap), a US keyboard on USB with its own
     * keymap in keyboards.conf: each types as its own keymap has it, the
     * modifiers and Caps Lock of either count for both. */
    assert(make("jp106") == 0);
    snprintf(tables_dir, sizeof tables_dir, "%s/keymaps", dir);
    snprintf(devices_path, sizeof devices_path, "%s/keyboards.conf", dir);
    char us_table[600];
    snprintf(us_table, sizeof us_table, "%s/us.table", tables_dir);
    assert(mkdir(tables_dir, 0700) == 0 && run_keytable("us", us_table) == 0);
    for (int i = 0; i < 2; i++) {
        assert(pipe(board[i]) == 0);
        fake_fd[i] = board[i][0];
    }
    keys_take(fake_fd, 2);
    char id[KEYS_ID_SIZE];
    assert(keys_device_id(fake_fd[1], id, sizeof id) == 0 && !strcmp(id, "1133:49948:USB_Keyboard"));
    assert(keys_device_id(fake_fd[0], id, sizeof id) == 0 && !strcmp(id, "1:1:AT_Translated_Set_2_keyboard"));
    assert(keys_set_keyboard("1133:49948:USB_Keyboard", "us") == 0);
    assert(keys_set_keyboard("1133:49948:USB_Keyboard", "../us") < 0 && keys_set_keyboard("a b", "us") < 0);
    assert(has_line(devices_path, "1133:49948:USB_Keyboard us\n"));
    keys_reload();
    assert(!strcmp(keys_device_layout(fake_fd[1], "layout"), "us") && !strcmp(keys_device_layout(fake_fd[0], "layout"), "jp"));
    assert(on_tap(0, KEY_LEFTBRACE) == '@' && on_tap(1, KEY_LEFTBRACE) == '[');
    assert(on(0, KEY_LEFTSHIFT, 1) == 0);
    assert(on_tap(0, KEY_2) == '"' && on_tap(1, KEY_2) == '@'); /* Shift of one, 2 of either */
    assert(on(0, KEY_LEFTSHIFT, 0) == 0);
    assert(on(1, KEY_LEFTCTRL, 1) == 0 && on_tap(0, KEY_C) == 3 && on(1, KEY_LEFTCTRL, 0) == 0);
    assert(on_tap(1, KEY_CAPSLOCK) == 0 && on_tap(0, KEY_A) == 'A' && on_tap(1, KEY_A) == 'A');
    assert(on_tap(1, KEY_CAPSLOCK) == 0 && on_tap(0, KEY_A) == 'a');
    assert(on_tap(0, KEY_HENKAN) == K_ACT_IME_CN && on_tap(1, KEY_GRAVE) == '`'); /* jp's width key is jp's */
    assert(keys_device_char(fake_fd[1], KEY_APOSTROPHE, 0) == '\'' && keys_device_char(fake_fd[0], KEY_APOSTROPHE, 0) == ':');
    assert(keys_action_for(fake_fd[0], KEY_GRAVE, 0) == K_ACT_IME_WIDTH &&
           keys_action_for(fake_fd[1], KEY_GRAVE, 0) == 0);
    struct keys_keyboard kb[4];
    assert(keys_keyboards(kb, 4) == 2);
    assert(!strcmp(kb[0].keymap, "jp106") && !kb[0].own && !strcmp(kb[0].name, "AT Translated Set 2 keyboard"));
    assert(!strcmp(kb[1].keymap, "us") && kb[1].own && !kb[1].missing);
    /* Its keymap's table missing: it types as the system's meanwhile, and says so. */
    assert(keys_set_keyboard("1133:49948:USB_Keyboard", "de") == 0);
    keys_reload();
    assert(on_tap(1, KEY_LEFTBRACE) == '@' && keys_keyboards(kb, 4) == 2 && kb[1].own && kb[1].missing);
    assert(keys_set_keyboard("1133:49948:USB_Keyboard", NULL) == 0 && !has_line(devices_path, "USB_Keyboard"));
    keys_reload();
    assert(keys_keyboards(kb, 4) == 2 && !kb[1].own && !strcmp(kb[1].keymap, "jp106"));
    assert(on_tap(0, KEY_Y) == 'y' && on_tap(1, KEY_Y) == 'y');
    assert(keys_set_keyboard("1133:49948:USB_Keyboard", "us") == 0);
    keys_reload();
    assert(count == 2 && on_tap(0, KEY_Y) == 'y' && on_tap(1, KEY_Y) == 'y');
    assert(on_tap(0, KEY_LEFTBRACE) == '@' && on_tap(1, KEY_LEFTBRACE) == '[');
    puts("PASS direct-input setup, clearing and re-enabling layouts keep both keyboard queues live, including y");
    keys_release();
    close(board[0][1]);
    close(board[1][1]);
    puts("PASS jp106 built in and a us keyboard of its own: [ and @, Shift+2 \" and @, Ctrl and Caps Lock of "
         "either for both, its keymap saved by its sway name; a missing table falls back and is reported");

    /* The system's us, the built-in one jp106 of its own, both read by a
     * program that does not give them to keys.c (the shared display's bar,
     * with the keyboards process 1 lends it): each still has its own table. */
    char jp_table[600];
    snprintf(jp_table, sizeof jp_table, "%s/jp106.table", tables_dir);
    assert(run_keytable("jp106", jp_table) == 0);
    assert(keys_set_keyboard("1133:49948:USB_Keyboard", NULL) == 0);
    assert(keys_set_keyboard("1:1:AT_Translated_Set_2_keyboard", "jp106") == 0);
    for (int i = 0; i < 2; i++) {
        assert(pipe(board[i]) == 0);
        fake_fd[i] = board[i][0];
    }
    assert(make("us") == 0 && count == 0);
    assert(!strcmp(keys_device_layout(fake_fd[0], "layout"), "jp") && !strcmp(keys_device_layout(fake_fd[1], "layout"), "us"));
    assert(keys_device_char(fake_fd[0], KEY_APOSTROPHE, 0) == ':' && keys_device_char(fake_fd[1], KEY_APOSTROPHE, 0) == '\'');
    assert(keys_device_char(fake_fd[0], KEY_2, 1) == '"' && keys_device_char(fake_fd[1], KEY_2, 1) == '@');
    assert(keys_action_for(fake_fd[0], KEY_GRAVE, 0) == K_ACT_IME_WIDTH &&
           keys_action_for(fake_fd[1], KEY_GRAVE, 0) == 0);
    assert(keys_set_keyboard("1:1:AT_Translated_Set_2_keyboard", NULL) == 0);
    keys_reload(); /* as settings, then SIGHUP to the bar */
    assert(!strcmp(keys_device_layout(fake_fd[0], "layout"), "us") && keys_device_char(fake_fd[0], KEY_APOSTROPHE, 0) == '\'');
    for (int i = 0; i < 2; i++) {
        close(board[i][0]);
        close(board[i][1]);
    }
    puts("PASS us for the system, jp106 for the built-in one, read by the bar: its layout, characters and "
         "keys by its id; the system's again after it is cleared");

    /* The system's us, the built-in one jp106 of its own, and a US keyboard
     * on USB plugged in later, with no entry: in a direct program given it
     * while it runs (keys_update, as process 1 lends a new keyboard), the USB
     * one types the system's us and its Caps Lock locks; the built-in one
     * types JIS, its Caps Lock key locking alone and with Shift. The entry
     * names the built-in one only. */
    assert(keys_set_keyboard("1:1:AT_Translated_Set_2_keyboard", "jp106") == 0);
    keys_reload();
    for (int i = 0; i < 2; i++) {
        assert(pipe(board[i]) == 0);
        fake_fd[i] = board[i][0];
    }
    keys_take(&fake_fd[0], 1); /* the built-in one alone */
    caps = 0;
    assert(on_tap(0, KEY_LEFTBRACE) == '@' && on_tap(0, KEY_CAPSLOCK) == 0 && caps && on_tap(0, KEY_CAPSLOCK) == 0 && !caps);
    int plugged[2] = { dup(fake_fd[0]), fake_fd[1] };
    keys_update(plugged, 2); /* the USB one plugged in */
    assert(count == 2 && !strcmp(keys_device_layout(fake_fd[1], "layout"), "us"));
    assert(on_tap(1, KEY_LEFTBRACE) == '[' && on_tap(1, KEY_APOSTROPHE) == '\'' && on_tap(0, KEY_APOSTROPHE) == ':');
    assert(on_tap(1, KEY_CAPSLOCK) == 0 && caps && on_tap(1, KEY_A) == 'A' && on_tap(0, KEY_A) == 'A');
    assert(on_tap(1, KEY_CAPSLOCK) == 0 && !caps && on_tap(1, KEY_A) == 'a');
    assert(on_tap(0, KEY_CAPSLOCK) == 0 && caps && on_tap(1, KEY_A) == 'A' && on_tap(0, KEY_CAPSLOCK) == 0 && !caps);
    assert(on(0, KEY_LEFTSHIFT, 1) == 0 && on_tap(0, KEY_CAPSLOCK) == 0 && on(0, KEY_LEFTSHIFT, 0) == 0 && caps);
    assert(on_tap(1, KEY_B) == 'B' && on_tap(1, KEY_CAPSLOCK) == 0 && !caps);
    /* Num Lock of either keyboard for both. */
    num = 0;
    assert(on_tap(0, KEY_NUMLOCK) == 0 && num && on_tap(1, KEY_KP1) == '1' && on_tap(0, KEY_KP2) == '2');
    assert(on_tap(1, KEY_NUMLOCK) == 0 && !num && on_tap(0, KEY_KP1) == K_EOL);
    assert(keys_keyboards(kb, 4) == 2 && kb[0].own && !strcmp(kb[0].keymap, "jp106") && !kb[1].own &&
           !strcmp(kb[1].keymap, "us"));
    keys_release();
    close(board[0][1]);
    close(board[1][1]);
    puts("PASS us for the system, jp106 for the built-in one, a USB keyboard plugged in with no entry: the USB one "
         "types us and its Caps Lock locks; the built-in one JIS, its Caps Lock key locking alone and with Shift; "
         "Num Lock of either for both");
    return 0;
}
