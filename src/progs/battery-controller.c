/* Dependency-free, clock-injectable port of ChromiumOS powerd's
 * ChargeHistory and AdaptiveChargingController.
 *
 * See battery-controller.h for API contracts and upstream references. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "battery-controller.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- Feature names in bat_ctrl_features() order (static, immutable) ---- */

/* N10(F, d): F(d0) .. F(d9), for a leading digit d (empty for 0..9). */
#define N10(F, d) F(d##0) F(d##1) F(d##2) F(d##3) F(d##4) F(d##5) F(d##6) F(d##7) F(d##8) F(d##9)
#define FEAT_EVENT(n) "ChargeEventHistoryDuration" #n, "ChargeEventHistoryStartTime" #n,
#define FEAT_DAY(n) "DailySummaryHoldTimeOnAc" #n, "DailySummaryTimeFullOnAc" #n, "DailySummaryTimeOnAc" #n,

static const char *const k_feature_names[] = {
    "TimeOfTheDay", "DayOfWeek", "DayOfMonth", "DeviceMode", "BatteryPercentage", "IsCharging",
    "ScreenBrightnessPercent", "Reason", "RatioTimeFullCharge", "ChargeEventHistorySize",
    N10(FEAT_EVENT, ) N10(FEAT_EVENT, 1) N10(FEAT_EVENT, 2) N10(FEAT_EVENT, 3) N10(FEAT_EVENT, 4)
    "DailySummarySize",
    N10(FEAT_DAY, ) N10(FEAT_DAY, 1) N10(FEAT_DAY, 2)
};
_Static_assert(sizeof k_feature_names / sizeof k_feature_names[0] == BAT_CTRL_FEATURE_COUNT,
               "one name per feature: 50 charge events and 30 days");

#undef N10
#undef FEAT_EVENT
#undef FEAT_DAY

/* ---- Pure time helpers ---- */

/* Floor toward -infinity to a multiple of step (step > 0). */
static int64_t floor_multiple_i64(int64_t v, int64_t step)
{
    int64_t r = v % step;
    if (r < 0)
        r += step;
    return v - r;
}

/* Upstream base::TimeDelta::FloorToMultiple uses truncation toward zero
 * (C++ delta - (delta % interval)) for durations; keep floor-toward-zero for
 * durations and floor-toward-neg-inf for epoch timestamps. For non-negative
 * values both agree; for negative durations (e.g., backward wall jumps),
 * truncation toward zero matches base::TimeDelta::FloorToMultiple exactly. */
static int64_t trunc_multiple_i64(int64_t v, int64_t step)
{
    return v - (v % step);
}

/* Floor a double duration (seconds) toward zero to a 15-min multiple. */
static int64_t floor_interval_double(double sec)
{
    if (!isfinite(sec))
        return 0;
    double buckets = trunc(sec / (double)BAT_CTRL_INTERVAL_SEC);
    if (buckets > (double)(INT64_MAX / BAT_CTRL_INTERVAL_SEC))
        return (INT64_MAX / BAT_CTRL_INTERVAL_SEC) * BAT_CTRL_INTERVAL_SEC;
    if (buckets < (double)(INT64_MIN / BAT_CTRL_INTERVAL_SEC))
        return (INT64_MIN / BAT_CTRL_INTERVAL_SEC) * BAT_CTRL_INTERVAL_SEC;
    return (int64_t)buckets * BAT_CTRL_INTERVAL_SEC;
}

int64_t bat_hist_floor_sec(int64_t sec)
{
    return floor_multiple_i64(sec, BAT_CTRL_INTERVAL_SEC);
}

int64_t bat_hist_utc_midnight(int64_t wall_sec)
{
    return floor_multiple_i64(wall_sec, BAT_CTRL_DAY_SEC);
}

bool bat_hist_check_clock_step(int64_t now_wall_sec,
                               int64_t wall_elapsed_sec,
                               double boot_elapsed_sec,
                               int64_t *corrected_start_wall_sec)
{
    int64_t dur = trunc_multiple_i64(wall_elapsed_sec, BAT_CTRL_INTERVAL_SEC);
    int64_t ticks_dur = floor_interval_double(boot_elapsed_sec);
    int64_t diff = dur >= ticks_dur ? dur - ticks_dur : ticks_dur - dur;
    if (diff > BAT_CTRL_INTERVAL_SEC) {
        if (corrected_start_wall_sec)
            *corrected_start_wall_sec = bat_hist_floor_sec(now_wall_sec) - ticks_dur;
        return true;
    }
    return false;
}

/* ---- Internal ChargeHistory helpers ---- */

enum hist_day_field {
    HIST_FIELD_ON_AC = 0,
    HIST_FIELD_FULL,
    HIST_FIELD_HOLD,
    HIST_FIELDS,
};

static int64_t *day_field_ptr(struct bat_daily_summary *d, enum hist_day_field f)
{
    switch (f) {
    case HIST_FIELD_FULL:  return &d->time_full_on_ac_sec;
    case HIST_FIELD_HOLD:  return &d->hold_time_on_ac_sec;
    default:               return &d->time_on_ac_sec;
    }
}

static int64_t *hist_total_ptr(struct bat_charge_history *h, enum hist_day_field f)
{
    switch (f) {
    case HIST_FIELD_FULL:  return &h->duration_full_on_ac_sec;
    case HIST_FIELD_HOLD:  return &h->hold_duration_on_ac_sec;
    default:               return &h->duration_on_ac_sec;
    }
}

/* Add (sign 1) or remove (sign -1) a day's durations to the running totals. */
static void hist_add_day_totals(struct bat_charge_history *h, struct bat_daily_summary *d, int sign)
{
    for (int f = 0; f < HIST_FIELDS; f++)
        *hist_total_ptr(h, f) += sign * *day_field_ptr(d, f);
}

/* Remove oldest daily summaries strictly older than wall_sec - kRetentionDays.
 * Matches ChargeHistory::RemoveOldChargeDays (note: upstream iterates rbegin
 * due to a bug when entries are sorted ascending; here we always remove all
 * entries strictly older than cutoff so old days are pruned properly). */
static void hist_remove_old_days(struct bat_charge_history *h, int64_t wall_sec)
{
    int64_t cutoff = wall_sec - BAT_CTRL_RETENTION_SEC;
    size_t dst = 0;
    for (size_t i = 0; i < h->day_count; i++) {
        if (h->days[i].day_utc_sec < cutoff)
            hist_add_day_totals(h, &h->days[i], -1);
        else
            h->days[dst++] = h->days[i];
    }
    h->day_count = dst;
    for (int f = 0; f < HIST_FIELDS; f++) {
        if (*hist_total_ptr(h, f) < 0)
            *hist_total_ptr(h, f) = 0;
    }
}

/* Find `key` in an ascending array of *count elements of elem_size bytes that
 * each begin with an int64_t key, or insert a zeroed element with that key.
 * When the array already holds cap elements, the oldest (first) is dropped
 * and copied to *dropped (if not NULL), unless the new key would itself be
 * the oldest: then nothing changes and NULL is returned. */
static void *sorted_find_or_insert(void *arr, size_t *count, size_t cap, size_t elem_size,
                                   int64_t key, void *dropped)
{
    unsigned char *a = arr;
    size_t pos = 0;
    while (pos < *count && *(const int64_t *)(a + pos * elem_size) < key)
        pos++;
    if (pos < *count && *(const int64_t *)(a + pos * elem_size) == key)
        return a + pos * elem_size;

    if (*count >= cap) {
        if (pos == 0)
            return NULL;
        if (dropped)
            memcpy(dropped, a, elem_size);
        memmove(a, a + elem_size, --*count * elem_size);
        pos--;
    }
    memmove(a + (pos + 1) * elem_size, a + pos * elem_size, (*count - pos) * elem_size);
    memset(a + pos * elem_size, 0, elem_size);
    *(int64_t *)(a + pos * elem_size) = key;
    ++*count;
    return a + pos * elem_size;
}

/* Find or insert a day entry in sorted order. If full, drops the oldest day
 * (and its durations from the totals); NULL when the day is older than
 * everything a full table holds. */
static struct bat_daily_summary *hist_get_or_insert_day(struct bat_charge_history *h,
                                                        int64_t day_utc_sec)
{
    struct bat_daily_summary dropped = {0};
    struct bat_daily_summary *d = sorted_find_or_insert(h->days, &h->day_count,
                                                        sizeof h->days / sizeof h->days[0],
                                                        sizeof h->days[0], day_utc_sec, &dropped);
    hist_add_day_totals(h, &dropped, -1);
    return d;
}

/* Matches ChargeHistory::AddZeroDurationChargeDays without its pruning:
 * appends zero-filled days from (latest + 1 day) through today's UTC midnight
 * (or just today if empty), bounded to the retention window so huge forward
 * jumps don't loop forever. */
static void hist_fill_days(struct bat_charge_history *h, int64_t wall_sec)
{
    int64_t today = bat_hist_utc_midnight(wall_sec);
    int64_t min_day = bat_hist_utc_midnight(wall_sec - BAT_CTRL_RETENTION_SEC);
    int64_t date = today;

    if (h->day_count > 0) {
        date = h->days[h->day_count - 1].day_utc_sec + BAT_CTRL_DAY_SEC;
        if (date < min_day)
            date = min_day;
    }
    for (; date <= today; date += BAT_CTRL_DAY_SEC)
        (void)hist_get_or_insert_day(h, date);
}

/* Matches ChargeHistory::AddZeroDurationChargeDays (fill, then prune). */
static void hist_add_zero_days(struct bat_charge_history *h, int64_t wall_sec)
{
    hist_fill_days(h, wall_sec);
    hist_remove_old_days(h, wall_sec);
}

/* Matches ChargeHistory::RecordDurations: distributes [start_wall_sec, wall_sec]
 * across UTC days, floors each day's accumulated duration to 15 min, clamps to
 * 1 day, and keeps running totals in sync. */
static void hist_record_durations(struct bat_charge_history *h,
                                  enum hist_day_field field,
                                  int64_t start_wall_sec,
                                  int64_t wall_sec)
{
    if (start_wall_sec >= wall_sec)
        return;

    int64_t min_day = bat_hist_utc_midnight(wall_sec - BAT_CTRL_RETENTION_SEC);
    int64_t date = bat_hist_utc_midnight(start_wall_sec);
    if (date < min_day)
        date = min_day;

    int64_t *total = hist_total_ptr(h, field);
    while (date < wall_sec) {
        struct bat_daily_summary *d = hist_get_or_insert_day(h, date);
        if (d) {
            int64_t tomorrow = date + BAT_CTRL_DAY_SEC;
            int64_t s = start_wall_sec > date ? start_wall_sec : date;
            int64_t e = tomorrow > wall_sec ? wall_sec : tomorrow;
            int64_t dur = e > s ? e - s : 0;

            int64_t *slot = day_field_ptr(d, field);
            *total -= *slot;
            int64_t updated = bat_hist_floor_sec(*slot + dur);
            if (updated < 0)
                updated = 0;
            if (updated > BAT_CTRL_DAY_SEC)
                updated = BAT_CTRL_DAY_SEC;
            *slot = updated;
            *total += *slot;
        }
        date += BAT_CTRL_DAY_SEC;
    }
}

/* Remove any completed charge event matching start_wall_sec. */
static void hist_erase_event_at(struct bat_charge_history *h, int64_t start_wall_sec)
{
    for (size_t i = 0; i < h->event_count; i++) {
        if (h->events[i].start_wall_sec == start_wall_sec) {
            memmove(&h->events[i], &h->events[i + 1],
                    (h->event_count - i - 1) * sizeof(h->events[0]));
            h->event_count--;
            return;
        }
    }
}

/* Matches ChargeHistory::RemoveOldChargeEvents: caps completed events to 50
 * (or 49 while an AC session is active) and drops events whose end time is
 * strictly before wall_sec - kRetentionDays. */
static void hist_remove_old_events(struct bat_charge_history *h, int64_t wall_sec)
{
    size_t max_ev = BAT_CTRL_MAX_CHARGE_EVENTS;
    if (h->has_ac_connect)
        max_ev--;

    if (h->event_count > max_ev) {
        size_t drop = h->event_count - max_ev;
        memmove(&h->events[0], &h->events[drop],
                max_ev * sizeof(h->events[0]));
        h->event_count = max_ev;
    }

    int64_t cutoff = wall_sec - BAT_CTRL_RETENTION_SEC;
    size_t dst = 0;
    for (size_t i = 0; i < h->event_count; i++) {
        if (h->events[i].start_wall_sec + h->events[i].duration_sec >= cutoff)
            h->events[dst++] = h->events[i];
    }
    h->event_count = dst;
}

/* Insert or overwrite a completed event in ascending start_wall_sec order. */
static void hist_put_event(struct bat_charge_history *h,
                           int64_t start_wall_sec,
                           int64_t duration_sec)
{
    struct bat_charge_event *e = sorted_find_or_insert(h->events, &h->event_count, BAT_CTRL_MAX_CHARGE_EVENTS,
                                                       sizeof h->events[0], start_wall_sec, NULL);
    if (e)
        e->duration_sec = bat_hist_floor_sec(duration_sec < 0 ? 0 : duration_sec);
}

/* Matches ChargeHistory::DurationForDay (used when projecting active session
 * durations onto daily summaries for feature extraction). */
static int64_t hist_duration_for_day(bool active,
                                     int64_t start_wall_sec,
                                     int64_t day_start_sec,
                                     int64_t now_wall_sec)
{
    int64_t day_end = day_start_sec + BAT_CTRL_DAY_SEC;
    if (!active || start_wall_sec > day_end)
        return 0;

    int64_t now = bat_hist_floor_sec(now_wall_sec);
    int64_t end = now < day_end ? now : day_end;
    int64_t start = start_wall_sec > day_start_sec ? start_wall_sec : day_start_sec;
    return end > start ? end - start : 0;
}

/* Completed duration plus, while the interval is still open, the boot-clock
 * time since it started (and its carried-over offset), floored to the
 * history's interval and clamped at zero. */
static int64_t hist_active_duration_sec(int64_t base_sec, bool active, double boot_sec,
                                        double start_boot_sec, double boot_offset_sec)
{
    double total = (double)base_sec;
    if (active) {
        double add = (boot_sec - start_boot_sec) + boot_offset_sec;
        if (add > 0.0)
            total += add;
    }
    int64_t floored = floor_interval_double(total);
    return floored > 0 ? floored : 0;
}

/* Open (on) or close (off, all zero) the active AC, full-charge and hold
 * intervals: start wall time, start boot time and carried-over boot offset. */
static void hist_set_ac(struct bat_charge_history *h, bool on, int64_t wall, double boot, double offset)
{
    h->has_ac_connect = on;
    h->ac_connect_wall_sec = wall;
    h->ac_connect_boot_sec = boot;
    h->ac_connect_boot_offset_sec = offset;
}

static void hist_set_full(struct bat_charge_history *h, bool on, int64_t wall, double boot, double offset)
{
    h->has_full_charge = on;
    h->full_charge_wall_sec = wall;
    h->full_charge_boot_sec = boot;
    h->full_charge_boot_offset_sec = offset;
}

static void hist_set_hold(struct bat_charge_history *h, bool on, int64_t wall, double boot)
{
    h->has_hold_charge = on;
    h->hold_charge_wall_sec = wall;
    h->hold_charge_boot_sec = boot;
}

/* Matches ChargeHistory::UpdateHistory (AC connect/disconnect transitions). */
static void hist_update_ac_transition(struct bat_charge_history *h,
                                      bool ac_connected,
                                      int64_t wall_sec,
                                      double boot_sec)
{
    h->ac_connected = ac_connected;

    if (ac_connected) {
        if (h->has_ac_connect)
            return;

        hist_set_ac(h, true, bat_hist_floor_sec(wall_sec), boot_sec, 0.0);
        /* Overwrite any existing completed event colliding on the same 15-min bucket. */
        hist_erase_event_at(h, h->ac_connect_wall_sec);
        hist_remove_old_events(h, wall_sec);
        return;
    }

    if (!h->has_ac_connect)
        return;

    if (h->has_full_charge)
        hist_record_durations(h, HIST_FIELD_FULL, h->full_charge_wall_sec, wall_sec);
    if (h->has_hold_charge)
        hist_record_durations(h, HIST_FIELD_HOLD, h->hold_charge_wall_sec, wall_sec);
    hist_record_durations(h, HIST_FIELD_ON_AC, h->ac_connect_wall_sec, wall_sec);
    hist_set_full(h, false, 0, 0.0, 0.0);
    hist_set_hold(h, false, 0, 0.0);

    /* The session becomes a completed event of its floored boot-clock length. */
    int64_t start_wall = h->ac_connect_wall_sec;
    int64_t ticks_dur = hist_active_duration_sec(0, true, boot_sec, h->ac_connect_boot_sec,
                                                 h->ac_connect_boot_offset_sec);
    hist_set_ac(h, false, 0, 0.0, 0.0);
    hist_put_event(h, start_wall, ticks_dur);
    hist_remove_old_events(h, wall_sec);
}

/* ---- Public ChargeHistory API ---- */

void bat_hist_init(struct bat_charge_history *h)
{
    if (!h)
        return;
    memset(h, 0, sizeof(*h));
}

/* Apply the clock-step rule to one open interval: move its start wall time
 * to the corrected value when the wall clock stepped. True if it moved. */
static bool hist_fix_start(int64_t *start_wall, double start_boot, double boot_offset,
                           int64_t wall_sec, double boot_sec)
{
    int64_t corrected = 0;
    if (!bat_hist_check_clock_step(wall_sec, bat_hist_floor_sec(wall_sec) - *start_wall,
                                   (boot_sec - start_boot) + boot_offset, &corrected))
        return false;
    *start_wall = corrected;
    return true;
}

void bat_hist_check_time_change(struct bat_charge_history *h,
                                int64_t wall_sec,
                                double boot_sec)
{
    if (!h || !h->has_ac_connect)
        return;

    if (hist_fix_start(&h->ac_connect_wall_sec, h->ac_connect_boot_sec, h->ac_connect_boot_offset_sec,
                       wall_sec, boot_sec))
        hist_add_zero_days(h, wall_sec);
    if (h->has_full_charge)
        hist_fix_start(&h->full_charge_wall_sec, h->full_charge_boot_sec, h->full_charge_boot_offset_sec,
                       wall_sec, boot_sec);
    if (h->has_hold_charge)
        hist_fix_start(&h->hold_charge_wall_sec, h->hold_charge_boot_sec, 0.0, wall_sec, boot_sec);
}

void bat_hist_update(struct bat_charge_history *h,
                     const struct bat_ctrl_power *power,
                     bool adaptive_delaying_charge,
                     int64_t wall_sec,
                     double boot_sec)
{
    if (!h || !power)
        return;

    int64_t now_floored = bat_hist_floor_sec(wall_sec);
    bool first = !h->initialized;
    h->initialized = true;

    /* A full charge starts now or, on the first update, with the restored AC session. */
    if (power->ac_connected && power->battery_full && !h->has_full_charge) {
        if (first && h->has_ac_connect)
            hist_set_full(h, true, h->ac_connect_wall_sec, h->ac_connect_boot_sec,
                          h->ac_connect_boot_offset_sec);
        else
            hist_set_full(h, true, now_floored, boot_sec, 0.0);
    }

    if (first) {
        if (adaptive_delaying_charge)
            hist_set_hold(h, true, now_floored, boot_sec);
        hist_add_zero_days(h, wall_sec);
        hist_update_ac_transition(h, power->ac_connected, wall_sec, boot_sec);
        hist_remove_old_events(h, wall_sec);
        return;
    }

    if (adaptive_delaying_charge && !h->has_hold_charge) {
        hist_set_hold(h, true, now_floored, boot_sec);
    } else if (!adaptive_delaying_charge && h->has_hold_charge) {
        hist_record_durations(h, HIST_FIELD_HOLD, h->hold_charge_wall_sec, wall_sec);
        hist_set_hold(h, false, 0, 0.0);
    }

    bat_hist_check_time_change(h, wall_sec, boot_sec);
    hist_add_zero_days(h, wall_sec);

    if (power->ac_connected != h->ac_connected)
        hist_update_ac_transition(h, power->ac_connected, wall_sec, boot_sec);
}

void bat_hist_enter_low_power(struct bat_charge_history *h,
                              int64_t wall_sec,
                              double boot_sec)
{
    if (!h || !h->initialized)
        return;

    bat_hist_check_time_change(h, wall_sec, boot_sec);
    int64_t now_floored = bat_hist_floor_sec(wall_sec);

    /* Record the open full and hold durations and restart them now. */
    if (h->has_full_charge) {
        hist_record_durations(h, HIST_FIELD_FULL, h->full_charge_wall_sec, wall_sec);
        hist_set_full(h, true, now_floored, boot_sec, 0.0);
    }
    if (h->has_hold_charge) {
        hist_record_durations(h, HIST_FIELD_HOLD, h->hold_charge_wall_sec, wall_sec);
        hist_set_hold(h, true, now_floored, boot_sec);
    }
}

void bat_hist_prune(struct bat_charge_history *h, int64_t wall_sec)
{
    if (!h)
        return;
    hist_remove_old_events(h, wall_sec);
    hist_remove_old_days(h, wall_sec);
}

int64_t bat_hist_time_on_ac_sec(const struct bat_charge_history *h, double boot_sec)
{
    if (!h)
        return 0;
    return hist_active_duration_sec(h->duration_on_ac_sec, h->has_ac_connect, boot_sec,
                                    h->ac_connect_boot_sec, h->ac_connect_boot_offset_sec);
}

int64_t bat_hist_time_full_on_ac_sec(const struct bat_charge_history *h, double boot_sec)
{
    if (!h)
        return 0;
    return hist_active_duration_sec(h->duration_full_on_ac_sec, h->has_full_charge, boot_sec,
                                    h->full_charge_boot_sec, h->full_charge_boot_offset_sec);
}

int64_t bat_hist_hold_time_on_ac_sec(const struct bat_charge_history *h, double boot_sec)
{
    if (!h)
        return 0;
    return hist_active_duration_sec(h->hold_duration_on_ac_sec, h->has_hold_charge, boot_sec,
                                    h->hold_charge_boot_sec, 0.0);
}

int bat_hist_days_of_history(const struct bat_charge_history *h)
{
    if (!h)
        return 0;
    return (int)h->day_count;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t va = *(const int64_t *)a;
    int64_t vb = *(const int64_t *)b;
    return (va > vb) - (va < vb);
}

int64_t bat_hist_duration_percentile_sec(const struct bat_charge_history *h,
                                         double percentile)
{
    if (!h || !isfinite(percentile) || percentile < 0.0 || percentile > 1.0)
        return INT64_MAX;
    if (h->event_count == 0 || percentile == 1.0)
        return INT64_MAX;

    int64_t sorted[BAT_CTRL_MAX_CHARGE_EVENTS];
    size_t n = h->event_count;
    for (size_t i = 0; i < n; i++)
        sorted[i] = h->events[i].duration_sec;

    qsort(sorted, n, sizeof(sorted[0]), cmp_i64);

    size_t idx = (size_t)ceil(percentile * (double)n);
    if (idx >= n)
        idx = n - 1;
    return sorted[idx];
}

void bat_hist_export(const struct bat_charge_history *h,
                     struct bat_history_snapshot *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!h)
        return;

    out->event_count = h->event_count;
    memcpy(out->events, h->events, h->event_count * sizeof(out->events[0]));
    out->has_active_session = h->has_ac_connect;
    out->active_start_wall_sec = h->has_ac_connect ? h->ac_connect_wall_sec : 0;
    out->day_count = h->day_count;
    memcpy(out->days, h->days, h->day_count * sizeof(out->days[0]));
}

int bat_hist_import(struct bat_charge_history *h,
                    const struct bat_history_snapshot *in,
                    const struct bat_ctrl_power *power,
                    bool adaptive_delaying_charge,
                    int64_t wall_sec,
                    double boot_sec)
{
    if (!h || !in || !power || wall_sec < 0 || !isfinite(boot_sec))
        return -1;

    if (in->event_count > BAT_CTRL_MAX_CHARGE_EVENTS || in->day_count > sizeof(in->days) / sizeof(in->days[0]))
        return -1;

    /* Validate completed events: non-negative start and duration, strictly
     * increasing start times, and reasonable bounds. */
    for (size_t i = 0; i < in->event_count; i++) {
        int64_t st = in->events[i].start_wall_sec;
        int64_t dur = in->events[i].duration_sec;
        if (st < 0 || dur < 0 || dur > BAT_CTRL_RETENTION_SEC * 2 ||
            (i > 0 && st <= in->events[i - 1].start_wall_sec))
            return -1;
    }

    if (in->has_active_session && in->active_start_wall_sec < 0)
        return -1;

    /* Validate daily summaries: UTC midnight aligned, strictly increasing,
     * each duration in [0, 86400]. */
    for (size_t i = 0; i < in->day_count; i++) {
        struct bat_daily_summary d = in->days[i];
        if (d.day_utc_sec < 0 || (d.day_utc_sec % BAT_CTRL_DAY_SEC) != 0 ||
            (i > 0 && d.day_utc_sec <= in->days[i - 1].day_utc_sec))
            return -1;
        for (int f = 0; f < HIST_FIELDS; f++) {
            if (*day_field_ptr(&d, f) < 0 || *day_field_ptr(&d, f) > BAT_CTRL_DAY_SEC)
                return -1;
        }
    }

    struct bat_charge_history tmp;
    bat_hist_init(&tmp);

    int64_t cutoff = wall_sec - BAT_CTRL_RETENTION_SEC;
    for (size_t i = 0; i < in->event_count; i++) {
        int64_t st = bat_hist_floor_sec(in->events[i].start_wall_sec);
        int64_t dur = bat_hist_floor_sec(in->events[i].duration_sec);
        if (st + dur < cutoff)
            continue;
        hist_put_event(&tmp, st, dur);
    }

    for (size_t i = 0; i < in->day_count; i++) {
        struct bat_daily_summary d = in->days[i], *dst;
        if (d.day_utc_sec < cutoff || !(dst = hist_get_or_insert_day(&tmp, d.day_utc_sec)))
            continue;
        for (int f = 0; f < HIST_FIELDS; f++)
            *day_field_ptr(dst, f) = bat_hist_floor_sec(*day_field_ptr(&d, f));
        hist_add_day_totals(&tmp, dst, 1);
    }

    /* Upstream Init: drop future incomplete session; restore active session
     * only if AC is currently connected. */
    if (in->has_active_session &&
        in->active_start_wall_sec <= wall_sec &&
        power->ac_connected) {
        int64_t st = bat_hist_floor_sec(in->active_start_wall_sec);
        hist_set_ac(&tmp, true, st, boot_sec, (double)(wall_sec - st));
        hist_erase_event_at(&tmp, st);
    }

    /* Finalize via normal init path (zero-fills days through today, sets
     * full/hold start, prunes to 50/49 events and 30 days). */
    bat_hist_update(&tmp, power, adaptive_delaying_charge, wall_sec, boot_sec);
    *h = tmp;
    return 0;
}

/* ---- Internal AdaptiveChargingController helpers ---- */

/* A finite value in [0.0, 1.0]. */
static bool unit_interval(double v)
{
    return isfinite(v) && v >= 0.0 && v <= 1.0;
}

static bool config_valid(const struct bat_ctrl_config *cfg)
{
    return cfg && cfg->hold_percent > 0 && cfg->hold_percent < 100 &&
           cfg->hold_delta_percent >= 0 && cfg->hold_delta_percent < 100 &&
           cfg->hold_percent - cfg->hold_delta_percent >= 0 &&
           unit_interval(cfg->min_probability) && unit_interval(cfg->max_delay_percentile) &&
           cfg->min_days_history >= 0 && unit_interval(cfg->min_full_on_ac_ratio) &&
           isfinite(cfg->recheck_interval_sec) && cfg->recheck_interval_sec > 0.0;
}

/* The decision returned for a missing controller or argument: nothing to do. */
static const struct bat_ctrl_decision k_no_decision = {
    .action = BAT_CTRL_ACTION_NONE,
    .sustain_percent = -1,
    .release_at = -1.0,
    .target_full_at = -1.0,
    .recheck_at = -1.0,
};

static struct bat_ctrl_decision decision_from_ctrl(const struct bat_ctrl *c,
                                                   enum bat_ctrl_action action)
{
    return (struct bat_ctrl_decision){
        .action = action,
        .sustain_percent = (action == BAT_CTRL_ACTION_HOLD) ? c->sustain_percent : -1,
        .release_at = c->charge_alarm_running ? c->charge_alarm_at : -1.0,
        .target_full_at = !c->target_full_valid ? -1.0
                          : c->target_full_unbounded ? HUGE_VAL : c->target_full_boot_sec,
        .recheck_at = c->recheck_alarm_running ? c->recheck_alarm_at : -1.0,
    };
}

static bool ctrl_is_delaying_charge(const struct bat_ctrl *c)
{
    return c->state == BAT_CTRL_STATE_ACTIVE && c->is_sustain_set &&
           bat_ctrl_at_hold_percent(c, c->power.display_battery_pct);
}

/* Matches AdaptiveChargingController::StartRecheckAlarm. */
static void ctrl_start_recheck_alarm(struct bat_ctrl *c, double boot_sec, double delay)
{
    if (delay < 0.0)
        delay = 0.0;
    c->recheck_alarm_running = true;
    c->recheck_alarm_at = boot_sec + delay;
}

/* Matches AdaptiveChargingController::StartChargeAlarm (without slow charge). */
static void ctrl_start_charge_alarm(struct bat_ctrl *c, double boot_sec, double delay)
{
    if (delay < 0.0)
        delay = 0.0;
    c->charge_alarm_running = true;
    c->charge_alarm_at = boot_sec + delay;
    c->target_full_valid = true;
    c->target_full_unbounded = false;
    c->target_full_boot_sec = boot_sec + delay + BAT_CTRL_FINISH_CHARGING_DELAY_SEC;
}

/* Stop both alarms and drop any pending prediction request. */
static void ctrl_clear_alarms(struct bat_ctrl *c)
{
    c->recheck_alarm_running = false;
    c->recheck_alarm_at = -1.0;
    c->charge_alarm_running = false;
    c->charge_alarm_at = -1.0;
    c->prediction_requested = false;
}

/* Refresh the history's hold tracking from the controller state, once the
 * history has seen its first update. */
static void ctrl_sync_history(struct bat_ctrl *c, int64_t wall_sec, double boot_sec)
{
    if (c->history.initialized)
        bat_hist_update(&c->history, &c->power, ctrl_is_delaying_charge(c), wall_sec, boot_sec);
}

/* Clock-step check, zero-filled days through today and retention pruning,
 * once the history has seen its first update (timer tick and resume). */
static void ctrl_refresh_history(struct bat_ctrl *c, int64_t wall_sec, double boot_sec)
{
    if (!c->history.initialized)
        return;
    bat_hist_check_time_change(&c->history, wall_sec, boot_sec);
    hist_add_zero_days(&c->history, wall_sec);
    bat_hist_prune(&c->history, wall_sec);
}

/* Matches AdaptiveChargingController::StopAdaptiveCharging.
 * Returns true if hardware sustain was active and cleared (caller should RESUME). */
static bool ctrl_stop_adaptive(struct bat_ctrl *c, double boot_sec)
{
    if (c->state == BAT_CTRL_STATE_ACTIVE)
        c->state = BAT_CTRL_STATE_INACTIVE;

    if (!c->hold_end_valid) {
        c->hold_end_valid = true;
        c->hold_end_boot_sec = boot_sec;
    }

    ctrl_clear_alarms(c);

    bool was_sustain = c->is_sustain_set;
    if (c->is_sustain_set) {
        c->is_sustain_set = false;
        c->sustain_percent = -1;
    }
    return was_sustain;
}

/* Matches AdaptiveChargingController::UpdateAdaptiveChargingState.
 * Evaluates support, user enable, learning heuristic, and 96%/FULL guard.
 * Sets prediction_requested = true when upstream would invoke
 * UpdateAdaptiveCharging(reason, true). */
static void ctrl_update_state(struct bat_ctrl *c,
                              enum bat_ctrl_reason reason,
                              double boot_sec)
{
    if (c->state == BAT_CTRL_STATE_SHUTDOWN)
        return;

    c->report_charge_time =
        c->power.display_battery_pct <= (double)c->cfg.hold_percent;

    int64_t hold_sec = bat_hist_hold_time_on_ac_sec(&c->history, boot_sec);
    int64_t full_sec = bat_hist_time_full_on_ac_sec(&c->history, boot_sec);
    int64_t on_ac_sec = bat_hist_time_on_ac_sec(&c->history, boot_sec);
    double ratio = on_ac_sec > 0 ? (double)(hold_sec + full_sec) / (double)on_ac_sec : 0.0;

    if (!c->cfg.supported) {
        c->state = BAT_CTRL_STATE_NOT_SUPPORTED;
    } else if (!c->cfg.enabled) {
        c->state = BAT_CTRL_STATE_USER_DISABLED;
    } else if (bat_hist_days_of_history(&c->history) < c->cfg.min_days_history ||
               ratio < c->cfg.min_full_on_ac_ratio) {
        c->state = BAT_CTRL_STATE_HEURISTIC_DISABLED;
    } else {
        c->state = BAT_CTRL_STATE_ACTIVE;
    }

    /* 96% / FULL guard: downgrade ACTIVE to INACTIVE and skip prediction. */
    if (c->power.battery_full ||
        c->power.display_battery_pct >= BAT_CTRL_MAX_START_PERCENT) {
        if (c->state == BAT_CTRL_STATE_ACTIVE)
            c->state = BAT_CTRL_STATE_INACTIVE;
        c->started = false;
        c->prediction_requested = false;
        return;
    }

    c->prediction_requested = true;
    c->prediction_reason = reason;
}

/* ---- Public AdaptiveChargingController API ---- */

void bat_ctrl_default_config(struct bat_ctrl_config *cfg)
{
    if (!cfg)
        return;
    *cfg = (struct bat_ctrl_config){
        .supported = true,
        .enabled = true,
        .hold_percent = BAT_CTRL_DEFAULT_HOLD_PERCENT,
        .hold_delta_percent = BAT_CTRL_DEFAULT_HOLD_DELTA_PERCENT,
        .min_probability = BAT_CTRL_DEFAULT_MIN_PROBABILITY,
        .max_delay_percentile = BAT_CTRL_DEFAULT_MAX_DELAY_PERCENTILE,
        .min_days_history = BAT_CTRL_DEFAULT_MIN_DAYS_HISTORY,
        .min_full_on_ac_ratio = BAT_CTRL_DEFAULT_MIN_FULL_ON_AC_RATIO,
        .recheck_interval_sec = BAT_CTRL_DEFAULT_RECHECK_INTERVAL_SEC,
    };
}

void bat_ctrl_default_context(struct bat_ctrl_context *ctx)
{
    if (!ctx)
        return;
    *ctx = (struct bat_ctrl_context){
        .local_hour = 0,
        .local_minute = 0,
        .day_of_week = 0,
        .day_of_month = 1,
        .mode = BAT_CTRL_MODE_LAPTOP,
        .screen_brightness_pct = 0,
        .reason = BAT_CTRL_REASON_PERIODIC_LOG,
    };
}

/* The flat layout copies events and days as their int64_t fields, in order. */
_Static_assert(sizeof(struct bat_charge_event) == 2 * sizeof(int64_t) &&
                   sizeof(struct bat_daily_summary) == 4 * sizeof(int64_t),
               "history records are packed int64_t fields");

int bat_ctrl_serialize_history(const struct bat_ctrl *c,
                               int64_t *out,
                               size_t max_elems)
{
    if (!c || !out)
        return -1;

    struct bat_history_snapshot snap;
    bat_ctrl_export_history(c, &snap);

    size_t need = 5 + 2 * snap.event_count + 4 * snap.day_count;
    if (need > max_elems || need > BAT_CTRL_SERIAL_MAX_I64)
        return -1;

    size_t p = 0;
    out[p++] = BAT_CTRL_SERIAL_VERSION;
    out[p++] = snap.has_active_session ? 1 : 0;
    out[p++] = snap.active_start_wall_sec;
    out[p++] = (int64_t)snap.event_count;
    memcpy(out + p, snap.events, snap.event_count * sizeof snap.events[0]);
    p += 2 * snap.event_count;
    out[p++] = (int64_t)snap.day_count;
    memcpy(out + p, snap.days, snap.day_count * sizeof snap.days[0]);
    return (int)(p + 4 * snap.day_count);
}

int bat_ctrl_deserialize_history(struct bat_ctrl *c,
                                 const int64_t *in,
                                 size_t n_elems,
                                 const struct bat_ctrl_power *power,
                                 int64_t wall_sec,
                                 double boot_sec)
{
    if (!c || !in || !power || n_elems < 5)
        return -1;

    size_t p = 0;
    if (in[p++] != BAT_CTRL_SERIAL_VERSION)
        return -1;

    int64_t has_active = in[p++];
    if (has_active != 0 && has_active != 1)
        return -1;
    int64_t active_start = in[p++];
    int64_t ev_cnt = in[p++];
    if (ev_cnt < 0 || ev_cnt > BAT_CTRL_MAX_CHARGE_EVENTS)
        return -1;

    /* Check we have room for 2*ev_cnt + day_count slot without overflow. */
    size_t ev_words = (size_t)ev_cnt * 2;
    if (ev_words + 1 > n_elems - p)
        return -1;

    struct bat_history_snapshot snap;
    memset(&snap, 0, sizeof(snap));
    snap.has_active_session = (has_active == 1);
    snap.active_start_wall_sec = active_start;
    snap.event_count = (size_t)ev_cnt;
    memcpy(snap.events, in + p, ev_words * sizeof *in);
    p += ev_words;

    int64_t day_cnt = in[p++];
    const size_t max_days = sizeof(snap.days) / sizeof(snap.days[0]);
    if (day_cnt < 0 || (size_t)day_cnt > max_days)
        return -1;

    size_t day_words = (size_t)day_cnt * 4;
    if (day_words != n_elems - p)
        return -1;

    snap.day_count = (size_t)day_cnt;
    memcpy(snap.days, in + p, day_words * sizeof *in);

    return bat_ctrl_import_history(c, &snap, power, wall_sec, boot_sec);
}

int bat_ctrl_init(struct bat_ctrl *c, const struct bat_ctrl_config *cfg)
{
    if (!c)
        return -1;

    struct bat_ctrl_config effective;
    if (cfg)
        effective = *cfg;
    else
        bat_ctrl_default_config(&effective);

    if (!config_valid(&effective))
        return -1;

    memset(c, 0, sizeof(*c));
    c->cfg = effective;
    bat_hist_init(&c->history);
    c->sustain_percent = -1;
    c->display_percent = effective.hold_percent;
    c->recheck_alarm_at = -1.0;
    c->charge_alarm_at = -1.0;

    if (!c->cfg.supported) {
        c->cfg.enabled = false;
        c->state = BAT_CTRL_STATE_NOT_SUPPORTED;
    } else if (c->cfg.enabled) {
        c->state = BAT_CTRL_STATE_INACTIVE;
    } else {
        c->state = BAT_CTRL_STATE_USER_DISABLED;
    }
    return 0;
}

int bat_ctrl_import_history(struct bat_ctrl *c,
                            const struct bat_history_snapshot *in,
                            const struct bat_ctrl_power *power,
                            int64_t wall_sec,
                            double boot_sec)
{
    if (!c || !in || !power)
        return -1;
    int rc = bat_hist_import(&c->history, in, power,
                             ctrl_is_delaying_charge(c), wall_sec, boot_sec);
    if (rc == 0)
        c->power = *power;
    return rc;
}

void bat_ctrl_export_history(const struct bat_ctrl *c,
                             struct bat_history_snapshot *out)
{
    if (!c || !out)
        return;
    bat_hist_export(&c->history, out);
}

struct bat_ctrl_decision bat_ctrl_set_config(struct bat_ctrl *c,
                                             const struct bat_ctrl_config *cfg,
                                             int64_t wall_sec,
                                             double boot_sec)
{
    if (!c || !cfg || !config_valid(cfg))
        return k_no_decision;
    if (c->state == BAT_CTRL_STATE_SHUTDOWN)
        return decision_from_ctrl(c, BAT_CTRL_ACTION_NONE);

    /* A changed tuning value restarts a running controller; a change of the
     * effective enable (unsupported forces it off) always restarts. */
    const struct bat_ctrl_config *old = &c->cfg;
    bool restart = (cfg->hold_percent != old->hold_percent ||
                    cfg->hold_delta_percent != old->hold_delta_percent ||
                    cfg->min_probability != old->min_probability ||
                    cfg->max_delay_percentile != old->max_delay_percentile ||
                    cfg->min_days_history != old->min_days_history ||
                    cfg->min_full_on_ac_ratio != old->min_full_on_ac_ratio ||
                    cfg->recheck_interval_sec != old->recheck_interval_sec) &&
                   bat_ctrl_is_running(c);
    bool new_enabled = cfg->enabled && cfg->supported;
    if (old->enabled != new_enabled)
        restart = true;
    c->cfg = *cfg;
    c->cfg.enabled = new_enabled;
    if (!c->cfg.supported)
        c->state = BAT_CTRL_STATE_NOT_SUPPORTED;

    bool released = false;
    if (!c->cfg.enabled || restart) {
        released = ctrl_stop_adaptive(c, boot_sec);
        if (!c->cfg.enabled || c->power.ac_connected)
            ctrl_update_state(c, BAT_CTRL_REASON_PERIODIC_LOG, boot_sec);
    }
    ctrl_sync_history(c, wall_sec, boot_sec);
    return decision_from_ctrl(c, released ? BAT_CTRL_ACTION_RESUME : BAT_CTRL_ACTION_NONE);
}

struct bat_ctrl_decision bat_ctrl_on_power(struct bat_ctrl *c,
                                           const struct bat_ctrl_power *power,
                                           int64_t wall_sec,
                                           double boot_sec)
{
    if (!c || !power)
        return k_no_decision;

    bool prev_ac = c->power.ac_connected;
    c->power = *power;
    bat_hist_update(&c->history, power, ctrl_is_delaying_charge(c), wall_sec, boot_sec);

    enum bat_ctrl_action action = BAT_CTRL_ACTION_NONE;

    if (power->ac_connected && !prev_ac) {
        ctrl_update_state(c, BAT_CTRL_REASON_CHARGER_PLUGGED_IN, boot_sec);
    } else if (!power->ac_connected && prev_ac) {
        /* Unplugged: stop, and forget this plug's session timing. */
        if (ctrl_stop_adaptive(c, boot_sec))
            action = BAT_CTRL_ACTION_RESUME;
        c->target_full_valid = c->target_full_unbounded = false;
        c->hold_start_valid = c->hold_end_valid = c->charge_finished_valid = c->started = false;
        c->target_full_boot_sec = c->hold_start_boot_sec = c->hold_end_boot_sec = 0.0;
        c->charge_finished_boot_sec = 0.0;
        return decision_from_ctrl(c, action);
    }

    if (!c->started || !power->ac_connected)
        return decision_from_ctrl(c, action);

    /* Upstream OnPowerStatusUpdate lines 1355-1382: record hold start when
     * display_battery_pct reaches hold range; record charge_finished on FULL. */
    if (bat_ctrl_at_hold_percent(c, power->display_battery_pct) && !c->hold_start_valid) {
        c->hold_start_valid = true;
        c->hold_start_boot_sec = boot_sec;
    }

    if (power->battery_full) {
        if (!c->charge_finished_valid && c->report_charge_time) {
            c->charge_finished_valid = true;
            c->charge_finished_boot_sec = boot_sec;
        }
        /* Full battery downgrades ACTIVE to INACTIVE and stops holding. */
        if (c->state == BAT_CTRL_STATE_ACTIVE && ctrl_stop_adaptive(c, boot_sec))
            action = BAT_CTRL_ACTION_RESUME;
    } else if (power->display_battery_pct >= BAT_CTRL_MAX_START_PERCENT &&
               c->state == BAT_CTRL_STATE_ACTIVE && !c->is_sustain_set) {
        /* 96% guard before sustain has engaged. */
        c->state = BAT_CTRL_STATE_INACTIVE;
        c->started = false;
        ctrl_clear_alarms(c);
    }

    /* Refresh history hold tracking in case delaying state flipped. */
    ctrl_sync_history(c, wall_sec, boot_sec);
    return decision_from_ctrl(c, action);
}

struct bat_ctrl_decision bat_ctrl_tick(struct bat_ctrl *c,
                                       int64_t wall_sec,
                                       double boot_sec)
{
    if (!c)
        return k_no_decision;

    ctrl_refresh_history(c, wall_sec, boot_sec);

    /* Charge alarm takes priority: stop holding and charge to full. */
    if (c->charge_alarm_running && boot_sec >= c->charge_alarm_at) {
        bool released = ctrl_stop_adaptive(c, boot_sec);
        ctrl_sync_history(c, wall_sec, boot_sec);
        return decision_from_ctrl(c, released ? BAT_CTRL_ACTION_RESUME : BAT_CTRL_ACTION_NONE);
    }

    /* Recheck alarm fires: request a PERIODIC_LOG prediction. */
    if (c->recheck_alarm_running && boot_sec >= c->recheck_alarm_at) {
        c->recheck_alarm_running = false;
        c->recheck_alarm_at = -1.0;
        c->prediction_requested = true;
        c->prediction_reason = BAT_CTRL_REASON_PERIODIC_LOG;
    }
    return decision_from_ctrl(c, BAT_CTRL_ACTION_NONE);
}

struct bat_ctrl_decision bat_ctrl_on_prediction(struct bat_ctrl *c,
                                                bool inference_done,
                                                const double probs[BAT_ADAPTIVE_OUTPUTS],
                                                int64_t wall_sec,
                                                double boot_sec)
{
    if (!c)
        return k_no_decision;

    c->prediction_requested = false;

    bool probs_ok = inference_done && probs != NULL;
    for (int i = 0; probs_ok && i < BAT_ADAPTIVE_OUTPUTS; i++)
        probs_ok = isfinite(probs[i]);
    if (!probs_ok) {
        bool released = ctrl_stop_adaptive(c, boot_sec);
        c->started = false;
        ctrl_sync_history(c, wall_sec, boot_sec);
        return decision_from_ctrl(c, released ? BAT_CTRL_ACTION_RESUME
                                              : BAT_CTRL_ACTION_NONE);
    }

    /* 9-bucket CDF search (upstream lines 1139-1146):
     * sum probs[0..hour] until sum >= min_probability. */
    double prob_sum = 0.0;
    int hour;
    for (hour = 0; hour < BAT_ADAPTIVE_OUTPUTS; hour++) {
        prob_sum += probs[hour];
        if (prob_sum >= c->cfg.min_probability)
            break;
    }

    /* Compute target_delay and target_time (upstream lines 1174-1188).
     * Bucket 8 (last index) means >= 8 h -> unbounded (TimeDelta::Max). */
    bool target_unbounded = (hour >= BAT_ADAPTIVE_OUTPUTS - 1);
    double target_delay = target_unbounded ? HUGE_VAL : ((double)hour * 3600.0);
    double target_time = target_unbounded ? HUGE_VAL : (boot_sec + target_delay);

    if (c->hold_start_valid) {
        int64_t max_delay_i64 =
            bat_hist_duration_percentile_sec(&c->history, c->cfg.max_delay_percentile);
        if (max_delay_i64 != INT64_MAX) {
            double max_delay = (double)max_delay_i64;
            if (target_unbounded || (target_time - c->hold_start_boot_sec > max_delay)) {
                target_unbounded = false;
                target_time = c->hold_start_boot_sec + max_delay;
                target_delay = target_time - boot_sec;
            }
        }
    }

    /* Insufficient remaining unplug time -> resume charging (upstream lines 1192-1202). */
    if (!target_unbounded && target_delay <= BAT_CTRL_FINISH_CHARGING_DELAY_SEC) {
        bool was_holding = c->hold_start_valid;
        enum bat_ctrl_state prev_state = c->state;
        bool released = ctrl_stop_adaptive(c, boot_sec);
        c->target_full_valid = true;
        c->target_full_unbounded = false;
        if (was_holding) {
            c->target_full_boot_sec = boot_sec + BAT_CTRL_FINISH_CHARGING_DELAY_SEC;
        } else {
            c->target_full_boot_sec = boot_sec + target_delay;
        }
        ctrl_sync_history(c, wall_sec, boot_sec);
        if (released || prev_state == BAT_CTRL_STATE_ACTIVE ||
            prev_state == BAT_CTRL_STATE_INACTIVE) {
            return decision_from_ctrl(c, BAT_CTRL_ACTION_RESUME);
        }
        return decision_from_ctrl(c, BAT_CTRL_ACTION_NONE);
    }

    c->started = true;
    ctrl_start_recheck_alarm(c, boot_sec, c->cfg.recheck_interval_sec);

    /* Schedule or preserve charge_alarm (upstream lines 1231-1257). */
    if (!target_unbounded) {
        if (c->charge_alarm_running &&
            bat_ctrl_at_hold_percent(c, c->power.display_battery_pct) &&
            c->target_full_valid && !c->target_full_unbounded &&
            target_time >= c->target_full_boot_sec) {
            /* Do not push out an already-promised full-charge time once at hold. */
            enum bat_ctrl_action act =
                (c->state == BAT_CTRL_STATE_ACTIVE && c->is_sustain_set)
                    ? BAT_CTRL_ACTION_HOLD
                    : BAT_CTRL_ACTION_NONE;
            return decision_from_ctrl(c, act);
        }
        ctrl_start_charge_alarm(c, boot_sec,
                                target_delay - BAT_CTRL_FINISH_CHARGING_DELAY_SEC);
    } else if (!(c->charge_alarm_running &&
                 bat_ctrl_at_hold_percent(c, c->power.display_battery_pct))) {
        /* Bucket 8 unbounded: no release alarm scheduled yet. */
        c->charge_alarm_running = false;
        c->charge_alarm_at = -1.0;
        c->target_full_valid = true;
        c->target_full_unbounded = true;
        c->target_full_boot_sec = HUGE_VAL;
    }

    /* Only engage hardware sustain when ACTIVE (upstream lines 1263-1280). */
    if (c->state != BAT_CTRL_STATE_ACTIVE)
        return decision_from_ctrl(c, BAT_CTRL_ACTION_NONE);

    if (!c->is_sustain_set) {
        int disp_int = (int)c->power.display_battery_pct;
        int sustain = c->cfg.hold_percent > disp_int ? c->cfg.hold_percent : disp_int;
        c->is_sustain_set = true;
        c->sustain_percent = sustain;
        c->display_percent = sustain;
    }

    if (bat_ctrl_at_hold_percent(c, c->power.display_battery_pct) &&
        !c->hold_start_valid) {
        c->hold_start_valid = true;
        c->hold_start_boot_sec = boot_sec;
    }

    ctrl_sync_history(c, wall_sec, boot_sec);

    return decision_from_ctrl(c, BAT_CTRL_ACTION_HOLD);
}

struct bat_ctrl_decision bat_ctrl_charge_now(struct bat_ctrl *c,
                                             int64_t wall_sec,
                                             double boot_sec)
{
    if (!c)
        return k_no_decision;

    if (c->state == BAT_CTRL_STATE_ACTIVE)
        c->state = BAT_CTRL_STATE_USER_CANCELED;

    /* Stopping clears sustain, so the history sees no delayed charge. */
    bool released = ctrl_stop_adaptive(c, boot_sec);
    ctrl_sync_history(c, wall_sec, boot_sec);
    return decision_from_ctrl(c, (released || c->state == BAT_CTRL_STATE_USER_CANCELED)
                                     ? BAT_CTRL_ACTION_RESUME
                                     : BAT_CTRL_ACTION_NONE);
}

struct bat_ctrl_decision bat_ctrl_on_suspend(struct bat_ctrl *c,
                                             int64_t wall_sec,
                                             double boot_sec)
{
    if (!c)
        return k_no_decision;

    bat_hist_enter_low_power(&c->history, wall_sec, boot_sec);

    if (bat_ctrl_is_running(c)) {
        c->prediction_requested = true;
        c->prediction_reason = BAT_CTRL_REASON_SUSPEND;
    }
    return decision_from_ctrl(c, BAT_CTRL_ACTION_NONE);
}

void bat_ctrl_on_resume(struct bat_ctrl *c, int64_t wall_sec, double boot_sec)
{
    if (c)
        ctrl_refresh_history(c, wall_sec, boot_sec);
}

struct bat_ctrl_decision bat_ctrl_on_shutdown(struct bat_ctrl *c,
                                              int64_t wall_sec,
                                              double boot_sec)
{
    if (!c)
        return k_no_decision;

    c->cfg.enabled = false;
    c->state = BAT_CTRL_STATE_SHUTDOWN;
    bool released = ctrl_stop_adaptive(c, boot_sec);
    bat_hist_enter_low_power(&c->history, wall_sec, boot_sec);
    return decision_from_ctrl(c, released ? BAT_CTRL_ACTION_RESUME
                                          : BAT_CTRL_ACTION_NONE);
}

/* ---- Feature extraction (upstream UpdateAdaptiveCharging lines 1534-1676) ---- */

int bat_ctrl_features(const struct bat_ctrl *c,
                      const struct bat_ctrl_context *ctx,
                      int64_t wall_sec,
                      double boot_sec,
                      struct bat_feature *out,
                      size_t max)
{
    if (!c || !ctx || !out || max < BAT_CTRL_FEATURE_COUNT)
        return -1;

    /* Values in k_feature_names order; every feature is an int32. */
    int32_t v[BAT_CTRL_FEATURE_COUNT];
    size_t n = 0;

    /* 1. Time & device scalars (upstream lines 1534-1573). */
    int minutes = 60 * ctx->local_hour + ctx->local_minute;
    v[n++] = (int32_t)(minutes - minutes % BAT_CTRL_TIME_BUCKET_MIN);
    v[n++] = (int32_t)ctx->day_of_week;
    v[n++] = (int32_t)ctx->day_of_month;
    v[n++] = (int32_t)ctx->mode;
    v[n++] = (int32_t)c->power.battery_pct;
    v[n++] = c->power.ac_connected ? 1 : 0;
    v[n++] = (int32_t)ctx->screen_brightness_pct;
    v[n++] = (int32_t)ctx->reason;

    /* Apply the clock-step rule on a read-only local copy so features stay
     * accurate even if wall_sec stepped since the last power/tick call. */
    struct bat_charge_history hcopy = c->history;
    bat_hist_check_time_change(&hcopy, wall_sec, boot_sec);

    /* 2. RatioTimeFullCharge (upstream lines 1576-1584):
     *    int32(10 * (time_full_on_ac + hold_time_on_ac) / time_on_ac), 0 if on_ac == 0. */
    int64_t time_on_ac = bat_hist_time_on_ac_sec(&hcopy, boot_sec);
    v[n++] = time_on_ac > 0 ? (int32_t)((10 * (bat_hist_time_full_on_ac_sec(&hcopy, boot_sec) +
                                               bat_hist_hold_time_on_ac_sec(&hcopy, boot_sec))) /
                                        time_on_ac)
                            : 0;

    /* 3. Charge events (upstream CopyToProtocolBuffer + lines 1588-1623).
     * CopyToProtocolBuffer lists completed events ascending, then appends the
     * active (incomplete, no duration) AC session if present. UpdateAdaptiveCharging
     * iterates in reverse order: event 0 is the active session (if any), followed
     * by completed events newest-first. Absent slots are -1. */
    size_t done = hcopy.event_count < BAT_CTRL_MAX_CHARGE_EVENTS ? hcopy.event_count
                                                                 : BAT_CTRL_MAX_CHARGE_EVENTS;
    size_t active = hcopy.has_ac_connect ? 1 : 0;
    v[n++] = (int32_t)(done + active);
    for (size_t slot = 0; slot < BAT_CTRL_MAX_CHARGE_EVENTS; slot++) {
        int32_t dur_min = -1, start_min = -1;
        if (slot < active) {
            start_min = (int32_t)((wall_sec - hcopy.ac_connect_wall_sec) / 60);
        } else if (slot - active < done) {
            const struct bat_charge_event *e = &hcopy.events[done - 1 - (slot - active)];
            dur_min = (int32_t)(e->duration_sec / 60);
            start_min = (int32_t)((wall_sec - e->start_wall_sec) / 60);
        }
        v[n++] = dur_min;
        v[n++] = start_min;
    }

    /* 4. Daily summaries (upstream CopyToProtocolBuffer + lines 1625-1676).
     * Project the copy's daily summaries: zero-filled missing days up to
     * today's UTC midnight (unpruned) and any active session overlap. */
    if (hcopy.initialized)
        hist_fill_days(&hcopy, wall_sec);
    for (size_t i = 0; i < hcopy.day_count; i++) {
        struct bat_daily_summary *d = &hcopy.days[i];
        d->time_on_ac_sec = bat_hist_floor_sec(d->time_on_ac_sec +
            hist_duration_for_day(hcopy.has_ac_connect, hcopy.ac_connect_wall_sec, d->day_utc_sec, wall_sec));
        d->time_full_on_ac_sec = bat_hist_floor_sec(d->time_full_on_ac_sec +
            hist_duration_for_day(hcopy.has_full_charge, hcopy.full_charge_wall_sec, d->day_utc_sec, wall_sec));
        d->hold_time_on_ac_sec = bat_hist_floor_sec(d->hold_time_on_ac_sec +
            hist_duration_for_day(hcopy.has_hold_charge, hcopy.hold_charge_wall_sec, d->day_utc_sec, wall_sec));
    }

    v[n++] = (int32_t)hcopy.day_count;

    /* Walk the days from newest to oldest, matching date = today - day * 1d;
     * a missing date is -1. */
    int64_t today = bat_hist_utc_midnight(wall_sec);
    size_t rpos = hcopy.day_count;
    for (int day = 0; day < BAT_CTRL_MAX_RETENTION_DAYS; day++) {
        int64_t date = today - (int64_t)day * BAT_CTRL_DAY_SEC;
        while (rpos > 0 && hcopy.days[rpos - 1].day_utc_sec > date)
            rpos--;
        const struct bat_daily_summary *ds =
            rpos > 0 && hcopy.days[rpos - 1].day_utc_sec == date ? &hcopy.days[--rpos] : NULL;
        v[n++] = ds ? (int32_t)(ds->hold_time_on_ac_sec / 60) : -1;
        v[n++] = ds ? (int32_t)(ds->time_full_on_ac_sec / 60) : -1;
        v[n++] = ds ? (int32_t)(ds->time_on_ac_sec / 60) : -1;
    }

    for (size_t i = 0; i < n; i++)
        out[i] = (struct bat_feature){ .name = k_feature_names[i], .kind = BAT_FEAT_INT32, .value = (double)v[i] };
    return (int)n;
}

bool bat_ctrl_at_hold_percent(const struct bat_ctrl *c, double display_battery_pct)
{
    if (!c)
        return false;
    return display_battery_pct >=
           (double)(c->cfg.hold_percent - c->cfg.hold_delta_percent - 1);
}

bool bat_ctrl_is_running(const struct bat_ctrl *c)
{
    return c && c->recheck_alarm_running;
}

const char *bat_ctrl_state_name(enum bat_ctrl_state state)
{
    switch (state) {
    case BAT_CTRL_STATE_ACTIVE:             return "ACTIVE";
    case BAT_CTRL_STATE_INACTIVE:           return "INACTIVE";
    case BAT_CTRL_STATE_HEURISTIC_DISABLED: return "HEURISTIC_DISABLED";
    case BAT_CTRL_STATE_USER_CANCELED:      return "USER_CANCELED";
    case BAT_CTRL_STATE_USER_DISABLED:      return "USER_DISABLED";
    case BAT_CTRL_STATE_SHUTDOWN:           return "SHUTDOWN";
    case BAT_CTRL_STATE_NOT_SUPPORTED:      return "NOT_SUPPORTED";
    }
    return "UNKNOWN";
}
