/*
 * Power & Battery category and interactive Energy / Battery Curves page
 * (included by settings.c).
 *
 * Follows KDE Info Center's Energy Information (kcm_energyinfo) extended for
 * removable and dual-battery laptops: tracks packs by physical identity
 * (retaining swapped-out spare packs), distinguishes uninserted ('R') breaks
 * from sleep/off gaps, plots slot swap & discharge handoff markers, and
 * manages EC charge start/stop thresholds.
 */

#include <sys/inotify.h>

#include "battery-history.h"

static void settings_copy_clipboard(const char *text, size_t len, const char *ok_msg)
{
    set_notice(clipboard_set(0, text, len) == 0 ? ok_msg : _("Clipboard service is not running."));
}

enum {
    SETTINGS_SUCCESS_RGB = 0x7DCEA0, SETTINGS_WARNING_RGB = 0xF8C471, SETTINGS_ERROR_RGB = 0xEC7063,
    SETTINGS_CHART_GRID_RGB = 0x24364A, SETTINGS_CHART_CHARGE_RGB = 0x58D68D,
    SETTINGS_CHART_DISCHARGE_RGB = 0x5DADE2, SETTINGS_CHART_HANDOFF_RGB = 0xC39BD3,
};

static uint32_t settings_report_rgb(enum theme_role role)
{
    switch (role) {
    case THEME_DIM: return DIM;
    case THEME_SUCCESS: return theme_rgb(role, SETTINGS_SUCCESS_RGB);
    case THEME_WARNING: return theme_rgb(role, SETTINGS_WARNING_RGB);
    case THEME_ERROR: return theme_rgb(role, SETTINGS_ERROR_RGB);
    case THEME_ACCENT_TEXT: return theme_ansi(13, SETTINGS_CHART_HANDOFF_RGB);
    default: return FG;
    }
}

static struct bat_device power_devs[BAT_MAX_DEVICES];
static struct power_supply_ac power_ac;
static int npower_devs, power_loaded, power_handoff_loaded, power_charge_known, power_full_pending;
static double power_loaded_at = -100.0;
static char power_last_handoff[128];
static struct bat_charge_status power_charge;
static int bat_model_job;
static char bat_model_what[16];
int rc_bat_start = -1, rc_bat_end = -1;

static int power_thresh_bat_index(void)
{
    int software = -1;
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral || b->is_offline_pack) continue;
        if (b->has_start_thresh || b->has_end_thresh) return i;
        if (software < 0 && bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) software = i;
    }
    return software;
}

static void power_refresh_charge_status(void)
{
    power_charge_known = bat_read_charge_status(&power_charge) == 0;
    if ((power_charge_known && power_charge.full_until == rc_bat_full_until) ||
        power_ac.system != POWER_AC_ONLINE || rc_bat_full_until <= bat_now_ts()) power_full_pending = 0;
}

static int power_charge_slot_for(const struct bat_device *b)
{
    if (!power_charge_known) return -1;
    for (int i = 0; i < power_charge.nslots; i++)
        if (!strcmp(power_charge.slots[i].slot, b->name) && !strcmp(power_charge.slots[i].pack_id, b->pack_id))
            return i;
    return -1;
}

static void power_refresh_devices(void)
{
    npower_devs = bat_scan(power_devs, BAT_MAX_DEVICES, &power_ac);
    power_refresh_charge_status();
    power_loaded = 1;
    power_loaded_at = base_monotonic();
    power_handoff_loaded = 0;
    power_last_handoff[0] = '\0';
    entries_dirty = full_redraw = 1;
}

static int power_charge_watch_open(void)
{
    const struct base_watch_spec spec = { bat_history_dir(), IN_MOVED_TO | IN_DELETE };
    return base_inotify_open(&spec, 1, NULL);
}

static int power_charge_watch_changed(int fd)
{
    return base_inotify_name_changed(fd, "charge-status");
}

static int power_thresh_count(void)
{
    if (!power_loaded) power_refresh_devices();
    int bi = power_thresh_bat_index();
    if (bi < 0) return 0;
    const struct bat_device *b = &power_devs[bi];
    int count = !!b->has_start_thresh + !!b->has_end_thresh;
    return count ? count : 2;
}

static int power_thresh_is_end(const struct bat_device *b, int which)
{
    return !b || which == 1 || (b->has_end_thresh && !b->has_start_thresh);
}

static int power_can_manage_charge(void)
{
    const struct bat_device *pack = NULL;
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral || b->is_offline_pack) continue;
        if (pack) return 0;
        pack = b;
    }
    /* The daemon's own policy (battery-history.h), so both sides agree. */
    return pack && bat_charge_support(pack) == NULL;
}

static const char *power_full_unavailable(void)
{
    if (!power_can_manage_charge()) return _("Charging control unsupported");
    if (power_ac.system != POWER_AC_ONLINE) return _("Plug in AC power first");
    return NULL;
}

static int power_charge_has_state(const char *s1, const char *s2)
{
    for (int i = 0; power_charge_known && i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral || b->is_offline_pack) continue;
        int si = power_charge_slot_for(b);
        if (si >= 0 && (!strcmp(power_charge.slots[si].state, s1) ||
                        (s2 && !strcmp(power_charge.slots[si].state, s2)))) return 1;
    }
    return 0;
}

/* A full-charge override is running: its end is ahead and a battery reports it. */
static int power_full_active(void)
{
    return power_charge_known && power_charge.full_until > bat_now_ts() && power_charge_has_state("full", NULL);
}

/* Format local time, with a date when the interval spans multiple days. */
static size_t power_fmt_ts(int64_t ts, int with_date, char *out, size_t size)
{
    time_t tt = (time_t)ts;
    struct tm tmv;
    out[0] = '\0';
    return (int64_t)tt == ts && localtime_r(&tt, &tmv) ?
        strftime(out, size, with_date ? "%m-%d %H:%M" : "%H:%M", &tmv) : 0;
}

static void power_charge_notes(void)
{
    static const struct base_label state_tbl[] = {
        { "manual", N_("Manual charging") }, { "on-battery", N_("Running on battery") },
        { "learning", N_("Learning usage") }, { "hold", N_("Holding charge") },
        { "top-up", N_("Topping up before unplugging") }, { "full", N_("Full charge override active") },
        { "model-missing", N_("Model not downloaded") }, { "model-invalid", N_("Model verification failed") },
        { "inactive", N_("Adaptive standby") }, { "unsupported", N_("Charging control unsupported") },
        { "error", N_("Could not apply charging limits") },
    };
    int any_sw = 0, nslots = 0;
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral || b->is_offline_pack) continue;
        if (bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) any_sw = 1;
        int si = power_charge_slot_for(b);
        if (si < 0) continue;
        nslots++;
        const struct bat_charge_slot_status *s = &power_charge.slots[si];
        const char *state = _(base_label_lookup(state_tbl, sizeof state_tbl / sizeof *state_tbl, s->state, N_("Charging status unavailable")));
        char line[128];
        if (s->actual_end > 0 && s->requested_end > 0 && s->actual_end != s->requested_end)
            snprintf(line, sizeof line, _("%s: %s (limit %d%%, requested %d%%)"), b->name, state,
                     s->actual_end, s->requested_end);
        else if (s->actual_end > 0)
            snprintf(line, sizeof line, _("%s: %s (limit %d%%)"), b->name, state, s->actual_end);
        else
            snprintf(line, sizeof line, "%s: %s", b->name, state);
        add_entry(E_NOTE, line);
        if (!strcmp(s->state, "model-missing") || !strcmp(s->state, "model-invalid")) {
            /* TRANSLATORS: r is the r key; keep it. */
            add_entry(E_NOTE, _("Press r on Adaptive Charging to download the model."));
        }
        int64_t now = bat_now_ts();
        if (rc_bat_adaptive && power_charge.adaptive && !power_full_pending &&
            power_ac.system == POWER_AC_ONLINE && !strcmp(s->state, "hold") &&
            power_can_manage_charge() && now > 0 && s->release_ts > now && s->release_ts - now <= 24 * 60 * 60) {
            char when[24];
            if (power_fmt_ts(s->release_ts, 1, when, sizeof when)) {
                snprintf(line, sizeof line, _("Expected to resume charging to full at %s"), when);
                add_entry(E_NOTE, line);
            }
        }
    }
    if (!nslots && power_can_manage_charge()) add_entry(E_NOTE, _("Charging status unavailable"));
    if (any_sw) add_entry(E_NOTE, _("Software limit: applies while running; charging resumes in sleep or off."));
}

static int power_charge_managed(void)
{
    int64_t now = bat_now_ts();
    return rc_bat_adaptive || (power_charge_known && (power_charge.adaptive || power_charge.full_until > 0)) ||
           (rc_bat_full_until > now && rc_bat_full_until - now <= BAT_CHARGE_FULL_SECONDS &&
            (!power_charge_known || power_full_pending));
}

static const char *power_state_label(const char *status)
{
    static const struct base_label tbl[] = {
        { "Charging", N_("Charging") }, { "Discharging", N_("Discharging") }, { "Full", N_("Full") },
        { "Not charging", N_("Not charging") }, { "Idle", N_("Idle") }, { "Removed", N_("Removed (spare)") },
    };
    const char *label = base_label_lookup(tbl, sizeof tbl / sizeof *tbl, status, NULL);
    return label ? _(label) : status && *status ? status : _("Unknown");
}

static void power_format_handoff(const struct bat_handoff_event *ev, char *out, size_t size)
{
    char tstr[24];
    power_fmt_ts(ev->ts, 1, tstr, sizeof tstr);
    if (!strcmp(ev->kind, "SWAP"))
        snprintf(out, size, _("%s %s swapped: %.24s (%d%%) -> %.24s (%d%%)"),
                 tstr, ev->slot, ev->pack_a, (ev->dpct_a + 5) / 10, ev->pack_b, (ev->dpct_b + 5) / 10);
    else if (!strcmp(ev->kind, "DISCHARGE"))
        snprintf(out, size, _("%s discharge handoff %s (%d%% -> %d%%)"),
                 tstr, ev->slot, (ev->dpct_a + 5) / 10, (ev->dpct_b + 5) / 10);
    else if (!strcmp(ev->kind, "REMOVE") || !strcmp(ev->kind, "INSERT")) {
        int remove = !strcmp(ev->kind, "REMOVE");
        snprintf(out, size, remove ? _("%s %s removed: %.28s (%d%%)") : _("%s %s inserted: %.28s (%d%%)"),
                 tstr, ev->slot, remove ? ev->pack_a : ev->pack_b, ((remove ? ev->dpct_a : ev->dpct_b) + 5) / 10);
    } else snprintf(out, size, "%s %s %s", tstr, ev->kind, ev->slot);
}

static void power_summary_text(char *out, size_t size)
{
    if (!power_loaded) power_refresh_devices();
    int live_cnt = 0, spare_cnt = 0;
    const struct bat_device *first = NULL;
    for (int i = 0; i < npower_devs; i++) {
        if (power_devs[i].is_peripheral) continue;
        if (power_devs[i].is_offline_pack) spare_cnt++;
        else { if (!first) first = &power_devs[i]; live_cnt++; }
    }
    if (!first) {
        if (spare_cnt > 0)
            snprintf(out, size, _("AC power (%d removed pack on record)   (Enter: curves & health)"), spare_cnt);
        else
            snprintf(out, size, _("%s   (Enter: power & battery details)"),
                     power_ac.online ? _("AC power, no battery detected") : _("No battery detected"));
        return;
    }
    char hbuf[40] = "", pbuf[32] = "", sbuf[32] = "";
    if (first->health_pct > 0) snprintf(hbuf, sizeof hbuf, _(", health %.1f%%"), first->health_pct);
    if (first->power_w >= 0.05) snprintf(pbuf, sizeof pbuf, " %.1f W", first->power_w);
    if (spare_cnt > 0) snprintf(sbuf, sizeof sbuf, _(" +%d spare"), spare_cnt);
    if (live_cnt > 1)
        snprintf(out, size, _("%d batteries%s (%s %d%%, %s%s%s)   (Enter: curves & health)"),
                 live_cnt, sbuf, first->name, first->capacity_pct, power_state_label(first->status), pbuf, hbuf);
    else
        snprintf(out, size, _("%s%s %d%%, %s%s%s   (Enter: curves & health)"),
                 first->name, sbuf, first->capacity_pct, power_state_label(first->status), pbuf, hbuf);
}

static void add_power_category_notes(void)
{
    if (!power_loaded) power_refresh_devices();
    char line[128];
    int any = 0;
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral) continue;
        any = 1;
        char model[64] = "";
        if (b->vendor[0] && b->model[0]) snprintf(model, sizeof model, "%.20s %.24s", b->vendor, b->model);
        else snprintf(model, sizeof model, "%.40s", b->model[0] ? b->model : b->vendor[0] ? b->vendor :
                      b->technology[0] ? b->technology : _("Battery"));

        const char *where = b->is_offline_pack ? _("Spare (removed)") : b->name;
        if (b->health_pct > 0 && b->energy_full_wh > 0 && b->energy_design_wh > 0) {
            if (b->cycles > 0)
                snprintf(line, sizeof line, _("%s [%s]: health %.1f%% (%.1f / %.1f Wh), %d cycles"),
                         where, model, b->health_pct, b->energy_full_wh, b->energy_design_wh, b->cycles);
            else
                snprintf(line, sizeof line, _("%s [%s]: health %.1f%% (%.1f / %.1f Wh)"),
                         where, model, b->health_pct, b->energy_full_wh, b->energy_design_wh);
        } else {
            snprintf(line, sizeof line, _("%s [%s]: %d%%, %s"), where, model, b->capacity_pct,
                     power_state_label(b->status));
        }
        add_entry(E_NOTE, line);
    }
    if (!power_handoff_loaded) {
        power_handoff_loaded = 1;
        struct bat_handoff_event evs[4];
        int nev = bat_load_handoffs(0, evs, 4);
        if (nev > 0) {
            char htxt[256];
            power_format_handoff(&evs[nev - 1], htxt, sizeof htxt);
            snprintf(power_last_handoff, sizeof power_last_handoff, _("Last handoff: %.104s"), htxt);
        }
    }
    if (power_last_handoff[0]) add_entry(E_NOTE, power_last_handoff);
    if (!any) add_entry(E_NOTE, power_ac.online ?
        _("Running on AC adapter; no system battery is reported in /sys/class/power_supply.") :
        _("No system battery is reported in /sys/class/power_supply."));
}

static int power_notify_charge(const char *success)
{
    int ok = kill(1, SIGHUP) == 0;
    if (!ok || success) set_notice(ok ? success : _("Saved, but could not notify the battery service."));
    return ok;
}

#ifndef LOCACHY_BATTERY_MODEL
#define LOCACHY_BATTERY_MODEL "/usr/local/bin/locachy-battery-model"
#endif

enum power_model_state { MODEL_UNKNOWN, MODEL_MISSING, MODEL_RESIDUAL, MODEL_READY };

/* Only the helper checks the artifacts and verifies their hashes. */
static enum power_model_state power_model_status(void)
{
    if (access(LOCACHY_BATTERY_MODEL, X_OK) != 0) return MODEL_UNKNOWN;
    char buf[4096] = "";
    char *const argv[] = { LOCACHY_BATTERY_MODEL, "status", "--json", NULL };
    if (run_command_status(argv, buf, sizeof buf, 5000) != 0 || !buf[0]) return MODEL_UNKNOWN;
    struct json_object *root = jobj_parse_object(buf);
    const char *state = jobj_str(root, "state", "");
    enum power_model_state status = !strcmp(state, "ready") ? MODEL_READY :
                                    !strcmp(state, "missing") ? MODEL_MISSING :
                                    !strcmp(state, "invalid") || !strcmp(state, "incomplete") ? MODEL_RESIDUAL : MODEL_UNKNOWN;
    if (root) json_object_put(root);
    return status;
}

static inline void bat_model_check(void) { poll_settings_jobs(&bat_model_job); }

static void bat_model_done(const struct jobs_row *r, const char *log, int st)
{
    (void)r; (void)log; (void)st;
    bat_model_what[0] = '\0';
    repeat_reset();
}

static void power_model_job(int remove)
{
    if (!remove) {
        power_refresh_devices();
        if (!power_can_manage_charge()) { set_notice(_("Charging control unsupported")); return; }
        if (!rc_bat_adaptive) { set_notice(_("Turn Adaptive Charging on first to download the model.")); return; }
    }
    if (job_waiting(&bat_model_job)) return;
    enum power_model_state status = power_model_status();
    if (remove && status == MODEL_MISSING) {
        /* Preserve removal of metadata-only residue without treating metadata as a model artifact. */
        char mpath[640];
        struct stat st;
        if (!(bat_path(mpath, sizeof mpath, "%s/model/manifest.installed.json", bat_history_dir()) == 0 && lstat(mpath, &st) == 0)) {
            repeat_reset();
            set_notice(_("Adaptive charging model is not installed."));
            return;
        }
    }
    if (remove && !repeat_confirm(REP_BAT_MODEL_REMOVE, "bat-model", NULL, status == MODEL_UNKNOWN ?
                                 _("Model status unknown. Delete again to attempt removal.") :
                                 _("Delete again: remove the downloaded adaptive charging model."))) return;
    if (!remove && status == MODEL_READY && !power_charge_has_state("model-missing", "model-invalid")) {
        set_notice(_("Adaptive charging model is already installed."));
        return;
    }
    if (submit_job(remove ? "battery-model-remove" : "battery-model-fetch", NULL, &bat_model_job,
                   remove ? _("Could not remove adaptive charging model: %s") : status == MODEL_UNKNOWN ?
                   _("Model status unknown. Could not start model download: %s") :
                   _("Could not start model download: %s"), NULL) < 0) return;
    set_notice(remove ? _("Removing adaptive charging model in background.") : status == MODEL_UNKNOWN ?
               _("Model status unknown. Downloading adaptive charging model in background.") :
               _("Downloading adaptive charging model in background."));
}

static void power_model_fetch_row(void) { power_model_job(0); }
static void power_model_remove_row(void) { power_model_job(1); }

static void adjust_adaptive_charging(void)
{
    power_refresh_devices();
    if (!rc_bat_adaptive && !power_can_manage_charge()) { set_notice(_("Charging control unsupported")); return; }
    int next = !rc_bat_adaptive;
    if (rc_save_notice("battery_charge_adaptive", next ? "1" : "0") < 0) return;
    rc_bat_adaptive = next;
    int reloaded = power_notify_charge(NULL);
    enum power_model_state status = next ? power_model_status() : MODEL_READY;
    if (status != MODEL_READY) {
        if (!(bat_model_job && strcmp(bat_model_what, "fetch") == 0) &&
            submit_job("battery-model-fetch", NULL, &bat_model_job, status == MODEL_UNKNOWN ?
                       _("Adaptive charging enabled; model status unknown; model download unavailable: %s") :
                       _("Adaptive charging enabled; model download unavailable: %s"), NULL) < 0) return;
        set_notice(status == MODEL_UNKNOWN ?
            _("Adaptive charging enabled; model status unknown; downloading model in background.") :
            _("Adaptive charging enabled; downloading model in background."));
        return;
    }
    if (reloaded) set_notice(_("Adaptive charging setting saved."));
}

static void charge_to_full_now(void)
{
    power_refresh_devices();
    const char *why = power_full_unavailable();
    if (why) { set_notice(why); return; }
    if (power_full_active()) { set_notice(_("Full charge override active")); return; }
    int64_t until = bat_now_ts() + BAT_CHARGE_FULL_SECONDS;
    char val[32];
    snprintf(val, sizeof val, "%lld", (long long)until);
    if (rc_save_notice("battery_charge_full_until", val) < 0) return;
    rc_bat_full_until = until;
    power_full_pending = 1;
    power_notify_charge(_("Full charge requested until unplugged or for up to 24 hours."));
}

static void adjust_power_threshold(int which, int dir)
{
    if (!power_loaded) power_refresh_devices();
    power_refresh_charge_status();
    if (power_charge_managed())
        { set_notice(_("Manual thresholds are saved but not applied while charging is managed.")); return; }
    int bi = power_thresh_bat_index();
    if (bi < 0) return;
    const struct bat_device *b = &power_devs[bi];
    int is_sw = bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR, is_end = power_thresh_is_end(b, which);
    int end = rc_bat_end >= 0 ? rc_bat_end : (is_sw ? 100 : b->end_thresh);
    int start = rc_bat_start >= 0 ? rc_bat_start : (is_sw ? bat_default_start(end) : b->start_thresh);
    int current = is_end ? end : start;
    int lo = is_end ? (is_sw && rc_bat_start < 0 ? 20 : ((is_sw || b->has_start_thresh) && start + 5 > 20 ? start + 5 : 20)) : 0;
    int hi = is_end ? 100 : ((is_sw || b->has_end_thresh) ? end - 5 : 95);
    if (lo > hi) return;
    int next = base_clamp(current + dir * 5, lo, hi);
    if (next == current || rc_save_int(is_end ? "battery_charge_end" : "battery_charge_start", next) < 0) return;
    *(is_end ? &rc_bat_end : &rc_bat_start) = next;
    power_notify_charge(_("Waiting for battery service"));
}

/* --- Interactive Energy & Battery Curves Subpage --- */

enum { PSPAN_12H = 2 };
static const struct { int secs; const char *button, *title; } power_spans[] = {
    { 3600, N_("1h"), N_("Last hour") }, { 2 * 3600, N_("2h"), N_("Last 2 hours") },
    { 12 * 3600, N_("12h"), N_("Last 12 hours") }, { 24 * 3600, N_("24h"), N_("Last 24 hours") },
    { 48 * 3600, N_("48h"), N_("Last 48 hours") }, { 7 * 86400, N_("7d"), N_("Last 7 days") },
};
enum { NPSPANS = sizeof power_spans / sizeof *power_spans };

enum { PHIT_DEV = 1000, PHIT_MODE = 1100, PHIT_SPAN = 1200, PHIT_REFRESH = 1300, PHIT_COPY, PHIT_GRAPH };

static struct bat_sample power_samples[BAT_MAX_SAMPLES];
static struct bat_handoff_event power_handoffs[BAT_MAX_EVENTS];
static int npower_samples, npower_handoffs, power_sel_dev, power_mode; /* 0: Charge %, 1: Power (W) */
static int power_span = PSPAN_12H, power_cursor = -1, power_detail_scroll, power_detail_max, power_plot_x;
static int64_t power_now_override;

/* Return the next column, or x unchanged when the pill will not fit. */
static int power_pill(int x, int row, int limit, const char *label, int hit_id, int selected, uint32_t fg)
{
    int w = ui_cells(label);
    if (x + w >= limit) return x;
    uint32_t bg = selected ? ACCENT : SIDE_BG;
    screen_text(x, row, label, selected ? ON_ACCENT : fg, bg);
    ui_hit(x, row, w, 1, hit_id);
    return x + w + 1;
}

enum power_reload { POWER_NO_RELOAD, POWER_HISTORY_ONLY, POWER_RESCAN, POWER_REFRESH };

static void power_load_selected_history(enum power_reload reload)
{
    if (reload == POWER_NO_RELOAD) return;
    if (reload >= POWER_RESCAN) power_refresh_devices();
    if (reload == POWER_REFRESH) set_notice(_("Battery readings refreshed."));
    int64_t now = power_now_override > 0 ? power_now_override : (int64_t)time(NULL);
    int64_t since = now - power_spans[power_span].secs;
    npower_samples = 0;
    npower_handoffs = bat_load_handoffs(since, power_handoffs, BAT_MAX_EVENTS);
    if (!npower_devs) return;
    power_sel_dev = base_clamp(power_sel_dev, 0, npower_devs - 1);
    const struct bat_device *b = &power_devs[power_sel_dev];
    if (b->is_peripheral) return;
    npower_samples = bat_load_history(b->pack_id, b->is_offline_pack ? NULL : b->name,
                                      since, power_samples, BAT_MAX_SAMPLES - 1);
    /* Add or replace the last sample only for a currently inserted pack. */
    if (!b->is_offline_pack && now >= 946684800LL && npower_samples < BAT_MAX_SAMPLES) {
        int last = npower_samples - 1;
        if (last < 0 || now >= power_samples[last].ts) {
            if (last < 0 || now != power_samples[last].ts) last = npower_samples++;
            bat_sample_from_device(b, power_ac.online, now, &power_samples[last]);
        }
    }
}

struct settings_plot {
    int pixel, x, y, w, h, cw;   /* plot rectangle in the drawing backend's units */
};

struct settings_plot_point {
    double level;              /* normalized y, 0 at bottom, 1 at top */
    uint32_t line, fill;       /* fill == 0: no fill */
    int gap;                   /* dashed line and '.' for an interpolated gap */
};

/* Sample left to right, joining consecutive pixel points and marking text cells. */
static struct settings_plot settings_draw_plot(struct ui_rect area, int min_px_height, int text_steps,
        int cursor, uint32_t cursor_col, int grid, uint32_t grid_col, uint32_t bg,
        int (*sample)(int, int, int, struct settings_plot_point *, const void *), const void *arg)
{
    int cw = 0, ch = 0, top = 0;
    screen_cells(&cw, &ch, &top);
    struct settings_plot p = { 0, area.col, area.row, area.cols, area.rows, cw };
    if (cw > 0 && ch > 0) {
        p = (struct settings_plot){ 1, area.col * cw, top + area.row * ch + 2,
                                   area.cols * cw, area.rows * ch - 4, cw };
        if (p.h < min_px_height) p.h = min_px_height;
        for (int i = 0; i <= (grid ? 4 : 0); i++) {
            screen_fill_px(p.x, p.y + (grid ? i * (p.h - 1) / 4 : p.h / 2), p.w, 1, grid_col);
            if (grid) screen_fill_px(p.x + i * (p.w - 1) / 4, p.y, 1, p.h, grid_col);
        }
    }
    int bottom = p.y + p.h - 1, prev = -1;
    for (int dx = 0; dx < (p.pixel ? p.w : text_steps); dx++) {
        struct settings_plot_point pt;
        int y = -1;
        if (sample(dx, p.w, p.pixel, &pt, arg)) {
            double level = !(pt.level >= 0.0) ? 0.0 : pt.level > 1.0 ? 1.0 : pt.level;
            y = bottom - (int)(level * (p.h - 1) + 0.5);
            if (p.pixel) {
                int a = prev < 0 ? y : prev;
                if (pt.fill && y < bottom) screen_fill_px(p.x + dx, y + 1, 1, bottom - y, pt.fill);
                if (!pt.gap || (dx / 5) % 2 == 0) {
                    int lo = a < y ? a : y, hi = a > y ? a : y;
                    screen_fill_px(p.x + dx, lo, 1, hi - lo + 1, pt.line);
                }
                if (pt.fill && y > p.y) screen_fill_px(p.x + dx, y - 1, 1, 1, pt.line);
            } else screen_text(p.x + dx, y, pt.gap ? "." : "*", pt.line, bg);
        }
        if (!p.pixel && dx == cursor)
            for (int r = p.y; r <= bottom; r++) if (r != y) screen_text(p.x + dx, r, "|", cursor_col, bg);
        prev = y;
    }
    return p;
}

/* Query sample at timestamp q_ts:
 *   *gap_kind = 0: active inserted interval
 *   *gap_kind = 1: system sleep / off gap while pack stayed inserted
 *   *gap_kind = 2: pack was physically removed from slot ('R') */
static int power_query_at(int64_t q_ts, int64_t gap_sec, struct bat_sample *out, int *gap_kind)
{
    *gap_kind = 0;
    if (npower_samples <= 0 || q_ts < power_samples[0].ts - 90) return 0;
    int last = npower_samples - 1;
    if (q_ts <= power_samples[0].ts || q_ts >= power_samples[last].ts) {
        int edge = q_ts <= power_samples[0].ts ? 0 : last;
        if (power_samples[edge].state != 'R' && q_ts - power_samples[edge].ts > 120) return 0;
        *out = power_samples[edge];
        if (out->state == 'R') *gap_kind = 2;
        return 1;
    }
    int lo = 0, hi = last;
    while (lo + 1 < hi) {
        int mid = (lo + hi) / 2;
        if (power_samples[mid].ts <= q_ts) lo = mid;
        else hi = mid;
    }
    const struct bat_sample *a = &power_samples[lo], *b = &power_samples[hi];
    if (a->state == 'R') { *out = *a; out->ts = q_ts; *gap_kind = 2; return 1; }
    int64_t dt = b->ts - a->ts;
    double t = dt > 0 ? (double)(q_ts - a->ts) / (double)dt : 0.0;
    *out = t < 0.5 ? *a : *b;
    if (out->state == 'R') out->state = a->state;
    out->ts = q_ts;
    out->decipct = (int)(a->decipct + (b->decipct - a->decipct) * t + 0.5);
    out->power_mw = (int)(a->power_mw + (b->power_mw - a->power_mw) * t + 0.5);
    out->voltage_mv = (int)(a->voltage_mv + (b->voltage_mv - a->voltage_mv) * t + 0.5);
    if (dt > gap_sec) *gap_kind = 1;
    return 1;
}

enum { PLOT_DISCHARGE, PLOT_CHARGE, PLOT_LOW, PLOT_IDLE, PLOT_GAP, PLOT_STYLES };
struct power_plot_data {
    int64_t start, span, gap;
    double max;
    uint32_t line[PLOT_STYLES], fill[PLOT_STYLES];
};

static int power_plot_sample(int dx, int width, int pixel, struct settings_plot_point *pt, const void *arg)
{
    const struct power_plot_data *d = arg;
    int64_t ts = d->start + (int64_t)((double)dx / (width > 1 ? width - 1 : 1) * d->span);
    struct bat_sample cs;
    int gap;
    if (!power_query_at(ts, d->gap, &cs, &gap) || gap == 2) return 0;
    double level = (power_mode ? cs.power_mw / 1000.0 : cs.decipct / 10.0) / d->max;
    int style = gap ? PLOT_GAP : cs.state == 'C' ? PLOT_CHARGE : cs.state == 'F' || cs.state == 'N' ? PLOT_IDLE :
                cs.decipct <= 200 ? PLOT_LOW : PLOT_DISCHARGE;
    int line_style = !pixel && (style == PLOT_LOW || style == PLOT_IDLE) ? PLOT_DISCHARGE : style;
    *pt = (struct settings_plot_point){ level, d->line[line_style], d->fill[style], gap };
    return 1;
}

static void power_draw_controls(int cols)
{
    int x = 2;
    if (!npower_devs) screen_text(x, 2, _("No battery detected"), DIM, BG);
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        char tab[96];
        if (b->is_peripheral)
            snprintf(tab, sizeof tab, " %.18s (%s) %d%% ", b->model[0] ? b->model : b->name, _("Device"), b->capacity_pct);
        else if (b->is_offline_pack)
            snprintf(tab, sizeof tab, " %s: %.16s %d%% ", _("Spare"), b->model[0] ? b->model : b->pack_id, b->capacity_pct);
        else if (b->model[0])
            snprintf(tab, sizeof tab, " %s (%.14s) %d%% ", b->name, b->model, b->capacity_pct);
        else snprintf(tab, sizeof tab, " %s %d%% ", b->name, b->capacity_pct);
        int nx = power_pill(x, 2, cols - 20, tab, PHIT_DEV + i, i == power_sel_dev,
                            settings_report_rgb(b->is_offline_pack ? THEME_WARNING : THEME_FG));
        if (nx == x) break;
        x = nx;
    }
    char ac_tag[64];
    if (power_ac.online && power_ac.voltage_v > 0) snprintf(ac_tag, sizeof ac_tag, _("AC: On (%.1f V)"), power_ac.voltage_v);
    else snprintf(ac_tag, sizeof ac_tag, "%s", power_ac.online ? _("AC: Online") : _("AC: Offline"));
    int acw = ui_cells(ac_tag);
    if (cols - 2 - acw > x)
        screen_text(cols - 2 - acw, 2, ac_tag, settings_report_rgb(power_ac.online ? THEME_SUCCESS : THEME_DIM), BG);

    x = 2;
    const char *modes[] = { _(" Charge (%) "), _(" Power (W) ") };
    for (int m = 0; m < 2; m++)
        x = power_pill(x, 3, cols - 2, modes[m], PHIT_MODE + m, power_mode == m, FG);
    x += 2;
    screen_text(x, 3, _("Span:"), DIM, BG);
    x += ui_cells(_("Span:")) + 1;
    for (int s = 0; s < NPSPANS; s++) {
        char btn[24];
        snprintf(btn, sizeof btn, " %s ", _(power_spans[s].button));
        int nx = power_pill(x, 3, cols - 2, btn, PHIT_SPAN + s, power_span == s, FG);
        if (nx == x) break;
        x = nx;
    }
    int nx = power_pill(x + 1, 3, cols - 3, _(" Refresh "), PHIT_REFRESH, 0, FG);
    power_pill(nx == x + 1 ? x : nx, 3, cols - 2, _(" Copy "), PHIT_COPY, 0, FG);
}

static void power_draw_chart(int cols, int graph_top, int graph_rows, const struct bat_device *sel_bat)
{
    int card_x = 2, card_w = cols - 4, plot_x = card_x + 8, plot_w = card_w - 10;
    int plot_y = graph_top + 1, plot_h = graph_rows - 2 < 3 ? 3 : graph_rows - 2;
    power_plot_x = plot_x;
    uint32_t card = SURFACE;
    screen_fill(card_x, graph_top, card_w, graph_rows, card);
    ui_hit(plot_x, plot_y, plot_w, plot_h, PHIT_GRAPH);

    double max_y = power_mode == 0 ? 100.0 : 15.0, sum_w = 0.0, peak_w = 0.0;
    int cnt_w = 0;
    for (int i = 0; i < npower_samples; i++) {
        if (power_samples[i].state == 'R') continue;
        double w = (double)power_samples[i].power_mw / 1000.0;
        if (w > peak_w) peak_w = w;
        sum_w += w;
        cnt_w++;
    }
    if (power_mode == 1 && peak_w > 12.0) max_y = ((int)(peak_w / 10.0) + 1) * 10.0;

    int64_t end_ts = (power_now_override > 0 ? power_now_override : (int64_t)time(NULL)), span_sec = power_spans[power_span].secs, start_ts = end_ts - span_sec;
    int64_t gap_sec = span_sec / 24 < 300 ? 300 : span_sec / 24;
    if (power_cursor >= plot_w) power_cursor = plot_w - 1;
    const struct bat_handoff_event *events[BAT_MAX_EVENTS];
    int nevents = 0;
    if (sel_bat && !sel_bat->is_peripheral)
        for (int i = 0; i < npower_handoffs; i++) {
            const struct bat_handoff_event *e = &power_handoffs[i];
            if (!strcmp(e->pack_a, sel_bat->pack_id) || !strcmp(e->pack_b, sel_bat->pack_id) ||
                (!sel_bat->is_offline_pack && !strncmp(e->slot, sel_bat->name, strlen(sel_bat->name))))
                events[nevents++] = e;
        }

    char hdr[200];
    if (!sel_bat) base_copy_z(hdr, sizeof hdr, _("No battery available"));
    else if (sel_bat->is_peripheral)
        snprintf(hdr, sizeof hdr, _("%s — Peripheral device (live battery level: %d%%, history not recorded)"),
                 sel_bat->model[0] ? sel_bat->model : sel_bat->name, sel_bat->capacity_pct);
    else if (power_cursor >= 0 && npower_samples > 0) {
        int64_t q_ts = start_ts + (int64_t)((double)power_cursor / (double)(plot_w > 1 ? plot_w - 1 : 1) * (double)span_sec);
        int64_t tol = span_sec / (plot_w > 1 ? plot_w : 1) + 60;
        const struct bat_handoff_event *near_ev = NULL;
        for (int i = 0; i < nevents; i++)
            if (llabs(events[i]->ts - q_ts) <= tol) near_ev = events[i];
        if (near_ev) {
            char htxt[256];
            power_format_handoff(near_ev, htxt, sizeof htxt);
            snprintf(hdr, sizeof hdr, _("Handoff %.160s"), htxt);
        } else {
            struct bat_sample cs;
            int gap_kind = 0;
            char tstr[32];
            power_fmt_ts(q_ts, span_sec > 86400, tstr, sizeof tstr);
            if (!power_query_at(q_ts, gap_sec, &cs, &gap_kind))
                snprintf(hdr, sizeof hdr, _("Cursor %s: no data recorded at this time"), tstr);
            else if (gap_kind == 2)
                snprintf(hdr, sizeof hdr, _("Cursor %s: [%s — last %d.%d%%]"),
                         tstr, _("Removed from slot"), cs.decipct / 10, cs.decipct % 10);
            else {
                const char *st = cs.state == 'C' ? _("Charging") : cs.state == 'D' ? _("Discharging") :
                    cs.state == 'F' ? _("Full") : cs.state == 'N' ? _("Not charging") :
                    cs.state == 'R' ? _("Removed from slot") : _("Unknown");
                snprintf(hdr, sizeof hdr, _("Cursor %s: %d.%d%%  %.2f W  %.2f V  [%s%s]"),
                         tstr, cs.decipct / 10, cs.decipct % 10, (double)cs.power_mw / 1000.0,
                         (double)cs.voltage_mv / 1000.0, st, gap_kind == 1 ? _(" — sleep/off gap") : "");
            }
        }
    } else snprintf(hdr, sizeof hdr, cnt_w ? _("%s — %s [%s] (%d pts, avg %.1f W, peak %.1f W)") : _("%s — %s [%s]"),
                    power_mode ? _("Energy Consumption") : _("Charge Percentage"),
                    _(power_spans[power_span].title), sel_bat->pack_id, cnt_w, cnt_w ? sum_w / cnt_w : 0, peak_w);
    ui_draw_fit(card_x + 2, graph_top, hdr, card_w - 3, 0, ACCENT_TEXT, card);

    for (int tick = 0; tick <= 2; tick++) {
        char ylab[16];
        snprintf(ylab, sizeof ylab, power_mode == 0 ? "%3.0f%%" : "%4.0fW", max_y * (1.0 - tick * 0.5));
        screen_text(card_x + 1, plot_y + (tick * (plot_h - 1)) / 2, ylab, DIM, card);
    }

    if (sel_bat && !sel_bat->is_peripheral && npower_samples > 0) {
        struct power_plot_data data = { start_ts, span_sec, gap_sec, max_y,
            .line = { theme_rgb(THEME_ACCENT_TEXT, SETTINGS_CHART_DISCHARGE_RGB),
                      theme_rgb(THEME_SUCCESS, SETTINGS_CHART_CHARGE_RGB), theme_rgb(THEME_ERROR, SETTINGS_ERROR_RGB),
                      theme_rgb(THEME_FG, 0x85C1E9), theme_rgb(THEME_DIM, 0x5D6D7E) } };
        for (int i = 0; i < PLOT_GAP; i++) data.fill[i] = theme_mix(card, data.line[i], 34);
        uint32_t cursor = theme_rgb(THEME_WARNING, 0xF7DC6F), handoff = theme_ansi(13, SETTINGS_CHART_HANDOFF_RGB);
        struct settings_plot p = settings_draw_plot((struct ui_rect){ plot_x, plot_y, plot_w, plot_h },
            8, plot_w, power_cursor, cursor, 1, theme_rgb(THEME_BORDER, SETTINGS_CHART_GRID_RGB), card, power_plot_sample, &data);
        int bottom = p.y + p.h - 1;
        for (int i = 0; i < nevents; i++) {
            int64_t ts = events[i]->ts;
            if (ts < start_ts || ts > end_ts) continue;
            int x = p.x + (int)((double)(ts - start_ts) / span_sec * (p.w - 1) + 0.5);
            if (p.pixel)
                for (int y = p.y; y <= bottom; y += 4) screen_fill_px(x, y, 2, y + 2 <= bottom ? 2 : 1, handoff);
            else screen_text(x, p.y, "H", handoff, card);
        }
        if (p.pixel && power_cursor >= 0)
            screen_fill_px(p.x + power_cursor * p.cw + p.cw / 2, p.y, 1, p.h, cursor);
    }

    int axis_row = graph_top + graph_rows - 1;
    for (int t = 0; t <= 4; t++) {
        char xlbl[24];
        if (t == 4) base_copy_z(xlbl, sizeof xlbl, _("Now"));
        else power_fmt_ts(start_ts + (span_sec * t) / 4, span_sec > 86400, xlbl, sizeof xlbl);
        int lw = ui_cells(xlbl);
        int tx = plot_x + (t * (plot_w - 1)) / 4 - (t == 4 ? lw - 1 : (t == 0 ? 0 : lw / 2));
        if (tx < plot_x) tx = plot_x;
        if (tx + lw > card_x + card_w - 1) tx = card_x + card_w - 1 - lw;
        screen_text(tx, axis_row, xlbl, DIM, card);
    }
}

struct power_kv { const char *k; char v[160]; enum theme_role role; };
struct power_details { struct power_kv rows[18]; int split[2], n; };

static void power_kv_add(struct power_details *d, const char *k, int present, enum theme_role role, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
static void power_kv_add(struct power_details *d, const char *k, int present, enum theme_role role, const char *fmt, ...)
{
    if ((size_t)d->n >= sizeof d->rows / sizeof *d->rows) return;
    struct power_kv *e = &d->rows[d->n++];
    e->k = k; e->role = present ? role : THEME_DIM;
    if (!present) { base_copy_z(e->v, sizeof e->v, _("not reported")); return; }
    va_list ap; va_start(ap, fmt); vsnprintf(e->v, sizeof e->v, fmt, ap); va_end(ap);
}

static void power_build_details(struct power_details *d, const struct bat_device *b)
{
    char eta[48] = "";
    if (!b->is_offline_pack && b->power_w >= 0.2 && b->energy_now_wh >= 0) {
        double hours = -1.0;
        if (strcmp(b->status, "Discharging") == 0) hours = b->energy_now_wh / b->power_w;
        else if (strcmp(b->status, "Charging") == 0 && b->energy_full_wh > b->energy_now_wh) {
            double target_wh = b->energy_full_wh;
            int cap_pct = b->has_end_thresh && b->end_thresh > 0 && b->end_thresh < 100 ? b->end_thresh : -1;
            if (cap_pct < 0 && bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) {
                int si = power_charge_slot_for(b);
                if (si >= 0 && power_charge.slots[si].actual_end > 0 && power_charge.slots[si].actual_end < 100)
                    cap_pct = power_charge.slots[si].actual_end;
                else if (!power_charge_managed() && rc_bat_end >= 20 && rc_bat_end < 100) cap_pct = rc_bat_end;
            }
            if (cap_pct > 0 && cap_pct < 100) {
                double capped = b->energy_full_wh * (cap_pct / 100.0);
                if (capped > b->energy_now_wh) target_wh = capped;
            }
            hours = (target_wh - b->energy_now_wh) / b->power_w;
        }
        if (hours > 0.01 && hours < 99.0) {
            int mins = (int)(hours * 60.0 + 0.5);
            snprintf(eta, sizeof eta, _(" (%dh %02dm remaining)"), mins / 60, mins % 60);
        }
    }
    d->n = 0;

    if (b->is_offline_pack && b->last_seen_ts > 0) {
        char ls[24];
        power_fmt_ts(b->last_seen_ts, 1, ls, sizeof ls);
        power_kv_add(d, _("State"), 1, THEME_WARNING, _("Removed (last in %.24s at %.20s)"), b->name, ls);
    } else power_kv_add(d, _("State"), 1, THEME_FG, "%.40s%.40s", power_state_label(b->status), eta);
    power_kv_add(d, b->is_offline_pack ? _("Last charge") : _("Current charge"), 1, THEME_FG,
                 "%d.%d%%", b->capacity_decipct / 10, b->capacity_decipct % 10);
    power_kv_add(d, _("Health"), b->health_pct > 0,
                 b->health_pct >= 80.0 ? THEME_SUCCESS : b->health_pct >= 60.0 ? THEME_WARNING : THEME_ERROR,
                 "%.1f%%", b->health_pct);
    power_kv_add(d, _("Charge cycles"), b->cycles > 0, THEME_FG, "%d", b->cycles);
    power_kv_add(d, _("Vendor / Model"), 1, THEME_FG, "%.32s %.44s",
                 b->vendor[0] ? b->vendor : "—", b->model[0] ? b->model : "");
    power_kv_add(d, _("Serial / Type"), 1, THEME_FG, "%.44s (%.24s)",
                 b->serial[0] ? b->serial : "—", b->technology[0] ? b->technology : _("Li-ion"));

    d->split[0] = d->n;
    if (b->is_offline_pack) power_kv_add(d, _("Power rate"), 1, THEME_DIM, "%s", _("offline"));
    else power_kv_add(d, _("Power rate"), b->power_w >= 0, THEME_FG, "%.2f W", b->power_w);
    if (b->voltage_v > 0 && b->voltage_design_v > 0)
        power_kv_add(d, _("Voltage"), 1, THEME_FG, _("%.2f V (design %.2f V)"), b->voltage_v, b->voltage_design_v);
    else if (b->voltage_v > 0) power_kv_add(d, _("Voltage"), 1, THEME_FG, "%.2f V", b->voltage_v);
    else power_kv_add(d, _("Voltage"), b->voltage_design_v > 0, THEME_DIM, _("design %.2f V"), b->voltage_design_v);
    const double energy[] = { b->energy_now_wh, b->energy_full_wh, b->energy_design_wh };
    static const char *const energy_labels[] = { N_("Remaining energy"), N_("Last full charge"), N_("Design capacity") };
    for (size_t i = 0; i < sizeof energy / sizeof *energy; i++)
        power_kv_add(d, _(energy_labels[i]), energy[i] > 0 || (i == 0 && energy[i] == 0), THEME_FG, "%.2f Wh", energy[i]);

    d->split[1] = d->n;
    power_kv_add(d, _("Temperature"), b->temp_c > -100.0, b->temp_c >= 45.0 ? THEME_WARNING : THEME_FG, "%.1f °C", b->temp_c);
    if (power_ac.online && power_ac.voltage_v > 0 && power_ac.current_a > 0)
        power_kv_add(d, _("AC adapter"), 1, THEME_SUCCESS, _("Online (%.1f V, %.2f A)"), power_ac.voltage_v, power_ac.current_a);
    else power_kv_add(d, _("AC adapter"), 1, power_ac.online ? THEME_SUCCESS : THEME_FG, "%s", power_ac.online ? _("Online") : _("Offline"));
    if (b->has_start_thresh || b->has_end_thresh) {
        power_kv_add(d, _("Charge limits"), 1, THEME_FG, _("start %d%%, stop %d%%"),
                     b->start_thresh, b->has_end_thresh ? b->end_thresh : 100);
    } else if (bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) {
        int si = power_charge_slot_for(b);
        int eff_end = (si >= 0 && power_charge.slots[si].actual_end > 0)
                      ? power_charge.slots[si].actual_end : (rc_bat_end >= 20 ? rc_bat_end : 100);
        int eff_start = (rc_bat_start >= 0 && rc_bat_start < eff_end) ? rc_bat_start : bat_default_start(eff_end);
        const char *mode = b->charge_behaviour == BAT_BEHAV_INHIBIT ? _("inhibited") : _("auto");
        if (eff_end < 100) power_kv_add(d, _("Charge limits"), 1, THEME_FG, _("software %d%%–%d%% (%s, while running)"), eff_start, eff_end, mode);
        else power_kv_add(d, _("Charge limits"), 1, THEME_FG, _("software (%s, no cap)"), mode);
    } else if (rc_bat_start >= 0 || rc_bat_end >= 0) {
        power_kv_add(d, _("Charge limits"), 1, THEME_DIM, _("saved %d%%–%d%% (applied on insert)"),
                     rc_bat_start >= 0 ? rc_bat_start : 0, rc_bat_end > 0 ? rc_bat_end : 100);
    } else power_kv_add(d, _("Charge limits"), 1, THEME_DIM, "%s", _("not exposed by firmware"));
    if (npower_handoffs > 0) {
        char h[256];
        power_format_handoff(&power_handoffs[npower_handoffs - 1], h, sizeof h);
        power_kv_add(d, _("Last handoff"), 1, THEME_ACCENT_TEXT, "%s", h);
    } else power_kv_add(d, _("Last handoff"), 1, THEME_DIM, "%s", _("none in window"));
    power_kv_add(d, _("Pack ID"), 1, THEME_DIM, "%.44s", b->pack_id);
}

static void power_copy_report(void)
{
    char *text = NULL;
    size_t size = 0;
    const char *err_fmt = _("Could not copy report: %s");
    FILE *report = open_memstream(&text, &size);
    if (!report) { noticef(err_fmt, strerror(errno)); return; }
    fprintf(report, "=== Power & Battery ===\nAC adapter: %s", power_ac.online ? "online" : "offline");
    if (power_ac.voltage_v > 0) fprintf(report, " (%.2f V)", power_ac.voltage_v);
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        struct power_details d;
        power_build_details(&d, b);
        fprintf(report, "\n\n[%s — %s]%s", b->is_offline_pack ? "Spare" : b->name, b->pack_id,
                b->is_peripheral ? " (peripheral)" : b->is_offline_pack ? " (removed)" : "");
        for (int j = 0; j < d.n; j++) fprintf(report, "\n  %s: %s", d.rows[j].k, d.rows[j].v);
    }
    if (npower_handoffs) fputs("\n\nRecent handoffs:", report);
    for (int i = base_clamp(npower_handoffs - 5, 0, npower_handoffs); i < npower_handoffs; i++) {
        char h[256]; power_format_handoff(&power_handoffs[i], h, sizeof h);
        fprintf(report, "\n  %.140s", h);
    }
    fputc('\n', report);
    int failed = ferror(report), saved = errno;
    int closed = fclose(report);
    if (failed || closed != 0) noticef(err_fmt, strerror(failed ? saved : errno));
    else settings_copy_clipboard(text, size, _("Copied battery report to clipboard."));
    free(text);
}

static void power_draw_details(int cols, int det_top, int det_rows, const struct bat_device *b)
{
    struct power_details d;
    power_build_details(&d, b);
    int sides = cols >= 108 ? 3 : 2, width = (cols - sides - 3) / sides;
    int bounds[] = { 0, d.split[0], sides == 3 ? d.split[1] : d.n, d.n };
    const char *titles[] = { _("Battery & Health"), sides == 3 ? _("Energy") : _("Energy & Handoff"),
                             _("Thresholds & Handoff") };
    for (int i = 0; i < sides; i++) {
        int overflow = bounds[i + 1] - bounds[i] - det_rows + 1;
        if (overflow > power_detail_max) power_detail_max = overflow;
    }
    power_detail_scroll = base_clamp(power_detail_scroll, 0, power_detail_max);
    for (int i = 0; i < sides; i++) {
        int col = 2 + i * (width + 1), kw = i == 1 || (i == 0 && sides == 3) ? 17 : 16;
        ui_kv_draw(&(struct ui_kv_row){ .value = titles[i], .kind = UI_KV_HEADING },
                   (struct ui_rect){ col, det_top, width, 1 }, FG, BG, NULL);
        for (int r = 0, j = bounds[i] + power_detail_scroll; r < det_rows - 1 && j < bounds[i + 1]; r++, j++) {
            ui_draw_fit(col, det_top + r + 1, d.rows[j].k, kw, 1, DIM, BG);
            ui_draw_fit(col + kw + 1, det_top + r + 1, d.rows[j].v, width - kw - 1, 0,
                        settings_report_rgb(d.rows[j].role), BG);
        }
    }
}

static void power_curves_frame(struct ui_app *app, int cols, int rows, void *arg)
{
    (void)app; (void)arg;
    power_detail_max = 0;
    screen_fill(0, 0, cols, rows, BG);
    screen_bar(_("settings — Power & Battery"), NULL);
    settings_back_button(rows - 1);
    if (cols < 36 || rows < 14) {
        power_detail_scroll = 0;
        screen_text(1, 2, _("Window too small for battery curves."), FG, BG);
        return;
    }

    power_draw_controls(cols);
    int graph_top = 5, graph_rows = base_clamp((rows - 8) / 2, 7, 16);
    if (graph_top + graph_rows > rows - 7) graph_rows = rows - 7 - graph_top;
    const struct bat_device *sel_bat = (npower_devs > 0 && power_sel_dev >= 0 && power_sel_dev < npower_devs)
                                       ? &power_devs[power_sel_dev] : NULL;
    power_draw_chart(cols, graph_top, graph_rows, sel_bat);

    int det_top = graph_top + graph_rows + 1, det_rows = rows - 3 - det_top;
    if (det_rows >= 2 && sel_bat) power_draw_details(cols, det_top, det_rows, sel_bat);
    if (!power_detail_max) power_detail_scroll = 0;

    /* TRANSLATORS: m, Tab, Left/Right, r, Ctrl+C and Esc are key names; keep them. */
    screen_text(2, rows - 3, cols < 72 ? _("m: %/W  1-6: span  Arrows: cursor  r: refresh  Esc: back") :
                _("m: %/W   1-6: span   Left/Right: cursor   Tab: pack   r: refresh   Ctrl+C: copy   Esc: back"),
                DIM, BG);
    screen_text(2, rows - 2, _(notice), ACCENT, BG);
}

static int power_curves_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)why; (void)fds; (void)n; (void)arg;
    power_load_selected_history(POWER_RESCAN);
    return UI_APP_REDRAW;
}

static int power_curves_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)app; (void)arg;
    int key = in->key, act = in->action;
    enum power_reload reload = POWER_NO_RELOAD;
    if (key == K_SHOWN) reload = POWER_RESCAN;
    else if (key == K_POINTER) {
        const struct ui_pointer ptr = in->pointer;
        enum ui_pointer_kind kind = in->pointer_kind;
        if (!ptr.event) return UI_APP_TAKEN;
        if (settings_back_clicked(ptr.event)) return UI_APP_BACK;
        if (kind == UI_POINTER_SCROLL && ptr.event->wheel) {
            int old = power_detail_scroll;
            power_detail_scroll = base_clamp(old - ptr.event->wheel, 0, power_detail_max);
            return old == power_detail_scroll ? UI_APP_TAKEN : UI_APP_REDRAW;
        }
        if (ptr.hit == PHIT_GRAPH) {
            int nc;
            if (kind == UI_POINTER_PRESS && ptr.event->button == BTN_RIGHT) nc = -1;
            else if (kind == UI_POINTER_CLICK || kind == UI_POINTER_DOUBLE ||
                     (kind == UI_POINTER_MOTION && (ptr.event->buttons & 1))) nc = ptr.event->col - power_plot_x;
            else return UI_APP_TAKEN;
            if (nc == power_cursor) return UI_APP_TAKEN;
            power_cursor = nc;
            return UI_APP_REDRAW;
        }
        if (kind != UI_POINTER_CLICK && kind != UI_POINTER_DOUBLE) return UI_APP_TAKEN;
        if (ptr.hit >= PHIT_DEV && ptr.hit < PHIT_DEV + npower_devs) {
            power_sel_dev = ptr.hit - PHIT_DEV; power_cursor = -1; reload = POWER_HISTORY_ONLY;
        } else if (ptr.hit >= PHIT_MODE && ptr.hit < PHIT_MODE + 2) power_mode = ptr.hit - PHIT_MODE;
        else if (ptr.hit >= PHIT_SPAN && ptr.hit < PHIT_SPAN + NPSPANS) { power_span = ptr.hit - PHIT_SPAN; reload = POWER_HISTORY_ONLY; }
        else if (ptr.hit == PHIT_REFRESH) reload = POWER_REFRESH;
        else if (ptr.hit == PHIT_COPY) power_copy_report();
        else return UI_APP_TAKEN;
    } else {
        if (act == ACT_CANCEL || act == ACT_HELP) return UI_APP_PASS;
        if (act == ACT_COPY) { power_copy_report(); return UI_APP_REDRAW; }
        if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) key = '\t';
        else if ((act != ACT_NONE && act != ACT_DELETE) ||
                 (key >= ' ' && key < 0x7f && (in->mods & (KEYS_ALT | KEYS_META)))) return UI_APP_TAKEN;

        int plot_w = screen_cols() < 24 ? 10 : screen_cols() - 14;
        if (key == 'm' || key == 'M') power_mode = !power_mode;
        else if ((key >= '1' && key < '1' + NPSPANS) || (key > 0 && key < 0x80 && strchr("-[]+=", key))) {
            int next = key >= '1' && key < '1' + NPSPANS ? key - '1' : power_span + (key == '-' || key == '[' ? -1 : 1);
            power_span = (next + NPSPANS) % NPSPANS; reload = POWER_HISTORY_ONLY;
        } else if (key == '\t' && npower_devs > 1) {
            power_sel_dev = (power_sel_dev + (act == ACT_PREV_FIELD ? npower_devs - 1 : 1)) % npower_devs;
            power_cursor = -1; reload = POWER_HISTORY_ONLY;
        } else if (key == K_LEFT || key == K_RIGHT) {
            int next = power_cursor < 0 ? (key == K_LEFT ? plot_w - 1 : 0) : power_cursor + (key == K_LEFT ? -1 : 1);
            if (next < 0 || next >= plot_w) return UI_APP_TAKEN;
            power_cursor = next;
        } else if ((key == K_DEL || key == '0') && power_cursor >= 0) power_cursor = -1;
        else if (key == K_UP && power_detail_scroll > 0) power_detail_scroll--;
        else if (key == K_DOWN && power_detail_scroll < power_detail_max) power_detail_scroll++;
        else if (key == 'r' || key == 'R') reload = POWER_REFRESH;
        else return UI_APP_TAKEN;
    }
    power_load_selected_history(reload);
    return UI_APP_REDRAW;
}

static void power_curves_page(void)
{
    power_cursor = -1;
    power_detail_scroll = 0;
    notice[0] = '\0';
    power_refresh_devices();
    if (power_sel_dev >= npower_devs) power_sel_dev = 0;
    power_load_selected_history(POWER_HISTORY_ONLY);
    struct ui_app app = { .custom_frame = 1, .esc_back = 1, .timeout_ms = 5000,
                          .on_frame = power_curves_frame, .on_input = power_curves_input,
                          .on_wake = power_curves_wake, .on_help = pick_wrap_help };
    if (ui_app_run(&app) == UI_APP_QUIT) closing = 1;
    else if (!closing) notice[0] = '\0';
}
