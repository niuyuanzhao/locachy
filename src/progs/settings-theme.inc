/* Appearance: the two choices edit only their own rc.conf key. */
static const char *const scheme_names[] = { N_("LOCachy Dark"), N_("LOCachy Light") };
static const char *const scheme_values[] = { "dark", "light" };
static const struct {
    const char *name;
    uint32_t rgb;
} accent_presets[] = {
    { N_("Blue"),   0x3478D4 },
    { N_("Teal"),   0x008577 },
    { N_("Green"),  0x438A46 },
    { N_("Amber"),  0xD98519 },
    { N_("Violet"), 0x8C60C7 },
    { N_("Rose"),   0xCB557A },
};
#define CUSTOM_ACCENT ((int)(sizeof accent_presets / sizeof *accent_presets) + 1)
#define THEME_LABEL_CELLS 32
static int accent_choice(const struct theme_config *config)
{
    if (!config->custom_accent) return 0;
    for (int i = 1; i < CUSTOM_ACCENT; i++) if (accent_presets[i - 1].rgb == config->accent) return i;
    return CUSTOM_ACCENT;
}

static const char *accent_label(int choice)
{
    return _(choice == 0 ? N_("Scheme default") : choice == CUSTOM_ACCENT ? N_("Custom") : accent_presets[choice - 1].name);
}

static void theme_swatch(int x, int row, uint32_t first, uint32_t second, uint32_t fg, uint32_t bg)
{
    if (x + 4 > screen_cols()) return;
    screen_text(x, row, "[", fg, bg);
    screen_fill(x + 1, row, 1, 1, first);
    screen_fill(x + 2, row, 1, 1, second);
    screen_text(x + 3, row, "]", fg, bg);
}

static int theme_apply(int notify_desktop)
{
    int status = theme_apply_desktop();
    if (status == 0 && notify_desktop) base_signal_programs("labwc", SIGHUP);
    return theme_publish_appearance() < 0 ? -1 : status;
}

struct color_pick_ctx {
    int scheme;
    uint32_t first[CUSTOM_ACCENT + 1], scheme_fg[2];
};

static void color_pick_draw_row(int item, const char *label, int is_sel, int current,
                                struct ui_rect area, void *arg)
{
    (void)current;
    const struct color_pick_ctx *c = arg;
    if (item < 0) return;
    uint32_t bg = is_sel ? ACCENT : BG, fg = is_sel ? ON_ACCENT : FG, first = c->first[item];
    theme_swatch(2, area.row, first, c->scheme ? c->scheme_fg[item] : first, fg, bg);
    screen_text(7, area.row, label, fg, bg);
}

static void choose_colors(void)
{
    struct theme_config config = theme_get()->config;
    struct color_pick_ctx ctx = { .scheme = selected == SR_SCHEME };
    for (int i = 0; i < (ctx.scheme ? 2 : 1); i++) {
        struct theme_palette preview;
        theme_resolve(&(struct theme_config){ .scheme = ctx.scheme ? (enum theme_scheme)i : config.scheme }, &preview);
        ctx.first[i] = preview.rgb[ctx.scheme ? THEME_BG : THEME_ACCENT];
        ctx.scheme_fg[i] = preview.rgb[THEME_FG];
    }
    char labels[CUSTOM_ACCENT + 1][128];
    const char *items[CUSTOM_ACCENT + 1];
    int count = ctx.scheme ? 2 : CUSTOM_ACCENT + 1;
    ctx.first[CUSTOM_ACCENT] = config.accent;
    for (int i = 0; i < count; i++) {
        if (ctx.scheme) { items[i] = _(scheme_names[i]); continue; }
        if (i == CUSTOM_ACCENT) snprintf(labels[i], sizeof labels[i], "%s (#RRGGBB)", accent_label(i));
        else {
            if (i) ctx.first[i] = accent_presets[i - 1].rgb;
            snprintf(labels[i], sizeof labels[i], "%s #%06X", accent_label(i), (unsigned)ctx.first[i]);
        }
        items[i] = labels[i];
    }
    const struct ui_pick p = {
        .bar_title = ctx.scheme ? _("Color scheme") : _("Accent color"),
        .show_back = 1, .single_click = 1, .draw_row = color_pick_draw_row,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    /* TRANSLATORS: Up/Down, Enter and Esc are key names; keep them. */
    int sel = ui_pick_strings(&p, _("Up/Down: choose   Enter: select   Esc: back"), items, count,
                              ctx.scheme ? (int)config.scheme : accent_choice(&config));
    if (sel == UI_FORM_QUIT) closing = 1;
    if (sel < 0) return;
    char rgb_text[64];
    if (!ctx.scheme && sel) {
        uint32_t rgb = ctx.first[sel];
        snprintf(rgb_text, sizeof rgb_text, "#%06X", (unsigned)rgb);
        if (sel == CUSTOM_ACCENT) {
            if (!prompt(_("Custom accent (#RRGGBB): "), rgb_text, sizeof rgb_text)) return;
            if (theme_parse_accent(rgb_text, &rgb) < 0) {
                set_notice(_("Enter a color as #RRGGBB, for example #3478D4. Nothing was changed."));
                return;
            }
            snprintf(rgb_text, sizeof rgb_text, "#%06X", (unsigned)rgb);
        }
    }
    if (rc_save_notice(ctx.scheme ? "color_scheme" : "accent_color",
                       ctx.scheme ? scheme_values[sel] : sel ? rgb_text : "default") < 0) return;
    int changed = theme_reload();
    full_redraw = 1;
    int status = theme_apply(1);
    if (changed > 0) base_signal_programs("locachy-bar", SIGHUP);
    set_notice(status < 0 ? _("Colors saved, but not all desktop settings could be applied.") :
               _("Colors saved and applied. Reopen foot windows for the new colors."));
}
