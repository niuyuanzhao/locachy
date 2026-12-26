/*
 * Control Center item schema and rc.conf control_center_items parser/formatter.
 * Kept in its own translation unit so programs like settings.c link only this
 * pure schema without pulling Control Center rendering/hardware dependencies.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <string.h>

#include "control-center.h"

static const struct cc_item_def item_defs[] = {
    { CC_ITEM_VOLUME,     "volume",     N_("Volume slider"),
      N_("Adjust output volume and mute directly in Control Center.") },
    { CC_ITEM_BRIGHTNESS, "brightness", N_("Brightness slider"),
      N_("Adjust screen backlight brightness directly in Control Center.") },
    { CC_ITEM_ROTATE,     "rotate",     N_("Auto-rotate / Rotation lock"),
      N_("Toggle accelerometer auto-rotation independently; turning off locks the current angle.") },
    { CC_ITEM_INPUT,      "input",      N_("Built-in keyboard and touchpad"),
      N_("Enable or disable the machine profile's built-in input devices at any time.") },
    { CC_ITEM_TABLET,     "tablet",     N_("Tablet mode"),
      N_("Toggle touch-friendly tablet layout (two-row top bar, Home/Close buttons, auto OSK).") },
    { CC_ITEM_OSK,        "osk",        N_("On-screen keyboard"),
      N_("Toggle the shared on-screen keyboard.") },
    { CC_ITEM_BT,         "bt",         N_("Bluetooth"),
      N_("Bluetooth power switch, paired device quick connect, and Bluetooth manager.") },
    { CC_ITEM_AWAKE,      "awake",      N_("Keep awake"),
      N_("Keep the screen on: no automatic display-off or lock until turned off or the next start.") },
    { CC_ITEM_LOCK,       "lock",       N_("Lock screen"),
      N_("Lock the screen immediately.") },
    { CC_ITEM_HOME,       "home",       N_("Home"),
      N_("Return to Home.") },
    { CC_ITEM_OVERVIEW,   "overview",   N_("Window overview"),
      N_("Open the desktop window overview (shared Wayland display).") },
    { CC_ITEM_SCREENSHOT, "screenshot", N_("Screenshot"), N_("Capture a screenshot.") },
    { CC_ITEM_MIXER,      "mixer",      N_("Audio mixer"),
      N_("Open the audio mixer.") },
    { CC_ITEM_NET,        "net",        N_("Network settings"),
      N_("Open Network settings.") },
    { CC_ITEM_SETTINGS,   "settings",   N_("Settings"),
      N_("Open Settings.") },
};

#define CC_NITEMS ((int)(sizeof item_defs / sizeof item_defs[0]))

int cc_item_count(void) { return CC_NITEMS; }

const struct cc_item_def *cc_item_def(int index)
{
    return index >= 0 && index < CC_NITEMS ? &item_defs[index] : NULL;
}

uint32_t cc_items_parse(const char *value)
{
    if (!value) return CC_ITEMS_DEFAULT;
    const char *p = value + strspn(value, " \t,");
    if (!*p) return CC_ITEMS_DEFAULT;
    if (!strcmp(p, "none") || !strcmp(p, "off")) return 0;
    uint32_t mask = 0;
    while (*p) {
        size_t len = strcspn(p, " \t,");
        for (int i = 0; i < CC_NITEMS; i++) {
            if (strlen(item_defs[i].token) == len && strncmp(p, item_defs[i].token, len) == 0) {
                mask |= item_defs[i].bit;
                break;
            }
        }
        p += len;
        p += strspn(p, " \t,");
    }
    return mask;
}

void cc_items_format(uint32_t mask, char *out, size_t size)
{
    if (!out || !size) return;
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < CC_NITEMS; i++) {
        if (!(mask & item_defs[i].bit)) continue;
        int n = snprintf(out + used, size - used, "%s%s", used ? " " : "", item_defs[i].token);
        if (n < 0 || (size_t)n >= size - used) break;
        used += (size_t)n;
    }
    if (!used) snprintf(out, size, "none");
}
