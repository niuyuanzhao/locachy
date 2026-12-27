/*
 * The base library on the Linux kernel: what every payload links. The
 * kernel is only the hardware layer; a payload reaches it through its stable
 * interface alone (system calls and device files), so the kernel can be
 * replaced by a newer one without touching any of this.
 *
 * Programs see only this header and are linked statically (musl). The
 * library and every program are built together from the same source.
 */
#ifndef BASE_H
#define BASE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "app-state.h"
#include "config.h"
#include "theme.h"
#include "session.h"
#include "input-raw.h"

/* One Unix SEQPACKET request and reply (base_packet_exchange in session.h)
 * under a single deadline. Returns reply bytes excluding the added NUL, or -1. */
int base_unix_exchange(const char *path, const void *req, size_t req_len,
                       char *reply, size_t reply_size, int timeout_ms);
/* Join an absolute XDG_RUNTIME_DIR and a socket name; no fallback. */
int base_runtime_socket(const char *name, char *out, size_t size);

/* Visit evdev paths in ascending numeric order until fn returns nonzero.
 * Return that value, 0 on exhaustion (or missing directory), or -1 on scan error. */
int base_input_event_each(int (*fn)(const char *path, void *arg), void *arg);

/* Log a line to the console (the serial port in QEMU): printf format, no
 * newline needed. */
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Redirect stderr only when it was sent to /dev/null. */
void base_kmsg_redirect(void);

/* Seconds since the kernel started. */
double uptime(void);

/* Format system status (Wi-Fi, Battery/AC, optional IME mode tag, and clock). */
void base_status(const char *ime_tag, char *out, size_t size);

/* The status as short texts for a bar with two rows (locachy-bar), with also
 * the microphone, memory and CPU; "" for what is not there. What changes by
 * events (NetworkManager, BlueZ, power supply uevents, delivered through GLib's
 * main context) is read at once: 1 if any of it differs from the last call. */
struct status_fields {
    char volume[24], mic[24];          /* "Vol 50%"         "Mic 100%" */
    char bluetooth[24], bt_device[48]; /* "BT on"           "idle" / device */
    char network[80], address[64];     /* "Wi-Fi HomeNet"   "192.168.1.23" */
    char battery[24], power[40];       /* "Bat 80%"         "7.5 W, 3h20m" */
    char periph[24], periph_detail[48];/* "Share HID"       peer summary (empty when idle) */
    char update[24], update_detail[48];/* "Update"          "waiting for 2" (empty when idle, update-state.h) */
    char memory[32], swap[32];         /* "RAM 3.1/15.4G"   "Swap 0.0/20.0G" */
    char cpu[16], temp[16];            /* "CPU 12%"         "52°C" */
    char time[24], date[16];           /* "03:18 Tue"       "2026-10-20" */
};
struct pollfd;
#define BASE_STATUS_POLL_MAX 66
int base_status_fields(struct status_fields *out);
int base_status_poll_prepare(struct pollfd *fds, int max, int *timeout_ms);
int base_status_poll_dispatch(const struct pollfd *fds, int n, int polled, int check_status);
#define MACHINES_DIR "/usr/local/share/locachy/machines"
int base_brightness_get(int *cur, int *max_val);
int base_brightness_set(int target, int max_ref); /* the level now set, never below the visible minimum; or -1 */
int base_brightness_restore(void);
int base_brightness_key(int action_key, char *toast, size_t size);

/* The system's startup file (rc.c): NAME="VALUE" lines as in BSD's rc.conf.
 * rc_read calls fn for each setting, in file order; -1 if there is no file. */
#ifndef RC_CONF /* a test compiles base/rc.c with its own fixture path */
#define RC_CONF "/etc/locachy/rc.conf"
#endif
int rc_read(void (*fn)(const char *name, const char *value, void *arg), void *arg);
/* Read one key from rc.conf (with machine profile layering) into out[size].
 * Returns 1 if found, 0 if absent or rc.conf unreadable (out set to ""). */
int rc_get(const char *key, char *out, size_t size);
/* Returns 1 if key is present and non-blank in rc.conf, 0 otherwise. */
int rc_has(const char *key);
/* NAME="VALUE" in place of the line(s) of NAME, or at the end; value NULL:
 * none. VALUE has no quote or newline. 0, or -1. */
int rc_set(const char *name, const char *value);
/* The same for another file of that form (a container's configuration). */
int conf_read(const char *path, void (*fn)(const char *name, const char *value, void *arg), void *arg);
int conf_set(const char *path, const char *name, const char *value);
/* Plain KEY=VALUE line files (open.conf, aur-providers.conf): keys may
 * contain any character except '=', '\r', '\n'. Shared locked atomic writes. */
#ifndef AUR_PROVIDERS
#define AUR_PROVIDERS "/etc/locachy/aur-providers.conf"
#endif
int conf_kv_read(const char *path, void (*fn)(const char *key, const char *value, void *arg), void *arg);
int conf_kv_set(const char *path, const char *key, const char *value);
/* AUR dependency provider choices reported by locachy-build / locachy-pkg /
 * locachy-install on exit 4 ("AUR provider to choose:" / "AUR provider option:").
 * Shared by packages and installer (rc.c). */
#define AUR_PROV_MAX 24
#define AUR_PROV_OPTS_MAX 64
struct aur_prov_opt {
    char name[64], version[64], desc[160];
    int votes, out_of_date;
};
struct aur_prov_need {
    char cap[64], spec[128], previous[64], chosen[64];
    struct aur_prov_opt opts[AUR_PROV_OPTS_MAX];
    int nopts;
};
struct aur_prov_list {
    struct aur_prov_need items[AUR_PROV_MAX];
    int count;
};
int aur_prov_feed(struct aur_prov_list *list, const char *line);
int aur_prov_finalize(struct aur_prov_list *list, const char *path);
int aur_prov_refresh(struct aur_prov_list *list, const char *path);
int aur_prov_unresolved(const struct aur_prov_list *list);
void aur_prov_format_opt(const struct aur_prov_opt *opt, const char *ood_tag, char *out, size_t size);
void aur_prov_names(const struct aur_prov_need *need, char *out, size_t size);
/* A container or app name (rc.c): [A-Za-z0-9._-], 1..63 bytes, a letter or
 * digit first, no "..". window-NAME (a native window) only with
 * allow_window_prefix. 1 or 0. */
int base_valid_app_name(const char *name, int allow_window_prefix);

/* Text (text.c). natural_cmp orders names as people do (a2 before a10;
 * leading zeros skipped), ASCII case folded unless case_sens. text_human_size:
 * "512 B", "1.4 GiB". base_split_tsv: line split at tabs in place (empty
 * fields kept, a trailing CR/LF dropped) into at most max fields; how many. */
int natural_cmp(const char *a, const char *b, int case_sens);
void text_human_size(long long n, char *out, size_t size);
int base_split_tsv(char *line, char **out, int max);
enum base_text_encoding { BASE_TEXT_UTF8, BASE_TEXT_UTF16LE, BASE_TEXT_UTF16BE, BASE_TEXT_GB18030 };
/* Detect UTF-8/UTF-16 BOMs or valid UTF-8, then try GB18030. On success
 * *out is malloc-owned, NUL-terminated UTF-8 with length *out_len (may
 * include embedded NUL). Returns -1 with errno for invalid input or failure. */
int base_decode_text(const uint8_t *raw, size_t len, char **out, size_t *out_len,
                     int *encoding_out, int *had_bom_out);
/* Split the next writable LF-delimited row in place; 0 at EOF. */
int base_tsv_next(char **cursor, char **fields, int cap);
/* Copy at most size-1 bytes, NUL-terminate if size > 0, and return bytes copied.
 * NULL src means an empty string. */
size_t base_copy_z(char *dst, size_t size, const char *src);
/* Add to the text in out, cut to its size: sep first when there is some text already. */
void base_append(char *out, size_t size, const char *sep, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
/* Room for need elements in the heap array that *array (a pointer of any type)
 * points to and *cap counts, at least doubled when it grows: 1; or 0 with
 * errno set and the array as it was. */
int base_grow(void *array, int *cap, size_t need, size_t element);
/* v limited to lo..hi; callers keep lo <= hi (if hi < lo: lo when v < lo, else hi). */
int base_clamp(int v, int lo, int hi);
/* Path bytes only (no scheme/authority). Encode all but RFC 3986 unreserved
 * bytes and '/'. Decode nonhex/incomplete escapes literally. Return 0, or
 * -1 on overflow or decoded NUL (out is set to "" if cap > 0). */
int base_percent_path_encode(const char *src, char *out, size_t cap);
int base_percent_path_decode(const char *src, char *out, size_t cap);

/* Unicode (unicode.c, Unicode 17.0.0 UCD): the cells code point cp takes, 0 for
 * combining marks and format characters, 2 for East Asian Wide/Fullwidth, 1
 * otherwise, independent of the locale; base_unicode_is_wide: 2 cells. One
 * table for layout and drawing. */
int base_unicode_char_cells(uint32_t cp);
int base_unicode_is_wide(uint32_t cp);
/* UTF-8 (text.c). decode: the code point at *p (before end), *p moved past
 * it; a bad lead byte, a cut sequence or a bad continuation gives '?' and
 * moves one byte. encode: cp into out (4 bytes room), its length; cp above
 * U+10FFFF is '?'; cp 0 is one NUL byte. */
enum base_utf8_policy { BASE_UTF8_TOLERANT, BASE_UTF8_STRICT };
/* Strict also rejects overlong sequences, surrogates and non-Unicode values;
 * every error consumes one byte and emits U+FFFD instead of '?'. */
uint32_t base_utf8_next(const unsigned char **p, const unsigned char *end, enum base_utf8_policy policy);
uint32_t base_utf8_decode(const unsigned char **p, const unsigned char *end);
int base_utf8_encode(uint32_t cp, char *out);
/* Saturating sum of Unicode cells under the chosen decoding policy. */
int base_utf8_cells(const char *text, enum base_utf8_policy policy);
/* text.c: the first match of needle in haystack ignoring ASCII case
 * (non-ASCII bytes exact), NULL for none, an empty needle or NULL; whether s
 * starts with an RFC 3986 scheme and ':' (a URL, not a path). */
const char *str_find_ci(const char *haystack, const char *needle);
int url_has_scheme(const char *s);
/* Exact key match; returns the raw label, or fallback when absent. */
struct base_label { const char *key, *label; };
const char *base_label_lookup(const struct base_label *table, size_t n, const char *key, const char *fallback);
/* The first of n rows of stride bytes that is text, or -1: a char[][], structs
 * whose name comes first, or (stride 0) a table of pointers. NULL text: -1. */
int base_text_index(const void *rows, size_t stride, int n, const char *text);
/* cgroup.c: the "populated" and "frozen" values of a cgroup v2 cgroup.events
 * file at events_path; 0 when absent or unreadable. */
int cgroup_populated(const char *events_path);
int cgroup_frozen(const char *events_path);
/* One app cgroup snapshot: -1 on error, 0 empty, 1 running, 2 frozen. */
int cgroup_app_state(const char *root, const char *name);

/* Kernel events (uevent.c). open_uevent_socket: the kernel's own uevents
 * (netlink group 1), non-blocking, close-on-exec, 256 KiB receive buffer; -1
 * with errno. base_drain_uevents reads all queued uevents: 1 if one was of
 * SUBSYSTEM=subsystem, 0 if none, -1 on a socket error; *overflow 1 when the
 * kernel dropped events (rescan). base_inotify_name_changed drains an
 * inotify fd: 1 if an event named name, the queue overflowed, the watch
 * went, or the read failed (rescan). */
int open_uevent_socket(void);
int open_uevent_socket_groups(unsigned int groups);
int base_drain_uevents(int fd, const char *subsystem, int *overflow);
struct inotify_event;
/* Read at most max_reads batches from a nonblocking fd (0 drains until EAGAIN);
 * visit every record including watch loss/overflow (NULL discards records).
 * Returns 1 if read, 0 if empty, -1 on error. */
int base_inotify_drain(int fd, unsigned max_reads,
                       void (*visit)(const struct inotify_event *, void *), void *arg);
int base_inotify_name_changed(int fd, const char *name);

/* The interface's language (i18n.c): GNU gettext, domain
 * "locachy", catalogs LOCALE_DIR/LL_CC/LC_MESSAGES/locachy.mo compiled from
 * po/LL_CC.po by make.sh. rc.conf's language="zh_CN.UTF-8" selects the
 * generated locale for LC_MESSAGES; none, English or a locale that is not
 * there: the English the program is written in. Only interface text is
 * marked, where it is written: _("...") translates it there; N_("...") marks
 * text of a static table, translated where it is shown (_(table[i]));
 * C_("context", "...") for a short text that means two things; P_("one",
 * "many", n) for a count. Never file, package or container names, types,
 * logs or configuration keys. base_language_reload: rc.conf read again
 * (settings changes it, then SIGHUP). LOCACHY_LANG and LOCACHY_LOCALE_DIR
 * override both, for tests. */
#define LOCALE_DIR "/usr/local/share/locale"
#define I18N_DOMAIN "locachy"
const char *base_tr(const char *msgid);
const char *base_trc(const char *context, const char *msgid);
const char *base_trn(const char *one, const char *many, unsigned long n);
#define _(s) base_tr(s)
#define N_(s) (s)
#define C_(c, s) base_trc(c, s)
#define P_(one, many, n) base_trn(one, many, n)
const char *base_language(void); /* rc.conf's language, "" when English */
void base_language_reload(void);

/* The shared compositor's configuration as used: /etc/locachy/labwc/rc.xml
 * with rc.conf's values, written by settings. */
#define LABWC_RC "/run/locachy/labwc-rc.xml"

/* The screens' settings: CONNECTOR=PLACE,MODE,SCALE[,X,Y][,transform=T],
 * signed logical coordinates when present; PLACE origin/right/left/above/below
 * for legacy placement, MODE WIDTHxHEIGHT[@MILLIHZ] or preferred, SCALE
 * fractional; T normal, 90, 180 or 270: wl_output's transform (the picture
 * turned counter-clockwise, as wlr-randr and kanshi name it), absent: the
 * panel's own (monitor_panel_transform). The same scale and transform apply
 * to the shared display and to the framebuffer programs. monitor_conf: 1 and
 * *out if connector name has a line; otherwise 0 and the defaults (right,
 * preferred, scale 0: not set, transform -1: not set). */
#define MONITORS_CONF "/etc/locachy/monitors.conf"
struct monitor_conf {
    char place[16];
    int width, height; /* 0: active advertised mode, else preferred */
    int refresh_mhz;    /* 0: current/preferred; otherwise exact millihertz */
    double scale;      /* 0: not set */
    int has_position, x, y; /* signed logical coordinates when set */
    int transform;     /* -1: not set; else WL_OUTPUT_TRANSFORM_NORMAL..270 (0..3) */
};
int monitor_conf(const char *name, struct monitor_conf *out);
/* The kernel's "panel orientation" of connector name (a panel mounted turned,
 * from the driver, a DMI quirk or video=NAME:panel_orientation=), as the
 * transform that shows it upright, as wlroots maps it: Normal 0, Left Side Up
 * 90 (1), Upside Down 180 (2), Right Side Up 270 (3). 0 when the connector
 * has none, -1 when no DRM card has the connector. Never needs DRM master. */
int monitor_panel_transform(const char *name);
/* A turn of connector name made at run time (automatic rotation), kept apart
 * from the person's monitors.conf: MONITOR_RUNTIME_CONF has lines
 * CONNECTOR="normal"|"90"|"180"|"270", written through conf_update by the
 * orientation service and gone at reboot (/run). 0..3, or -1 when it has
 * none. */
#define MONITOR_RUNTIME_CONF "/run/locachy/monitor-runtime"
int monitor_runtime_transform(const char *name);
/* The transform connector name is shown with: its monitors.conf one when
 * set, else its run-time one (monitor_runtime_transform), else the panel's
 * own (0 when unknown). */
int monitor_transform(const char *name);
/* Advertised DRM modes, one per resolution and exact millihertz value.
 * current/preferred are flags; -1 if the connector could not be queried.
 * It never changes a mode or opens DRM master. */
struct monitor_mode {
    int width, height, refresh_mhz, current, preferred;
};
int monitor_modes(const char *connector, struct monitor_mode *out, int max);
/* Whether connector name is the computer's own screen: an eDP, LVDS or DSI
 * one, or, when rc.conf says internal_screen="NAME", that one only (a panel
 * on another kind of connector, as the X230's on DP-3). */
int monitor_internal(const char *name);

/* The screen (screen.c): one logical picture mirrored to connected outputs
 * of the selected DRM card, each in its preferred mode. The picture follows
 * the first selected output's size on each take (K_SHOWN asks for a redraw);
 * other output sizes fit that picture with black borders. Text is Terminus from
 * BASE_FONT_DIR, TEXT_H pixels high at the first output's scale of 1 (its
 * MONITORS_CONF scale, else 1; 14 to 56 pixels, above 32 a Terminus of half
 * the size drawn twice as large), and the top bar one and a half rows;
 * font_path is the font when those cannot be read. Colours are 0xRRGGBB;
 * positions are character cells. Returns 1 if any output is usable; otherwise
 * logs why. BASE_FONT is Terminus 16 bold (the initramfs has only that). */
#define BASE_FONT "/usr/local/share/locachy/font.psf"
int screen_open(const char *font_path);
/* Switch a Linux VT to graphics with its keyboard off. Return 0 and save
 * the keyboard mode on success, -1 if not a VT or if the transition fails. */
int base_console_take(int fd, int *keyboard_mode);
/* Restore text mode and flush input on a Linux VT. A negative fd is a
 * no-op; a negative keyboard mode restores the default (Unicode). */
void base_console_restore(int fd, int keyboard_mode);
/* Prevent automatic terminal (SSH/PTY) backend selection for programs that
 * always drive physical DRM outputs (extdisplay, lock). Call before screen_open. */
void screen_direct_only(void);
/* Extended mode is opt-in; existing programs keep the mirrored canvas. Each
 * selected output is drawn in its native pixels and its own text scale. */
struct screen_output {
    char name[32];
    int x, y, width, height;       /* logical desktop rectangle (turned by transform) */
    int pixel_width, pixel_height;
    int cols, rows;
    double scale;
    int internal;                  /* process 1's screen_places: the built-in panel */
    int transform;                 /* monitor_transform: 0..3, the picture turned on this output */
};
int screen_extended(int on);
int screen_is_extended(void);
int screen_output_current(void);
int screen_output_count(void);
int screen_output_get(int index, struct screen_output *out);
int screen_output_select(int index); /* previous index, or -1 on failure */
/* Desktop point to output/local native pixels; -1 in a gap or off-screen. */
int screen_output_at(int x, int y, int *local_x, int *local_y);
/* Move a desktop point onto the union of available output rectangles. */
void screen_output_project(int *x, int *y);
/* Read the scale again (settings changed it, or another output became the
 * first): 1 if the font and so the cells changed, and the picture is cleared
 * for a redraw. Taking the screen back (K_SHOWN) does this by itself. */
int screen_rescale(void);
int screen_cols(void);
int screen_rows(void);
void screen_describe(void); /* one log line: resolution, scale, font, cells */
void screen_pixels(int *width, int *height);
void screen_cell_at(int x, int y, int *col, int *row);
/* Whole cells, and with them what is less than one: beside the last column
 * always, below the last row for a page (more rows than one, all columns). */
void screen_fill(int col, int row, int cols, int rows, uint32_t rgb);
/* Text from (col, row), clipped at the end of the line. */
void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg);
/* The cells screen_text gives character cp: 2 for a wide (CJK) one, else 1. */
int screen_char_cells(uint32_t cp);
/* Pictures (a document's page): rows of 0xRRGGBB pixels, stride pixels a
 * row, drawn at pixel (x, y) of the picture and clipped to it; and a filled
 * rectangle of pixels. */
void screen_blit(int x, int y, int w, int h, const uint32_t *px, int stride);
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb);
/* The cells in pixels: each is *w by *h, and row 0 starts *top pixels down. */
void screen_cells(int *w, int *h, int *top);
/* The pixel rows of the canvas above a Wayland window (the hidden top bar's); 0 direct. */
int screen_window_top(void);
/* Make damage on every drawn output visible, regardless of the selected target. */
void screen_flush(void);
/* Path to a DRM render node (/dev/dri/renderD*) for decoding on the selected
 * card: selector is "auto" (or empty/NULL), "cardN", the card's driver name as
 * sysfs gives it, or a PCI slot. With a scanout card open, only that card's
 * own node is returned (a PRIME dma-buf imports only on the device it scans
 * out from), and only if that card reports PRIME import (DRM_CAP_PRIME, asked
 * once per card); -1 when the selected card is another one or cannot import.
 * Without an open card, "auto" picks only a card already driving a screen, so
 * an idle GPU is never woken. Whether VA-API decodes there is the decoder's
 * own run-time check, with software decoding as its fallback. */
int screen_render_node_for(const char *selector, char *path, size_t size);
/* DRM card selection and pure-sysfs enumeration (never opens /dev/dri/card*
 * so suspended discrete GPUs stay asleep). Selectors are "auto" (or empty/NULL),
 * "cardN", the bound driver's name (the basename of device/driver in sysfs), or
 * a PCI slot ("0000:00:02.0"). */
struct screen_card_info {
    char name[16];     /* "card0" */
    char driver[32];   /* the bound driver's name, from sysfs; "" if none */
    char pci[32];      /* "0000:00:02.0" or "" */
    int connected_outputs;
};
int screen_list_cards(struct screen_card_info *out, int max);
int screen_card_matches(const char *card_name_or_path, const char *selector);
int screen_select_card_path(const char *selector, char *out, size_t size);
/* A startup snapshot, not an open or a lease. Returns 1 with both card
 * paths for an unambiguous built-in hybrid, or 0 with empty paths: exactly
 * two display-class PCI cards under one host bridge, panel_card the one
 * driving the connected built-in panel (monitor_internal), offload_card the
 * other, which must be fixed (not removable); no vendor or driver is
 * consulted. The
 * runtime entry point also requires an installed root, layered policy auto
 * (the default) and no explicit card override. The _from variant only
 * checks topology and device node metadata, for a supplied sysfs/dev tree. */
struct screen_hybrid_route {
    char panel_card[64];
    char offload_card[64];
};
int screen_hybrid_route(struct screen_hybrid_route *out);
int screen_hybrid_route_from(const char *sysfs_drm_dir, const char *dev_dri_dir,
                             struct screen_hybrid_route *out);
/* Present a DRM PRIME dma-buf full-screen on the primary output without copying
 * pixels through CPU memory; -1 if unsupported or multi-output. Uses non-blocking
 * DRM page flip when available (caller polls screen_flip_fd() and calls
 * screen_flip_complete()), falling back to synchronous SETCRTC otherwise.
 * When generation != 0 and slot < SCREEN_DMABUF_SLOTS, DRM FBs are cached per
 * slot so subsequent frames on the same slot can pass num_planes == 0 with no
 * PRIME fds; returns -1 with errno=ENOENT if the slot is not cached yet. */
#define SCREEN_DMABUF_MAX_PLANES 4
#define SCREEN_DMABUF_SLOTS 3
struct screen_dmabuf_planes {
    uint32_t fourcc;
    uint32_t num_planes;
    uint32_t slot;
    uint32_t generation;
    uint32_t pitches[SCREEN_DMABUF_MAX_PLANES];
    uint32_t offsets[SCREEN_DMABUF_MAX_PLANES];
    uint64_t modifiers[SCREEN_DMABUF_MAX_PLANES];
    int fds[SCREEN_DMABUF_MAX_PLANES];
};
/* Returns 1 if an async page flip is in flight (wait on screen_flip_fd() and
 * call screen_flip_complete()), 0 if already presented synchronously, or -1
 * on error (errno set). */
int screen_present_dmabuf_planes(const struct screen_dmabuf_planes *p, uint32_t w, uint32_t h);
/* Tear-free double-buffered CPU pixel presentation for single-output mirrored
 * mode: writes pixels directly into the inactive back dumb framebuffer (skipping
 * shadow/present_diff) and flips to it via DRM_IOCTL_MODE_PAGE_FLIP with
 * DRM_MODE_PAGE_FLIP_EVENT. Returns 1 if an async page flip is in flight (wait
 * on screen_flip_fd() and call screen_flip_complete() before presenting again),
 * 0 if presented synchronously, or -1 on error (errno=EBUSY while a flip is in
 * flight, or ENOTSUP/EINVAL when double-buffered presentation is unavailable). */
int screen_present_shm_flip(const uint32_t *pixels, uint32_t w, uint32_t h);
/* DRM fd to poll for POLLIN while an async flip is pending; -1 if none pending. */
int screen_flip_fd(void);
/* Drain DRM flip completion events; returns 1 when a pending flip completed, 0
 * if still pending, or -1 on error. */
int screen_flip_complete(void);
/* Clear stuck async flip bookkeeping after a flip completion timeout so the
 * next frame is not permanently rejected with EBUSY. */
void screen_flip_reset(void);
/* The status bar at the top, as on the shared display (panel.c), with title
 * (the program) and ime (its input method mode, or NULL). The cells start
 * half a row below the top, so that row 0 is within the bar:
 * draw it after anything that covers row 0. */
void screen_bar(const char *title, const char *ime);

/* The framebuffer programs' text row at scale 1, and the shared display's
 * overlays' (locachy-bar): 18, a size larger than the 16 of a console, as
 * Terminus is narrow and light beside the shared display's programs' fonts
 * (Edge's tab titles at 150%: capitals 16 pixels high, Terminus 24's 15, and
 * wider and heavier); there, 125% gives Terminus 24. */
#define TEXT_H 18
/* The text row in pixels at a scale: TEXT_H times it, the nearest Terminus
 * size (above 32, one of half the size drawn twice as large). The direct
 * screens' cells, and at each screen's scale the shared display's bar (one
 * and a half of these rows) and overlays: the same on both sides. */
int text_px(double scale);
/* The status bar (panel.c), the same on the shared display (locachy-bar,
 * at each screen's scale) and at the top of the framebuffer programs: two
 * rows of text, PANEL_H pixels at scale 1: one and a half rows of the text
 * below it. Drawing is into ARGB pixels px, w wide and h high (the bar's
 * height there), with stride pixels a row. */
#define PANEL_H (TEXT_H * 3 / 2)
#define PANEL_BG 0xFF203048u
#define BASE_FONT_DIR "/usr/local/share/locachy/terminus" /* ter-uNN[nb].psf, 12..32 pixels */
/* The largest Terminus at most height pixels high (bold or not); NULL if
 * none can be read. */
struct panel_font;
const struct panel_font *panel_font(int height, int bold);
void panel_font_size(const struct panel_font *f, int *w, int *h);
/* Text from pixel (x, y), clipped at w and h. */
void panel_text(uint32_t *px, int w, int h, int stride, int x, int y, const char *s,
                uint32_t fg, uint32_t bg, const struct panel_font *f);
int panel_text_width(const char *s, const struct panel_font *f);
/* s cut to fit width pixels, ending in an ellipsis when it was cut. */
void panel_text_fit(char *out, size_t size, const char *s, int width, const struct panel_font *f);
/* The bytes of the longest start of s that fits in width pixels. */
size_t panel_text_cut(const char *s, int width, const struct panel_font *f);
void panel_fill(uint32_t *px, int w, int h, int stride, int x, int y, int bw, int bh, uint32_t argb);
/* Wide characters' fonts again when fontconfig's configuration or fonts have
 * changed since they were read (fonts installed): locachy-bar on SIGHUP. 1
 * when they were read again. */
int panel_fonts_reload(void);
/* How many containers are frozen; *ram: the memory of container name. */
int panel_containers(const char *name, unsigned long long *ram);
void panel_containers_invalidate(void); /* the next panel_containers reads the cgroups again */
/* The status blocks on the right the last panel_draw showed, pixels [x0, x1)
 * of its px, for a caller that opens their tool or settings on a click, plus
 * LOCachy and the resource monitor block at the left. The title and input
 * method blocks have none. */
enum panel_block {
    PANEL_BLOCK_NONE, PANEL_BLOCK_VOLUME, PANEL_BLOCK_BLUETOOTH, PANEL_BLOCK_NETWORK,
    PANEL_BLOCK_BATTERY, PANEL_BLOCK_TIME, PANEL_BLOCK_LOCACHY,
    PANEL_BLOCK_TABLET, /* tablet mode toggle (legacy / direct message) */
    PANEL_BLOCK_OSK,    /* on-screen keyboard toggle (when enabled or tablet-capable) */
    PANEL_BLOCK_HOME,   /* tablet mode: direct return to Home */
    PANEL_BLOCK_CLOSE,  /* tablet mode: close focused window or quit direct program */
    PANEL_BLOCK_CC,     /* Control Center enter/exit toggle button */
    PANEL_BLOCK_ROTATE, /* tablet mode: automatic rotation on / locked */
    PANEL_BLOCK_MONITOR, /* live system resource monitor (CPU/temp/RAM/swap) */
    PANEL_BLOCK_NOTES,   /* Notification Center trigger button */
    PANEL_BLOCK_PERIPH,  /* live cross-machine peripheral sharing indicator */
    PANEL_BLOCK_UPDATE,  /* an update taking effect (update-state.h), while not idle */
};
/* The native program (session.h's catalog) and settings page a status block opens (native.c). */
int base_native_for_block(enum panel_block id, const char **program, const char **page);
/* Tablet mode, process 1's: TABLET_STATE has tablet="0"|"1" (the mode) and
 * capable="0"|"1" (the machine has a SW_TABLET_MODE switch or an
 * accelerometer, so the mode is offered), written by process 1 whenever
 * either changes. The mode follows a hardware SW_TABLET_MODE switch where
 * there is one; otherwise it is turned by hand. A program asks for a change
 * with the control message "tablet" "on"|"off"|"toggle", to process 1
 * directly or through the seat (the top bar). The policies are rc.conf's
 * auto_rotate and tablet_disable_input (off|tablet|on) and tablet_ignore_lid
 * (0|1); the devices built in are the machine profile's internal_input
 * (BUS:VENDOR:PRODUCT tokens, hexadecimal, e.g. usb:1234:abcd). */
#define TABLET_STATE "/run/locachy/tablet"
int base_tablet_state(const char *path, int *capable, int *on);
struct panel_hit {
    int x0, x1;
    enum panel_block id;
};

/* The keyboard (keys.c): every evdev device with letter keys, typing as the
 * layout's key table has it (keytable, from rc.conf's keymap; US without
 * it). A key is a character (Ctrl with a letter gives the control
 * character), or one of these. */
#define K_UP    0x100
#define K_DOWN  0x101
#define K_LEFT  0x102
#define K_RIGHT 0x103
#define K_PGUP  0x104
#define K_PGDN  0x105
#define K_BOL   0x106 /* Home */
#define K_EOL   0x107 /* End */
#define K_DEL   0x108 /* Delete */
#define K_CTRL_SPACE 0x109 /* IME toggle */
#define K_INS   0x10A /* Insert */
#define K_REPAINT 0x10B /* Redraw what is shown (the palette, the on-screen keyboard or tablet mode changed): no key, no resize. */
#define K_F1    0x120 /* K_F1 + (0..11) for F1..F12 */
#define K_CTRL_0     0x110 /* K_CTRL_0 + (0..9) for Ctrl+0..Ctrl+9 */
#define K_VOL_UP     0x1F0
#define K_VOL_DOWN   0x1F1
#define K_VOL_MUTE   0x1F2
#define K_MIC_MUTE   0x1F3
#define K_BRI_UP     0x1F4
#define K_BRI_DOWN   0x1F5
#define K_ACT_IME_CN    0x1F6 /* key_ime_cn: the input method in Chinese mode */
#define K_ACT_IME_RAW   0x1F7 /* key_ime_raw: direct input */
#define K_ACT_IME_WIDTH 0x1F8 /* key_ime_width: Chinese mode's punctuation, full or half width */
#define K_NAMED      0x1F9 /* while keys_name_any: a key that types nothing, bound to nothing */
#define K_TEXT       0x1FA /* a key typed text that is not one ASCII character (ä, €, a dead key's é): keys_text */
#define K_ACT_LOCK   0x1FB /* key_lock: process 1 locks the screen */
#define K_ACT_SEARCH 0x1EC /* key_search: global search (host framebuffer and Wayland) */
#define K_ACT_OSK    0x1E9 /* toggle on-screen keyboard */
#define K_ACT_CC     0x1EA /* toggle Control Center */
#define K_ACT_TABLET 0x1EB /* key_tablet: process 1 turns tablet mode on or off */
/* A button standing for a key of the table: a click comes without the
 * modifiers, so the button gives these and key_action reads them as the
 * keys' actions. */
#define K_ACT_COPY       0x1EE /* Ctrl+C: ACT_COPY */
#define K_ACT_SELECT_ALL 0x1EF /* Ctrl+A: ACT_SELECT_ALL */
#define K_ACT_HOME   0x1FE
/* Not a key: closing the window was asked for (its close button, or the
 * compositor's close binding). Only a window (LOCACHY_BACKEND=wayland) gets
 * it, and nothing else ends the program: leave as the program's own quit
 * does. A program that stays open on purpose (work in progress, unsaved
 * changes) calls key_close_kept() after reading it; otherwise another close
 * within 3 s of reading K_CLOSE ends the program at once (a program that
 * does not know K_CLOSE can still be closed). */
#define K_CLOSE      0x1FC
/* Not a key: the screen and the keyboard have just been given to this
 * program (first, and again each time process 1 gives them back after a
 * switch). The picture is shown again as it was; check what needs it. */
#define K_SHOWN 0x1FF
/* Process 1's socket for other root programs: power requests (power-dbus),
 * update scans, display holds, input at another computer (labwc-control). */
#define LOCACHY_POWER_SOCK "/run/locachy/power.sock"
/* This computer shown on another one. Keep the shared display and its programs
 * running, whatever has the screens (home, a direct program, the lock), and
 * start it if it is not. It is for as long as the returned connection stays
 * open; -1 with errno: not to be had (EPROTO: this process 1 has no holds,
 * until the update has replaced it). Lines go both ways, one per packet, no
 * newline. Process 1 writes `ready` once programs can connect to the display,
 * then `locked` or `unlocked` as it is, and again at each change. Its last one,
 * before it closes the connection, says why: `stopped` (the display ended or
 * cannot start). A holder that does not read is dropped once its socket is full.
 *
 * After `ready` the holder may write `view-screen W H SCALE_MILLI`, with two
 * descriptors (SCM_RIGHTS): a screen's memory (view-screen.h) and an eventfd.
 * It is one more screen until `view-screen off` or the end of the connection:
 * the session goes there, with this computer's keyboard and mouse, and nothing
 * is on it while locked. The shared display is then there alone; with ` extend`
 * at the end of the line it keeps this computer's own screens beside it, unless
 * they show another computer. The same line again gives it another size. Process 1
 * answers it, and says each change of what is in front there, with
 *   front host      home or a direct program: its picture is in the memory
 *   front desktop   the shared display: on an output the holder made there
 *   front gaming    that too, with a gaming session's window
 * or with `error view-screen: REASON`, and nothing has changed. */
int base_display_hold(void);
/* What the holder's uinput devices for the person at the other computer are
 * (UI_DEV_SETUP's id). They work in the view, with `front host`, wherever this
 * computer's own keyboard and mouse are; no compositor opens them, as the
 * holder has its protocols for what is in front there. */
#define BASE_VIEW_INPUT_ID { .bustype = 0x06 /* BUS_VIRTUAL */, .vendor = 0x4C43, .product = 0x5649, .version = 1 }

/* Generic Linux evdev gamepad navigation (base/gamepad.c, glibc and musl).
 * Matches standard BTN_SOUTH/BTN_GAMEPAD controllers (never keyboards), maps
 * D-pad / discrete hat / left stick + face/shoulder buttons into LOCachy keys
 * when gamepad_nav is enabled, and yields completely to exclusive seats. */
struct input_event;
struct gamepad_axis {
    int min, max, flat;
    int dir; /* -1, 0, +1 */
};
struct gamepad_state {
    int active;           /* 1 if fd is a matched gamepad */
    int hat_dpad;         /* 1 if ABS_HAT0X/Y is a discrete D-pad (max <= 2) */
    struct gamepad_axis ax, ay;
    int hold_key;         /* active repeating nav key (K_UP..K_RIGHT), 0 if none */
    long long next_ms;    /* monotonic ms deadline for next repeat, 0 if idle */
};
int gamepad_match_bits(const unsigned long *keys, const unsigned long *abs);
int gamepad_owns(const struct input_event *ev); /* axis or BTN_* button, not a KEY_* on the pad */
int gamepad_enabled(void);
void gamepad_reload(void);
int gamepad_present(void);
void gamepad_init_fd(struct gamepad_state *g, int fd);
void gamepad_reset(struct gamepad_state *g);
int gamepad_event(struct gamepad_state *g, const struct input_event *ev, long long now_ms);
int gamepad_tick(struct gamepad_state *g, long long now_ms);
int gamepad_next_ms(const struct gamepad_state *g, long long now_ms);

int keys_open(void);    /* the number of keyboards found */
int key_get(void);      /* wait for the next key */
int key_poll_timeout(int fd, int timeout_ms); /* with millisecond timeout */
void key_close_kept(void); /* after K_CLOSE: the program stays open on purpose */
/* Look up the action using the keyboard fd, or the system table for fd < 0. */
int keys_action_for(int fd, int ev_code, int mods);
/* rc.conf's shortcuts (key-action.c). A key_NAME value is keys separated by
 * blanks or commas; each is modifiers joined by '+' (Ctrl or Control, Alt,
 * Shift, Super, Meta or Win) and a key: one character, or a keysym name as
 * xkbcommon names it (Escape, F13, Henkan_Mode, XF86AudioMicMute; Esc,
 * Enter, Space and the older VolumeUp, VolumeDown, Mute, VolumeMute,
 * MicMute, BrightnessUp, BrightnessDown, Prog1 stand for theirs), or no key
 * at all: the modifiers alone (Ctrl+Alt+Super). keys_parse: one such key;
 * 0, or -1 with errno EINVAL (empty, a second key, an empty part). */
struct keys_spec {
    int mods;      /* KEYS_CTRL, KEYS_ALT, KEYS_SHIFT, KEYS_META */
    uint32_t ch;   /* the character (an ASCII letter in lower case; Space ' '); 0 for another named key */
    uint32_t sym;  /* its keysym: a character's (Latin-1, else 0x01000000 + code point), a name's as the
                    * system's key table has it (keys_table_sym, in a program with keys.c); else 0 */
    char name[64]; /* the keysym name ("Escape", "space"); "" for another character or modifiers alone */
};
int keys_parse(const char *key, struct keys_spec *out);
/* One such key in labwc's key= spelling (W-Escape, C-A-Super_L, C-U002E);
 * 0, or -1 as keys_parse. */
int keys_to_labwc(const char *key, char *out, size_t size);
/* rc.conf's key_ settings: each name, its value when rc.conf and the
 * machine profile set none (rc.conf is written with it: keys_default), and
 * the key keys.c gives for it (0: read elsewhere, as key_terminal by labwc
 * and key_ime_width_cn by ime.c and the bar). The list ends at a NULL key. */
#define KEYS_SETTINGS_MAX 24
struct keys_setting {
    const char *key, *value;
    int action;
};
extern const struct keys_setting keys_settings[KEYS_SETTINGS_MAX];
const char *keys_default(const char *rc_key); /* NULL for a name that is not one of them */
/* The system key table's keysym of a keysym name (keys.c); 0 for none. */
uint32_t keys_table_sym(const char *name);
void keys_reload(void); /* rc.conf's keys and the key table read again at the next key */
/* The key table at path instead of the system's (the installer's, for the
 * layout chosen); -1 when it has none (US). */
int keys_layout_load(const char *path);
/* The key table's layout: "console" (rc.conf's keymap), and the X names
 * "layout", "model", "variant", "options"; NULL when not given. */
const char *keys_layout_name(const char *field);
/* K_TEXT's text, UTF-8. */
const char *keys_text(void);
/* What key typed into a line of text, UTF-8: a printable ASCII character,
 * or K_TEXT's text; NULL for any other key. Valid until the next call. */
static inline const char *keys_typed(int key)
{
    static char one[2];
    if (key >= 0x20 && key < 0x7F) {
        one[0] = (char)key;
        return one;
    }
    return key == K_TEXT ? keys_text() : NULL;
}
/* The last key pressed and the modifiers held, as rc.conf names keys
 * (Ctrl+Alt+T): a letter, digit, Space, Enter or Tab, or a key that types
 * nothing by its keysym name (Henkan_Mode); -1 for others. */
int keys_last_name(char *out, size_t size);
/* While on, a key that types nothing and is bound to nothing (Hiragana_Katakana)
 * comes as K_NAMED, for keys_last_name, instead of not at all: settings
 * records keys with it. */
void keys_name_any(int on);
/* The modifiers held at the last key (for Ctrl+. and Shift+Space, which
 * come as '.' and ' '). */
#define KEYS_SHIFT 1
#define KEYS_CTRL  2
#define KEYS_ALT   4
#define KEYS_META  8
#define KEYS_ALTGR 16
#define KEYS_CAPS  32
#define KEYS_NUM   64 /* Num Lock locked: a raw key's modifiers, keytable's roles */
int keys_modifiers(void);
/* The keys of rc.conf's key_* that are the whole system's, not the program
 * on the screen's (key-action.c): K_ACT_HOME, K_ACT_LOCK, K_ACT_SEARCH, the
 * volume, microphone and brightness keys. A program changes nothing on
 * them. key_action_is_bound: those and the input method's (K_CTRL_SPACE,
 * K_ACT_IME_CN, K_ACT_IME_RAW, K_ACT_IME_WIDTH): every key a key_* gives. */
int key_action_is_system(int key);
int key_action_is_bound(int key);
/* A keysym (X11's, as xkbcommon and the key table give it) pressed with the
 * modifiers mods, as the key every transport gives (key-action.c): Escape
 * 27, Return and KP_Enter '\n', Tab and ISO_Left_Tab '\t', BackSpace '\b',
 * the arrows, Home, End, Prior, Next, Insert and Delete (the keypad's too)
 * as K_*, F1..F12 as K_F1 + n; with Ctrl alone a digit as K_CTRL_0 + n (the
 * digit row by its evdev code when code is not 0, as AZERTY types digits
 * with Shift); with Ctrl a letter or [ \ ] ^ _ as its control character
 * (Ctrl+[ is Esc's 27). 0 for any other key: its character is typed. */
int keys_sym_to_key(uint32_t sym, int code, int mods);
/* The modifier keysym sym is, as xkeyboard-config's pc symbols map them:
 * Shift_L/R KEYS_SHIFT, Control_L/R KEYS_CTRL, Alt_L/R and Meta_L/R
 * KEYS_ALT (all four on Mod1), Super_L/R and Hyper_L/R KEYS_META,
 * ISO_Level3_Shift, ISO_Level5_Shift and Mode_switch KEYS_ALTGR, Caps_Lock
 * and Shift_Lock KEYS_CAPS; 0 for any other key. keys_sym_is_modifier: sym
 * only modifies or locks (Shift_L..Hyper_R with Caps_Lock, the ISO level
 * shifts, latches and locks, Mode_switch, Num_Lock): never a key alone. */
int keys_sym_modifier(uint32_t sym);
int keys_sym_is_modifier(uint32_t sym);
/* What a key means, the same in every program (key-action.c; KEYS.md).
 * Programs react to the action and never test the raw key for these: Ctrl
 * with a letter comes as its control character (Ctrl+Q is 17, Ctrl+C is 3,
 * Ctrl+Shift+Z is 26 with KEYS_SHIFT) and Ctrl with a digit as K_CTRL_0 + n,
 * so a test for 'q', or for 'q' with KEYS_CTRL, never sees Ctrl+Q. A line of
 * text being typed takes its own editing keys (Delete, Backspace, Home, End,
 * the arrows, the letters) before asking. key_list_action is the same for a
 * list where nothing is being typed, with q also meaning Esc there. K_ACT_HOME
 * is process 1's: a program changes nothing on it, its questions stay. */
enum key_action {
    ACT_NONE,
    ACT_QUIT,             /* Ctrl+Q, the window's close (K_CLOSE), Alt+F4: quit, asking first when work would be lost */
    ACT_CANCEL,           /* Esc: the innermost menu, dialog, field, search, drag or selection; else back one level; nothing at the top */
    ACT_HELP,             /* F1 */
    ACT_BACK,             /* Alt+Left */
    ACT_FORWARD,          /* Alt+Right */
    ACT_UP,               /* Alt+Up: the parent folder or page */
    ACT_NEXT_FIELD,       /* Tab */
    ACT_PREV_FIELD,       /* Shift+Tab */
    ACT_COPY,             /* Ctrl+C, Ctrl+Insert, Ctrl+Shift+C */
    ACT_CUT,              /* Ctrl+X */
    ACT_PASTE,            /* Ctrl+V, Shift+Insert, Ctrl+Shift+V */
    ACT_UNDO,             /* Ctrl+Z */
    ACT_REDO,             /* Ctrl+Shift+Z */
    ACT_SELECT_ALL,       /* Ctrl+A */
    ACT_DESELECT,         /* Ctrl+Shift+A */
    ACT_FIND,             /* Ctrl+F: find in text, filter a list */
    ACT_FIND_IN_FILES,    /* Ctrl+Shift+F */
    ACT_FIND_NEXT,        /* F3 */
    ACT_FIND_PREV,        /* Shift+F3 */
    ACT_NEW,              /* Ctrl+N */
    ACT_NEW_FOLDER,       /* Ctrl+Shift+N */
    ACT_OPEN,             /* Ctrl+O */
    ACT_SAVE,             /* Ctrl+S */
    ACT_SAVE_AS,          /* Ctrl+Shift+S */
    ACT_NEW_TAB,          /* Ctrl+T */
    ACT_REOPEN_TAB,       /* Ctrl+Shift+T */
    ACT_CLOSE_TAB,        /* Ctrl+W */
    ACT_NEXT_TAB,         /* Ctrl+PgDn, Ctrl+Tab */
    ACT_PREV_TAB,         /* Ctrl+PgUp, Ctrl+Shift+Tab */
    ACT_RENAME,           /* F2 */
    ACT_DELETE,           /* Delete: the selection to the trash, or removed */
    ACT_DELETE_PERMANENT, /* Shift+Delete */
    ACT_PROPERTIES,       /* Alt+Enter */
    ACT_RELOAD,           /* F5 */
    ACT_HIDDEN,           /* Alt+. : hidden files shown or not */
    ACT_ZOOM_IN,          /* Ctrl++, Ctrl+= */
    ACT_ZOOM_OUT,         /* Ctrl+- */
    ACT_ZOOM_RESET,       /* Ctrl+0 */
    ACT_CONTEXT_MENU,     /* Shift+F10 */
};
int key_action(int key, int mods);
int key_list_action(int key, int mods);
/* Caps Lock and Num Lock on the keyboards' LEDs, written as libinput writes
 * them, by a process whose own keyboards they are: process 1, which holds
 * the one lock state for every program (the programs it lends keyboards to
 * cannot write; they take the locks with their keyboards, keys_set_locks)
 * and the installer, both with the console's keyboard off. From the first
 * call its keyboards are opened for writing. On: its locks (all off at the
 * start) shown on every keyboard at each change and on each keyboard found.
 * The LEDs are output only, never read back for the locks: an embedded
 * controller may drive a keyboard's LED itself and not report writes. */
void keys_leds(int on);
/* Each keyboard types with its own keymap when keyboards.conf names one for
 * it, else with the system's. A keyboard's name there, as sway names input
 * devices: vendor:product:name (decimal; the name's spaces as _); 0, or -1
 * when fd is not an input device. */
#define KEYS_ID_SIZE 300
int keys_device_id(int fd, char *out, size_t size);
/* Layout fields and printable evdev characters for the keyboard fd
 * (one of keys_fds; another: the system's layout). */
const char *keys_device_layout(int fd, const char *field);
int keys_device_char(int fd, int code, int shift);
/* The keyboards there are (devices with letters, each once): its name, its
 * keymap (its own, own, or the system's), whether its own keymap has no
 * table (it types as the system's meanwhile). */
struct keys_keyboard {
    char id[KEYS_ID_SIZE], name[128], keymap[64];
    int own, missing;
};
int keys_keyboards(struct keys_keyboard *out, int max);
/* List unique sorted console keymap names (up to max), without following
 * symlinks. NULL dir uses the installed kbd directory. Count or -1 on error. */
int keys_list_keymaps(const char *dir, char out[][48], int max);
/* Keyboard id's own keymap into keyboards.conf, or none (keymap NULL); 0, or
 * -1 with errno. The programs read it at keys_reload. */
int keys_set_keyboard(const char *id, const char *keymap);
/* Poll extra file descriptors while retaining keyboard and process-1 control
 * handling. Extra descriptors keep their events and receive revents. */
struct pollfd;
int key_poll_many(struct pollfd *extra, size_t count, int timeout_ms);

/* The pointer (pointer.c): mice, touchpads, the TrackPoint, touch screens
 * and pens through libinput, set up as on the shared display (rc.conf's
 * pointer_accel, tap to click, two-finger and TrackPoint scrolling). A
 * touch screen's tap is a click, holding it a right click, dragging scrolls
 * (wheel steps); pinches come as GESTURE_PINCH. Process 1 lends the devices
 * to the program on the screen; keys_open asks for them. Connected devices
 * update in place, without a screen activation or restarting the program.
 * key_get and key_poll* return K_POINTER for each event (motions merged),
 * described by pointer_last(). The screen draws the cursor where it is. */
#define K_POINTER 0x1FD
struct pointer_event {
    int x, y;      /* pixels of the picture */
    int col, row;  /* its cell; row -1: the top bar */
    int button;    /* BTN_LEFT, BTN_RIGHT or BTN_MIDDLE pressed or released; 0: a motion or scroll */
    int pressed;   /* 1 pressed, 0 released */
    int cancelled; /* lost pointer ownership: clear the grab, do not commit an action */
    int clicks;    /* a press: 1, 2 for a double click, 3 for a triple one */
    int wheel;     /* scroll steps, positive up */
    int hwheel;    /* positive right */
    int buttons;   /* held: 1 left, 2 right, 4 middle */
    int output;    /* extended output index; 0 for a mirrored canvas */
    int gesture;   /* GESTURE_PINCH, or an opted-in GESTURE_SCROLL boundary */
    double scale;  /* a pinch: the factor since its last event (above 1: apart, zoom in) */
    int scroll_source, scroll_phase, scroll_fingers;
    double scroll_dx, scroll_dy; /* opt-in, fractional pixels: right/down; wheel step = 15 pixels */
    double dx, dy; /* relative motion delta in logical points (mouse, touchpad, TrackPoint) */
};
enum { GESTURE_NONE, GESTURE_PINCH, GESTURE_SCROLL, GESTURE_RAW };
enum { SCROLL_NONE, SCROLL_WHEEL, SCROLL_FINGER, SCROLL_CONTINUOUS, SCROLL_TOUCH };
enum { SCROLL_PHASE_NONE, SCROLL_BEGIN, SCROLL_UPDATE, SCROLL_END, SCROLL_CANCEL };
/* Updates keep wheel/hwheel; touch scroll_fingers is exact, a touchpad's 0
 * (libinput does not report its count). Boundaries have GESTURE_SCROLL and
 * no wheel delta, only while opted in; returns the previous setting. Enable
 * before the gesture: an already running scroll has no replayed BEGIN. */
int pointer_scroll_events(int on);
const struct pointer_event *pointer_last(void);

/* Opt-in structured touch and tablet tool events for direct-input consumers
 * (extdisplay). pointer_raw_direct(mask) takes POINTER_RAW_TOUCH and/or
 * POINTER_RAW_TABLET (0: off, the default, and then every TUI path is exactly
 * as before). A flag on sends its device's events to pointer_raw_next() instead
 * of the TUI's translations of them (touch taps and holds, pen as pointer and
 * buttons), so nothing is reported twice. Returns the previous mask; turning a
 * flag off or on resets its TUI state, and discards its queued events (send a
 * cancel first). While any flag is on, pointer_next() also returns once with
 * last.gesture == GESTURE_RAW per raw event burst, so a key wait wakes for it.
 * POINTER_RAW_TOUCH_CANCEL with slot -1 ends every contact: libinput's
 * per-contact cancels carry their slot. POINTER_RAW_CANCEL ends every contact
 * and tool state (device removed, ownership lost, queue overflow on
 * transitions): the consumer releases what it sent. */
#define POINTER_RAW_TOUCH  1
#define POINTER_RAW_TABLET 2
enum pointer_raw_kind {
    POINTER_RAW_NONE,
    POINTER_RAW_TOUCH_DOWN,
    POINTER_RAW_TOUCH_MOVE,
    POINTER_RAW_TOUCH_UP,
    POINTER_RAW_TOUCH_CANCEL,
    POINTER_RAW_TOUCH_FRAME,
    POINTER_RAW_TABLET_PROXIMITY,
    POINTER_RAW_TABLET_AXIS,
    POINTER_RAW_TABLET_TIP,
    POINTER_RAW_TABLET_BUTTON,
    POINTER_RAW_CANCEL,
};
enum pointer_tablet_tool {
    POINTER_TOOL_OTHER,
    POINTER_TOOL_PEN,
    POINTER_TOOL_ERASER,
    POINTER_TOOL_BRUSH,
    POINTER_TOOL_PENCIL,
    POINTER_TOOL_AIRBRUSH,
    POINTER_TOOL_LENS,
    POINTER_TOOL_MOUSE,
};
#define POINTER_TABLET_CAP_PRESSURE  (1u << 0)
#define POINTER_TABLET_CAP_DISTANCE  (1u << 1)
#define POINTER_TABLET_CAP_TILT      (1u << 2)
#define POINTER_TABLET_CAP_ROTATION  (1u << 3)
#define POINTER_TABLET_CAP_SLIDER    (1u << 4)
#define POINTER_TABLET_CAP_SIZE      (1u << 5)
#define POINTER_TABLET_CAP_WHEEL     (1u << 6)
#define POINTER_TABLET_CAP_STYLUS    (1u << 7)
#define POINTER_TABLET_CAP_STYLUS2   (1u << 8)
#define POINTER_TABLET_CAP_STYLUS3   (1u << 9)
#define POINTER_TABLET_CAP_ERASER    (1u << 10)
struct pointer_raw_event {
    enum pointer_raw_kind kind;
    int32_t slot;          /* touch seat slot, or -1 for frame/cancel */
    double x, y;           /* sub-pixel coordinates in pixels of the picture */
    double xmm, ymm;       /* touch position in millimetres from device resolution */
    int area_x, area_y;    /* absolute target area in pixels when sampled */
    int area_w, area_h;
    enum pointer_tablet_tool tool;
    uint64_t serial;
    uint64_t tool_id;
    uint32_t caps;         /* POINTER_TABLET_CAP_* bits */
    int proximity_in;      /* 1 in, 0 out */
    int tip_down;          /* 1 down, 0 up */
    double pressure;       /* [0, 1] */
    double tilt_x, tilt_y; /* degrees */
    double distance;       /* [0, 1] */
    double rotation;       /* degrees */
    uint32_t button;       /* evdev button code (BTN_STYLUS, ...) */
    int button_state;      /* 1 pressed, 0 released */
    uint32_t buttons;      /* held tablet buttons mask (bit 0 tip, 1 stylus, 2 stylus2, 3 stylus3) */
};
int pointer_raw_direct(int on); /* returns previous setting; flushes raw queue */
int pointer_raw_next(struct pointer_raw_event *out);
int pointer_raw_pending(void);
/* The cursor's shape: an arrow, a text beam (where text is selected), none. */
enum { CURSOR_ARROW, CURSOR_TEXT, CURSOR_NONE };
void screen_cursor(int shape);

/* Clickable places (ui.c): a program adds them as it draws (cells), and
 * looks up which one a pointer event is on: its id, or -1. ui_button draws
 * [label] there as one and returns the column after it. ui_menu shows items
 * (up to a NULL) at (col, row) over the picture, chosen with the keys or the
 * pointer: the index, or -1 (Esc, a click elsewhere); then redraw. */
void ui_hits_clear(void);
void ui_hit(int col, int row, int ncols, int nrows, int id);
int ui_hit_at(int col, int row);
int ui_button(int col, int row, const char *label, int id);
int ui_button_colored(int col, int row, const char *label, int id, uint32_t fg, uint32_t bg);
/* Display cells of UTF-8 text (CJK: two), and s padded with spaces to cells:
 * for columns of text in any language (%-*s counts bytes). */
int ui_cells(const char *s);
const char *ui_pad(char *out, size_t size, const char *s, int cells);
/* s cut to cells (its end an ellipsis when cut, never half a wide character)
 * into out; with pad, spaces after it up to cells. */
void ui_fit(char *out, size_t size, const char *s, int cells, int pad);
/* The bytes of the longest start of s within cells and max_bytes, never half
 * a character and with no ellipsis (a %.*s precision): a clipped label, a
 * typed line's window, a label going on to its second line. */
size_t ui_cut(const char *s, int cells, size_t max_bytes);
/* UI_MENU_QUIT instead of an index: the window's close (K_CLOSE, kept at
 * once) or Ctrl+Q came while the menu was open; it is closed, and the program
 * quits as it does, asking first. Every negative value cancels the menu. */
#define UI_MENU_QUIT (-2)
int ui_menu(int col, int row, const char *const *items);
/* A prompt's line (struct ui_prompt's line_flags), beside UI_EDIT_NO_QUOTE. */
#define UI_LINE_HIDDEN     1u /* a password: Ctrl+C and Ctrl+X never copy it */
#define UI_LINE_SLASH_WORD 4u /* Ctrl+W also stops after a '/' (a path) */
enum ui_edit_flags {
    UI_EDIT_RANGE = 1u << 0, UI_EDIT_PASSWORD = 1u << 1, UI_EDIT_NO_COPY = 1u << 2,
    UI_EDIT_PASTE = 1u << 3, UI_EDIT_PRIMARY_PASTE = 1u << 4,
    UI_EDIT_NO_QUOTE = 1u << 5, UI_LINE_NO_QUOTE = UI_EDIT_NO_QUOTE,
    UI_EDIT_SHIFT_ENTER = 1u << 6, UI_EDIT_READLINE = 1u << 7, UI_EDIT_PATH_WORD = 1u << 8,
    UI_EDIT_IME = 1u << 9, UI_EDIT_PATH_BYTES = 1u << 10,
    UI_EDIT_SECRET_LINE = 1u << 11, /* atomic typing, Ctrl+A selects, raw Ctrl+U clears */
};
/* *scroll so that entry k of n shows in rows rows, with up to two title rows
 * just above it (heading(i, arg): entry i is one); clamped to 0..n-rows.
 * k < 0: only clamped. */
void ui_scroll_to_entry(int k, int n, int rows, int *scroll, int (*heading)(int, void *), void *arg);
/* F1's panel over the whole screen: the program's own keys, then the keys
 * every program has (key_action's table). lines ends with { NULL, NULL };
 * what is translated when shown (a static table marks it N_). Esc, F1 or q
 * closes it: ACT_NONE, then redraw. The window's close or Ctrl+Q there:
 * ACT_QUIT, for the program to quit as it does. */
struct ui_help_line {
    const char *keys, *what;
};
int ui_help(const char *title, const struct ui_help_line *lines);

int base_audio_key(int action_key, char *toast, size_t size);
int base_audio_get(int *pct, int *muted);
int base_audio_set(int pct, int unmute);
struct base_audio_sink {
    uint32_t id;
    char name[128];
    char label[128];
    int is_default;
    int pct;
    int muted;
};
int base_audio_sinks(struct base_audio_sink *out, int max);
int base_audio_set_default(const char *name);
/* The volume feedback sound on the default output (rc.conf volume_feedback;
 * base_audio_key and base_audio_set_default play it themselves). */
void base_audio_feedback(void);
void base_audio_set_persistent(int on);

struct base_bt_device {
    char path[128], name[64];
    int connected;
};
int base_bt_powered(void);
int base_bt_set_power(int on);
int base_bt_paired(struct base_bt_device *out, int max);
int base_bt_connect(const char *path, int connect);

/*
 * Calls (control.c). One program runs at a time; the others are frozen with
 * their memory pushed out to swap, and continue where they were when they
 * run again: nothing is restarted.
 *
 * base_call runs another program and waits for it to return, like a
 * function: process 1 takes the screen and keyboard from this program,
 * freezes it, starts argv[0] (a full path) on top of it, and
 * when that exits, thaws this program, gives them back and base_call
 * returns its exit status (-1 if it could not be asked, 127 if it would not
 * start). Super+Esc meanwhile goes to home with the whole stack frozen.
 */
int base_call(char *const argv[]);

/* For home: show the task argv (start it if it is not running) on one
 * screen and wait until home has the screen again; why says what happened:
 * "back NAME" (Super+Esc) or "ended NAME STATUS" (its last program
 * exited). A NULL screen uses the request's screen; otherwise it names
 * a connector. With home keeping other screens, the reply is "shown NAME".
 * NULL argv opens the shared desktop without passing a connector. */
void base_open_on(const char *screen, char *const argv[], char *why, size_t size);

/* For home: the tasks there are, one line each: "NAME: prog > prog ...",
 * NAME being the argv that opened it, joined with spaces. */
void base_tasks(char *buf, size_t size);

/* For home: ask process 1 to terminate and clean up the task argv. */
void base_kill(char *const argv[]);

/* Host container controls. Rows: name, state, RAM bytes, swap bytes, error,
 * separated by tabs. Actions are accepted asynchronously; poll for completion. */
void base_apps(char *buf, size_t size);
/* A row's state: base_app_state_valid and base_app_state_label (app-state.h). */
int base_app_action(const char *action, const char *name, char *why, size_t size);
/* Send a container verb, optionally with a target path or URL. */
int base_app_request(const char *verb, const char *name, const char *target, char *why, size_t size);

/* Containers: each is its configuration, CONTAINERS_CONF/NAME.conf, lines
 * NAME="VALUE" as in rc.conf: command (what it runs), network ("1": in
 * locachy-net), packages (its own, over the host's). Their state (overlay,
 * home) is under /var/lib/locachy/containers/NAME. */
#define CONTAINERS_CONF "/etc/locachy/containers"

/* Opening files and addresses (open.c): which container opens what. A
 * target is an absolute path or a URL; its type is a MIME type (named as
 * shared-mime-info names it: file(1)'s answer, made exact by the file's name
 * where that is a kind of it), inode/directory, or x-scheme-handler/SCHEME.
 * A program that opens a type opens its subtypes too (text/plain: C source). */
#define OPEN_RULES "/etc/locachy/open.conf"
#define OPEN_TYPE 128 /* types, with the NUL */
enum { OPEN_NO_RULE, OPEN_RULE_CONTAINER, OPEN_RULE_ASK };
int open_normalize(const char *target, char *out, size_t size); /* file:// URL -> path */
int open_type(const char *target, char *type, size_t size);     /* 0, or -1: cannot tell */
int open_shared(const char *path, char *why, size_t size);      /* 1: in a shared folder */
/* Also returns the canonical path in a PATH_MAX buffer (empty on resolution failure). */
int open_shared_resolve(const char *path, char *real, char *why, size_t size);
int open_host(const char *name);                                 /* 1: a host program (host="1") */
int open_vm(const char *name);                                   /* 1: a managed VM app (vm="1") */
void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize);
int open_candidates(const char *type, char names[][OPEN_NAME], int max);
int open_containers(char names[][OPEN_NAME], int max);
/* The app ids of container name's windows: its .desktop files' names and
 * StartupWMClass values, as desktop shells match windows to programs, and
 * its command's base name (a toolkit's app id when the program sets none).
 * A window none of these names (a dialog of another program, as a portal's
 * file chooser) is its parent window's (wlr-foreign-toplevel's parent). */
#define OPEN_WINDOW_ID 128
int open_window_ids(const char *name, char ids[][OPEN_WINDOW_ID], int max);
/* Does window (app_id, title) belong to container or VM app name? Every
 * QEMU window has a "qemu" app id (open_window_qemu), so a vm="1" app's is
 * named by the -name its launcher gives QEMU, in the title: "QEMU (TAG)"
 * (GTK, anything after it) or "QEMU (TAG-N)" (SDL), TAG "locachy-vm[NAME]",
 * "locachy-compute[VMNAME]" or "locachy-winmaint". A QEMU window with such a
 * title is that VM's alone: no app id claims it.
 * Other windows are matched by app id (open_window_ids), a VM's only if it
 * has a command. */
int open_window_matches(const char *name, const char *app_id, const char *title);
int open_window_qemu(const char *app_id);                          /* 1: QEMU's app id */
void open_label(const char *name, const char *type, char *label, size_t size);
int open_rule(const char *type, char *name, size_t size);       /* OPEN_NO_RULE...; name if CONTAINER */
int open_set_rule(const char *type, const char *value);         /* a container, "ask", or NULL */
int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max); /* all, in file order */
/* The framebuffer programs (home's, rc.conf program_NAME) open types too:
 * as rule values and candidates they are "program:NAME", their types the
 * MimeType of OPEN_PROGRAM_DESKTOP/NAME.desktop. They see the user's files
 * as the user does, not only the shared folders. */
#define OPEN_PROGRAM "program:"
#define OPEN_PROGRAM_DESKTOP "/usr/local/share/applications/locachy"
/* The command of program name ("program:NAME") with target after it, split
 * in spec into argv (at most max entries with its NULL): the number of
 * words, or 0 if name is not one. */
int open_program(const char *name, const char *target, char *spec, size_t size, char *argv[], int max);
/* Home opens target as its file manager does (the rule for its type, or the
 * user's choice), or with program with, coming to the front for it: for a
 * program on the screen (view's links), which this asks process 1 for home,
 * and locachy-bar (with a program a container's target is for). 0, or -1. */
#define OPEN_REQUEST "/run/locachy/open-request"
#define OPEN_REQUEST_MAX 64
#define OPEN_REQUEST_BYTES (OPEN_NAME + PATH_MAX + 4)
int open_in_home(const char *with, const char *target);
/* OPEN_REQUEST is an owner-only spool. A request is a unique req-* file,
 * published whole without replacement; consumers claim by rename. */
int open_request_publish(const char *with, const char *target);

/* Ask process 1 to reboot or power off (control-io.c). Without a way to reach it (a window) they return. */
void base_reboot(void);
void base_poweroff(void);
/* Whether base_reboot / base_poweroff can reach process 1 or a terminal session. */
int base_power_ready(void);

/* A listening Unix socket at path (control-io.c): the old one removed, type
 * (SOCK_STREAM, SOCK_SEQPACKET) close-on-exec, mode, backlog 16. The fd, or -1
 * with errno (ENAMETOOLONG for a path longer than sun_path; never cut). */
int base_unix_listen(const char *path, int type, mode_t mode);

#endif
