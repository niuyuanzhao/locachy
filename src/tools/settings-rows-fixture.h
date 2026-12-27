/* The settings suites' state, loaded by the program's own loaders (those
 * refresh_visible_settings, main and the network poll call): each row's just
 * before it is rendered, so a changed fixture shows in the next line or frame.
 * Included after progs/settings.c and the doubles. */
#ifndef SETTINGS_ROWS_FIXTURE_H
#define SETTINGS_ROWS_FIXTURE_H

static int fixture_live = 1; /* 0: frames as in the program, from what is loaded */

static void fixture_load(int idx)
{
    static int gpu_driver, ssh_host; /* once: a test then changes the choice, or the key, itself */
    const struct setting_row *r = setting_row_at(idx);
    const struct row_ref *ref = setting_ref(idx);
    int slot = ref ? ref->slot : 0;
    if (!r) return;
    job_progress_id = 0; /* the job's line now, not that of the last half second */
    switch (r->id) {
    case SR_BRI: refresh_brightness(); break;
    case SR_DISPLAY_CARD: case SR_EXTD_CARD: load_drm_cards(); break;
    case SR_GPU_DRIVER: case SR_GPU_GSP: if (!gpu_driver++) load_gpu_driver_status(); break;
    case SR_SSH_HOST: if (!ssh_host++) ssh_host_key(0); break;
    case SR_COMPUTE: case SR_COMPUTE_TB: case SR_COMPUTE_GPU:
    case SR_COMPUTE_STORAGE: case SR_COMPUTE_MANAGER: case SR_COMPUTE_SSH:
        if (!compute_snap.loaded) load_compute_status();
        break;
    case SR_WIN_STATUS: case SR_WIN_VM: case SR_WIN_BOOT_ONCE: case SR_WINMAINT_MODE:
    case SR_WIN_REBOOT: case SR_WIN_HEAL: winmaint_load_targets(); break;
    case SR_WINMAINT_CONF: load_vm_apps(); break;
    case SR_WINISO: case SR_WINISO_LANG: case SR_WINISO_CHECK: load_winiso_status(); break;
    case SR_CL_URL: case SR_CL_STATUS: load_static_text(ST_CLASH_HOST); break;
    case SR_RCLONE_CONFIG: load_static_text(ST_CLOUD); break;
    case SR_TK: load_static_text(ST_TERMINAL); break;
    case SR_TZ: load_static_text(ST_ZONE); break;
    case SR_APPS_CATALOG: load_static_text(ST_CATALOG); break;
    case SR_CPU_OPT: load_static_text(ST_CPU); load_static_text(ST_CPU_LEVEL); break;
    case SR_HOST: load_static_text(ST_HOSTNAME); break;
    case SR_BOOT_IMAGE: load_static_text(ST_BOOT_MADE); break;
    case SR_OPT: { const struct module *m = opt_module(slot); opt_cache[slot] = m && module_installed(m); break; }
    case SR_RULE: rule_label(slot, rule_labels[slot], sizeof rule_labels[slot]); break;
    default: break;
    }
    if (r->text_arg) r->text_arg(r->arg, 1); /* the network rows' status, as the poll asks for it */
}

static struct setting_span fixture_render(int idx, char *line, size_t size)
{
    fixture_load(idx);
    return setting_render(idx, line, size);
}

static void fixture_draw_row(int item, struct ui_rect area, int on, int focused, void *arg)
{
    if (fixture_live) fixture_load(entries[item].idx);
    draw_setting_row(item, area, on, focused, arg);
}

/* A whole new frame each time, its rows' state from fixture_draw_row. */
static void fixture_frame(struct ui_app *app, int cols, int rows, void *arg)
{
    if (fixture_live) {
        keyboards_dirty = entries_dirty = 1;
        static_text_dirty = opt_cache_dirty = rule_labels_dirty = 0;
    }
    settings_frame(app, cols, rows, arg);
}

__attribute__((constructor)) static void fixture_rows(void)
{
    settings_ui.draw_row = fixture_draw_row;
    settings_ui.on_frame = fixture_frame;
}

/* From here on a test's line of a row is one with its state loaded. */
#define setting_render fixture_render

#endif
