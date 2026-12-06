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
static int theme_row(int idx)
{
    return idx == row_group_base(RG_SCHEME) || idx == row_group_base(RG_ACCENT);
}

static int accent_choice(const struct theme_config *config)
{
    if (!config->custom_accent) return 0;
    for (int i = 1; i < CUSTOM_ACCENT; i++)
        if (accent_presets[i - 1].rgb == config->accent) return i;
    return CUSTOM_ACCENT;
}

static void theme_row_text(int idx, char *line, size_t size)
{
    const struct theme_config fallback = { .scheme = THEME_DARK, .accent = ACCENT };
    const struct theme_config *config = theme_get ? &theme_get()->config : &fallback;
    const char *name = idx == row_group_base(RG_SCHEME) ? _("Color scheme") : _("Accent color");
    char label[96];
    if (idx == row_group_base(RG_SCHEME)) {
        snprintf(line, size, "%s     %s", ui_pad(label, sizeof label, name, THEME_LABEL_CELLS),
                 _(scheme_names[config->scheme]));
    } else {
        int ch = accent_choice(config);
        const char *an = ch == 0 ? _("Scheme default") : ch == CUSTOM_ACCENT ? _("Custom") : _(accent_presets[ch - 1].name);
        snprintf(line, size, "%s     %s #%06X", ui_pad(label, sizeof label, name, THEME_LABEL_CELLS),
                 an, (unsigned)config->accent);
    }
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
    if (status == 0 && notify_desktop) signal_programs("labwc", SIGHUP);
    if (theme_publish_appearance() < 0) status = -1;
    return status;
}

static void save_theme_value(const char *key, const char *value)
{
    if (rc_set(key, value) < 0) { snprintf(notice, sizeof notice, _("Cannot write %s."), RC_CONF); return; }
    int changed = theme_reload();
    full_redraw = 1;
    int status = theme_apply(1);
    if (changed > 0) signal_programs("locachy-bar", SIGHUP);
    snprintf(notice, sizeof notice, "%s", status < 0 ?
             _("Colors saved, but not all desktop settings could be applied.") :
             _("Colors saved and applied. Reopen foot windows for the new colors."));
}

struct color_pick_ctx {
    int scheme;
    struct theme_config config;
    struct theme_palette schemes[2];
    uint32_t default_accent;
};

static const char *color_pick_label(int i, char *buf, size_t size, void *arg)
{
    const struct color_pick_ctx *c = arg;
    if (c->scheme) return _(scheme_names[i]);
    const char *an = i == 0 ? _("Scheme default") : i == CUSTOM_ACCENT ? _("Custom") : _(accent_presets[i - 1].name);
    uint32_t rgb = i == 0 ? c->default_accent : i == CUSTOM_ACCENT ? c->config.accent : accent_presets[i - 1].rgb;
    if (i == CUSTOM_ACCENT) snprintf(buf, size, "%s (#RRGGBB)", an);
    else snprintf(buf, size, "%s #%06X", an, (unsigned)rgb);
    return buf;
}

static void color_pick_draw_row(int item, const char *label, int is_sel, int current,
                                struct ui_rect area, void *arg)
{
    (void)current;
    const struct color_pick_ctx *c = arg;
    if (item < 0) return;
    uint32_t bg = is_sel ? ACCENT : BG, fg = is_sel ? ON_ACCENT : FG;
    uint32_t first = c->scheme ? c->schemes[item].rgb[THEME_BG] :
                     item == 0 ? c->default_accent : item == CUSTOM_ACCENT ? c->config.accent : accent_presets[item - 1].rgb;
    theme_swatch(2, area.row, first, c->scheme ? c->schemes[item].rgb[THEME_FG] : first, fg, bg);
    screen_text(7, area.row, label, fg, bg);
}

static void choose_colors(int idx)
{
    struct color_pick_ctx ctx = { .scheme = idx == row_group_base(RG_SCHEME), .config = theme_get()->config };
    for (int i = 0; i < 2; i++) theme_resolve(&(struct theme_config){ .scheme = i }, &ctx.schemes[i]);
    ctx.default_accent = ctx.schemes[ctx.config.scheme].config.accent;
    struct ui_pick p = {
        .bar_title = ctx.scheme ? _("Color scheme") : _("Accent color"),
        /* TRANSLATORS: Up/Down, Enter and Esc are key names; keep them. */
        .title = _("Up/Down: choose   Enter: select   Esc: back"),
        .count = ctx.scheme ? 2 : CUSTOM_ACCENT + 1,
        .initial = ctx.scheme ? (int)ctx.config.scheme : accent_choice(&ctx.config),
        .show_back = 1, .single_click = 1,
        .label = color_pick_label, .draw_row = color_pick_draw_row,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    int sel = 0, r = ui_pick_run(&p, &sel);
    if (r == UI_FORM_QUIT) { closing = 1; return; }
    if (r != 1) return;
    if (ctx.scheme) { save_theme_value("color_scheme", scheme_values[sel]); return; }
    if (sel == 0) { save_theme_value("accent_color", "default"); return; }
    uint32_t rgb = sel == CUSTOM_ACCENT ? ctx.config.accent : accent_presets[sel - 1].rgb;
    char rgb_text[64];
    snprintf(rgb_text, sizeof rgb_text, "#%06X", (unsigned)rgb);
    if (sel == CUSTOM_ACCENT) {
        if (!prompt(_("Custom accent (#RRGGBB): "), rgb_text, sizeof rgb_text)) return;
        if (theme_parse_accent(rgb_text, &rgb) < 0) {
            snprintf(notice, sizeof notice, "%s", _("Enter a color as #RRGGBB, for example #3478D4. Nothing was changed."));
            return;
        }
        snprintf(rgb_text, sizeof rgb_text, "#%06X", (unsigned)rgb);
    }
    save_theme_value("accent_color", rgb_text);
}
