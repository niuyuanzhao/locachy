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

#define POWER_CARD_BG   0x162230u
#define POWER_GRID_COL  0x24364Au
#define POWER_GAP_COL   0x5D6D7Eu
#define POWER_HOFF_COL  0xC39BD3u
#define POWER_CHG_COL   0x58D68Du
#define POWER_CHG_FILL  0x1A3830u
#define POWER_DIS_COL   0x5DADE2u
#define POWER_DIS_FILL  0x182E44u
#define POWER_LOW_COL   0xEC7063u
#define POWER_LOW_FILL  0x3A1E24u
#define POWER_IDLE_COL  0x85C1E9u
#define POWER_CUR_COL   0xF7DC6Fu
#define POWER_GOOD_COL  0x7DCEA0u
#define POWER_WARN_COL  0xF8C471u

static struct bat_device power_devs[BAT_MAX_DEVICES];
static struct power_supply_ac power_ac;
static int npower_devs, power_loaded, power_handoff_loaded, power_charge_known, power_full_pending;
static double power_loaded_at = -100.0;
static char power_last_handoff[128];
static struct bat_charge_status power_charge;
static int bat_model_job;
static char bat_model_what[16];
int rc_bat_start = -1, rc_bat_end = -1;

static void power_format_handoff(const struct bat_handoff_event *ev, char *out, size_t size);
static int power_charge_managed(void);

static int power_thresh_bat_index(void)
{
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < npower_devs; i++) {
            const struct bat_device *b = &power_devs[i];
            if (b->is_peripheral || b->is_offline_pack) continue;
            if (pass == 0 ? (b->has_start_thresh || b->has_end_thresh)
                          : bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) return i;
        }
    return -1;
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

static const char *power_charge_state_label(const char *state)
{
    static const struct base_label tbl[] = {
        { "manual", N_("Manual charging") }, { "on-battery", N_("Running on battery") },
        { "learning", N_("Learning usage") }, { "hold", N_("Holding charge") },
        { "top-up", N_("Topping up before unplugging") }, { "full", N_("Full charge override active") },
        { "model-missing", N_("Model not downloaded") }, { "model-invalid", N_("Model verification failed") },
        { "inactive", N_("Adaptive standby") }, { "unsupported", N_("Charging control unsupported") },
        { "error", N_("Could not apply charging limits") },
    };
    return _(base_label_lookup(tbl, sizeof tbl / sizeof *tbl, state, N_("Charging status unavailable")));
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

static void power_refresh_devices_if_stale(void)
{
    if (!power_loaded || base_monotonic() - power_loaded_at >= 5.0) power_refresh_devices();
}

/* Load the most recent battery handoff lazily when the Power page is built,
 * never during settings --apply at boot. */
static void power_ensure_last_handoff(void)
{
    if (power_handoff_loaded) return;
    power_handoff_loaded = 1;
    power_last_handoff[0] = '\0';
    struct bat_handoff_event evs[4];
    int nev = bat_load_handoffs(0, evs, 4);
    if (nev > 0) {
        char htxt[256];
        power_format_handoff(&evs[nev - 1], htxt, sizeof htxt);
        snprintf(power_last_handoff, sizeof power_last_handoff, _("Last handoff: %.104s"), htxt);
    }
}

static int power_thresh_count(void)
{
    if (!power_loaded) power_refresh_devices();
    int bi = power_thresh_bat_index();
    if (bi < 0) return 0;
    const struct bat_device *b = &power_devs[bi];
    if (b->has_start_thresh || b->has_end_thresh)
        return (b->has_start_thresh ? 1 : 0) + (b->has_end_thresh ? 1 : 0);
    return bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR ? 2 : 0;
}

static int power_thresh_is_end(const struct bat_device *b, int which)
{
    if (!b) return 1;
    if (b->has_start_thresh || b->has_end_thresh) return which == 1 || !b->has_start_thresh;
    return which == 1;
}

static inline int power_thresh_display_val(const struct bat_device *b, int is_end)
{
    if (!b) return is_end ? 100 : 95;
    if (bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) {
        int end = rc_bat_end >= 20 ? rc_bat_end : 100;
        if (is_end) return end;
        return (rc_bat_start >= 0 && rc_bat_start < end) ? rc_bat_start : bat_default_start(end);
    }
    return is_end ? b->end_thresh : b->start_thresh;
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
    if (!power_charge_known) return 0;
    for (int i = 0; i < npower_devs; i++) {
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

static void power_charge_release_note(const struct bat_charge_slot_status *s)
{
    if (!rc_bat_adaptive || !power_charge.adaptive || power_full_pending ||
        power_ac.system != POWER_AC_ONLINE || strcmp(s->state, "hold") ||
        !power_can_manage_charge()) return;

    int64_t now = bat_now_ts();
    /* The policy projects at most one day ahead. A past release is not a forecast. */
    if (now <= 0 || s->release_ts <= now || s->release_ts - now > 24 * 60 * 60) return;
    time_t ts = (time_t)s->release_ts;
    struct tm tmv;
    char when[24], line[128];
    if ((int64_t)ts != s->release_ts || !localtime_r(&ts, &tmv) ||
        !strftime(when, sizeof when, "%m-%d %H:%M", &tmv)) return;
    snprintf(line, sizeof line, _("Expected to resume charging to full at %s"), when);
    add_entry(E_NOTE, line);
}

static void power_charge_notes(void)
{
    int any_sw = 0, nslots = 0;
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral || b->is_offline_pack) continue;
        if (bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) any_sw = 1;
        int si = power_charge_slot_for(b);
        if (si < 0) continue;
        nslots++;
        const struct bat_charge_slot_status *s = &power_charge.slots[si];
        const char *state = power_charge_state_label(s->state);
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
        power_charge_release_note(s);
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
    return label ? _(label) : status && status[0] ? status : _("Unknown");
}

static const char *power_state_code_label(char code)
{
    return code == 'C' ? _("Charging") : code == 'D' ? _("Discharging") : code == 'F' ? _("Full") :
           code == 'N' ? _("Not charging") : code == 'R' ? _("Removed from slot") : _("Unknown");
}

/* Format timestamp as HH:MM (<= 24h) or MM-DD HH:MM (> 24h). */
static void power_fmt_ts(int64_t ts, int with_date, char *out, size_t size)
{
    time_t tt = (time_t)ts;
    struct tm tmv;
    localtime_r(&tt, &tmv);
    strftime(out, size, with_date ? "%m-%d %H:%M" : "%H:%M", &tmv);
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
    power_ensure_last_handoff();
    if (power_last_handoff[0]) add_entry(E_NOTE, power_last_handoff);
    if (!any)
        add_entry(E_NOTE, power_ac.online ?
                  _("Running on AC adapter; no system battery is reported in /sys/class/power_supply.") :
                  _("No system battery is reported in /sys/class/power_supply."));
}

static int power_charge_reload(void)
{
    if (kill(1, SIGHUP) == 0) return 0;
    set_notice(_("Saved, but could not notify the battery service."));
    return -1;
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
    struct json_object *root = js_parse_object(buf);
    const char *state = jobj_str(root, "state", "");
    enum power_model_state status = !strcmp(state, "ready") ? MODEL_READY :
                                    !strcmp(state, "missing") ? MODEL_MISSING :
                                    !strcmp(state, "invalid") || !strcmp(state, "incomplete") ? MODEL_RESIDUAL : MODEL_UNKNOWN;
    if (root) json_object_put(root);
    return status;
}

/* The helper reports "missing" for metadata-only installs too. Preserve
 * removal of that residue without treating metadata as a model artifact. */
static int power_model_metadata_present(void)
{
    char path[640];
    struct stat st;
    return bat_path(path, sizeof path, "%s/model/manifest.installed.json", bat_history_dir()) == 0 && lstat(path, &st) == 0;
}

static void bat_model_check(void)
{
    int removing = strcmp(bat_model_what, "remove") == 0;
    if (!poll_job(&bat_model_job, power_refresh_devices,
                  removing ? N_("Adaptive charging model removed.") : N_("Adaptive charging model downloaded and verified."),
                  removing ? N_("Could not remove adaptive charging model: %s") :
                  N_("Could not download adaptive charging model: %s"), NULL)) return;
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
    if (remove && status == MODEL_MISSING && !power_model_metadata_present()) {
        repeat_reset();
        set_notice(_("Adaptive charging model is not installed."));
        return;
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
    base_copy_z(bat_model_what, sizeof bat_model_what, remove ? "remove" : "fetch");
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
    int reloaded = power_charge_reload() == 0;
    enum power_model_state status = next ? power_model_status() : MODEL_READY;
    if (status != MODEL_READY) {
        if (!(bat_model_job && strcmp(bat_model_what, "fetch") == 0)) {
            if (submit_job("battery-model-fetch", NULL, &bat_model_job, status == MODEL_UNKNOWN ?
                           _("Adaptive charging enabled; model status unknown; model download unavailable: %s") :
                           _("Adaptive charging enabled; model download unavailable: %s"), NULL) < 0) return;
            base_copy_z(bat_model_what, sizeof bat_model_what, "fetch");
        }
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
    if (power_full_active()) {
        set_notice(_("Full charge override active"));
        return;
    }
    int64_t until = bat_now_ts() + BAT_CHARGE_FULL_SECONDS;
    char val[32];
    snprintf(val, sizeof val, "%lld", (long long)until);
    if (rc_save_notice("battery_charge_full_until", val) < 0) return;
    rc_bat_full_until = until;
    power_full_pending = 1;
    if (power_charge_reload() == 0)
        set_notice(_("Full charge requested until unplugged or for up to 24 hours."));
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
    int is_sw = bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR;
    int is_end = power_thresh_is_end(b, which);
    int end = rc_bat_end >= 0 ? rc_bat_end : (is_sw ? 100 : b->end_thresh);
    int start = rc_bat_start >= 0 ? rc_bat_start : (is_sw ? bat_default_start(end) : b->start_thresh);
    int current = is_end ? end : start;
    int lo = is_end ? (is_sw && rc_bat_start < 0 ? 20 : ((is_sw || b->has_start_thresh) && start + 5 > 20 ? start + 5 : 20)) : 0;
    int hi = is_end ? 100 : ((is_sw || b->has_end_thresh) ? end - 5 : 95);
    if (lo > hi) return;
    int next = base_clamp(current + dir * 5, lo, hi);
    if (next == current || rc_save_int(is_end ? "battery_charge_end" : "battery_charge_start", next) < 0) return;
    if (is_end) rc_bat_end = next;
    else rc_bat_start = next;
    if (power_charge_reload() == 0) set_notice(_("Waiting for battery service"));
}

/* --- Interactive Energy & Battery Curves Subpage --- */

enum { PSPAN_1H, PSPAN_2H, PSPAN_12H, PSPAN_24H, PSPAN_48H, PSPAN_7D, NPSPANS };
static const int power_span_secs[NPSPANS] = { 3600, 2 * 3600, 12 * 3600, 24 * 3600, 48 * 3600, 7 * 86400 };
static const char *const power_span_labels[NPSPANS] = { N_("1h"), N_("2h"), N_("12h"), N_("24h"), N_("48h"), N_("7d") };
static const char *const power_span_titles[NPSPANS] = {
    N_("Last hour"), N_("Last 2 hours"), N_("Last 12 hours"),
    N_("Last 24 hours"), N_("Last 48 hours"), N_("Last 7 days")
};

#define PHIT_DEV     1000
#define PHIT_MODE    1100
#define PHIT_SPAN    1200
#define PHIT_REFRESH 1300
#define PHIT_COPY    1301
#define PHIT_GRAPH   1302

static struct bat_sample power_samples[BAT_MAX_SAMPLES];
static struct bat_handoff_event power_handoffs[BAT_MAX_EVENTS];
static int npower_samples, npower_handoffs, power_sel_dev, power_mode; /* 0: Charge %, 1: Power (W) */
static int power_span = PSPAN_12H, power_cursor = -1, power_detail_scroll, power_detail_max, power_plot_x;
static int64_t power_now_override;

static int64_t power_now_ts(void)
{
    return power_now_override > 0 ? power_now_override : (int64_t)time(NULL);
}

/* Draw one pill button in the top controls and record its click hit; returns
 * the next x column, or x unchanged if it would pass limit. */
static int power_pill(int x, int row, int limit, const char *label, uint32_t fg, uint32_t bg, int hit_id)
{
    int w = ui_cells(label);
    if (x + w >= limit) return x;
    screen_fill(x, row, w, 1, bg);
    screen_text(x, row, label, fg, bg);
    ui_hit(x, row, w, 1, hit_id);
    return x + w + 1;
}

static void power_load_selected_history(void)
{
    npower_samples = 0;
    int64_t now_ts = power_now_ts(), since = now_ts - power_span_secs[power_span];
    npower_handoffs = bat_load_handoffs(since, power_handoffs, BAT_MAX_EVENTS);
    if (npower_devs <= 0) return;
    power_sel_dev = base_clamp(power_sel_dev, 0, npower_devs - 1);
    const struct bat_device *b = &power_devs[power_sel_dev];
    if (b->is_peripheral) return;

    npower_samples = bat_load_history(b->pack_id, b->is_offline_pack ? NULL : b->name,
                                      since, power_samples, BAT_MAX_SAMPLES - 1);
    /* Append live instant point only when the pack is currently inserted! */
    if (!b->is_offline_pack && now_ts >= 946684800LL && npower_samples < BAT_MAX_SAMPLES) {
        struct bat_sample live;
        bat_sample_from_device(b, power_ac.online, now_ts, &live);
        if (npower_samples == 0 || now_ts > power_samples[npower_samples - 1].ts)
            power_samples[npower_samples++] = live;
        else if (now_ts == power_samples[npower_samples - 1].ts)
            power_samples[npower_samples - 1] = live;
    }
}

static void px_vline_clamped(int x, int y0, int y1, int clip_y0, int clip_y1, uint32_t rgb)
{
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (y1 < clip_y0 || y0 > clip_y1) return;
    y0 = base_clamp(y0, clip_y0, clip_y1);
    y1 = base_clamp(y1, clip_y0, clip_y1);
    screen_fill_px(x, y0, 1, y1 - y0 + 1, rgb);
}

static void power_format_eta(const struct bat_device *b, char *out, size_t size)
{
    out[0] = '\0';
    if (b->is_offline_pack || b->power_w < 0.2 || b->energy_now_wh < 0) return;
    double hours = -1.0;
    if (strcmp(b->status, "Discharging") == 0) {
        hours = b->energy_now_wh / b->power_w;
    } else if (strcmp(b->status, "Charging") == 0 && b->energy_full_wh > b->energy_now_wh) {
        double target_wh = b->energy_full_wh;
        int cap_pct = -1;
        if (b->has_end_thresh && b->end_thresh > 0 && b->end_thresh < 100) {
            cap_pct = b->end_thresh;
        } else if (bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR) {
            int si = power_charge_slot_for(b);
            if (si >= 0 && power_charge.slots[si].actual_end > 0 && power_charge.slots[si].actual_end < 100)
                cap_pct = power_charge.slots[si].actual_end;
            else if (!power_charge_managed() && rc_bat_end >= 20 && rc_bat_end < 100)
                cap_pct = rc_bat_end;
        }
        if (cap_pct > 0 && cap_pct < 100) {
            double capped = b->energy_full_wh * (cap_pct / 100.0);
            if (capped > b->energy_now_wh) target_wh = capped;
        }
        hours = (target_wh - b->energy_now_wh) / b->power_w;
    }
    if (hours > 0.01 && hours < 99.0) {
        int mins = (int)(hours * 60.0 + 0.5);
        snprintf(out, size, _(" (%dh %02dm remaining)"), mins / 60, mins % 60);
    }
}

static void power_copy_report(void)
{
    char rep[4096];
    size_t pos = (size_t)snprintf(rep, sizeof rep, "=== Power & Battery ===\nAC adapter: %s",
                                  power_ac.online ? "online" : "offline");
    if (power_ac.voltage_v > 0 && pos < sizeof rep)
        pos += (size_t)snprintf(rep + pos, sizeof rep - pos, " (%.2f V)", power_ac.voltage_v);
    if (pos < sizeof rep) pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "\n");
    for (int i = 0; i < npower_devs && pos + 160 < sizeof rep; i++) {
        const struct bat_device *b = &power_devs[i];
        pos += (size_t)snprintf(rep + pos, sizeof rep - pos,
                                "\n[%s — %s]%s\n  Model: %s %s (S/N %s)\n  State: %s (%d.%d%%)\n",
                                b->is_offline_pack ? "Spare" : b->name, b->pack_id,
                                b->is_peripheral ? " (peripheral)" : (b->is_offline_pack ? " (removed)" : ""),
                                b->vendor, b->model, b->serial[0] ? b->serial : "-",
                                b->status, b->capacity_decipct / 10, b->capacity_decipct % 10);
        if (b->health_pct > 0 && pos < sizeof rep)
            pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "  Health: %.1f%%\n", b->health_pct);
        if (b->cycles > 0 && pos < sizeof rep)
            pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "  Cycles: %d\n", b->cycles);
        if (b->energy_now_wh >= 0 && b->energy_full_wh > 0 && pos < sizeof rep)
            pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "  Energy: %.2f / %.2f Wh (design %.2f Wh)\n",
                                    b->energy_now_wh, b->energy_full_wh,
                                    b->energy_design_wh > 0 ? b->energy_design_wh : 0.0);
        if (b->power_w >= 0 && pos < sizeof rep)
            pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "  Power: %.2f W\n", b->power_w);
    }
    if (npower_handoffs > 0 && pos + 128 < sizeof rep) {
        pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "\nRecent handoffs:\n");
        int start = npower_handoffs > 5 ? npower_handoffs - 5 : 0;
        for (int i = start; i < npower_handoffs && pos + 160 < sizeof rep; i++) {
            char h[256];
            power_format_handoff(&power_handoffs[i], h, sizeof h);
            pos += (size_t)snprintf(rep + pos, sizeof rep - pos, "  %.140s\n", h);
        }
    }
    set_notice(clipboard_set(0, rep, strlen(rep)) == 0 ?
        _("Copied battery report to clipboard.") : _("Clipboard service is not running."));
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

static int power_handoff_relates_to(const struct bat_handoff_event *ev, const struct bat_device *b)
{
    return b && (strcmp(ev->pack_a, b->pack_id) == 0 || strcmp(ev->pack_b, b->pack_id) == 0 ||
                 (!b->is_offline_pack && strncmp(ev->slot, b->name, strlen(b->name)) == 0));
}

static void power_draw_controls(int cols)
{
    int x = 2;
    if (npower_devs == 0) {
        screen_text(x, 2, _("No battery detected"), DIM, BG);
    } else {
        for (int i = 0; i < npower_devs; i++) {
            const struct bat_device *b = &power_devs[i];
            char tab[96];
            if (b->is_peripheral)
                snprintf(tab, sizeof tab, " %.18s (%s) %d%% ", b->model[0] ? b->model : b->name, _("Device"), b->capacity_pct);
            else if (b->is_offline_pack)
                snprintf(tab, sizeof tab, " %s: %.16s %d%% ", _("Spare"), b->model[0] ? b->model : b->pack_id, b->capacity_pct);
            else if (b->model[0])
                snprintf(tab, sizeof tab, " %s (%.14s) %d%% ", b->name, b->model, b->capacity_pct);
            else
                snprintf(tab, sizeof tab, " %s %d%% ", b->name, b->capacity_pct);
            int sel = (i == power_sel_dev);
            int nx = power_pill(x, 2, cols - 20, tab, sel ? BG : (b->is_offline_pack ? POWER_WARN_COL : FG),
                                sel ? ACCENT : SIDE_BG, PHIT_DEV + i);
            if (nx == x) break;
            x = nx;
        }
    }
    char ac_tag[64];
    if (power_ac.online && power_ac.voltage_v > 0) snprintf(ac_tag, sizeof ac_tag, _("AC: On (%.1f V)"), power_ac.voltage_v);
    else snprintf(ac_tag, sizeof ac_tag, "%s", power_ac.online ? _("AC: Online") : _("AC: Offline"));
    int acw = ui_cells(ac_tag);
    if (cols - 2 - acw > x) screen_text(cols - 2 - acw, 2, ac_tag, power_ac.online ? POWER_GOOD_COL : DIM, BG);

    x = 2;
    const char *modes[2] = { _(" Charge (%) "), _(" Power (W) ") };
    for (int m = 0; m < 2; m++)
        x = power_pill(x, 3, cols - 2, modes[m], power_mode == m ? BG : FG, power_mode == m ? ACCENT : SIDE_BG, PHIT_MODE + m);
    x += 2;
    screen_text(x, 3, _("Span:"), DIM, BG);
    x += ui_cells(_("Span:")) + 1;
    for (int s = 0; s < NPSPANS; s++) {
        char btn[24];
        snprintf(btn, sizeof btn, " %s ", _(power_span_labels[s]));
        int nx = power_pill(x, 3, cols - 2, btn, power_span == s ? BG : FG, power_span == s ? ACCENT : SIDE_BG, PHIT_SPAN + s);
        if (nx == x) break;
        x = nx;
    }
    int nx = power_pill(x + 1, 3, cols - 3, _(" Refresh "), FG, SIDE_BG, PHIT_REFRESH);
    if (nx == x + 1) nx = x; /* no room for Refresh: Copy takes its place */
    power_pill(nx, 3, cols - 2, _(" Copy "), FG, SIDE_BG, PHIT_COPY);
}

static void power_draw_chart(int cols, int graph_top, int graph_rows, const struct bat_device *sel_bat)
{
    int card_x = 2, card_w = cols - 4, plot_x = card_x + 8, plot_w = card_w - 10;
    int plot_y = graph_top + 1, plot_h = graph_rows - 2;
    if (plot_w < 10) plot_w = 10;
    if (plot_h < 3) plot_h = 3;
    power_plot_x = plot_x;
    screen_fill(card_x, graph_top, card_w, graph_rows, POWER_CARD_BG);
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

    int64_t end_ts = power_now_ts(), span_sec = power_span_secs[power_span], start_ts = end_ts - span_sec;
    int64_t gap_sec = span_sec / 24 < 300 ? 300 : span_sec / 24;
    if (power_cursor >= plot_w) power_cursor = plot_w - 1;

    char hdr[200];
    if (!sel_bat) {
        snprintf(hdr, sizeof hdr, "%s", _("No battery available"));
    } else if (sel_bat->is_peripheral) {
        snprintf(hdr, sizeof hdr, _("%s — Peripheral device (live battery level: %d%%, history not recorded)"),
                 sel_bat->model[0] ? sel_bat->model : sel_bat->name, sel_bat->capacity_pct);
    } else if (power_cursor >= 0 && npower_samples > 0) {
        int64_t q_ts = start_ts + (int64_t)((double)power_cursor / (double)(plot_w > 1 ? plot_w - 1 : 1) * (double)span_sec);
        int64_t tol = span_sec / (plot_w > 1 ? plot_w : 1) + 60;
        const struct bat_handoff_event *near_ev = NULL;
        for (int i = 0; i < npower_handoffs; i++) {
            int64_t d = power_handoffs[i].ts - q_ts;
            if ((d < 0 ? -d : d) <= tol && power_handoff_relates_to(&power_handoffs[i], sel_bat))
                near_ev = &power_handoffs[i];
        }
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
            else
                snprintf(hdr, sizeof hdr, _("Cursor %s: %d.%d%%  %.2f W  %.2f V  [%s%s]"),
                         tstr, cs.decipct / 10, cs.decipct % 10, (double)cs.power_mw / 1000.0,
                         (double)cs.voltage_mv / 1000.0, power_state_code_label(cs.state),
                         gap_kind == 1 ? _(" — sleep/off gap") : "");
        }
    } else if (cnt_w > 0) {
        snprintf(hdr, sizeof hdr, _("%s — %s [%s] (%d pts, avg %.1f W, peak %.1f W)"),
                 power_mode == 0 ? _("Charge Percentage") : _("Energy Consumption"),
                 _(power_span_titles[power_span]), sel_bat->pack_id, cnt_w, sum_w / cnt_w, peak_w);
    } else {
        snprintf(hdr, sizeof hdr, _("%s — %s [%s]"),
                 power_mode == 0 ? _("Charge Percentage") : _("Energy Consumption"),
                 _(power_span_titles[power_span]), sel_bat->pack_id);
    }
    screen_text(card_x + 2, graph_top, hdr, ACCENT, POWER_CARD_BG);

    for (int tick = 0; tick <= 2; tick++) {
        char ylab[16];
        snprintf(ylab, sizeof ylab, power_mode == 0 ? "%3.0f%%" : "%4.0fW", max_y * (1.0 - tick * 0.5));
        screen_text(card_x + 1, plot_y + (tick * (plot_h - 1)) / 2, ylab, DIM, POWER_CARD_BG);
    }

    int cw = 0, ch = 0, top_px = 0;
    screen_cells(&cw, &ch, &top_px);
    if (sel_bat && !sel_bat->is_peripheral && npower_samples > 0) {
        int pixel = cw > 0 && ch > 0;
        int px0 = plot_x * cw, py0 = top_px + plot_y * ch + 2, pw = plot_w * cw, ph = plot_h * ch - 4;
        if (ph < 8) ph = 8;
        int py1 = py0 + ph - 1, steps = pixel ? pw : plot_w;
        if (pixel) {
            for (int g = 0; g <= 4; g++) {
                screen_fill_px(px0, py0 + (g * (ph - 1)) / 4, pw, 1, POWER_GRID_COL);
                screen_fill_px(px0 + (g * (pw - 1)) / 4, py0, 1, ph, POWER_GRID_COL);
            }
        }
        int prev_valid = 0, prev_y = 0;
        for (int dx = 0; dx < steps; dx++) {
            int64_t q_ts = start_ts + (int64_t)((double)dx / (double)(steps > 1 ? steps - 1 : 1) * (double)span_sec);
            struct bat_sample cs;
            int gap_kind = 0;
            if (!power_query_at(q_ts, gap_sec, &cs, &gap_kind) || gap_kind == 2) {
                if (!pixel && dx == power_cursor)
                    for (int rr = plot_y; rr < plot_y + plot_h; rr++)
                        screen_text(plot_x + dx, rr, "|", POWER_CUR_COL, POWER_CARD_BG);
                prev_valid = 0;
                continue;
            }
            double val = power_mode == 0 ? (double)cs.decipct / 10.0 : (double)cs.power_mw / 1000.0;
            if (val < 0) val = 0;
            if (val > max_y) val = max_y;
            if (pixel) {
                int y = py1 - (int)((val / max_y) * (ph - 1) + 0.5);
                if (gap_kind == 1) {
                    if ((dx / 5) % 2 == 0)
                        px_vline_clamped(px0 + dx, prev_valid ? prev_y : y, y, py0, py1, POWER_GAP_COL);
                } else {
                    uint32_t lc = cs.state == 'C' ? POWER_CHG_COL : (cs.state == 'F' || cs.state == 'N') ? POWER_IDLE_COL :
                                  cs.decipct <= 200 ? POWER_LOW_COL : POWER_DIS_COL;
                    uint32_t fc = cs.state == 'C' ? POWER_CHG_FILL : cs.decipct <= 200 && cs.state != 'F' && cs.state != 'N' ?
                                  POWER_LOW_FILL : POWER_DIS_FILL;
                    if (y < py1) screen_fill_px(px0 + dx, y + 1, 1, py1 - y, fc);
                    px_vline_clamped(px0 + dx, prev_valid ? prev_y : y, y, py0, py1, lc);
                    if (y > py0) screen_fill_px(px0 + dx, y - 1, 1, 1, lc);
                }
                prev_y = y;
                prev_valid = 1;
            } else {
                int r = plot_y + (plot_h - 1) - (int)((val / max_y) * (plot_h - 1) + 0.5);
                uint32_t fg = gap_kind == 1 ? POWER_GAP_COL : (cs.state == 'C' ? POWER_CHG_COL : POWER_DIS_COL);
                screen_text(plot_x + dx, r, gap_kind == 1 ? "." : "*", fg, POWER_CARD_BG);
                if (dx == power_cursor)
                    for (int rr = plot_y; rr < plot_y + plot_h; rr++)
                        if (rr != r) screen_text(plot_x + dx, rr, "|", POWER_CUR_COL, POWER_CARD_BG);
            }
        }
        for (int i = 0; i < npower_handoffs; i++) {
            const struct bat_handoff_event *ev = &power_handoffs[i];
            if (ev->ts < start_ts || ev->ts > end_ts || !power_handoff_relates_to(ev, sel_bat)) continue;
            if (pixel) {
                int hx = px0 + (int)((double)(ev->ts - start_ts) / (double)span_sec * (pw - 1) + 0.5);
                for (int hy = py0; hy <= py1; hy += 4)
                    screen_fill_px(hx, hy, 2, hy + 2 <= py1 ? 2 : 1, POWER_HOFF_COL);
            } else {
                int hc = (int)((double)(ev->ts - start_ts) / (double)span_sec * (plot_w - 1) + 0.5);
                if (hc >= 0 && hc < plot_w) screen_text(plot_x + hc, plot_y, "H", POWER_HOFF_COL, POWER_CARD_BG);
            }
        }
        if (pixel && power_cursor >= 0 && power_cursor < plot_w)
            screen_fill_px(px0 + power_cursor * cw + cw / 2, py0, 1, ph, POWER_CUR_COL);
    }

    int axis_row = graph_top + graph_rows - 1;
    for (int t = 0; t <= 4; t++) {
        char xlbl[24];
        if (t == 4) snprintf(xlbl, sizeof xlbl, "%s", _("Now"));
        else power_fmt_ts(start_ts + (span_sec * t) / 4, span_sec > 86400, xlbl, sizeof xlbl);
        int lw = ui_cells(xlbl);
        int tx = plot_x + (t * (plot_w - 1)) / 4 - (t == 4 ? lw - 1 : (t == 0 ? 0 : lw / 2));
        if (tx < plot_x) tx = plot_x;
        if (tx + lw > card_x + card_w - 1) tx = card_x + card_w - 1 - lw;
        screen_text(tx, axis_row, xlbl, DIM, POWER_CARD_BG);
    }
}

struct power_kv {
    const char *k;
    char v[160];
    uint32_t col;
};

static void power_kv_set(struct power_kv *dst, int *n, const char *k, uint32_t col, const char *fmt, ...)
{
    struct power_kv *e = &dst[(*n)++];
    e->k = k;
    e->col = col;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->v, sizeof e->v, fmt, ap);
    va_end(ap);
}

static void power_draw_kv_col(int col, int top, int rows, int width, int kw, const char *title,
                              const struct power_kv *a, int na, const struct power_kv *b, int nb)
{
    ui_kv_draw(&(struct ui_kv_row){ .value = title, .kind = UI_KV_HEADING },
               (struct ui_rect){ col, top, width, 1 }, FG, BG, NULL);
    for (int r = 0; r < rows - 1; r++) {
        int idx = r + power_detail_scroll;
        const struct power_kv *e = idx < na ? &a[idx] : (b && idx - na < nb ? &b[idx - na] : NULL);
        if (!e) continue;
        char lbl[64];
        screen_text(col, top + 1 + r, ui_pad(lbl, sizeof lbl, e->k, kw), DIM, BG);
        screen_text(col + kw + 1, top + 1 + r, e->v, e->col, BG);
    }
}

static void power_draw_details(int cols, int det_top, int det_rows, const struct bat_device *sel_bat)
{
    char eta[48];
    power_format_eta(sel_bat, eta, sizeof eta);
    struct power_kv g1[7], g2[6], g3[6];
    int n1 = 0, n2 = 0, n3 = 0;

    if (sel_bat->is_offline_pack && sel_bat->last_seen_ts > 0) {
        char ls[24];
        power_fmt_ts(sel_bat->last_seen_ts, 1, ls, sizeof ls);
        power_kv_set(g1, &n1, _("State"), POWER_WARN_COL, _("Removed (last in %.24s at %.20s)"), sel_bat->name, ls);
    } else {
        power_kv_set(g1, &n1, _("State"), FG, "%.40s%.40s", power_state_label(sel_bat->status), eta);
    }
    power_kv_set(g1, &n1, sel_bat->is_offline_pack ? _("Last charge") : _("Current charge"), FG,
                 "%d.%d%%", sel_bat->capacity_decipct / 10, sel_bat->capacity_decipct % 10);
    if (sel_bat->health_pct > 0)
        power_kv_set(g1, &n1, _("Health"), sel_bat->health_pct >= 80.0 ? POWER_GOOD_COL :
                     sel_bat->health_pct >= 60.0 ? POWER_WARN_COL : POWER_LOW_COL, "%.1f%%", sel_bat->health_pct);
    else power_kv_set(g1, &n1, _("Health"), DIM, "%s", _("not reported"));
    if (sel_bat->cycles > 0) power_kv_set(g1, &n1, _("Charge cycles"), FG, "%d", sel_bat->cycles);
    else power_kv_set(g1, &n1, _("Charge cycles"), DIM, "%s", _("not reported"));
    power_kv_set(g1, &n1, _("Vendor / Model"), FG, "%.32s %.44s",
                 sel_bat->vendor[0] ? sel_bat->vendor : "—", sel_bat->model[0] ? sel_bat->model : "");
    power_kv_set(g1, &n1, _("Serial / Type"), FG, "%.44s (%.24s)",
                 sel_bat->serial[0] ? sel_bat->serial : "—", sel_bat->technology[0] ? sel_bat->technology : _("Li-ion"));

    if (!sel_bat->is_offline_pack && sel_bat->power_w >= 0)
        power_kv_set(g2, &n2, _("Power rate"), FG, "%.2f W", sel_bat->power_w);
    else power_kv_set(g2, &n2, _("Power rate"), DIM, "%s", sel_bat->is_offline_pack ? _("offline") : _("not reported"));
    if (sel_bat->voltage_v > 0 && sel_bat->voltage_design_v > 0)
        power_kv_set(g2, &n2, _("Voltage"), FG, _("%.2f V (design %.2f V)"), sel_bat->voltage_v, sel_bat->voltage_design_v);
    else if (sel_bat->voltage_v > 0) power_kv_set(g2, &n2, _("Voltage"), FG, "%.2f V", sel_bat->voltage_v);
    else if (sel_bat->voltage_design_v > 0) power_kv_set(g2, &n2, _("Voltage"), DIM, _("design %.2f V"), sel_bat->voltage_design_v);
    else power_kv_set(g2, &n2, _("Voltage"), DIM, "%s", _("not reported"));
    const double energy[] = { sel_bat->energy_now_wh, sel_bat->energy_full_wh, sel_bat->energy_design_wh };
    static const char *const energy_labels[] = { N_("Remaining energy"), N_("Last full charge"), N_("Design capacity") };
    for (size_t i = 0; i < sizeof energy / sizeof *energy; i++)
        if (energy[i] > 0 || (i == 0 && energy[i] == 0)) power_kv_set(g2, &n2, _(energy_labels[i]), FG, "%.2f Wh", energy[i]);
        else power_kv_set(g2, &n2, _(energy_labels[i]), DIM, "%s", _("not reported"));

    if (sel_bat->temp_c > -100.0)
        power_kv_set(g3, &n3, _("Temperature"), sel_bat->temp_c >= 45.0 ? POWER_WARN_COL : FG, "%.1f °C", sel_bat->temp_c);
    else power_kv_set(g3, &n3, _("Temperature"), DIM, "%s", _("not reported"));
    if (power_ac.online && power_ac.voltage_v > 0 && power_ac.current_a > 0)
        power_kv_set(g3, &n3, _("AC adapter"), POWER_GOOD_COL, _("Online (%.1f V, %.2f A)"), power_ac.voltage_v, power_ac.current_a);
    else power_kv_set(g3, &n3, _("AC adapter"), power_ac.online ? POWER_GOOD_COL : FG, "%s",
                      power_ac.online ? _("Online") : _("Offline"));
    if (sel_bat->has_start_thresh || sel_bat->has_end_thresh) {
        power_kv_set(g3, &n3, _("Charge limits"), FG, _("start %d%%, stop %d%%"),
                     sel_bat->start_thresh, sel_bat->has_end_thresh ? sel_bat->end_thresh : 100);
    } else if (bat_charge_control_kind(sel_bat) == BAT_CTL_SW_BEHAVIOUR) {
        int si = power_charge_slot_for(sel_bat);
        int eff_end = (si >= 0 && power_charge.slots[si].actual_end > 0)
                      ? power_charge.slots[si].actual_end : (rc_bat_end >= 20 ? rc_bat_end : 100);
        int eff_start = (rc_bat_start >= 0 && rc_bat_start < eff_end) ? rc_bat_start : bat_default_start(eff_end);
        const char *mode = sel_bat->charge_behaviour == BAT_BEHAV_INHIBIT ? _("inhibited") : _("auto");
        if (eff_end < 100)
            power_kv_set(g3, &n3, _("Charge limits"), FG, _("software %d%%–%d%% (%s, while running)"), eff_start, eff_end, mode);
        else power_kv_set(g3, &n3, _("Charge limits"), FG, _("software (%s, no cap)"), mode);
    } else if (rc_bat_start >= 0 || rc_bat_end >= 0) {
        power_kv_set(g3, &n3, _("Charge limits"), DIM, _("saved %d%%–%d%% (applied on insert)"),
                     rc_bat_start >= 0 ? rc_bat_start : 0, rc_bat_end > 0 ? rc_bat_end : 100);
    } else {
        power_kv_set(g3, &n3, _("Charge limits"), DIM, "%s", _("not exposed by firmware"));
    }
    if (npower_handoffs > 0) {
        char h[256];
        power_format_handoff(&power_handoffs[npower_handoffs - 1], h, sizeof h);
        power_kv_set(g3, &n3, _("Last handoff"), POWER_HOFF_COL, "%s", h);
    } else {
        power_kv_set(g3, &n3, _("Last handoff"), DIM, "%s", _("none in window"));
    }
    power_kv_set(g3, &n3, _("Pack ID"), DIM, "%.44s", sel_bat->pack_id);

    int right = cols >= 108 ? (n2 > n3 ? n2 : n3) : n2 + n3;
    int lines = n1 > right ? n1 : right;
    power_detail_max = lines > det_rows - 1 ? lines - (det_rows - 1) : 0;
    if (power_detail_scroll > power_detail_max) power_detail_scroll = power_detail_max;
    int wide = cols >= 108, width = wide ? (cols - 6) / 3 : (cols - 5) / 2;
    power_draw_kv_col(2, det_top, det_rows, width, wide ? 17 : 16, _("Battery & Health"), g1, n1, NULL, 0);
    power_draw_kv_col(3 + width, det_top, det_rows, width, 17, wide ? _("Energy") : _("Energy & Handoff"),
                      g2, n2, wide ? NULL : g3, wide ? 0 : n3);
    if (wide) power_draw_kv_col(2 + 2 * (width + 1), det_top, det_rows, width, 16, _("Thresholds & Handoff"), g3, n3, NULL, 0);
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

static void power_curves_refresh(int explicit)
{
    power_refresh_devices();
    power_load_selected_history();
    if (explicit) set_notice(_("Battery readings refreshed."));
}

static int power_curves_pointer(const struct ui_input *in)
{
    const struct ui_pointer ptr = in->pointer;
    enum ui_pointer_kind kind = in->pointer_kind;
    if (!ptr.event) return 0;
    if (kind == UI_POINTER_SCROLL && ptr.event->wheel) {
        int next = base_clamp(power_detail_scroll - ptr.event->wheel, 0, power_detail_max);
        if (next == power_detail_scroll) return 0;
        power_detail_scroll = next;
        return 1;
    }
    if (ptr.hit == PHIT_GRAPH) {
        int nc;
        if (kind == UI_POINTER_PRESS && ptr.event->button == BTN_RIGHT) nc = -1;
        else if (kind == UI_POINTER_CLICK || kind == UI_POINTER_DOUBLE ||
                 (kind == UI_POINTER_MOTION && (ptr.event->buttons & 1))) nc = ptr.event->col - power_plot_x;
        else return 0;
        if (nc == power_cursor) return 0;
        power_cursor = nc;
        return 1;
    }
    if (kind != UI_POINTER_CLICK && kind != UI_POINTER_DOUBLE) return 0;
    if (ptr.hit >= PHIT_DEV && ptr.hit < PHIT_DEV + npower_devs) {
        power_sel_dev = ptr.hit - PHIT_DEV; power_cursor = -1; power_load_selected_history();
    } else if (ptr.hit == PHIT_MODE || ptr.hit == PHIT_MODE + 1) power_mode = ptr.hit - PHIT_MODE;
    else if (ptr.hit >= PHIT_SPAN && ptr.hit < PHIT_SPAN + NPSPANS) {
        power_span = ptr.hit - PHIT_SPAN; power_load_selected_history();
    } else if (ptr.hit == PHIT_REFRESH) power_curves_refresh(1);
    else if (ptr.hit == PHIT_COPY) power_copy_report();
    else return 0;
    return 1;
}

static int power_curves_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)why; (void)fds; (void)n; (void)arg;
    power_curves_refresh(0);
    return UI_APP_REDRAW;
}

static int power_curves_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    int key = in->key, act = in->action;
    if (key == K_SHOWN) return power_curves_wake(app, UI_WAKE_SIGNAL, NULL, 0, arg);
    if (key == K_POINTER) {
        if (in->pointer.event && settings_back_clicked(in->pointer.event)) return UI_APP_BACK;
        return power_curves_pointer(in) ? UI_APP_REDRAW : UI_APP_TAKEN;
    }
    if (act == ACT_CANCEL || act == ACT_HELP) return UI_APP_PASS;
    if (act == ACT_COPY) { power_copy_report(); return UI_APP_REDRAW; }
    if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) key = '\t';
    else if ((act != ACT_NONE && act != ACT_DELETE) ||
             (key >= ' ' && key < 0x7f && (in->mods & (KEYS_ALT | KEYS_META)))) return UI_APP_TAKEN;

    int plot_w = screen_cols() - 14;
    if (plot_w < 10) plot_w = 10;
    if (key == 'm' || key == 'M') power_mode = !power_mode;
    else if ((key >= '1' && key <= '6') || (key > 0 && key < 0x80 && strchr("-[]+=", key))) {
        int next = key >= '1' && key <= '6' ? key - '1' : power_span + (key == '-' || key == '[' ? -1 : 1);
        power_span = (next + NPSPANS) % NPSPANS;
        power_load_selected_history();
    } else if (key == '\t' && npower_devs > 1) {
        power_sel_dev = (power_sel_dev + (act == ACT_PREV_FIELD ? npower_devs - 1 : 1)) % npower_devs;
        power_cursor = -1;
        power_load_selected_history();
    } else if (key == K_LEFT || key == K_RIGHT) {
        int next = power_cursor < 0 ? (key == K_LEFT ? plot_w - 1 : 0) : power_cursor + (key == K_LEFT ? -1 : 1);
        if (next < 0 || next >= plot_w) return UI_APP_TAKEN;
        power_cursor = next;
    } else if ((key == K_DEL || key == '0') && power_cursor >= 0) power_cursor = -1;
    else if (key == K_UP && power_detail_scroll > 0) power_detail_scroll--;
    else if (key == K_DOWN && power_detail_scroll < power_detail_max) power_detail_scroll++;
    else if (key == 'r' || key == 'R') power_curves_refresh(1);
    else return UI_APP_TAKEN;
    return UI_APP_REDRAW;
}

static void power_curves_page(void)
{
    power_refresh_devices();
    if (power_sel_dev >= npower_devs) power_sel_dev = 0;
    power_cursor = -1;
    power_detail_scroll = 0;
    notice[0] = '\0';
    power_load_selected_history();
    struct ui_app app = { .custom_frame = 1, .esc_back = 1, .timeout_ms = 5000,
                          .on_frame = power_curves_frame, .on_input = power_curves_input,
                          .on_wake = power_curves_wake, .on_help = pick_wrap_help };
    if (ui_app_run(&app) == UI_APP_QUIT) closing = 1;
    else if (!closing) notice[0] = '\0';
}
