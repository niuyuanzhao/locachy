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
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "control-center.h"
#include "file-io.h"
#include "internal.h"
#include "panel.h"
#include "theme.h"

#ifndef CC_IIO_DIR
#define CC_IIO_DIR "/sys/bus/iio/devices"
#endif

__attribute__((weak)) int base_audio_sinks(struct base_audio_sink *out, int max);
__attribute__((weak)) int base_audio_set_default(const char *name);
__attribute__((weak)) void base_audio_feedback(void);

static int cc_read_volume(struct cc_state *cc)
{
    int pct = 0, muted = 0;
    if (base_audio_get(&pct, &muted) != 0) return 0;
    cc->vol_pct = base_clamp(pct, 0, 100);
    cc->vol_muted = muted != 0;
    return 1;
}

static int cc_px(int logical, uint32_t s120)
{
    int v = base_scale120(logical, s120 ? s120 : 120);
    return v > 0 ? v : 1;
}

struct cc_rc_probe {
    char items[256];
    char auto_rotate[32];
    char disable_input[32];
    char internal_input[256];
    char osk[32];
};

/* One pass over the layered rc.conf into the probe (rc_read_fields). */
static void cc_rc_probe_read(struct cc_rc_probe *p)
{
    struct conf_field fields[] = {
        { "control_center_items", p->items, sizeof p->items, 0 },
        { "auto_rotate", p->auto_rotate, sizeof p->auto_rotate, 0 },
        { "tablet_disable_input", p->disable_input, sizeof p->disable_input, 0 },
        { "internal_input", p->internal_input, sizeof p->internal_input, 0 },
        { "osk", p->osk, sizeof p->osk, 0 },
    };
    (void)rc_read_fields(fields, sizeof fields / sizeof *fields);
}

int cc_rotation(int tablet_on, int *on, int toggle)
{
    struct cc_rc_probe p = {0};
    cc_rc_probe_read(&p);
    *on = !strcmp(p.auto_rotate, "on") || (!strcmp(p.auto_rotate, "tablet") && tablet_on);
    if (!base_dir_any_attr(CC_IIO_DIR, "in_accel_x_raw")) return 0;
    if (!toggle) return 1;
    /* Turned on in tablet mode, rotation follows tablet mode: a laptop held
     * still does not turn its screen. */
    if (rc_set("auto_rotate", *on ? "off" : tablet_on ? "tablet" : "on") != 0) return 0;
    *on = !*on;
    return 1;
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

    struct cc_rc_probe p = {0};
    cc_rc_probe_read(&p);
    cc->items_mask = cc_items_parse(p.items);

    base_tablet_state(TABLET_STATE, &cc->tablet_capable, &cc->tablet_on);
    cc->awake_on = access(KEEP_AWAKE_STATE, F_OK) == 0;
    cc->rotate_on = !strcmp(p.auto_rotate, "on") || (!strcmp(p.auto_rotate, "tablet") && cc->tablet_on);
    cc->has_accel = base_dir_any_attr(CC_IIO_DIR, "in_accel_x_raw");

    cc->has_internal_input = p.internal_input[strspn(p.internal_input, " \t")] != '\0';
    int suppressed = !strcmp(p.disable_input, "on") ||
                     (!strcmp(p.disable_input, "tablet") && cc->tablet_on);
    cc->input_enabled = !suppressed;

    if (p.osk[0]) {
        cc->host.osk_available = strcmp(p.osk, "off") != 0 || cc->host.osk_open;
    }

    int bc = 0, bm = 0;
    cc->have_vol = cc_read_volume(cc);
    {
        int n = cc->have_vol && base_audio_sinks ? base_audio_sinks(cc->audio_sinks, CC_AUDIO_MAX) : 0, def = 0;
        cc->sink_count = base_clamp(n, 0, CC_AUDIO_MAX);
        while (def < cc->sink_count && !cc->audio_sinks[def].is_default) def++;
        if (def == cc->sink_count) def = 0;
        base_copy_z(cc->vol_sink_label, sizeof cc->vol_sink_label, cc->sink_count ? cc->audio_sinks[def].label : "");
        if (cc->sink_count <= 1) cc->sink_open = 0;
    }
    cc->have_bri = base_brightness_get(&bc, &bm) == 0 && bm > 0;
    if (cc->have_bri) cc->bri_pct = base_clamp((bc * 100 + bm / 2) / bm, 0, 100);

    cc->bt_pwr = base_bt_powered();
    cc->bt_count = base_clamp(base_bt_paired(cc->bt_devs, CC_BT_MAX), 0, CC_BT_MAX);
}

static int cc_slider_pct(int px, int x0, int x1)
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

void cc_layout_size(const struct cc_state *cc, uint32_t s120, int max_w_px, int max_h_px,
                    int *out_w_px, int *out_h_px)
{
    int w = cc_px(CC_LOGICAL_W, s120);
    if (max_w_px > 0 && w > max_w_px) w = max_w_px;
    struct cc_state dry = *cc; /* painting without pixels measures what is shown */
    int h = cc_paint(&dry, NULL, w, INT_MAX / 2, w, 0, 0, w, INT_MAX / 2, s120);
    if (max_h_px > 0 && h > max_h_px) h = max_h_px;
    if (out_w_px) *out_w_px = w;
    if (out_h_px) *out_h_px = h;
}

static int cc_add_hit(struct cc_state *cc, int x0, int y0, int x1, int y1, enum cc_hit_kind kind, int index)
{
    int idx = cc->nhits;
    if (idx < CC_HITS_MAX && x1 > x0 && y1 > y0)
        cc->hits[cc->nhits++] = (struct cc_hit){ x0, y0, x1, y1, kind, index };
    return cc->hover_idx == idx;
}

/* One painting of the panel at (ox, oy) of a buffer; without pixels (px NULL)
 * it only lays out: hits, slider tracks and heights. */
struct cc_canvas {
    struct cc_state *cc;
    uint32_t *px;
    int bw, bh, stride, ox, oy;
    int pw, pad, bottom;             /* the panel's width and margin, and where its content ends */
    int ch;                          /* the height of a row of text */
    uint32_t bg;
    const struct panel_font *f, *fb; /* fb: bold, or f where there is none */
};

static void cc_fill(const struct cc_canvas *v, int x, int y, int w, int h, uint32_t color)
{
    if (v->px) panel_fill(v->px, v->bw, v->bh, v->stride, v->ox + x, v->oy + y, w, h, color);
}

/* s at the left margin, in the middle of a row h high at y, cut to width. */
static void cc_text(const struct cc_canvas *v, int y, int h, const char *s, int width, uint32_t fg,
                    const struct panel_font *f)
{
    if (!v->px) return;
    char fit[192];
    panel_text_fit(fit, sizeof fit, s, width > 0 ? width : 0, f);
    panel_text(v->px, v->bw, v->bh, v->stride, v->ox + v->pad, v->oy + y + (h - v->ch) / 2, fit, fg, v->bg, f);
}

/* With a hit kind, register the whole button; a decorated row can own the hit instead. */
static int cc_button(const struct cc_canvas *v, int x0, int y0, int x1, int y1, enum cc_hit_kind kind, int index,
                     const char *label, int inset, int lit, const struct panel_font *f)
{
    if (kind != CC_HIT_NONE) lit = cc_add_hit(v->cc, x0, y0, x1, y1, kind, index) || lit;
    if (v->px) {
        uint32_t bg = lit ? theme_argb(THEME_ACCENT, 0xFF46669Au) : theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
        uint32_t fg = lit ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu) : theme_argb(THEME_FG, 0xFFD0D0D0u);
        panel_button(v->px, v->bw, v->bh, v->stride, v->ox + x0, v->oy + y0, x1 - x0, y1 - y0, label, inset, f,
                     fg, bg, theme_argb(THEME_BORDER, 0xFF3A4C68u));
    }
    return lit;
}

static void cc_draw_slider_row(const struct cc_canvas *v, int y, int row_h, int pct, int muted,
                               enum cc_hit_kind minus_k, enum cc_hit_kind slider_k, enum cc_hit_kind plus_k,
                               int *track_x0, int *track_x1)
{
    int gap = v->pad / 2, m1 = v->pad + row_h, p1 = v->pw - v->pad, p0 = p1 - row_h;
    int t0 = m1 + gap, t1 = p0 - gap;
    cc_button(v, v->pad, y, m1, y + row_h, minus_k, 0, "-", 0, 0, v->fb);

    int hovered = cc_add_hit(v->cc, t0, y, t1, y + row_h, slider_k, 0);
    *track_x0 = t0;
    *track_x1 = t1;
    if (t1 > t0) {
        uint32_t track_bg = theme_argb(THEME_CONTROL, 0xFF2A3C5Cu);
        uint32_t fill_c = muted ? theme_argb(THEME_DIM, 0xFF687890u)
                                : theme_argb(THEME_ACCENT, 0xFF46669Au);
        uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);
        uint32_t knob_c = hovered ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu)
                                  : theme_argb(THEME_FG, 0xFFD0D0D0u);
        int bar_h = row_h / 2, by = y + (row_h - bar_h) / 2;
        cc_fill(v, t0, by, t1 - t0, bar_h, track_bg);
        int fill_w = (t1 - t0) * base_clamp(pct, 0, 100) / 100;
        cc_fill(v, t0, by, fill_w, bar_h, fill_c);
        cc_fill(v, t0, by, t1 - t0, 1, border);
        cc_fill(v, t0, by + bar_h - 1, t1 - t0, 1, border);
        int knob_w = row_h / 4 > 4 ? row_h / 4 : 4;
        int kx = base_clamp(t0 + fill_w - knob_w / 2, t0, t1 - knob_w);
        cc_fill(v, kx, y + row_h / 6, knob_w, row_h * 2 / 3, knob_c);
    }

    cc_button(v, p0, y, p1, y + row_h, plus_k, 0, "+", 0, 0, v->fb);
}

struct cc_grid_item { uint32_t mask; int available; struct cc_btn_item button; };

static int cc_draw_grid(const struct cc_canvas *v, int y, int btn_h, int gap, int max_cols,
                        const struct cc_grid_item *items, size_t n, int *sections)
{
    struct cc_btn_item visible[CC_HITS_MAX];
    int count = 0;
    for (size_t i = 0; i < n; i++)
        if (items[i].available && (v->cc->items_mask & items[i].mask)) visible[count++] = items[i].button;
    if (!count || y + btn_h > v->bottom) return y;
    (*sections)++;
    int row_w = v->pw - 2 * v->pad, bgap = gap / 2 > 2 ? gap / 2 : 2;
    int rows = (count + max_cols - 1) / max_cols;
    int idx = 0;
    for (int r = 0; r < rows; r++) {
        if (y + btn_h > v->bottom) break;
        int rem = count - idx;
        int cols = rem < max_cols ? rem : max_cols;
        int tw = (row_w - bgap * (cols - 1)) / cols;
        for (int c = 0; c < cols; c++, idx++) {
            int bx0 = v->pad + c * (tw + bgap);
            int bx1 = c == cols - 1 ? v->pw - v->pad : bx0 + tw;
            cc_button(v, bx0, y, bx1, y + btn_h, visible[idx].kind, 0, visible[idx].label, 0, visible[idx].on, v->f);
        }
        y += btn_h + (r + 1 < rows ? bgap : gap);
    }
    return y;
}

int cc_paint(struct cc_state *cc, uint32_t *px, int buf_w, int buf_h, int stride,
             int ox, int oy, int panel_w, int panel_h, uint32_t s120)
{
    if (!cc || panel_w <= 0 || panel_h <= 0) return 0;
    int row_px = text_px((s120 > 0 ? s120 : 120) / 120.0), cw = 0, pad = cc_px(10, s120);
    struct cc_canvas v = {
        .cc = cc, .px = px, .bw = buf_w, .bh = buf_h, .stride = stride, .ox = ox, .oy = oy,
        .pw = panel_w, .pad = pad, .bottom = panel_h - pad, .ch = row_px, .bg = theme_argb(THEME_PANEL, 0xFF203048u),
        .f = panel_font(row_px, 0), .fb = panel_font(row_px, 1),
    };
    if (v.f) panel_font_size(v.f, &cw, &v.ch);
    if (!v.fb) v.fb = v.f;
    uint32_t fg = theme_argb(THEME_FG, 0xFFD0D0D0u);
    uint32_t dim = theme_argb(THEME_DIM, 0xFF9BAAB8u);
    uint32_t accent_t = theme_argb(THEME_ACCENT_TEXT, 0xFFB8D8FFu);
    uint32_t border = theme_argb(THEME_BORDER, 0xFF3A4C68u);

    cc_fill(&v, 0, 0, panel_w, panel_h, v.bg);
    if (px) panel_outline(px, buf_w, buf_h, stride, ox, oy, panel_w, panel_h, 2, border);

    cc->nhits = 0;
    cc->vol_track_x0 = cc->vol_track_x1 = 0;
    cc->bri_track_x0 = cc->bri_track_x1 = 0;

    int gap = cc_px(8, s120);
    int bgap = gap / 2 > 2 ? gap / 2 : 2;
    int title_h = cc_px(30, s120);
    int hdr_h = cc_px(24, s120);
    int slider_h = cc_px(36, s120);
    int btn_h = cc_px(38, s120);
    int bt_row_h = cc_px(34, s120);
    int sink_row_h = cc_px(30, s120);
    int y = pad, right = panel_w - pad;

    /* Header row: title + [Edit] + [X]. */
    int close_x0 = right - title_h;
    int title_x1 = close_x0;
    if (cc->host.can_tools) {
        int edit_x1 = close_x0 - gap / 2, edit_x0 = edit_x1 - cc_px(64, s120);
        cc_button(&v, edit_x0, y, edit_x1, y + title_h, CC_HIT_EDIT, 0, _("Edit"), 0, 0, v.f);
        title_x1 = edit_x0 - gap / 2;
    }
    int close_lit = cc_add_hit(v.cc, close_x0, y, right, y + title_h, CC_HIT_CLOSE, 0);
    if (v.px) panel_icon_button(v.px, v.bw, v.bh, v.stride, v.ox + close_x0, v.oy + y, right - close_x0, title_h,
                                PANEL_ICON_CLOSE, close_lit ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu) : fg,
                                close_lit ? theme_argb(THEME_ACCENT, 0xFF46669Au) : theme_argb(THEME_CONTROL, 0xFF2A3C5Cu), border);
    cc_text(&v, y, title_h, _("Control Center"), title_x1 - pad, accent_t, v.fb);
    cc_fill(&v, pad, y + title_h + gap / 2, right - pad, 1, border);
    y += title_h + gap;

    int sections = 0;
    if ((cc->items_mask & CC_ITEM_VOLUME) && cc->have_vol && y + hdr_h + slider_h <= v.bottom) {
        int mute_x0 = right - cc_px(72, s120);
        char vol_lbl[192];
        if (cc->sink_count == 1 && cc->vol_sink_label[0]) {
            if (cc->vol_muted) snprintf(vol_lbl, sizeof vol_lbl, _("Volume Muted · %s"), cc->vol_sink_label);
            else snprintf(vol_lbl, sizeof vol_lbl, _("Volume %d%% · %s"), cc->vol_pct, cc->vol_sink_label);
        } else {
            if (cc->vol_muted) snprintf(vol_lbl, sizeof vol_lbl, "%s", _("Volume Muted"));
            else snprintf(vol_lbl, sizeof vol_lbl, _("Volume %d%%"), cc->vol_pct);
        }
        cc_button(&v, mute_x0, y, right, y + hdr_h, CC_HIT_VOL_MUTE, 0,
                  cc->vol_muted ? _("Unmute") : _("Mute"), 0, cc->vol_muted, v.f);
        cc_text(&v, y, hdr_h, vol_lbl, mute_x0 - pad - gap / 2, fg, v.fb);
        y += hdr_h;
        cc_draw_slider_row(&v, y, slider_h, cc->vol_pct, cc->vol_muted,
                           CC_HIT_VOL_MINUS, CC_HIT_VOL_SLIDER, CC_HIT_VOL_PLUS, &cc->vol_track_x0, &cc->vol_track_x1);
        y += slider_h;
        if (cc->sink_count > 1 && y + bgap + bt_row_h <= v.bottom) {
            /* The output picker: collapsed to the current output, it opens the
             * list of outputs with the current one marked (GNOME's quick
             * settings output menu); a choice switches and closes the list. */
            int chev = cc_px(24, s120), half = cc_px(4, s120);
            y += bgap;
            int lit = cc_button(&v, pad, y, right, y + bt_row_h, CC_HIT_AUDIO_TOGGLE, 0,
                                cc->vol_sink_label[0] ? cc->vol_sink_label : _("Output"), chev, cc->sink_open, v.f);
            for (int r = 0; r <= half; r++) { /* pointing down when closed, up when open */
                int tw = 2 * (cc->sink_open ? r : half - r) + 1;
                cc_fill(&v, right - (chev + tw) / 2, y + (bt_row_h - half) / 2 + r, tw, 1,
                        lit ? theme_argb(THEME_ON_ACCENT, 0xFFFFFFFFu) : fg);
            }
            y += bt_row_h;
            for (int i = 0; cc->sink_open && i < cc->sink_count && y + sink_row_h <= v.bottom; i++) {
                const struct base_audio_sink *s = &cc->audio_sinks[i];
                cc_button(&v, pad, y, right, y + sink_row_h, CC_HIT_AUDIO_SINK, i,
                          s->label[0] ? s->label : s->name, chev, s->is_default, v.f);
                y += sink_row_h;
            }
        }
        y += gap;
        sections++;
    }

    if ((cc->items_mask & CC_ITEM_BRIGHTNESS) && cc->have_bri && y + hdr_h + slider_h <= v.bottom) {
        char bri_lbl[96];
        snprintf(bri_lbl, sizeof bri_lbl, _("Brightness %d%%"), cc->bri_pct);
        cc_text(&v, y, hdr_h, bri_lbl, INT_MAX, fg, v.fb);
        y += hdr_h;
        cc_draw_slider_row(&v, y, slider_h, cc->bri_pct, 0,
                           CC_HIT_BRI_MINUS, CC_HIT_BRI_SLIDER, CC_HIT_BRI_PLUS, &cc->bri_track_x0, &cc->bri_track_x1);
        y += slider_h + gap;
        sections++;
    }

    const struct cc_grid_item toggles[] = {
        { CC_ITEM_ROTATE, cc->has_accel, { cc->rotate_on ? _("Rotate on") : _("Rotate lock"), CC_HIT_TOGGLE_ROTATE, cc->rotate_on } },
        { CC_ITEM_INPUT, cc->has_internal_input, { cc->input_enabled ? _("Kbd/Pad on") : _("Kbd/Pad off"), CC_HIT_TOGGLE_INPUT, cc->input_enabled } },
        { CC_ITEM_TABLET, cc->tablet_capable, { cc->tablet_on ? _("Tablet on") : _("Tablet off"), CC_HIT_TOGGLE_TABLET, cc->tablet_on } },
        { CC_ITEM_OSK, cc->host.osk_available || cc->host.osk_open, { cc->host.osk_open ? _("OSK on") : _("OSK off"), CC_HIT_TOGGLE_OSK, cc->host.osk_open } },
        { CC_ITEM_BT, cc->bt_pwr >= 0, { cc->bt_pwr ? _("BT on") : _("BT off"), CC_HIT_TOGGLE_BT, cc->bt_pwr > 0 } },
        { CC_ITEM_AWAKE, 1, { cc->awake_on ? _("Awake on") : _("Keep awake"), CC_HIT_TOGGLE_AWAKE, cc->awake_on } },
    };
    y = cc_draw_grid(&v, y, btn_h, gap, 3, toggles, sizeof toggles / sizeof *toggles, &sections);

    if ((cc->items_mask & CC_ITEM_BT) && cc->bt_count > 0 && y + hdr_h + bt_row_h <= v.bottom) {
        cc_text(&v, y, hdr_h, _("Bluetooth"), INT_MAX, accent_t, v.fb);
        y += hdr_h;
        int act_x0 = right - cc_px(96, s120);
        for (int i = 0; i < cc->bt_count && y + bt_row_h <= v.bottom; i++) {
            const struct base_bt_device *d = &cc->bt_devs[i];
            int hovered = cc_add_hit(cc, pad, y, right, y + bt_row_h, CC_HIT_BT_DEVICE, i);
            cc_text(&v, y, bt_row_h, d->name[0] ? d->name : d->path, act_x0 - pad - gap, fg, v.f);
            cc_button(&v, act_x0, y, right, y + bt_row_h, CC_HIT_NONE, 0,
                        d->connected ? _("Disconnect") : _("Connect"), 0, d->connected || hovered, v.f);
            y += bt_row_h + gap / 2;
        }
        y += gap / 2;
        sections++;
    }

    const struct cc_grid_item actions[] = {
        { CC_ITEM_LOCK, cc->host.can_lock, { _("Lock"), CC_HIT_ACT_LOCK, 0 } },
        { CC_ITEM_HOME, cc->host.can_home, { C_("nav", "Home"), CC_HIT_ACT_HOME, 0 } },
        { CC_ITEM_OVERVIEW, cc->host.can_overview, { _("Overview"), CC_HIT_TOOL_OVERVIEW, 0 } },
        { CC_ITEM_SCREENSHOT, cc->host.can_screenshot, { _("Screenshot"), CC_HIT_ACT_SCREENSHOT, 0 } },
        { CC_ITEM_MIXER, cc->host.can_tools, { _("Mixer"), CC_HIT_TOOL_MIXER, 0 } },
        { CC_ITEM_BT, cc->host.can_tools && cc->bt_pwr >= 0, { _("BT"), CC_HIT_TOOL_BT, 0 } },
        { CC_ITEM_NET, cc->host.can_tools, { _("Net"), CC_HIT_TOOL_NET, 0 } },
        { CC_ITEM_SETTINGS, cc->host.can_tools, { _("Settings"), CC_HIT_TOOL_SETTINGS, 0 } },
    };
    y = cc_draw_grid(&v, y, btn_h, gap, 4, actions, sizeof actions / sizeof *actions, &sections);

    if (!sections) {
        if (y + hdr_h <= v.bottom)
            cc_text(&v, y, hdr_h, _("No controls enabled. Select Edit to configure."), right - pad, dim, v.f);
        y += hdr_h + gap;
    }
    return y + pad - gap; /* the trailing gap gives way to the bottom pad */
}

int cc_action_native(enum cc_action act, const char **program, const char **page)
{
    static const enum panel_block tools[] = { PANEL_BLOCK_VOLUME, PANEL_BLOCK_BLUETOOTH, PANEL_BLOCK_NETWORK };
    if (act >= CC_ACT_TOOL_MIXER && act <= CC_ACT_TOOL_NET)
        return base_native_for_block(tools[act - CC_ACT_TOOL_MIXER], program, page);
    if (act != CC_ACT_TOOL_SETTINGS && act != CC_ACT_TOOL_EDIT) return 0;
    *program = "settings";
    *page = act == CC_ACT_TOOL_EDIT ? "control-center" : NULL;
    return 1;
}

int cc_toggle_control(struct cc_state *cc, enum cc_action act, int ctl_fd)
{
    if (!cc || ctl_fd < 0 || (act != CC_ACT_TABLET_TOGGLE && act != CC_ACT_AWAKE_TOGGLE)) return 0;
    int awake = act == CC_ACT_AWAKE_TOGGLE, *on = awake ? &cc->awake_on : &cc->tablet_on;
    const char *const msg[] = { awake ? "keep-awake" : "tablet", "toggle", NULL };
    if (control_send_fields(ctl_fd, msg) != 0) return 0;
    *on = !*on;
    return 1;
}

static int cc_apply_slider(struct cc_state *cc, enum cc_hit_kind kind, int px)
{
    int volume = kind == CC_HIT_VOL_SLIDER;
    if (volume ? !cc->have_vol : kind != CC_HIT_BRI_SLIDER || !cc->have_bri) return 0;
    int *level = volume ? &cc->vol_pct : &cc->bri_pct;
    int pct = cc_slider_pct(px, volume ? cc->vol_track_x0 : cc->bri_track_x0,
                           volume ? cc->vol_track_x1 : cc->bri_track_x1);
    if (pct == *level && !(volume && cc->vol_muted)) return 0;
    *level = pct;
    if (volume) { cc->vol_muted = 0; base_audio_set(pct, 1); }
    else base_brightness_set(pct, 100);
    if (cc->host.on_action) cc->host.on_action(CC_ACT_CHANGED, cc->host.arg);
    return 1;
}

int cc_pointer(struct cc_state *cc, enum cc_pointer_ev ev, int px, int py)
{
    if (!cc) return 0;
    if (ev == CC_POINTER_CANCEL || ev == CC_POINTER_RELEASE) {
        /* The volume slider sounds when let go, as plasma-pa's does. */
        if (ev == CC_POINTER_RELEASE && cc->drag_kind == CC_HIT_VOL_SLIDER && cc->have_vol && base_audio_feedback)
            base_audio_feedback();
        cc->drag_kind = CC_HIT_NONE;
        if (ev == CC_POINTER_RELEASE || cc->hover_idx < 0) return 0;
        cc->hover_idx = -1;
        return 1;
    }
    if (ev == CC_POINTER_DRAG || (ev == CC_POINTER_HOVER && cc->drag_kind != CC_HIT_NONE))
        return cc_apply_slider(cc, cc->drag_kind, px);
    int idx = 0;
    for (; idx < cc->nhits; idx++) {
        const struct cc_hit *h = &cc->hits[idx];
        if (px >= h->x0 && px < h->x1 && py >= h->y0 && py < h->y1) break;
    }
    if (idx == cc->nhits) idx = -1;
    if (ev == CC_POINTER_HOVER) {
        if (idx == cc->hover_idx) return 0;
        cc->hover_idx = idx;
        return 1;
    }
    if (idx < 0) return 0;
    const struct cc_hit *h = &cc->hits[idx];
    if (h->kind == CC_HIT_VOL_SLIDER || h->kind == CC_HIT_BRI_SLIDER) {
        cc->drag_kind = h->kind;
        return cc_apply_slider(cc, h->kind, px);
    }
    cc->drag_kind = CC_HIT_NONE;
    static const enum cc_action actions[] = {
        [CC_HIT_CLOSE] = CC_ACT_CLOSE,
        [CC_HIT_EDIT] = CC_ACT_TOOL_EDIT,
        [CC_HIT_TOGGLE_TABLET] = CC_ACT_TABLET_TOGGLE,
        [CC_HIT_TOGGLE_AWAKE] = CC_ACT_AWAKE_TOGGLE,
        [CC_HIT_TOGGLE_OSK] = CC_ACT_OSK_TOGGLE,
        [CC_HIT_ACT_LOCK] = CC_ACT_LOCK,
        [CC_HIT_ACT_HOME] = CC_ACT_HOME,
        [CC_HIT_TOOL_OVERVIEW] = CC_ACT_OVERVIEW,
        [CC_HIT_ACT_SCREENSHOT] = CC_ACT_SCREENSHOT,
        [CC_HIT_TOOL_MIXER] = CC_ACT_TOOL_MIXER,
        [CC_HIT_TOOL_BT] = CC_ACT_TOOL_BT,
        [CC_HIT_TOOL_NET] = CC_ACT_TOOL_NET,
        [CC_HIT_TOOL_SETTINGS] = CC_ACT_TOOL_SETTINGS,
    };
    if ((unsigned)h->kind < sizeof actions / sizeof *actions && actions[h->kind] != CC_ACT_NONE) {
        if (cc->host.on_action) cc->host.on_action(actions[h->kind], cc->host.arg);
        return 1;
    }
    switch (h->kind) {
    case CC_HIT_VOL_MUTE: {
        /* The button unmutes without the feedback sound the mute key plays,
         * as a desktop volume applet's mute button does (plasma-pa). */
        int vp = 0, vm = 0;
        if (base_audio_get(&vp, &vm) == 0 && vm) base_audio_set(vp, 1);
        else base_audio_key(K_VOL_MUTE, NULL, 0);
        cc_read_volume(cc);
        break;
    }
    case CC_HIT_AUDIO_TOGGLE:
        if (cc->sink_count <= 1) return 0;
        cc->sink_open = !cc->sink_open;
        cc->hover_idx = -1;
        break;
    case CC_HIT_AUDIO_SINK: {
        if (h->index < 0 || h->index >= cc->sink_count || !base_audio_set_default) return 0;
        char chosen[sizeof cc->audio_sinks[0].name];
        base_copy_z(chosen, sizeof chosen, cc->audio_sinks[h->index].name);
        if (base_audio_set_default(chosen) != 0) return 0;
        cc_read_volume(cc);
        int n = cc->have_vol && base_audio_sinks ? base_audio_sinks(cc->audio_sinks, CC_AUDIO_MAX) : 0, def = 0;
        cc->sink_count = base_clamp(n, 0, CC_AUDIO_MAX);
        while (def < cc->sink_count && !cc->audio_sinks[def].is_default) def++;
        if (def == cc->sink_count) def = 0;
        base_copy_z(cc->vol_sink_label, sizeof cc->vol_sink_label, cc->sink_count ? cc->audio_sinks[def].label : "");
        if (cc->sink_count <= 1) cc->sink_open = 0;
        /* PipeWire may name the new default a moment later: show the choice now. */
        for (int i = 0; i < cc->sink_count; i++) {
            cc->audio_sinks[i].is_default = !strcmp(cc->audio_sinks[i].name, chosen);
            if (cc->audio_sinks[i].is_default)
                base_copy_z(cc->vol_sink_label, sizeof cc->vol_sink_label, cc->audio_sinks[i].label);
        }
        cc->sink_open = 0;
        cc->hover_idx = -1;
        break;
    }
    case CC_HIT_VOL_MINUS:
    case CC_HIT_VOL_PLUS:
        if (!cc->have_vol) return 0;
        cc->vol_pct = base_clamp(cc->vol_pct + (h->kind == CC_HIT_VOL_PLUS ? 5 : -5), 0, 100);
        cc->vol_muted = 0;
        if (base_audio_set(cc->vol_pct, 1) == 0 && base_audio_feedback) base_audio_feedback();
        break;
    case CC_HIT_BRI_MINUS:
    case CC_HIT_BRI_PLUS:
        if (!cc->have_bri) return 0;
        cc->bri_pct = base_clamp(cc->bri_pct + (h->kind == CC_HIT_BRI_PLUS ? 10 : -10), 1, 100);
        base_brightness_set(cc->bri_pct, 100);
        break;
    case CC_HIT_TOGGLE_ROTATE:
        if (!cc->has_accel || !cc_rotation(cc->tablet_on, &cc->rotate_on, 1)) return 0;
        break;
    case CC_HIT_TOGGLE_INPUT: {
        if (!cc->has_internal_input) return 0;
        int next = !cc->input_enabled;
        if (rc_set("tablet_disable_input", next ? "off" : "on") != 0) return 0;
        cc->input_enabled = next;
        if (cc->host.on_action) cc->host.on_action(CC_ACT_RELOAD_INIT, cc->host.arg);
        break;
    }
    case CC_HIT_TOGGLE_BT: {
        if (cc->bt_pwr < 0) return 0;
        int next = !cc->bt_pwr;
        if (base_bt_set_power(next) == 0) cc->bt_pwr = next;
        break;
    }
    case CC_HIT_BT_DEVICE: {
        if (h->index < 0 || h->index >= cc->bt_count) return 0;
        struct base_bt_device *d = &cc->bt_devs[h->index];
        int next = !d->connected;
        if (base_bt_connect(d->path, next) == 0) d->connected = next;
        break;
    }
    default:
        return 0;
    }
    if (cc->host.on_action) cc->host.on_action(CC_ACT_CHANGED, cc->host.arg);
    return 1;
}
