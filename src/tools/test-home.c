/* Drive the actual home handlers with host-control and screen test doubles,
 * and the pointer with synthetic events. It links the base library. Its
 * process-1 calls (base_apps, base_app_action, base_tasks, base_open_on,
 * base_kill, base_reboot, base_poweroff) are
 * doubles: there is no process 1 here, and none of them shares an object of
 * the library with what home uses for real. rc.conf is a fixture file: the
 * build compiles base/rc.c with -DRC_CONF=DIR/rc.conf, DIR the directory this
 * test is given. The clipboard is the real clipboard.c talking to a fixture
 * service (clipboard-fixture.h); say and uptime are the library's.
 *   test-home DIR   (DIR: a new directory for the fixtures) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
static char fixture_dir[256] = "/tmp";
static char update_state_path[300] = "/nonexistent/update-state"; /* process 1's update state, a fixture file */
static char gaming_log_path[300];
#define HOME_APP_RUN fixture_dir
#define HOME_CONT_CONF fixture_dir
#define HOME_UPDATE_STATE update_state_path
#define HOME_GAMING_LOG gaming_log_path
#define klogctl fixture_klogctl /* the kernel ring buffer's fixture (klog_fixture) */
#define main home_program_main
#include "../progs/home.c"
#include "i18n-stub.h"
#include "clipboard-fixture.h"
#undef main
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <sys/stat.h>

static int start_calls, freeze_calls, stop_calls, show_calls, opens, desktop_opens, kills;
static int reboots, poweroffs, files_views;
static int running, beta_failed, gamma_listed;
static char (*const copied)[4096] = clipboard_fixture_text; /* [0] the clipboard, [1] the primary selection */
static const char *klog_fixture = "";
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
const char *keys_text(void) { return NULL; } /* absent: K_TEXT types nothing */
void screen_cursor(int shape) { (void)shape; }
void key_close_kept(void) {}


/* klogctl as the kernel gives it: 10 the buffer's size, 3 the text read (at most len). */
int fixture_klogctl(int type, char *buf, int len)
{
    size_t n = strlen(klog_fixture);
    if (type == 10) return (int)n;
    if (type != 3) return -1;
    if (n > (size_t)len) n = (size_t)len;
    memcpy(buf, klog_fixture, n);
    return (int)n;
}

void panel_containers_invalidate(void) {} /* panel.c's: the top bar's cache, none here */

void base_apps(char *out, size_t size)
{
    snprintf(out, size, "alpha\t%s\t1048576\t0\t\nbeta\t%s\t0\t1048576\t%s\n%s",
             running ? "running" : "closed", beta_failed ? "failed" : "frozen",
             beta_failed ? "application exited with status 1; inspect /run/locachy/apps/beta.log" : "",
             gamma_listed ? "gamma\tclosed\t0\t0\t\n" : "");
}

static int own_tor_open_calls, own_tor_start_calls;
int base_app_action(const char *action, const char *name, char *why, size_t size)
{
    assert(strcmp(name, "alpha") == 0 || strcmp(name, "beta") == 0);
    if (strcmp(action, "start") == 0 || strcmp(action, "resume") == 0) start_calls++;
    else if (strcmp(action, "start-own-tor") == 0) own_tor_start_calls++;
    else if (strcmp(action, "freeze") == 0) freeze_calls++;
    else if (strcmp(action, "stop") == 0) stop_calls++;
    else if (strcmp(action, "show") == 0 || strcmp(action, "open") == 0) show_calls++;
    else if (strcmp(action, "open-own-tor") == 0) own_tor_open_calls++;
    else assert(0);
    snprintf(why, size, "accepted");
    return 0;
}

/* rc.conf as a fixture: settings, name and value pairs, written to RC_CONF
 * in one rename (a new file, which rc_read reads again). */
static const char *const default_settings[] = {
    "program_term", "/usr/local/bin/term",
    "program_network", "/usr/local/bin/term /usr/bin/nmtui", NULL
};
static void use_rc(const char *const *settings)
{
    char tmp[sizeof RC_CONF + 8];
    snprintf(tmp, sizeof tmp, "%s.new", RC_CONF);
    FILE *f = fopen(tmp, "w");
    assert(f);
    for (const char *const *p = settings; *p; p += 2) fprintf(f, "%s=\"%s\"\n", p[0], p[1]);
    assert(fclose(f) == 0 && rename(tmp, RC_CONF) == 0);
}
void base_tasks(char *out, size_t size) { if (size) out[0] = '\0'; }
static char opened_output[32], opened_task[256]; /* the task's argv, joined with spaces */
static const char *open_reply;
void base_open_on(const char *output, char *const argv[], char *out, size_t size)
{
    if (!argv) {
        assert(!output);
        desktop_opens++;
        snprintf(out, size, "shown desktop");
        return;
    }
    assert(argv[0]);
    snprintf(opened_output, sizeof opened_output, "%s", output ? output : "");
    size_t len = 0;
    opened_task[0] = '\0';
    for (int i = 0; argv[i] && len < sizeof opened_task; i++) {
        len += (size_t)snprintf(opened_task + len, sizeof opened_task - len, i ? " %s" : "%s", argv[i]);
    }
    opens++;
    if (open_reply) base_copy_z(out, size, open_reply);
    else snprintf(out, size, "shown %s", argv[0]);
}
void base_kill(char *const argv[]) { (void)argv; kills++; }
void base_reboot(void) { reboots++; }

/* The system jobs' queue (jobs.h) as a double: the rows it lists, what was
 * asked to be cancelled; queue_started: a queued job starts before Y. */
static struct jobs_row queue_rows[4];
static int queue_n, cancels, cancel_id, cancel_confirmed, queue_started;
int jobs_list(struct jobs_row *rows, int max, char *why, size_t size)
{
    (void)why; (void)size;
    int n = queue_n < max ? queue_n : max;
    memcpy(rows, queue_rows, (size_t)n * sizeof *rows);
    return n;
}
int jobs_log(int id, char *buf, size_t size)
{
    snprintf(buf, size, "line one of %d\nlast line of %d\n", id, id);
    return 0;
}
int jobs_ended(const struct jobs_row *row)
{
    return strcmp(row->state, "running") != 0 && strcmp(row->state, "queued") != 0;
}
int jobs_cancel(int id, int confirm, char *why, size_t size)
{
    cancels++;
    cancel_id = id;
    cancel_confirmed = confirm;
    if (!confirm && queue_started) {
        snprintf(why, size, "job %d runs: stopping it can leave the system half-changed", id);
        return 1;
    }
    snprintf(why, size, "%s", confirm ? "stopping" : "removed");
    return 0;
}
int jobs_pending(struct jobs_row *running)
{
    int n = 0;
    for (int i = queue_n - 1; i >= 0; i--) {
        if (jobs_ended(&queue_rows[i])) continue;
        n++;
        *running = queue_rows[i];
    }
    return n;
}
const char *jobs_state_label(const char *state) { return state; }
void base_poweroff(void) { poweroffs++; }
void files_view(const char *target, int standalone) { assert(!target && !standalone); files_views++; }
/* What another program asked home for: a folder (files_request), a program
 * of home's to run by name (files_program_request, taken when asked to). */
static int folder_asked;
static char program_asked[64];
int files_request(void) { return folder_asked; }
int files_program_request(char *name, size_t size, int take)
{
    if (!program_asked[0]) return 0;
    snprintf(name, size, "%s", program_asked);
    if (take) program_asked[0] = '\0';
    return 1;
}
void base_status(const char *tag, char *out, size_t size)
{ (void)tag; snprintf(out, size, "Network: test"); }
int screen_open(const char *font) { (void)font; return 1; }
int keys_open(void) { return 1; }
static int test_cols = 80, test_rows = 25;
static int extended_fixture, output_fixture, output_count_fixture = 3;
static const char *const output_names[] = { "eDP-1", "HDMI-A-1", "DP-1" };
int screen_extended(int on) { int old=extended_fixture;extended_fixture=on;return old!=on; }
int screen_is_extended(void) { return extended_fixture; }
int screen_output_current(void) { return output_fixture; }
int screen_output_count(void) { return extended_fixture ? output_count_fixture : 1; }
int screen_output_get(int index, struct screen_output *out)
{
    if (index < 0 || index >= screen_output_count()) return -1;
    memset(out, 0, sizeof *out);
    snprintf(out->name, sizeof out->name, "%s", output_names[index]);
    return 0;
}
int screen_output_select(int index)
{
    if (index < 0 || index >= screen_output_count()) return -1;
    int old=output_fixture;output_fixture=index;return old;
}
static char canvas[100][256];
static uint32_t canvas_bg[100][256];
int screen_cols(void) { return test_cols; }
int screen_char_cells(uint32_t cp) { return cp >= 0x2E80 && cp <= 0xA4CF ? 2 : 1; }
int screen_rows(void) { return test_rows; }
void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    (void)fg;
    if (row < 0 || row >= test_rows) return;
    for (int i = 0; s[i] && col + i < test_cols; i++) if (col + i >= 0) {
        canvas[row][col + i] = s[i];
        canvas_bg[row][col + i] = bg;
    }
}
void screen_fill(int col, int row, int width, int height, uint32_t color)
{
    for (int y = row; y < row + height && y < test_rows; y++)
        for (int x = col; x < col + width && x < test_cols; x++)
            if (x >= 0 && y >= 0) { canvas[y][x] = ' '; canvas_bg[y][x] = color; }
}
void screen_flush(void) {}
void screen_draw_outputs(int input, void (*paint)(int, int, void *), void *arg)
{
    for (int i = 0; i < screen_output_count(); i++) {
        if (i != input && screen_output_select(i) >= 0) paint(i, 0, arg);
    }
    assert(screen_output_select(input) >= 0);
    paint(input, 1, arg);
    screen_flush();
}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
/* The keys a menu gets: a script; K_POINTER takes the next of events. */
static const int *script;
static const struct pointer_event *events;
static struct pointer_event mouse;
static jmp_buf home_done;
static int driving_home;
const struct pointer_event *pointer_last(void) { return &mouse; }
int key_poll_timeout(int fd, int timeout)
{
    (void)fd;
    if (!script) return 0;
    if (!*script && driving_home && timeout >= 0) longjmp(home_done, 1);
    assert(*script); /* a menu waits for no more than is scripted */
    int key = *script++;
    if (key == K_POINTER) mouse = *events++;
    return key;
}
int key_poll_many(struct pollfd *extra, size_t count, int timeout)
{
    (void)extra; (void)count;
    return key_poll_timeout(-1, timeout);
}
int keys_modifiers(void) { return 0; }

/* Hit ID of the footer button carrying key_id in home_app.buttons[]. */
static int button_hit(int key_id)
{
    for (int i = 0; i < home_app.nbuttons; i++)
        if (home_app.buttons[i].id == key_id) return UI_APP_HIT_BUTTON + i;
    assert(0);
    return -1;
}

/* Some row of the screen shows text. */
static int canvas_has(const char *text)
{
    for (int r = 0; r < test_rows; r++) {
        if (strstr(canvas[r], text)) return 1;
    }
    return 0;
}

/* The row a section title starts, at column 1, or -1; its row has no hit. */
static int title_row(const char *title)
{
    for (int r = 0; r < test_rows; r++) {
        if (strncmp(canvas[r] + 1, title, strlen(title)) == 0) {
            for (int c = 0; c < test_cols; c++) assert(ui_hit_at(c, r) < 0);
            return r;
        }
    }
    return -1;
}

/* The first cell of what was registered as id when last drawn. */
static void hit_cell(int id, int *col, int *row)
{
    for (*row = 0; *row < test_rows; (*row)++)
        for (*col = 0; *col < test_cols; (*col)++)
            if (ui_hit_at(*col, *row) == id) return;
    assert(0);
}

/* A press on id, offset columns into it: what pointer_key makes of it. */
static int press(int id, int button, int clicks, int offset)
{
    int col, row;
    hit_cell(id, &col, &row);
    mouse = (struct pointer_event){ .col = col + offset, .row = row, .button = button, .pressed = 1,
                                    .clicks = clicks };
    return pointer_key();
}

static void drive_home(const int *keys, const struct pointer_event *pointer)
{
    script = keys;
    events = pointer;
    driving_home = 1;
    if (setjmp(home_done) == 0) {
        home_program_main();
        assert(0); /* home waits for the next event after handling the script */
    }
    driving_home = 0;
    script = NULL;
}

int main(int argc, char **argv)
{
    size_t dir_len = argc > 1 ? strlen(argv[1]) : 0;
    if (argc < 2 || strncmp(RC_CONF, argv[1], dir_len) != 0 || strcmp(RC_CONF + dir_len, "/rc.conf") != 0) {
        printf("FAIL home: build it with base/rc.c and -DRC_CONF='\"%s/rc.conf\"' (it has %s)\n",
               argc > 1 ? argv[1] : "DIR", RC_CONF);
        return 1;
    }
    snprintf(fixture_dir, sizeof fixture_dir, "%s", argv[1]);
    assert(mkdir(fixture_dir, 0700) == 0);
    use_rc(default_settings);
    clipboard_fixture_start(fixture_dir);
    load();
    refresh();
    home_app = (struct ui_app){
        .bar_title = _("home"), .header_rows = 1,
        .draw_body = draw_body_cb, .focus = UI_FOCUS_LIST, .timeout_ms = REFRESH_MS, .raw_pointer = 1,
        .on_tick = home_on_tick, .on_event = home_on_event, .on_quit = home_on_quit,
    };
    assert(napps == 2 && nentries == 4 && entries[0].builtin == BUILTIN_DESKTOP &&
           strcmp(entries[0].name, DESKTOP_NAME) == 0 && !entries[0].argv[0] &&
           entries[1].builtin == BUILTIN_FILES && strcmp(entries[1].name, "files") == 0);
    selected = 0;
    ui_app_step(&home_app, ' ', 0);
    selected = 1;
    ui_app_step(&home_app, ' ', 0);
    selected = 0;
    running = 1;
    refresh();
    assert(nmarked == 2 && apps[0].marked && apps[1].marked);
    act(APP_START, 0);
    assert(start_calls == 2 && opens == 0);
    act(APP_FREEZE, 0);
    assert(freeze_calls == 2 && opens == 0);
    act(APP_STOP, 0);
    assert(confirming == CONF_STOP && nstop == 2 && stop_calls == 0);
    confirm_key(K_ACT_HOME); /* process 1's home key: the question waits */
    assert(confirming == CONF_STOP && nstop == 2 && stop_calls == 0);
    confirm_key('n');
    assert(confirming == CONF_NONE && stop_calls == 0);
    act(APP_STOP, 0);
    confirm_key('\n');
    assert(stop_calls == 0 && poweroffs == 0);
    act(APP_STOP, 0);
    apps[0].marked = apps[1].marked = nmarked = 0; /* marks change after the target names were saved */
    confirm_key('y');
    assert(stop_calls == 2 && opens == 0 && poweroffs == 0);
    selected = 1;
    act(APP_FREEZE, 0);
    assert(freeze_calls == 3);
    assert(request("show", "alpha"));
    assert(show_calls == 1 && opens == 0);
    selected = napps; /* Graphical Session: fixed built-in, nothing to close */
    act(APP_STOP, 0);
    assert(confirming == CONF_NONE && kills == 0 && strstr(last, "Graphical Session"));
    selected = napps + 1; /* files: part of home, nothing to close */
    act(APP_STOP, 0);
    assert(confirming == CONF_NONE && strstr(last, "part of home"));
    /* Reboot and power off rows: both require Y confirmation, Enter/N cancel. */
    selected = napps + nentries;
    confirming = CONF_REBOOT;
    confirm_key('\n');
    assert(confirming == CONF_NONE && reboots == 0 && strstr(last, "Reboot cancelled"));
    confirming = CONF_REBOOT;
    confirm_key('y');
    assert(confirming == CONF_NONE && reboots == 1 && poweroffs == 0);
    selected = napps + nentries + 1;
    confirming = CONF_POWEROFF;
    confirm_key('n');
    assert(confirming == CONF_NONE && poweroffs == 0 && strstr(last, "Power off cancelled"));
    confirming = CONF_POWEROFF;
    confirm_key('Y');
    assert(confirming == CONF_NONE && reboots == 1 && poweroffs == 1);
    draw(0);
    assert(press(HIT_ROW + napps + nentries, BTN_LEFT, 2, 6) == '\n' && selected == napps + nentries);
    assert(press(HIT_ROW + napps + nentries + 1, BTN_LEFT, 2, 6) == '\n' && selected == napps + nentries + 1);
    selected = 0;
    draw(0);
    {
        int uc, ur;
        hit_cell(HIT_ROW + 1, &uc, &ur);
        assert(canvas_bg[ur][0] == 0x101820 && canvas_bg[ur][uc] == canvas_bg[ur][0]);
    }
    puts("Host UI: selection, batch actions, stop confirmation and in-place controls passed.");

    /* The pointer: a click selects a row, its box marks, a double click
     * opens; the header is nothing. */
    assert(press(HIT_ROW + 1, BTN_LEFT, 1, 10) == -1 && selected == 1);
    assert(press(HIT_ROW + 1, BTN_LEFT, 2, 10) == '\n');
    assert(press(HIT_ROW + 0, BTN_LEFT, 1, 2) == ' ' && selected == 0);
    assert(press(HIT_ROW + napps, BTN_LEFT, 2, 10) == '\n' && selected == napps);
    /* Enter, double click, and the context menu all reach the actual event
     * loop, with no normal host task launch or close for this tile. */
    int desktop_col, desktop_row;
    hit_cell(HIT_ROW + napps, &desktop_col, &desktop_row);
    drive_home((const int[]){ K_DOWN, '\n', 'k', 'x', 0 }, NULL);
    assert(selected == napps && desktop_opens == 1 && opens == 0 && kills == 0 && confirming == CONF_NONE);
    for (int i = 0; i < 2; i++) {
        struct pointer_event open = { .col = desktop_col + 2, .row = desktop_row, .pressed = 1,
                                      .button = i == 0 ? BTN_LEFT : BTN_RIGHT, .clicks = i == 0 ? 2 : 1 };
        /* Down then Enter still means Open in this menu (there is no Close). */
        drive_home(i == 0 ? (const int[]){ K_POINTER, 0 } : (const int[]){ K_POINTER, K_DOWN, '\n', 0 }, &open);
        assert(selected == napps && desktop_opens == i + 2 && opens == 0 && kills == 0);
        assert(strcmp(last, "shown desktop") == 0);
    }
    screen_extended(0);
    assert(canvas_has("Graphical Session") && canvas_has("Open the shared desktop"));
    puts("PASS Graphical Session: opens by Enter, double click and context menu, with no Close");
    /* The right button: the row's actions, by keys or by the pointer (the
     * opening release chooses nothing; a press outside closes it). */
    draw(0);
    script = (const int[]){ K_DOWN, K_DOWN, '\n', 0 };
    assert(press(HIT_ROW + 0, BTN_RIGHT, 1, 10) == 'f' && selected == 0);
    draw(0);
    int col, row;
    hit_cell(HIT_ROW + 1, &col, &row);
    struct pointer_event chosen[] = {
        { .col = col + 10, .row = row, .button = BTN_RIGHT },
        { .col = col + 13, .row = row + 3 },
        { .col = col + 13, .row = row + 3, .button = BTN_LEFT, .pressed = 1 },
        { .col = col + 13, .row = row + 3, .button = BTN_LEFT },
    };
    events = chosen;
    script = (const int[]){ K_POINTER, K_POINTER, K_POINTER, K_POINTER, 0 };
    assert(press(HIT_ROW + 1, BTN_RIGHT, 1, 10) == 'k' && selected == 1);
    draw(0);
    struct pointer_event outside[] = { { .col = 70, .row = 20, .button = BTN_LEFT, .pressed = 1 } };
    events = outside;
    script = (const int[]){ K_POINTER, 0 };
    assert(press(HIT_ROW + 1, BTN_RIGHT, 1, 10) == -1);
    script = NULL;
    /* The wheel moves the selection a tile row, as Up/Down, kept on the list:
     * from alpha to Graphical Session, the first program under its title. */
    selected = 0;
    mouse = (struct pointer_event){ .wheel = -1 };
    assert(pointer_key() == -1 && selected == napps);
    mouse.wheel = 50;
    assert(pointer_key() == -1 && selected == 0);
    /* The buttons are their keys (the left button only); while a question
     * is asked, only its buttons. A motion is nothing. */
    draw(0);
    assert(press(button_hit('r'), BTN_LEFT, 1, 0) == 'r');
    assert(press(button_hit('r'), BTN_RIGHT, 1, 0) == 0);
    act(APP_STOP, 0);
    assert(confirming == CONF_STOP);
    draw(0);
    mouse = (struct pointer_event){ .col = 10, .row = 4, .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    assert(pointer_key() == 0 && selected == 0);
    hit_cell(button_hit('n'), &col, &row);
    mouse = (struct pointer_event){ .col = col, .row = row, .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    assert(ui_app_step(&home_app, K_POINTER, 0) == UI_APP_CONT && confirming == CONF_NONE);
    mouse = (struct pointer_event){ .col = 5, .row = 5 };
    assert(pointer_key() == 0 && stop_calls == 2);
    puts("Host UI pointer: rows, boxes, double clicks, row menus, the wheel and buttons passed.");
    test_cols = 160; test_rows = 35; selected = scroll = 0;
    draw(0);
    assert(grid_layout().columns == 5);
    int x0, y0, x1, y1;
    hit_cell(HIT_ROW, &x0, &y0); hit_cell(HIT_ROW + 1, &x1, &y1);
    assert(y0 == y1 && x1 > x0);
    hit_cell(HIT_ROW + napps, &x1, &y1);
    assert(y1 > y0 && x1 == x0); /* Graphical Session is first in Programs. */
    assert(strstr(canvas[y0 + 1], "running") && strstr(canvas[y0 + 1], "MiB"));
    move_selection(K_RIGHT); assert(selected == 1);
    move_selection(K_DOWN); assert(selected == napps + 1); /* beta's column among the programs */
    move_selection(K_UP); assert(selected == 1);
    move_selection(K_LEFT); assert(selected == 0);
    selected = napps + 2; /* term: Down same column, to power off */
    move_selection(K_DOWN); assert(selected == napps + nentries + 1);
    move_selection(K_UP); assert(selected == napps + 2);
    selected = 0;
    assert(press(HIT_ROW + 1, BTN_LEFT, 1, 2) == ' ' && selected == 1);
    test_cols = 110; draw(0); assert(grid_layout().columns == 4);
    test_cols = 24; test_rows = 12; selected = scroll = 0;
    draw(0); assert(grid_layout().columns == 1);
    move_selection(K_EOL); draw(0);
    hit_cell(HIT_ROW + napps + nentries + 1, &x0, &y0);
    assert(x0 >= 0 && x0 < test_cols && y0 < test_rows - FOOTER_ROWS);
    puts("PASS responsive home grid: five/four/one columns, state and memory retained, two-dimensional navigation");
    test_cols = 54; test_rows = 9; selected = scroll = 0;
    screen_extended(1);
    draw(0);
    assert(output_scroll[0] == 0 && output_scroll[1] == 0 && output_scroll[2] == 0);
    for (int i = 0; i < 3; i++) {
        screen_output_select(i);
        hit_cell(HIT_ROW, &x0, &y0);
        assert(ui_hit_at(x0, y0) == HIT_ROW);
        mouse = (struct pointer_event){ .output=i, .col=x0+5, .row=y0, .button=BTN_LEFT, .pressed=1, .clicks=2 };
        assert(pointer_key() == '\n' && selected == 0 && home_output == i);
        draw(0);
        assert(home_output == i && screen_output_current() == i);
    }
    selected = napps + 1;
    draw(0);
    /* files and Graphical Session share the first programs row of the two-column grid. */
    for (int i = 0; i < 3; i++) assert(output_scroll[i] == 2);
    screen_output_select(1);
    hit_cell(HIT_ROW + 2, &x1, &y1);
    mouse = (struct pointer_event){ .output=1, .col=x1+5, .row=y1, .button=BTN_LEFT, .pressed=1, .clicks=2 };
    assert(pointer_key() == '\n' && selected == 2 && home_output == 1);
    draw(0);
    /* Focus can go away while dragging text, including when an output disappears. */
    int msg_row = home_app.layout.notice.row;
    snprintf(copied[1], sizeof copied[1], "previous primary selection");
    int cancelled_outputs[] = { 0, screen_output_count() };
    for (size_t i = 0; i < sizeof cancelled_outputs / sizeof *cancelled_outputs; i++) {
        mouse = (struct pointer_event){ .output = 1, .col = 1, .row = msg_row,
                                        .button = BTN_LEFT, .pressed = 1, .buttons = 1 };
        assert(pointer_key() == -1 && textsel_active());
        mouse = (struct pointer_event){ .output = cancelled_outputs[i], .col = 8, .row = msg_row,
                                        .button = BTN_LEFT, .cancelled = 1 };
        assert(pointer_key() == -1 && !textsel_active());
        assert(home_output == 1 && screen_output_current() == 1 && selected == 2);
        assert(strcmp(copied[1], "previous primary selection") == 0);
    }
    puts("PASS home focus loss: cancelled text drag does not copy or change outputs");
    /* A menu opened on one output: a press at its cells on another closes it
     * and chooses nothing; on its own output the same press chooses. */
    selected = napps + 2; /* term, whose menu includes Close */
    draw(0);
    hit_cell(HIT_ROW + selected, &x1, &y1);
    struct pointer_event elsewhere[] = {
        { .output = 1, .col = x1 + 5, .row = y1, .button = BTN_RIGHT },
        { .output = 0, .col = x1 + 7, .row = y1 + 1 },
        { .output = 0, .col = x1 + 7, .row = y1 + 1, .button = BTN_LEFT, .pressed = 1 },
        { .output = 0, .col = x1 + 7, .row = y1 + 1, .button = BTN_LEFT },
    };
    events = elsewhere;
    script = (const int[]){ K_POINTER, K_POINTER, K_POINTER, K_POINTER, 0 };
    mouse = (struct pointer_event){ .output = 1, .col = x1 + 5, .row = y1, .button = BTN_RIGHT, .pressed = 1 };
    assert(pointer_key() == -1 && selected == napps + 2 && *script == K_POINTER); /* the release never read */
    struct pointer_event here[] = {
        { .output = 1, .col = x1 + 5, .row = y1, .button = BTN_RIGHT },
        { .output = 1, .col = x1 + 7, .row = y1 + 1 },
        { .output = 1, .col = x1 + 7, .row = y1 + 1, .button = BTN_LEFT, .pressed = 1 },
        { .output = 1, .col = x1 + 7, .row = y1 + 1, .button = BTN_LEFT },
    };
    events = here;
    script = (const int[]){ K_POINTER, K_POINTER, K_POINTER, K_POINTER, 0 };
    mouse = (struct pointer_event){ .output = 1, .col = x1 + 5, .row = y1, .button = BTN_RIGHT, .pressed = 1 };
    assert(pointer_key() == 'k' && selected == napps + 2 && !*script);
    script = NULL;
    puts("PASS extended menu: a press on another output closes it and chooses nothing");
    test_cols = 160; test_rows = 35; selected = napps + 2; scroll = 0;
    memset(output_scroll, 0, sizeof output_scroll);
    draw(0);
    /* The first output can hold the entire list: the other two must still
     * offer every program and keep their activation's connector. Graphical
     * Session uses the dedicated request from any output. */
    for (int i = 0; i < 3; i++) {
        screen_output_select(i);
        hit_cell(HIT_ROW + napps, &x0, &y0);
        mouse = (struct pointer_event){ .output=i, .col=x0+5, .row=y0, .button=BTN_LEFT, .pressed=1, .clicks=2 };
        assert(pointer_key() == '\n' && selected == napps);
        int before = desktop_opens, task_before = opens;
        open_entry(0);
        assert(desktop_opens == before + 1 && opens == task_before && home_output == i);
        hit_cell(HIT_ROW + napps + 2, &x0, &y0);
        mouse = (struct pointer_event){ .output=i, .col=x0+5, .row=y0, .button=BTN_LEFT, .pressed=1, .clicks=2 };
        assert(pointer_key() == '\n' && selected == napps + 2);
        draw(0);
        open_entry(2);
        assert(strcmp(opened_output, output_names[i]) == 0 && home_output == i);
        /* Motion and the common Open button do not revert to output 0. */
        mouse = (struct pointer_event){ .output=i, .col=5, .row=2 };
        pointer_key();
        draw(0);
        hit_cell(button_hit('\n'), &x0, &y0);
        mouse = (struct pointer_event){ .output=i, .col=x0, .row=y0, .button=BTN_LEFT, .pressed=1, .clicks=1 };
        assert(pointer_key() == '\n');
        open_entry(2);
        assert(strcmp(opened_output, output_names[i]) == 0);
    }
    screen_extended(0);
    puts("PASS three-output home: every screen offers every program; double click, redraw and Open keep its connector");

    /* The system jobs: J lists them with their state and the selected one's
     * output; reboot and power off are refused while one runs or waits; K
     * asks first: Y stops a running one (confirmed to the queue), removes a
     * queued one; N leaves it; one that has ended is not asked about. */
    queue_rows[0] = (struct jobs_row){ .id = 4, .kind = "pkg-install", .state = "running", .status = -1,
                                       .from = "settings", .args = "tailscale" };
    queue_rows[1] = (struct jobs_row){ .id = 5, .kind = "repos-rank", .state = "queued", .status = -1,
                                       .position = 1, .from = "settings" };
    queue_rows[2] = (struct jobs_row){ .id = 3, .kind = "boot", .state = "failed", .status = 1, .position = -1,
                                       .from = "settings" };
    queue_n = 3;
    refresh();
    selected = 0;
    confirming = CONF_NONE;
    draw(0);
    assert(canvas_has("system jobs: 1 running, 1 waiting (J)"));
    int reboots_before = reboots, poweroffs_before = poweroffs;
    confirming = CONF_REBOOT;
    confirm_key('y');
    assert(reboots == reboots_before && strstr(last, "Reboot refused: 2 system jobs run or wait (job 4, pkg-install)"));
    confirming = CONF_POWEROFF;
    confirm_key('y');
    assert(poweroffs == poweroffs_before && strstr(last, "Power off refused"));
    page = HOME_JOBS;
    job_selected = 0;
    draw(0);
    assert(canvas_has("pkg-install") && canvas_has("tailscale  [settings]") && canvas_has("(1 before it)") &&
           canvas_has("(status 1)") && canvas_has("Output of job 4") && canvas_has("last line of 4"));
    confirm_job();
    assert(confirming == CONF_JOB && job_asked == 4 && job_asked_running);
    draw(0);
    assert(canvas_has("Y/N: Stop system job 4 while it runs?") && canvas_has("half-changed"));
    confirm_key('n');
    assert(confirming == CONF_NONE && cancels == 0 && strstr(last, "left as it is"));
    confirm_job();
    confirm_key('y');
    assert(cancels == 1 && cancel_id == 4 && cancel_confirmed == 1 && strstr(last, "System job 4: stopping."));
    job_selected = 1;
    confirm_job();
    assert(confirming == CONF_JOB && job_asked == 5 && !job_asked_running);
    confirm_key('y');
    assert(cancels == 2 && cancel_id == 5 && !cancel_confirmed && strstr(last, "removed from the queue"));
    queue_started = 1;
    confirm_job();
    confirm_key('y');
    assert(cancels == 3 && !cancel_confirmed && strstr(last, "started meanwhile: K again to stop it"));
    job_selected = 2;
    confirm_job();
    assert(confirming == CONF_NONE && cancels == 3 && strstr(last, "has ended"));
    draw(0);
    assert(press(HIT_JOB + 0, BTN_LEFT, 1, 2) == -1 && job_selected == 0);
    queue_n = 0;
    refresh();
    page = HOME_GRID;
    confirming = CONF_REBOOT;
    confirm_key('y');
    assert(reboots == reboots_before + 1);
    puts("PASS system jobs: listed with state and output; reboot and power off refused while one runs or waits; "
         "stopped or removed only after Y");

    /* Logs (L): on a host row with a failed container, L opens that failed
     * container's log; Tab toggles the filtered LOCachy system log; wheel/keys
     * scroll; Y copies the whole log and y on the grid copies the failure. */
    test_cols = 140; test_rows = 25;
    beta_failed = 1;
    refresh();
    selected = napps; /* host row ("files"), while beta has failed */
    char beta_log[320];
    snprintf(beta_log, sizeof beta_log, "%s/beta.log", fixture_dir);
    FILE *lf = fopen(beta_log, "we");
    assert(lf);
    for (int i = 1; i <= 25; i++) fprintf(lf, "beta log line %02d: Wayland display disconnected\n", i);
    fclose(lf);
    /* As klogctl(SYSLOG_ACTION_READ_ALL) gives them: the kernel's own lines with
     * facility 0 (<6>), lines written to /dev/kmsg by say() with the user
     * facility the kernel assigns them (<14>: LOG_USER, KERN_INFO). */
    klog_fixture = "<6>[   12.340000] usb 1-1: noise from kernel driver\n"
                   "<14>[   45.100000] seat: released in 52 ms (gestures 50 ms)\n"
                   "<14>[   45.105000] extdisplay: link down\n"
                   "<14>[   45.110000] init: ending locachy-seat to take the screens back\n";
    draw(0);
    assert(canvas_has("inspect /run/locachy/apps/beta.log") && canvas_has("L: logs"));
    copied[0][0] = '\0';
    copy_log(0);
    assert(strstr(copied[0], "inspect /run/locachy/apps/beta.log"));
    open_logs();
    assert(page == HOME_LOGS && !log_system && strcmp(log_name, "beta") == 0);
    draw(0);
    assert(canvas_has("beta.log") && canvas_has("beta log line 25") && !canvas_has("beta log line 01"));
    assert(canvas_has("Tab: system log") && canvas_has("Esc: back"));
    mouse = (struct pointer_event){ .wheel = 2 };
    assert(pointer_key() == -1 && log_from == 5);
    draw(0);
    assert(canvas_has("beta log line 20") && !canvas_has("beta log line 25"));
    copied[0][0] = '\0';
    copy_log(1);
    assert(strstr(copied[0], "beta log line 01") && strstr(copied[0], "beta log line 25"));
    /* Tab switches to the system log (LOCachy lines kept, unrelated driver noise skipped). */
    home_on_event(&home_app, UI_APP_EV_KEY, 0, '\t', 0, NULL, NULL);
    draw(0);
    assert(log_system && log_from == 0 && canvas_has("Log: system log") && canvas_has("Tab: container log") &&
           canvas_has("init: ending locachy-seat") && canvas_has("extdisplay: link down") &&
           !canvas_has("usb 1-1: noise"));
    copied[0][0] = '\0';
    copy_log(1);
    assert(strstr(copied[0], "seat: released in 52 ms") && !strstr(copied[0], "usb 1-1: noise") &&
           !strstr(copied[0], "beta log line"));
    /* Tab again, and L twice (closed, opened): the container's own lines only. */
    static const int again[] = { '\t', 'l', 'l' };
    for (size_t i = 0; i < sizeof again / sizeof *again; i++) {
        home_on_event(&home_app, UI_APP_EV_KEY, 0, again[i], 0, NULL, NULL);
        assert(page == (i == 1 ? HOME_GRID : HOME_LOGS) && !log_system);
        if (page == HOME_GRID) continue;
        draw(0);
        assert(canvas_has("beta log line 25") && !canvas_has("init: ending locachy-seat"));
        copied[0][0] = '\0';
        copy_log(1);
        assert(strstr(copied[0], "beta log line 01") && !strstr(copied[0], "seat: released in 52 ms"));
    }
    /* Its Esc button goes back as the key does (raw pointer events reach home_on_event). */
    draw(0);
    assert(press(button_hit(27), BTN_LEFT, 1, 0) == 27);
    home_on_event(&home_app, UI_APP_EV_POINTER, 0, 0, 0, NULL, NULL);
    assert(page == HOME_GRID);
    open_logs();
    assert(page == HOME_LOGS);
    open_logs();
    assert(page == HOME_GRID);
    unlink(beta_log);
    puts("PASS home logs (L): failed container log and filtered system log, scroll and copy");

    /* A failed host program shows its last nonblank line without CSI codes. */
    use_rc((const char *const[]){ "program_gaming", "/usr/local/lib/locachy/gaming-session", NULL });
    load();
    assert(nentries == 3 && !strcmp(entries[2].name, "gaming"));
    snprintf(gaming_log_path, sizeof gaming_log_path, "%s/host-gaming.log", fixture_dir);
    static const struct { const char *log, *notice; } exit_cases[] = {
        { "startup\n \t\x1b[31mGame\tfailed\x1b[0m \r\n\x1b[0m \t\n\n",
          "gaming exited (5): Game failed (press L for logs)" },
        { "startup\r\x1b[31mPending failure\x1b[0m", "gaming exited (5): Pending failure (press L for logs)" },
        { "\n\x1b[0m \t\r\n", "gaming exited (5); press L for logs." },
        { NULL, "gaming exited (5); press L for logs." },
    };
    selected = napps + 2;
    open_reply = "ended gaming 5";
    for (size_t i = 0; i < sizeof exit_cases / sizeof *exit_cases; i++) {
        if (exit_cases[i].log) {
            lf = fopen(gaming_log_path, "we");
            assert(lf && fputs(exit_cases[i].log, lf) >= 0 && fclose(lf) == 0);
        } else assert(unlink(gaming_log_path) == 0);
        open_entry(2);
        assert(!strcmp(action_error, exit_cases[i].notice));
    }
    open_reply = NULL;
    action_error[0] = '\0';
    puts("PASS home program exit: last nonblank log detail, or exit status when no detail is available");

    /* Two entries with one program are told apart by their whole command, as
     * process 1 names its tasks. */
    use_rc((const char *const[]){ "program_extdisplay", "/usr/local/bin/extdisplay",
                                  "program_sendscreen", "/usr/local/bin/extdisplay --send", NULL });
    load();
    assert(nentries == 4 && !strcmp(entries[2].name, "extdisplay") && !strcmp(entries[3].name, "sendscreen"));
    snprintf(tasks, sizeof tasks, "/usr/local/bin/extdisplay --send: waits behind\n");
    page = HOME_GRID; selected = napps + 3; test_cols = 120; test_rows = 40;
    draw(0);
    hit_cell(HIT_ROW + napps + 2, &x0, &y0);
    hit_cell(HIT_ROW + napps + 3, &x1, &y1);
    assert(!strncmp(&canvas[y0 + 1][x0 + 1], "not running", 11) && !strncmp(&canvas[y1 + 1][x1 + 1], "waits behind", 12));
    open_entry(3);
    assert(!strcmp(opened_task, "/usr/local/bin/extdisplay --send"));
    open_entry(2);
    assert(!strcmp(opened_task, "/usr/local/bin/extdisplay"));
    tasks[0] = '\0';
    puts("PASS two modes of one program: two tiles, each with its own state and command");

    /* Sections: Containers, Programs, System and hardware, each under a title
     * that has no hit and is never selected. program_sections places
     * rc.conf's programs: Graphical Session and files first, rc.conf's order
     * kept in a section; but overrides for the built-ins are not listed. */
    static const char *const sectioned[] = {
        "program_term", "/usr/local/bin/term /usr/local/lib/locachy/user-shell",
        "program_settings", "/usr/local/bin/settings",
        "program_desktop", "/usr/bin/labwc",
        "program_graphical-session", "/usr/bin/labwc",
        "program_network", "/usr/local/bin/term /usr/bin/nmtui",
        "program_packages", "/usr/local/bin/packages",
        "program_edit", "/usr/local/bin/edit",
        "program_firmware", "/usr/local/bin/firmware",
        "program_files", "/x",
        "program_bluetooth", "/usr/local/bin/term /usr/bin/bluetui",
        "program_mixer", "/usr/local/bin/mixer", NULL
    };
    static const char *const order[] = { "graphical-session", "files", "term", "edit", "settings",
                                         "network", "packages", "firmware", "bluetooth", "mixer" };
    const char *programs_title = section_titles[SECTION_PROGRAMS];
    const char *system_title = section_titles[SECTION_SYSTEM];
    const char *containers_title = section_titles[SECTION_CONTAINERS];
    beta_failed = 0;
    page = HOME_GRID;
    confirming = CONF_NONE;
    use_rc(sectioned);
    selected = 0;
    load();
    refresh();
    assert(nentries == 10 && entries[0].builtin == BUILTIN_DESKTOP);
    for (int i = 0; i < nentries; i++) {
        assert(strcmp(entries[i].name, order[i]) == 0);
        assert(entries[i].section == (i < 4 ? SECTION_PROGRAMS : SECTION_SYSTEM));
    }
    int sys = napps + 4, last_pos = napps + nentries + 1;
    test_cols = 80; test_rows = 22; scroll = 0; /* short enough that the last tile scrolls the list */
    memset(canvas, 0, sizeof canvas);
    draw(0);
    int row_c = title_row(containers_title), row_p = title_row(programs_title), row_s = title_row(system_title);
    assert(row_c == 2 && row_p > row_c && row_s > row_p && canvas_has("state, RAM / swap MiB"));
    hit_cell(HIT_ROW + 0, &x0, &y0); assert(y0 == row_c + 1);
    hit_cell(HIT_ROW + napps, &x0, &y0); assert(y0 == row_p + 1 && x0 == 1);
    hit_cell(HIT_ROW + sys, &x0, &y0); assert(y0 == row_s + 1 && x0 == 1 && canvas_has("settings"));
    /* Keys across titles (3 columns): Up/Down stay in the grid column, skipping
     * shorter rows whose cell in that column is empty, and never drift sideways
     * at the top or bottom row; Left/Right step sequentially across every item. */
    selected = napps + 2; /* term, row 1 col 2 (3-item row, followed by 1-item row, then 3-item row) */
    move_selection(K_DOWN); assert(selected == sys + 2); /* skips edit (col 0 only) -> packages (col 2) */
    move_selection(K_UP); assert(selected == napps + 2); /* skips edit -> back to term (col 2) */
    /* Up into a shorter top row (only 2 containers) falls back to its last item
     * while remembering col 2 so Down returns straight to term; Up at top row stays put. */
    move_selection(K_UP); assert(selected == 1); /* beta (row 0, col 1), sticky col 2 */
    move_selection(K_UP); assert(selected == 1); /* top row: never jumps sideways to col 0 */
    move_selection(K_DOWN); assert(selected == napps + 2); /* sticky col 2 restores term */
    /* Left/Right still visit short rows and clear sticky col. */
    selected = napps + 3; /* edit (row 2, col 0) */
    move_selection(K_DOWN); assert(selected == sys); /* settings, col 0 */
    move_selection(K_UP); assert(selected == napps + 3);
    move_selection(K_RIGHT); assert(selected == sys);
    move_selection(K_LEFT); assert(selected == napps + 3);
    selected = napps;
    move_selection(K_UP); assert(selected == 0);
    selected = 1; /* row 0, col 1 */
    move_selection(K_DOWN); assert(selected == napps + 1); /* row 1, col 1 */
    move_selection(K_PGDN); assert(selected == last_pos); /* last row (reboot, power off), still col 1 */
    move_selection(K_DOWN); assert(selected == last_pos); /* bottom row: never jumps sideways */
    move_selection(K_PGUP); assert(selected == 1); /* page back to row 0, col 1 */
    /* Exact 3-item, 2-item, 3-item row test (add view so Programs has 5 entries = 3 + 2). */
    {
        static const char *const three_two_three[] = {
            "program_term", "/usr/local/bin/term",
            "program_view", "/usr/local/bin/view",
            "program_edit", "/usr/local/bin/edit",
            "program_settings", "/usr/local/bin/settings",
            "program_packages", "/usr/local/bin/packages",
            "program_network", "/usr/local/bin/term /usr/bin/nmtui",
            NULL
        };
        use_rc(three_two_three);
        load();
        int p0 = napps, s0 = napps + 5;
        /* Programs: [desktop, files, term] (3), [view, edit] (2); System: [settings, packages, network] (3), [reboot, power off] (2). */
        selected = p0 + 2; /* term: 3rd item of first 3-item row */
        move_selection(K_DOWN); assert(selected == s0 + 2); /* network: directly to 3rd item of next 3-item row */
        move_selection(K_UP); assert(selected == p0 + 2); /* back to term */
        move_selection(K_DOWN); assert(selected == s0 + 2);
        /* Down from network (col 2) into trailing 2-item row [reboot, power off] lands on power off, Up restores network. */
        move_selection(K_DOWN); assert(selected == s0 + 4);
        move_selection(K_UP); assert(selected == s0 + 2);
        /* Bottom-left (reboot, col 0) pressing Down stays on reboot. */
        selected = s0 + 3;
        move_selection(K_DOWN); assert(selected == s0 + 3);
        use_rc(sectioned);
        load();
    }
    move_selection(K_EOL); assert(selected == last_pos);
    draw(0);
    hit_cell(HIT_ROW + last_pos, &x0, &y0);
    assert(scroll > 0 && y0 + 1 < test_rows - FOOTER_ROWS && title_row(containers_title) < 0);
    move_selection(K_BOL); assert(selected == 0);
    draw(0);
    assert(scroll == 0 && title_row(containers_title) == 2);
    /* The mouse on the scrolled list: a press selects what it hits. */
    selected = last_pos; draw(0);
    hit_cell(HIT_ROW + sys + 2, &x0, &y0);
    assert(press(HIT_ROW + sys + 2, BTN_LEFT, 2, 4) == '\n' && selected == sys + 2);
    /* The selection keeps its name across load, with programs gone or added,
     * and its place across the 500 ms refresh, with a container added. */
    static const char *const fewer[] = {
        "program_firmware", "/usr/local/bin/firmware", "program_term", "/usr/local/bin/term",
        "program_bluetooth", "/usr/local/bin/term /usr/bin/bluetui", NULL
    };
    selected = sys + 3; /* firmware */
    use_rc(fewer);
    load();
    assert(nentries == 5 && strcmp(entries[selected - napps].name, "firmware") == 0);
    gamma_listed = 1;
    refresh();
    assert(napps == 3 && strcmp(entries[selected - napps].name, "firmware") == 0);
    use_rc(sectioned);
    load();
    assert(strcmp(entries[selected - napps].name, "firmware") == 0);
    selected = napps + nentries + 1;
    use_rc(fewer);
    load();
    assert(selected == napps + nentries + 1); /* power off stays power off */
    selected = napps + nentries;
    use_rc(sectioned);
    load();
    assert(selected == napps + nentries); /* reboot stays reboot */
    gamma_listed = 0;
    refresh();
    sys = napps + 4;
    last_pos = napps + nentries + 1;
    /* Small screens, 24x12 and 54x11 cells (the grid tests' sizes) and 48x12
     * and 36x12: every position comes into view by keys, and a section's
     * first tile row shows its title above it. */
    static const int sizes[][2] = { { 24, 12 }, { 54, 11 }, { 48, 12 }, { 36, 12 } };
    for (size_t z = 0; z < sizeof sizes / sizeof sizes[0]; z++) {
        test_cols = sizes[z][0]; test_rows = sizes[z][1];
        selected = scroll = 0;
        int columns = grid_layout().columns;
        for (int step = 0; step < 2; step++) {
            for (int n = 0; n <= last_pos; n++) {
                int pos = step == 0 ? n : last_pos - n;
                assert(selected == pos);
                memset(canvas, 0, sizeof canvas);
                draw(0);
                hit_cell(HIT_ROW + pos, &x0, &y0);
                assert(y0 >= 2 && y0 + 1 < test_rows - FOOTER_ROWS);
                const char *title = pos < napps ? containers_title : pos < sys ? programs_title : system_title;
                int first = pos < napps ? 0 : pos < sys ? napps : sys;
                if (pos - first < columns) assert(title_row(title) == y0 - 1);
                move_selection(step == 0 ? K_RIGHT : K_LEFT);
            }
            assert(selected == (step == 0 ? last_pos : 0));
            selected = step == 0 ? last_pos : 0;
        }
        /* Down from the first position visits every tile row in turn, in the
         * first column, and stays on the bottom-left tile instead of drifting sideways. */
        struct grid g = grid_layout();
        selected = 0;
        int bottom_left = 0;
        for (int r = 0; r < g.rows; r++) {
            int tile_row, column, at;
            grid_place(&g, selected, &tile_row, &column, &at);
            assert(tile_row == r && column == 0);
            bottom_left = selected;
            move_selection(K_DOWN);
        }
        assert(selected == bottom_left);
    }
    selected = sys; /* settings, a host program: K asks to close */
    act(APP_STOP, 0);
    assert(confirming == CONF_PROGRAM && strcmp(entries[stop_program].name, "settings") == 0);
    confirm_key('n');
    selected = 0;
    test_cols = 140; test_rows = 25; /* the footer's buttons all fit */
    draw(0);
    assert(press(button_hit('j'), BTN_LEFT, 1, 0) == 'j' && press(button_hit('l'), BTN_LEFT, 1, 0) == 'l' &&
           press(button_hit('k'), BTN_LEFT, 1, 0) == 'k');
    use_rc(default_settings);
    load();
    puts("PASS home sections: Containers, Programs, System and hardware titled, never selected; keys, mouse, "
         "scrolling and names across load at the smallest screens");

    /* A program another asked home to run by name (the top bar's launcher:
     * view, settings, mixer full screen): one of home's entries (rc.conf's
     * program_NAME, read again) runs as Enter runs it, its command rc.conf's,
     * the request taken. Built-ins, desktop, an unlisted name, and anything
     * not a name run nothing. A folder asked for meanwhile is shown
     * after the program. */
    static const char *const launched[] = {
        "program_view", "/usr/local/bin/view", "program_settings", "/usr/local/bin/settings",
        "program_mixer", "/usr/local/bin/mixer", "program_desktop", "/usr/bin/labwc",
        "program_graphical-session", "/usr/bin/labwc", NULL
    };
    static const char *const runs[][2] = {
        { "view", "/usr/local/bin/view" }, { "settings", "/usr/local/bin/settings" },
        { "mixer", "/usr/local/bin/mixer" },
    };
    use_rc(launched); /* rc.conf changed while home was away: run_requested reads it */
    selected = 0;
    confirming = CONF_NONE;
    assert(run_requested(1) == 0);
    for (int k = 0; k < 3; k++) {
        int before = opens, views = files_views;
        snprintf(program_asked, sizeof program_asked, "%s", runs[k][0]);
        assert(run_requested(1) == 1 && !program_asked[0] && opens == before + 1 && files_views == views);
        assert(strcmp(opened_task, runs[k][1]) == 0 && strstr(last, "shown"));
    }
    static const char *const refused[] = { "files", "desktop", "graphical-session", "shell", "../settings", "settings /x" };
    for (size_t k = 0; k < sizeof refused / sizeof refused[0]; k++) {
        int before = opens, desktop_before = desktop_opens;
        snprintf(program_asked, sizeof program_asked, "%s", refused[k]);
        assert(run_requested(1) == 1 && !program_asked[0] && opens == before && desktop_opens == desktop_before);
        assert(strstr(last, "There is no program") && !strstr(last, "/x") && !strstr(last, ".."));
    }
    int before = opens, views = files_views;
    snprintf(program_asked, sizeof program_asked, "settings");
    folder_asked = 1;
    assert(run_requested(1) == 1 && opens == before + 1 && files_views == views + 1 && !program_asked[0]);
    folder_asked = 0;
    /* Desktop power items use reserved names, never arbitrary program names,
     * and only open the same Y/N prompt as selecting power in home. */
    static const char *const power_collision[] = {
        "program_reboot", "/usr/local/bin/note",
        "program_poweroff", "/usr/local/bin/note", NULL
    };
    use_rc(power_collision);
    int rb = reboots, po = poweroffs;
    before = opens;
    snprintf(program_asked, sizeof program_asked, "%s", HOME_REQUEST_REBOOT);
    assert(run_requested(1) && confirming == CONF_REBOOT && selected == napps + nentries &&
           opens == before && reboots == rb && poweroffs == po);
    confirm_key('\n'); /* launcher Enter must not authorize reboot */
    assert(confirming == CONF_NONE && reboots == rb && poweroffs == po);
    snprintf(program_asked, sizeof program_asked, "%s", HOME_REQUEST_POWEROFF);
    assert(run_requested(1) && confirming == CONF_POWEROFF && selected == napps + nentries + 1 &&
           opens == before && reboots == rb && poweroffs == po);
    confirm_key('n');
    assert(confirming == CONF_NONE && reboots == rb && poweroffs == po);
    snprintf(program_asked, sizeof program_asked, "reboot");
    assert(run_requested(1) && confirming == CONF_NONE && opens == before + 1 &&
           !strcmp(opened_task, "/usr/local/bin/note") && reboots == rb && poweroffs == po);
    use_rc(default_settings);
    load();
    puts("PASS reserved desktop power requests only open home Y/N prompts; Enter/N cancel and ordinary program names do not collide");
    puts("PASS a program asked for by name runs from home's own list as Enter runs it (view, settings, mixer); "
         "files, desktop, unlisted names and paths run nothing; a folder asked for meanwhile follows");

    /* A Tor container (network="1" and tor="1") while service_tor is off:
     * Enter and R warn first (CONF_OWN_TOR), N/Esc cancels, Y/Enter starts
     * with open-own-tor / start-own-tor; with service_tor on, no warning. */
    char alpha_conf[320];
    snprintf(alpha_conf, sizeof alpha_conf, "%s/alpha.conf", fixture_dir);
    FILE *cf = fopen(alpha_conf, "w");
    /* The capability is the preset's own_tor="1" (base/include/own-tor.h). */
    assert(cf && fputs("package=\"tor-browser-bin\"\ncommand=\"/usr/bin/tor-browser\"\nnetwork=\"1\"\ntor=\"1\"\n"
                       "own_tor=\"1\"\n", cf) >= 0 &&
           fclose(cf) == 0);
    running = 0;
    refresh();
    selected = 0;
    assert(!act(APP_OPEN, 0) && confirming == CONF_OWN_TOR);
    confirm_key('n');
    assert(confirming == CONF_NONE && own_tor_open_calls == 0);
    assert(!act(APP_OPEN, 0) && confirming == CONF_OWN_TOR);
    confirm_key('\n');
    assert(confirming == CONF_NONE && own_tor_open_calls == 1);
    act(APP_START, 0);
    assert(confirming == CONF_OWN_TOR);
    confirm_key('y');
    assert(confirming == CONF_NONE && own_tor_start_calls == 1);
    ui_app_step(&home_app, ' ', 0);
    selected = 1;
    ui_app_step(&home_app, ' ', 0);
    assert(nmarked == 2);
    int regular_before = start_calls, own_before = own_tor_start_calls;
    act(APP_START, 0);
    assert(confirming == CONF_OWN_TOR && nstop == 2 && own_tor_count == 1);
    apps[0].marked = apps[1].marked = nmarked = 0;
    selected = 1;
    confirm_key('y');
    assert(confirming == CONF_NONE && own_tor_count == 0 &&
           own_tor_start_calls == own_before + 1 && start_calls == regular_before + 1);
    puts("PASS mixed Tor confirmation keeps its original targets and preserves ordinary resume actions");
    selected = 0;
    static const char *const tor_on_rc[] = { "service_tor", "/usr/local/lib/locachy/tor-client", NULL };
    use_rc(tor_on_rc);
    assert(act(APP_OPEN, 0) && confirming == CONF_NONE);
    use_rc(default_settings);
    unlink(alpha_conf);
    puts("PASS Tor container with service_tor off warns in home and sends open-own-tor / start-own-tor on Y or Enter");

    /* An update taking effect: process 1's state file as home shows it, a
     * second header line with the pending step and what it waits for; none
     * when there is no file or it is idle; a garbled one said to be unknown. */
    static const struct { const char *file, *line; } updates[] = {
        { NULL, "" },
        { "state=idle\nrestarted=\nblockers=\n", "" },
        { "state=services\nrestarted=network,udev\nstale_programs=foot,,firefox\n",
          "Update: services restarted (network, udev). Still on the old version until reopened: foot, firefox." },
        { "state=services\nrestarted=\nstale_programs=foot\n", "Update: still on the old version until reopened: foot." },
        { "state=waiting_init\nblockers=job:pkg-apply,handover:extdisplay,lock:starting\n",
          "Update: process 1 is replaced in place once these end; nothing closes. Waiting for: system job pkg-apply, "
          "screen handover (extdisplay), lock screen (starting)." },
        { "state=waiting_init\nblockers=\n", "Update: process 1 is replaced in place; nothing closes." },
        { "# process 1's\nstate=waiting_restart\nkernel=6.14.2 6.14.3\nrestart_why=kernel\nmethod=kexec\nmethod_reason=\n"
          "blockers=program:foot,container:firefox,ssh:nyz,compute:env-dev,tunnel:x\nfuture_key=ignored\n",
          "Update: kernel 6.14.3 installed (running 6.14.2); a fast switch once nothing of yours is open. Waiting for: "
          "program foot, container firefox, SSH session (nyz), compute environment env-dev, tunnel:x." },
        { "state=waiting_restart\nrestart_why=service:session_bus\nmethod=reboot\n"
          "method_reason=the disk unlocks through the TPM with PCR 11\nblockers=\n",
          "Update: service session_bus changed (it does not restart while you work); a full restart (the disk unlocks "
          "through the TPM with PCR 11) as soon as nothing of yours is open." },
        { "state=swapping\nkernel=6.14.2 6.14.3\nrestart_why=kernel\nmethod=kexec\n", "Update: restarting now, by a fast switch." },
        { "state=swapping\n", "Update: replacing process 1 in place now; nothing closes." },
        { "state=failed\nerror=re-exec check failed: exit 139\n", "Update failed: re-exec check failed: exit 139" },
        { "state=failed\nerror=\n", "Update failed; no reason was recorded." },
        { "state=later\n", "Update state unknown: \"later\" is not a state this version knows." },
        { "garbled \x01 bytes\nno equals sign\n", "Update state unknown: its file has no state line or cannot be read." },
    };
    snprintf(update_state_path, sizeof update_state_path, "%s/update-state", fixture_dir);
    test_cols = 250; test_rows = 25; selected = scroll = 0; page = HOME_GRID;
    for (size_t i = 0; i < sizeof updates / sizeof *updates; i++) {
        unlink(update_state_path);
        if (updates[i].file) {
            FILE *uf = fopen(update_state_path, "w");
            assert(uf && fputs(updates[i].file, uf) >= 0 && fclose(uf) == 0);
        }
        refresh();
        if (strcmp(update_line, updates[i].line)) {
            printf("FAIL home update line %zu: got \"%s\", expected \"%s\"\n", i, update_line, updates[i].line);
            return 1;
        }
        draw(0);
        int header = -1;
        for (int r = 0; r < test_rows && header < 0; r++) if (strstr(canvas[r], "marked (operation targets only)")) header = r;
        assert(header >= 0 && home_app.header_rows == (updates[i].line[0] ? 2 : 1));
        assert(updates[i].line[0] ? strstr(canvas[header + 1], updates[i].line) != NULL : !canvas_has("Update"));
        int col, row;
        hit_cell(HIT_ROW, &col, &row); /* the grid is still there, below the header */
        assert(row > header + (updates[i].line[0] ? 1 : 0));
    }
    puts("PASS home update line: none without a file or idle; services, waiting_init, waiting_restart, swapping, "
         "failed with their names and blockers as words; an unknown state or a garbled file said so");
    static const char *const manual_rc[] = {
        "program_term", "/usr/local/bin/term", "program_network", "/usr/local/bin/term /usr/bin/nmtui",
        "update_apply", "services", NULL
    };
    use_rc(manual_rc);
    FILE *uf = fopen(update_state_path, "w");
    assert(uf && fputs("state=waiting_restart\nkernel=6.14.2 6.14.3\nrestart_why=kernel\nmethod=kexec\n"
                       "blockers=program:foot\n", uf) >= 0 && fclose(uf) == 0);
    refresh();
    assert(!strcmp(update_line, "Update: kernel 6.14.3 installed (running 6.14.2); it takes effect when you restart "
                                "(automatic restart is off: Settings, Software Update)."));
    uf = fopen(update_state_path, "w");
    assert(uf && fputs("state=waiting_init\nblockers=job:pkg-apply\n", uf) >= 0 && fclose(uf) == 0);
    refresh();
    assert(!strcmp(update_line, "Update: a new process 1 is installed; it takes effect when you restart "
                                "(automatic restart is off: Settings, Software Update)."));
    use_rc(default_settings);
    refresh();
    assert(strstr(update_line, "Update: process 1 is replaced in place once these end") == update_line);
    unlink(update_state_path);
    refresh();
    assert(!update_line[0]);
    puts("PASS home update line: with update_apply=\"services\" the pending process 1 or kernel waits for a restart by hand");
    free(apps);
    free(app_data);
    return 0;
}
