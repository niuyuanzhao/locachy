/* seat's fallback labwc configuration (labwc_fallback_from): with no generated
 * /run/locachy/labwc-rc.xml, the template's placeholders become rc.conf's
 * defaults in labwc's spelling, so Super+Esc stays a home key in a window and
 * touchpad_clicks is respected without depending on host /etc/locachy/rc.conf. */
#include <stdio.h>
#include <string.h>
#include "config.h"

static const char *fixture_touchpad_clicks;
static const char *fixture_touchpad_scroll;
static const char *fixture_touchpad_circular;
static const char *fixture_middle_button_scroll;
static const char *fixture_xwayland_scaling;
static int fixture_rc_read_fields(struct conf_field *fields, size_t count);
#define rc_read_fields fixture_rc_read_fields
/* Compile the real renderer against the settings fixture while keeping the
 * other renderer symbols in the linked base library independent. */
#define labwc_render_from_rc fixture_labwc_render_from_rc
#define labwc_render fixture_labwc_render
#define rc_idle_policy_read fixture_rc_idle_policy_read
#include "../base/labwc-config.c"
#undef rc_idle_policy_read
#undef labwc_render
#undef rc_read_fields
#define main seat_main
#include "../progs/seat.c"
#undef main
#undef labwc_render_from_rc

static int fixture_rc_read_fields(struct conf_field *fields, size_t count)
{
    const struct { const char *name, *value; } vals[] = {
        { "touchpad_clicks", fixture_touchpad_clicks },
        { "touchpad_scroll", fixture_touchpad_scroll },
        { "touchpad_circular", fixture_touchpad_circular },
        { "middle_button_scroll", fixture_middle_button_scroll },
        { "xwayland_scaling", fixture_xwayland_scaling },
    };
    for (size_t i = 0; i < count; i++) {
        fields[i].found = 0;
        for (size_t j = 0; j < sizeof vals / sizeof vals[0]; j++) {
            if (vals[j].value && strcmp(fields[i].name, vals[j].name) == 0) {
                snprintf(fields[i].out, fields[i].size, "%s", vals[j].value);
                fields[i].found = 1;
            }
        }
    }
    return 0;
}

static int failed;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failed = 1;
}

static int has_line(const char *path, const char *text)
{
    char line[2048];
    FILE *f = fopen(path, "re");
    int found = 0;
    if (!f) return 0;
    while (!found && fgets(line, sizeof line, f)) found = strstr(line, text) != NULL;
    fclose(f);
    return found;
}

static int has_line_in_device(const char *path, int touchpad, const char *text)
{
    char line[2048];
    FILE *f = fopen(path, "re");
    int found = 0, in_dev = 0, is_tp = 0;
    if (!f) return 0;
    while (!found && fgets(line, sizeof line, f)) {
        if (strstr(line, "<device")) {
            in_dev = 1;
            is_tp = strstr(line, "category=\"touchpad\"") != NULL;
        } else if (strstr(line, "</device>")) {
            in_dev = 0;
            is_tp = 0;
        } else if (in_dev && is_tp == touchpad && strstr(line, text) != NULL) {
            found = 1;
        }
    }
    fclose(f);
    return found;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    char template_path[512], out_path[512];
    snprintf(template_path, sizeof template_path, "%s/template.xml", argv[1]);
    snprintf(out_path, sizeof out_path, "%s/labwc-rc.xml", argv[1]);
    FILE *t = fopen(template_path, "we");
    if (!t) return 2;
    fputs("<openbox_config>\n"
          "<core>\n"
          "  <xwaylandScale>system</xwaylandScale>\n"
          "</core>\n"
          "<libinput>\n"
          "  <device>\n"
          "    <pointerSpeed>0.4</pointerSpeed>\n"
          "    <scrollMethod></scrollMethod>\n"
          "    <scrollButton></scrollButton>\n"
          "  </device>\n"
          "  <device category=\"touchpad\">\n"
          "    <pointerSpeed>0.4</pointerSpeed>\n"
          "    <tap>yes</tap>\n"
          "    <tapAndDrag></tapAndDrag>\n"
          "    <dragLock></dragLock>\n"
          "    <clickMethod></clickMethod>\n"
          "    <scrollMethod></scrollMethod>\n"
          "  </device>\n"
          "</libinput>\n"
          "<keyboard>\n"
          "  <keybind key=\"HOME-KEY\"><action name=\"Execute\" command=\"/usr/local/lib/locachy/labwc-control --action home\" /></keybind>\n"
          "  <keybind key=\"LOCK-KEY\"><action name=\"Execute\" command=\"/usr/local/lib/locachy/labwc-control --action lock\" /></keybind>\n"
          "  <keybind key=\"SEARCH-KEY\"><action name=\"Execute\" command=\"/usr/local/bin/locachy-seat --window search\" /></keybind>\n"
          "  <keybind key=\"TERMINAL-KEY\"><action name=\"Execute\" command=\"foot\" /></keybind>\n"
          "  <keybind key=\"IME-KEY\"><action name=\"Execute\" command=\"ime\" /></keybind>\n"
          "</keyboard>\n"
          "</openbox_config>\n", t);
    fclose(t);

    fixture_touchpad_clicks = fixture_touchpad_scroll = fixture_touchpad_circular = fixture_middle_button_scroll = NULL;
    const char *rc = labwc_fallback_from(template_path, out_path);
    check(rc == out_path, "the fallback is the written file, not the template");
    check(has_line(out_path, "key=\"W-Escape\""), "Super+Esc is bound (W-Escape)");
    check(has_line(out_path, "key=\"C-A-Escape\""), "Ctrl+Alt+Esc is bound");
    check(has_line(out_path, "key=\"C-A-Super_L\""), "Ctrl+Alt+Super is bound");
    check(!has_line(out_path, "XF86Launch1"), "no vendor key in the defaults");
    check(has_line(out_path, "key=\"W-l\""), "the lock key is Super+l");
    check(has_line(out_path, "key=\"W-space\""), "the search key is Super+Space");
    check(has_line(out_path, "key=\"C-A-t\""), "the terminal key is Ctrl+Alt+t");
    check(has_line(out_path, "labwc-control --action home") && has_line(out_path, "--action lock"),
          "each key keeps its own action");
    check(!has_line(out_path, "HOME-KEY") && !has_line(out_path, "LOCK-KEY") &&
          !has_line(out_path, "SEARCH-KEY") && !has_line(out_path, "TERMINAL-KEY"),
          "no placeholder is left");
    check(!has_line(out_path, "IME-KEY"), "the input method placeholders are the bar's, left out");
    check(has_line(out_path, "<tap>yes</tap>") && !has_line(out_path, "<tapAndDrag>") &&
          !has_line(out_path, "<dragLock>") && !has_line(out_path, "<clickMethod>") &&
          !has_line(out_path, "<scrollMethod>") && !has_line(out_path, "<scrollButton>"),
          "unset touchpad_clicks and scroll settings keep tap yes and drop empty placeholders in fallback");

    check(has_line(out_path, "<xwaylandScale>system</xwaylandScale>"),
          "missing X11 scaling defaults to system in the seat fallback");
    static const struct { const char *value, *tag; } scales[] = {
        { "native", "<xwaylandScale>native</xwaylandScale>" },
        { "system", "<xwaylandScale>system</xwaylandScale>" },
        { "unknown", "<xwaylandScale>system</xwaylandScale>" },
        { "", "<xwaylandScale>system</xwaylandScale>" },
    };
    for (size_t i = 0; i < sizeof scales / sizeof *scales; i++) {
        fixture_xwayland_scaling = scales[i].value;
        rc = labwc_fallback_from(template_path, out_path);
        check(rc == out_path && has_line(out_path, scales[i].tag), scales[i].tag);
    }
    fixture_xwayland_scaling = NULL;
    const struct labwc_render_spec invalid = { .template_path = template_path, .xwayland_scale = -1 };
    char *xml = NULL;
    size_t len = 0;
    check(fixture_labwc_render(&invalid, &xml, &len) == -1 && errno == EINVAL,
          "the renderer rejects an out-of-range X11 scaling enum");
    free(xml);

    fixture_touchpad_clicks = "pointing";
    rc = labwc_fallback_from(template_path, out_path);
    check(rc == out_path && has_line(out_path, "<tap>no</tap>") &&
          has_line(out_path, "<tapAndDrag>no</tapAndDrag>") &&
          has_line(out_path, "<dragLock>no</dragLock>") &&
          has_line(out_path, "<clickMethod>none</clickMethod>"),
          "touchpad_clicks=pointing disables tap, tapAndDrag, dragLock and clickMethod in fallback");

    fixture_touchpad_clicks = "press";
    rc = labwc_fallback_from(template_path, out_path);
    check(rc == out_path && has_line(out_path, "<tap>no</tap>") &&
          has_line(out_path, "<tapAndDrag>no</tapAndDrag>") &&
          has_line(out_path, "<dragLock>no</dragLock>") &&
          !has_line(out_path, "<clickMethod>"),
          "touchpad_clicks=press disables tap, tapAndDrag and dragLock without clickMethod in fallback");

    fixture_touchpad_clicks = NULL;
    fixture_middle_button_scroll = "on";
    fixture_touchpad_scroll = "edge";
    rc = labwc_fallback_from(template_path, out_path);
    check(rc == out_path &&
          has_line_in_device(out_path, 0, "<scrollMethod>onbutton</scrollMethod>") &&
          has_line_in_device(out_path, 0, "<scrollButton>274</scrollButton>") &&
          !has_line_in_device(out_path, 1, "<scrollMethod>onbutton</scrollMethod>") &&
          !has_line_in_device(out_path, 1, "<scrollButton>"),
          "middle_button_scroll=on emits onbutton and scrollButton 274 in default device only");
    check(has_line_in_device(out_path, 1, "<scrollMethod>edge</scrollMethod>") &&
          !has_line_in_device(out_path, 0, "<scrollMethod>edge</scrollMethod>"),
          "touchpad_scroll=edge emits scrollMethod edge inside touchpad device only");

    fixture_middle_button_scroll = "off";
    fixture_touchpad_scroll = NULL;
    fixture_touchpad_circular = "0";
    rc = labwc_fallback_from(template_path, out_path);
    check(rc == out_path &&
          has_line_in_device(out_path, 0, "<scrollMethod>none</scrollMethod>") &&
          !has_line_in_device(out_path, 0, "<scrollButton>") &&
          has_line_in_device(out_path, 1, "<scrollMethod>twofinger</scrollMethod>"),
          "middle_button_scroll=off and legacy touchpad_circular=0 render in fallback");

    fixture_touchpad_clicks = fixture_touchpad_scroll = fixture_touchpad_circular = fixture_middle_button_scroll = NULL;
    const char *missing = "/nonexistent/template.xml";
    check(labwc_fallback_from(missing, out_path) == missing,
          "a missing template falls back to the template path (labwc then reports it)");
    check(labwc_fallback_from(template_path, "/nonexistent/labwc-rc.xml") == template_path,
          "an unwritable generated file leaves the template available");
    puts(failed ? "FAIL labwc fallback" : "PASS labwc fallback: Super+Esc stays home without a generated configuration");
    return failed;
}
