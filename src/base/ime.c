/*
 * base/ime.c: Rime input method with rime-frost + wanxiang grammar & English completion.
 * Chinese mode: 20 candidates per page, 1..9,0 for 1..10 and Ctrl+1..9,0 for 11..20.
 * English mode: completions chosen with Tab only (en_key); digits never select.
 */
#include <stdio.h>
#include <string.h>

#include "ime.h"

#if defined(CONFIG_IME) || defined(CONFIG_WAYLAND)
#include <ctype.h>
#ifdef CONFIG_WAYLAND
#include <xkbcommon/xkbcommon.h>
#endif

/* The layered value is cheap to read; parse only when it or the key table changes. */
static struct keys_spec width_keys[8];
static char width_spec[128];
static int nwidth_keys = -1;

void ime_width_reload(void)
{
    nwidth_keys = -1;
}

static int width_match(uint32_t key, int mods, int cooked)
{
    char spec[sizeof width_spec];
    if (!rc_get("key_ime_width_cn", spec, sizeof spec))
        snprintf(spec, sizeof spec, "%s", keys_default("key_ime_width_cn"));
    if (nwidth_keys < 0 || strcmp(spec, width_spec) != 0) {
        strcpy(width_spec, spec);
        nwidth_keys = 0;
        char *save = NULL;
        for (char *tok = strtok_r(spec, " \t,", &save); tok && nwidth_keys < (int)(sizeof width_keys / sizeof *width_keys);
             tok = strtok_r(NULL, " \t,", &save)) {
            struct keys_spec k;
            if (keys_parse(tok, &k) < 0) {
                say("ime: key_ime_width_cn: %s is not a key; left out", tok);
                continue;
            }
#ifdef CONFIG_WAYLAND
            if (!k.sym && k.name[0]) k.sym = xkb_keysym_from_name(k.name, XKB_KEYSYM_CASE_INSENSITIVE);
#endif
            if (k.sym || k.ch) width_keys[nwidth_keys++] = k;
        }
    }
    mods &= KEYS_CTRL | KEYS_ALT | KEYS_SHIFT | KEYS_META;
    for (int i = 0; key && i < nwidth_keys; i++) {
        const struct keys_spec *k = &width_keys[i];
        if (key == (cooked ? k->ch : k->sym) && mods == k->mods) return 1;
    }
    return 0;
}

int ime_width_match(uint32_t unshifted_sym, int mods)
{
    return width_match(unshifted_sym, mods, 0);
}
#endif

static int current_mode = IME_MODE_RAW;
static char mode_labels[3][16] = { "RAW", "CN", "EN" };
static char mode_descriptions[3][64] = {
    " [RAW] Direct input ", " [CN] Pinyin ", " [EN] English completion "
};

#ifdef CONFIG_IME
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <rime_api.h>

#include "file-io.h"
#include "wayland-backend.h"

static void end_composition(void);

static RimeApi *rime;
static RimeSessionId session;
static int focused = 1;
static char commit_buf[512];
/* A window on the shared display (LOCACHY_BACKEND=wayland): the display's
 * bar is the input method of every window there, typing through its virtual
 * keyboard, and holds Rime's user data; the program starts no Rime of its
 * own and stays in direct input. */
static int in_window;
/* English mode: the completion Tab moved to on Rime's page; -1 none, the
 * letters as typed (en_key). */
static int en_pick = -1;
static const char *cn_schema = "rime_frost";
static int chinese_enabled = 1;
static int english_enabled = 0;
/* Chinese mode's punctuation: full width each time it starts (the Chinese
 * punctuation of default.custom.yaml's table; other keys as typed), or half
 * width (ASCII): Rime's ascii_punct. Only punctuation:
 * letters, digits and space stay as typed (full_shape stays off). Shown after
 * the mode's label. */
static int full_width;
static char width_labels[2][16] = { "+Half", "+Full" };
static char width_descriptions[2][64] = { " [CN+Half] ASCII punctuation ", " [CN+Full] Chinese punctuation " };

static const char *started_schema;

static void load_mode_settings(int check_schema)
{
    char cn[16] = "", en[16] = "";
    struct conf_field fields[] = { { "ime_chinese", cn, sizeof cn, 0 },
                                   { "ime_english", en, sizeof en, 0 } };
    rc_read_fields(fields, sizeof fields / sizeof *fields);
    chinese_enabled = (!check_schema || started_schema) && strcmp(cn, "0") && strcmp(cn, "no");
    english_enabled = !strcmp(en, "1") || !strcmp(en, "yes");
}

#ifndef IME_MODE_LABELS
#define IME_MODE_LABELS "/usr/local/share/locachy/ime-mode-labels.conf"
#endif

struct ime_label { const char *key; char *dst; size_t cap; };

static void read_mode_label(const char *key, const char *value, void *arg)
{
    for (const struct ime_label *f = arg; f->key; f++)
        if (!strcmp(key, f->key)) { base_copy_z(f->dst, f->cap, value); break; }
}

static void load_mode_labels(void)
{
    static struct ime_label fields[] = {
        { "raw_label",        mode_labels[0],        sizeof mode_labels[0] },
        { "raw_description",  mode_descriptions[0],  sizeof mode_descriptions[0] },
        { "cn_label",         mode_labels[1],        sizeof mode_labels[1] },
        { "cn_description",   mode_descriptions[1],  sizeof mode_descriptions[1] },
        { "en_label",         mode_labels[2],        sizeof mode_labels[2] },
        { "en_description",   mode_descriptions[2],  sizeof mode_descriptions[2] },
        { "half_label",       width_labels[0],       sizeof width_labels[0] },
        { "full_label",       width_labels[1],       sizeof width_labels[1] },
        { "half_description", width_descriptions[0], sizeof width_descriptions[0] },
        { "full_description", width_descriptions[1], sizeof width_descriptions[1] },
        { NULL, NULL, 0 },
    };
    conf_kv_read(IME_MODE_LABELS, read_mode_label, fields);
    load_mode_settings(0);
}

/* LOCachy never uses Rime's ascii_mode: no schema here declares it or its
 * processor, and this keeps it off around every key. */
static void force_composition_mode(void)
{
    /* Only written when it is on: an unconditional set notifies librime on
     * every key and recomposes a pending digit separator ("5." then "."). */
    if (rime && session && rime->get_option && rime->set_option &&
        rime->get_option(session, "ascii_mode")) {
        rime->set_option(session, "ascii_mode", False);
    }
}

static void apply_schema(int cn, int init_width)
{
    rime->select_schema(session, cn ? cn_schema : "easy_en");
    force_composition_mode();
    if (cn && rime->set_option) {
        rime->set_option(session, "emoji", False);
        rime->set_option(session, "emoji_suggestion", False);
    }
    if (init_width) {
        full_width = 1;
        rime->set_option(session, "ascii_punct", False);
        rime->set_option(session, "full_shape", False);
    }
}

/* The Chinese schema installed, the first of these; NULL: only librime and
 * words (English completion), no Chinese mode. */
static const char *installed_cn_schema(void)
{
    static const struct { const char *path, *schema; } probes[] = {
        { "/var/lib/locachy/rime/build/rime_frost.schema.yaml", "rime_frost" },
        { "/usr/share/rime-data/rime_frost.schema.yaml",        "rime_frost" },
        { "/usr/share/rime-data/pinyin_simp.schema.yaml",       "pinyin_simp" },
        { "/usr/share/rime-data/luna_pinyin_simp.schema.yaml",  "luna_pinyin_simp" },
    };
    for (size_t i = 0; i < sizeof probes / sizeof *probes; i++)
        if (access(probes[i].path, R_OK) == 0) return probes[i].schema;
    return NULL;
}

/* What ime_init started from: the Chinese schema and the time of Rime's last
 * deployment (make.sh deploys again when the dictionaries change). */
static struct timespec started_deploy;
static const char *started_shared, *started_user; /* its directories (NULL: the system's) */
static int set_up; /* RimeSetup: once per process (its logging initialises once) */

static struct timespec deploy_time(const char *user_dir)
{
    char path[256];
    struct stat st;
    snprintf(path, sizeof path, "%s/build/default.yaml", user_dir ? user_dir : "/var/lib/locachy/rime");
    return stat(path, &st) == 0 ? st.st_mtim : (struct timespec){ 0 };
}

#endif

int ime_init(const char *shared_dir, const char *user_dir)
{
#ifdef CONFIG_IME
    load_mode_labels();
    current_mode = IME_MODE_RAW;
    en_pick = -1;
    in_window = wl_backend_requested() > 0;
    if (in_window) return 0; /* the bar's input method types into the window */
    rime = rime_get_api();
    if (!rime) return -1;
    started_shared = shared_dir;
    started_user = user_dir;
    started_schema = installed_cn_schema();
    started_deploy = deploy_time(user_dir);
    cn_schema = started_schema ? started_schema : "easy_en";
    if (!started_schema) chinese_enabled = 0;
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = shared_dir ? shared_dir : "/usr/share/rime-data";
    traits.user_data_dir = user_dir ? user_dir : "/var/lib/locachy/rime";
    traits.distribution_name = "Rime";
    traits.distribution_code_name = "locachy";
    traits.distribution_version = "1.0";
    traits.app_name = "rime.locachy";
    traits.min_log_level = 2; // 2 = ERROR

    if (!set_up) { rime->setup(&traits); set_up = 1; }
    rime->initialize(&traits);
    char build_default[256], ver_dst[256], saved[64];
    snprintf(build_default, sizeof build_default, "%s/build/default.yaml", traits.user_data_dir);
    int have_ver_path = snprintf(ver_dst, sizeof ver_dst, "%s/build/.librime-version", traits.user_data_dir) < (int)sizeof ver_dst;
    const char *rime_ver = rime->get_version ? rime->get_version() : NULL;
    int ver_matches = rime_ver && rime_ver[0] && have_ver_path &&
                      base_read_line(ver_dst, saved, sizeof saved) >= 0 && !strcmp(saved, rime_ver);
    int need_default = access(build_default, R_OK) != 0;
    int stale_ver = rime_ver && rime_ver[0] && !ver_matches;
    if ((need_default || stale_ver) && access(traits.user_data_dir, W_OK) == 0) {
        /* Full maintenance when librime itself upgraded (or before the engine
         * version was recorded) rebuilds incompatible binary prism files such
         * as Prism/4.0 -> Prism/5.0 even when default.yaml already exists. */
        rime->start_maintenance(stale_ver ? True : False);
        rime->join_maintenance_thread();
        if (rime_ver && rime_ver[0] && have_ver_path && access(build_default, R_OK) == 0) {
            int len = snprintf(saved, sizeof saved, "%s\n", rime_ver);
            if (len >= (int)sizeof saved) say("Cannot record librime version: version string is too long");
            else if (len > 0 && conf_write_atomic(ver_dst, saved, (size_t)len, 0644) < 0)
                say("Cannot record librime version: %s", strerror(errno));
        }
        started_deploy = deploy_time(user_dir);
    }

    session = rime->create_session();
    if (!session) return -1;
    apply_schema(chinese_enabled, 0);
#else
    (void)shared_dir; (void)user_dir;
#endif
    return 0;
}

void ime_done(void)
{
#ifdef CONFIG_IME
    if (!rime) return;
    if (session) rime->destroy_session(session);
    rime->finalize();
    session = 0;
    rime = NULL;
#endif
}

int ime_reload(void)
{
#ifdef CONFIG_IME
    /* Its own directories again (the system's, unless ime_init was given others). */
    struct timespec deployed = deploy_time(started_user);
    if (rime && session && installed_cn_schema() == started_schema &&
        deployed.tv_sec == started_deploy.tv_sec && deployed.tv_nsec == started_deploy.tv_nsec) {
        int had_cn = chinese_enabled, had_en = english_enabled;
        load_mode_settings(1);
        if ((current_mode == IME_MODE_CN && !chinese_enabled) ||
            (current_mode == IME_MODE_EN && !english_enabled)) {
            rime->clear_composition(session);
            en_pick = -1;
            commit_buf[0] = '\0';
            current_mode = IME_MODE_RAW;
        }
        return chinese_enabled != had_cn || english_enabled != had_en ? 1 : 0;
    }
    /* As ibus-rime and fcitx5-rime redeploy: finalize, initialize again. */
    ime_done();
    return ime_init(started_shared, started_user) == 0 ? 1 : -1;
#else
    return 0;
#endif
}

void ime_set_focus(int f)
{
#ifdef CONFIG_IME
    focused = f != 0;
    if (!focused && rime && session) {
        rime->clear_composition(session);
        en_pick = -1;
    }
#else
    (void)f;
#endif
}

void ime_set_mode(int mode)
{
#ifdef CONFIG_IME
    if (in_window || mode < IME_MODE_RAW || mode > IME_MODE_EN ||
        (mode == IME_MODE_CN && !chinese_enabled) ||
        (mode == IME_MODE_EN && !english_enabled)) return;
    if (!rime || !session) { current_mode = mode; return; }
    if (mode == current_mode) return;
    end_composition(); /* English mode's word is committed, as fcitx5 does on a switch */
    current_mode = mode;
    if (current_mode != IME_MODE_RAW) apply_schema(current_mode == IME_MODE_CN, current_mode == IME_MODE_CN);
#else
    (void)mode;
#endif
}

int ime_cycle_mode(void)
{
#ifdef CONFIG_IME
    load_mode_settings(rime != NULL);
    int next = IME_MODE_RAW;
    if (current_mode == IME_MODE_RAW)
        next = chinese_enabled ? IME_MODE_CN : english_enabled ? IME_MODE_EN : IME_MODE_RAW;
    else if (current_mode == IME_MODE_CN)
        next = english_enabled ? IME_MODE_EN : IME_MODE_RAW;
    ime_set_mode(next);
#endif
    return ime_mode();
}

int ime_mode(void) { return current_mode; }
const char *ime_mode_desc(void) { return mode_descriptions[current_mode]; }

const char *ime_mode_label(void)
{
#ifdef CONFIG_IME
    static char label[40];
    if (current_mode == IME_MODE_CN) {
        snprintf(label, sizeof label, "%.15s%.15s", mode_labels[current_mode], width_labels[full_width]);
        return label;
    }
#endif
    return mode_labels[current_mode];
}

const char *ime_toggle_width(void)
{
#ifdef CONFIG_IME
    if (!rime || !session || current_mode != IME_MODE_CN) return NULL;
    rime->clear_composition(session);
    full_width = !full_width;
    rime->set_option(session, "ascii_punct", full_width ? False : True);
    rime->set_option(session, "full_shape", False);
    return width_descriptions[full_width];
#else
    return NULL;
#endif
}

int ime_width_key(int key, int mods)
{
#ifdef CONFIG_IME
    /* Cooked input carries an ASCII character, not the key's level-0 symbol. */
    return key > 0 && key < 128 && width_match((uint32_t)tolower(key), mods, 1);
#else
    (void)key; (void)mods;
    return 0;
#endif
}

int ime_action(int key, const char **notice)
{
    *notice = NULL;
    if (key == K_CTRL_SPACE) ime_cycle_mode();
    else if (key == K_ACT_IME_CN) {
#ifdef CONFIG_IME
        load_mode_settings(rime != NULL);
        ime_set_mode(chinese_enabled ? IME_MODE_CN : english_enabled ? IME_MODE_EN : IME_MODE_RAW);
#endif
    } else if (key == K_ACT_IME_RAW) ime_set_mode(IME_MODE_RAW);
    else if (key == K_ACT_IME_WIDTH) { *notice = ime_toggle_width(); return 1; }
    else return 0;
    *notice = ime_mode_desc();
    return 1;
}

#ifdef CONFIG_IME

static int menu_count(void)
{
    if (!rime || !session) return -1;
    RIME_STRUCT(RimeContext, ctx);
    int n = -1;
    if (rime->get_context(session, &ctx)) {
        if (ctx.composition.preedit && ctx.composition.preedit[0] != '\0')
            n = ctx.menu.num_candidates;
        rime->free_context(&ctx);
    }
    return n;
}

static void commit_add(const char *text)
{
    size_t used = strlen(commit_buf);
    snprintf(commit_buf + used, sizeof commit_buf - used, "%s", text ? text : "");
}

/* Collect any pending Rime commit into commit_buf. When select_idx >= 0, first
 * selects that candidate on the current page if in range. */
static void rime_collect(int select_idx, int ncands)
{
    if (select_idx >= 0 && (select_idx >= ncands || !rime->select_candidate_on_current_page ||
        !rime->select_candidate_on_current_page(session, (size_t)select_idx))) return;
    RIME_STRUCT(RimeCommit, commit);
    if (rime->get_commit(session, &commit)) {
        commit_add(commit.text);
        rime->free_commit(&commit);
    }
}

/* What is being composed ends without a key: committed in English mode (as
 * fcitx5's keyboard engine commits its word when the input method is
 * switched), dropped in Chinese mode (Rime's Caps_Lock: clear). */
static void end_composition(void)
{
    if (!rime || !session) return;
    if (current_mode == IME_MODE_EN) {
        int pick = en_pick;
        en_pick = -1;
        if (pick >= 0) rime_collect(pick, menu_count());
        commit_add(rime->get_input(session)); /* what no completion took */
    }
    rime->clear_composition(session);
}

/* Caps Lock is handled directly by the host front end rather than Rime's
 * internal ascii_mode: locking ends any active composition (end_composition),
 * and while locked every key passes straight through as typed. */
#define RIME_RELEASE_MASK (1 << 30)
static int caps_locked;

#endif

void ime_caps_key(int pressed, int locked)
{
    (void)locked;
#ifdef CONFIG_IME
    if (pressed) end_composition();
#else
    (void)pressed;
#endif
}

void ime_set_caps(int locked)
{
#ifdef CONFIG_IME
    caps_locked = locked != 0;
    if (caps_locked) end_composition();
#else
    (void)locked;
#endif
}

#ifdef CONFIG_IME

/* A key, as librime's front ends give it: the keysym and the X11 modifiers
 * fcitx5-rime and IBus use (Shift, Control, Mod1, Mod4/Super) with the
 * release flag. The resolved keysym already contains Num Lock and the
 * keyboard layout; Caps Lock passthrough is handled without Rime's
 * ascii_mode. Any commit is collected. */
static int rime_key(unsigned int sym, unsigned int mask)
{
    mask &= (1u << 0) | (1u << 2) | (1u << 3) | (1u << 6) | (1u << 26) | (1u << 30);
    if (mask & (1u << 6)) mask |= 1u << 26; /* IBus virtual Super */
    force_composition_mode();
    Bool handled = rime->process_key(session, (int)sym, (int)mask);
    force_composition_mode();
    rime_collect(-1, 0);
    return handled != 0;
}

/* English mode, as fcitx5's keyboard engine with word hints
 * (src/im/keyboard/keyboard.cpp, KeyboardEngine::keyEvent): the letters
 * typed make the word, shown with Rime's completions and none of them chosen;
 * Tab and Shift+Tab move through those of the page (from none to the first or
 * the last, past either end to none again; with no completion, Tab is typed
 * as below, never swallowed); BackSpace takes a letter back; Page Up and
 * Page Down turn the completions' page.
 * Any other key ends the word: the letters exactly as typed (or the
 * completion Tab moved to) are committed, then the key itself goes on as
 * typed (Space, Return, Escape, digits of the main row or the keypad,
 * punctuation, arrows, Ctrl, Alt or Super with a key). Modifiers alone and
 * releases change nothing. Only letters, BackSpace and the page keys reach
 * Rime, so its selector never takes a key: nothing typed is lost or changed
 * without Tab. */
static int en_key(unsigned int sym, unsigned int mask)
{
    if ((mask & RIME_RELEASE_MASK) || keys_sym_is_modifier(sym)) return 0;
    int plain = !(mask & ((1u << 2) | (1u << 3) | (1u << 6) | (1u << 26))); /* no Ctrl, Alt, Super */
    const char *in = rime->get_input(session);
    int composing = in && in[0];
    if (plain && ((sym < 128 && isalpha((int)sym)) || (composing && sym == 0xff08))) {
        en_pick = -1; /* a letter more or less: the word as typed again */
        return rime_key(sym, mask);
    }
    if (!composing) return 0;
    if (plain && (sym == 0xff55 || sym == 0xff56) && menu_count() > 0) {
        /* Page Up, Page Down: the completions' pages, as fcitx5's PrevPage
         * and NextPage keys page any engine's candidates; none chosen. */
        en_pick = -1;
        rime_key(sym, mask);
        return 1;
    }
    int n = plain && (sym == 0xff09 || sym == 0xfe20) ? menu_count() : 0;
    if (n > 0) { /* Tab; Shift+Tab: ISO_Left_Tab, or Tab with Shift */
        en_pick = (sym == 0xfe20 || (mask & 1u))
            ? (en_pick < 0 ? n - 1 : en_pick - 1)
            : (en_pick + 1 >= n ? -1 : en_pick + 1);
        return 1;
    }
    /* Without a completion to move to, Tab is typed like any other key. */
    end_composition();
    return 0;
}

#endif

int ime_process_key(int key)
{
#ifdef CONFIG_IME
    if (!rime || !session || !focused || current_mode == IME_MODE_RAW || caps_locked) return 0;
    static const struct { int key, sym; } keymap[] = {
        { '\b', 0xff08 }, { '\t', 0xff09 }, { '\n', 0xff0d }, { 27, 0xff1b },
        { K_LEFT, 0xff51 }, { K_UP, 0xff52 }, { K_RIGHT, 0xff53 }, { K_DOWN, 0xff54 },
        { K_PGUP, 0xff55 }, { K_PGDN, 0xff56 }, { K_DEL, 0xffff }, { K_BOL, 0xff50 },
        { K_EOL, 0xff57 },
    };
    unsigned int sym = (unsigned int)key;
    for (size_t i = 0; i < sizeof keymap / sizeof *keymap; i++)
        if (keymap[i].key == key) { sym = (unsigned int)keymap[i].sym; break; }
    if (current_mode == IME_MODE_EN) {
        /* A direct program's key as a keysym: K_TEXT (ä), the control
         * characters of Ctrl+letter and Ctrl+digit are none of en_key's own
         * keys, so they end the word and go on. */
        int shift = key == '\t' && (keys_modifiers() & KEYS_SHIFT);
        return en_key(key == K_TEXT ? 0xffffffu : sym, shift ? 1u : 0u);
    }

    int ncands = menu_count();
    int composing = (ncands >= 0);

    // Chinese mode's candidate selection when composing:
    //   1..9, 0       -> candidates 1..10 (index 0..9)
    //   Ctrl+1..9, 0  -> candidates 11..20 (index 10..19)
    // Ctrl+0..9 is always consumed while composing so it never leaks to the
    // focused application (e.g. browser tab shortcuts) even on a short page or
    // empty candidate list.
    int is_ctrl_digit = key >= K_CTRL_0 && key <= K_CTRL_0 + 9;
    int is_digit = key >= '0' && key <= '9';
    if (composing && (is_ctrl_digit || (is_digit && ncands > 0))) {
        /* Rime's input has a letter: pinyin being typed, whose menu the digits
         * choose from. Without one it is a digit separator waiting ("3." of
         * 3.14: librime's punctuator/digit_separators), which takes the digits. */
        int has_letter = 0;
        for (const char *in = rime->get_input(session); in && *in; in++)
            if (isalpha((unsigned char)*in)) { has_letter = 1; break; }
        if (is_ctrl_digit || has_letter) {
            int d = is_ctrl_digit ? key - K_CTRL_0 : key - '0';
            int idx = (is_ctrl_digit ? 10 : 0) + (d == 0 ? 9 : d - 1);
            if (ncands > 0 && has_letter) rime_collect(idx, ncands);
            return 1;
        }
    }

    // A character beyond ASCII (ä, a dead key's é): the program types it;
    // Rime has no key for it, and its composition stays.
    if (key == K_TEXT) return 0;

    // Other control combinations (Ctrl+C, Ctrl+D, Ctrl+L, Alt+X, etc.):
    // If user presses a combo while composing, abort composition and pass through!
    if ((key < 0x20 && key != '\b' && key != '\t' && key != '\n' && key != 27) ||
        is_ctrl_digit || key >= 0x200) {
        if (composing) rime->clear_composition(session);
        return 0;
    }

    // In Chinese mode every key goes to Rime, as in any Rime front end: it
    // takes its own (letters; at full width the punctuation of
    // default.custom.yaml's table, but not "." or ":" right after a digit:
    // 3.14, 12:30, and the key again gives the full-width stop or colon)
    // and gives back the others (digits, space, Enter, the rest), which go on
    // as typed. It has to see them to know what came before.
    return ime_key_event(sym, 0);
#else
    (void)key;
    return 0;
#endif
}

int ime_key_event(unsigned int sym, unsigned int mask)
{
#ifdef CONFIG_IME
    if (!rime || !session || !focused || current_mode == IME_MODE_RAW || caps_locked || !sym) return 0;
    return current_mode == IME_MODE_EN ? en_key(sym, mask) : rime_key(sym, mask);
#else
    (void)sym; (void)mask;
    return 0;
#endif
}

const char *ime_get_commit(void)
{
#ifdef CONFIG_IME
    if (commit_buf[0] == '\0') return NULL;
    static char out[512];
    base_copy_z(out, sizeof out, commit_buf);
    commit_buf[0] = '\0';
    return out;
#else
    return NULL;
#endif
}

int ime_get_menu(struct ime_menu *m)
{
    memset(m, 0, sizeof *m);
    m->highlighted = -1;
    m->last_page = 1;
    int active = 0;
#ifdef CONFIG_IME
    RIME_STRUCT(RimeContext, ctx);
    if (!rime || !session || current_mode == IME_MODE_RAW || !rime->get_context(session, &ctx)) return 0;
    active = ctx.composition.preedit && ctx.composition.preedit[0];
    if (active) {
        base_copy_z(m->preedit, sizeof m->preedit, ctx.composition.preedit);
        m->n = base_clamp(ctx.menu.num_candidates, 0, IME_MENU_MAX);
        for (int i = 0; i < m->n; i++) base_copy_z(m->cand[i], sizeof m->cand[i], ctx.menu.candidates[i].text);
        m->page = ctx.menu.page_no;
        m->page_size = ctx.menu.page_size;
        m->last_page = ctx.menu.is_last_page != 0;
        m->highlighted = current_mode == IME_MODE_EN ? en_pick : ctx.menu.highlighted_candidate_index;
    }
    rime->free_context(&ctx);
#endif
    return active;
}

int ime_get_candidates(int start, char (*out)[48], int max, int *more)
{
    if (more) *more = 0;
#ifdef CONFIG_IME
    if (!rime || !session || current_mode == IME_MODE_RAW || start < 0 || max <= 0 || !out) return 0;
    int got = 0;
    RimeCandidateListIterator it = { 0 };
    if (rime->candidate_list_from_index(session, &it, start)) {
        while (got < max && rime->candidate_list_next(&it)) {
            base_copy_z(out[got], sizeof out[0], it.candidate.text ? it.candidate.text : "");
            got++;
        }
        if (more && got == max && rime->candidate_list_next(&it)) *more = 1;
        rime->candidate_list_end(&it);
    }
    return got;
#else
    (void)start; (void)out; (void)max;
    return 0;
#endif
}

int ime_select(int idx)
{
#ifdef CONFIG_IME
    if (!rime || !session || current_mode == IME_MODE_RAW || idx < 0) return 0;
    size_t before = strlen(commit_buf);
    if (!rime->select_candidate(session, (size_t)idx)) return 0;
    rime_collect(-1, 0);
    en_pick = -1;
    return strlen(commit_buf) > before;
#else
    (void)idx;
    return 0;
#endif
}

static size_t append_padded(char *dst, size_t size, size_t pos, const char *s, int target_cells)
{
    if (pos >= size) return pos;
    size_t slen = strlen(s);
    if (pos + slen < size) {
        memcpy(dst + pos, s, slen);
        pos += slen;
    }
    int pad = target_cells - base_utf8_cells(s, BASE_UTF8_TOLERANT);
    while (pad-- > 0 && pos + 1 < size) dst[pos++] = ' ';
    dst[pos] = '\0';
    return pos;
}

int ime_get_overlay(char *row1, char *row2, size_t size)
{
    struct ime_menu m;
    row1[0] = row2[0] = '\0';
    if (!ime_get_menu(&m)) return 0;
    int has_row2 = m.n > 10, en = ime_mode() == IME_MODE_EN;
    /* English mode: no digit labels (digits are typed, en_key), the
     * completion Tab moved to in brackets, none at first. */
    char hdr1[160];
    const char *hdr2 = en ? "" : "Ctrl+1..0";
    snprintf(hdr1, sizeof hdr1, "[%s p.%d] %s", ime_mode_label(), m.page + 1, m.preedit);
    int w_hdr1 = base_utf8_cells(hdr1, BASE_UTF8_TOLERANT);
    int w_hdr2 = has_row2 ? base_utf8_cells(hdr2, BASE_UTF8_TOLERANT) : 0;
    int w_hdr = w_hdr1 > w_hdr2 ? w_hdr1 : w_hdr2;
    size_t l1 = append_padded(row1, size, append_padded(row1, size, 0, hdr1, w_hdr), " | ", 3);
    size_t l2 = has_row2 ? append_padded(row2, size, append_padded(row2, size, 0, hdr2, w_hdr), " | ", 3) : 0;
    for (int i = 0; i < (m.n < 10 ? m.n : 10) && l1 < size; i++) {
        int label = (i + 1) % 10, w[2] = { 0, 0 };
        char item[2][128] = { "", "" };
        for (int r = 0; r < (has_row2 && 10 + i < m.n ? 2 : 1); r++) {
            int idx = r * 10 + i, hl = idx == m.highlighted;
            const char *text = m.cand[idx];
            if (en) snprintf(item[r], sizeof item[r], hl ? "[%s]" : " %s ", text);
            else snprintf(item[r], sizeof item[r],
                          r ? (hl ? "[^%d.%s]" : "^%d.%s ") : (hl ? "[%d.%s]" : " %d.%s "), label, text);
            w[r] = base_utf8_cells(item[r], BASE_UTF8_TOLERANT);
        }
        int col_w = (w[0] > w[1] ? w[0] : w[1]) + 1;
        l1 = append_padded(row1, size, l1, item[0], col_w);
        if (has_row2 && item[1][0]) l2 = append_padded(row2, size, l2, item[1], col_w);
    }
    return 1;
}
