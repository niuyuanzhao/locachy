/* The status blocks' click areas from the real panel draw, run by
 * test-interaction-regressions.sh. Fonts are made in memory; status text is fixed. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "base.h"
#include "session.h"
#undef TABLET_STATE
#define TABLET_STATE "/nonexistent"
static const char *keep_awake_path = "/nonexistent"; /* process 1's Keep awake file: there while on */
#define KEEP_AWAKE_STATE keep_awake_path
#include "../base/panel.c"
/* The base functions panel.c calls, from their own files. */
#include "../base/font.c"
#include "../base/psf.c"
#include "../base/text.c"

static int with_bluetooth = 1, with_sharing;
static int fields_calls, compact_calls;

int base_periph_status(const char *state_path, const char *pid_path, struct periph_status *s)
{
    assert(!state_path && !pid_path);
    *s = (struct periph_status){0};
    if (with_sharing) {
        s->active = 1;
        base_copy_z(s->label, sizeof s->label, "Share HID");
        base_copy_z(s->detail, sizeof s->detail, "Exporting to a paired controller client");
    }
    return 0;
}

void base_status(const char *ime, char *out, size_t size)
{
    (void)ime;
    compact_calls++;
    snprintf(out, size, "status");
}

int base_status_fields(struct status_fields *s)
{
    fields_calls++;
    memset(s, 0, sizeof *s);
    snprintf(s->volume, sizeof s->volume, "Vol 50%%");
    snprintf(s->mic, sizeof s->mic, "Mic 100%%");
    if (with_bluetooth) {
        snprintf(s->bluetooth, sizeof s->bluetooth, "BT on");
        snprintf(s->bt_device, sizeof s->bt_device, "idle");
    }
    snprintf(s->network, sizeof s->network, "Wi-Fi Home");
    snprintf(s->address, sizeof s->address, "192.168.1.23");
    snprintf(s->battery, sizeof s->battery, "Bat 80%%");
    snprintf(s->power, sizeof s->power, "7.5 W, 3h20m");
    snprintf(s->memory, sizeof s->memory, "RAM 3.1/15.4G");
    snprintf(s->swap, sizeof s->swap, "Swap 0.0/20.0G");
    snprintf(s->cpu, sizeof s->cpu, "CPU 12%%");
    snprintf(s->temp, sizeof s->temp, "52C");
    snprintf(s->time, sizeof s->time, "03:18 Tue");
    snprintf(s->date, sizeof s->date, "2026-10-20");
    struct periph_status ps;
    base_periph_status(NULL, NULL, &ps);
    base_copy_z(s->periph, sizeof s->periph, ps.label);
    base_copy_z(s->periph_detail, sizeof s->periph_detail, ps.detail);
    return 0;
}

/* Every size loaded, half as wide as high, with blank glyphs. */
static uint8_t blank[256 * 4 * 64];

static void memory_fonts(void)
{
    for (int k = 0; k < 2 * PSF_TERMINUS_SIZES; k++) {
        struct panel_font *f = &fonts[k];
        memset(f, 0, sizeof *f);
        f->loaded = 1;
        f->size = psf_terminus_px(k / 2);
        f->mag = 1;
        f->psf.w = (uint32_t)f->size / 2;
        f->psf.h = (uint32_t)f->size;
        f->psf.row_bytes = (f->psf.w + 7) / 8;
        f->psf.bytes = f->psf.row_bytes * f->psf.h;
        f->psf.count = 256;
        f->psf.glyphs = blank;
    }
}

static int find(const struct panel_hit *h, int n, enum panel_block id)
{
    for (int i = 0; i < n; i++) {
        if (h[i].id == id) return i;
    }
    return -1;
}

static uint32_t px[3000 * 64];

static int draw_title(int w, int h, const char *title, int *x0, int *x1, struct panel_hit *hit)
{
    struct panel_snapshot snap;
    struct panel_layout layout;
    panel_snapshot_take(&snap, title, "", "RAW", !panel_font(h / 2, 0));
    panel_snapshot_draw(&snap, px, w, h, w, 0, &layout);
    *x0 = layout.mid_x0;
    *x1 = layout.mid_x1;
    int n = layout.nhits < 16 ? layout.nhits : 16;
    if (n > 0) memcpy(hit, layout.hits, (size_t)n * sizeof *hit);
    return n;
}

static int draw(int w, int h, int *x0, int *x1, struct panel_hit *hit)
{
    return draw_title(w, h, "home", x0, x1, hit);
}

static void ordered(int w, int h)
{
    struct panel_hit hit[16];
    int x0, x1, n = draw(w, h, &x0, &x1, hit);
    const enum panel_block right[] = { PANEL_BLOCK_VOLUME, PANEL_BLOCK_BLUETOOTH, PANEL_BLOCK_NETWORK,
                                       PANEL_BLOCK_BATTERY, PANEL_BLOCK_TIME };
    assert(n == 7);
    int previous = x1;
    for (size_t i = 0; i < sizeof right / sizeof *right; i++) {
        int k = find(hit, n, right[i]);
        assert(k >= 0 && hit[k].x0 < hit[k].x1 && hit[k].x0 >= previous && hit[k].x1 <= w);
        previous = hit[k].x1;
    }
    /* LOCachy at the left edge, and the compact resource block (PANEL_BLOCK_MONITOR)
     * between it and mid_x0; the title and input method blocks have no click area. */
    int logo = find(hit, n, PANEL_BLOCK_LOCACHY);
    int mon = find(hit, n, PANEL_BLOCK_MONITOR);
    assert(logo >= 0 && hit[logo].x0 == 0 && hit[logo].x1 > 0 && hit[logo].x1 < x0);
    assert(mon >= 0 && hit[mon].x0 >= hit[logo].x1 && hit[mon].x1 <= x0);
    for (int i = 0; i < n; i++) {
        if (i != logo && i != mon) assert(hit[i].x0 >= x1);
        assert(!(hit[i].x0 <= x1 && x1 < hit[i].x1));
    }
}

int main(void)
{
    memory_fonts();
    ordered(1920, 36);
    ordered(2880, 54); /* scale 1.5: the same blocks in buffer pixels */
    puts("PASS each status block's area in drawing order, LOCachy's at the left edge, the input method's own block "
         "excluded, at scale 1 and 1.5");

    struct panel_hit hit[16];
    int x0, x1;
    /* The launcher remains on LOCachy's block, not a foreground program's
     * title: view, settings and mixer use the same panel full screen. */
    static const char *const titles[] = { "view", "settings", "mixer" };
    for (int scale = 1; scale <= 2; scale++) {
        int w = scale == 1 ? 1920 : 2880, h = scale == 1 ? 36 : 54;
        int n = draw(w, h, &x0, &x1, hit);
        int logo = find(hit, n, PANEL_BLOCK_LOCACHY), end = hit[logo].x1;
        for (size_t i = 0; i < sizeof titles / sizeof *titles; i++) {
            n = draw_title(w, h, titles[i], &x0, &x1, hit);
            logo = find(hit, n, PANEL_BLOCK_LOCACHY);
            assert(n == 7 && logo >= 0 && hit[logo].x0 == 0 && hit[logo].x1 == end);
        }
    }
    puts("PASS LOCachy's launcher area stays separate from view, settings and mixer titles at scale 1 and 1.5");
    with_bluetooth = 0;
    int n = draw(1920, 36, &x0, &x1, hit);
    assert(n == 6 && find(hit, n, PANEL_BLOCK_BLUETOOTH) < 0);
    with_bluetooth = 1;
    puts("PASS no Bluetooth block, no Bluetooth area");

    n = draw(420, 36, &x0, &x1, hit);
    assert(n > 0 && n < 7 && find(hit, n, PANEL_BLOCK_TIME) >= 0 && find(hit, n, PANEL_BLOCK_LOCACHY) >= 0);
    for (int i = 0; i < n; i++) {
        assert(hit[i].x0 >= 0 && hit[i].x1 <= 420 && hit[i].x0 < hit[i].x1);
    }
    n = draw(1920, 36, &x0, &x1, hit);
    assert(n == 7);
    puts("PASS a narrow bar has areas only for the blocks it draws, and the next draw replaces them");

    struct panel_snapshot snapshot;
    struct panel_layout wide, narrow;
    char title[] = "home";
    int before = fields_calls;
    panel_snapshot_take(&snapshot, title, "", "RAW", 0);
    assert(fields_calls == before + 1 && compact_calls == 0 && snapshot.have_status);
    title[0] = 'H';
    with_bluetooth = 0; /* The drawing must still see the captured value. */
    panel_snapshot_draw(&snapshot, px, 1920, 36, 1920, 0, &wide);
    panel_snapshot_draw(&snapshot, px, 420, 36, 420, 0, &narrow);
    assert(fields_calls == before + 1 && compact_calls == 0 && strcmp(snapshot.title, "home") == 0);
    assert(wide.nhits == 7 && find(wide.hits, wide.nhits, PANEL_BLOCK_BLUETOOTH) >= 0 &&
           find(wide.hits, wide.nhits, PANEL_BLOCK_MONITOR) >= 0);
    assert(narrow.nhits < wide.nhits && find(narrow.hits, narrow.nhits, PANEL_BLOCK_TIME) >= 0);
    assert(wide.mid_x1 > narrow.mid_x1);
    panel_snapshot_take(&snapshot, NULL, NULL, NULL, 1);
    panel_snapshot_draw(&snapshot, px, 420, 36, 420, 0, &narrow);
    assert(fields_calls == before + 1 && compact_calls == 1 && strcmp(snapshot.compact, "status") == 0);
    assert(narrow.nhits == 1 && narrow.hits[0].id == PANEL_BLOCK_LOCACHY);
    puts("PASS one status sample supplies independent surface layouts; compact rendering samples only once too");

    /* reserve > 0 (bar.c with open windows): preserve usable taskbar space at
     * 600px, 800px and 960px, and cap wide NET SSID/IPv6 strings to 18 cells. */
    with_bluetooth = 1;
    struct panel_snapshot res_snap;
    panel_snapshot_take(&res_snap, "long-container-name", "RAM 4.0G, 2 frozen", "RAW", 0);
    snprintf(res_snap.status_fields.network, sizeof res_snap.status_fields.network,
             "Wi-Fi VeryLongNetworkNameExceedingThirtyChars");
    snprintf(res_snap.status_fields.address, sizeof res_snap.status_fields.address,
             "2001:0db8:85a3:0000:0000:8a2e:0370:7334");
    const struct panel_font *rf = panel_font(36 / 2, 0);
    int rw = 0, rh = 0;
    panel_font_size(rf, &rw, &rh);
    assert(rw > 0);
    /* Wide bar: NET hit width is capped at 18 * rw, and right-side blocks fit their
     * actual strings with no hardcoded minimum padding (TIME 10, BT 5, VOL 8). */
    struct panel_layout net_lay;
    panel_snapshot_draw(&res_snap, px, 1920, 36, 1920, 0, &net_lay);
    int net_i = find(net_lay.hits, net_lay.nhits, PANEL_BLOCK_NETWORK);
    int time_i = find(net_lay.hits, net_lay.nhits, PANEL_BLOCK_TIME);
    int bt_i = find(net_lay.hits, net_lay.nhits, PANEL_BLOCK_BLUETOOTH);
    int vol_i = find(net_lay.hits, net_lay.nhits, PANEL_BLOCK_VOLUME);
    assert(net_i >= 0 && net_lay.hits[net_i].x1 - net_lay.hits[net_i].x0 == 18 * rw);
    assert(time_i >= 0 && net_lay.hits[time_i].x1 - net_lay.hits[time_i].x0 == 10 * rw);
    assert(bt_i >= 0 && net_lay.hits[bt_i].x1 - net_lay.hits[bt_i].x0 == 5 * rw);
    assert(vol_i >= 0 && net_lay.hits[vol_i].x1 - net_lay.hits[vol_i].x0 == 8 * rw);
    snprintf(res_snap.status_fields.battery, sizeof res_snap.status_fields.battery, "AC on");
    res_snap.status_fields.power[0] = '\0';
    panel_snapshot_draw(&res_snap, px, 1920, 36, 1920, 0, &net_lay);
    int bat_i = find(net_lay.hits, net_lay.nhits, PANEL_BLOCK_BATTERY);
    assert(bat_i >= 0 && net_lay.hits[bat_i].x1 - net_lay.hits[bat_i].x0 == 5 * rw);
    snprintf(res_snap.status_fields.battery, sizeof res_snap.status_fields.battery, "Bat 80%%");
    snprintf(res_snap.status_fields.power, sizeof res_snap.status_fields.power, "7.5 W, 3h20m");

    /* With reserve = 32 * rw (3 open windows): 600px, 800px, 960px all keep >= 16 * rw
     * taskbar width and keep LOCachy + Volume clickable. */
    const int widths[] = { 600, 800, 960 };
    for (size_t i = 0; i < sizeof widths / sizeof *widths; i++) {
        struct panel_layout rl;
        panel_snapshot_draw(&res_snap, px, widths[i], 36, widths[i], 32 * rw, &rl);
        assert(find(rl.hits, rl.nhits, PANEL_BLOCK_LOCACHY) >= 0);
        assert(find(rl.hits, rl.nhits, PANEL_BLOCK_VOLUME) >= 0);
        assert(rl.mid_x1 - rl.mid_x0 >= 16 * rw);
        int ni = find(rl.hits, rl.nhits, PANEL_BLOCK_NETWORK);
        if (ni >= 0) assert(rl.hits[ni].x1 - rl.hits[ni].x0 <= 18 * rw);
    }
    puts("PASS reserve > 0 protects taskbar width at 600/800/960px and caps NET block width to 18 cells");

    /* Aligned 2-column RAM/Swap + CPU/Temp block always reports Swap without clipping. */
    struct panel_snapshot swap_snap;
    struct panel_layout base_res, wide_res;
    panel_snapshot_take(&swap_snap, "home", "", "RAW", 0);
    panel_snapshot_draw(&swap_snap, px, 1920, 36, 1920, 0, &base_res);
    snprintf(swap_snap.status_fields.memory, sizeof swap_snap.status_fields.memory, "RAM 12.4/31.2G");
    snprintf(swap_snap.status_fields.swap, sizeof swap_snap.status_fields.swap, "Swap 10.2/31.7G");
    snprintf(swap_snap.status_fields.cpu, sizeof swap_snap.status_fields.cpu, "CPU 100%%");
    panel_snapshot_draw(&swap_snap, px, 1920, 36, 1920, 0, &wide_res);
    int m0 = find(base_res.hits, base_res.nhits, PANEL_BLOCK_MONITOR);
    int m1 = find(wide_res.hits, wide_res.nhits, PANEL_BLOCK_MONITOR);
    assert(m0 >= 0 && m1 >= 0);
    assert(base_res.hits[m0].x1 - base_res.hits[m0].x0 == 23 * rw);
    assert(wide_res.hits[m1].x1 - wide_res.hits[m1].x0 == 25 * rw);
    puts("PASS aligned RAM/Swap + CPU/Temp PANEL_BLOCK_MONITOR always reports Swap without clipping");

    /* can_cc = 1: PANEL_BLOCK_CC sits at the far-right edge (right of TIME) and stays
     * reachable even on a narrow 420px bar. */
    struct panel_snapshot cc_snap;
    struct panel_layout cc_wide, cc_narrow;
    panel_snapshot_take(&cc_snap, "home", "", "RAW", 0);
    cc_snap.can_cc = 1;
    panel_snapshot_draw(&cc_snap, px, 1920, 36, 1920, 0, &cc_wide);
    int cc_i = find(cc_wide.hits, cc_wide.nhits, PANEL_BLOCK_CC);
    int tm_i = find(cc_wide.hits, cc_wide.nhits, PANEL_BLOCK_TIME);
    assert(cc_i >= 0 && tm_i >= 0);
    assert(cc_wide.hits[cc_i].x0 < cc_wide.hits[cc_i].x1 && cc_wide.hits[cc_i].x1 <= 1920);
    assert(cc_wide.hits[tm_i].x1 < cc_wide.hits[cc_i].x0);
    panel_snapshot_draw(&cc_snap, px, 420, 36, 420, 0, &cc_narrow);
    int cc_ni = find(cc_narrow.hits, cc_narrow.nhits, PANEL_BLOCK_CC);
    assert(cc_ni >= 0 && cc_narrow.hits[cc_ni].x0 < cc_narrow.hits[cc_ni].x1 && cc_narrow.hits[cc_ni].x1 <= 420);
    int tm_ni = find(cc_narrow.hits, cc_narrow.nhits, PANEL_BLOCK_TIME);
    if (tm_ni >= 0) assert(cc_narrow.hits[tm_ni].x1 < cc_narrow.hits[cc_ni].x0);
    puts("PASS can_cc = 1 places PANEL_BLOCK_CC at the far-right edge (right of TIME) on wide and 420px bars");

    /* Keep awake, read from its state file with the status: the closed Control
     * Center's button is lit and as wide as "Awake"; open, it is "Ctrl", lit as ever. */
    struct panel_snapshot aw_snap;
    struct panel_layout aw_layout;
    panel_snapshot_take(&aw_snap, "home", "", "RAW", 0);
    assert(!aw_snap.awake_on);
    keep_awake_path = "/";
    panel_snapshot_take(&aw_snap, "home", "", "RAW", 0);
    assert(aw_snap.awake_on);
    keep_awake_path = "/nonexistent";
    const struct panel_font *aw_font = panel_font(36 / 2, 1);
    int ctrl_w = cc_wide.hits[cc_i].x1 - cc_wide.hits[cc_i].x0;
    int awake_w = ctrl_w + panel_text_width(C_("panel", "Awake"), aw_font) - panel_text_width(C_("panel", "Ctrl"), aw_font);
    for (int i = 0; i < 4; i++) {
        aw_snap.can_cc = 1;
        aw_snap.awake_on = i & 1;
        aw_snap.cc_open = i >> 1;
        panel_snapshot_draw(&aw_snap, px, 1920, 36, 1920, 0, &aw_layout);
        int k = find(aw_layout.hits, aw_layout.nhits, PANEL_BLOCK_CC);
        assert(k >= 0 && aw_layout.hits[k].x1 == cc_wide.hits[cc_i].x1);
        assert(aw_layout.hits[k].x1 - aw_layout.hits[k].x0 == (i == 1 ? awake_w : ctrl_w));
        assert(px[18 * 1920 + aw_layout.hits[k].x0 + 2] ==
               (i ? theme_argb(THEME_ACCENT, 0xFF46669Au) : theme_argb(THEME_CONTROL, 0xFF2A3C5Cu)));
    }
    puts("PASS Keep awake lights the Control Center button, which reads Awake while closed and Ctrl while open");

    struct panel_snapshot share_snap;
    struct panel_layout share_layout;
    assert(!cc_snap.status_fields.periph[0]);
    assert(find(cc_wide.hits, cc_wide.nhits, PANEL_BLOCK_PERIPH) < 0);
    assert(find(cc_narrow.hits, cc_narrow.nhits, PANEL_BLOCK_PERIPH) < 0);
    with_sharing = 1;
    const struct { int w, h, compact; } share_cases[] = {
        { 1920, 36, 0 }, { 420, 36, 0 }, { 420, 60, 0 }, { 420, 36, 1 },
    };
    for (size_t i = 0; i < sizeof share_cases / sizeof *share_cases; i++) {
        int w = share_cases[i].w, h = share_cases[i].h;
        panel_snapshot_take(&share_snap, "home", "", "RAW", share_cases[i].compact);
        assert(strcmp(share_snap.status_fields.periph, "Share HID") == 0);
        share_snap.can_cc = share_snap.can_notes = 1;
        panel_snapshot_draw(&share_snap, px, w, h, w, 0, &share_layout);
        int k = find(share_layout.hits, share_layout.nhits, PANEL_BLOCK_PERIPH);
        assert(k >= 0);
        const struct panel_hit *badge = &share_layout.hits[k];
        assert(badge->x0 >= share_layout.mid_x1 && badge->x0 < badge->x1 && badge->x1 <= w);
        assert(px[(h / 2) * w + badge->x0] == theme_argb(THEME_ACCENT, 0xFF46669Au));
        for (int j = 0; j < share_layout.nhits; j++)
            if (j != k) assert(share_layout.hits[j].x1 <= badge->x0 || share_layout.hits[j].x0 >= badge->x1);
    }
    with_sharing = 0;
    panel_snapshot_take(&share_snap, "home", "", "RAW", 1);
    panel_snapshot_draw(&share_snap, px, 420, 36, 420, 0, &share_layout);
    assert(share_layout.nhits == 1 && find(share_layout.hits, share_layout.nhits, PANEL_BLOCK_PERIPH) < 0);
    puts("PASS live sharing has a highlighted click area on wide, narrow, large-font and compact bars; idle has none");

    /* An update taking effect (status.c fills the badge from update-state.h):
     * a block between the time and the battery while not idle, at most 18
     * cells; none when idle; the compact line carries it itself. */
    struct panel_snapshot upd_snap;
    struct panel_layout upd_layout;
    panel_snapshot_take(&upd_snap, "home", "", "RAW", 0);
    panel_snapshot_draw(&upd_snap, px, 1920, 36, 1920, 0, &upd_layout);
    assert(upd_layout.nhits == 7 && find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_UPDATE) < 0);
    snprintf(upd_snap.status_fields.update, sizeof upd_snap.status_fields.update, "Update");
    snprintf(upd_snap.status_fields.update_detail, sizeof upd_snap.status_fields.update_detail, "waiting for 3");
    panel_snapshot_draw(&upd_snap, px, 1920, 36, 1920, 0, &upd_layout);
    int ub = find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_UPDATE);
    int ut = find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_TIME);
    int ubat = find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_BATTERY);
    assert(upd_layout.nhits == 8 && ub >= 0 && ut >= 0 && ubat >= 0);
    assert(upd_layout.hits[ubat].x1 <= upd_layout.hits[ub].x0 && upd_layout.hits[ub].x1 <= upd_layout.hits[ut].x0);
    assert(upd_layout.hits[ub].x1 - upd_layout.hits[ub].x0 == 13 * rw);
    snprintf(upd_snap.status_fields.update_detail, sizeof upd_snap.status_fields.update_detail,
             "a detail longer than eighteen cells");
    panel_snapshot_draw(&upd_snap, px, 1920, 36, 1920, 0, &upd_layout);
    ub = find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_UPDATE);
    assert(ub >= 0 && upd_layout.hits[ub].x1 - upd_layout.hits[ub].x0 == 18 * rw);
    panel_snapshot_draw(&upd_snap, px, 420, 36, 420, 0, &upd_layout);
    for (int i = 0; i < upd_layout.nhits; i++) assert(upd_layout.hits[i].x0 >= 0 && upd_layout.hits[i].x1 <= 420);
    assert(find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_LOCACHY) >= 0);
    panel_snapshot_take(&upd_snap, "home", "", "RAW", 1);
    snprintf(upd_snap.status_fields.update, sizeof upd_snap.status_fields.update, "Update");
    panel_snapshot_draw(&upd_snap, px, 420, 36, 420, 0, &upd_layout);
    assert(upd_layout.nhits == 1 && find(upd_layout.hits, upd_layout.nhits, PANEL_BLOCK_UPDATE) < 0);
    puts("PASS update block: between the time and the battery while not idle, at most 18 cells, none when idle "
         "or on the compact line");
    const char *program, *page;
    assert(base_native_for_block(PANEL_BLOCK_PERIPH, &program, &page));
    assert(strcmp(program, "settings") == 0 && strcmp(page, "peripherals") == 0);
    assert(base_native_validate(base_native_find(program), page, 0));
    puts("PASS peripheral sharing clicks target the allowed Settings peripherals page");
    assert(base_native_for_block(PANEL_BLOCK_UPDATE, &program, &page));
    assert(strcmp(program, "packages") == 0 && !page && base_native_find(program));
    puts("PASS the update block opens packages");

    /* Locked mode redacts sensitive live status (network/IP, BT, periph, update,
     * volume, monitor, container sub) while keeping time, battery, keyboard, and rotate. */
    with_bluetooth = 1;
    with_sharing = 1;
    panel_set_locked(1);
    struct panel_snapshot lock_snap;
    struct panel_layout lock_lay;
    panel_snapshot_take(&lock_snap, "locked", "2 frozen", "RAW", 0);
    assert(lock_snap.locked && !lock_snap.sub[0] && !lock_snap.status_fields.network[0] &&
           !lock_snap.status_fields.address[0] && !lock_snap.status_fields.bluetooth[0] &&
           !lock_snap.status_fields.bt_device[0] && !lock_snap.status_fields.periph[0] &&
           !lock_snap.status_fields.update[0] && lock_snap.status_fields.time[0] &&
           lock_snap.status_fields.battery[0]);
    lock_snap.rotate_capable = 1;
    lock_snap.rotate_on = 1;
    lock_snap.osk_capable = 1;
    panel_snapshot_draw(&lock_snap, px, 1920, 36, 1920, 0, &lock_lay);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_TIME) >= 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_BATTERY) >= 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_OSK) >= 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_ROTATE) >= 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_NETWORK) < 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_BLUETOOTH) < 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_PERIPH) < 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_UPDATE) < 0);
    assert(find(lock_lay.hits, lock_lay.nhits, PANEL_BLOCK_MONITOR) < 0);
    panel_set_locked(0);
    with_sharing = 0;
    puts("PASS locked panel mode redacts sensitive status fields while retaining time, battery, keyboard, and rotate");
    return 0;
}
