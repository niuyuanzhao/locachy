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

static int xml_text(FILE *out, const char *value)
{
    for (; *value; value++) {
        const char *escape = NULL;
        switch (*value) {
        case '&': escape = "&amp;"; break;
        case '<': escape = "&lt;"; break;
        case '>': escape = "&gt;"; break;
        case '"': escape = "&quot;"; break;
        case '\'': escape = "&apos;"; break;
        default:
            if ((unsigned char)*value < 32) { errno = EINVAL; return -1; }
            break;
        }
        if ((escape ? fputs(escape, out) : fputc((unsigned char)*value, out)) == EOF) return -1;
    }
    return 0;
}

static const char *scroll_method_value(const struct labwc_render_spec *s, int in_touchpad)
{
    if (in_touchpad) {
        switch (s->touchpad_scroll) {
        case LABWC_TP_SCROLL_TWOFINGER: return "twofinger";
        case LABWC_TP_SCROLL_EDGE: return "edge";
        case LABWC_TP_SCROLL_NONE: return "none";
        case LABWC_TP_SCROLL_AUTO:
        case LABWC_TP_SCROLL_CIRCULAR: return NULL;
        }
        return NULL;
    }
    switch (s->middle_scroll) {
    case LABWC_MID_SCROLL_ON: return "onbutton";
    case LABWC_MID_SCROLL_OFF: return "none";
    case LABWC_MID_SCROLL_AUTO: return NULL;
    }
    return NULL;
}

static int render_line(FILE *out, char *line, const struct labwc_render_spec *s, int in_touchpad)
{
    const struct { const char *mark, *rc, *value; } keys[] = {
        { "key=\"TERMINAL-KEY\"", "key_terminal", s->terminal },
        { "key=\"HOME-KEY\"", "key_home", s->home },
        { "key=\"LOCK-KEY\"", "key_lock", s->lock },
        { "key=\"SEARCH-KEY\"", "key_search", s->search },
        { "key=\"TABLET-KEY\"", "key_tablet", s->tablet },
        { "key=\"IME-KEY\"", NULL, s->ime },
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        const char *at = strstr(line, keys[i].mark);
        if (!at) continue;
        const char *value = keys[i].value;
        if (!value && keys[i].rc) value = keys_default(keys[i].rc);
        if (!value || !*value) return 0;
        char *tokens = strdup(value), *save;
        if (!tokens) return -1;
        int error = 0;
        for (char *p = strtok_r(tokens, ", \t", &save); p; p = strtok_r(NULL, ", \t", &save)) {
            char key[96];
            if (keys_to_labwc(p, key, sizeof key) < 0) {
                if (s->bad_key) s->bad_key(keys[i].rc ? keys[i].rc : "key_ime", p, s->arg);
                continue;
            }
            size_t before = (size_t)(at - line);
            if (fwrite(line, 1, before, out) != before || fputs("key=\"", out) == EOF ||
                xml_text(out, key) < 0 || fputc('"', out) == EOF || fputs(at + strlen(keys[i].mark), out) == EOF) {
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
    const struct { const char *tag, *end, *value; int empty_only, fallback_click, fallback_scroll; } tags[] = {
        { "<pointerSpeed>", "</pointerSpeed>", speed, 0, 0, 0 },
        { "<tap>", "</tap>", s->clicks == LABWC_CLICK_TAP ? "yes" : "no", 0, 1, 0 },
        { "<tapAndDrag>", "</tapAndDrag>", s->clicks == LABWC_CLICK_TAP ? NULL : "no", 1, 1, 0 },
        { "<dragLock>", "</dragLock>", s->clicks == LABWC_CLICK_TAP ? NULL : "no", 1, 1, 0 },
        { "<clickMethod>", "</clickMethod>", s->clicks == LABWC_CLICK_POINTING ? "none" : NULL, 1, 1, 0 },
        { "<scrollMethod>", "</scrollMethod>", scroll_method_value(s, in_touchpad), 1, 0, 1 },
        { "<scrollButton>", "</scrollButton>", !in_touchpad && s->middle_scroll == LABWC_MID_SCROLL_ON ? "274" : NULL, 1, 0, 1 },
        { "<mapToOutput>", "</mapToOutput>", s->touch_output, 1, 0, 0 },
    };
    int fallback_clicks = !s->full && in_touchpad && s->clicks != LABWC_CLICK_TAP;
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) {
        int apply = s->full || (fallback_clicks && tags[i].fallback_click) || tags[i].fallback_scroll;
        if (!apply && !tags[i].empty_only) continue;
        char *begin = strstr(line, tags[i].tag);
        if (!begin) continue;
        begin += strlen(tags[i].tag);
        const char *end = strstr(begin, tags[i].end);
        if (!end || (tags[i].empty_only && end != begin)) continue;
        const char *value = apply ? tags[i].value : NULL;
        if (!value || !*value) return 0;
        size_t n = (size_t)(begin - line);
        return fwrite(line, 1, n, out) == n && xml_text(out, value) == 0 && fputs(end, out) != EOF ? 0 : -1;
    }
    return fputs(line, out) == EOF ? -1 : 0;
}

int labwc_render(const struct labwc_render_spec *s, char **xml, size_t *len)
{
    if (!s || !s->template_path || !xml || !len || s->clicks > LABWC_CLICK_POINTING ||
        s->touchpad_scroll > LABWC_TP_SCROLL_NONE || s->middle_scroll > LABWC_MID_SCROLL_OFF) {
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
