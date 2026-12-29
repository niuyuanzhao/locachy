/* Compositor template and idle policy; no Wayland or xkb library required. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"
#include "config.h"
#include "labwc-config.h"

static const struct { const char *mark, *rc; size_t offset; } labwc_keys[] = {
    { "key=\"TERMINAL-KEY\"", "key_terminal", offsetof(struct labwc_render_spec, terminal) },
    { "key=\"HOME-KEY\"", "key_home", offsetof(struct labwc_render_spec, home) },
    { "key=\"LOCK-KEY\"", "key_lock", offsetof(struct labwc_render_spec, lock) },
    { "key=\"SEARCH-KEY\"", "key_search", offsetof(struct labwc_render_spec, search) },
    { "key=\"TABLET-KEY\"", "key_tablet", offsetof(struct labwc_render_spec, tablet) },
    { "key=\"IME-KEY\"", NULL, offsetof(struct labwc_render_spec, ime) }, /* bar only */
};

static const char *const touchpad_scroll_names[] = {
    [LABWC_TP_SCROLL_TWOFINGER] = "twofinger",
    [LABWC_TP_SCROLL_EDGE] = "edge",
    [LABWC_TP_SCROLL_CIRCULAR] = "circular",
    [LABWC_TP_SCROLL_NONE] = "none",
};

static int xml_replace(FILE *out, const char *line, size_t prefix, const char *value, const char *suffix)
{
    if (fwrite(line, 1, prefix, out) != prefix) return -1;
    static const char special[] = "&<>\"'";
    static const char *const escapes[] = { "&amp;", "&lt;", "&gt;", "&quot;", "&apos;" };
    for (; *value; value++) {
        unsigned char c = (unsigned char)*value;
        if (c < 32) { errno = EINVAL; return -1; }
        const char *escape = strchr(special, c);
        if ((escape ? fputs(escapes[escape - special], out) : fputc(c, out)) == EOF) return -1;
    }
    return fputs(suffix, out) == EOF ? -1 : 0;
}

static int render_line(FILE *out, char *line, const struct labwc_render_spec *s, int in_touchpad)
{
    for (size_t i = 0; i < sizeof labwc_keys / sizeof *labwc_keys; i++) {
        const char *mark = labwc_keys[i].mark, *at = strstr(line, mark);
        if (!at) continue;
        const char *rc = labwc_keys[i].rc;
        const char *value = *(const char *const *)((const char *)s + labwc_keys[i].offset);
        if (!value && rc) value = keys_default(rc);
        if (!value || !*value) return 0;
        char *tokens = strdup(value), *save;
        if (!tokens) return -1;
        int error = 0;
        for (char *p = strtok_r(tokens, ", \t", &save); p; p = strtok_r(NULL, ", \t", &save)) {
            char key[96];
            if (keys_to_labwc(p, key, sizeof key) < 0) {
                if (s->bad_key) s->bad_key(rc ? rc : "key_ime", p, s->arg);
                continue;
            }
            if (xml_replace(out, line, (size_t)(at - line) + sizeof "key=\"" - 1,
                            key, at + strlen(mark) - 1) < 0) {
                error = errno ? errno : EIO;
                break;
            }
        }
        free(tokens);
        if (error) { errno = error; return -1; }
        return 0;
    }
    char speed[48];
    int v = s->pointer_speed_tenths;
    snprintf(speed, sizeof speed, "%s%d.%d", v < 0 ? "-" : "", abs(v / 10), abs(v % 10));
    int apply_clicks = s->full || (in_touchpad && s->clicks != LABWC_CLICK_TAP);
    const char *scroll = in_touchpad ?
        (s->touchpad_scroll == LABWC_TP_SCROLL_CIRCULAR ? NULL : touchpad_scroll_names[s->touchpad_scroll]) :
        s->middle_scroll == LABWC_MID_SCROLL_ON ? "onbutton" : s->middle_scroll == LABWC_MID_SCROLL_OFF ? "none" : NULL;
    const struct { const char *tag, *end, *value; int empty_only, apply; } tags[] = {
        { "<xwaylandScale>", "</xwaylandScale>", s->xwayland_scale == LABWC_XWAYLAND_NATIVE ? "native" : "system", 0, 1 },
        { "<pointerSpeed>", "</pointerSpeed>", speed, 0, s->full },
        { "<tap>", "</tap>", s->clicks == LABWC_CLICK_TAP ? "yes" : "no", 0, apply_clicks },
        { "<tapAndDrag>", "</tapAndDrag>", s->clicks == LABWC_CLICK_TAP ? NULL : "no", 1, apply_clicks },
        { "<dragLock>", "</dragLock>", s->clicks == LABWC_CLICK_TAP ? NULL : "no", 1, apply_clicks },
        { "<clickMethod>", "</clickMethod>", s->clicks == LABWC_CLICK_POINTING ? "none" : NULL, 1, apply_clicks },
        { "<scrollMethod>", "</scrollMethod>", scroll, 1, 1 },
        { "<scrollButton>", "</scrollButton>", !in_touchpad && s->middle_scroll == LABWC_MID_SCROLL_ON ? "274" : NULL, 1, 1 },
        { "<mapToOutput>", "</mapToOutput>", s->touch_output, 1, s->full },
    };
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) {
        if (!tags[i].apply && !tags[i].empty_only) continue;
        char *begin = strstr(line, tags[i].tag);
        if (!begin) continue;
        begin += strlen(tags[i].tag);
        const char *end = strstr(begin, tags[i].end);
        if (!end || (tags[i].empty_only && end != begin)) continue;
        return tags[i].apply && tags[i].value && *tags[i].value ?
            xml_replace(out, line, (size_t)(begin - line), tags[i].value, end) : 0;
    }
    return fputs(line, out) == EOF ? -1 : 0;
}

int labwc_render(const struct labwc_render_spec *s, char **xml, size_t *len)
{
    if (!s || !s->template_path || !xml || !len || (unsigned)s->clicks > LABWC_CLICK_POINTING ||
        (unsigned)s->touchpad_scroll > LABWC_TP_SCROLL_NONE || (unsigned)s->middle_scroll > LABWC_MID_SCROLL_OFF ||
        (unsigned)s->xwayland_scale > LABWC_XWAYLAND_NATIVE) {
        errno = EINVAL;
        return -1;
    }
    *xml = NULL;
    *len = 0;
    FILE *in = fopen(s->template_path, "re");
    if (!in) return -1;
    FILE *out = open_memstream(xml, len);
    int error = out ? 0 : errno;
    char *line = NULL;
    size_t cap = 0;
    int in_touchpad = 0;
    while (!error) {
        errno = 0;
        ssize_t n = getline(&line, &cap, in);
        if (n < 0) { if (!feof(in) || ferror(in)) error = errno ? errno : EIO; break; }
        if (memchr(line, '\0', (size_t)n)) { error = EINVAL; break; }
        if (strstr(line, "<device category=\"touchpad\">")) in_touchpad = 1;
        else if (strstr(line, "</device>")) in_touchpad = 0;
        if (render_line(out, line, s, in_touchpad) < 0) error = errno ? errno : EIO;
    }
    free(line);
    if (fclose(in) < 0 && !error) error = errno;
    if (out && fclose(out) < 0 && !error) error = errno;
    if (error) { free(*xml); *xml = NULL; *len = 0; errno = error; return -1; }
    return 0;
}

int labwc_render_from_rc(const char *template_path, char **xml, size_t *len,
                         void (*bad_key)(const char *, const char *, void *), void *arg)
{
    enum { CLICKS, SCROLL, CIRCULAR, MIDDLE, XWAYLAND_SCALE, KEY_START };
    char clicks[32] = "", scroll[32] = "", circular[32] = "", middle[32] = "", xwayland_scale[32] = "";
    char keys[sizeof labwc_keys / sizeof *labwc_keys][256];
    struct conf_field fields[KEY_START + sizeof keys / sizeof *keys] = {
        [CLICKS] = { "touchpad_clicks", clicks, sizeof clicks, 0 },
        [SCROLL] = { "touchpad_scroll", scroll, sizeof scroll, 0 },
        [CIRCULAR] = { "touchpad_circular", circular, sizeof circular, 0 },
        [MIDDLE] = { "middle_button_scroll", middle, sizeof middle, 0 },
        [XWAYLAND_SCALE] = { "xwayland_scaling", xwayland_scale, sizeof xwayland_scale, 0 },
    };
    struct labwc_render_spec spec = {
        .template_path = template_path, .clicks = LABWC_CLICK_TAP, .bad_key = bad_key, .arg = arg,
    };
    size_t count = KEY_START;
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        if (labwc_keys[i].rc)
            fields[count++] = (struct conf_field){ labwc_keys[i].rc, keys[i], sizeof keys[i], 0 };
    }
    if (rc_read_fields(fields, count) < 0) {
        say("labwc: cannot read fallback settings: %s; using defaults", strerror(errno));
    } else {
        for (size_t i = 0, j = KEY_START; i < sizeof keys / sizeof *keys; i++) {
            if (labwc_keys[i].rc && fields[j++].found)
                *(const char **)((char *)&spec + labwc_keys[i].offset) = keys[i];
        }
        if (!strcmp(clicks, "pointing")) spec.clicks = LABWC_CLICK_POINTING;
        else if (!strcmp(clicks, "press")) spec.clicks = LABWC_CLICK_DEFAULT;
        if (fields[SCROLL].found) {
            for (size_t i = 0; i < sizeof touchpad_scroll_names / sizeof *touchpad_scroll_names; i++) {
                if (touchpad_scroll_names[i] && !strcmp(scroll, touchpad_scroll_names[i])) {
                    spec.touchpad_scroll = i;
                    break;
                }
            }
        } else if (!strcmp(circular, "1")) spec.touchpad_scroll = LABWC_TP_SCROLL_CIRCULAR;
        else if (!strcmp(circular, "0")) spec.touchpad_scroll = LABWC_TP_SCROLL_TWOFINGER;
        if (!strcmp(middle, "on")) spec.middle_scroll = LABWC_MID_SCROLL_ON;
        else if (!strcmp(middle, "off")) spec.middle_scroll = LABWC_MID_SCROLL_OFF;
        spec.xwayland_scale = !strcmp(xwayland_scale, "native") ? LABWC_XWAYLAND_NATIVE : LABWC_XWAYLAND_SYSTEM;
    }
    return labwc_render(&spec, xml, len);
}

int rc_idle_policy_read(struct rc_idle_policy *out)
{
    if (!out) { errno = EINVAL; return -1; }
    static const struct {
        const char *name;
        size_t offset;
        int fallback, min, max;
        const char *word;
    } rules[] = {
        { "auto_lock", offsetof(struct rc_idle_policy, auto_lock), 1, 0, 1, NULL },
        { "lock_mode", offsetof(struct rc_idle_policy, lock_high), 0, 0, 1, "high" },
        { "auto_blank", offsetof(struct rc_idle_policy, auto_blank), 0, 0, 1, NULL },
        { "lock_after", offsetof(struct rc_idle_policy, lock_minutes), 10, 0, INT_MAX / 60000, NULL },
        { "lock_grace", offsetof(struct rc_idle_policy, grace_seconds), 5, 0, 900, NULL },
        { "blank_after", offsetof(struct rc_idle_policy, blank_minutes), 5, 1, 60, NULL },
    };
    struct conf_field fields[sizeof rules / sizeof rules[0]];
    char values[sizeof rules / sizeof rules[0]][32] = {{ 0 }};
    size_t n = sizeof rules / sizeof rules[0];
    for (size_t i = 0; i < n; i++) fields[i] = (struct conf_field){ rules[i].name, values[i], sizeof values[i], 0 };
    int rc = rc_read_fields(fields, n);
    int error = errno;
    for (size_t i = 0; i < n; i++) {
        int result = rules[i].fallback;
        const char *value = values[i];
        if (rc >= 0 && fields[i].found) {
            if (rules[i].word) result = !strcmp(value, rules[i].word);
            else if (*value && strspn(value, "0123456789") == strlen(value) && strlen(value) < sizeof values[i] - 1) {
                errno = 0;
                long v = strtol(value, NULL, 10);
                if (!errno && v >= rules[i].min && v <= rules[i].max) result = (int)v;
            }
        }
        *(int *)((char *)out + rules[i].offset) = result;
    }
    if (out->lock_high) { out->auto_lock = 1; out->grace_seconds = 0; }
    errno = error;
    return rc;
}
