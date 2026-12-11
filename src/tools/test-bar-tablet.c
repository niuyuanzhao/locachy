/* Top-bar PANEL_BLOCK_TABLET visibility, drawing, hit area, and state reading
 * from TABLET_STATE (base/panel.c) without font files or display hardware.
 * Build with -ffunction-sections -fdata-sections -Wl,--gc-sections. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
static char tablet_state_path[256];
static char rc_conf_path[256];
#undef TABLET_STATE
#define TABLET_STATE tablet_state_path
#undef RC_CONF
#define RC_CONF rc_conf_path
#include "../base/panel.c"
#include "../base/font.c"
#include "../base/psf.c"
#include "../base/text.c"
#include "../base/rc.c"
#include "i18n-stub.h"

void base_status(const char *ime, char *out, size_t size)
{
    (void)ime;
    snprintf(out, size, "status");
}

void base_status_fields(struct status_fields *s)
{
    memset(s, 0, sizeof *s);
    snprintf(s->volume, sizeof s->volume, "Vol 50%%");
    snprintf(s->mic, sizeof s->mic, "Mic 100%%");
    snprintf(s->bluetooth, sizeof s->bluetooth, "BT on");
    snprintf(s->bt_device, sizeof s->bt_device, "idle");
    snprintf(s->network, sizeof s->network, "Wi-Fi Home");
    snprintf(s->address, sizeof s->address, "192.168.1.23");
    snprintf(s->battery, sizeof s->battery, "Bat 80%%");
    snprintf(s->power, sizeof s->power, "7.5 W, 3h20m");
    snprintf(s->memory, sizeof s->memory, "RAM 3.1/15.4G");
    snprintf(s->swap, sizeof s->swap, "Swap 0.0/20.0G");
    snprintf(s->cpu, sizeof s->cpu, "CPU 12%%");
    snprintf(s->temp, sizeof s->temp, "52C");
    snprintf(s->time, sizeof s->time, "03:18:51");
    snprintf(s->date, sizeof s->date, "Tue 2026-10-20");
}

static uint8_t blank[256 * 4 * 64];
static uint32_t px[1920 * 64];

static void memory_fonts(void)
{
    for (int k = 0; k < 2 * PSF_TERMINUS_SIZES; k++) {
        struct panel_font *f = &fonts[k];
        memset(f, 0, sizeof *f);
        f->loaded = 1;
        f->size = psf_terminus_px(k / 2);
        f->mag = 1;
        f->w = (uint32_t)f->size / 2;
        f->h = (uint32_t)f->size;
        f->row_bytes = (f->w + 7) / 8;
        f->bytes = f->row_bytes * f->h;
        f->count = 256;
        f->glyphs = blank;
    }
}

static int find_block(const struct panel_layout *l, enum panel_block id)
{
    for (int i = 0; i < l->nhits; i++)
        if (l->hits[i].id == id) return i;
    return -1;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static void write_state(const char *text)
{
    write_file(tablet_state_path, text);
}

static void write_rc(const char *text)
{
    rc_cache_invalidate();
    if (!text) { unlink(rc_conf_path); return; }
    write_file(rc_conf_path, text);
}

int main(void)
{
    memory_fonts();
    snprintf(tablet_state_path, sizeof tablet_state_path, "/tmp/test-bar-tablet-%d", (int)getpid());
    snprintf(rc_conf_path, sizeof rc_conf_path, "/tmp/test-bar-tablet-rc-%d", (int)getpid());
    unlink(tablet_state_path);
    unlink(rc_conf_path);
    panel_set_osk_state(0);

    struct panel_snapshot snap;
    struct panel_layout layout;

    /* 1. Missing TABLET_STATE (default osk="tablet"): both tablet and OSK blocks hidden. */
    panel_snapshot_take(&snap, "home", "", "RAW", 0);
    assert(!snap.tablet_capable && !snap.tablet_on);
    assert(!snap.osk_capable && snap.osk_state == 0);
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    assert(find_block(&layout, PANEL_BLOCK_TABLET) < 0);
    assert(find_block(&layout, PANEL_BLOCK_OSK) < 0);
    puts("PASS top bar hides PANEL_BLOCK_TABLET and PANEL_BLOCK_OSK when TABLET_STATE is absent");

    /* 2. capable="0": both blocks hidden even if tablet="1". */
    write_state("capable=\"0\"\ntablet=\"1\"\n");
    panel_snapshot_take(&snap, "home", "", "RAW", 0);
    assert(!snap.tablet_capable && snap.tablet_on);
    assert(!snap.osk_capable && snap.osk_state == 0);
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    assert(find_block(&layout, PANEL_BLOCK_TABLET) < 0);
    assert(find_block(&layout, PANEL_BLOCK_OSK) < 0);
    puts("PASS top bar hides PANEL_BLOCK_TABLET and PANEL_BLOCK_OSK when capable=0");

    /* 3. capable="1", tablet="0": tablet block left of volume, OSK block left of tablet. */
    write_state("capable=\"1\"\ntablet=\"0\"\n");
    panel_snapshot_take(&snap, "home", "", "RAW", 0);
    assert(snap.tablet_capable && !snap.tablet_on);
    assert(snap.osk_capable && snap.osk_state == 0);
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    int ti = find_block(&layout, PANEL_BLOCK_TABLET);
    int vi = find_block(&layout, PANEL_BLOCK_VOLUME);
    int oi = find_block(&layout, PANEL_BLOCK_OSK);
    assert(ti >= 0 && vi >= 0 && layout.hits[ti].x0 < layout.hits[ti].x1 && layout.hits[ti].x1 < layout.hits[vi].x0);
    assert(oi >= 0 && layout.hits[oi].x0 < layout.hits[oi].x1 && layout.hits[oi].x1 < layout.hits[ti].x0);
    puts("PASS top bar shows PANEL_BLOCK_TABLET and PANEL_BLOCK_OSK when capable=1 and tablet=0");

    /* 4. capable="1", tablet="1": snapshot reflects tablet_on=1 and block stays visible. */
    write_state("capable=\"1\"\ntablet=\"1\"\n");
    struct panel_snapshot snap_on;
    panel_snapshot_take(&snap_on, "home", "", "RAW", 0);
    assert(snap_on.tablet_capable && snap_on.tablet_on);
    assert(memcmp(&snap, &snap_on, sizeof snap) != 0);
    panel_snapshot_draw(&snap_on, px, 1920, 36, 1920, 0, &layout);
    ti = find_block(&layout, PANEL_BLOCK_TABLET);
    assert(ti >= 0 && layout.hits[ti].x0 < layout.hits[ti].x1);
    puts("PASS top bar updates PANEL_BLOCK_TABLET snapshot when tablet toggles to 1");

    /* 5. panel_set_osk_state(0, 1, 2): reflected in snapshot bytes and keeps block visible. */
    struct panel_snapshot snap_osk0, snap_osk1, snap_osk2;
    panel_set_osk_state(0);
    panel_snapshot_take(&snap_osk0, "home", "", "RAW", 0);
    panel_set_osk_state(1);
    panel_snapshot_take(&snap_osk1, "home", "", "RAW", 0);
    panel_set_osk_state(2);
    panel_snapshot_take(&snap_osk2, "home", "", "RAW", 0);
    assert(snap_osk0.osk_capable && snap_osk0.osk_state == 0);
    assert(snap_osk1.osk_capable && snap_osk1.osk_state == 1);
    assert(snap_osk2.osk_capable && snap_osk2.osk_state == 2);
    assert(memcmp(&snap_osk0, &snap_osk1, sizeof snap_osk0) != 0);
    assert(memcmp(&snap_osk1, &snap_osk2, sizeof snap_osk1) != 0);
    panel_snapshot_draw(&snap_osk2, px, 1920, 36, 1920, 0, &layout);
    oi = find_block(&layout, PANEL_BLOCK_OSK);
    ti = find_block(&layout, PANEL_BLOCK_TABLET);
    assert(oi >= 0 && ti >= 0 && layout.hits[oi].x0 < layout.hits[oi].x1 && layout.hits[oi].x1 < layout.hits[ti].x0);
    puts("PASS top bar updates PANEL_BLOCK_OSK snapshot for states 0, 1, and 2");

    /* 6. rc.conf osk policy overrides: manual/on show without tablet; off hides when closed; active state stays visible. */
    unlink(tablet_state_path);
    panel_set_osk_state(0);
    write_rc("osk=\"manual\"\n");
    panel_snapshot_take(&snap, "home", "", "RAW", 0);
    assert(!snap.tablet_capable && snap.osk_capable && snap.osk_state == 0);
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    oi = find_block(&layout, PANEL_BLOCK_OSK);
    vi = find_block(&layout, PANEL_BLOCK_VOLUME);
    assert(oi >= 0 && vi >= 0 && layout.hits[oi].x0 < layout.hits[oi].x1 && layout.hits[oi].x1 < layout.hits[vi].x0);

    write_state("capable=\"1\"\ntablet=\"1\"\n");
    write_rc("osk=\"off\"\n");
    panel_snapshot_take(&snap, "home", "", "RAW", 0);
    assert(snap.tablet_capable && !snap.osk_capable);
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    assert(find_block(&layout, PANEL_BLOCK_OSK) < 0);

    panel_set_osk_state(1);
    panel_snapshot_take(&snap, "home", "", "RAW", 0);
    assert(snap.osk_capable && snap.osk_state == 1);
    panel_set_osk_state(0);
    puts("PASS top bar respects osk policy overrides and keeps open OSK block visible");

    /* 7. Tablet mode active: Home and Close buttons appear next to LOCachy when allowed,
     * and narrow portrait screens keep Volume, Tablet, and Kbd reachable. */
    write_rc(NULL);
    write_state("capable=\"1\"\ntablet=\"1\"\n");
    panel_snapshot_take(&snap, "edge", "", "RAW", 0);
    snap.can_home = 1;
    snap.can_close = 1;
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    int li = find_block(&layout, PANEL_BLOCK_LOCACHY);
    int hi = find_block(&layout, PANEL_BLOCK_HOME);
    int ci = find_block(&layout, PANEL_BLOCK_CLOSE);
    assert(li >= 0 && hi >= 0 && ci >= 0);
    assert(layout.hits[li].x1 <= layout.hits[hi].x0 && layout.hits[hi].x1 < layout.hits[ci].x0);
    assert(layout.mid_x0 >= layout.hits[ci].x1);

    /* Laptop mode (tablet=0): Home and Close buttons stay hidden even if can_home/can_close set. */
    write_state("capable=\"1\"\ntablet=\"0\"\n");
    panel_snapshot_take(&snap, "edge", "", "RAW", 0);
    snap.can_home = 1;
    snap.can_close = 1;
    panel_snapshot_draw(&snap, px, 1920, 36, 1920, 0, &layout);
    assert(find_block(&layout, PANEL_BLOCK_HOME) < 0 && find_block(&layout, PANEL_BLOCK_CLOSE) < 0);

    /* Narrow portrait tablet (600px wide): Home, Close, Volume, Tablet, and Kbd all remain clickable. */
    write_state("capable=\"1\"\ntablet=\"1\"\n");
    panel_snapshot_take(&snap, "edge", "", "RAW", 0);
    snap.can_home = 1;
    snap.can_close = 1;
    panel_snapshot_draw(&snap, px, 600, 36, 600, 0, &layout);
    assert(find_block(&layout, PANEL_BLOCK_HOME) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_CLOSE) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_VOLUME) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_TABLET) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_OSK) >= 0);

    /* Same narrow portrait tablet bar with reserve > 0 (open windows): essential controls
     * stay clickable AND usable taskbar space is preserved between mid_x0 and mid_x1. */
    const struct panel_font *rf = panel_font(36 / 2, 0);
    int rw = 0, rh = 0;
    panel_font_size(rf, &rw, &rh);
    assert(rw > 0);
    panel_snapshot_draw(&snap, px, 600, 36, 600, 32 * rw, &layout);
    assert(find_block(&layout, PANEL_BLOCK_LOCACHY) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_HOME) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_CLOSE) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_VOLUME) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_TABLET) >= 0);
    assert(find_block(&layout, PANEL_BLOCK_OSK) >= 0);
    assert(layout.mid_x1 - layout.mid_x0 >= 16 * rw);
    puts("PASS tablet mode shows Home/Close buttons and keeps Vol/Tablet/Kbd reachable with taskbar room on narrow portrait bars");

    unlink(tablet_state_path);
    unlink(rc_conf_path);
    return 0;
}
