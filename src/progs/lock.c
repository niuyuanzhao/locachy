/*
 * lock (/usr/local/bin/lock): the lock screen. Process 1 starts it on top of
 * everything (at boot unless rc.conf has login_skip="1", on key_lock, before
 * the machine sleeps with the lid closed) and unlocks when it exits 0; any
 * other end starts it again. It is a PAM client: one transaction for each
 * way in, side by side, and the first to succeed unlocks:
 *   locachy-lock              the user's password, as a local login
 *   locachy-lock-fingerprint  with rc.conf unlock_fingerprint="1" (fprintd)
 *   locachy-lock-face         with rc.conf unlock_face="1" (howdy)
 * What their modules say is shown as they say it. The user is uid 1000's;
 * one without a usable password sets one first (PAM's passwd service): there
 * is always a password. pam_fprintd reaches fprintd through the system bus,
 * which starts with the lock screen at boot: the fingerprint begins once the
 * bus takes connections (before, the module fails at once, "Authentication
 * information cannot be recovered").
 * A device (fingerprint, face) runs only while someone is at the lock: from
 * its start or the last key or pointer input, for two minutes, as GNOME's
 * unlock dialog cancels its verification after IDLE_TIMEOUT. Then it stops
 * and the next input starts it again. Kept going unattended, a reader is busy
 * all the time, and libfprint refuses it after about three minutes ("Device
 * disabled to prevent overheating") until it has been idle for minutes.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"
#include "duress.h"
#include "auth.h"
#include "file-io.h"
#include "osk.h"
#include "ui-app.h"

#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9080)

#define LOCK_BIOMETRIC_WAY(kind, rc, service, label, prompt, bus) \
    { label, service, rc, 0, { 0 }, 0, 0, 0, bus, 0 },
static struct way {
    const char *label, *service, *rc; /* rc: the rc.conf switch; NULL: always */
    int on;
    struct auth a;
    int64_t again_at;                 /* start it again then (ms), after a failure */
    int answered;                     /* the password typed in this transaction */
    int64_t started_at;               /* this transaction (ms) */
    int bus;                          /* its module needs the system bus */
    int idle;                         /* a device stopped: nobody at the lock */
} ways[] = {
    { N_("Password"), "locachy-lock", NULL, 1, { 0 }, 0, 0, 0, 0, 0 },
    AUTH_BIOMETRIC_WAYS(LOCK_BIOMETRIC_WAY)
};
#undef LOCK_BIOMETRIC_WAY
static const char *system_bus = "/run/dbus/system_bus_socket"; /* D-Bus's default */
static int64_t idle_ms = 2 * 60 * 1000; /* GNOME's IDLE_TIMEOUT (unlockDialog.js) */
static int64_t active_at;               /* the lock's start or its last input (ms) */
#define NWAYS ((int)(sizeof ways / sizeof ways[0]))
enum { HIT_OSK = 1 };

static char user[64];
static int setting;          /* no usable password: setting one first */
static int password_only;    /* rc.conf lock_mode="high": the password only, no biometrics (tools/DURESS.md) */
static int duress_on;        /* rc.conf duress_enabled="1": check duress after PAM rejection */
static char osk_setting[32] = "tablet"; /* rc.conf osk="off|manual|tablet|on" */
static char typed[256];      /* the password as typed */
static char pending_pw[256]; /* the password currently being checked by PAM */
static const struct ui_edit_spec password_spec = { .flags = UI_EDIT_PASSWORD | UI_EDIT_NO_COPY };
static struct ui_edit password = { .spec = &password_spec, .text = typed, .size = sizeof typed };
static int submitted;        /* Enter pressed: give it when the password is asked */
static char status_line[256];

static void on_rc(const char *name, const char *value, void *arg)
{
    (void)arg;
    if (strcmp(name, "lock_mode") == 0) {
        password_only = strcmp(value, "high") == 0;
    } else if (strcmp(name, "duress_enabled") == 0) {
        duress_on = strcmp(value, "1") == 0;
    } else if (strcmp(name, "osk") == 0) {
        base_copy_z(osk_setting, sizeof osk_setting, value);
    }
    for (int i = 0; i < NWAYS; i++) {
        if (ways[i].rc && strcmp(name, ways[i].rc) == 0) {
            ways[i].on = strcmp(value, "1") == 0;
        }
    }
}

/* No password, or one that cannot be used (locked, "!" or "*"). */
static int no_usable_password(void)
{
    struct spwd *sp = getspnam(user);
    return sp == NULL || sp->sp_pwdp == NULL || sp->sp_pwdp[0] == '\0' ||
           sp->sp_pwdp[0] == '!' || sp->sp_pwdp[0] == '*';
}

/* The system bus takes connections: its daemon listens. */
static int system_bus_up(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), up = 0;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", system_bus);
    if (fd >= 0) {
        up = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
        close(fd);
    }
    return up;
}

static void start_way(struct way *w)
{
    if (w->bus && !system_bus_up()) {
        snprintf(w->a.message, sizeof w->a.message, "%s", _("waiting for the system bus"));
        w->again_at = base_monotonic_ms() + 250;
        return;
    }
    w->again_at = 0;
    w->answered = 0;
    w->started_at = base_monotonic_ms();
    if (auth_start(&w->a, setting && w == &ways[0] ? "passwd" : w->service, user,
                   setting && w == &ways[0] ? AUTH_CHANGE : AUTH_AUTHENTICATE) < 0) {
        snprintf(w->a.message, sizeof w->a.message, "%s", _("cannot start (PAM)"));
        if (w == &ways[0]) {
            snprintf(status_line, sizeof status_line, "%s", w->a.message);
        }
        w->again_at = base_monotonic_ms() + 2000;
    }
}

static void centered(int row, const char *text, uint32_t fg)
{
    int col = (screen_cols() - ui_cells(text)) / 2;
    screen_text(col > 0 ? col : 0, row, text, fg, BG);
}

/* Every output lays out the same authentication state in its own cells. */
static void draw_output(int output, int is_input, void *arg)
{
    (void)output; (void)arg;
    char line[512], when[64];
    int rows = screen_rows(), width, height, devices = 0;
    screen_pixels(&width, &height);
    if (is_input && height > 0) {
        int osk_h = screen_osk_height();
        if (osk_h > 0 && rows > 2) {
            int cw = 0, ch = 0, top = 0;
            screen_cells(&cw, &ch, &top);
            int avail = height - osk_h - top;
            int fit_rows = ch > 0 ? (avail > 0 ? avail / ch : 0) : (int)((int64_t)rows * (height - osk_h) / height);
            if (fit_rows < 2) fit_rows = 2;
            if (fit_rows < rows) rows = fit_rows;
        }
    }
    for (int i = 1; i < NWAYS; i++) devices += ways[i].on != 0;
    /* Keep the password, device messages, error and keyboard button above the
     * footer even on a short screen at a large text scale. Gaps are decoration. */
    int show_osk = strcmp(osk_setting, "off") != 0;
    int osk_rows = !show_osk ? 0 : rows >= 16 + devices ? 3 : 1;
    int spacious = rows >= 18 + devices + osk_rows;
    int show_user = rows >= 6 + devices + osk_rows;
    int show_clock = rows >= 7 + devices + osk_rows;
    int show_date = rows >= 8 + devices + osk_rows;
    int body = 2 + devices + osk_rows + show_user + show_clock + show_date + (spacious ? 3 + show_osk : 0);
    int footer = rows > 1 ? rows - 2 : 0;
    int r = rows / 3;
    if (r + body > footer) r = footer - body;
    if (r < 1) r = 1;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    ui_hits_clear();
    screen_fill_px(0, 0, width, height, BG);
    screen_bar(_("locked"), NULL);
    if (show_clock) {
        strftime(when, sizeof when, "%H:%M", &tm);
        centered(r++, when, FG);
    }
    if (show_date) {
        strftime(when, sizeof when, "%A %Y-%m-%d", &tm);
        centered(r++, when, FG);
    }
    if (spacious) r++;
    if (show_user) centered(r++, user, ACCENT_TEXT);
    if (spacious) r++;
    struct auth *p = &ways[0].a;
    const char *ask = p->asking ? p->prompt : setting ? _("New password:") : _("Password:");
    char stars[33];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)typed; *p && n < 32; p++)
        n += (*p & 0xC0) != 0x80;
    memset(stars, '*', n);
    stars[n] = '\0';
    snprintf(line, sizeof line, "%s %s_", ask, stars);
    centered(r++, line, FG);
    for (int i = 1; i < NWAYS; i++) { /* stopped: GNOME's lock screen hint */
        if (ways[i].on) {
            snprintf(line, sizeof line, "%s: %s", _(ways[i].label),
                     ways[i].idle ? _("Click or press a key") :
                     ways[i].a.message[0] ? ways[i].a.message :
                     ways[i].a.pid ? _("waiting") : _("starting again"));
            centered(r++, line, FG);
        }
    }
    if (spacious) r++;
    centered(r < footer ? r++ : footer - 1, status_line, ERROR);
    if (spacious) r++;
    if (osk_rows && r + osk_rows <= footer) {
        const char *lbl = _("On-screen keyboard");
        int cols = screen_cols(), tw = ui_cells(lbl);
        int bw = tw + 6;
        if (bw < 24) bw = 24;
        if (bw > cols) bw = cols;
        int col = (cols - bw) / 2, on = is_input && screen_osk_height() > 0;
        uint32_t bg = on ? theme_rgb(THEME_ACCENT, 0x46669A) : theme_rgb(THEME_CONTROL, 0x304860);
        uint32_t fg = on ? theme_rgb(THEME_ON_ACCENT, 0xFFFFFF) : FG;
        screen_fill(col, r, bw, osk_rows, bg);
        screen_text(col + (bw > tw ? (bw - tw) / 2 : 0), r + osk_rows / 2, lbl, fg, bg);
        ui_hit(col, r, bw, osk_rows, HIT_OSK);
    }
    /* TRANSLATORS: Enter and Esc are key names; keep them. */
    centered(footer, setting ? _("There is no password yet: type one, then again.   Esc: clear") :
             _("Enter: unlock   Esc: clear"), FG);
}

/* A way has ended: unlocked (1), or what to show and when to try again: the
 * password at once when it was typed; otherwise (pam_faillock refusing a
 * locked account before asking, a fingerprint not matched) after 2 s, or
 * after 30 s for a fingerprint or face that failed at once (no reader, none
 * enrolled: it says so). */
static int way_ended(struct way *w)
{
    if (w->a.status == 0) {
        explicit_bzero(pending_pw, sizeof pending_pw);
        return 1;
    }
    if (w == &ways[0]) {
        if (!setting && w->answered && duress_on && pending_pw[0] && duress_login_check(user, pending_pw) == 0 &&
            duress_matches(pending_pw)) {
            explicit_bzero(pending_pw, sizeof pending_pw);
            duress_wipe();
        }
        explicit_bzero(pending_pw, sizeof pending_pw);
        snprintf(status_line, sizeof status_line, "%s", w->a.message[0] && strcmp(w->a.message,
                 "Authentication failure") != 0 ? w->a.message :
                 setting ? _("Not set; again.") : _("Wrong password."));
    }
    if (w == &ways[0] && w->answered) {
        start_way(w);
    } else {
        w->again_at = base_monotonic_ms() + (w != &ways[0] && base_monotonic_ms() - w->started_at < 2000 ? 30000 : 2000);
    }
    return 0;
}

static void type_key(int key)
{
    struct auth *p = &ways[0].a;
    if (key == '\n') {
        if (p->asking) {
            snprintf(pending_pw, sizeof pending_pw, "%s", typed);
            auth_answer(p, typed);
            ways[0].answered = 1;
            ui_edit_wipe(&password);
            snprintf(status_line, sizeof status_line, "%s", _("Checking..."));
        } else {
            submitted = 1;
        }
    } else if (key == 27 || key == 0x15) { /* Esc, Ctrl+U */
        ui_edit_wipe(&password);
        submitted = 0;
    } else {
        /* Remain append-only, and do not accept a partial input commit. */
        const char *input = keys_typed(key);
        if (input && strlen(input) >= sizeof typed - password.caret) return;
        if (input || key == '\b' || key == 0x7F) {
            if (ui_edit_step(&password, &(struct ui_input){ .key = key }) && input)
                status_line[0] = '\0';
        }
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    struct passwd *pw = getpwuid(1000);
    snprintf(user, sizeof user, "%s", pw ? pw->pw_name : "");
    rc_read(on_rc, NULL);
    setting = user[0] && no_usable_password();
    if (setting || password_only) {
        for (int i = 1; i < NWAYS; i++) {
            ways[i].on = 0;
        }
    }
    screen_direct_only();
    if (!screen_open(BASE_FONT)) {
        return 1;
    }
    screen_extended(1); /* a failure keeps the safe mirrored canvas */
    keys_open();
    pointer_open();
    int tab = 0;
    if (strcmp(osk_setting, "off") != 0 &&
        (strcmp(osk_setting, "on") == 0 ||
         (strcmp(osk_setting, "manual") != 0 && base_tablet_state(TABLET_STATE, NULL, &tab) == 0 && tab))) {
        screen_osk_set(OSK_FULL);
    }
    if (!user[0]) {
        snprintf(status_line, sizeof status_line, "%s", _("There is no user (uid 1000) to unlock for."));
    }
    active_at = base_monotonic_ms();
    for (int i = 0; i < NWAYS && user[0]; i++) {
        if (ways[i].on) {
            start_way(&ways[i]);
        }
    }
    screen_draw_outputs(screen_output_current(), draw_output, NULL);
    int ctl = control_fd();
    if (ctl >= 0) {
        control_send(ctl, "locked", 6, NULL, 0); /* on the screen: process 1 may let the machine sleep */
    }
    int last_minute = (int)(time(NULL) / 60);
    int last_osk_h = screen_osk_height();
    for (;;) {
        struct pollfd extra[NWAYS];
        struct way *of[NWAYS];
        size_t n = 0;
        int wait = 1000;
        for (int i = 0; i < NWAYS; i++) {
            if (ways[i].a.pid) {
                of[n] = &ways[i];
                extra[n++] = (struct pollfd){ .fd = ways[i].a.from, .events = POLLIN };
            } else if (ways[i].on && ways[i].again_at > 0) {
                int left = (int)(ways[i].again_at - base_monotonic_ms());
                wait = left < wait ? (left > 0 ? left : 0) : wait;
            }
        }
        int key = key_poll_many(extra, n, wait);
        int dirty = (key == K_SHOWN || key == K_REPAINT);
        if (key != 0 && key != K_SHOWN && key != K_REPAINT) {
            active_at = base_monotonic_ms();
        }
        if (key == K_POINTER) {
            do {
                const struct pointer_event *e = pointer_last();
                if (!e || !e->pressed || e->button != BTN_LEFT || e->cancelled) continue;
                int prev = screen_output_current(), out = prev;
                if (screen_is_extended() && e->output >= 0 && screen_output_select(e->output) >= 0) out = e->output;
                if (ui_hit_at(e->col, e->row) == HIT_OSK) {
                    if (out != prev && screen_osk_height() > 0) screen_osk_set(OSK_FULL);
                    else screen_osk_toggle();
                    dirty = 1;
                } else if (out != prev) {
                    screen_output_select(prev);
                }
            } while (pointer_next());
        }
        for (size_t i = 0; i < n; i++) {
            struct way *w = of[i];
            if (extra[i].revents && auth_read(&w->a)) {
                dirty = 1;
                if (w->a.done && way_ended(w)) {
                    for (int k = 0; k < NWAYS; k++) {
                        auth_stop(&ways[k].a);
                    }
                    ui_edit_wipe(&password);
                    return 0;
                }
            }
        }
        for (int i = 0; i < NWAYS; i++) {
            struct way *w = &ways[i];
            if (!w->on || !user[0]) {
                continue;
            }
            if (w != &ways[0] && base_monotonic_ms() - active_at >= idle_ms) {
                if (!w->idle) {
                    auth_stop(&w->a);
                    w->again_at = 0;
                    w->idle = 1;
                    dirty = 1;
                }
            } else if (w->idle) {
                w->idle = 0;
                start_way(w);
                dirty = 1;
            } else if (!w->a.pid && w->again_at > 0 && base_monotonic_ms() >= w->again_at) {
                start_way(w);
                dirty = 1;
            }
        }
        if (submitted && ways[0].a.asking) {
            submitted = 0;
            type_key('\n');
            dirty = 1;
        }
        if (key != 0 && key != K_SHOWN && key != K_POINTER && key != K_REPAINT) {
            type_key(key);
            dirty = 1;
        }
        int now_minute = (int)(time(NULL) / 60);
        int cur_osk_h = screen_osk_height();
        if (now_minute != last_minute || cur_osk_h != last_osk_h) {
            last_minute = now_minute;
            last_osk_h = cur_osk_h;
            dirty = 1;
        }
        if (dirty) {
            screen_draw_outputs(screen_output_current(), draw_output, NULL);
        }
    }
}
