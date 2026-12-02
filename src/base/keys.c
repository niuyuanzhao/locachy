/*
 * The keyboard through evdev, plus configurable global keybindings from
 * /etc/locachy/rc.conf over the machine profile (keys_settings: key_home,
 * key_lock, key_search, the input method's, volume, microphone and
 * brightness keys), by keysym name or character (keys_parse). Keys type as
 * the layout's key table has them (keytable): with Shift, Caps Lock and
 * AltGr, any character (K_TEXT beyond ASCII), and the dead keys' sequences
 * of libxkbcommon's compose table. A keyboard named
 * in keyboards.conf types with its own keymap's table, the others with the
 * system's (rc.conf's keymap); every keyboard's modifiers count together,
 * each by its own table's roles, and Caps Lock is one.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"
#include "include/wayland-backend.h"
#include "include/tty-backend.h"
#ifdef CONFIG_WAYLAND
#include <xkbcommon/xkbcommon.h>
#endif

/* The input devices as sysfs has them (eventN/device), for the keyboards'
 * list of a program that holds none (keys_keyboards). */
#ifndef KEYS_SYSFS_INPUT
#define KEYS_SYSFS_INPUT "/sys/class/input"
#endif

#define MAX_KEYBOARDS 8
#define MAX_BINDINGS  64
#define MAX_HIGH      256 /* keys past code 255 with a keysym (KEY_VENDOR's XF86VendorLogo) */
#define KEYSYM_NAME   32  /* a keysym name and its NUL (XF86MonBrightnessCycle) */

/* US, when there is no key table: what the character keys type, and the
 * keysyms of the others xkeyboard-config's pc and inet symbols give these
 * evdev codes (the keys rc.conf's defaults name, and those keys_sym_to_key
 * and the raw keys need). */
static const char normal[] = "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
static const char shifted[] = "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
static const struct {
    unsigned short code;
    uint32_t sym;
    const char *name;
} us_named[] = {
    { KEY_ESC, 0xff1b, "Escape" }, { KEY_BACKSPACE, 0xff08, "BackSpace" }, { KEY_TAB, 0xff09, "Tab" },
    { KEY_ENTER, 0xff0d, "Return" }, { KEY_SPACE, 0x20, "space" },
    { KEY_LEFTSHIFT, 0xffe1, "Shift_L" }, { KEY_RIGHTSHIFT, 0xffe2, "Shift_R" },
    { KEY_LEFTCTRL, 0xffe3, "Control_L" }, { KEY_RIGHTCTRL, 0xffe4, "Control_R" },
    { KEY_LEFTALT, 0xffe9, "Alt_L" }, { KEY_RIGHTALT, 0xffea, "Alt_R" },
    { KEY_LEFTMETA, 0xffeb, "Super_L" }, { KEY_RIGHTMETA, 0xffec, "Super_R" },
    { KEY_CAPSLOCK, 0xffe5, "Caps_Lock" }, { KEY_NUMLOCK, 0xff7f, "Num_Lock" },
    { KEY_F1, 0xffbe, "F1" }, { KEY_F2, 0xffbf, "F2" }, { KEY_F3, 0xffc0, "F3" }, { KEY_F4, 0xffc1, "F4" },
    { KEY_F5, 0xffc2, "F5" }, { KEY_F6, 0xffc3, "F6" }, { KEY_F7, 0xffc4, "F7" }, { KEY_F8, 0xffc5, "F8" },
    { KEY_F9, 0xffc6, "F9" }, { KEY_F10, 0xffc7, "F10" }, { KEY_F11, 0xffc8, "F11" }, { KEY_F12, 0xffc9, "F12" },
    { KEY_UP, 0xff52, "Up" }, { KEY_DOWN, 0xff54, "Down" }, { KEY_LEFT, 0xff51, "Left" }, { KEY_RIGHT, 0xff53, "Right" },
    { KEY_HOME, 0xff50, "Home" }, { KEY_END, 0xff57, "End" }, { KEY_PAGEUP, 0xff55, "Prior" },
    { KEY_PAGEDOWN, 0xff56, "Next" }, { KEY_INSERT, 0xff63, "Insert" }, { KEY_DELETE, 0xffff, "Delete" },
    { KEY_KPENTER, 0xff8d, "KP_Enter" },
    { KEY_MUTE, 0x1008ff12, "XF86AudioMute" }, { KEY_VOLUMEDOWN, 0x1008ff11, "XF86AudioLowerVolume" },
    { KEY_VOLUMEUP, 0x1008ff13, "XF86AudioRaiseVolume" }, { KEY_MICMUTE, 0x1008ffb2, "XF86AudioMicMute" },
    { KEY_BRIGHTNESSDOWN, 0x1008ff03, "XF86MonBrightnessDown" },
    { KEY_BRIGHTNESSUP, 0x1008ff02, "XF86MonBrightnessUp" }, { KEY_PROG1, 0x1008ff41, "XF86Launch1" },
};

/* The layout's key table, written by keytable from rc.conf's keymap: for
 * each key and state (1 Shift, 2 Caps Lock, 4 AltGr, 8 Num Lock) its keysym and the
 * character it types (Unicode, 0 for none), its keysym name (Henkan_Mode),
 * the keys that are AltGr, the dead keys' sequences, and the layout's X
 * names (the shared display's: locachy-seat). Read at the first key, again
 * after keys_reload. */
#ifndef KEYS_TABLE
#define KEYS_TABLE "/usr/local/share/locachy/keymap.table"
#endif
/* Keyboards with a keymap of their own: "IDENTIFIER KEYMAP" lines (the
 * identifier as keys_device_id gives it, the keymap a console keymap name as
 * rc.conf's), and their keymaps' tables, KEYS_TABLES/KEYMAP.table (make.sh
 * and settings write them with keytable). */
#ifndef KEYS_DEVICES
#define KEYS_DEVICES "/etc/locachy/keyboards.conf"
#endif
#ifndef KEYS_TABLES
#define KEYS_TABLES "/usr/local/share/locachy/keymaps"
#endif
#define NSTATES 16
#define MAX_SEQUENCE 6
#define MAX_RESULT 4
struct sequence {
    uint32_t keys[MAX_SEQUENCE], out[MAX_RESULT];
    unsigned char n, nout;
};

struct binding {
    int code;
    uint8_t ctrl, alt, shift, meta;
    int action;
};

/* A key table, and rc.conf's keys bound to its keys. The keys past code 255
 * only by their first state's keysym (they type nothing). */
struct table {
    uint32_t syms[NSTATES][256], chars[NSTATES][256];
    char keysym[256][KEYSYM_NAME];
    struct {
        unsigned short code;
        uint32_t sym;
        char name[KEYSYM_NAME];
    } high[MAX_HIGH];
    int nhigh;
    unsigned char altgr_key[256], modifier_role[256];
    struct sequence *sequences;
    int nsequences;
    char layout_names[5][64]; /* console, layout, model, variant, options */
    char keymap[64];          /* keyboards.conf's name of it; the system's: "" */
    struct binding bindings[MAX_BINDINGS];
    int nbindings, bindings_loaded;
    int generated; /* read from a key table (not the built-in US) */
};
/* The system's first, then those keyboards use. */
#define MAX_TABLES (MAX_KEYBOARDS + 1)
static struct table tables[MAX_TABLES];
static int ntables = 1;
static uint32_t pending[MAX_SEQUENCE]; /* the dead keys' sequence being typed */
static int npending;
static char typed_text[4 * MAX_RESULT + 1]; /* K_TEXT's */
static const char *const layout_fields[5] = { "console", "layout", "model", "variant", "options" };
static int table_read;

static int keyboards[MAX_KEYBOARDS];
static uint32_t kbd_rdev[MAX_KEYBOARDS]; /* cached raw device id: st_rdev + 1 or fd + 1 */
static char paths[MAX_KEYBOARDS][32]; /* process 1: to open them again */
static signed char device_table[MAX_KEYBOARDS]; /* each one's table; -1: not looked up yet */
static int count;

#define KQ_CAP 64
struct kq_item {
    struct key_queued q; /* first: keys_purge_repeats */
    struct table *tb;
    char text[4 * MAX_RESULT + 1];
};
static struct kq_item kq[KQ_CAP];
static int kq_head, kq_len;
static int kq_has_mods;
static int kq_mods;

static uint32_t fd_raw_id(int fd)
{
    struct stat identity;
    return fstat(fd, &identity) == 0 && S_ISCHR(identity.st_mode) ?
           (uint32_t)identity.st_rdev + 1u : (uint32_t)fd + 1u;
}
/* The tables of keyboards this process reads that are not among those
 * (the shared display's bar reads the ones process 1 lends it), by id. */
static struct {
    char id[KEYS_ID_SIZE];
    signed char table;
} others[MAX_KEYBOARDS];
static int nothers;
/* Track physical keys independently even when two share a modifier role. */
static unsigned char modifiers[MAX_KEYBOARDS][256], unowned_modifiers[256];
/* Each one's queue overflowed: its events dropped up to the next SYN_REPORT.
 * Cleared when the set changes (a stale mark would drop a live key). */
static unsigned char dropping[MAX_KEYBOARDS];
static int shift, ctrl, alt, meta, altgr;
static int caps; /* Caps Lock locked: letters in capitals (with Shift, small) */
static int num;  /* Num Lock: the key table's resolved keypad symbols */
static int caps_code; /* a key that was Caps Lock only with Shift when pressed (jp's Eisu) */
static int last_code; /* the last key pressed, not a modifier */
static struct table *last_table = &tables[0]; /* that key's keyboard's */
static int name_any;  /* keys_name_any */

/* The input method (ime.c), in the programs that have it: Caps Lock's key
 * and state (Rime passes keys by while it is locked). */
__attribute__((weak)) void ime_caps_key(int pressed, int locked);
__attribute__((weak)) void ime_set_caps(int locked);


static int has(const unsigned long *bits, int n)
{
    return (bits[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1;
}

static int leds_shown; /* keys_leds */
static int open_mode = O_RDONLY; /* O_RDWR once keys_leds is called */

/* The locks onto the keyboards' LEDs while this process shows them, as
 * libinput's evdev_device_led_update writes them: EV_LED events, then a
 * SYN_REPORT. The input core passes on only an LED that changes; a keyboard
 * without that LED ignores it. The LEDs are only written, never read back
 * for the locks: a keyboard whose LED its firmware drives (an embedded
 * controller's Caps Lock LED) may not report what was written (EVIOCGLED). */
static void show_locks(void)
{
    struct input_event ev[3] = {
        { .type = EV_LED, .code = LED_CAPSL, .value = caps },
        { .type = EV_LED, .code = LED_NUML, .value = num },
        { .type = EV_SYN, .code = SYN_REPORT },
    };
    for (int i = 0; leds_shown && i < count; i++) {
        while (write(keyboards[i], ev, sizeof ev) < 0 && errno == EINTR) {
        }
    }
}

int keys_locks(void)
{
    return (caps ? KEYS_LOCK_CAPS : 0) | (num ? KEYS_LOCK_NUM : 0);
}

void keys_set_locks(int locks)
{
    int was = caps;
    caps = !!(locks & KEYS_LOCK_CAPS);
    num = !!(locks & KEYS_LOCK_NUM);
    if (caps != was && ime_set_caps) {
        ime_set_caps(caps);
    }
    show_locks();
}

/* Caps Lock owned by a negotiated link (keys_caps_owner): its state is set
 * with keys_set_caps, which never touches Num Lock, and a Caps key here changes
 * nothing, so the LEDs follow the owner alone. Process 1 and the link's frontend
 * each hold their own copy; only the owner's answer is authoritative. */
static int caps_owned;

void keys_caps_owner(int on)
{
    caps_owned = !!on;
}

void keys_set_caps(int on)
{
    int was = caps;
    caps = !!on;
    if (caps != was && ime_set_caps) {
        ime_set_caps(caps);
    }
    show_locks();
}

void keys_leds(int on)
{
    open_mode = O_RDWR;
    leds_shown = on;
    show_locks();
}

static void add_binding(struct table *tb, int code, int c, int a, int s, int m, int action)
{
    if (tb->nbindings >= MAX_BINDINGS) {
        return;
    }
    tb->bindings[tb->nbindings++] = (struct binding){
        .code = code,
        .ctrl = (uint8_t)c,
        .alt = (uint8_t)a,
        .shift = (uint8_t)s,
        .meta = (uint8_t)m,
        .action = action
    };
}

/* A modifier key's role by its keysym (keys_sym_modifier), and Num Lock's. */
static int sym_role(uint32_t sym)
{
    return sym == 0xff7f ? KEYS_NUM : keys_sym_modifier(sym); /* Num_Lock */
}

/* US, without a table: Caps Lock turns letters only, as xkb's Lock does;
 * no AltGr, no dead keys. */
static void us_states(struct table *tb)
{
    for (size_t i = 0; i < sizeof normal - 1; i++) {
        uint32_t n = (unsigned char)normal[i], u = (unsigned char)shifted[i];
        int letter = isalpha((int)n);
        for (int st = 0; st < NSTATES; st++) {
            int up = !!(st & 1) != (letter && (st & 2));
            tb->chars[st][i] = up ? u : n;
            if (tb->chars[st][i] >= 0x20) tb->syms[st][i] = tb->chars[st][i]; /* Latin-1 keysyms */
        }
    }
    for (size_t k = 0; k < sizeof us_named / sizeof us_named[0]; k++) {
        int code = us_named[k].code;
        for (int st = 0; st < NSTATES; st++) tb->syms[st][code] = us_named[k].sym;
        snprintf(tb->keysym[code], sizeof tb->keysym[code], "%s", us_named[k].name);
        tb->modifier_role[code] = (unsigned char)sym_role(us_named[k].sym);
    }
}

/* The keysym code gives in state st (keys past 255 in any state their first
 * one's); 0 for none. */
static uint32_t table_sym(const struct table *tb, int st, int code)
{
    if (code > 0 && code < 256) return tb->syms[st][code];
    for (int i = 0; i < tb->nhigh; i++) {
        if (tb->high[i].code == code) return tb->high[i].sym;
    }
    return 0;
}

/* code's keysym name, or NULL. */
static const char *table_name(const struct table *tb, int code)
{
    if (code > 0 && code < 256) return tb->keysym[code][0] ? tb->keysym[code] : NULL;
    for (int i = 0; i < tb->nhigh; i++) {
        if (tb->high[i].code == code) return tb->high[i].name;
    }
    return NULL;
}

/* The table at path into tb: 0, or -1 when there is none (tb types US). */
static int load_table(struct table *tb, const char *path)
{
    free(tb->sequences);
    memset(tb, 0, sizeof *tb);
    us_states(tb);
    FILE *f = path ? fopen(path, "re") : NULL;
    if (!f) {
        if (path) say("keys: cannot read the key table %s: %s", path, strerror(errno));
        return -1;
    }
    static uint32_t got_syms[NSTATES][256], got_chars[NSTATES][256];
    memset(got_syms, 0, sizeof got_syms);
    memset(got_chars, 0, sizeof got_chars);
    static char names[256][KEYSYM_NAME];
    memset(names, 0, sizeof names);
    char line[768];
    unsigned char roles[256] = { 0 };
    int keys = 0, size = 0, explicit_roles = 0, nhigh = 0;
    while (fgets(line, sizeof line, f)) {
        int code, at;
        char name[KEYSYM_NAME], field[16], value[64];
        if (sscanf(line, "key %d %31s%n", &code, name, &at) == 2) {
            unsigned sym0;
            if (line[at] != ' ' && line[at] != '\n' && line[at] != '\0') continue; /* a longer name: not ours */
            if (code > 255 && code < (int)BASE_RAW_CODES && nhigh < MAX_HIGH &&
                sscanf(line + at, " %x:", &sym0) == 1) {
                tb->high[nhigh].code = (unsigned short)code;
                tb->high[nhigh].sym = sym0;
                memcpy(tb->high[nhigh++].name, name, sizeof name);
            }
            if (code < 1 || code > 255) continue;
            for (int st = 0; st < NSTATES; st++) {
                unsigned sym, ch;
                int used;
                if (sscanf(line + at, " %x:%x%n", &sym, &ch, &used) != 2) {
                    /* Tables made before Num Lock had eight states. */
                    if (st == 8) {
                        for (int t = 8; t < NSTATES; t++) {
                            got_syms[t][code] = got_syms[t - 8][code];
                            got_chars[t][code] = got_chars[t - 8][code];
                        }
                    }
                    break;
                }
                got_syms[st][code] = sym;
                got_chars[st][code] = ch < 0x110000 ? ch : 0;
                at += used;
            }
            memcpy(names[code], name, sizeof name);
            keys++;
        } else if (sscanf(line, "modifier %d %d", &code, &at) == 2) {
            if (code > 0 && code < 256 && at >= 0 && at < 128) {
                roles[code] = (unsigned char)at;
                explicit_roles = 1;
            }
        } else if (sscanf(line, "altgr %d", &code) == 1) {
            if (code > 0 && code < 256) tb->altgr_key[code] = 1;
        } else if (strncmp(line, "compose ", 8) == 0) {
            struct sequence q = { .n = 0 };
            char *t = line + 8, *end;
            while (q.n < MAX_SEQUENCE && *t && *t != ':') {
                unsigned long v = strtoul(t, &end, 16);
                if (end == t) break;
                q.keys[q.n++] = (uint32_t)v;
                t = end + strspn(end, " ");
            }
            if (*t++ != ':' || q.n < 2) continue;
            for (unsigned long v; q.nout < MAX_RESULT && (v = strtoul(t, &end, 16), end != t); t = end) {
                q.out[q.nout++] = v < 0x110000 ? (uint32_t)v : 0xFFFD;
            }
            if (q.nout == 0) continue;
            if (tb->nsequences == size) {
                size = size ? 2 * size : 256;
                struct sequence *more = realloc(tb->sequences, (size_t)size * sizeof *tb->sequences);
                if (!more) continue;
                tb->sequences = more;
            }
            tb->sequences[tb->nsequences++] = q;
        } else if (sscanf(line, "%15s %63s", field, value) == 2) {
            for (int i = 0; i < 5; i++) {
                if (strcmp(field, layout_fields[i]) == 0 && strcmp(value, "-") != 0) {
                    snprintf(tb->layout_names[i], sizeof tb->layout_names[i], "%s", value);
                }
            }
        }
    }
    fclose(f);
    if (keys == 0) { /* US, as without a table */
        say("keys: the key table %s has no keys", path);
        memset(tb->altgr_key, 0, sizeof tb->altgr_key);
        free(tb->sequences);
        tb->sequences = NULL;
        tb->nsequences = 0;
        return -1;
    }
    memcpy(tb->syms, got_syms, sizeof tb->syms);
    memcpy(tb->chars, got_chars, sizeof tb->chars);
    memcpy(tb->keysym, names, sizeof tb->keysym);
    tb->nhigh = nhigh;
    tb->generated = 1;
    memset(tb->modifier_role, 0, sizeof tb->modifier_role);
    for (int code = 1; code < 256; code++) {
        tb->modifier_role[code] = explicit_roles ? roles[code] :
                                  (unsigned char)(tb->altgr_key[code] ? KEYS_ALTGR : sym_role(tb->syms[0][code]));
    }
    return 0;
}

/* The keyboards' own tables go; each keyboard's is looked up again. */
static void drop_device_tables(void)
{
    for (int t = 1; t < ntables; t++) {
        free(tables[t].sequences);
        tables[t].sequences = NULL;
    }
    ntables = 1;
    memset(device_table, -1, sizeof device_table);
    nothers = 0;
    last_table = &tables[0];
}

int keys_layout_load(const char *path)
{
    table_read = 1;
    npending = 0;
    drop_device_tables();
    return load_table(&tables[0], path);
}

static void read_table(void)
{
    if (!table_read) keys_layout_load(KEYS_TABLE);
}

/* As sway names input devices: vendor:product:name, the name without white
 * space around it, its spaces and unprintable bytes as _. */
static void format_device_id(unsigned vendor, unsigned product, const char *device_name, char *out, size_t size)
{
    char name[256];
    snprintf(name, sizeof name, "%s", device_name);
    char *s = name, *e = name + strlen(name);
    while (isspace((unsigned char)*s)) s++;
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    for (char *p = s; *p; p++) {
        if (*p == ' ' || !isprint((unsigned char)*p)) *p = '_';
    }
    snprintf(out, size, "%u:%u:%s", vendor, product, s);
}

int keys_device_id(int fd, char *out, size_t size)
{
    struct input_id id;
    char name[256] = "";
    if (ioctl(fd, EVIOCGID, &id) < 0 || ioctl(fd, EVIOCGNAME(sizeof name - 1), name) < 0) {
        return -1;
    }
    format_device_id(id.vendor, id.product, name, out, size);
    return 0;
}

/* A console keymap's name as keyboards.conf and the tables' file names have
 * it: letters, digits, . _ -, not first a dot. */
static int keymap_name(const char *s)
{
    if (!s[0] || s[0] == '.' || strlen(s) >= sizeof tables[0].keymap) return 0;
    for (; *s; s++) {
        if (!isalnum((unsigned char)*s) && !strchr("._-", *s)) return 0;
    }
    return 1;
}

/* keyboards.conf's keymap for the keyboard id: 0, or -1 when it has none. */
static int device_keymap(const char *id, char *keymap, size_t size)
{
    FILE *f = fopen(KEYS_DEVICES, "re");
    char line[512], name[KEYS_ID_SIZE], map[64];
    int found = -1;
    while (f && found < 0 && fgets(line, sizeof line, f)) {
        if (line[0] == '#' || sscanf(line, "%299s %63s", name, map) != 2) continue;
        if (strcmp(name, id) == 0 && keymap_name(map)) {
            snprintf(keymap, size, "%s", map);
            found = 0;
        }
    }
    if (f) fclose(f);
    return found;
}

/* Keyboard fd's table: its own keymap's (keyboards.conf), read once for all
 * keyboards with that keymap; the system's for the others, and when its own
 * table is missing. */
static int resolve(int fd)
{
    char id[KEYS_ID_SIZE], keymap[64], path[sizeof KEYS_TABLES + 72];
    if (keys_device_id(fd, id, sizeof id) < 0 || device_keymap(id, keymap, sizeof keymap) < 0 ||
        strcmp(keymap, tables[0].layout_names[0]) == 0) {
        return 0;
    }
    for (int t = 1; t < ntables; t++) {
        if (strcmp(tables[t].keymap, keymap) == 0) return t;
    }
    snprintf(path, sizeof path, "%s/%s.table", KEYS_TABLES, keymap);
    if (ntables == MAX_TABLES || load_table(&tables[ntables], path) < 0) {
        say("keys: no key table %s for keyboard %s; it types as the system's", path, id);
        return 0;
    }
    snprintf(tables[ntables].keymap, sizeof tables[0].keymap, "%s", keymap);
    return ntables++;
}

static struct table *device_table_of(int i)
{
    read_table();
    if (device_table[i] < 0) device_table[i] = (signed char)resolve(keyboards[i]);
    return &tables[device_table[i]];
}

/* The table fd types with: a keyboard's of those, or another's by its id
 * (looked up once until keys_reload); not a keyboard, the system's. */
static struct table *table_of(int fd)
{
    for (int i = 0; i < count; i++) {
        if (keyboards[i] == fd) return device_table_of(i);
    }
    read_table();
    char id[KEYS_ID_SIZE];
    if (keys_device_id(fd, id, sizeof id) < 0) return &tables[0];
    for (int i = 0; i < nothers; i++) {
        if (strcmp(others[i].id, id) == 0) return &tables[others[i].table];
    }
    int t = resolve(fd);
    if (nothers == MAX_KEYBOARDS) {
        memmove(others, others + 1, (size_t)--nothers * sizeof *others);
    }
    snprintf(others[nothers].id, sizeof others[0].id, "%s", id);
    others[nothers++].table = (signed char)t;
    return &tables[t];
}

int keys_modifier(int code)
{
    read_table();
    return code > 0 && code < 256 ? tables[0].modifier_role[code] : 0;
}

static const char *layout_name(const struct table *tb, const char *field)
{
    for (int i = 0; i < 5; i++) {
        if (strcmp(field, layout_fields[i]) == 0) return tb->layout_names[i][0] ? tb->layout_names[i] : NULL;
    }
    return NULL;
}

const char *keys_layout_name(const char *field)
{
    read_table();
    return layout_name(&tables[0], field);
}

const char *keys_device_layout(int fd, const char *field)
{
    return layout_name(table_of(fd), field);
}

static int table_char(const struct table *tb, int code, int with_shift)
{
    uint32_t c = code > 0 && code < 256 ? tb->chars[!!with_shift][code] : 0;
    return c < 0x80 ? (int)c : 0;
}

int keys_char(int code, int with_shift)
{
    read_table();
    return table_char(&tables[0], code, with_shift);
}

int keys_device_char(int fd, int code, int with_shift)
{
    return table_char(table_of(fd), code, with_shift);
}

const char *keys_text(void)
{
    if (wl_backend_active()) {
#ifdef CONFIG_WAYLAND
        return wl_backend_text();
#endif
    }
#ifdef CONFIG_TTY
    if (tty_backend_active()) {
        return tty_backend_text();
    }
#endif
    return typed_text;
}

/* Keys that never stand alone in a binding: the modifiers, the locks, Esc. */
static int never_alone(uint32_t sym)
{
    return keys_sym_is_modifier(sym) || sym == 0xff14 || sym == 0xff1b; /* Scroll_Lock, Escape */
}

/* The system's key table's keysym of a key named name (exact case first,
 * then any); 0 when no key has it: keys_parse's (key-action.c). */
uint32_t keys_table_sym(const char *name)
{
    read_table();
    const struct table *tb = &tables[0];
    for (int pass = 0; pass < 2; pass++) {
        int (*same)(const char *, const char *) = pass ? strcasecmp : strcmp;
        for (int code = 1; code < 256; code++) {
            if (tb->keysym[code][0] && same(tb->keysym[code], name) == 0) return tb->syms[0][code];
        }
        for (int i = 0; i < tb->nhigh; i++) {
            if (same(tb->high[i].name, name) == 0) return tb->high[i].sym;
        }
    }
    return 0;
}

/* rc.conf's key values, read once (again after keys_reload), bound to the
 * keys of each table that has them. */
static char key_values[KEYS_SETTINGS_MAX][256];
static int key_values_read;

static void on_key_rc(const char *name, const char *value, void *arg)
{
    (void)arg;
    for (size_t i = 0; i < KEYS_SETTINGS_MAX && keys_settings[i].key; i++) {
        if (strcmp(name, keys_settings[i].key) == 0) snprintf(key_values[i], sizeof key_values[i], "%s", value);
    }
}

/* Whether name is a keysym name: xkbcommon's where the program has it;
 * else (the static programs) a name of the system's key table or of a
 * built-in default (Zenkaku_Hankaku is one, though only JIS layouts have
 * its key). Without either, nothing can tell, and nothing is said. */
static int name_known(const struct table *tb, const char *name, int *can_tell)
{
#ifdef CONFIG_WAYLAND
    (void)tb;
    *can_tell = 1;
    return xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE) != XKB_KEY_NoSymbol;
#else
    *can_tell = tb->generated;
    for (int code = 1; code < 256; code++) {
        if (strcasecmp(tb->keysym[code], name) == 0) return 1;
    }
    for (int i = 0; i < tb->nhigh; i++) {
        if (strcasecmp(tb->high[i].name, name) == 0) return 1;
    }
    for (size_t i = 0; keys_settings[i].key; i++) {
        char buf[256], *save = NULL;
        snprintf(buf, sizeof buf, "%s", keys_settings[i].value);
        for (char *tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
            struct keys_spec d;
            if (keys_parse(tok, &d) == 0 && d.name[0] && strcasecmp(d.name, name) == 0) return 1;
        }
    }
    return 0;
#endif
}

/* Names reported since the last keys_reload: each once. */
static char reported[16][64];
static int nreported;

static void report_unknown(const char *name)
{
    for (int i = 0; i < nreported; i++) {
        if (strcmp(reported[i], name) == 0) return;
    }
    if (nreported < (int)(sizeof reported / sizeof reported[0])) {
        snprintf(reported[nreported++], sizeof reported[0], "%s", name);
    }
    say("keys: unknown key name %s (misspelled, or not a key name); not bound", name);
}

/* The keys of a key_ value bound to action on table tb's keys: a character
 * on each key that types it, a keysym name on each key that has it (none on
 * a keyboard without it), modifiers alone on any modifier key. A malformed
 * key, and (on the system's table) a name that is no keysym name, are
 * reported; a valid name this keyboard has no key for is not. */
static void bind_value(struct table *tb, const char *rc_key, const char *value, int action)
{
    char buf[256], *save = NULL;
    snprintf(buf, sizeof buf, "%s", value);
    for (char *p = buf; *p; p++) {
        if (*p == ',') *p = ' ';
    }
    for (char *tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        struct keys_spec k;
        if (keys_parse(tok, &k) < 0) {
            say("keys: %s: \"%s\" is not a key (modifiers joined by +, then a character or keysym name); "
                "not bound", rc_key, tok);
            continue;
        }
        int c = !!(k.mods & KEYS_CTRL), a = !!(k.mods & KEYS_ALT), s = !!(k.mods & KEYS_SHIFT),
            m = !!(k.mods & KEYS_META);
        if (!k.ch && !k.name[0]) {
            add_binding(tb, 0, c, a, s, m, action);
            continue;
        }
        for (int code = 1; code < 256; code++) {
            if (k.ch ? tb->chars[0][code] == k.ch : strcasecmp(tb->keysym[code], k.name) == 0) {
                add_binding(tb, code, c, a, s, m, action);
            }
        }
        for (int i = 0; !k.ch && i < tb->nhigh; i++) {
            if (strcasecmp(tb->high[i].name, k.name) == 0) add_binding(tb, tb->high[i].code, c, a, s, m, action);
        }
        int can_tell = 0;
        if (tb == &tables[0] && k.name[0] && !k.ch && !name_known(tb, k.name, &can_tell) && can_tell) {
            report_unknown(k.name);
        }
    }
}

static void load_keybindings(struct table *tb)
{
    read_table();
    if (tb->bindings_loaded) {
        return;
    }
    tb->bindings_loaded = 1;
    if (!key_values_read) {
        for (size_t i = 0; i < KEYS_SETTINGS_MAX && keys_settings[i].key; i++) {
            snprintf(key_values[i], sizeof key_values[i], "%s", keys_settings[i].value);
        }
        rc_read(on_key_rc, NULL);
        key_values_read = 1;
    }
    tb->nbindings = 0;
    for (size_t i = 0; i < KEYS_SETTINGS_MAX && keys_settings[i].key; i++) {
        if (keys_settings[i].action) bind_value(tb, keys_settings[i].key, key_values[i], keys_settings[i].action);
    }
}

void keys_reload(void)
{
    nreported = 0;
    key_values_read = 0;
    tables[0].bindings_loaded = 0;
    table_read = 0;
    npending = 0;
    drop_device_tables();
}

static int match_action(struct table *tb, int ev_code, int c, int a, int s, int m)
{
    load_keybindings(tb);
    int is_mod_key = ev_code > 0 && ev_code < 256 &&
                     (tb->modifier_role[ev_code] & (KEYS_CTRL | KEYS_ALT | KEYS_SHIFT | KEYS_META));
    for (int i = 0; i < tb->nbindings; i++) {
        const struct binding *b = &tb->bindings[i];
        if (b->code == 0) {
            if (is_mod_key && b->ctrl == !!c && b->alt == !!a &&
                b->shift == !!s && b->meta == !!m) {
                return b->action;
            }
        } else if (b->code == ev_code) {
            if (!b->ctrl && !b->alt && !b->shift && !b->meta && ev_code >= KEY_MUTE) {
                return b->action;
            }
            if (b->ctrl == !!c && b->alt == !!a && b->shift == !!s && b->meta == !!m) {
                return b->action;
            }
        }
    }
    return 0;
}

int keys_match_action(int ev_code, int c, int a, int s, int m)
{
    read_table();
    return match_action(&tables[0], ev_code, c, a, s, m);
}

int keys_device_action(int fd, int ev_code, int c, int a, int s, int m)
{
    return match_action(table_of(fd), ev_code, c, a, s, m);
}

int keys_alone_action(int code)
{
    return code >= KEY_MUTE ? keys_match_action(code, 0, 0, 0, 0) : 0;
}

int keys_open(void)
{
    load_keybindings(&tables[0]);
    /* A window's or terminal's keys and pointer come from its transport: no
     * evdev device of its own, no lease from process 1. */
    if (wl_backend_active()) return 1;
#ifdef CONFIG_TTY
    if (tty_backend_active()) return 1;
    if (tty_backend_explicit() || tty_backend_wanted()) {
        say("keys: terminal backend requested, but none is open; no input devices are opened");
        exit(WL_EXIT_UNAVAILABLE);
    }
#endif
    if (wl_backend_requested() != 0) {
        say("keys: a window was asked for (LOCACHY_BACKEND), but there is none; no input devices are opened");
        exit(WL_EXIT_UNAVAILABLE);
    }
    if (control_fd() >= 0) {
        control_wait_take(); /* keys_take does the rest */
        pointer_open();      /* and the pointer comes after each take */
        return count;
    }
    keys_refresh();
    return count;
}

/* Layout roles, held independently by every key and every device, each by
 * its keyboard's table. */
static void update_modifiers(void)
{
    int held = 0;
    for (int code = 1; code < 256; code++) {
        if (unowned_modifiers[code]) held |= tables[0].modifier_role[code];
        for (int i = 0; i < count; i++) {
            if (modifiers[i][code]) held |= device_table_of(i)->modifier_role[code];
        }
    }
    shift = !!(held & KEYS_SHIFT);
    ctrl = !!(held & KEYS_CTRL);
    alt = !!(held & KEYS_ALT);
    meta = !!(held & KEYS_META);
    altgr = !!(held & KEYS_ALTGR);
}

/* Preserve live queues: reopening every device on an unrelated uevent loses
 * unread keys, and a path alone cannot distinguish a reconnected device. */
void keys_refresh(void)
{
    load_keybindings(&tables[0]);
    for (int i = 0; i < count;) {
        int version;
        if (ioctl(keyboards[i], EVIOCGVERSION, &version) >= 0) { i++; continue; }
        if (base_raw_cancel) base_raw_cancel();
        close(keyboards[i]);
        memset(dropping, 0, sizeof dropping);
        count--;
        memmove(keyboards + i, keyboards + i + 1, (size_t)(count - i) * sizeof *keyboards);
        memmove(kbd_rdev + i, kbd_rdev + i + 1, (size_t)(count - i) * sizeof *kbd_rdev);
        memmove(paths + i, paths + i + 1, (size_t)(count - i) * sizeof *paths);
        memmove(modifiers + i, modifiers + i + 1, (size_t)(count - i) * sizeof *modifiers);
        memmove(device_table + i, device_table + i + 1, (size_t)(count - i) * sizeof *device_table);
    }
    update_modifiers();
    int found = 0;
    for (int i = 0; i < 64 && count < MAX_KEYBOARDS; i++) {
        unsigned long bits[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
        char path[sizeof paths[0]];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, open_mode | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        int known = 0;
        for (int k = 0; k < count; k++) known |= input_same(keyboards[k], fd);
        if (known) { close(fd); continue; }
        int wanted = 0;
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) >= 0) {
            if (has(bits, KEY_A) && has(bits, KEY_ENTER)) {
                wanted = 1;
            }
            for (int b = 0; !wanted && b < tables[0].nbindings; b++) {
                if (tables[0].bindings[b].code >= KEY_MUTE && has(bits, tables[0].bindings[b].code)) {
                    wanted = 1;
                }
            }
        }
        if (wanted) {
            snprintf(paths[count], sizeof paths[count], "%s", path);
            memset(modifiers[count], 0, sizeof modifiers[count]);
            device_table[count] = -1;
            kbd_rdev[count] = fd_raw_id(fd);
            keyboards[count++] = fd;
            found = 1;
        } else {
            close(fd);
        }
    }
    if (found) {
        show_locks(); /* a new keyboard starts with the console's LEDs (kbd_start): ours on all */
    }
}

void keys_take(const int *fds, int n)
{
    keys_release();
    for (int i = 0; i < n; i++) {
        if (count < MAX_KEYBOARDS) {
            device_table[count] = -1;
            kbd_rdev[count] = fd_raw_id(fds[i]);
            keyboards[count++] = fds[i];
        } else {
            close(fds[i]);
        }
    }
    /* The locks come with the keyboards (control.c: keys_set_locks), as
     * process 1 holds them: never from the LEDs of one keyboard. */
}

/* An input-only update is not a new screen activation. Keep live queues and
 * modifier state; discard only descriptors for devices no longer lent. A
 * program given the keyboard again takes the locks as keys_take does
 * (control.c, when it held none before). */
void keys_update(const int *fds, int n)
{
    int old[MAX_KEYBOARDS], used[MAX_KEYBOARDS] = { 0 }, old_count = count;
    uint32_t old_rdev[MAX_KEYBOARDS];
    unsigned char old_modifiers[MAX_KEYBOARDS][256];
    signed char old_tables[MAX_KEYBOARDS];
    memcpy(old, keyboards, (size_t)old_count * sizeof *old);
    memcpy(old_rdev, kbd_rdev, (size_t)old_count * sizeof *old_rdev);
    memcpy(old_modifiers, modifiers, (size_t)old_count * sizeof *modifiers);
    memcpy(old_tables, device_table, (size_t)old_count * sizeof *device_table);
    count = 0;
    for (int i = 0; i < n; i++) {
        if (count == MAX_KEYBOARDS) { close(fds[i]); continue; }
        int k;
        for (k = 0; k < old_count; k++) {
            if (!used[k] && input_same(old[k], fds[i])) break;
        }
        if (k < old_count) {
            keyboards[count] = old[k];
            kbd_rdev[count] = old_rdev[k];
            device_table[count] = old_tables[k];
            memcpy(modifiers[count++], old_modifiers[k], sizeof modifiers[0]);
            used[k] = 1;
            close(fds[i]);
        } else {
            keyboards[count] = fds[i];
            kbd_rdev[count] = fd_raw_id(fds[i]);
            device_table[count] = -1;
            memset(modifiers[count++], 0, sizeof modifiers[0]);
        }
    }
    for (int i = 0; i < old_count; i++) if (!used[i]) {
        if (base_raw_cancel) base_raw_cancel();
        close(old[i]);
    }
    memset(dropping, 0, sizeof dropping);
    update_modifiers();
}

void keys_release(void)
{
    if (base_raw_cancel) base_raw_cancel();
    for (int i = 0; i < count; i++) {
        close(keyboards[i]);
    }
    count = 0;
    memset(kbd_rdev, 0, sizeof kbd_rdev);
    memset(modifiers, 0, sizeof modifiers);
    memset(unowned_modifiers, 0, sizeof unowned_modifiers);
    memset(dropping, 0, sizeof dropping);
    shift = ctrl = alt = meta = altgr = 0;
    npending = 0;
    kq_head = kq_len = 0;
    kq_has_mods = 0;
}

int keys_sync(int *fds, int *n, int max)
{
    int changed = 0;
    for (int i = 0; i < *n;) {
        int found = 0;
        for (int k = 0; k < count; k++) found |= input_same(fds[i], keyboards[k]);
        if (found) { i++; continue; }
        keys_take_back(fds + i, 1);
        --*n;
        memmove(fds + i, fds + i + 1, (size_t)(*n - i) * sizeof *fds);
        changed = 1;
    }
    for (int i = 0; i < count && *n < max; i++) {
        int found = 0;
        for (int k = 0; k < *n; k++) found |= input_same(fds[k], keyboards[i]);
        if (found) continue;
        int fd = open(paths[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (!input_same(fd, keyboards[i])) { close(fd); continue; }
        fds[(*n)++] = fd;
        changed = 1;
    }
    return changed;
}

int keys_lend(int *fds, int max)
{
    int n = 0;
    keys_sync(fds, &n, max);
    return n;
}

void keys_take_back(const int *fds, int n)
{
    for (int i = 0; i < n; i++) {
        ioctl(fds[i], EVIOCREVOKE, NULL);
        close(fds[i]);
    }
}

int keys_fds(int *fds, int max)
{
    int n = count < max ? count : max;

    memcpy(fds, keyboards, sizeof(int) * (size_t)n);
    return n;
}

/* sysfs's file of input device event (its device/...), one line without its
 * newline; -1 when there is none. */
static int sysfs_line(const char *event, const char *file, char *out, size_t size)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s/device/%s", KEYS_SYSFS_INPUT, event, file);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    int ok = fgets(out, (int)size, f) != NULL;
    fclose(f);
    if (!ok) return -1;
    out[strcspn(out, "\n")] = '\0';
    return 0;
}

/* The keyboards (letters and Enter, as keys_refresh takes them) of sysfs's
 * input devices, by event number, each id once: for a program that holds
 * none, a window on the shared display (whose keys are its seat's), which
 * lists and sets them as the direct program does. Nothing is opened in
 * /dev/input. */
static int sysfs_keyboards(struct keys_keyboard *out, int max)
{
    DIR *d = opendir(KEYS_SYSFS_INPUT);
    struct dirent *e;
    int seen[64] = { 0 }, n = 0;
    while (d && (e = readdir(d)) != NULL) {
        int number, end = 0;
        if (sscanf(e->d_name, "event%d%n", &number, &end) == 1 && !e->d_name[end] && number >= 0 && number < 64) {
            seen[number] = 1;
        }
    }
    if (d) closedir(d);
    for (int i = 0; i < 64 && n < max; i++) {
        char event[16], name[256], vendor[16], product[16], bits[1024];
        snprintf(event, sizeof event, "event%d", i);
        if (!seen[i] || sysfs_line(event, "name", name, sizeof name) < 0 ||
            sysfs_line(event, "id/vendor", vendor, sizeof vendor) < 0 ||
            sysfs_line(event, "id/product", product, sizeof product) < 0 ||
            sysfs_line(event, "capabilities/key", bits, sizeof bits) < 0) {
            continue;
        }
        /* The key bitmap in hex words, the highest first (the kernel's
         * input_print_bitmap): KEY_A and KEY_ENTER are in the last one. */
        const char *last = strrchr(bits, ' ');
        unsigned long long word = strtoull(last ? last + 1 : bits, NULL, 16);
        if (!((word >> KEY_A) & 1) || !((word >> KEY_ENTER) & 1)) continue;
        struct keys_keyboard *k = &out[n];
        memset(k, 0, sizeof *k);
        format_device_id((unsigned)strtoul(vendor, NULL, 16), (unsigned)strtoul(product, NULL, 16), name, k->id,
                         sizeof k->id);
        snprintf(k->name, sizeof k->name, "%.*s", (int)sizeof k->name - 1, name);
        k->own = device_keymap(k->id, k->keymap, sizeof k->keymap) == 0;
        if (!k->own) snprintf(k->keymap, sizeof k->keymap, "%s", tables[0].layout_names[0]);
        char table[sizeof KEYS_TABLES + 72];
        snprintf(table, sizeof table, "%s/%s.table", KEYS_TABLES, k->keymap);
        k->missing = k->own && strcmp(k->keymap, tables[0].layout_names[0]) != 0 && access(table, R_OK) != 0;
        int dup = 0;
        for (int j = 0; j < n; j++) dup |= strcmp(out[j].id, k->id) == 0;
        if (!dup) n++;
    }
    return n;
}

int keys_keyboards(struct keys_keyboard *out, int max)
{
    int n = 0;
    read_table();
    if (count == 0) {
        return sysfs_keyboards(out, max);
    }
    for (int i = 0; i < count && n < max; i++) {
        unsigned long bits[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
        struct keys_keyboard *k = &out[n];
        memset(k, 0, sizeof *k);
        if (ioctl(keyboards[i], EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0 || !has(bits, KEY_A) ||
            !has(bits, KEY_ENTER) || keys_device_id(keyboards[i], k->id, sizeof k->id) < 0) {
            continue;
        }
        if (ioctl(keyboards[i], EVIOCGNAME(sizeof k->name - 1), k->name) < 0) k->name[0] = '\0';
        int own = device_keymap(k->id, k->keymap, sizeof k->keymap) == 0;
        if (!own) snprintf(k->keymap, sizeof k->keymap, "%s", tables[0].layout_names[0]);
        k->own = own;
        k->missing = own && strcmp(k->keymap, tables[0].layout_names[0]) != 0 && device_table_of(i) == &tables[0];
        int seen = 0;
        for (int j = 0; j < n; j++) seen |= strcmp(out[j].id, k->id) == 0;
        if (!seen) n++;
    }
    return n;
}

struct kb_change {
    const char *id;
    const char *keymap;
};

static int keyboard_transform(const char *original, size_t length, int exists,
                              char **replacement, size_t *replacement_length, void *arg)
{
    const struct kb_change *chg = arg;
    size_t id_len = strlen(chg->id);
    if (!exists && !chg->keymap) return 1; /* removing from an absent file creates nothing */
    struct conf_buf out = { 0 };
    if (!exists) {
        static const char header[] =
            "# Keyboards with a keymap of their own (settings: Input & Output, Keyboard):\n"
            "# the keyboard as vendor:product:name, a console keymap as rc.conf's keymap.\n";
        if (conf_buf_add(&out, header, sizeof header - 1) < 0) goto fail;
    }
    size_t at = 0;
    while (at < length) {
        size_t end = at;
        while (end < length && original[end] != '\n') end++;
        size_t line_end = end < length ? end + 1 : end;
        int drop = 0;
        if (at < end && original[at] != '#') {
            size_t s = at;
            while (s < end && isspace((unsigned char)original[s])) s++;
            size_t e = s;
            while (e < end && !isspace((unsigned char)original[e])) e++;
            if (e > s && (size_t)(e - s) == id_len && memcmp(original + s, chg->id, id_len) == 0) {
                drop = 1;
            }
        }
        if (!drop && conf_buf_add(&out, original + at, line_end - at) < 0) goto fail;
        at = line_end;
    }
    if (chg->keymap) {
        if (out.len > 0 && out.data[out.len - 1] != '\n' && conf_buf_add(&out, "\n", 1) < 0) goto fail;
        if (conf_buf_add(&out, chg->id, id_len) < 0 ||
            conf_buf_add(&out, " ", 1) < 0 ||
            conf_buf_add(&out, chg->keymap, strlen(chg->keymap)) < 0 ||
            conf_buf_add(&out, "\n", 1) < 0) {
            goto fail;
        }
    }
    if (exists && out.len == length && (length == 0 || memcmp(out.data, original, length) == 0)) {
        free(out.data);
        return 1;
    }
    *replacement = out.data;
    *replacement_length = out.len;
    return 0;
fail:
    free(out.data);
    return -1;
}

int keys_set_keyboard(const char *id, const char *keymap)
{
    if (!id || !id[0] || strpbrk(id, " \t\r\n") || (keymap && !keymap_name(keymap))) {
        errno = EINVAL;
        return -1;
    }
    struct kb_change chg = { .id = id, .keymap = keymap };
    return conf_transaction(KEYS_DEVICES, keyboard_transform, &chg);
}

static int live_modifiers(void)
{
    return (shift ? KEYS_SHIFT : 0) | (ctrl ? KEYS_CTRL : 0) | (alt ? KEYS_ALT : 0) | (meta ? KEYS_META : 0);
}

/* What chars types: the character itself when it is one in ASCII, else
 * K_TEXT with its UTF-8 (keys_text). */
static int text_key(const uint32_t *c, int n)
{
    if (n == 1 && c[0] < 0x80) return (int)c[0];
    size_t len = 0;
    for (int i = 0; i < n; i++) len += (size_t)base_utf8_encode(c[i], typed_text + len);
    typed_text[len] = '\0';
    return K_TEXT;
}

/* A dead key (or Multi_key) begins one of the compose sequences. */
static int compose_starts(const struct table *tb, uint32_t sym)
{
    for (int i = 0; sym && i < tb->nsequences; i++) {
        if (tb->sequences[i].keys[0] == sym) return 1;
    }
    return 0;
}

/* The next key of the sequence being typed, as libxkbcommon's compose state
 * takes it: the sequence's text when it is complete, 0 while it goes on, and
 * 0 when no sequence goes this way: the sequence and that key are dropped
 * (XKB_COMPOSE_CANCELLED, as foot and GTK's front ends drop it). */
static int compose_feed(const struct table *tb, uint32_t sym)
{
    const struct sequence *done = NULL;
    int longer = 0;
    pending[npending++] = sym;
    for (int i = 0; i < tb->nsequences; i++) {
        const struct sequence *q = &tb->sequences[i];
        if (q->n < npending || memcmp(q->keys, pending, (size_t)npending * sizeof *pending) != 0) continue;
        if (q->n == npending) done = q;
        else longer = 1;
    }
    if (longer && npending < MAX_SEQUENCE) return 0;
    npending = 0;
    return done ? text_key(done->out, done->nout) : 0;
}

/* The key for a press (or repeat) of code on a keyboard with table tb, or 0
 * if it gives none. */
static int translate(struct table *tb, int code, int repeat)
{
    int act = match_action(tb, code, ctrl, alt, shift, meta);
    if (act != 0) {
        /* One press, one action; only the stepping keys (volume, brightness) repeat. */
        if (repeat && act != K_VOL_UP && act != K_VOL_DOWN && act != K_BRI_UP && act != K_BRI_DOWN) {
            return 0;
        }
        return act;
    }
    int bare = !ctrl && !alt && !meta && !name_any;
    int st = (shift ? 1 : 0) | (caps ? 2 : 0) | (altgr ? 4 : 0) | (num ? 8 : 0);
    if (bare && npending > 0 && code > 0 && code < 256) {
        return compose_feed(tb, tb->syms[st][code]); /* any key goes on with the sequence, or ends it */
    }
    /* The keysym already includes Num Lock, Shift and the layout: keypad
     * navigation is the ordinary navigation to direct programs. */
    uint32_t sym = table_sym(tb, st, code);
    int key = keys_sym_to_key(sym, code, live_modifiers());
    if (key) {
        return key;
    }
    const char *name = table_name(tb, code);
    if (code < 1 || code > 255) {
        return name_any && name && !never_alone(sym) ? K_NAMED : 0;
    }
    uint32_t c = tb->chars[st][code];
    if (c == 0 && bare && compose_starts(tb, sym)) {
        pending[0] = sym;
        npending = 1;
        return 0;
    }
    if (c == 0 && name_any && name && !never_alone(sym)) {
        return K_NAMED;
    }
    if (c < 0x80) {
        return (int)c;
    }
    return bare ? text_key(&c, 1) : 0; /* Ctrl+ö: none */
}

void keys_name_any(int on)
{
    name_any = on;
#ifdef CONFIG_WAYLAND
    if (wl_backend_name_keys) wl_backend_name_keys(on);
#endif
}

int keys_last_name(char *out, size_t size)
{
    char key[KEYSYM_NAME];
#ifdef CONFIG_WAYLAND
    if (wl_backend_active()) {
        int held = wl_backend_modifiers();
        const char *name = wl_backend_key_name();
        if (!name[0]) return -1;
        snprintf(out, size, "%s%s%s%s%s", held & KEYS_CTRL ? "Ctrl+" : "", held & KEYS_ALT ? "Alt+" : "",
                 held & KEYS_SHIFT ? "Shift+" : "", held & KEYS_META ? "Super+" : "", name);
        return 0;
    }
#endif
    const struct table *tb = last_table;
    read_table();
    const char *name = table_name(tb, last_code);
    uint32_t c = last_code > 0 && last_code < 256 ? tb->chars[0][last_code] : 0;
    if (last_code == KEY_SPACE || last_code == KEY_ENTER || last_code == KEY_TAB) {
        snprintf(key, sizeof key, "%s", last_code == KEY_SPACE ? "Space" : last_code == KEY_ENTER ? "Enter" : "Tab");
    } else if (c && c < 0x80 && isalnum((int)c)) {
        snprintf(key, sizeof key, "%c", toupper((int)c));
    } else if (!c && name && !never_alone(table_sym(tb, 0, last_code))) {
        snprintf(key, sizeof key, "%s", name); /* Henkan_Mode, XF86AudioMicMute */
    } else {
        return -1;
    }
    int held = kq_has_mods ? kq_mods : live_modifiers();
    snprintf(out, size, "%s%s%s%s%s", (held & KEYS_CTRL) ? "Ctrl+" : "", (held & KEYS_ALT) ? "Alt+" : "",
             (held & KEYS_SHIFT) ? "Shift+" : "", (held & KEYS_META) ? "Super+" : "", key);
    return 0;
}

int keys_modifiers(void)
{
    if (wl_backend_active()) {
#ifdef CONFIG_WAYLAND
        return wl_backend_modifiers();
#endif
    }
#ifdef CONFIG_TTY
    if (tty_backend_active()) {
        return tty_backend_modifiers();
    }
#endif
    return kq_has_mods ? kq_mods : live_modifiers();
}

/* After a SYN_DROPPED: the device's keys as the kernel has them now
 * (EVIOCGKEY, which also drops the queued key events it covers), as
 * libevdev's sync_key_state takes them. A modifier held here but up there
 * is released (its release was lost: a later Esc is no Super+Esc), one down
 * there is held; nothing is typed. */
static void resync(int device)
{
    unsigned long down[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
    if (ioctl(keyboards[device], EVIOCGKEY(sizeof down), down) < 0) {
        return;
    }
    struct table *tb = device_table_of(device);
    for (int code = 1; code < 256; code++) {
        int role = tb->modifier_role[code];
        if (role && role != KEYS_CAPS && role != KEYS_NUM) modifiers[device][code] = (unsigned char)has(down, code);
    }
    if (caps_code && !has(down, caps_code)) caps_code = 0;
    update_modifiers();
}

static int process_input_event(int fd, int device, const struct input_event *ev)
{
    /* The queue overflowed (SYN_DROPPED): what follows up to the next
     * SYN_REPORT is dropped, then the keys are read again (event-codes.rst,
     * "SYN_DROPPED"). */
    if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
        if (device >= 0) dropping[device] = 1;
        if (base_raw_cancel) base_raw_cancel();
        return 0;
    }
    if (device >= 0 && dropping[device]) {
        if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
            dropping[device] = 0;
            resync(device);
        }
        return 0;
    }
    if (ev->type != EV_KEY || ev->value < 0 || ev->value > 2) {
        return 0;
    }
    read_table();
    struct table *tb = device >= 0 ? device_table_of(device) : &tables[0];
    int role = ev->code > 0 && ev->code < 256 ? tb->modifier_role[ev->code] : 0;
    if (!role && ev->code > 0 && ev->code < 256 && ev->value == 1 && tb->syms[shift ? 1 : 0][ev->code] == 0xffe5) { /* Caps_Lock */
        caps_code = ev->code; /* Caps_Lock at this level: the lock, as xkb has it */
    }
    if (!role && ev->code == caps_code && caps_code) {
        role = KEYS_CAPS;
        if (ev->value == 0) caps_code = 0;
    }
    int exclusive = base_raw_exclusive && base_raw_exclusive();
    if (base_raw_emit && !(ev->value == 2 && role)) {
        int st = (shift ? 1 : 0) | (caps ? 2 : 0) | (altgr ? 4 : 0) | (num ? 8 : 0);
        uint32_t sym = table_sym(tb, st, ev->code);
        uint32_t id = device >= 0 ? kbd_rdev[device] : fd_raw_id(fd);
        int local = 0;
        if (!exclusive && ev->value == 1) {
            int action = match_action(tb, ev->code, ctrl || (role & KEYS_CTRL),
                                      alt || (role & KEYS_ALT), shift || (role & KEYS_SHIFT),
                                      meta || (role & KEYS_META));
            local = key_action_is_system(action);
        }
        uint32_t raw_mods = (shift ? KEYS_SHIFT : 0) | (ctrl ? KEYS_CTRL : 0) | (alt ? KEYS_ALT : 0) |
                            (meta ? KEYS_META : 0) | (altgr ? KEYS_ALTGR : 0) |
                            (caps ? KEYS_CAPS : 0) | (num ? KEYS_NUM : 0);
        base_raw_emit(id, ev->code, sym, raw_mods,
            (caps ? 1u : 0u) | (num ? 2u : 0u), (uint32_t)ev->value, local);
    }
    if (role == KEYS_NUM) {
        if (ev->value == 1) {
            num = !num;
            show_locks();
        }
        return 0;
    }
    if (role && role != KEYS_CAPS) {
        unsigned char *held = device >= 0 ? modifiers[device] : unowned_modifiers;
        held[ev->code] = ev->value != 0;
        update_modifiers();
        return !exclusive && ev->value == 1 ? match_action(tb, ev->code, ctrl, alt, shift, meta) : 0;
    }
    if (role == KEYS_CAPS) { /* locks at a press, unlocks at the next */
        if (caps_owned) return 0; /* the link's state: keys_caps_owner */
        if (!exclusive && ev->value != 2 && ime_caps_key) {
            ime_caps_key(ev->value == 1, caps);
        }
        if (ev->value == 1) {
            caps = !caps;
            if (!exclusive && ime_set_caps) {
                ime_set_caps(caps);
            }
            show_locks();
        }
        return 0;
    }
    if (!exclusive && ev->value != 0) { /* 1 press, 2 repeat, 0 release */
        last_code = ev->code;
        last_table = tb;
        return translate(tb, ev->code, ev->value == 2);
    }
    return 0;
}

int keys_event(int fd)
{
    struct input_event ev;

    if (read(fd, &ev, sizeof ev) != sizeof ev) {
        return 0;
    }
    kq_has_mods = 0;
    int device = -1;
    for (int i = 0; i < count; i++) {
        if (keyboards[i] == fd) { device = i; break; }
    }
    return process_input_event(fd, device, &ev);
}

static int kq_coalesceable_repeat(int key)
{
    switch (key) {
    case K_UP: case K_DOWN: case K_LEFT: case K_RIGHT:
    case K_PGUP: case K_PGDN:
    case K_VOL_UP: case K_VOL_DOWN: case K_VOL_MUTE: case K_MIC_MUTE:
    case K_BRI_UP: case K_BRI_DOWN:
        return 1;
    default:
        return 0;
    }
}

int keys_purge_repeats(void *ring, size_t size, int cap, int head, int len, uint32_t code)
{
    char *items = ring;
    int kept = 0;
    for (int i = 0; i < len; i++) {
        char *item = items + (size_t)((head + i) % cap) * size;
        const struct key_queued *q = (const struct key_queued *)item;
        if (q->repeat && q->code == code) continue;
        char *to = items + (size_t)((head + kept++) % cap) * size;
        if (to != item) memcpy(to, item, size);
    }
    return kept;
}

static void kq_push(int key, uint16_t code, uint8_t repeat)
{
    if (repeat && kq_coalesceable_repeat(key)) {
        for (int i = 0; i < kq_len; i++) {
            const struct kq_item *it = &kq[(kq_head + i) % KQ_CAP];
            if (it->q.repeat && it->q.key == key && it->q.code == code) {
                return;
            }
        }
    }
    if (kq_len == KQ_CAP) {
        kq_head = (kq_head + 1) % KQ_CAP;
        kq_len--;
    }
    struct kq_item *slot = &kq[(kq_head + kq_len++) % KQ_CAP];
    slot->q = (struct key_queued){ .key = key, .mods = live_modifiers(), .code = code, .repeat = repeat };
    slot->tb = last_table;
    if (key == K_TEXT) {
        memcpy(slot->text, typed_text, sizeof slot->text);
    } else {
        slot->text[0] = '\0';
    }
}

static int kq_pop(void)
{
    if (kq_len == 0) return 0;
    struct kq_item item = kq[kq_head];
    kq_head = (kq_head + 1) % KQ_CAP;
    kq_len--;
    kq_has_mods = 1;
    kq_mods = item.q.mods;
    last_code = (int)item.q.code;
    last_table = item.tb ? item.tb : &tables[0];
    if (item.q.key == K_TEXT) {
        memcpy(typed_text, item.text, sizeof typed_text);
    }
    return item.q.key;
}

static void keys_drain(int fd)
{
    struct input_event evs[64];
    int device = -1;
    for (int i = 0; i < count; i++) {
        if (keyboards[i] == fd) { device = i; break; }
    }
    for (int batch = 0; batch < 16; batch++) {
        ssize_t n = read(fd, evs, sizeof evs);
        if (n < (ssize_t)sizeof evs[0]) break;
        int nev = (int)((size_t)n / sizeof evs[0]);
        for (int i = 0; i < nev; i++) {
            const struct input_event *ev = &evs[i];
            int key = process_input_event(fd, device, ev);
            if (ev->type == EV_KEY && ev->value == 0) {
                kq_len = keys_purge_repeats(kq, sizeof kq[0], KQ_CAP, kq_head, kq_len, ev->code);
            } else if (key != 0) {
                kq_push(key, ev->code, ev->value == 2 ? 1 : 0);
            }
        }
        if ((size_t)n < sizeof evs) break;
    }
}

void key_close_kept(void)
{
#ifdef CONFIG_WAYLAND
    if (wl_backend_close_kept) wl_backend_close_kept();
#endif
}

static long long keys_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#if defined(CONFIG_WAYLAND) || defined(CONFIG_TTY)
/* A transport that brings its own input (a window, a terminal): what it has
 * shown or changed, its next key, its wait, and its end. */
struct transport {
    int (*shown)(void);    /* K_SHOWN: given (again) or a new size */
    int (*recolor)(void);  /* K_REPAINT: colors alone; NULL for none */
    int (*next_key)(void);
    int (*wait)(struct pollfd *extra, size_t count, int timeout_ms); /* < 0 gone, 0 or 2 time up or extra ready */
    void (*gone)(void);    /* never returns: nothing can show the program any more */
};

/* A transport's input: K_SHOWN, K_REPAINT, raw keys, K_POINTER, keys (a
 * window's K_CLOSE), and 0 when an extra fd is ready or the time has passed. */
static int transport_poll(const struct transport *t, struct pollfd *extra, size_t nextra, int timeout_ms)
{
    long long deadline = keys_now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (size_t i = 0; i < nextra; i++) extra[i].revents = 0;
    for (;;) {
        int shown = t->shown(), recolor = t->recolor && t->recolor(); /* a new picture has the colors too */
        if (shown) return K_SHOWN;
        if (recolor) return K_REPAINT;
        if (base_raw_pending && base_raw_pending()) return K_RAW_KEY;
        if (pointer_next()) return K_POINTER;
        int key = t->next_key();
        if (key) return key;
        int left = -1;
        if (timeout_ms >= 0) {
            long long now = keys_now_ms();
            left = now >= deadline ? 0 : (int)(deadline - now);
        }
        int r = t->wait(extra, nextra, left);
        if (r < 0) t->gone();
        if (r == 0 || r == 2) return 0; /* r == 0: nothing came in the time */
    }
}
#endif

#ifdef CONFIG_WAYLAND
/* The program ends here only when closing is asked again within 3 s of an
 * unanswered K_CLOSE, or when the compositor has gone. */
static void window_gone(void)
{
    if (wl_backend_close_forced()) {
        say("keys: closed again within 3 s of an unanswered close: the program ends");
        exit(0);
    }
    say("keys: the compositor has gone: the window cannot be shown any more");
    exit(WL_EXIT_UNAVAILABLE);
}

static const struct transport window_transport = {
    .shown = screen_window_shown, .recolor = wl_backend_theme_changed, .next_key = wl_backend_next_key,
    .wait = wl_backend_wait, .gone = window_gone,
};
#endif

#ifdef CONFIG_TTY
static void terminal_gone(void)
{
    say("keys: terminal closed (EOF/HUP)");
    exit(0);
}

static const struct transport terminal_transport = {
    .shown = tty_backend_shown, .next_key = tty_backend_next_key, .wait = tty_backend_wait, .gone = terminal_gone,
};
#endif

static int kq_take_key(int *handled)
{
    *handled = 0;
    if (base_raw_exclusive && base_raw_exclusive()) {
        /* Do not dispatch translated keys left over from before capture. */
        kq_head = kq_len = 0;
        return 0;
    }
    int key = kq_pop();
    if (key == 0) return 0;
    *handled = 1;
    if (key == K_VOL_UP || key == K_VOL_DOWN || key == K_VOL_MUTE || key == K_MIC_MUTE) {
        base_audio_key(key, NULL, 0);
        return 0;
    }
    if (key == K_BRI_UP || key == K_BRI_DOWN) {
        base_brightness_key(key, NULL, 0);
        return 0;
    }
    return key;
}

int key_poll_many(struct pollfd *extra, size_t nextra, int timeout_ms)
{
#ifdef CONFIG_WAYLAND
    if (wl_backend_active()) return transport_poll(&window_transport, extra, nextra, timeout_ms);
#endif
#ifdef CONFIG_TTY
    if (tty_backend_active()) return transport_poll(&terminal_transport, extra, nextra, timeout_ms);
#endif
    size_t size = MAX_KEYBOARDS + 2 + nextra;
    struct pollfd stack_p[64];
    struct pollfd *p = size <= 64 ? stack_p : calloc(size, sizeof *p);
    if (!p) return 0;
    int result = 0;
    long long deadline = timeout_ms > 0 ? keys_now_ms() + timeout_ms : 0;
    for (size_t i = 0; i < nextra; i++) extra[i].revents = 0;
    kq_has_mods = 0;
    for (;;) {
        if (control_shown()) { result = K_SHOWN; break; }
        if (base_raw_pending && base_raw_pending()) { result = K_RAW_KEY; break; }
        if (pointer_next()) { result = K_POINTER; break; }
        int handled = 0;
        int queued = kq_take_key(&handled);
        if (handled) { result = queued; break; }
        int n = 0, ctl = control_fd(), ctl_i = -1, ptr = pointer_fd(), ptr_i = -1;
        for (int i = 0; i < count; i++) {
            p[n++] = (struct pollfd){ .fd = keyboards[i], .events = POLLIN };
        }
        if (ctl >= 0) {
            ctl_i = n;
            p[n++] = (struct pollfd){ .fd = ctl, .events = POLLIN };
        }
        if (ptr >= 0) {
            ptr_i = n;
            p[n++] = (struct pollfd){ .fd = ptr, .events = POLLIN };
        }
        for (size_t i = 0; i < nextra; i++) p[n + i] = extra[i];
        int wait_ms = timeout_ms;
        if (timeout_ms > 0) {
            long long left = deadline - keys_now_ms();
            wait_ms = left > 0 ? (int)left : 0;
        }
        errno = 0;
        int r = poll(p, (nfds_t)((size_t)n + nextra), wait_ms);
        /* A signal ends the wait with no key and errno EINTR, so a program
         * whose loop must see SIGTERM (ui_help during a lid close) can leave. */
        if (r < 0 && errno == EINTR) {
            result = 0;
            break;
        }
        if (r <= 0) { result = 0; break; }
        if (ctl_i >= 0 && (p[ctl_i].revents & (POLLIN | POLLHUP))) {
            if (!control_service(NULL, 0, NULL)) {
                pause();
            }
            /* A take/release/pointer packet can replace extra input fds.
             * Return to the caller to rebuild its set, not to stale poll data. */
            result = control_shown() ? K_SHOWN : 0;
            break;
        }
        if (ptr_i >= 0 && (p[ptr_i].revents & POLLIN)) {
            pointer_dispatch(); /* the cursor moves now; events below */
        }
        int ready = 0;
        for (size_t i = 0; i < nextra; i++) {
            extra[i].revents = p[n + i].revents;
            ready |= extra[i].revents != 0;
        }
        for (int i = 0; i < count; i++) {
            if (p[i].revents & (POLLERR | POLLHUP)) continue;
            if (p[i].revents & POLLIN) keys_drain(keyboards[i]);
        }
        queued = kq_take_key(&handled);
        if (handled) { result = queued; break; }
        if (base_raw_pending && base_raw_pending()) { result = K_RAW_KEY; break; }
        if (pointer_next()) { result = K_POINTER; break; }
        if (ready) { result = 0; break; }
        if (timeout_ms > 0 && keys_now_ms() >= deadline) { result = 0; break; }
    }
    int saved_errno = errno;
    if (p != stack_p) free(p);
    if (saved_errno == EINTR) errno = EINTR;
    return result;
}

int key_poll_timeout(int fd, int timeout_ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    return key_poll_many(&p, 1, timeout_ms);
}

int key_poll(int fd)
{
    return key_poll_timeout(fd, -1);
}

int key_get(void)
{
    return key_poll(-1);
}
