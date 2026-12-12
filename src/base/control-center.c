/*
 * Shared Control Center (base/control-center.c):
 * One implementation for both the Wayland top bar (progs/bar.c) and direct KMS
 * framebuffer programs (base/screen.c). Handles rc.conf item visibility,
 * live volume/brightness/auto-rotate/built-in-input/Bluetooth controls, layout,
 * rendering and pointer/touch interaction.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "control-center.h"
#include "panel.h"
#include "theme.h"

#ifndef CC_IIO_DIR
#define CC_IIO_DIR "/sys/bus/iio/devices"
#endif

__attribute__((weak)) int base_audio_sinks(struct base_audio_sink *out, int max);
__attribute__((weak)) int base_audio_set_default(const char *name);
__attribute__((weak)) void base_audio_feedback(void);

static void cc_refresh_audio_extra(struct cc_state *cc)
{
    cc->vol_sink_label[0] = '\0';
    cc->sink_count = 0;
    if (!cc->have_vol) return;
    if (base_audio_sinks) {
        int ns = base_audio_sinks(cc->audio_sinks, CC_AUDIO_MAX);
        if (ns > 0) {
            cc->sink_count = base_clamp(ns, 0, CC_AUDIO_MAX);
            int def = 0;
            for (int i = 0; i < cc->sink_count; i++) {
                if (cc->audio_sinks[i].is_default) { def = i; break; }
            }
            base_copy_z(cc->vol_sink_label, sizeof cc->vol_sink_label, cc->audio_sinks[def].label);
        }
    }
}

static int cc_px(int logical, uint32_t s120)
{
    int v = (int)(((int64_t)logical * (s120 > 0 ? (int64_t)s120 : 120) + 60) / 120);
    return v > 0 ? v : 1;
}

static int cc_has_iio_accel(void)
{
    DIR *d = opendir(CC_IIO_DIR);
    if (!d) return 0;
    int found = 0;
    for (struct dirent *e; !found && (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.') continue;
        char path[320];
        int n = snprintf(path, sizeof path, "%s/%s/in_accel_x_raw", CC_IIO_DIR, e->d_name);
        if (n > 0 && (size_t)n < sizeof path && access(path, R_OK) == 0) found = 1;
    }
    closedir(d);
    return found;
}

struct cc_rc_probe {
    char items[256];
    char auto_rotate[32];
    char disable_input[32];
    char internal_input[256];
    char osk[32];
    int has_items;
};

static void cc_on_rc(const char *name, const char *value, void *arg)
{
    struct cc_rc_probe *p = arg;
    if (!strcmp(name, "control_center_items")) {
        base_copy_z(p->items, sizeof p->items, value);
        p->has_items = 1;
    } else if (!strcmp(name, "auto_rotate")) {
        base_copy_z(p->auto_rotate, sizeof p->auto_rotate, value);
    } else if (!strcmp(name, "tablet_disable_input")) {
        base_copy_z(p->disable_input, sizeof p->disable_input, value);
    } else if (!strcmp(name, "internal_input")) {
        base_copy_z(p->internal_input, sizeof p->internal_input, value);
    } else if (!strcmp(name, "osk")) {
        base_copy_z(p->osk, sizeof p->osk, value);
    }
}

void cc_init(struct cc_state *cc)
{
    if (!cc) return;
    memset(cc, 0, sizeof *cc);
    cc->items_mask = CC_ITEMS_DEFAULT;
    cc->bt_pwr = -1;
    cc->hover_idx = -1;
}

void cc_refresh(struct cc_state *cc, const struct cc_host *host)
{
    if (!cc) return;
    if (host) cc->host = *host;

    struct cc_rc_probe p;
    memset(&p, 0, sizeof p);
    (void)rc_read(cc_on_rc, &p);
    cc->items_mask = p.has_items ? cc_items_parse(p.items) : CC_ITEMS_DEFAULT;

    int cap = 0, tab = 0;
    if (base_tablet_state(TABLET_STATE, &cap, &tab) == 0) {
        cc->tablet_capable = cap;
        cc->tablet_on = tab;
    } else {
        cc->tablet_capable = 0;
        cc->tablet_on = 0;
    }

    cc->has_accel = cc_has_iio_accel();
    if (!p.auto_rotate[0]) base_copy_z(p.auto_rotate, sizeof p.auto_rotate, "off");
    cc->rotate_on = !strcmp(p.auto_rotate, "on") ||
                    (!strcmp(p.auto_rotate, "tablet") && cc->tablet_on);

    cc->has_internal_input = p.internal_input[strspn(p.internal_input, " \t")] != '\0';
    if (!p.disable_input[0]) base_copy_z(p.disable_input, sizeof p.disable_input, "off");
    int suppressed = !strcmp(p.disable_input, "on") ||
                     (!strcmp(p.disable_input, "tablet") && cc->tablet_on);
    cc->input_enabled = !suppressed;

    if (p.osk[0]) {
        cc->host.osk_available = strcmp(p.osk, "off") != 0 || cc->host.osk_open;
    }

    int vp = 0, vm = 0, bc = 0, bm = 0;
    cc->have_vol = base_audio_get(&vp, &vm) == 0;
    if (cc->have_vol) {
        cc->vol_pct = base_clamp(vp, 0, 100);
        cc->vol_muted = vm != 0;
    }
    cc_refresh_audio_extra(cc);
    cc->have_bri = base_brightness_get(&bc, &bm) == 0 && bm > 0;
    if (cc->have_bri) cc->bri_pct = base_clamp((bc * 100 + bm / 2) / bm, 0, 100);

    cc->bt_pwr = base_bt_powered();
    cc->bt_count = base_clamp(base_bt_paired(cc->bt_devs, CC_BT_MAX), 0, CC_BT_MAX);
}

int cc_slider_pct(int px, int x0, int x1)
{
    if (x1 <= x0 || px <= x0) return 0;
    if (px >= x1) return 100;
    return base_clamp(((px - x0) * 100 + (x1 - x0) / 2) / (x1 - x0), 0, 100);
}

struct cc_btn_item {
    const char *label;
    enum cc_hit_kind kind;
    int on;
};

static int cc_collect_toggles(const struct cc_state *cc, struct cc_btn_item *out, int max)
{
    int n = 0;
    uint32_t m = cc->items_mask;
    if ((m & CC_ITEM_ROTATE) && cc->has_accel && n < max)
        out[n++] = (struct cc_btn_item){ cc->rotate_on ? _("Rotate on") : _("Rotate lock"),
                                         CC_HIT_TOGGLE_ROTATE, cc->rotate_on };
    if ((m & CC_ITEM_INPUT) && cc->has_internal_input && n < max)
        out[n++] = (struct cc_btn_item){ cc->input_enabled ? _("Kbd/Pad on") : _("Kbd/Pad off"),
                                         CC_HIT_TOGGLE_INPUT, cc->input_enabled };
    if ((m & CC_ITEM_TABLET) && cc->tablet_capable && n < max)
        out[n++] = (struct cc_btn_item){ cc->tablet_on ? _("Tablet on") : _("Tablet off"),
                                         CC_HIT_TOGGLE_TABLET, cc->tablet_on };
    if ((m & CC_ITEM_OSK) && (cc->host.osk_available || cc->host.osk_open) && n < max)
        out[n++] = (struct cc_btn_item){ cc->host.osk_open ? _("OSK on") : _("OSK off"),
                                         CC_HIT_TOGGLE_OSK, cc->host.osk_open };
    if ((m & CC_ITEM_BT) && cc->bt_pwr >= 0 && n < max)
        out[n++] = (struct cc_btn_item){ cc->bt_pwr ? _("BT on") : _("BT off"),
                                         CC_HIT_TOGGLE_BT, cc->bt_pwr > 0 };
    return n;
}

static int cc_collect_actions(const struct cc_state *cc, struct cc_btn_item *out, int max)
{
    int n = 0;
    uint32_t m = cc->items_mask;
    if ((m & CC_ITEM_LOCK) && cc->host.can_lock && n < max)
        out[n++] = (struct cc_btn_item){ _("Lock"), CC_HIT_ACT_LOCK, 0 };
    if ((m & CC_ITEM_HOME) && cc->host.can_home && n < max)
        out[n++] = (struct cc_btn_item){ C_("nav", "Home"), CC_HIT_ACT_HOME, 0 };
    if ((m & CC_ITEM_OVERVIEW) && cc->host.can_overview && n < max)
        out[n++] = (struct cc_btn_item){ _("Overview"), CC_HIT_TOOL_OVERVIEW, 0 };
    if ((m & CC_ITEM_MIXER) && cc->host.can_tools && n < max)
        out[n++] = (struct cc_btn_item){ _("Mixer"), CC_HIT_TOOL_MIXER, 0 };
    if ((m & CC_ITEM_BT) && cc->host.can_tools && cc->bt_pwr >= 0 && n < max)
        out[n++] = (struct cc_btn_item){ _("BT"), CC_HIT_TOOL_BT, 0 };
    if ((m & CC_ITEM_NET) && cc->host.can_tools && n < max)
        out[n++] = (struct cc_btn_item){ _("Net"), CC_HIT_TOOL_NET, 0 };
    if ((m & CC_ITEM_SETTINGS) && cc->host.can_tools && n < max)
        out[n++] = (struct cc_btn_item){ _("Settings"), CC_HIT_TOOL_SETTINGS, 0 };
    return n;
}

static int cc_grid_rows(int count, int cols)
{
    return count > 0 ? (count + cols - 1) / cols : 0;
}

void cc_layout_size(const struct cc_state *cc, uint32_t s120, int max_w_px, int max_h_px,
                    int *out_w_px, int *out_h_px)
{
    int pad = cc_px(10, s120);
    int gap = cc_px(8, s120);
    int bgap = gap / 2 > 2 ? gap / 2 : 2;
    int title_h = cc_px(30, s120);
    int hdr_h = cc_px(24, s120);
    int slider_h = cc_px(36, s120);
    int btn_h = cc_px(38, s120);
    int bt_row_h = cc_px(34, s120);

    int w = cc_px(CC_LOGICAL_W, s120);
    if (max_w_px > 0 && w > max_w_px) w = max_w_px;

    int show_vol = (cc->items_mask & CC_ITEM_VOLUME) && cc->have_vol;
    int show_bri = (cc->items_mask & CC_ITEM_BRIGHTNESS) && cc->have_bri;
    struct cc_btn_item toggles[6], actions[8];
    int nt = cc_collect_toggles(cc, toggles, 6);
    int na = cc_collect_actions(cc, actions, 8);
    int show_bt_list = (cc->items_mask & CC_ITEM_BT) && cc->bt_count > 0;

    int h = pad + title_h + gap;
    int sections = 0;
    if (show_vol) {
        h += hdr_h + slider_h + gap;
        if (cc->sink_count > 1) h += cc->sink_count * (bt_row_h + gap / 2);
        sections++;
    }
    if (show_bri) { h += hdr_h + slider_h + gap; sections++; }
    if (nt > 0) {
        int rows = cc_grid_rows(nt, 3);
        h += rows * btn_h + (rows - 1) * bgap + gap;
        sections++;
    }
    if (show_bt_list) {
        h += hdr_h + cc->bt_count * (bt_row_h + gap / 2) + gap / 2;
        sections++;
    }
    if (na > 0) {
        int rows = cc_grid_rows(na, 4);
        h += rows * btn_h + (rows - 1) * bgap + gap;
        sections++;
    }
    if (!sections) h += hdr_h + gap;
    h += pad - gap; /* replace trailing gap with bottom pad */
    if (h < pad * 2 + title_h) h = pad * 2 + title_h;
    if (max_h_px > 0 && h > max_h_px) h = max_h_px;

    if (out_w_px) *out_w_px = w;
    if (out_h_px) *out_h_px = h;
}

static void cc_add_hit(struct cc_state *cc, int x0, int y0, int x1, int y1, enum cc_hit_kind kind, int index)
{
    if (cc->nhits >= CC_HITS_MAX || x1 <= x0 || y1 <= y0) return;
    cc->hits[cc->nhits++] = (struct cc_hit){ x0, y0, x1, y1, kind, index };
}

static int cc_hit_at(const struct cc_state *cc, int px, int py)
{
    for (int i = 0; i < cc->nhits; i++) {
        const struct cc_hit *h = &cc->hits[i];
        if (px >= h->x0 && px < h->x1 && py >= h->y0 && py < h->y1) return i;
    }
    return -1;
}

static void cc_draw_btn(uint32_t *px, int bw, int bh, int stride, int ox, int oy,
                        int x0, int y0, int x1, int y1,
                        const char *label, int active_on, int hovered, const struct panel_font *f)
{
    uint32_t bg = (hovered || active_on) ? theme_argb(THEME_ACCENT, 0xFF46669Au)
                                         : theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
    uint32_t fg = (hovered || active_on) ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu)
                                         : theme_argb(THEME_FG, 0xFFD0D0D0u);
    uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
    int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) return;
    panel_fill(px, bw, bh, stride, ox + x0, oy + y0, w, h, bg);
    panel_fill(px, bw, bh, stride, ox + x0, oy + y0, w, 1, border);
    panel_fill(px, bw, bh, stride, ox + x0, oy + y1 - 1, w, 1, border);
    panel_fill(px, bw, bh, stride, ox + x0, oy + y0, 1, h, border);
    panel_fill(px, bw, bh, stride, ox + x1 - 1, oy + y0, 1, h, border);
    if (!f || !label || !label[0]) return;
    int cw = 0, ch = 0;
    panel_font_size(f, &cw, &ch);
    char fit[64];
    int avail = w - 6;
    panel_text_fit(fit, sizeof fit, label, avail > 0 ? avail : 0, f);
    int tw = panel_text_width(fit, f);
    panel_text(px, bw, bh, stride, ox + x0 + (w - tw) / 2, oy + y0 + (h - ch) / 2, fit, fg, bg, f);
}

static void cc_draw_slider_row(struct cc_state *cc, uint32_t *px, int bw, int bh, int stride,
                               int ox, int oy, int pw, int pad, int y, int row_h, int pct, int muted,
                               enum cc_hit_kind minus_k, enum cc_hit_kind slider_k, enum cc_hit_kind plus_k,
                               int *track_x0, int *track_x1, const struct panel_font *f)
{
    int step_w = row_h, gap = pad / 2;
    int m0 = pad, m1 = m0 + step_w, p1 = pw - pad, p0 = p1 - step_w;
    int t0 = m1 + gap, t1 = p0 - gap;
    int idx_m = cc->nhits;
    cc_add_hit(cc, m0, y, m1, y + row_h, minus_k, 0);
    if (px) cc_draw_btn(px, bw, bh, stride, ox, oy, m0, y, m1, y + row_h, "-", 0, cc->hover_idx == idx_m, f);

    int idx_s = cc->nhits;
    cc_add_hit(cc, t0, y, t1, y + row_h, slider_k, 0);
    if (track_x0) *track_x0 = t0;
    if (track_x1) *track_x1 = t1;
    if (px && t1 > t0) {
        uint32_t track_bg = theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
        uint32_t fill_c = muted ? theme_argb(THEME_DIM, 0xFF687890u)
                                : theme_argb(THEME_ACCENT, 0xFF46669Au);
        uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
        uint32_t knob_c = cc->hover_idx == idx_s ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu)
                                                 : theme_argb(THEME_FG, 0xFFD0D0D0u);
        int bar_h = row_h / 2, by = y + (row_h - bar_h) / 2;
        panel_fill(px, bw, bh, stride, ox + t0, oy + by, t1 - t0, bar_h, track_bg);
        int fill_w = (t1 - t0) * base_clamp(pct, 0, 100) / 100;
        if (fill_w > 0) panel_fill(px, bw, bh, stride, ox + t0, oy + by, fill_w, bar_h, fill_c);
        panel_fill(px, bw, bh, stride, ox + t0, oy + by, t1 - t0, 1, border);
        panel_fill(px, bw, bh, stride, ox + t0, oy + by + bar_h - 1, t1 - t0, 1, border);
        int knob_w = row_h / 4 > 4 ? row_h / 4 : 4;
        int kx = base_clamp(t0 + fill_w - knob_w / 2, t0, t1 - knob_w);
        panel_fill(px, bw, bh, stride, ox + kx, oy + y + row_h / 6, knob_w, row_h * 2 / 3, knob_c);
    }

    int idx_p = cc->nhits;
    cc_add_hit(cc, p0, y, p1, y + row_h, plus_k, 0);
    if (px) cc_draw_btn(px, bw, bh, stride, ox, oy, p0, y, p1, y + row_h, "+", 0, cc->hover_idx == idx_p, f);
}

static int cc_draw_grid(struct cc_state *cc, uint32_t *px, int bw, int bh, int stride,
                        int ox, int oy, int pw, int pad, int y, int max_y, int btn_h, int gap, int max_cols,
                        const struct cc_btn_item *items, int count, const struct panel_font *f)
{
    if (count <= 0) return y;
    int row_w = pw - 2 * pad, bgap = gap / 2 > 2 ? gap / 2 : 2;
    int rows = cc_grid_rows(count, max_cols);
    int idx = 0;
    for (int r = 0; r < rows; r++) {
        if (y + btn_h > max_y) break;
        int rem = count - idx;
        int cols = rem < max_cols ? rem : max_cols;
        int tw = (row_w - bgap * (cols - 1)) / cols;
        for (int c = 0; c < cols; c++, idx++) {
            int bx0 = pad + c * (tw + bgap);
            int bx1 = c == cols - 1 ? pw - pad : bx0 + tw;
            int hidx = cc->nhits;
            cc_add_hit(cc, bx0, y, bx1, y + btn_h, items[idx].kind, 0);
            if (px) cc_draw_btn(px, bw, bh, stride, ox, oy, bx0, y, bx1, y + btn_h,
                                items[idx].label, items[idx].on, cc->hover_idx == hidx, f);
        }
        y += btn_h + (r + 1 < rows ? bgap : gap);
    }
    return y;
}

void cc_paint(struct cc_state *cc, uint32_t *px, int buf_w, int buf_h, int stride,
              int ox, int oy, int panel_w, int panel_h, uint32_t s120)
{
    if (!cc || panel_w <= 0 || panel_h <= 0) return;
    int row_px = text_px((s120 > 0 ? s120 : 120) / 120.0);
    const struct panel_font *f = panel_font(row_px, 0);
    const struct panel_font *fb = panel_font(row_px, 1);
    int cw = 0, ch = row_px;
    if (f) panel_font_size(f, &cw, &ch);
    uint32_t bg = theme_argb(THEME_PANEL, 0xFF203048u);
    uint32_t fg = theme_argb(THEME_FG, 0xFFD0D0D0u);
    uint32_t dim = theme_argb(THEME_DIM, 0xFF9BAAB8u);
    uint32_t accent_t = theme_argb(THEME_ACCENT_TEXT, 0xFFB8D8FFu);
    uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);

    if (px) {
        panel_fill(px, buf_w, buf_h, stride, ox, oy, panel_w, panel_h, bg);
        panel_fill(px, buf_w, buf_h, stride, ox, oy, panel_w, 2, border);
        panel_fill(px, buf_w, buf_h, stride, ox, oy + panel_h - 2, panel_w, 2, border);
        panel_fill(px, buf_w, buf_h, stride, ox, oy, 2, panel_h, border);
        panel_fill(px, buf_w, buf_h, stride, ox + panel_w - 2, oy, 2, panel_h, border);
    }

    cc->nhits = 0;
    cc->vol_track_x0 = cc->vol_track_x1 = 0;
    cc->bri_track_x0 = cc->bri_track_x1 = 0;

    int pad = cc_px(10, s120);
    int gap = cc_px(8, s120);
    int title_h = cc_px(30, s120);
    int hdr_h = cc_px(24, s120);
    int slider_h = cc_px(36, s120);
    int btn_h = cc_px(38, s120);
    int bt_row_h = cc_px(34, s120);
    int y = pad;
    char lbl[96];

    /* Header row: title + [Edit] + [X]. */
    int close_w = title_h;
    int close_x0 = panel_w - pad - close_w;
    int right_edge = close_x0;
    if (cc->host.can_tools) {
        int edit_w = cc_px(64, s120);
        int edit_x0 = close_x0 - gap / 2 - edit_w;
        int idx_edit = cc->nhits;
        cc_add_hit(cc, edit_x0, y, edit_x0 + edit_w, y + title_h, CC_HIT_EDIT, 0);
        if (px) cc_draw_btn(px, buf_w, buf_h, stride, ox, oy, edit_x0, y, edit_x0 + edit_w, y + title_h,
                            _("Edit"), 0, cc->hover_idx == idx_edit, f);
        right_edge = edit_x0 - gap / 2;
    }
    {
        int idx_close = cc->nhits;
        cc_add_hit(cc, close_x0, y, close_x0 + close_w, y + title_h, CC_HIT_CLOSE, 0);
        if (px) cc_draw_btn(px, buf_w, buf_h, stride, ox, oy, close_x0, y, close_x0 + close_w, y + title_h,
                            "X", 0, cc->hover_idx == idx_close, fb ? fb : f);
    }
    if (px) {
        char fit[64];
        int avail = right_edge - pad;
        panel_text_fit(fit, sizeof fit, _("Control Center"), avail > 0 ? avail : 0, fb ? fb : f);
        panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (title_h - ch) / 2, fit, accent_t, bg, fb ? fb : f);
        panel_fill(px, buf_w, buf_h, stride, ox + pad, oy + y + title_h + gap / 2, panel_w - 2 * pad, 1, border);
    }
    y += title_h + gap;

    int sections = 0;
    if ((cc->items_mask & CC_ITEM_VOLUME) && cc->have_vol && y + hdr_h + slider_h <= panel_h - pad) {
        int mw = cc_px(72, s120);
        int mute_x0 = panel_w - pad - mw;
        int idx_mute = cc->nhits;
        cc_add_hit(cc, mute_x0, y, panel_w - pad, y + hdr_h, CC_HIT_VOL_MUTE, 0);
        if (px) {
            cc_draw_btn(px, buf_w, buf_h, stride, ox, oy, mute_x0, y, panel_w - pad, y + hdr_h,
                        cc->vol_muted ? _("Unmute") : _("Mute"), cc->vol_muted, cc->hover_idx == idx_mute, f);
            char vol_lbl[192], fit[192];
            if (cc->vol_sink_label[0]) {
                if (cc->vol_muted) snprintf(vol_lbl, sizeof vol_lbl, _("Volume Muted · %s"), cc->vol_sink_label);
                else snprintf(vol_lbl, sizeof vol_lbl, _("Volume %d%% · %s"), cc->vol_pct, cc->vol_sink_label);
            } else {
                if (cc->vol_muted) snprintf(vol_lbl, sizeof vol_lbl, "%s", _("Volume Muted"));
                else snprintf(vol_lbl, sizeof vol_lbl, _("Volume %d%%"), cc->vol_pct);
            }
            int avail = mute_x0 - pad - gap / 2;
            panel_text_fit(fit, sizeof fit, vol_lbl, avail > 0 ? avail : 0, fb ? fb : f);
            panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (hdr_h - ch) / 2, fit, fg, bg, fb ? fb : f);
        }
        y += hdr_h;
        cc_draw_slider_row(cc, px, buf_w, buf_h, stride, ox, oy, panel_w, pad, y, slider_h,
                           cc->vol_pct, cc->vol_muted,
                           CC_HIT_VOL_MINUS, CC_HIT_VOL_SLIDER, CC_HIT_VOL_PLUS,
                           &cc->vol_track_x0, &cc->vol_track_x1, fb ? fb : f);
        y += slider_h + gap;
        if (cc->sink_count > 1) {
            int act_w = cc_px(84, s120);
            for (int i = 0; i < cc->sink_count && y + bt_row_h <= panel_h - pad; i++) {
                const struct base_audio_sink *s = &cc->audio_sinks[i];
                int hidx = cc->nhits;
                cc_add_hit(cc, pad, y, panel_w - pad, y + bt_row_h, CC_HIT_AUDIO_SINK, i);
                if (px) {
                    char fit[128];
                    int name_w = panel_w - 2 * pad - act_w - gap;
                    panel_text_fit(fit, sizeof fit, s->label[0] ? s->label : s->name,
                                   name_w > 0 ? name_w : 0, f);
                    panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (bt_row_h - ch) / 2, fit, fg, bg, f);
                    cc_draw_btn(px, buf_w, buf_h, stride, ox, oy, panel_w - pad - act_w, y, panel_w - pad,
                                y + bt_row_h, s->is_default ? _("Default") : _("Use"), s->is_default,
                                cc->hover_idx == hidx, f);
                }
                y += bt_row_h + gap / 2;
            }
        }
        sections++;
    }

    if ((cc->items_mask & CC_ITEM_BRIGHTNESS) && cc->have_bri && y + hdr_h + slider_h <= panel_h - pad) {
        if (px) {
            snprintf(lbl, sizeof lbl, _("Brightness %d%%"), cc->bri_pct);
            panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (hdr_h - ch) / 2, lbl, fg, bg, fb ? fb : f);
        }
        y += hdr_h;
        cc_draw_slider_row(cc, px, buf_w, buf_h, stride, ox, oy, panel_w, pad, y, slider_h,
                           cc->bri_pct, 0,
                           CC_HIT_BRI_MINUS, CC_HIT_BRI_SLIDER, CC_HIT_BRI_PLUS,
                           &cc->bri_track_x0, &cc->bri_track_x1, fb ? fb : f);
        y += slider_h + gap;
        sections++;
    }

    struct cc_btn_item toggles[6];
    int nt = cc_collect_toggles(cc, toggles, 6);
    if (nt > 0 && y + btn_h <= panel_h - pad) {
        y = cc_draw_grid(cc, px, buf_w, buf_h, stride, ox, oy, panel_w, pad, y, panel_h - pad, btn_h, gap, 3,
                         toggles, nt, f);
        sections++;
    }

    if ((cc->items_mask & CC_ITEM_BT) && cc->bt_count > 0 && y + hdr_h + bt_row_h <= panel_h - pad) {
        if (px) panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (hdr_h - ch) / 2,
                           _("Bluetooth"), accent_t, bg, fb ? fb : f);
        y += hdr_h;
        int act_w = cc_px(96, s120);
        for (int i = 0; i < cc->bt_count && y + bt_row_h <= panel_h - pad; i++) {
            const struct base_bt_device *d = &cc->bt_devs[i];
            int hidx = cc->nhits;
            cc_add_hit(cc, pad, y, panel_w - pad, y + bt_row_h, CC_HIT_BT_DEVICE, i);
            if (px) {
                char fit[64];
                int name_w = panel_w - 2 * pad - act_w - gap;
                panel_text_fit(fit, sizeof fit, d->name[0] ? d->name : d->path, name_w > 0 ? name_w : 0, f);
                panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (bt_row_h - ch) / 2, fit, fg, bg, f);
                cc_draw_btn(px, buf_w, buf_h, stride, ox, oy, panel_w - pad - act_w, y, panel_w - pad, y + bt_row_h,
                            d->connected ? _("Disconnect") : _("Connect"), d->connected,
                            cc->hover_idx == hidx, f);
            }
            y += bt_row_h + gap / 2;
        }
        y += gap / 2;
        sections++;
    }

    struct cc_btn_item actions[8];
    int na = cc_collect_actions(cc, actions, 8);
    if (na > 0 && y + btn_h <= panel_h - pad) {
        y = cc_draw_grid(cc, px, buf_w, buf_h, stride, ox, oy, panel_w, pad, y, panel_h - pad, btn_h, gap, 4,
                         actions, na, f);
        sections++;
    }

    if (!sections && px && y + hdr_h <= panel_h - pad) {
        char fit[96];
        panel_text_fit(fit, sizeof fit, _("No controls enabled. Select Edit to configure."),
                       panel_w - 2 * pad, f);
        panel_text(px, buf_w, buf_h, stride, ox + pad, oy + y + (hdr_h - ch) / 2, fit, dim, bg, f);
    }
}

static void cc_emit(const struct cc_state *cc, enum cc_action act)
{
    if (cc && cc->host.on_action && act != CC_ACT_NONE) cc->host.on_action(act, cc->host.arg);
}

static int cc_apply_slider(struct cc_state *cc, enum cc_hit_kind kind, int px)
{
    if (kind == CC_HIT_VOL_SLIDER && cc->have_vol) {
        int pct = cc_slider_pct(px, cc->vol_track_x0, cc->vol_track_x1);
        if (pct != cc->vol_pct || cc->vol_muted) {
            cc->vol_pct = pct;
            cc->vol_muted = 0;
            base_audio_set(pct, 1);
            cc_emit(cc, CC_ACT_CHANGED);
            return 1;
        }
    } else if (kind == CC_HIT_BRI_SLIDER && cc->have_bri) {
        int pct = cc_slider_pct(px, cc->bri_track_x0, cc->bri_track_x1);
        if (pct != cc->bri_pct) {
            cc->bri_pct = pct;
            base_brightness_set(pct, 100);
            cc_emit(cc, CC_ACT_CHANGED);
            return 1;
        }
    }
    return 0;
}

static int cc_activate_hit(struct cc_state *cc, const struct cc_hit *h)
{
    if (!h) return 0;
    switch (h->kind) {
    case CC_HIT_CLOSE:
        cc_emit(cc, CC_ACT_CLOSE);
        return 1;
    case CC_HIT_EDIT:
        cc_emit(cc, CC_ACT_TOOL_EDIT);
        return 1;
    case CC_HIT_VOL_MUTE: {
        /* The button unmutes without the feedback sound the mute key plays,
         * as a desktop volume applet's mute button does (plasma-pa). */
        int vp = 0, vm = 0;
        if (base_audio_get(&vp, &vm) == 0 && vm) base_audio_set(vp, 1);
        else base_audio_key(K_VOL_MUTE, NULL, 0);
        if (base_audio_get(&vp, &vm) == 0) {
            cc->vol_pct = base_clamp(vp, 0, 100);
            cc->vol_muted = vm != 0;
        }
        cc_emit(cc, CC_ACT_CHANGED);
        return 1;
    }
    case CC_HIT_AUDIO_SINK:
        if (h->index >= 0 && h->index < cc->sink_count && base_audio_set_default) {
            struct base_audio_sink *s = &cc->audio_sinks[h->index];
            if (base_audio_set_default(s->name) == 0) {
                char chosen[sizeof s->name];
                base_copy_z(chosen, sizeof chosen, s->name);
                int vp = 0, vm = 0;
                if (base_audio_get(&vp, &vm) == 0) {
                    cc->vol_pct = base_clamp(vp, 0, 100);
                    cc->vol_muted = vm != 0;
                }
                int got_new = 0;
                if (base_audio_sinks) {
                    int ns = base_audio_sinks(cc->audio_sinks, CC_AUDIO_MAX);
                    if (ns > 0) {
                        cc->sink_count = base_clamp(ns, 0, CC_AUDIO_MAX);
                        for (int i = 0; i < cc->sink_count; i++) {
                            if (cc->audio_sinks[i].is_default && !strcmp(cc->audio_sinks[i].name, chosen))
                                got_new = 1;
                        }
                    }
                }
                for (int i = 0; i < cc->sink_count; i++) {
                    if (!got_new) cc->audio_sinks[i].is_default = !strcmp(cc->audio_sinks[i].name, chosen);
                    if (cc->audio_sinks[i].is_default)
                        base_copy_z(cc->vol_sink_label, sizeof cc->vol_sink_label, cc->audio_sinks[i].label);
                }
                cc_emit(cc, CC_ACT_CHANGED);
                return 1;
            }
        }
        return 0;
    case CC_HIT_VOL_MINUS:
    case CC_HIT_VOL_PLUS:
        if (cc->have_vol) {
            cc->vol_pct = base_clamp(cc->vol_pct + (h->kind == CC_HIT_VOL_PLUS ? 5 : -5), 0, 100);
            cc->vol_muted = 0;
            if (base_audio_set(cc->vol_pct, 1) == 0 && base_audio_feedback) base_audio_feedback();
            cc_emit(cc, CC_ACT_CHANGED);
            return 1;
        }
        return 0;
    case CC_HIT_BRI_MINUS:
    case CC_HIT_BRI_PLUS:
        if (cc->have_bri) {
            cc->bri_pct = base_clamp(cc->bri_pct + (h->kind == CC_HIT_BRI_PLUS ? 10 : -10), 1, 100);
            base_brightness_set(cc->bri_pct, 100);
            cc_emit(cc, CC_ACT_CHANGED);
            return 1;
        }
        return 0;
    case CC_HIT_TOGGLE_ROTATE:
        if (cc->has_accel) {
            int next = !cc->rotate_on;
            if (rc_set("auto_rotate", next ? "on" : "off") == 0) {
                cc->rotate_on = next;
                cc_emit(cc, CC_ACT_CHANGED);
                return 1;
            }
        }
        return 0;
    case CC_HIT_TOGGLE_INPUT:
        if (cc->has_internal_input) {
            int next_enabled = !cc->input_enabled;
            if (rc_set("tablet_disable_input", next_enabled ? "off" : "on") == 0) {
                cc->input_enabled = next_enabled;
                cc_emit(cc, CC_ACT_RELOAD_INIT);
                cc_emit(cc, CC_ACT_CHANGED);
                return 1;
            }
        }
        return 0;
    case CC_HIT_TOGGLE_TABLET:
        cc_emit(cc, CC_ACT_TABLET_TOGGLE);
        return 1;
    case CC_HIT_TOGGLE_OSK:
        cc_emit(cc, CC_ACT_OSK_TOGGLE);
        return 1;
    case CC_HIT_TOGGLE_BT:
        if (cc->bt_pwr >= 0) {
            int next = !cc->bt_pwr;
            if (base_bt_set_power(next) == 0) cc->bt_pwr = next;
            cc_emit(cc, CC_ACT_CHANGED);
            return 1;
        }
        return 0;
    case CC_HIT_BT_DEVICE:
        if (h->index >= 0 && h->index < cc->bt_count) {
            struct base_bt_device *d = &cc->bt_devs[h->index];
            int next = !d->connected;
            if (base_bt_connect(d->path, next) == 0) d->connected = next;
            cc_emit(cc, CC_ACT_CHANGED);
            return 1;
        }
        return 0;
    case CC_HIT_ACT_LOCK:
        cc_emit(cc, CC_ACT_LOCK);
        return 1;
    case CC_HIT_ACT_HOME:
        cc_emit(cc, CC_ACT_HOME);
        return 1;
    case CC_HIT_TOOL_OVERVIEW:
        cc_emit(cc, CC_ACT_OVERVIEW);
        return 1;
    case CC_HIT_TOOL_MIXER:
        cc_emit(cc, CC_ACT_TOOL_MIXER);
        return 1;
    case CC_HIT_TOOL_BT:
        cc_emit(cc, CC_ACT_TOOL_BT);
        return 1;
    case CC_HIT_TOOL_NET:
        cc_emit(cc, CC_ACT_TOOL_NET);
        return 1;
    case CC_HIT_TOOL_SETTINGS:
        cc_emit(cc, CC_ACT_TOOL_SETTINGS);
        return 1;
    default:
        return 0;
    }
}

int cc_hover(struct cc_state *cc, int px, int py)
{
    if (!cc) return 0;
    if (cc->drag_kind != CC_HIT_NONE) return cc_apply_slider(cc, cc->drag_kind, px);
    int idx = cc_hit_at(cc, px, py);
    if (idx == cc->hover_idx) return 0;
    cc->hover_idx = idx;
    return 1;
}

int cc_press(struct cc_state *cc, int px, int py)
{
    if (!cc) return 0;
    int idx = cc_hit_at(cc, px, py);
    if (idx < 0) return 0;
    const struct cc_hit *h = &cc->hits[idx];
    if (h->kind == CC_HIT_VOL_SLIDER || h->kind == CC_HIT_BRI_SLIDER) {
        cc->drag_kind = h->kind;
        return cc_apply_slider(cc, h->kind, px);
    }
    cc->drag_kind = CC_HIT_NONE;
    return cc_activate_hit(cc, h);
}

int cc_drag(struct cc_state *cc, int px, int py)
{
    (void)py;
    if (!cc || cc->drag_kind == CC_HIT_NONE) return 0;
    return cc_apply_slider(cc, cc->drag_kind, px);
}

int cc_release(struct cc_state *cc)
{
    if (!cc || cc->drag_kind == CC_HIT_NONE) return 0;
    /* The volume slider sounds when let go, as plasma-pa's does. */
    if (cc->drag_kind == CC_HIT_VOL_SLIDER && cc->have_vol && base_audio_feedback) base_audio_feedback();
    cc->drag_kind = CC_HIT_NONE;
    return 0;
}

int cc_cancel(struct cc_state *cc)
{
    if (!cc) return 0;
    cc->drag_kind = CC_HIT_NONE;
    if (cc->hover_idx >= 0) {
        cc->hover_idx = -1;
        return 1;
    }
    return 0;
}
