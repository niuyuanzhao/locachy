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
#include <errno.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "internal.h"
#include "duress.h"
#include "auth.h"
#include "config.h"
#include "control-center.h"
#include "file-io.h"
#include "osk.h"
#include "panel.h"
#include "session.h"
#include "ui-app.h"

#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9080)

#define LOCK_BIOMETRIC_WAY(kind, rc, service, label, prompt, bus) \
    { label, rc, 0, 0, { 0 }, 0, 0 },
static struct way {
    const char *label, *rc; /* rc: NULL for the password; policy comes from auth_biometric_ways */
    int on, idle;
    struct auth a;
    int64_t again_at, started_at;
} ways[] = {
    { N_("Password"), NULL, 1, 0, { 0 }, 0, 0 },
    AUTH_BIOMETRIC_WAYS(LOCK_BIOMETRIC_WAY)
};
#undef LOCK_BIOMETRIC_WAY
static const char *system_bus = "/run/dbus/system_bus_socket"; /* D-Bus's default */
static int64_t idle_ms = 2 * 60 * 1000; /* GNOME's IDLE_TIMEOUT (unlockDialog.js) */
#define NWAYS ((int)(sizeof ways / sizeof ways[0]))
enum { HIT_OSK = 1, HIT_ROTATE };

static char user[64];
static int setting;          /* no usable password: setting one first */
static int duress_on;        /* rc.conf duress_enabled="1": check duress after PAM rejection */
static char osk_setting[32] = "tablet"; /* rc.conf osk="off|manual|tablet|on" */
static int in_view; /* --view: on a view's screen, with the viewer's keyboard and pointer alone */
static char typed[256];      /* the password as typed */
static char pending_pw[256]; /* the password currently being checked by PAM */
static const struct ui_edit_spec password_spec = { .flags = UI_EDIT_PASSWORD | UI_EDIT_NO_COPY };
static struct ui_edit password = { .spec = &password_spec, .text = typed, .size = sizeof typed };
static int submitted;        /* Enter pressed: give it when the password is asked */
static char status_line[256];
static volatile sig_atomic_t stop_signal;

static void on_stop_signal(int sig)
{
    stop_signal = sig;
}

static void lock_cleanup(void)
{
    explicit_bzero(pending_pw, sizeof pending_pw);
    explicit_bzero(typed, sizeof typed);
    ui_edit_wipe(&password);
    for (int k = 0; k < NWAYS; k++) auth_stop(&ways[k].a);
}

static void start_way(struct way *w)
{
    const struct auth_way *policy = w->rc ? &auth_biometric_ways[w - ways - 1] : NULL;
    w->idle = 0;
    if (policy && policy->bus) {
        int fd = base_unix_connect(system_bus, SOCK_STREAM | SOCK_CLOEXEC, NULL);
        if (fd < 0) {
            base_copy_z(w->a.message, sizeof w->a.message, _("waiting for the system bus"));
            w->again_at = base_monotonic_ms() + 250;
            return;
        }
        close(fd);
    }
    w->again_at = 0;
    w->started_at = base_monotonic_ms();
    if (auth_start(&w->a, policy ? policy->service : setting ? "passwd" : "locachy-lock", user,
                   !policy && setting ? AUTH_CHANGE : AUTH_AUTHENTICATE) < 0) {
        base_copy_z(w->a.message, sizeof w->a.message, _("cannot start (PAM)"));
        if (!policy) base_copy_z(status_line, sizeof status_line, w->a.message);
        w->again_at = base_monotonic_ms() + 2000;
    }
}

static void centered(int row, const char *text, uint32_t fg)
{
    int col = (screen_cols() - ui_cells(text)) / 2;
    screen_text(col > 0 ? col : 0, row, text, fg, BG);
}

/* As the bar's Rotate elsewhere: 1 where there is an accelerometer; *on: the screen turns with it. */
static int rotation(int *on, int toggle)
{
    int tablet = 0;
    if (in_view) return 0;
    (void)base_tablet_state(TABLET_STATE, NULL, &tablet);
    return cc_rotation(tablet, on, toggle);
}

/* Every output lays out the same authentication state in its own cells. */
static void draw_output(int output, int is_input, void *arg)
{
    (void)arg;
    char line[512], when[64];
    int rows = screen_rows(), width, height, devices = 0;
    screen_pixels(&width, &height);
    ui_hits_clear();
    screen_fill_px(0, 0, width, height, BG);
    screen_bar(_("locked"), NULL);
    int osk_h = is_input && height > 0 ? screen_osk_height() : 0;
    struct screen_output canvas;
    if (osk_h > 0 && rows > 2 && (screen_output_get(output, &canvas) < 0 || height == canvas.pixel_height)) {
        int cw = 0, ch = 0, top = 0;
        screen_cells(&cw, &ch, &top);
        int avail = height - osk_h - top;
        int fit_rows = ch > 0 ? (avail > 0 ? avail / ch : 0) : (int)((int64_t)rows * (height - osk_h) / height);
        rows = base_clamp(fit_rows, 2, rows);
    }
    for (int i = 1; i < NWAYS; i++) devices += ways[i].on != 0;
    /* What the bar's Kbd and Rotate do elsewhere: the lock's bar offers no controls. */
    struct { const char *label; int id, on; } buttons[2];
    int nbuttons = 0, button_w = 24, cols = screen_cols(), turns = 0;
    if (strcmp(osk_setting, "off") != 0)
        buttons[nbuttons++] = (typeof(buttons[0])){ _("On-screen keyboard"), HIT_OSK, osk_h > 0 };
    if (rotation(&turns, 0)) /* after the bar has looked at the mode: it asks for a repaint when that changes */
        buttons[nbuttons++] = (typeof(buttons[0])){ turns ? _("Rotate on") : _("Rotate lock"), HIT_ROTATE, turns };
    /* Keep the password, device messages, error and buttons above the
     * footer even on a short screen at a large text scale. Gaps are decoration. */
    int button_rows = !nbuttons ? 0 : rows >= 16 + devices ? 3 : 1;
    int spacious = rows >= 18 + devices + button_rows;
    int show_user = rows >= 6 + devices + button_rows;
    int show_clock = rows >= 7 + devices + button_rows;
    int show_date = rows >= 8 + devices + button_rows;
    int body = 2 + devices + button_rows + show_user + show_clock + show_date + (spacious ? 3 + !!nbuttons : 0);
    int footer = rows > 1 ? rows - 2 : 0;
    int r = rows / 3;
    if (r + body > footer) r = footer - body;
    if (r < 1) r = 1;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    for (int i = 0; i < show_clock + show_date; i++) {
        strftime(when, sizeof when, i == 0 ? "%H:%M" : "%A %Y-%m-%d", &tm);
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
    if (setting && in_view) line[0] = '\0';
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
    for (int i = 0; i < nbuttons; i++) button_w = base_clamp(ui_cells(buttons[i].label) + 6, button_w, cols);
    if (nbuttons * (button_w + 2) - 2 > cols) button_w = (cols + 2) / nbuttons - 2;
    for (int i = 0; i < nbuttons && r + button_rows <= footer; i++) {
        ui_fit(line, sizeof line, buttons[i].label, button_w, 0);
        int col = (cols - nbuttons * (button_w + 2) + 2) / 2 + i * (button_w + 2);
        uint32_t bg = buttons[i].on ? theme_rgb(THEME_ACCENT, 0x46669A) : theme_rgb(THEME_CONTROL, 0x304860);
        uint32_t fg = buttons[i].on ? theme_rgb(THEME_ON_ACCENT, 0xFFFFFF) : FG;
        screen_fill(col, r, button_w, button_rows, bg);
        screen_text(col + (button_w - ui_cells(line)) / 2, r + button_rows / 2, line, fg, bg);
        ui_hit(col, r, button_w, button_rows, buttons[i].id);
    }
    /* TRANSLATORS: Enter and Esc are key names; keep them. */
    centered(footer, setting && in_view ? _("Set the first password on this computer, not in the view.") :
             setting ? _("There is no password yet: type one, then again.   Esc: clear") :
             _("Enter: unlock   Esc: clear"), FG);
}

int main(int argc, char **argv)
{
    in_view = argc > 1 && strcmp(argv[1], "--view") == 0;
    /* Protect typed passwords from dumps; do not leave the screen unlocked on error. */
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) < 0)
        say("lock: cannot disable process dumps: %s", strerror(errno));
    signal(SIGPIPE, SIG_IGN);
    stop_signal = 0;
    struct sigaction sa = { .sa_handler = on_stop_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    struct base_user account;
    base_copy_z(user, sizeof user, base_user(1000, &account) == 0 ? account.name : "");
    struct spwd *sp = user[0] ? getspnam(user) : NULL;
    /* Only genuinely empty shadow password fields allow initial password setup;
     * missing shadow entries or locked accounts ("!" / "*") fail closed. */
    setting = user[0] && sp != NULL && sp->sp_pwdp != NULL && sp->sp_pwdp[0] == '\0';
    {
        char mode[16] = "";
        struct conf_field fields[NWAYS + 2] = {
            { "lock_mode", mode, sizeof mode, 0 },
            { "duress_enabled", &duress_on, CONF_FIELD_BOOL, 0 },
            { "osk", osk_setting, sizeof osk_setting, 0 },
        };
        for (int i = 1; i < NWAYS; i++)
            fields[i + 2] = (struct conf_field){ ways[i].rc, &ways[i].on, CONF_FIELD_BOOL, 0 };
        if (rc_read_fields(fields, sizeof fields / sizeof *fields) < 0)
            say("lock: cannot read authentication settings: %s", strerror(errno));
        if (setting || in_view || strcmp(mode, "high") == 0)
            for (int i = 1; i < NWAYS; i++) ways[i].on = 0;
    }
    ways[0].on = !(setting && in_view); /* only the local lock can enroll a first password */
    screen_direct_only();
    screen_set_locked(1);
    if (!screen_open(BASE_FONT)) {
        lock_cleanup();
        return 1;
    }
    screen_extended(1); /* a failure keeps the safe mirrored canvas */
    keys_open();
    pointer_open();
    int tab = 0;
    if (strcmp(osk_setting, "off") != 0 &&
        (strcmp(osk_setting, "on") == 0 ||
         (!in_view && strcmp(osk_setting, "manual") != 0 && base_tablet_state(TABLET_STATE, NULL, &tab) == 0 && tab))) {
        screen_osk_set(OSK_FULL);
    }
    if (!user[0]) base_copy_z(status_line, sizeof status_line, _("There is no user (uid 1000) to unlock for."));
    int answered = 0;
    int64_t active_at = base_monotonic_ms();
    for (int i = 0; i < NWAYS && user[0]; i++)
        if (ways[i].on) start_way(&ways[i]);
    int sensors = in_view ? -1 : open_uevent_socket(); /* at boot the accelerometer may come after the lock */
    screen_draw_outputs(screen_output_current(), draw_output, NULL);
    int ctl = control_fd();
    if (ctl >= 0) control_send(ctl, "locked", 6, NULL, 0); /* process 1 may let the machine sleep */
    int last_minute = (int)(time(NULL) / 60);
    for (;;) {
        if (stop_signal) {
            int sig = (int)stop_signal;
            lock_cleanup();
            return 128 + sig;
        }
        struct pollfd extra[NWAYS + 1];
        int wait = 1000;
        int64_t now = base_monotonic_ms();
        for (int i = 0; i < NWAYS; i++) {
            struct way *w = &ways[i];
            extra[i] = (struct pollfd){ .fd = w->a.pid ? w->a.from : -1, .events = POLLIN };
            if (!w->a.pid && w->again_at > 0 && w->again_at - now < wait)
                wait = w->again_at > now ? (int)(w->again_at - now) : 0;
        }
        extra[NWAYS] = (struct pollfd){ .fd = sensors, .events = POLLIN };
        int key = key_poll_many(extra, NWAYS + 1, wait);
        if (stop_signal) continue;
        int dirty = key == K_SHOWN || key == K_REPAINT;
        int has_input = key && !dirty;
        if (extra[NWAYS].revents) {
            int lost, seen = base_drain_uevents(sensors, "iio", &lost);
            if (seen < 0) { base_close(sensors); sensors = -1; }
            dirty |= seen || lost;
        }
        now = base_monotonic_ms();
        if (has_input) active_at = now;
        if (key == K_POINTER) {
            do {
                const struct pointer_event *e = pointer_last();
                if (!e || !e->pressed || e->button != BTN_LEFT || e->cancelled) continue;
                int prev = screen_output_current(), out = prev, osk_open = screen_osk_height() > 0;
                if (screen_is_extended() && e->output >= 0 && screen_output_select(e->output) >= 0) out = e->output;
                int hit = ui_hit_at(e->col, e->row);
                if (hit == HIT_OSK) {
                    if (out != prev && osk_open) screen_osk_set(OSK_FULL);
                    else screen_osk_toggle();
                    dirty = 1;
                } else if (out != prev) {
                    screen_output_select(prev);
                }
                if (hit != HIT_ROTATE) continue;
                int turns;
                dirty = 1;
                if (!rotation(&turns, 0)) continue; /* the accelerometer has gone, and its button goes */
                if (rotation(&turns, 1)) status_line[0] = '\0';
                else snprintf(status_line, sizeof status_line, _("Cannot write %s: %s"), RC_CONF, strerror(errno));
            } while (pointer_next());
        }
        for (int i = 0; i < NWAYS; i++) {
            struct way *w = &ways[i];
            if (!extra[i].revents || !auth_read(&w->a)) continue;
            dirty = 1;
            if (!w->a.done) continue;
            if (w->a.status == 0) {
                lock_cleanup();
                return 0;
            }
            if (!w->rc) {
                if (!setting && answered && duress_on && pending_pw[0] &&
                    duress_login_check(user, pending_pw) == 0 && duress_matches(pending_pw)) {
                    explicit_bzero(pending_pw, sizeof pending_pw);
                    duress_wipe();
                }
                explicit_bzero(pending_pw, sizeof pending_pw);
                base_copy_z(status_line, sizeof status_line,
                            w->a.message[0] && strcmp(w->a.message, "Authentication failure") != 0 ? w->a.message :
                            setting ? _("Not set; again.") : _("Wrong password."));
                if (answered) {
                    answered = 0;
                    start_way(w);
                    continue;
                }
            }
            /* Allow fast retries after a mismatch, but back off if a biometric
             * module fails before it can scan (no device or no enrollment). */
            now = base_monotonic_ms();
            w->again_at = now + (w->rc && now - w->started_at < 2000 ? 30000 : 2000);
        }
        now = base_monotonic_ms();
        for (int i = 0; i < NWAYS && user[0]; i++) {
            struct way *w = &ways[i];
            if (!w->on) continue;
            if (w->rc && now - active_at >= idle_ms) {
                if (w->idle) continue;
                auth_stop(&w->a);
                w->again_at = 0;
                w->idle = 1;
                dirty = 1;
            } else if (w->idle || (!w->a.pid && w->again_at > 0 && now >= w->again_at)) {
                start_way(w);
                dirty = 1;
            }
        }
        /* A queued Enter is answered first; a key read in this poll follows it. */
        int ready = submitted && ways[0].a.asking;
        int input_keys[] = { ready ? '\n' : 0, has_input && key != K_POINTER ? key : 0 };
        if (ready) submitted = 0;
        for (size_t i = 0; ways[0].on && i < sizeof input_keys / sizeof *input_keys; i++) {
            int k = input_keys[i];
            if (!k) continue;
            dirty = 1;
            if (k == '\n' && ways[0].a.asking) {
                base_copy_z(pending_pw, sizeof pending_pw, typed);
                auth_answer(&ways[0].a, typed);
                answered = 1;
                ui_edit_wipe(&password);
                base_copy_z(status_line, sizeof status_line, _("Checking..."));
            } else if (k == '\n') {
                submitted = 1;
            } else if (k == 27 || k == 0x15) { /* Esc, Ctrl+U */
                ui_edit_wipe(&password);
                submitted = 0;
            } else {
                /* Remain append-only, and do not accept a partial input commit. */
                const char *input = keys_typed(k);
                if ((!input || strlen(input) < sizeof typed - password.caret) && (input || k == '\b' || k == 0x7F) &&
                    ui_edit_step(&password, &(struct ui_input){ .key = k }) && input)
                    status_line[0] = '\0';
            }
        }
        int now_minute = (int)(time(NULL) / 60);
        if (now_minute != last_minute) {
            last_minute = now_minute;
            dirty = 1;
        }
        if (dirty) screen_draw_outputs(screen_output_current(), draw_output, NULL);
    }
}
