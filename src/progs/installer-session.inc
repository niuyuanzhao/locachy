/* A refreshed executable receives the choices through a sealed anonymous fd,
 * never a disk file, environment variable, command argument or log. Names,
 * not array indices, survive a module/catalog reorder between versions. */
/* Type, wire name, bounds and compatibility default shared by both directions. */
struct session_field {
    const char *key;
    size_t offset, size; /* zero size denotes an int; vocabularies encode it by name */
    const struct vocab *vocab;
    const char *fallback_text;
    int min, max, fallback, optional;
};
static const struct session_field session_fields[] = {
    { "lang", offsetof(struct choices, lang), .min = 0, .max = 1 },
    { "disk_mode", offsetof(struct choices, disk_mode), .min = WHOLE, .max = MOUNTED },
    { "swap_gib", offsetof(struct choices, swap_gib), .min = 0, .max = 1024 },
    { "encrypt", offsetof(struct choices, encrypt), .min = ENC_OFF, .max = ENC_TPM },
    { "hibernate", offsetof(struct choices, hibernate), .min = -1, .max = INT_MAX },
    { "boot_lock", offsetof(struct choices, boot_lock), .min = INT_MIN, .max = INT_MAX },
    { "ntp", offsetof(struct choices, ntp), .min = INT_MIN, .max = INT_MAX },
    { "ime", offsetof(struct choices, ime), .min = INT_MIN, .max = INT_MAX },
    { "machine", offsetof(struct choices, machine), .min = INT_MIN, .max = INT_MAX },
    { "level", offsetof(struct choices, level), .min = INT_MIN, .max = INT_MAX },
    { "rank", offsetof(struct choices, rank), .min = INT_MIN, .max = INT_MAX },
    { "copy_network", offsetof(struct choices, copy_network), .min = INT_MIN, .max = INT_MAX },
    { "secure_boot", offsetof(struct choices, secure_boot), .min = INT_MIN, .max = INT_MAX },
    { "secure_boot_microsoft", offsetof(struct choices, secure_boot_microsoft), .min = INT_MIN, .max = INT_MAX },
    { "lang_touched", offsetof(struct choices, lang_touched), .min = INT_MIN, .max = INT_MAX },
    { "modules_touched", offsetof(struct choices, modules_touched), .min = INT_MIN, .max = INT_MAX },
    { "containers_touched", offsetof(struct choices, containers_touched), .min = INT_MIN, .max = INT_MAX },
    { "ime_touched", offsetof(struct choices, ime_touched), .min = INT_MIN, .max = INT_MAX },
    { "array_encrypt", offsetof(struct choices, array_encrypt), .min = VENC_AUTO, .max = VENC_NONE, .fallback = VENC_AUTO, .optional = 1 },
    { "array_compute_storage", offsetof(struct choices, array_compute_storage), .min = 0, .max = 1, .fallback = 0, .optional = 1 },
    { "disk", offsetof(struct choices, disk), .size = sizeof c.disk },
    { "esp", offsetof(struct choices, esp), .size = sizeof c.esp },
    { "root", offsetof(struct choices, root), .size = sizeof c.root },
    { "swap", offsetof(struct choices, swap), .size = sizeof c.swap },
    { "passphrase", offsetof(struct choices, passphrase), .size = sizeof c.passphrase },
    { "password", offsetof(struct choices, password), .size = sizeof c.password },
    { "user", offsetof(struct choices, user), .size = sizeof c.user },
    { "full_name", offsetof(struct choices, full_name), .size = sizeof c.full_name },
    { "hostname", offsetof(struct choices, hostname), .size = sizeof c.hostname },
    { "keymap", offsetof(struct choices, keymap), .size = sizeof c.keymap },
    { "timezone", offsetof(struct choices, timezone), .size = sizeof c.timezone },
    { "cpu", offsetof(struct choices, cpu), .size = sizeof c.cpu },
    { "update_repo", offsetof(struct choices, update_repo), .size = sizeof c.update_repo },
    { "update_branch", offsetof(struct choices, update_branch), .size = sizeof c.update_branch },
    { "apps_repo", offsetof(struct choices, apps_repo), .size = sizeof c.apps_repo },
    { "apps_branch", offsetof(struct choices, apps_branch), .size = sizeof c.apps_branch },
    { "array_name", offsetof(struct choices, array_name), .size = sizeof c.array_name, .fallback_text = "pool" },
    { "winmaint_disk", offsetof(struct choices, winmaint_disk), .size = sizeof c.winmaint_disk, .fallback_text = "" },
    { "screen_rotation", offsetof(struct choices, screen_rotation), .size = sizeof c.screen_rotation, .fallback_text = "" },
    { "array_raid_name", offsetof(struct choices, array_raid), .vocab = &storage_raids, .optional = 1 },
    { "array_role_name", offsetof(struct choices, array_role), .vocab = &storage_roles, .optional = 1 },
};
static const struct session_field extra_fields[] = {
    { "action", offsetof(struct extra_disk, action), .min = EXTRA_ATTACH, .max = EXTRA_ARRAY },
    { "encrypt", offsetof(struct extra_disk, encrypt), .min = VENC_AUTO, .max = VENC_NONE },
    { "compute_storage", offsetof(struct extra_disk, compute_storage), .min = 0, .max = 1 },
    { "disk", offsetof(struct extra_disk, disk), .size = sizeof c.extra[0].disk },
    { "part", offsetof(struct extra_disk, part), .size = sizeof c.extra[0].part },
    { "name", offsetof(struct extra_disk, name), .size = sizeof c.extra[0].name },
    { "role_name", offsetof(struct extra_disk, role), .vocab = &storage_roles },
};

static const struct session_list {
    const char *key;
    const void *rows;
    const int *count;
    size_t stride, offset;
    int reject_nul;
} session_lists[] = {
    { "modules", modules, &nmodules, sizeof modules[0], offsetof(struct choices, module_on), 1 },
    { "containers", containers, &ncontainers, sizeof containers[0], offsetof(struct choices, container_on), 1 },
    { "repos", repo_names, &nrepos, sizeof repo_names[0], offsetof(struct choices, repo_on), 0 },
};

/* json-c owns both the parsed strings and, after serialization, its output
 * buffer. Erase both before releasing a document that may contain secrets. */
static void clear_session_json(struct json_object *value)
{
    if (!value) return;
    if (json_object_is_type(value, json_type_string)) {
        explicit_bzero((void *)json_object_get_string(value), (size_t)json_object_get_string_len(value));
    } else if (json_object_is_type(value, json_type_array)) {
        for (int i = 0; i < jlen(value); i++) clear_session_json(json_object_array_get_idx(value, (size_t)i));
    } else if (json_object_is_type(value, json_type_object)) {
        json_object_object_foreach(value, key, child) {
            (void)key;
            clear_session_json(child);
        }
    }
}

/* A NULL destination serializes; otherwise decode only into the staged value. */
static int session_fields_io(struct json_object *obj, const struct session_field *fields, size_t count,
                             const void *source, void *dest)
{
    for (size_t i = 0; i < count; i++) {
        const struct session_field *f = &fields[i];
        if (!dest) {
            const void *p = (const char *)source + f->offset;
            json_object_object_add(obj, f->key, f->size ? json_object_new_string(p) :
                f->vocab ? json_object_new_string(vocab_word(f->vocab, *(const int *)p)) :
                json_object_new_int(*(const int *)p));
            continue;
        }
        void *p = (char *)dest + f->offset;
        if (f->size || f->vocab) {
            const char *text = jobj_str_strict(obj, f->key);
            if (!jobj_get(obj, f->key)) text = f->vocab && f->optional ? f->vocab->def : f->fallback_text;
            if (!text) return -1;
            if (f->vocab) {
                int index = find_text(f->vocab->word, sizeof f->vocab->word[0], f->vocab->n, text);
                if (index < 0 && jobj_get(obj, f->key)) return -1;
                *(int *)p = index < 0 ? 0 : index;
            } else {
                if (strlen(text) >= f->size) return -1;
                base_copy_z(p, f->size, text);
            }
        } else {
            int64_t n = f->fallback;
            if ((!f->optional || jobj_get(obj, f->key)) && jobj_int_range(obj, f->key, f->min, f->max, &n) < 0)
                return -1;
            *(int *)p = (int)n;
        }
    }
    return 0;
}

static int session_fd(const char *action)
{
    struct json_object *state = json_object_new_object();
    json_object_object_add(state, "format", json_object_new_int(1));
    json_object_object_add(state, "action", json_object_new_string(action));
    json_object_object_add(state, "ui_lang", json_object_new_int(ui_lang));
    json_object_object_add(state, "recovered", json_object_new_boolean(recovered_installation));
    session_fields_io(state, session_fields, sizeof session_fields / sizeof *session_fields, &c, NULL);
    json_object_object_add(state, "winmaint_gib", json_object_new_int(c.winmaint_gib));
    for (size_t k = 0; k < sizeof session_lists / sizeof *session_lists; k++) {
        const struct session_list *list = &session_lists[k];
        const unsigned char *on = (const unsigned char *)&c + list->offset;
        struct json_object *names = json_object_new_array();
        for (int i = 0; i < *list->count; i++)
            if (on[i]) json_object_array_add(names, json_object_new_string((const char *)list->rows + (size_t)i * list->stride));
        json_object_object_add(state, list->key, names);
    }
    json_object_object_add(state, "ime_name", json_object_new_string(nimes ? imes[c.ime].name : "off"));
    json_object_object_add(state, "machine_name", json_object_new_string(c.machine > 0 ? machines[c.machine].name : ""));
    json_object_object_add(state, "level_name", json_object_new_string(c.level > 0 ? levels[c.level - 1] : "auto"));
    struct json_object *extras = json_object_new_array();
    for (int i = 0; i < c.nextra; i++) {
        struct json_object *item = json_object_new_object();
        session_fields_io(item, extra_fields, sizeof extra_fields / sizeof *extra_fields, &c.extra[i], NULL);
        json_object_array_add(extras, item);
    }
    json_object_object_add(state, "extra_disks", extras);
    const char *text = json_object_to_json_string_ext(state, JSON_C_TO_STRING_PLAIN);
    size_t size = text ? strlen(text) : 0;
    /* Keep CLOEXEC until the immediate exec boundary; the next frontend
     * restores it before starting any helper. */
    int fd = size ? base_memfd_sealed("locachy-installer-session", size, text) : -1;
    /* json-c owns copies of the secrets; erase the serialized copy before
     * freeing it. The sealed fd is the only copy crossing exec. */
    if (text) explicit_bzero((void *)text, size);
    clear_session_json(state);
    json_object_put(state);
    return fd;
}

static int restore_session(int fd, char *action, size_t action_size)
{
    unsigned int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    struct stat st;
    if (base_memfd_check(fd, 1, required, BASE_MEMFD_AT_LEAST) < 0 || fstat(fd, &st) < 0 || st.st_size > 65536) {
        close(fd);
        return -1;
    }
    char *text = calloc(1, (size_t)st.st_size + 1);
    if (!text) { close(fd); return -1; }
    ssize_t got;
    do { got = pread(fd, text, (size_t)st.st_size, 0); } while (got < 0 && errno == EINTR);
    close(fd);
    struct json_object *state = got == st.st_size ? jobj_parse_strict(text, (size_t)st.st_size, 32, 0) : NULL;
    explicit_bzero(text, (size_t)st.st_size);
    free(text);
    int ok = state && json_object_is_type(jobj_get(state, "format"), json_type_int) && jobj_int64(state, "format", 0) == 1;
    if (!ok) {
        clear_session_json(state);
        if (state) json_object_put(state);
        return -1;
    }
    struct choices next = {0};
    /* Decode into a separate value. An incompatible catalog or malformed
     * field must never leave partial choices (especially secrets) in c. */
    ok = session_fields_io(state, session_fields, sizeof session_fields / sizeof *session_fields, NULL, &next) == 0;
    int64_t winmaint_gib = winmaint_default_gib;
    if (jobj_get(state, "winmaint_gib"))
        ok &= jobj_int_range(state, "winmaint_gib", winmaint_min_gib, winmaint_max_gib, &winmaint_gib) == 0;
    next.winmaint_gib = (int)winmaint_gib;
    for (size_t k = 0; k < sizeof session_lists / sizeof *session_lists; k++) {
        const struct session_list *list = &session_lists[k];
        unsigned char *on = (unsigned char *)&next + list->offset;
        struct json_object *names = jobj_arr(state, list->key);
        if (!names) ok = 0;
        for (int i = 0; i < jlen(names); i++) {
            struct json_object *value = json_object_array_get_idx(names, (size_t)i);
            const char *name = jtext(names, i);
            if (!json_object_is_type(value, json_type_string) ||
                (list->reject_nul &&
                 (size_t)json_object_get_string_len(value) != strlen(name))) { ok = 0; break; }
            int idx = find_text(list->rows, list->stride, *list->count, name);
            if (idx < 0) { ok = 0; break; } /* never silently drop a choice */
            on[idx] = 1;
        }
    }
    const char *ime = jobj_str(state, "ime_name", ""), *machine = jobj_str(state, "machine_name", "");
    const char *level = jobj_str(state, "level_name", "");
    int ime_i = find_text(imes, sizeof imes[0], nimes, ime), mach_i = find_text(machines, sizeof machines[0], nmachines, machine), lvl_i = find_text(levels, sizeof levels[0], nlevels, level);
    next.ime = ime_i >= 0 ? ime_i : 0;
    next.machine = mach_i >= 0 ? mach_i : 0;
    next.level = lvl_i >= 0 ? lvl_i + 1 : 0;
    ok &= (ime_i >= 0 || (!nimes && !strcmp(ime, "off"))) && (mach_i >= 0 || !machine[0]) &&
          (lvl_i >= 0 || !strcmp(level, "auto")) && jobj_str_strict(state, "ime_name") &&
          jobj_str_strict(state, "machine_name") && jobj_str_strict(state, "level_name");
    struct json_object *extras = jobj_get(state, "extra_disks");
    if (extras) {
        if (!json_object_is_type(extras, json_type_array) || jlen(extras) > MAX_DISKS) ok = 0;
        for (int i = 0; ok && i < jlen(extras); i++) {
            struct json_object *it = json_object_array_get_idx(extras, (size_t)i);
            if (!json_object_is_type(it, json_type_object)) { ok = 0; break; }
            struct extra_disk *ex = &next.extra[next.nextra++];
            ok = session_fields_io(it, extra_fields, sizeof extra_fields / sizeof *extra_fields, NULL, ex) == 0;
        }
    }
    int next_recovered = json_object_is_type(jobj_get(state, "recovered"), json_type_boolean) ?
                         json_object_get_boolean(jobj_get(state, "recovered")) : 0;
    long long next_lang = jobj_int64(state, "ui_lang", 0);
    ok &= json_object_is_type(jobj_get(state, "recovered"), json_type_boolean) &&
          json_object_is_type(jobj_get(state, "ui_lang"), json_type_int) && next_lang >= 0 && next_lang <= 1;
    const char *operation = jobj_str(state, "action", "");
    ok &= jobj_str_strict(state, "action") && (!strcmp(operation, "begin") || !strcmp(operation, "continue")) && strlen(operation) < action_size;
    if (ok) {
        c = next;
        recovered_installation = next_recovered;
        ui_lang = (int)next_lang;
        base_copy_z(action, action_size, operation);
    }
    explicit_bzero(&next, sizeof next);
    clear_session_json(state);
    if (state) json_object_put(state);
    return ok ? 0 : -1;
}

/* Restore only named choices, never disk operations, from the backend's
 * validated record. Resume itself consumes that record, not these UI values. */
static int recover_installation(void)
{
    if (!stopped_installation) return 0;
    struct json_object *argv = jobj_get(stopped_installation, "argv");
    if (!argv || !jlen(argv)) return -1;
    const char *phase = jobj_str(stopped_installation, "phase", "");
    if (!strcmp(phase, "partitioning")) return -1;
    c.encrypt = ENC_OFF;
    explicit_bzero(c.password, sizeof c.password);
    explicit_bzero(c.passphrase, sizeof c.passphrase);
    for (int i = 0; i < jlen(argv); i++) {
        const char *arg = jtext(argv, i), *value = strchr(arg, '=');
        char option[80];
        size_t length = value ? (size_t)(value - arg) : strlen(arg);
        if (length >= sizeof option) return -1;
        memcpy(option, arg, length);
        option[length] = '\0';
        if (value) value++;
        else if (i + 1 < jlen(argv) && strncmp(jtext(argv, i + 1), "--", 2)) value = jtext(argv, ++i);
        else value = "";
        int matched = 0;
        for (size_t k = 0; k < sizeof text_opts / sizeof *text_opts; k++) {
            if (strcmp(option, text_opts[k].flag)) continue;
            if (strlen(value) >= text_opts[k].size) return -1;
            base_copy_z((char *)&c + text_opts[k].offset, text_opts[k].size, value);
            matched = 1;
            break;
        }
        if (matched) continue;
        if (!strcmp(option, "--encrypt") && c.encrypt != ENC_TPM) c.encrypt = ENC_PASS;
        else if (!strcmp(option, "--tpm")) c.encrypt = ENC_TPM;
        else if (!strcmp(option, "--language")) c.lang = !strncmp(value, "zh", 2);
        else if (!strcmp(option, "--root")) { c.disk_mode = MOUNTED; base_copy_z(c.root, sizeof c.root, value); }
        else if (!strcmp(option, "--esp")) base_copy_z(c.esp, sizeof c.esp, value);
    }
    /* Every recovered record omits secrets, including a stop at preflight. */
    recovered_installation = 1;
    resumed_run = 1;
    started = ended = base_monotonic();
    log_read = 0;
    reset_wanted();
    pending_prov.count = 0;
    prov_sel = prov_prompted = 0;
    progress.len = progress.overflow = progress.after_cr = 0;
    read_progress(); /* reconstruct the key/provider lists and copyable command too */
    char prov_path[512];
    aur_prov_finalize(&pending_prov, installer_providers_path(prov_path, sizeof prov_path));
    mode = pending_prov.count ? M_PROVIDERS : (nwanted || key_feed_failed) ? M_TRUST : M_RESUMABLE;
    if (!strcmp(phase, "preflight")) {
        ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", pending_prov.count
             ? _("AUR dependency providers must be chosen; c will check them again before any target write.")
             : _("The package keys were not trusted; c will check them again before any target write."));
    }
    base_copy_z(run_source, sizeof run_source, jobj_str(jobj_get(stopped_installation, "source"), "commit", ""));
    return 1;
}

/* Refresh first. The next call to the backend is pinned to this snapshot,
 * so a second clone cannot change the code after its preflight succeeded. */
static int refresh_installer(const char *action)
{
    static struct args a;
    char output[4096], errors[512];
    mkdir(RUN_DIR, 0700);
    snprintf(errors, sizeof errors, "%s/refresh.log", RUN_DIR);
    a.n = a.overflow = 0;
    a.used = 0;
    arg(&a, "%s", INSTALL_CMD);
    arg(&a, "%s", "--refresh-live");
    append_text_args(&a, UPDATE_REPO_OPT, APPS_BRANCH_OPT);
    screen_title(_("Updating the source and the installer..."));
    screen_flush();
    static char diagnostic[64 * 1024];
    int status = base_run_io(a.v, NULL, 0, output, sizeof output, diagnostic, sizeof diagnostic, 0, BASE_RUN_ERR_TAIL);
    int log_fd = open(errors, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (log_fd >= 0) {
        size_t n = strlen(diagnostic);
        if (write(log_fd, diagnostic, n) != (ssize_t)n) {} /* best-effort diagnostic log */
        close(log_fd);
    }
    struct json_object *result = status == 0 ? jobj_parse_object(output) : NULL;
    const char *frontend = jobj_str(result, "frontend", ""), *hash = jobj_str(result, "input_hash", "");
    const char *revision = jobj_str(result, "revision", "");
    if (status != 0) {
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The source or installer could not be updated. The terminal shows why."));
        return -1;
    }
    struct json_object *snapshot_value = jobj_get(result, "snapshot");
    const char *snapshot = jobj_str(result, "snapshot", "");
    if (!result || !frontend[0] || !hash[0] ||
        (snapshot_value && (!json_object_is_type(snapshot_value, json_type_string) || strlen(snapshot) != 64 ||
                            strspn(snapshot, "0123456789abcdef") != 64))) {
        if (result) json_object_put(result);
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The source or installer could not be updated. Nothing was continued; the terminal shows why."));
        return -1;
    }
    const char *source = jobj_str(result, "source", "");
    char checkout[4096];
    base_copy_z(checkout, sizeof checkout, source);
    char *slash = strrchr(checkout, '/');
    if (slash && !strcmp(slash, "/src")) *slash = '\0';
    if (!strcmp(action, "continue") && stopped_installation) {
        const char *saved = jobj_str(jobj_get(stopped_installation, "source"), "commit", "");
        if (!saved[0]) saved = jobj_str(stopped_installation, "source", ""); /* legacy resume record */
        if (saved[0] && revision[0] && strcmp(saved, revision) != 0) {
            /* A stopped run's target stays the authority for resume. The
             * refreshed binary may continue it only after the person sees
             * that the source revision changed. */
            ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("The installer was updated; the stopped target will be checked again before continuing."));
        }
    }
    enum { SNAPSHOT_ROOT, SNAPSHOT_COMMIT, INPUT_HASH, REVISION, SNAPSHOT };
    const struct { const char *name, *value; } env[] = {
        [SNAPSHOT_ROOT] = { "LOCACHY_INSTALL_SNAPSHOT_ROOT", checkout },
        [SNAPSHOT_COMMIT] = { "LOCACHY_INSTALL_SNAPSHOT_COMMIT", revision },
        [INPUT_HASH] = { "LOCACHY_INSTALLER_INPUT_HASH", hash },
        [REVISION] = { "LOCACHY_INSTALLER_REVISION", revision },
        [SNAPSHOT] = { "LOCACHY_INSTALL_SNAPSHOT", snapshot[0] ? snapshot : NULL },
    };
    size_t n = sizeof env / sizeof *env;
    const char *current = getenv(env[INPUT_HASH].name);
    int same = current && !strcmp(current, hash), rc = -1, fd = -1, attempted_exec = 0;
    char *updates[sizeof env / sizeof *env] = {0}, **environment = NULL;
    if (same) {
        for (size_t i = 0; i < n; i++) {
            if (i == INPUT_HASH) continue; /* the running binary already has this hash */
            if (!env[i].value) unsetenv(env[i].name);
            else if (setenv(env[i].name, env[i].value, 1) < 0) goto out;
        }
        rc = 0;
        goto out;
    }
    fd = session_fd(action);
    if (fd < 0) goto out;
    size_t count = 0, used = 0;
    while (environ[count]) count++;
    environment = calloc(count + n + 1, sizeof *environment);
    if (!environment) goto out;
    for (size_t i = 0; i < n; i++)
        if (env[i].value && asprintf(&updates[i], "%s=%s", env[i].name, env[i].value) < 0) goto out;
    for (size_t i = 0; i < count; i++) {
        size_t len = strcspn(environ[i], "=");
        size_t k = 0;
        for (; k < n; k++) if (environ[i][len] == '=' && strlen(env[k].name) == len &&
                                !strncmp(environ[i], env[k].name, len)) break;
        if (k == n) environment[used++] = environ[i];
    }
    for (size_t i = 0; i < n; i++) if (updates[i]) environment[used++] = updates[i];
    if (fcntl(fd, F_SETFD, 0) < 0) goto out;
    char state_arg[48];
    snprintf(state_arg, sizeof state_arg, "--state-fd=%d", fd);
    devices_control(0);
    base_console_restore(console, console_kb);
    attempted_exec = 1;
    execve(frontend, (char *const[]){ (char *)frontend, state_arg, NULL }, environment);
out:
    if (fd >= 0) close(fd);
    for (size_t i = 0; i < n; i++) free(updates[i]);
    free(environment);
    json_object_put(result);
    if (attempted_exec) {
        devices_control(1);
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The updated installer could not start. The choices are kept; try again."));
    } else if (rc < 0) ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("Cannot preserve the installer choices for its update."));
    return rc;
}
