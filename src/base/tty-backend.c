/*
 * Terminal transport for LOCachy programs (SSH / PTY).
 *
 * When a program runs interactively on a PTY with no process-1 control socket
 * (e.g. over SSH while extdisplay owns the local DRM display), this backend
 * probes the remote terminal in-band (working cleanly even through sudo) and
 * chooses the highest-fidelity transport supported:
 *
 *   1. Kitty Graphics Protocol (Ghostty, Kitty, WezTerm, Konsole):
 *      Reuses screen.c's exact XRGB8888 software framebuffer (shadow +
 *      present_diff) via dirty horizontal cell-row strips with ping-pong image
 *      IDs, zlib compression (when built with CONFIG_ZLIB), and Synchronized
 *      Output (DEC 2026). Retina/HiDPI scale is inferred from ws_ypixel/ws_row.
 *   2. Sixel Graphics (iTerm2, foot, Windows Terminal, xterm):
 *      Also reuses screen.c's exact XRGB8888 software framebuffer via adaptive
 *      palette (exact up to 256 colors, 6x6x6 cube + greyscale fallback) and
 *      RLE sixel bands wrapped in DEC 2026.
 *   3. ANSI Cell Fallback (macOS Terminal.app, tmux without passthrough, plain
 *      SSH):
 *      Diff-rendered UTF-8 cell grid (wide characters by base_unicode_is_wide,
 *      the Unicode East Asian Width table in font.c) with 24-bit TrueColor
 *      (COLORTERM, or the DECRQSS SGR probe) or nearest xterm-256 SGR colors.
 *
 * Keyboard decoding handles Kitty keyboard protocol (CSI u), xterm CSI/SS3,
 * modifyOtherKeys, UTF-8, Esc disambiguation (40 ms), Ctrl/Alt/Shift modifiers,
 * and SGR pixel (1016) / cell (1006) mouse events fed into pointer_window_*.
 */
#if defined(CONFIG_TTY) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "include/tty-backend.h"

#ifdef CONFIG_TTY
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef CONFIG_ZLIB
#include <zlib.h>
#endif

#include "file-io.h"
#include "internal.h"
#include "wayland-backend.h"

#define MAX_STRIP_ROWS 512
#define KEY_QUEUE_CAP  128
#define IN_BUF_CAP     8192
#define ESC_TIMEOUT_MS 40
#define PROBE_TIMEOUT_MS 150

struct tty_key_ev {
    int key;
    int mods;
    char text[64];
};

struct tty_cell {
    char utf8[4];
    uint8_t len, wide, cont, reserved;
    uint32_t fg, bg;
};

/* All cell constructors zero unused bytes; the renderer compares whole cells. */
_Static_assert(sizeof(struct tty_cell) == 16, "tty cell must have no padding for bytewise diff");

static const struct tty_cell blank_cell = { .utf8 = " ", .len = 1 };

struct out_buf {
    char *data;
    size_t len;
    size_t cap;
};

static struct {
    int forbid_auto;
    int active;            /* TTY_MODE_* */
    int in_fd;
    int out_fd;
    int custom_fds;        /* 1 when tty_backend_use_fds() is active */
    int custom_cols, custom_rows, custom_xpx, custom_ypx, custom_mode;

    struct termios orig_tio;
    int have_orig_tio;
    int atexit_done;

    /* Negotiated capabilities */
    int have_kitty_kbd;
    const char *truecolor_by; /* "COLORTERM", "DECRQSS", or NULL */

    /* Terminal geometry */
    int term_cols, term_rows;
    int px_w, px_h;
    int cell_w_px, cell_h_px;
    int canvas_w, canvas_h;
    double scale;

    /* Resize callbacks registered by screen.c */
    int (*on_pixel_resize)(int w, int h, double scale);
    int (*on_cell_resize)(int cols, int rows);

    /* Kitty strip ping-pong state */
    uint8_t kitty_image[MAX_STRIP_ROWS + 1]; /* 0: unsent, 1/2: sent IDs; last slot is the whole canvas */

    /* Cell fallback double-buffer */
    struct tty_cell *cur_cells;
    struct tty_cell *prev_cells;
    int cell_cols, cell_rows;
    int cell_full_repaint;

    /* Reusable scratch buffers */
    struct out_buf out;
    uint8_t *rgb_buf;
    size_t rgb_cap;
    uint8_t *z_buf;
    size_t z_cap;
    uint8_t *idx_buf;
    size_t idx_cap;

    /* Input buffer & decoded key queue */
    uint8_t in_buf[IN_BUF_CAP];
    size_t in_len;
    int64_t esc_since_ms;
    struct tty_key_ev kq[KEY_QUEUE_CAP];
    int kq_head, kq_len;
    struct tty_key_ev last_key;
    int shown;
    int eof;
    int mouse_ev;          /* 1 if SGR mouse decoded an event during parse_input */
} T = { .in_fd = -1, .out_fd = -1 };

/* Async-signal-safe teardown state */
static volatile sig_atomic_t sig_active;
static volatile sig_atomic_t sig_in_fd = -1;
static volatile sig_atomic_t sig_out_fd = -1;
static volatile sig_atomic_t sig_kitty_gfx;
static volatile sig_atomic_t sig_kitty_kbd;
static volatile sig_atomic_t sig_alt_screen;
static volatile sig_atomic_t sig_have_tio;
static struct termios sig_orig_tio;
static int winch_pipe[2] = { -1, -1 };
static pid_t sig_owner_pid; /* the process that installed the handlers; children must not touch the terminal */

static void on_winch(int sig)
{
    (void)sig;
    int saved = errno;
    if (winch_pipe[1] >= 0) {
        char b = 'W';
        ssize_t r = write(winch_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved;
}

static const char tty_clear_images[] = "\x1b_Ga=d,d=A,q=2\x1b\\";
static const char tty_pop_keyboard[] = "\x1b[<u";
static const char tty_leave_screen[] = "\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[?1016l"
                                       "\x1b[0m\x1b[?25h\x1b[?1049l";

static void on_fatal_signal(int sig)
{
    if (sig_active && getpid() == sig_owner_pid) {
        sig_active = 0;
        int ofd = (int)sig_out_fd;
        if (ofd >= 0 && sig_alt_screen) {
            if (sig_kitty_gfx) (void)write(ofd, tty_clear_images, sizeof tty_clear_images - 1);
            if (sig_kitty_kbd) (void)write(ofd, tty_pop_keyboard, sizeof tty_pop_keyboard - 1);
            (void)write(ofd, tty_leave_screen, sizeof tty_leave_screen - 1);
        }
        if (sig_have_tio && sig_in_fd >= 0) {
            tcsetattr((int)sig_in_fd, TCSANOW, &sig_orig_tio);
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void *buf_grow(void *ptr, size_t *cap, size_t need, size_t max_cap)
{
    if (need <= *cap) return ptr;
    size_t ncap = need;
    if (max_cap) {
        ncap = *cap ? *cap * 2 : 16384;
        while (ncap < need) {
            if (ncap > max_cap) return NULL;
            ncap *= 2;
        }
    }
    void *p = realloc(ptr, ncap);
    if (!p) return NULL;
    *cap = ncap;
    return p;
}

static char *out_reserve(size_t len)
{
    char *p = buf_grow(T.out.data, &T.out.cap, T.out.len + len, 64u * 1024 * 1024);
    if (!p) return NULL;
    T.out.data = p;
    return p + T.out.len;
}

static void out_append(const void *data, size_t len)
{
    if (len == 0) return;
    char *dst = out_reserve(len);
    if (!dst) return;
    memcpy(dst, data, len);
    T.out.len += len;
}

static void out_puts(const char *s)
{
    out_append(s, strlen(s));
}

static void out_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out_printf(const char *fmt, ...)
{
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) out_append(tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void out_flush(void)
{
    if (T.out.len == 0 || T.out_fd < 0) return;
    const uint8_t *p = (const uint8_t *)T.out.data;
    size_t off = 0;
    while (off < T.out.len) {
        ssize_t n = write(T.out_fd, p + off, T.out.len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pf = { .fd = T.out_fd, .events = POLLOUT };
            if (poll(&pf, 1, 200) <= 0) break;
        } else break;
    }
    T.out.len = 0;
}

static void out_base64_chunk(const uint8_t *src, size_t len)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (len == 0) return;
    size_t enc_len = ((len + 2) / 3) * 4;
    char *dst = out_reserve(enc_len);
    if (!dst) return;
    for (size_t i = 0; i < len; i += 3) {
        size_t rem = len - i;
        uint32_t a = src[i], b = rem > 1 ? src[i + 1] : 0u, c = rem > 2 ? src[i + 2] : 0u;
        *dst++ = tbl[a >> 2];
        *dst++ = tbl[((a & 3) << 4) | (b >> 4)];
        *dst++ = rem > 1 ? tbl[((b & 15) << 2) | (c >> 6)] : '=';
        *dst++ = rem > 2 ? tbl[c & 63] : '=';
    }
    T.out.len += enc_len;
}

/* --- Backend selection --- */

int tty_backend_explicit(void)
{
    const char *mode = getenv("LOCACHY_BACKEND");
    return mode && strcmp(mode, "tty") == 0;
}

void tty_backend_forbid_auto(void) { T.forbid_auto = 1; }

int tty_backend_wanted(void)
{
    const char *mode = getenv("LOCACHY_BACKEND");
    if (mode && *mode) return strcmp(mode, "tty") == 0;
    if (T.forbid_auto || control_fd() >= 0) return 0;
    if (T.custom_fds) return 1;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return 0;
    const char *ssh_tty = getenv("SSH_TTY"), *ssh_conn = getenv("SSH_CONNECTION");
    if ((ssh_tty && *ssh_tty) || (ssh_conn && *ssh_conn)) return 1;
    char name[128] = "";
    return ttyname_r(STDIN_FILENO, name, sizeof name) == 0 && strncmp(name, "/dev/pts/", 9) == 0;
}

int tty_backend_active(void) { return T.active; }
int tty_backend_pixel_mode(void) { return T.active == TTY_MODE_PIXEL_KITTY || T.active == TTY_MODE_PIXEL_SIXEL; }
int tty_backend_cell_mode(void) { return T.active == TTY_MODE_CELL; }

void tty_backend_use_fds(int in_fd, int out_fd, int cols, int rows,
                         int xpixel, int ypixel, int force_mode)
{
    T.custom_fds = 1; T.in_fd = in_fd; T.out_fd = out_fd;
    T.custom_cols = cols > 0 ? cols : 80; T.custom_rows = rows > 0 ? rows : 24;
    T.custom_xpx = xpixel > 0 ? xpixel : 0; T.custom_ypx = ypixel > 0 ? ypixel : 0;
    T.custom_mode = force_mode;
}

void tty_backend_reset_fds(void) { T.custom_fds = T.custom_mode = 0; T.in_fd = T.out_fd = -1; }

/* --- Terminal mode & geometry --- */

static void query_winsize(void)
{
    if (T.custom_fds) {
        T.term_cols = T.custom_cols; T.term_rows = T.custom_rows;
        T.px_w = T.custom_xpx; T.px_h = T.custom_ypx;
        return;
    }
    struct winsize ws = { 0 };
    if (ioctl(T.out_fd, TIOCGWINSZ, &ws) < 0) ioctl(T.in_fd, TIOCGWINSZ, &ws);
    T.term_cols = ws.ws_col > 0 ? ws.ws_col : 80;
    T.term_rows = ws.ws_row > 0 ? ws.ws_row : 24;
    if (ws.ws_xpixel > 0 && ws.ws_ypixel > 0) { T.px_w = ws.ws_xpixel; T.px_h = ws.ws_ypixel; }
}

static void set_termios_mode(int raw_mode)
{
    if (T.custom_fds || T.in_fd < 0) return;
    if (raw_mode) {
        if (!T.have_orig_tio && tcgetattr(T.in_fd, &T.orig_tio) == 0) {
            T.have_orig_tio = 1; sig_orig_tio = T.orig_tio; sig_have_tio = 1;
        }
        if (!T.have_orig_tio) return;
        struct termios raw = T.orig_tio;
        raw.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
        raw.c_oflag &= (tcflag_t)~OPOST;
        raw.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        raw.c_cflag = (raw.c_cflag & (tcflag_t)~(CSIZE | PARENB)) | CS8;
        raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0;
        tcsetattr(T.in_fd, TCSANOW, &raw);
    } else if (T.have_orig_tio) {
        tcsetattr(T.in_fd, TCSANOW, &T.orig_tio);
    }
}

/* Scan after the two-byte introducer. span includes the terminator; zero means
 * incomplete. len excludes it and is also the index of the final byte. */
struct tty_escape {
    size_t len, span;
};

static struct tty_escape scan_escape(uint8_t kind, const uint8_t *body, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t b = body[i];
        if (kind == '[') {
            if (b >= 0x40 && b <= 0x7e) return (struct tty_escape){ i, i + 1 };
        } else if (kind == 'O' || (kind == ']' && b == '\a')) {
            return (struct tty_escape){ i, i + 1 };
        } else if (b == 0x1b && i + 1 < len && body[i + 1] == '\\') {
            return (struct tty_escape){ i, i + 2 };
        }
    }
    return (struct tty_escape){ 0 };
}

static int update_pixel_size(const char *params)
{
    int kind, h, w;
    if (sscanf(params, "%d;%d;%d", &kind, &h, &w) != 3 || kind != 4 || h <= 0 || w <= 0 ||
        (h == T.px_h && w == T.px_w)) return 0;
    T.px_h = h; T.px_w = w;
    return 1;
}

/* Single round-trip in-band capability probe (terminated by DA1 "\x1b[c").
 * Works across SSH and sudo without relying on TERM_PROGRAM. */
static int probe_capabilities(int want_mode)
{
    int pixel_mode = TTY_MODE_NONE;
    T.have_kitty_kbd = 0;
    if (want_mode != TTY_MODE_CELL) {
        /* Kitty graphics support probe (i=31) */
        out_puts("\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\");
        if (T.px_w <= 0 || T.px_h <= 0) out_puts("\x1b[14t"); /* reply: CSI 4 ; height ; width t */
    }
    if (!T.truecolor_by) out_puts("\x1b[0m\x1b[48;2;1;2;3m\x1bP$qm\x1b\\\x1b[0m"); /* DECRQSS SGR */
    out_puts("\x1b[?u\x1b[c"); /* Kitty keyboard protocol query + DA1 sentinel */
    out_flush();

    uint8_t buf[1024];
    size_t len = 0;
    int got_da1 = 0;
    struct base_deadline dl = { .clock = CLOCK_MONOTONIC, .at_ms = base_monotonic_ms() + PROBE_TIMEOUT_MS };
    while (!got_da1 && len < sizeof buf - 1) {
        int left = base_deadline_left_ms(&dl);
        if (left <= 0) break;
        struct pollfd pf = { .fd = T.in_fd, .events = POLLIN };
        int r = poll(&pf, 1, left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0 || !(pf.revents & POLLIN)) break;
        ssize_t n = read(T.in_fd, buf + len, sizeof buf - 1 - len);
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        for (size_t i = 0; i + 3 < len; i++) {
            if (buf[i] == 0x1b && buf[i + 1] == '[' && buf[i + 2] == '?') {
                const uint8_t *body = buf + i + 2;
                struct tty_escape seq = scan_escape('[', body, len - i - 2);
                if (seq.span && body[seq.len] == 'c') got_da1 = 1;
            }
        }
    }

    /* Consume recognized probe replies; keep any user typeahead bytes in T.in_buf. */
    static const char *const tc_forms[] = { "48:2:1:2:3", "48:2::1:2:3", "48:2:1:1:2:3", "48;2;1;2;3" };
    for (size_t i = 0; i < len; ) {
        uint8_t kind = buf[i] == 0x1b && i + 1 < len ? buf[i + 1] : 0;
        if (kind == '[' || kind == '_' || kind == 'P') {
            const char *body = (const char *)(buf + i + 2);
            struct tty_escape seq = scan_escape(kind, buf + i + 2, len - i - 2);
            if (seq.span) {
                char fin = body[seq.len];
                if (kind == '_') {
                    if (seq.len >= 6 && strncmp(body, "Gi=31;", 6) == 0 && strstr(body, "OK") != NULL)
                        pixel_mode = TTY_MODE_PIXEL_KITTY;
                } else if (kind == 'P') {
                    /* DECRQSS SGR reply for background RGB 1;2;3 (as Neovim probes it). */
                    if (seq.len >= 4 && memcmp(body, "1$r", 3) == 0 && body[seq.len - 1] == 'm') {
                        const char *s = body + 3;
                        size_t slen = seq.len - 4;
                        if (slen >= 2 && memcmp(s, "0;", 2) == 0) { s += 2; slen -= 2; }
                        for (size_t k = 0; k < sizeof tc_forms / sizeof *tc_forms; k++) {
                            if (slen == strlen(tc_forms[k]) && memcmp(s, tc_forms[k], slen) == 0) {
                                T.truecolor_by = "DECRQSS";
                                break;
                            }
                        }
                    }
                } else if (body[0] == '?' && fin == 'u') {
                    T.have_kitty_kbd = 1;
                } else if (body[0] == '?' && fin == 'c') {
                    /* DA1 attribute 4 means Sixel graphics. */
                    for (size_t k = 1; k < seq.len; ) {
                        if (!isdigit((unsigned char)body[k])) { k++; continue; }
                        int val = 0;
                        do { val = val * 10 + (body[k++] - '0'); }
                        while (k < seq.len && isdigit((unsigned char)body[k]));
                        if (val == 4) {
                            if (pixel_mode != TTY_MODE_PIXEL_KITTY) pixel_mode = TTY_MODE_PIXEL_SIXEL;
                            break;
                        }
                    }
                } else if (fin == 't') {
                    update_pixel_size(body);
                } else {
                    goto typeahead;
                }
                i += 2 + seq.span;
                continue;
            }
        }
    typeahead:
        if (T.in_len < IN_BUF_CAP) T.in_buf[T.in_len++] = buf[i];
        i++;
    }
    return pixel_mode;
}

static int apply_geometry(void)
{
    if (tty_backend_pixel_mode()) {
        int w = T.px_w, h = T.px_h;
        if (w < 320 || h < 200) return -1;
        w = base_clamp(w, 320, 8192);
        h = base_clamp(h, 200, 8192);
        int rows = T.term_rows > 0 ? T.term_rows : 24, cols = T.term_cols > 0 ? T.term_cols : 80;
        int ch = h / rows, cw = w / cols;
        if (ch >= 8 && cw >= 4 && rows <= MAX_STRIP_ROWS) {
            T.cell_h_px = ch; T.cell_w_px = cw;
            h = rows * ch; /* exact alignment with terminal rows */
        } else {
            T.cell_h_px = T.cell_w_px = 0;
        }
        double raw_scale = T.cell_h_px > 0 ? (double)T.cell_h_px / (double)TEXT_H : 1.0;
        double s = floor(raw_scale * 4.0 + 0.5) / 4.0;
        T.scale = s < 1.0 ? 1.0 : s > 3.0 ? 3.0 : s;
        T.canvas_w = w; T.canvas_h = h;
        memset(T.kitty_image, 0, sizeof T.kitty_image);
        if (T.active == TTY_MODE_PIXEL_KITTY) out_puts(tty_clear_images);
        out_puts("\x1b[2J\x1b[H");
        out_flush();
        if (T.on_pixel_resize && T.on_pixel_resize(w, h, T.scale) < 0) return -1;
    } else {
        int cols = base_clamp(T.term_cols > 1 ? T.term_cols : 80, 2, 512);
        int rows = base_clamp(T.term_rows > 1 ? T.term_rows : 24, 2, 256);
        size_t n = (size_t)cols * (size_t)rows;
        struct tty_cell *ncur = calloc(n, sizeof *ncur), *nprev = calloc(n, sizeof *nprev);
        if (!ncur || !nprev) { free(ncur); free(nprev); return -1; }
        struct tty_cell blank = blank_cell;
        blank.fg = 0xD0D0D0u; blank.bg = 0x101820u;
        for (size_t i = 0; i < n; i++) ncur[i] = blank;
        free(T.cur_cells); free(T.prev_cells);
        T.cur_cells = ncur; T.prev_cells = nprev;
        T.cell_cols = cols; T.cell_rows = rows;
        T.cell_full_repaint = 1;
        if (T.on_cell_resize && T.on_cell_resize(cols, rows) < 0) return -1;
    }
    T.shown = 1;
    return 0;
}

static void emit_terminal_mode(int enter)
{
    if (enter) {
        /* Alternate screen, hide cursor, reset SGR, clear; SGR pixels (1016) or cells (1006). */
        out_puts("\x1b[?1049h\x1b[?25l\x1b[0m\x1b[2J\x1b[H\x1b[?1000h\x1b[?1002h");
        out_puts(tty_backend_pixel_mode() ? "\x1b[?1016h" : "\x1b[?1006h");
        if (T.have_kitty_kbd) out_puts("\x1b[>1u"); /* disambiguate escape codes */
    } else {
        if (T.active == TTY_MODE_PIXEL_KITTY) out_puts(tty_clear_images);
        if (T.have_kitty_kbd) out_puts(tty_pop_keyboard);
        out_puts(tty_leave_screen);
    }
    out_flush();
}

static const int tty_signals[] = { SIGTERM, SIGHUP, SIGQUIT, SIGINT };

int tty_backend_open(int (*resize)(int width, int height, double scale),
                     int (*cell_resize)(int cols, int rows))
{
    if (T.active) return 0;
    if (!T.custom_fds) {
        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
            say("tty: stdin/stdout is not a terminal");
            return -1;
        }
        T.in_fd = STDIN_FILENO;
        T.out_fd = STDOUT_FILENO;
    }
    T.on_pixel_resize = resize; T.on_cell_resize = cell_resize;
    T.in_len = 0; T.kq_head = T.kq_len = T.eof = T.mouse_ev = 0; T.esc_since_ms = 0;
    T.last_key = (struct tty_key_ev){0};
    const char *ct = getenv("COLORTERM");
    T.truecolor_by = ct && (strstr(ct, "truecolor") || strstr(ct, "24bit")) ? "COLORTERM" : NULL;

    /* Teardown is armed before the terminal changes: the probe below waits for replies. */
    if (!T.custom_fds) {
        sig_owner_pid = getpid(); sig_in_fd = T.in_fd; sig_out_fd = T.out_fd;
        sig_kitty_gfx = sig_kitty_kbd = sig_alt_screen = 0;
        sig_active = 1;
        struct sigaction sa = { .sa_handler = on_fatal_signal };
        for (size_t i = 0; i < sizeof tty_signals / sizeof *tty_signals; i++)
            sigaction(tty_signals[i], &sa, NULL);
        if (!T.atexit_done) { atexit(tty_backend_close); T.atexit_done = 1; }
    }

    set_termios_mode(1);
    query_winsize();

    static const struct { int mode; const char *name, *label; } modes[] = {
        { TTY_MODE_PIXEL_KITTY, "kitty", "kitty-fb" },
        { TTY_MODE_PIXEL_SIXEL, "sixel", "sixel-fb" },
        { TTY_MODE_CELL, "cell", "ansi-cell" },
    };
    int want = T.custom_fds ? T.custom_mode : TTY_MODE_NONE;
    int detected = TTY_MODE_NONE;
    if (want) {
        T.have_kitty_kbd = 0;
    } else {
        const char *m = getenv("LOCACHY_TTY_MODE");
        for (size_t i = 0; m && i < sizeof modes / sizeof *modes; i++)
            if (!strcmp(m, modes[i].name)) { want = modes[i].mode; break; }
        detected = probe_capabilities(want);
    }

    int can_pixel = T.px_w >= 320 && T.px_h >= 200;
    int forced_pixel = want == TTY_MODE_PIXEL_KITTY || want == TTY_MODE_PIXEL_SIXEL;
    T.active = TTY_MODE_CELL;
    if (can_pixel && want != TTY_MODE_CELL) {
        if (forced_pixel || detected) T.active = forced_pixel ? want : detected;
    } else if (forced_pixel) {
        say("tty: LOCACHY_TTY_MODE=%s requested but terminal reported no pixel size; falling back to cell mode",
            want == TTY_MODE_PIXEL_KITTY ? modes[0].name : modes[1].name);
    }

    if (!T.custom_fds) {
        if (winch_pipe[0] < 0 && pipe2(winch_pipe, O_NONBLOCK | O_CLOEXEC) < 0)
            winch_pipe[0] = winch_pipe[1] = -1;
        sig_kitty_gfx = (T.active == TTY_MODE_PIXEL_KITTY);
        sig_kitty_kbd = T.have_kitty_kbd;
        sig_alt_screen = 1;
        struct sigaction sa = { .sa_handler = on_winch, .sa_flags = SA_RESTART };
        sigaction(SIGWINCH, &sa, NULL);
    }

    emit_terminal_mode(1);

    int rc = apply_geometry();
    if (rc < 0 && tty_backend_pixel_mode()) {
        /* Pixel resize failed (e.g. missing font): fall back cleanly to cell mode */
        say("tty: pixel canvas setup failed; falling back to cell mode");
        T.active = TTY_MODE_CELL; sig_kitty_gfx = 0;
        out_puts("\x1b[?1016l\x1b[?1006h");
        out_flush();
        rc = apply_geometry();
    }
    if (rc < 0) { tty_backend_close(); return -1; }

    const char *mname = T.active == TTY_MODE_PIXEL_KITTY ? modes[0].label :
                        T.active == TTY_MODE_PIXEL_SIXEL ? modes[1].label : modes[2].label;
    say("tty: mode=%s (%dx%d cells, %dx%d px, scale %.2f, kitty-kbd=%d, truecolor=%d by %s)",
        mname, T.term_cols, T.term_rows, T.canvas_w, T.canvas_h, T.scale,
        T.have_kitty_kbd, T.truecolor_by != NULL, T.truecolor_by ? T.truecolor_by : "none");
    return 0;
}

void tty_backend_close(void)
{
    if (!T.active) return;
    /* A forked child that ends without exec (auth.c) must leave its parent's terminal alone. */
    if (sig_owner_pid && getpid() != sig_owner_pid) return;
    sig_active = 0;
    emit_terminal_mode(0);
    set_termios_mode(0);

    if (!T.custom_fds) {
        signal(SIGWINCH, SIG_DFL);
        for (size_t i = 0; i < sizeof tty_signals / sizeof *tty_signals; i++)
            signal(tty_signals[i], SIG_DFL);
        for (int i = 0; i < 2; i++) if (winch_pipe[i] >= 0) { close(winch_pipe[i]); winch_pipe[i] = -1; }
    }

    free(T.cur_cells); free(T.prev_cells); free(T.out.data);
    free(T.rgb_buf); free(T.z_buf); free(T.idx_buf);
    T.cur_cells = T.prev_cells = NULL;
    T.out = (struct out_buf){ 0 };
    T.rgb_buf = T.z_buf = T.idx_buf = NULL;
    T.rgb_cap = T.z_cap = T.idx_cap = 0;
    T.active = TTY_MODE_NONE; T.have_orig_tio = 0;
    T.canvas_w = T.canvas_h = T.px_w = T.px_h = T.cell_w_px = T.cell_h_px = 0;
    T.scale = 1.0;
    sig_have_tio = sig_alt_screen = 0; sig_owner_pid = 0;
}

/* --- Pixel Framebuffer Flush: Kitty Graphics Protocol --- */

static void kitty_send_image(const uint32_t *pixels, int w, int h, uint32_t img_id, uint32_t old_id)
{
    size_t npix = (size_t)w * (size_t)h, rgb_len = npix * 3;
    uint8_t *dst = buf_grow(T.rgb_buf, &T.rgb_cap, rgb_len, 0);
    if (!dst) return;
    T.rgb_buf = dst;
    for (size_t i = 0; i < npix; i++) {
        uint32_t px = pixels[i];
        *dst++ = (uint8_t)(px >> 16);
        *dst++ = (uint8_t)(px >> 8);
        *dst++ = (uint8_t)px;
    }

    const uint8_t *payload = T.rgb_buf;
    size_t payload_len = rgb_len;
    int compressed = 0;

#ifdef CONFIG_ZLIB
    uLongf zbound = compressBound((uLong)rgb_len);
    uint8_t *zp = buf_grow(T.z_buf, &T.z_cap, zbound, 0);
    if (zp) {
        T.z_buf = zp;
        uLongf zlen = (uLongf)T.z_cap;
        if (compress2(T.z_buf, &zlen, T.rgb_buf, (uLong)rgb_len, Z_BEST_SPEED) == Z_OK && zlen < rgb_len) {
            payload = T.z_buf; payload_len = (size_t)zlen; compressed = 1;
        }
    }
#endif

    /* Transmit in <= 3072 raw-byte chunks (= 4096 base64 chars, Kitty spec max chunk). */
    const size_t chunk_raw = 3072;
    size_t off = 0;
    do {
        size_t left = payload_len - off, take = left > chunk_raw ? chunk_raw : left;
        int more = take < left;
        if (off == 0)
            out_printf("\x1b_Ga=T,f=24,t=d,i=%u,p=1,s=%d,v=%d,C=1,q=2%s,m=%d;",
                       img_id, w, h, compressed ? ",o=z" : "", more);
        else
            out_printf("\x1b_Gm=%d;", more);
        out_base64_chunk(payload + off, take);
        out_puts("\x1b\\");
        off += take;
    } while (off < payload_len);
    if (old_id) out_printf("\x1b_Ga=d,d=I,i=%u,q=2\x1b\\", old_id);
}

int tty_backend_flush_pixels(const uint32_t *pixels, int w, int h, int x0, int y0, int x1, int y1)
{
    (void)x0; (void)x1;
    if (!tty_backend_pixel_mode()) return -1;
    if (w <= 0 || h <= 0 || y0 >= y1) return 0;
    if (y0 < 0) y0 = 0;
    if (y1 > h) y1 = h;

    if (T.active == TTY_MODE_PIXEL_KITTY) {
        out_puts("\x1b[?2026h");
        int strips = T.cell_h_px > 0 && T.term_rows > 0 && T.term_rows <= MAX_STRIP_ROWS &&
                     h == T.term_rows * T.cell_h_px;
        int first = strips ? y0 / T.cell_h_px : 0;
        int last = strips ? (y1 - 1) / T.cell_h_px : 0;
        int count = strips ? T.term_rows : 1, strip_h = strips ? T.cell_h_px : h;
        for (int r = first; r <= last && r < count; r++) {
            unsigned id = strips ? 10u + (unsigned)r : 1u;
            unsigned span = strips ? MAX_STRIP_ROWS : 1u;
            uint8_t *image = &T.kitty_image[strips ? r : MAX_STRIP_ROWS];
            unsigned old = *image, next = old == 1 ? 2u : 1u;
            out_printf("\x1b[%d;1H", r + 1);
            kitty_send_image(pixels + (size_t)r * (size_t)strip_h * (size_t)w, w, strip_h,
                             id + (next - 1) * span, old ? id + (old - 1) * span : 0);
            *image = (uint8_t)next;
        }
        out_puts("\x1b[?2026l");
        out_flush();
        return 0;
    }

    /* Sixel: align dirty band vertically to a cell-row multiple that is also a multiple of 6 px. */
    int start_row = 0, by0 = 0, by1 = h;
    if (T.cell_h_px > 0 && T.term_rows > 0 && h == T.term_rows * T.cell_h_px) {
        int step_rows = T.cell_h_px % 6 == 0 ? 1 : T.cell_h_px % 3 == 0 ? 2 : T.cell_h_px % 2 == 0 ? 3 : 6;
        int r0 = (y0 / T.cell_h_px) / step_rows * step_rows;
        int r1 = (((y1 - 1) / T.cell_h_px) / step_rows + 1) * step_rows;
        if (r1 > T.term_rows) r1 = T.term_rows;
        start_row = r0;
        by0 = r0 * T.cell_h_px;
        by1 = r1 * T.cell_h_px;
    }

    int bh = by1 - by0;
    size_t npix = (size_t)w * (size_t)bh;
    uint8_t *ip = buf_grow(T.idx_buf, &T.idx_cap, npix, 0);
    if (!ip) return -1;
    T.idx_buf = ip;

    /* Try lossless palette first (up to 256 unique colors — typical TUIs use < 64). */
    uint32_t hkeys[512];
    uint8_t hvals[512];
    uint32_t pal[256];
    memset(hkeys, 0, sizeof hkeys);
    int ncolors = 0, overflow = 0;

    for (int y = 0; y < bh && !overflow; y++) {
        const uint32_t *row = pixels + (size_t)(by0 + y) * (size_t)w;
        uint8_t *irow = T.idx_buf + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            uint32_t rgb = row[x] & 0xFFFFFFu;
            uint32_t key = rgb | 0x01000000u;
            uint32_t slot = ((rgb * 2654435761u) >> 23) & 511u;
            while (hkeys[slot] != 0 && hkeys[slot] != key) slot = (slot + 1u) & 511u;
            if (hkeys[slot] == key) {
                irow[x] = hvals[slot];
            } else if (ncolors < 256) {
                hkeys[slot] = key;
                hvals[slot] = (uint8_t)ncolors;
                pal[ncolors] = rgb;
                irow[x] = (uint8_t)ncolors;
                ncolors++;
            } else {
                overflow = 1;
                break;
            }
        }
    }

    uint8_t used_any[256];
    memset(used_any, 0, sizeof used_any);
    if (overflow) {
        ncolors = 248;
        for (int i = 0; i < ncolors; i++) {
            if (i >= 216) {
                uint32_t g = (uint32_t)(((i - 216) * 255 + 15) / 31);
                pal[i] = (g << 16) | (g << 8) | g;
            } else {
                pal[i] = ((uint32_t)((i / 36) * 255 / 5) << 16) |
                         ((uint32_t)(((i / 6) % 6) * 255 / 5) << 8) | (uint32_t)((i % 6) * 255 / 5);
            }
        }
        for (int y = 0; y < bh; y++) {
            const uint32_t *row = pixels + (size_t)(by0 + y) * (size_t)w;
            uint8_t *irow = T.idx_buf + (size_t)y * (size_t)w;
            for (int x = 0; x < w; x++) {
                uint32_t rgb = row[x] & 0xFFFFFFu;
                int r = (int)((rgb >> 16) & 0xFFu), g = (int)((rgb >> 8) & 0xFFu), b = (int)(rgb & 0xFFu);
                int hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
                int lo = r < g ? (r < b ? r : b) : (g < b ? g : b);
                uint8_t idx = hi - lo < 12
                    ? (uint8_t)(216 + (((r * 77 + g * 150 + b * 29) >> 8) * 31 + 127) / 255)
                    : (uint8_t)(((r * 5 + 127) / 255) * 36 + ((g * 5 + 127) / 255) * 6 + (b * 5 + 127) / 255);
                irow[x] = idx;
                used_any[idx] = 1;
            }
        }
    } else {
        memset(used_any, 1, (size_t)ncolors);
    }

    out_puts("\x1b[?2026h");
    out_printf("\x1b[%d;1H\x1bP0;1;0q\"1;1;%d;%d", start_row + 1, w, bh);
    for (int i = 0; i < ncolors; i++) {
        if (!used_any[i]) continue;
        int r = (int)((((pal[i] >> 16) & 0xFFu) * 100u + 127u) / 255u);
        int g = (int)((((pal[i] >> 8) & 0xFFu) * 100u + 127u) / 255u);
        int b = (int)(((pal[i] & 0xFFu) * 100u + 127u) / 255u);
        out_printf("#%d;2;%d;%d;%d", i, r, g, b);
    }

    for (int band = 0; band < bh; band += 6) {
        int bmax = bh - band < 6 ? bh - band : 6;
        uint8_t band_used[256];
        memset(band_used, 0, sizeof band_used);
        for (int dy = 0; dy < bmax; dy++) {
            const uint8_t *irow = T.idx_buf + (size_t)(band + dy) * (size_t)w;
            for (int x = 0; x < w; x++) band_used[irow[x]] = 1;
        }
        int first_col = 1;
        for (int c = 0; c < ncolors; c++) {
            if (!band_used[c]) continue;
            if (!first_col) out_append("$", 1);
            first_col = 0;
            out_printf("#%d", c);
            char run_ch = 0;
            int run_len = 0;
            for (int x = 0; ; x++) {
                char ch = '?';
                if (x < w) {
                    uint8_t bits = 0;
                    for (int dy = 0; dy < bmax; dy++) {
                        if (T.idx_buf[(size_t)(band + dy) * (size_t)w + (size_t)x] == (uint8_t)c)
                            bits |= (uint8_t)(1u << dy);
                    }
                    ch += bits;
                }
                /* An empty sixel at the end flushes the last nonempty run only. */
                if (ch != run_ch) {
                    if (run_len >= 4) out_printf("!%d%c", run_len, run_ch);
                    else if (run_len) {
                        char tmp[] = { run_ch, run_ch, run_ch };
                        out_append(tmp, (size_t)run_len);
                    }
                    run_ch = ch;
                    run_len = 0;
                }
                if (x == w) break;
                run_len++;
            }
        }
        if (band + 6 < bh) out_append("-", 1);
    }
    out_puts("\x1b\\\x1b[?2026l");
    out_flush();
    return 0;
}

/* --- ANSI Cell Fallback --- */

static void cell_clear_orphan(struct tty_cell *line, int col)
{
    struct tty_cell *c = &line[col];
    if (c->cont && col > 0) c--;
    else if (c->wide && col + 1 < T.cell_cols) c++;
    else return;
    uint32_t fg = c->fg, bg = c->bg;
    *c = blank_cell;
    c->fg = fg; c->bg = bg;
}

void tty_cell_fill(int col, int row, int ncols, int nrows, uint32_t rgb)
{
    if (!T.cur_cells || ncols <= 0 || nrows <= 0) return;
    if (col < 0) { ncols += col; col = 0; }
    if (row < 0) { nrows += row; row = 0; }
    if (col >= T.cell_cols || row >= T.cell_rows || ncols <= 0 || nrows <= 0) return;
    if (col + ncols > T.cell_cols) ncols = T.cell_cols - col;
    if (row + nrows > T.cell_rows) nrows = T.cell_rows - row;
    struct tty_cell blank = blank_cell;
    blank.fg = blank.bg = rgb & 0xFFFFFFu;
    for (int r = row; r < row + nrows; r++) {
        struct tty_cell *line = T.cur_cells + (size_t)r * (size_t)T.cell_cols;
        cell_clear_orphan(line, col);
        cell_clear_orphan(line, col + ncols - 1);
        for (int x = col; x < col + ncols; x++) line[x] = blank;
    }
}

void tty_cell_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    if (!T.cur_cells || !s || row < 0 || row >= T.cell_rows) return;
    uint32_t fg_rgb = fg & 0xFFFFFFu, bg_rgb = bg & 0xFFFFFFu;
    const uint8_t *p = (const uint8_t *)s, *end = p + strlen(s);
    struct tty_cell *line = T.cur_cells + (size_t)row * (size_t)T.cell_cols;

    while (p < end && col < T.cell_cols) {
        uint8_t lead = *p;
        uint32_t cp = base_utf8_decode(&p, end);
        /* A byte that is not UTF-8 (the decoder's '?'), a surrogate or a value above
         * U+10FFFF shows as U+FFFD; C0, DEL and C1 controls are never printed. */
        if ((cp == '?' && lead != '?') || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFDu;
        if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0)) continue;
        int wide = base_unicode_is_wide(cp);
        if (col < 0) { col += wide ? 2 : 1; continue; }
        cell_clear_orphan(line, col);
        struct tty_cell cell = blank_cell;
        cell.fg = fg_rgb; cell.bg = bg_rgb;
        if (wide && col + 1 >= T.cell_cols) { line[col] = cell; break; }
        if (wide) cell_clear_orphan(line, col + 1);
        /* The canonical encoding: an overlong form never reaches the terminal. */
        cell.len = (uint8_t)base_utf8_encode(cp, cell.utf8);
        cell.wide = (uint8_t)wide;
        line[col++] = cell;
        if (wide) line[col++] = (struct tty_cell){ .cont = 1, .fg = fg_rgb, .bg = bg_rgb };
    }
}

void tty_cell_bar(const char *title, const char *ime)
{
    if (!T.cur_cells || T.cell_rows < 1) return;
    uint32_t bg = theme_rgb(THEME_PANEL, PANEL_BG & 0xFFFFFFu);
    uint32_t fg = theme_rgb(THEME_FG, 0xD0D0D0u);
    uint32_t acc = theme_rgb(THEME_ACCENT_TEXT, 0x80C0FFu);
    tty_cell_fill(0, 0, T.cell_cols, 1, bg);
    tty_cell_text(1, 0, "LOCachy", acc, bg);
    if (title && *title) {
        char buf[128];
        snprintf(buf, sizeof buf, " | %s", title);
        tty_cell_text(8, 0, buf, fg, bg);
    }
    char right[64] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm)) {
        if (ime && *ime) snprintf(right, sizeof right, "[%s] %02d:%02d", ime, tm.tm_hour, tm.tm_min);
        else snprintf(right, sizeof right, "%02d:%02d", tm.tm_hour, tm.tm_min);
    }
    int rlen = (int)strlen(right);
    if (rlen > 0 && T.cell_cols - rlen - 1 > 16) tty_cell_text(T.cell_cols - rlen - 1, 0, right, fg, bg);
}

static void emit_sgr_color(int code, uint32_t rgb, uint32_t *cur)
{
    if (rgb == *cur) return;
    *cur = rgb;
    if (T.truecolor_by) {
        out_printf("\x1b[%d;2;%u;%u;%um", code, (rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu);
        return;
    }
    int r = (int)((rgb >> 16) & 0xFFu), g = (int)((rgb >> 8) & 0xFFu), b = (int)(rgb & 0xFFu);
    static const int steps[6] = { 0, 95, 135, 175, 215, 255 };
    int ri = 0, gi = 0, bi = 0;
    for (int i = 1; i < 6; i++) {
        if (abs(r - steps[i]) < abs(r - steps[ri])) ri = i;
        if (abs(g - steps[i]) < abs(g - steps[gi])) gi = i;
        if (abs(b - steps[i]) < abs(b - steps[bi])) bi = i;
    }
    int dr = r - steps[ri], dg = g - steps[gi], db = b - steps[bi];
    int cube_dist = dr * dr + dg * dg + db * db;
    uint8_t best = (uint8_t)(16 + 36 * ri + 6 * gi + bi);
    /* Compare against 24 greyscale entries (232..255: 8 + 10*k). */
    int grey = (r * 77 + g * 150 + b * 29) >> 8;
    int ki = base_clamp((grey - 8 + 5) / 10, 0, 23);
    int gv = 8 + 10 * ki, gr = r - gv, gg = g - gv, gb = b - gv;
    if (gr * gr + gg * gg + gb * gb < cube_dist) best = (uint8_t)(232 + ki);
    out_printf("\x1b[%d;5;%um", code, (unsigned)best);
}

void tty_cell_flush(void)
{
    if (!T.cur_cells || !T.prev_cells) return;
    int cols = T.cell_cols, rows = T.cell_rows, full = T.cell_full_repaint;
    uint32_t cur_fg = 0xFFFFFFFFu, cur_bg = 0xFFFFFFFFu;
    int cur_r = -1, cur_c = -1, any = 0;

    for (int r = 0; r < rows; r++) {
        const struct tty_cell *crow = T.cur_cells + (size_t)r * (size_t)cols;
        struct tty_cell *prow = T.prev_cells + (size_t)r * (size_t)cols;
        for (int c = 0; c < cols; c++) {
            if (crow[c].cont) continue;
            int span = crow[c].wide && c + 1 < cols ? 2 : 1;
            if (!full && memcmp(crow + c, prow + c, (size_t)span * sizeof *crow) == 0) continue;
            if (!any) { out_puts("\x1b[?2026h"); any = 1; }
            if (cur_r != r || cur_c != c) { out_printf("\x1b[%d;%dH", r + 1, c + 1); cur_r = r; cur_c = c; }
            emit_sgr_color(38, crow[c].fg, &cur_fg);
            emit_sgr_color(48, crow[c].bg, &cur_bg);
            out_append(crow[c].utf8, crow[c].len);
            cur_c += crow[c].wide ? 2 : 1;
            memcpy(prow + c, crow + c, (size_t)span * sizeof *crow);
        }
    }
    if (any) { out_puts("\x1b[?2026l"); out_flush(); }
    T.cell_full_repaint = 0;
}

/* --- Keyboard & Mouse decoding --- */

static void kq_push(int key, int mods, const char *text)
{
    if (key == 0) return;
    if (T.kq_len == KEY_QUEUE_CAP) { T.kq_head = (T.kq_head + 1) % KEY_QUEUE_CAP; T.kq_len--; }
    struct tty_key_ev *ev = &T.kq[(T.kq_head + T.kq_len++) % KEY_QUEUE_CAP];
    ev->key = key; ev->mods = mods;
    base_copy_z(ev->text, sizeof ev->text, text);
}

static void handle_key_escape(uint8_t kind, const uint8_t *seq, size_t plen)
{
    uint8_t fin = seq[plen];
    const char *params = (const char *)seq;
    int mod_param = 0, mods = 0, key = 0;
    unsigned long cp = 0, shifted_cp = 0;
    int code_point = 0;
    if (kind == '[') {
        int mouse = seq[0] == '<' && (fin == 'M' || fin == 'm');
        if (mouse || fin == 't' || (fin == 'u' && seq[0] != '?')) {
            char tmp[64];
            if (plen - (size_t)mouse >= (fin == 't' ? 48u : sizeof tmp)) return;
            memcpy(tmp, params + mouse, plen - mouse);
            tmp[plen - mouse] = '\0';
            if (fin == 't') {
                if (update_pixel_size(tmp) && tty_backend_pixel_mode()) apply_geometry();
                return;
            }
            if (mouse) {
                int b, x, y;
                if (sscanf(tmp, "%d;%d;%d", &b, &x, &y) != 3) return;
                pointer_window_motion(x > 0 ? x - 1 : 0, y > 0 ? y - 1 : 0);
                T.mouse_ev = 1;
                int pressed = fin == 'M', low = b & 3;
                if (b & 64) {
                    double delta = (low & 1) ? 1.0 : -1.0;
                    if (pressed) pointer_window_scroll(SCROLL_WHEEL, low < 2 ? delta : 0.0,
                                                       low >= 2 ? delta : 0.0, low < 2 ? 1 : 2);
                } else if (!(b & 32)) {
                    static const int btns[4] = { BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, 0 };
                    if (btns[low]) pointer_window_button(btns[low], pressed);
                }
                return;
            }

            /* Kitty CSI u: codepoint[:shifted[:base]][;modifiers[:event_type]]u */
            char *semi = strchr(tmp, ';');
            if (semi) {
                *semi++ = '\0';
                char *colon = strchr(semi, ':');
                if (colon && atoi(colon + 1) == 3) return; /* ignore key release */
                mod_param = atoi(semi);
            }
            char *shifted = strchr(tmp, ':');
            if (shifted) shifted_cp = strtoul(shifted + 1, NULL, 10);
            cp = strtoul(tmp, NULL, 10);
            code_point = 1;
        } else {
            /* Up to three numeric parameters; ignore private CSI and colon subparameters. */
            if (seq[0] == '?' || seq[0] == '>' || seq[0] == '=') return;
            int p[3] = { 0 }, np = 0;
            for (size_t i = 0; i < plen && np < 3; np++) {
                while (i < plen && isdigit(seq[i])) p[np] = p[np] * 10 + (seq[i++] - '0');
                if (i < plen && seq[i] == ':') while (i < plen && seq[i] != ';') i++;
                if (i < plen && seq[i] == ';') i++;
            }
            mod_param = p[1];
            if (fin == '~' && np == 3 && p[0] == 27) { /* xterm modifyOtherKeys */
                cp = (unsigned long)p[2];
                code_point = 1;
            } else if (fin == '~') {
                static const int keys_by_number[] = {
                    [1] = K_BOL, [2] = K_INS, [3] = K_DEL, [4] = K_EOL,
                    [5] = K_PGUP, [6] = K_PGDN, [7] = K_BOL, [8] = K_EOL,
                    [11] = K_F1, [12] = K_F1 + 1, [13] = K_F1 + 2, [14] = K_F1 + 3,
                    [15] = K_F1 + 4, [17] = K_F1 + 5, [18] = K_F1 + 6, [19] = K_F1 + 7,
                    [20] = K_F1 + 8, [21] = K_F1 + 9, [23] = K_F1 + 10, [24] = K_F1 + 11,
                };
                if ((size_t)p[0] < sizeof keys_by_number / sizeof *keys_by_number) key = keys_by_number[p[0]];
            } else if (fin == 'Z') {
                key = '\t'; mods = KEYS_SHIFT;
            }
        }
    }
    int m = mod_param > 1 ? mod_param - 1 : 0;
    mods |= ((m & 1) ? KEYS_SHIFT : 0) | ((m & 2) ? KEYS_ALT : 0) |
            ((m & 4) ? KEYS_CTRL : 0) | ((m & 8) ? KEYS_META : 0);
    char text[5] = "";
    if (code_point) {
        /* Match other transports via the shared keysym map; private-use Kitty keys type nothing. */
        if (cp == ' ' && (mods & KEYS_CTRL) && !(mods & KEYS_ALT)) {
            key = K_CTRL_SPACE;
        } else {
            uint32_t sym = cp == 27 ? 0xff1bu : (cp == 13 || cp == 10) ? 0xff0du : cp == 9 ? 0xff09u :
                           (cp == 127 || cp == 8) ? 0xff08u : cp <= 0xFF ? (uint32_t)cp :
                           cp <= 0x10FFFF ? 0x01000000u + (uint32_t)cp : 0u;
            key = keys_sym_to_key(sym, 0, mods);
            if (!key) {
                if ((mods & KEYS_SHIFT) && !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META))) {
                    if (shifted_cp >= 0x20 && shifted_cp < 0x7F) cp = shifted_cp;
                    else if (cp >= 'a' && cp <= 'z') cp -= 32;
                }
                if (cp >= 0x20 && cp < 0x7F) key = (int)cp;
                else if (cp >= 0x80 && cp <= 0x10FFFF && !(cp >= 0xE000 && cp <= 0xF8FF)) {
                    text[base_utf8_encode((uint32_t)cp, text)] = '\0';
                    key = K_TEXT;
                }
            }
        }
    } else if (!key) {
        static const int keys_by_final[] = {
            ['A'] = K_UP, ['B'] = K_DOWN, ['C'] = K_RIGHT, ['D'] = K_LEFT, ['H'] = K_BOL, ['F'] = K_EOL,
            ['P'] = K_F1, ['Q'] = K_F1 + 1, ['R'] = K_F1 + 2, ['S'] = K_F1 + 3,
        };
        if (fin < sizeof keys_by_final / sizeof *keys_by_final) key = keys_by_final[fin];
    }
    kq_push(key, mods, key == K_TEXT ? text : NULL);
}

/* Consume complete tokens; flush_esc resolves a lone trailing ESC as key 27. */
static void parse_input(int flush_esc)
{
    const uint8_t *p = T.in_buf, *end = p + T.in_len;
    while (p < end) {
        uint8_t b = *p;
        int mods = 0;
        if (b == 0x1b && end - p == 1) {
            if (!flush_esc) {
                if (T.esc_since_ms == 0) T.esc_since_ms = base_monotonic_ms();
                break;
            }
            T.esc_since_ms = 0;
            kq_push(27, 0, NULL);
            p++;
            break;
        }
        T.esc_since_ms = 0;
        if (b == 0x1b) {
            b = p[1];
            if (b == '[' || b == 'O' || b == '_' || b == 'P' || b == ']') {
                const uint8_t *body = p + 2;
                struct tty_escape seq = scan_escape(b, body, (size_t)(end - body));
                if (!seq.span) {
                    if (b == '[' && end - p > 64) { p = body; continue; }
                    if (b != '[' && b != 'O' && end - p > 256) p = end;
                    break;
                }
                if (b == '[' || b == 'O') handle_key_escape(b, body, seq.len);
                p = body + seq.span;
                continue;
            }
            mods = KEYS_ALT;
            p++;
        } else if (b >= 0x80) {
            int need = (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 1;
            if (end - p < need) break; /* partial UTF-8 */
            const uint8_t *start = p;
            base_utf8_decode(&p, end);
            /* Keep the original bytes of structurally complete UTF-8 input. */
            if (p - start > 1) {
                char u8[5] = { 0 };
                memcpy(u8, start, (size_t)(p - start));
                kq_push(K_TEXT, 0, u8);
            }
            continue;
        }

        int key = b;
        p++;
        if (b == '\r' || b == '\n') key = '\n';
        else if (b == 0x7f || b == '\b') key = '\b';
        else if (b == 0 && !mods) { key = K_CTRL_SPACE; mods = KEYS_CTRL; }
        else if (b == '\t' && !mods) key = '\t';
        /* Ctrl+letter and Ctrl+\ ] ^ _ retain the control byte, as in keys_sym_to_key. */
        else if ((b >= 1 && b <= 26) || (b >= 0x1c && b <= 0x1f)) mods |= KEYS_CTRL;
        else if (b < 0x20 || b >= 0x7f) continue;
        kq_push(key, mods, NULL);
    }

    if (p != T.in_buf) {
        T.in_len = (size_t)(end - p);
        if (T.in_len) memmove(T.in_buf, p, T.in_len);
    }
}

int tty_backend_wait(struct pollfd *extra, size_t count, int timeout_ms)
{
    if (!T.active) return -1;
    for (size_t i = 0; i < count; i++) extra[i].revents = 0;

    /* Typeahead read during the capability probe (or left pending) is parsed
     * before anything else, so it is never lost behind the resize flag. */
    if (T.in_len > 0) parse_input(0);
    if (T.shown || T.kq_len > 0) return 1;
    if (T.eof) return -1;

    int64_t deadline = timeout_ms > 0 ? base_monotonic_ms() + timeout_ms : 0;

    for (;;) {
        if (T.shown || T.kq_len > 0) return 1;

        int wait_ms = timeout_ms;
        if (timeout_ms > 0) {
            int64_t left = deadline - base_monotonic_ms();
            wait_ms = left > 0 ? (int)left : 0;
        }
        if (T.esc_since_ms > 0) {
            int64_t esc_left = (T.esc_since_ms + ESC_TIMEOUT_MS) - base_monotonic_ms();
            if (esc_left <= 0) {
                parse_input(1);
                if (T.kq_len > 0) return 1;
                continue;
            }
            if (wait_ms < 0 || esc_left < wait_ms) wait_ms = (int)esc_left;
        }

        struct pollfd stack_pf[64];
        size_t base_n = (winch_pipe[0] >= 0) ? 2 : 1;
        size_t total = base_n + count;
        struct pollfd *pf = total <= 64 ? stack_pf : calloc(total, sizeof *pf);
        if (!pf) return 0;

        pf[0] = (struct pollfd){ .fd = T.in_fd, .events = POLLIN };
        if (base_n == 2) pf[1] = (struct pollfd){ .fd = winch_pipe[0], .events = POLLIN };
        for (size_t i = 0; i < count; i++) pf[base_n + i] = extra[i];

        int r = poll(pf, (nfds_t)total, wait_ms);
        int err = errno;

        short in_rev = pf[0].revents;
        short winch_rev = base_n == 2 ? pf[1].revents : 0;
        int extra_ready = 0;
        if (r > 0) {
            for (size_t i = 0; i < count; i++) {
                extra[i].revents = pf[base_n + i].revents;
                if (extra[i].revents) extra_ready = 1;
            }
        }
        if (pf != stack_pf) free(pf);

        if (r < 0) {
            if (err == EINTR) continue;
            return -1;
        }
        if (r == 0) {
            if (T.esc_since_ms > 0 && base_monotonic_ms() >= T.esc_since_ms + ESC_TIMEOUT_MS) {
                parse_input(1);
                if (T.kq_len > 0) return 1;
            }
            if (timeout_ms == 0 || (timeout_ms > 0 && base_monotonic_ms() >= deadline)) return 0;
            continue;
        }

        int tty_event = (winch_rev & POLLIN) != 0;
        T.mouse_ev = 0;
        if (winch_rev & POLLIN) {
            char drain[32];
            while (read(winch_pipe[0], drain, sizeof drain) > 0) {}
            int old_cols = T.term_cols, old_rows = T.term_rows, old_pxw = T.px_w, old_pxh = T.px_h;
            query_winsize();
            if (tty_backend_pixel_mode()) {
                if (T.px_w <= 0 || T.px_h <= 0 ||
                    (T.px_w == old_pxw && T.px_h == old_pxh && (T.term_cols != old_cols || T.term_rows != old_rows))) {
                    /* Some terminals update TIOCGWINSZ cells but answer pixel size via CSI 14 t. */
                    out_puts("\x1b[14t");
                    out_flush();
                }
            }
            apply_geometry();
        }
        if (in_rev & POLLIN) {
            if (T.in_len < IN_BUF_CAP) {
                ssize_t n = read(T.in_fd, T.in_buf + T.in_len, IN_BUF_CAP - T.in_len);
                if (n == 0) goto eof;
                if (n > 0) {
                    T.in_len += (size_t)n;
                    parse_input(0);
                }
            }
        } else if (in_rev & (POLLHUP | POLLERR | POLLNVAL)) {
        eof:
            if (T.in_len > 0) parse_input(1);
            T.eof = 1;
            return (T.kq_len > 0 || T.mouse_ev) ? 1 : -1;
        }

        if (T.shown || T.kq_len > 0 || T.mouse_ev || tty_event) return 1;
        if (extra_ready) return 2;
        if (timeout_ms == 0 || (timeout_ms > 0 && base_monotonic_ms() >= deadline)) return 0;
    }
}

int tty_backend_shown(void) { int s = T.shown; T.shown = 0; return s; }

int tty_backend_next_key(void)
{
    if (T.kq_len == 0) return 0;
    T.last_key = T.kq[T.kq_head];
    T.kq_head = (T.kq_head + 1) % KEY_QUEUE_CAP;
    T.kq_len--;
    return T.last_key.key;
}

const char *tty_backend_text(void) { return T.last_key.text; }
int tty_backend_modifiers(void) { return T.last_key.mods; }

/* --- OSC 52 Clipboard --- */

int tty_backend_clipboard_set(const char *text, size_t len)
{
    if (!T.active || T.out_fd < 0 || !text) return -1;
    int cut = 0;
    if (len > TTY_OSC52_MAX_BYTES) {
        /* Back to the start of the character the limit splits (at most 3 continuation bytes). */
        len = TTY_OSC52_MAX_BYTES;
        for (int k = 0; k < 3 && len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80; k++) len--;
        cut = 1;
    }
    if (!out_reserve(sizeof "\x1b]52;c;\x07" + (len + 2) / 3 * 4)) return -1;
    out_puts("\x1b]52;c;");
    out_base64_chunk((const uint8_t *)text, len);
    out_puts("\x07");
    out_flush();
    return cut;
}

/* --- Suspend / Resume for interactive subcommands --- */

int tty_backend_run(char *const argv[])
{
    if (!T.active || !argv || !argv[0]) return -1;

    sig_active = 0;
    emit_terminal_mode(0);
    set_termios_mode(0);

    struct sigaction old_winch, old_int, old_quit, ign = { .sa_handler = SIG_IGN };
    /* Ctrl+\ belongs to the subcommand; this program keeps waiting and repaints. */
    sigaction(SIGQUIT, &ign, &old_quit);
    if (!T.custom_fds) {
        sigaction(SIGINT, &ign, &old_int);
        sigaction(SIGWINCH, &ign, &old_winch);
    }

    int result = -1;
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGWINCH, SIG_DFL); signal(SIGPIPE, SIG_DFL);
        for (size_t i = 0; i < sizeof tty_signals / sizeof *tty_signals; i++)
            signal(tty_signals[i], SIG_DFL);
        if (T.custom_fds) {
            if (T.in_fd != STDIN_FILENO) dup2(T.in_fd, STDIN_FILENO);
            if (T.out_fd != STDOUT_FILENO) dup2(T.out_fd, STDOUT_FILENO);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (pid > 0) {
        int status = 0;
        for (;;) {
            pid_t r = waitpid(pid, &status, 0);
            if (r == pid) { result = WIFEXITED(status) ? WEXITSTATUS(status) : -1; break; }
            if (r < 0 && errno == EINTR) continue;
            break;
        }
    }

    if (!T.custom_fds) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGWINCH, &old_winch, NULL);
    }
    sigaction(SIGQUIT, &old_quit, NULL);
    set_termios_mode(1);
    emit_terminal_mode(1);
    if (!T.custom_fds) sig_active = 1;
    if (pid < 0) return -1;
    T.in_len = 0; T.esc_since_ms = 0;
    query_winsize();
    apply_geometry();
    return result;
}

/* --- Root programs started unprivileged in a terminal --- */

void tty_backend_maybe_sudo(int argc, char **argv)
{
    /* An explicit LOCACHY_BACKEND is kept as given: sudo drops it (sudoers keeps only
     * COLORTERM and LOCACHY_TTY_MODE), and root would then pick the physical display. */
    const char *forced = getenv("LOCACHY_BACKEND");
    if (geteuid() == 0 || (forced && *forced) || !tty_backend_wanted() || getenv("LOCACHY_NO_SUDO")) {
        return;
    }
    if (access("/usr/bin/sudo", X_OK) != 0) return;
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    const char *prog = n > 0 ? (self[n] = '\0', self) : argc > 0 ? argv[0] : NULL;
    if (!prog) {
        say("tty: not running through sudo: this program's path is unknown (/proc/self/exe: %s)", strerror(errno));
        return;
    }
    char **sargv = calloc((size_t)(argc > 1 ? argc : 1) + 2, sizeof *sargv);
    if (!sargv) {
        say("tty: not running %s through sudo: %s", prog, strerror(errno));
        return;
    }
    sargv[0] = "/usr/bin/sudo";
    sargv[1] = (char *)prog;
    for (int i = 1; i < argc; i++) sargv[i + 1] = argv[i];
    execv("/usr/bin/sudo", sargv);
    say("tty: cannot run %s through /usr/bin/sudo: %s; continuing without root", prog, strerror(errno));
    free(sargv);
}
#else
/* Without the terminal backend no program draws in a terminal: nothing to re-run. */
void tty_backend_maybe_sudo(int argc, char **argv)
{
    (void)argc;
    (void)argv;
}
#endif
