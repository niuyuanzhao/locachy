/* A refreshed executable receives the choices through a sealed anonymous fd,
 * never a disk file, environment variable, command argument or log. Names,
 * not array indices, survive a module/catalog reorder between versions. */
/* Field lists carry the wire name, bounds and compatibility default for both sides. */
#define SESSION_INTS(X, o, d) \
    X(o, d, lang, 0, 1, 0) X(o, d, disk_mode, WHOLE, MOUNTED, 0) \
    X(o, d, swap_gib, 0, 1024, 0) X(o, d, encrypt, ENC_OFF, ENC_TPM, 0) \
    X(o, d, hibernate, -1, INT_MAX, 0) \
    X(o, d, boot_lock, INT_MIN, INT_MAX, 0) X(o, d, ntp, INT_MIN, INT_MAX, 0) \
    X(o, d, ime, INT_MIN, INT_MAX, 0) X(o, d, machine, INT_MIN, INT_MAX, 0) \
    X(o, d, level, INT_MIN, INT_MAX, 0) X(o, d, rank, INT_MIN, INT_MAX, 0) \
    X(o, d, copy_network, INT_MIN, INT_MAX, 0) X(o, d, secure_boot, INT_MIN, INT_MAX, 0) \
    X(o, d, secure_boot_microsoft, INT_MIN, INT_MAX, 0) X(o, d, lang_touched, INT_MIN, INT_MAX, 0) \
    X(o, d, modules_touched, INT_MIN, INT_MAX, 0) X(o, d, containers_touched, INT_MIN, INT_MAX, 0) \
    X(o, d, ime_touched, INT_MIN, INT_MAX, 0)
#define SESSION_OPTIONAL_INTS(X, o, d) \
    X(o, d, array_encrypt, VENC_AUTO, VENC_NONE, VENC_AUTO) X(o, d, array_compute_storage, 0, 1, 0) \
    X(o, d, winmaint_gib, winmaint_min_gib, winmaint_max_gib, winmaint_default_gib)
#define SESSION_TEXT(X, o, d) \
    X(o, d, disk, NULL) X(o, d, esp, NULL) X(o, d, root, NULL) X(o, d, swap, NULL) \
    X(o, d, passphrase, NULL) X(o, d, password, NULL) X(o, d, user, NULL) X(o, d, full_name, NULL) \
    X(o, d, hostname, NULL) X(o, d, keymap, NULL) X(o, d, timezone, NULL) X(o, d, cpu, NULL) \
    X(o, d, update_repo, NULL) X(o, d, update_branch, NULL) X(o, d, apps_repo, NULL) X(o, d, apps_branch, NULL) \
    X(o, d, array_name, "pool") X(o, d, winmaint_disk, "")
#define SESSION_VOCAB(X, o, d) \
    X(o, d, array_raid, storage_raids, 1) X(o, d, array_role, storage_roles, 1)
#define EXTRA_INTS(X, o, d) \
    X(o, d, action, EXTRA_ATTACH, EXTRA_ARRAY, 0) X(o, d, encrypt, VENC_AUTO, VENC_NONE, 0) \
    X(o, d, compute_storage, 0, 1, 0)
#define EXTRA_TEXT(X, o, d) X(o, d, disk, NULL) X(o, d, part, NULL) X(o, d, name, NULL)

static struct json_object *selected_names(const struct named *items, const unsigned char *selected, int count)
{
    struct json_object *array = json_object_new_array();
    for (int i = 0; i < count; i++) {
        if (selected[i]) json_object_array_add(array, json_object_new_string(items[i].name));
    }
    return array;
}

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

static int session_fd(const char *action)
{
    struct json_object *state = json_object_new_object();
    json_object_object_add(state, "format", json_object_new_int(1));
    json_object_object_add(state, "action", json_object_new_string(action));
    json_object_object_add(state, "ui_lang", json_object_new_int(ui_lang));
    json_object_object_add(state, "recovered", json_object_new_boolean(recovered_installation));
#define SAVE_INT(o, d, k, lo, hi, fallback) json_object_object_add(o, #k, json_object_new_int((d).k));
#define SAVE_TEXT(o, d, k, fallback) json_object_object_add(o, #k, json_object_new_string((d).k));
#define SAVE_VOCAB(o, d, k, v, optional) json_object_object_add(o, #k "_name", json_object_new_string(vocab_word(&v, (d).k)));
    SESSION_INTS(SAVE_INT, state, c)
    SESSION_TEXT(SAVE_TEXT, state, c)
    SESSION_VOCAB(SAVE_VOCAB, state, c)
    SESSION_OPTIONAL_INTS(SAVE_INT, state, c)
    json_object_object_add(state, "modules", selected_names(modules, c.module_on, nmodules));
    json_object_object_add(state, "containers", selected_names(containers, c.container_on, ncontainers));
    struct json_object *repos = json_object_new_array();
    for (int i = 0; i < nrepos; i++) {
        if (c.repo_on[i]) json_object_array_add(repos, json_object_new_string(repo_names[i]));
    }
    json_object_object_add(state, "repos", repos);
    json_object_object_add(state, "ime_name", json_object_new_string(nimes ? imes[c.ime].name : "off"));
    json_object_object_add(state, "machine_name", json_object_new_string(c.machine > 0 ? machines[c.machine].name : ""));
    json_object_object_add(state, "level_name", json_object_new_string(c.level > 0 ? levels[c.level - 1] : "auto"));
    struct json_object *extras = json_object_new_array();
    for (int i = 0; i < c.nextra; i++) {
        struct json_object *item = json_object_new_object();
        EXTRA_TEXT(SAVE_TEXT, item, c.extra[i])
        EXTRA_INTS(SAVE_INT, item, c.extra[i])
        SAVE_VOCAB(item, c.extra[i], role, storage_roles, 0)
        json_object_array_add(extras, item);
    }
#undef SAVE_INT
#undef SAVE_TEXT
#undef SAVE_VOCAB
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

static int restore_names(struct json_object *names, const struct named *items, unsigned char *on, int count)
{
    if (!json_object_is_type(names, json_type_array)) return -1;
    memset(on, 0, (size_t)count);
    for (int i = 0; i < jlen(names); i++) {
        struct json_object *name = json_object_array_get_idx(names, (size_t)i);
        if (!json_object_is_type(name, json_type_string) ||
            (size_t)json_object_get_string_len(name) != strlen(jtext(names, i))) return -1;
        int found = 0;
        for (int k = 0; k < count; k++) {
            if (!strcmp(jtext(names, i), items[k].name)) on[k] = found = 1;
        }
        if (!found) return -1; /* never silently drop a chosen module or app */
    }
    return 0;
}

static int session_string(struct json_object *state, const char *key)
{
    struct json_object *value = jobj_get(state, key);
    return json_object_is_type(value, json_type_string) &&
           (size_t)json_object_get_string_len(value) == strlen(json_object_get_string(value));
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
    struct json_tokener *tok = json_tokener_new();
    struct json_object *state = NULL;
    if (tok && got == st.st_size) {
        json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
        state = json_tokener_parse_ex(tok, text, (int)st.st_size);
    }
    int parsed = tok && json_tokener_get_error(tok) == json_tokener_success;
    if (tok) json_tokener_free(tok);
    explicit_bzero(text, (size_t)st.st_size);
    free(text);
    int ok = parsed && json_object_is_type(state, json_type_object) &&
             json_object_is_type(jobj_get(state, "format"), json_type_int) && jint(state, "format") == 1;
    if (!ok) {
        clear_session_json(state);
        if (state) json_object_put(state);
        return -1;
    }
    struct choices next = {0};
    /* Decode into a separate value. An incompatible catalog or malformed
     * field must never leave partial choices (especially secrets) in c. */
#define READ_INT(o, d, k, lo, hi, fallback, optional) do { \
    struct json_object *v = jobj_get(o, #k); long long n = jint(o, #k); \
    if (!v && optional) (d).k = fallback; \
    else if (!json_object_is_type(v, json_type_int) || n < (lo) || n > (hi)) ok = 0; \
    else (d).k = (int)n; \
} while (0);
#define LOAD_INT(o, d, k, lo, hi, fallback) READ_INT(o, d, k, lo, hi, fallback, 0)
#define LOAD_OPTIONAL_INT(o, d, k, lo, hi, fallback) READ_INT(o, d, k, lo, hi, fallback, 1)
#define LOAD_TEXT(o, d, k, fallback) do { \
    const char *def = fallback, *value = jobj_str(o, #k, ""); \
    if (def && !jobj_get(o, #k)) base_copy_z((d).k, sizeof (d).k, def); \
    else if (!session_string(o, #k) || strlen(value) >= sizeof (d).k) ok = 0; \
    else base_copy_z((d).k, sizeof (d).k, value); \
} while (0);
#define LOAD_VOCAB(o, d, k, v, optional) do { \
    if (optional && !jobj_get(o, #k "_name")) (d).k = vocab_index(&v, v.def); \
    else { \
        const char *word = jobj_str(o, #k "_name", ""); int found = 0; \
        for (int i = 0; i < v.n; i++) if (!strcmp(v.word[i], word)) { (d).k = i; found = 1; } \
        if (!found || !session_string(o, #k "_name")) ok = 0; \
    } \
} while (0);
    SESSION_INTS(LOAD_INT, state, next)
    SESSION_TEXT(LOAD_TEXT, state, next)
    SESSION_OPTIONAL_INTS(LOAD_OPTIONAL_INT, state, next)
    SESSION_VOCAB(LOAD_VOCAB, state, next)
    ok &= restore_names(jobj_get(state, "modules"), modules, next.module_on, nmodules) == 0;
    ok &= restore_names(jobj_get(state, "containers"), containers, next.container_on, ncontainers) == 0;
    struct json_object *repos = jobj_get(state, "repos");
    ok &= json_object_is_type(repos, json_type_array);
    for (int i = 0; i < jlen(repos); i++) {
        int found = 0;
        for (int k = 0; k < nrepos; k++) {
            if (json_object_is_type(json_object_array_get_idx(repos, (size_t)i), json_type_string) &&
                !strcmp(repo_names[k], jtext(repos, i))) {
                next.repo_on[k] = found = 1;
            }
        }
        ok &= found;
    }
    next.ime = next.machine = next.level = 0;
    const char *ime = jobj_str(state, "ime_name", ""), *machine = jobj_str(state, "machine_name", "");
    const char *level = jobj_str(state, "level_name", "");
    int have_ime = !nimes && !strcmp(ime, "off"), have_machine = !machine[0], have_level = !strcmp(level, "auto");
    for (int i = 0; i < nimes; i++) if (!strcmp(imes[i].name, ime)) { next.ime = i; have_ime = 1; }
    for (int i = 0; i < nmachines; i++) if (!strcmp(machines[i].name, machine)) { next.machine = i; have_machine = 1; }
    for (int i = 0; i < nlevels; i++) if (!strcmp(levels[i], level)) { next.level = i + 1; have_level = 1; }
    ok &= have_ime && have_machine && have_level && session_string(state, "ime_name") &&
          session_string(state, "machine_name") && session_string(state, "level_name");
    if (jobj_get(state, "extra_disks")) {
        struct json_object *extras = jobj_get(state, "extra_disks");
        if (!json_object_is_type(extras, json_type_array) || jlen(extras) > MAX_DISKS) {
            ok = 0;
        } else {
            for (int i = 0; i < jlen(extras); i++) {
                struct json_object *it = json_object_array_get_idx(extras, (size_t)i);
                if (!json_object_is_type(it, json_type_object)) { ok = 0; break; }
                struct extra_disk *ex = &next.extra[next.nextra++];
                EXTRA_TEXT(LOAD_TEXT, it, *ex)
                EXTRA_INTS(LOAD_INT, it, *ex)
                LOAD_VOCAB(it, *ex, role, storage_roles, 0)
                if (!ok) break;
            }
        }
    }
#undef READ_INT
#undef LOAD_INT
#undef LOAD_OPTIONAL_INT
#undef LOAD_TEXT
#undef LOAD_VOCAB
    int next_recovered = json_object_is_type(jobj_get(state, "recovered"), json_type_boolean) ?
                         json_object_get_boolean(jobj_get(state, "recovered")) : 0;
    long long next_lang = jint(state, "ui_lang");
    ok &= json_object_is_type(jobj_get(state, "recovered"), json_type_boolean) &&
          json_object_is_type(jobj_get(state, "ui_lang"), json_type_int) && next_lang >= 0 && next_lang <= 1;
    const char *operation = jobj_str(state, "action", "");
    ok &= session_string(state, "action") && (!strcmp(operation, "begin") || !strcmp(operation, "continue")) && strlen(operation) < action_size;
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
#define RECOVER_TEXT(k, flag) if (!strcmp(option, flag)) { if (strlen(value) >= sizeof c.k) return -1; base_copy_z(c.k, sizeof c.k, value); }
        RECOVER_TEXT(user, "--user")
        else RECOVER_TEXT(full_name, "--full-name")
        else RECOVER_TEXT(hostname, "--hostname")
        else RECOVER_TEXT(keymap, "--keymap")
        else RECOVER_TEXT(timezone, "--timezone")
        else RECOVER_TEXT(cpu, "--cpu")
        else RECOVER_TEXT(update_repo, "--update-repo")
        else RECOVER_TEXT(update_branch, "--update-branch")
        else RECOVER_TEXT(apps_repo, "--apps-repo")
        else RECOVER_TEXT(apps_branch, "--apps-branch")
#undef RECOVER_TEXT
        else if (!strcmp(option, "--encrypt") && c.encrypt != ENC_TPM) c.encrypt = ENC_PASS;
        else if (!strcmp(option, "--tpm")) c.encrypt = ENC_TPM;
        else if (!strcmp(option, "--language")) c.lang = !strncmp(value, "zh", 2);
        else if (!strcmp(option, "--root")) { c.disk_mode = MOUNTED; base_copy_z(c.root, sizeof c.root, value); }
        else if (!strcmp(option, "--esp")) base_copy_z(c.esp, sizeof c.esp, value);
    }
    if (!strcmp(phase, "preflight")) {
        tell(0, "%s", _("The package keys were not trusted; c will check them again before any target write."));
    }
    /* Every recovered record omits secrets, including a stop at preflight. */
    recovered_installation = 1;
    resumed_run = 1;
    started = ended = base_monotonic();
    log_read = 0;
    progress.len = progress.overflow = progress.after_cr = 0;
    read_progress(); /* reconstruct the key list and copyable command too */
    mode = nwanted ? M_TRUST : M_RESUMABLE;
    base_copy_z(run_source, sizeof run_source, jobj_str(jobj_get(stopped_installation, "source"), "commit", ""));
    return 1;
}

/* Refresh first. The next call to the backend is pinned to this snapshot,
 * so a second clone cannot change the code after its preflight succeeded. */
static int refresh_installer(const char *action)
{
    char output[4096], repo[300], branch[180], apps_repo[300], apps_branch[180], errors[512];
    mkdir(RUN_DIR, 0700);
    snprintf(errors, sizeof errors, "%s/refresh.log", RUN_DIR);
    snprintf(repo, sizeof repo, "--update-repo=%s", c.update_repo);
    snprintf(branch, sizeof branch, "--update-branch=%s", c.update_branch);
    snprintf(apps_repo, sizeof apps_repo, "--apps-repo=%s", c.apps_repo);
    snprintf(apps_branch, sizeof apps_branch, "--apps-branch=%s", c.apps_branch);
    char *const argv[] = { INSTALL_CMD, "--refresh-live", repo, branch, apps_repo, apps_branch, NULL };
    screen_title(_("Updating the source and the installer..."));
    screen_flush();
    capture_error_log = errors;
    int status = capture(argv, output, sizeof output, 0);
    capture_error_log = NULL;
    struct json_object *result = status == 0 ? json_tokener_parse(output) : NULL;
    const char *frontend = jobj_str(result, "frontend", ""), *hash = jobj_str(result, "input_hash", "");
    const char *revision = jobj_str(result, "revision", "");
    if (status != 0) {
        tell(1, _("The source or installer could not be updated. The terminal shows why."));
        if (result) json_object_put(result);
        return -1;
    }
    struct json_object *snapshot_value = jobj_get(result, "snapshot");
    const char *snapshot = jobj_str(result, "snapshot", "");
    if (!result || !frontend[0] || !hash[0] ||
        (snapshot_value && (!json_object_is_type(snapshot_value, json_type_string) || strlen(snapshot) != 64 ||
                            strspn(snapshot, "0123456789abcdef") != 64))) {
        if (result) json_object_put(result);
        tell(1, "%s", _("The source or installer could not be updated. Nothing was continued; the terminal shows why."));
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
            tell(0, _("The installer was updated; the stopped target will be checked again before continuing."));
        }
    }
    const char *current = getenv("LOCACHY_INSTALLER_INPUT_HASH");
    if (current && !strcmp(current, hash)) {
        if (setenv("LOCACHY_INSTALL_SNAPSHOT_ROOT", checkout, 1) < 0 ||
            setenv("LOCACHY_INSTALL_SNAPSHOT_COMMIT", revision, 1) < 0 ||
            setenv("LOCACHY_INSTALLER_REVISION", revision, 1) < 0 ||
            (snapshot[0] && setenv("LOCACHY_INSTALL_SNAPSHOT", snapshot, 1) < 0)) {
            json_object_put(result);
            tell(1, "%s", _("Cannot preserve the installer choices for its update."));
            return -1;
        }
        if (!snapshot[0]) unsetenv("LOCACHY_INSTALL_SNAPSHOT");
        json_object_put(result);
        return 0;
    }
    int fd = session_fd(action);
    if (fd < 0) {
        json_object_put(result);
        tell(1, "%s", _("Cannot preserve the installer choices for its update."));
        return -1;
    }
    /* Only exec's environment may claim the new executable's input hash.
     * On failure this process must still identify its original binary. */
    const char *names[] = { "LOCACHY_INSTALL_SNAPSHOT_ROOT=", "LOCACHY_INSTALL_SNAPSHOT_COMMIT=",
                            "LOCACHY_INSTALLER_INPUT_HASH=", "LOCACHY_INSTALLER_REVISION=",
                            "LOCACHY_INSTALL_SNAPSHOT=" };
    const char *values[] = { checkout, revision, hash, revision, snapshot[0] ? snapshot : NULL };
    char *updates[sizeof names / sizeof names[0]] = {0};
    size_t count = 0, used = 0, n = sizeof updates / sizeof updates[0];
    while (environ[count]) count++;
    char **environment = calloc(count + n + 1, sizeof *environment);
    int ready = environment != NULL;
    for (size_t i = 0; i < n && ready; i++) {
        if (values[i] && asprintf(&updates[i], "%s%s", names[i], values[i]) < 0) ready = 0;
    }
    if (ready) {
        for (size_t i = 0; i < count; i++) {
            int replace = 0;
            for (size_t k = 0; k < n; k++) replace |= !strncmp(environ[i], names[k], strlen(names[k]));
            if (!replace) environment[used++] = environ[i];
        }
        for (size_t i = 0; i < n; i++) if (updates[i]) environment[used++] = updates[i];
    }
    if (!ready || fcntl(fd, F_SETFD, 0) < 0) {
        for (size_t i = 0; i < n; i++) free(updates[i]);
        free(environment);
        close(fd);
        json_object_put(result);
        tell(1, "%s", _("Cannot preserve the installer choices for its update."));
        return -1;
    }
    char state_arg[48];
    snprintf(state_arg, sizeof state_arg, "--state-fd=%d", fd);
    char *const next[] = { (char *)frontend, state_arg, NULL };
    pointer_release();
    keys_release();
    screen_release();
    console_restore();
    execve(frontend, next, environment);
    close(fd);
    for (size_t i = 0; i < n; i++) free(updates[i]);
    free(environment);
    json_object_put(result);
    console_take();
    screen_open(BASE_FONT);
    keys_open();
    take_pointer();
    tell(1, "%s", _("The updated installer could not start. The choices are kept; try again."));
    return -1;
}

#undef SESSION_INTS
#undef SESSION_TEXT
