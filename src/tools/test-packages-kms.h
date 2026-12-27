/* packages' actual drawing and modal loops on the VKMS lease. Only keyboard
 * events and package metadata are supplied here; screen.c draws and modesets.
 * pointer_last aborts: no pointer event is expected. */
#define main packages_main
#include "../progs/packages.c"
#undef main
#include "../base/ui-form.c"

void test_open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize)
{
    snprintf(home, hsize, "/home/tester");
    snprintf(dirs, dsize, "Documents Pictures");
}

/* files.c's browser: no folder is chosen here. */
int files_pick(const char *dir, const char *keep, const char *type, const char *what, char *out, size_t size)
{ (void)dir; (void)keep; (void)type; (void)what; (void)out; (void)size; abort(); }
int files_close_asked(void) { abort(); }

static int kms_keys[8], kms_key_at;
int test_key_get(void)
{
    CHECK(kms_key_at < (int)(sizeof kms_keys / sizeof kms_keys[0]));
    int key = kms_keys[kms_key_at++];
    if (key == K_SHOWN) {
        resized_width = 1280;
        resized_height = 720;
        int lease = dup(card);
        CHECK(lease >= 0 && screen_take(lease));
    }
    return key;
}
const struct pointer_event *test_pointer_last(void) { abort(); }

static void kms_ui_mode(int w, int h)
{
    resized_width = w;
    resized_height = h;
    int lease = dup(card);
    CHECK(lease >= 0 && screen_take(lease));
}
static int kms_has_hit(int target)
{
    for (int r = 0; r < screen_rows(); r++)
        for (int c = 0; c < screen_cols(); c++)
            if (ui_hit_at(c, r) == target) return 1;
    return 0;
}
static void packages_kms(void)
{
    uint32_t id;
    int lease = screen_lend_outputs((const char *[]){ outputs[1].name }, 1, &id);
    CHECK(lease >= 0 && id);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(card);
        card = -1;
        clear_outputs(-1);
        CHECK(screen_take(lease) && noutputs == 1);
        snprintf(resized_output, sizeof resized_output, "%s", outputs[0].name);
        nleaves = 2;
        installed = 1234;
        snprintf(leaves[0], sizeof leaves[0], "libraw");
        snprintf(leaves[1], sizeof leaves[1], "chmlib");
        page = HOST;
        ui_app_draw(&main_app);
        CHECK(ui_hit_at(2, screen_rows() - 2) == HIT_KEY + '/');
        int lit = 0;
        for (uint32_t y = drawing_surface->top + 4 * drawing_surface->glyph_h; y < drawing_surface->top + 5 * drawing_surface->glyph_h; y++) {
            for (uint32_t x = 2 * drawing_surface->glyph_w; x < 8 * drawing_surface->glyph_w; x++) lit += drawing_surface->pixels[(size_t)y * drawing_surface->width + x] == BG;
        }
        CHECK(lit > 0); /* libraw's actual font pixels on the selected row */
        verify_outputs(1);

        kms_keys[0] = 'a'; kms_keys[1] = K_SHOWN; kms_keys[2] = 'b'; kms_keys[3] = '\n';
        kms_key_at = 0;
        char draft[32] = "";
        CHECK(prompt("Packages:", draft, sizeof draft) && strcmp(draft, "ab") == 0);
        CHECK(drawing_surface->width == 1280 && drawing_surface->height == 720 && screen_cols() == 160 && screen_rows() == 44);
        CHECK(ui_hit_at(2, 42) == HIT_KEY + '/');
        verify_outputs(1);

        kms_ui_mode(1024, 768);
        ui_app_draw(&main_app);
        kms_keys[0] = K_SHOWN; kms_keys[1] = 'y'; kms_key_at = 0;
        CHECK(yes("Apply?"));
        CHECK(kms_has_hit(HIT_BTN_BASE + 0));
        verify_outputs(1);

        kms_ui_mode(1024, 768);
        struct form f = { .is_new = 1 };
        struct ui_field fields[UI_FORM_MAX_FIELDS];
        int n = pkg_form_rebuild(fields, UI_FORM_MAX_FIELDS, &f), found = 0;
        for (int i = 0; i < n; i++) if (fields[i].id == FID(F_ARGUMENTS, 0)) found = 1;
        CHECK(found);
        active_form = &f;
        kms_keys[0] = 'x'; kms_keys[1] = K_SHOWN; kms_keys[2] = 'y'; kms_keys[3] = '\n';
        kms_key_at = 0;
        CHECK(pkg_form_action(FID(F_ARGUMENTS, 0), '\n', 0, 0, &f) == 1 && strcmp(f.config.arguments, "xy") == 0);
        active_form = NULL;
        CHECK(drawing_surface->width == 1280 && drawing_surface->height == 720);
        verify_outputs(1);
        resized_scale = 1.5;
        int scaled = dup(card);
        CHECK(scaled >= 0 && screen_take(scaled));
        ui_app_draw(&main_app);
        say("packages scale: %.2f, font %ux%u, bar %u, cells %dx%d", drawing_surface->scale, drawing_surface->glyph_w, drawing_surface->glyph_h, drawing_surface->bar_h, drawing_surface->cols, drawing_surface->rows);
        CHECK(drawing_surface->width == 1280 && drawing_surface->height == 720 && drawing_surface->glyph_h == 28 && drawing_surface->bar_h == 42);
        CHECK(screen_cols() == 91 && screen_rows() == 25);
        CHECK(ui_hit_at(2, 23) == HIT_KEY + '/');
        verify_outputs(1);
        screen_release();
        _exit(0);
    }
    close(lease);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(screen_take_back(id) == 0);
    say("PASS packages on real KMS: resized page, input draft, confirmation hit map, container field and 1.5 scale");
}
