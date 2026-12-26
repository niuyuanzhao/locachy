/*
 * Quick Open (the handbook's "Quick Open" and View > Quick Open, Ctrl+Alt+O;
 * kate's apps/lib/quickopen and kfts_fuzzy_match.h). Its list: the open
 * documents, those of the views the last used first, then the files of the
 * current project as the Projects tree lists them (for a file outside version
 * control, its folder's), each once; Current Project and Fuzzy Filtering are
 * its defaults. What is typed filters it: only the file name is matched,
 * unless the text has a "/", when its last part is matched with the name and
 * all of it with the path in the project; the best matches first, open
 * documents and files at the project's top ahead. ":LINE:COLUMN" after the
 * text goes there. Up, Down, Page Up and Page Down move in the list; the
 * other keys, Home and End with them, are the text field's
 * (KateQuickOpen::eventFilter's forward2list); Enter or a click opens the
 * file in the active view, Esc closes.
 * Included in edit.c.
 */
#define QUICK_OPEN_FILES 50000 /* files listed of one project, at most */
#define FUZZY_MAX        256   /* kfts: maxMatches */

/* kfts::fuzzy_match, over code points; positions of the matches in m. */
static int fuzzy_recursive(const uint32_t *pat, size_t np, size_t pi, const uint32_t *str, size_t ns, size_t si,
                           int *score, const int *src, int *m, int next, int *total, int *count)
{
    if (++*count >= 10 || pi == np || si == ns) return 0; /* recursionLimit */
    int recursive = 0, best[FUZZY_MAX], best_score = 0, first = 1;
    uint32_t want = towlower((wint_t)pat[pi]);
    while (pi < np && si < ns) {
        if (want == (uint32_t)towlower((wint_t)str[si])) {
            if (next >= FUZZY_MAX) return 0;
            if (first && src) { memcpy(m, src, (size_t)next * sizeof *m); first = 0; }
            int sub[FUZZY_MAX], sub_score = 0;
            if (fuzzy_recursive(pat, np, pi, str, ns, si + 1, &sub_score, m, sub, next, total, count)) {
                if (!recursive || sub_score > best_score) { memcpy(best, sub, sizeof best); best_score = sub_score; }
                recursive = 1;
            }
            m[next++] = (int)si;
            want = ++pi < np ? towlower((wint_t)pat[pi]) : 0;
        }
        si++;
    }
    int matched = pi == np;
    if (matched) {
        int non_begin = 10, in_separator = 0, all_consecutive = 1;
        *score = 100 - ((int)ns - next); /* unmatchedLetterPenalty */
        if (m[0] == 0) { *score += 40; in_separator = 1; }
        else {
            uint32_t before = str[m[0] - 1], cur = str[m[0]];
            if (before == '_' || before == ' ' || (iswlower((wint_t)before) && iswupper((wint_t)cur))) {
                *score += 37; in_separator = 1;
            } else non_begin += 4;
            *score -= m[0];
        }
        for (int i = 1; i < next; i++) {
            int at = m[i], prev = m[i - 1];
            if (at == prev + 1) {
                if (i == at) *score += 20;
                else if (in_separator) *score += 17;
                else { *score += non_begin; non_begin += 4; }
            } else { all_consecutive = 0; *score += -(at - prev) - 2; in_separator = 0; non_begin = 10; }
            uint32_t before = str[at - 1], cur = str[at];
            if (before == '_' || before == ' ' || (iswlower((wint_t)before) && iswupper((wint_t)cur))) {
                *score += 25; in_separator = 1;
            }
        }
        if (all_consecutive && next >= 4) *score *= 2;
    }
    *total = next;
    if (recursive && (!matched || best_score > *score)) { memcpy(m, best, sizeof best); *score = best_score; return 1; }
    return matched;
}

/* fuzzy_match(pattern, str, score): 1 and the score, and the positions (in
 * code points) of the matched characters in m when m is given. */
static int fuzzy_match(const char *pattern, const char *text, int *score, int *m, int *nm)
{
    uint32_t pat[FUZZY_MAX], str[1024];
    const char *inputs[2] = { pattern, text };
    uint32_t *outs[2] = { pat, str };
    size_t limits[2] = { FUZZY_MAX, 1024 }, lens[2] = { 0, 0 };
    for (int which = 0; which < 2; which++) {
        const unsigned char *p = (const unsigned char *)inputs[which], *end = p + strlen(inputs[which]);
        while (p < end && lens[which] < limits[which])
            outs[which][lens[which]++] = base_utf8_decode(&p, end);
    }
    size_t np = lens[0], ns = lens[1];
    int scratch[FUZZY_MAX], dummy;
    if (!m) m = scratch;
    if (!nm) nm = &dummy;
    *nm = 0; *score = 0;
    if (np == 0) return 1;
    if (np == 1) {
        for (size_t i = 0; i < ns; i++) if (towlower((wint_t)str[i]) == towlower((wint_t)pat[0])) {
            *score = 250 - (int)i + (pat[0] == str[i]); m[0] = (int)i; *nm = 1; return 1;
        }
        return 0;
    }
    size_t pi = 0;
    for (size_t si = 0; si < ns && pi < np; si++) pi += towlower((wint_t)str[si]) == towlower((wint_t)pat[pi]);
    if (pi < np) return 0;
    int count = 0;
    return fuzzy_recursive(pat, np, 0, str, ns, 0, score, NULL, m, 0, nm, &count);
}

struct qo_entry {
    char name[256];          /* the file's name, or the document's (Untitled) */
    char *path;              /* the full path, "" for a document without a file */
    const char *rel;         /* the path shown and matched: without the project's folder */
    struct doc *doc;         /* an open document's */
    int score, index;
};

static struct {
    struct qo_entry *e;
    int n, size;
    int *shown, nshown;      /* the entries filtered, in order */
    int has_pattern;         /* comparator mode: by score vs open-docs first */
    char base[PATH_MAX + 1]; /* the project's folder and its "/" */
} qo;

static void qo_add(struct doc *d, const char *path)
{
    for (int i = 0; d && i < qo.n; i++) if (qo.e[i].doc == d) return;
    if (!base_grow(&qo.e, &qo.size, (size_t)qo.n + 1, sizeof *qo.e)) return;
    struct qo_entry *e = &qo.e[qo.n];
    memset(e, 0, sizeof *e);
    if (!(e->path = strdup(path))) return;
    e->doc = d;
    e->index = qo.n;
    if (d && !d->path[0]) {
        doc_name(d, e->name, sizeof e->name);
    } else {
        base_copy_z(e->name, sizeof e->name, strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    }
    size_t bl = strlen(qo.base);
    e->rel = bl && strncmp(e->path, qo.base, bl) == 0 ? e->path + bl : e->path;
    qo.n++;
}

static int qo_tab_by_use(const void *a, const void *b)
{
    long x = (*(const struct tab *const *)a)->used, y = (*(const struct tab *const *)b)->used;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* KateQuickOpenModel::refresh. */
static int qo_build(void)
{
    struct tab *t = cur_tab();
    struct project *p = project; /* the current project: the active document's, else the tree's */
    if (t && t->doc->path[0]) {
        p = ui_of(t->doc)->project ? ui_of(t->doc)->project : project_for(t->doc->path);
    }
    qo.base[0] = '\0';
    if (p && strcmp(p->root, "/") != 0) snprintf(qo.base, sizeof qo.base, "%s/", p->root); /* a single leading / is kept */
    int ntabs = 0;
    for (int s = 0; s < nspaces; s++) ntabs += spaces[s].ntabs;
    struct tab **views = malloc((size_t)(ntabs ? ntabs : 1) * sizeof *views);
    int nv = 0;
    for (int s = 0; views && s < nspaces; s++) {
        for (int i = 0; i < spaces[s].ntabs; i++) views[nv++] = &spaces[s].tabs[i];
    }
    if (nv > 1) qsort(views, (size_t)nv, sizeof *views, qo_tab_by_use);
    for (int i = 0; i < nv; i++) qo_add(views[i]->doc, views[i]->doc->path);
    free(views);
    for (int i = 0; i < ndocs; i++) qo_add(docs[i], docs[i]->path);
    int opened = qo.n;
    char **files = NULL;
    int truncated = 0, nf = p ? project_files(p, &files, QUICK_OPEN_FILES, &truncated) : 0;
    for (int i = 0; i < nf; i++) {
        int open = 0;
        for (int k = 0; k < opened && !open; k++) open = strcmp(qo.e[k].path, files[i]) == 0;
        if (!open) qo_add(NULL, files[i]);
    }
    if (nf > 0) project_files_free(files, nf);
    if (nf < 0) {
        say_toast(_("Quick Open: not enough memory to list the project's files."));
    } else if (truncated) {
        char note[128];
        snprintf(note, sizeof note, _("Quick Open lists the first %d files only."), QUICK_OPEN_FILES);
        say_toast(note);
    }
    return ntabs;
}

static void qo_free(void)
{
    for (int i = 0; i < qo.n; i++) free(qo.e[i].path);
    free(qo.e);
    free(qo.shown);
    memset(&qo, 0, sizeof qo);
}

static int qo_cmp_entry(const void *pa, const void *pb)
{
    const struct qo_entry *a = &qo.e[*(const int *)pa], *b = &qo.e[*(const int *)pb];
    if (qo.has_pattern) {
        if (a->score != b->score) return a->score > b->score ? -1 : 1;
    } else if (!a->doc != !b->doc) {
        return a->doc ? -1 : 1;
    }
    return a->index - b->index; /* stable */
}

/* QuickOpenFilterProxyModel::filterAcceptsRow, then the sort by score. */
static void qo_filter(const char *pattern)
{
    free(qo.shown);
    qo.shown = malloc((size_t)(qo.n ? qo.n : 1) * sizeof *qo.shown);
    qo.nshown = 0;
    if (!qo.shown) return;
    int path = strchr(pattern, '/') != NULL;
    const char *name_pattern = path ? strrchr(pattern, '/') + 1 : pattern;
    for (int i = 0; i < qo.n; i++) {
        struct qo_entry *e = &qo.e[i];
        int score = 0, ok = 1;
        if (pattern[0]) {
            ok = !name_pattern[0] || fuzzy_match(name_pattern, e->name, &score, NULL, NULL);
            if (path && ok) {
                int path_score = 0;
                ok = fuzzy_match(pattern, e->rel, &path_score, NULL, NULL);
                score = ok ? score + path_score : 0;
            }
            if (ok) {
                score += e->doc ? score / 6 : 0;                             /* open documents */
                if (!path && strcmp(e->rel, e->name) == 0) score += (int)strlen(e->name); /* at the project's top */
            }
        }
        e->score = score;
        if (ok) qo.shown[qo.nshown++] = i;
    }
    qo.has_pattern = pattern[0] != '\0';
    qsort(qo.shown, (size_t)qo.nshown, sizeof *qo.shown, qo_cmp_entry);
}

/* The box: the text field's row, then the list's. */
static struct ui_rect qo_geometry(void)
{
    int cols = screen_cols(), rows = screen_rows() - 2, cw, ch, top;
    screen_cells(&cw, &ch, &top);
    int w = MIN(MAX((int)(cols / 2.4), 500 / (cw > 0 ? cw : 10)), cols);
    return (struct ui_rect){ (cols - w) / 2, 2, w, MIN(MAX(rows / 2, 250 / (ch > 0 ? ch : 20)), rows) };
}

static void qo_draw_row(int i, struct ui_rect r, int on, void *arg)
{
    const char *name_pattern = arg;
    struct qo_entry *e = &qo.e[qo.shown[i]];
    uint32_t bg = on ? C_FOCUS : C_WINDOW;
    screen_fill(r.col, r.row, r.cols, 1, bg);
    /* The name (an open document's as Kate's bold: the window text, a
     * project file's dimmer), the matched characters in the link colour,
     * then the folder in grey. */
    int m[FUZZY_MAX], nm = 0, score, x = r.col + 1, k = 0, c = 0;
    if (name_pattern[0]) fuzzy_match(name_pattern, e->name, &score, m, &nm);
    const unsigned char *p = (const unsigned char *)e->name, *end = p + strlen(e->name);
    for (; p < end && x < r.col + r.cols - 1; c++) {
        uint32_t cp = base_utf8_decode(&p, end);
        char one[8];
        one[base_utf8_encode(cp, one)] = '\0';
        while (k < nm && m[k] < c) k++;
        uint32_t fg = k < nm && m[k] == c ? (on ? C_ON_FOCUS(0xFFFFFF) : C_LINK) :
                      on ? C_ON_FOCUS(0x2A2E32) : e->doc ? C_WTEXT : theme_rgb(THEME_DIM, 0xBDC3C7);
        ui_put_fit(x, r.row, one, r.col + r.cols - 1 - x, 0, fg, bg);
        x += screen_char_cells(cp);
    }
    char folder[PATH_MAX];
    base_copy_z(folder, sizeof folder, e->rel);
    size_t fl = strlen(folder), nl = strlen(e->name);
    if (fl > nl && folder[fl - nl - 1] == '/' && strcmp(folder + fl - nl, e->name) == 0) folder[fl - nl - 1] = '\0';
    ui_put_fit(x + 1, r.row, folder, r.col + r.cols - x - 2, 0, on ? C_ON_FOCUS(0x2A2E32) : C_DIM, bg);
}

static void quick_open(void)
{
    char query[FIELD_SIZE] = "", pattern[FIELD_SIZE] = "";
    struct ui_edit field;
    ui_edit_init(&field, &edit_field_spec, query, sizeof query, NULL);
    int total_views = qo_build();
    qo_filter(pattern);
    struct ui_list rows = { .selected = total_views > 1 && qo.nshown > 1, .wheel_rows = WHEEL_LINES,
        .hit_base = HIT_QUICKOPEN, .draw = qo_draw_row };
    int open_idx = -1;
    ime_set_focus(1);
    for (;;) {
        draw(); ui_hits_clear();
        struct ui_rect b = qo_geometry();
        rows.area = (struct ui_rect){ b.col, b.row + 1, b.cols, b.rows - 1 };
        rows.page_rows = b.rows - 2;
        rows.count = qo.nshown;
        const char *slash = strrchr(pattern, '/');
        rows.arg = (void *)(slash ? slash + 1 : pattern);
        screen_fill(b.col, b.row, b.cols, b.rows, C_WINDOW);
        ui_edit_draw(&field, (struct ui_rect){ b.col + 1, b.row, b.cols - 2, 1 }, C_WTEXT, C_FIELD, C_ON_FOCUS(0x2A2E32), C_FOCUS);
        ui_list_draw(&rows); screen_flush();
        int key = edit_modal_wait(NULL), mods = keys_modifiers();
        if (quit_requested || key == 27) break;
        if (!key || key == K_SHOWN) continue;
        struct ui_input in = ui_input_decode(key, mods, 0);
        int changed = 0;
        char before[sizeof query];
        base_copy_z(before, sizeof before, query);
        if (key == K_POINTER) {
            const struct pointer_event *e = in.pointer.event;
            int on_field = e && (field.dragging || (e->col >= field.area.col && e->col - field.area.col < field.area.cols &&
                                                    e->row >= field.area.row && e->row - field.area.row < field.area.rows));
            if (on_field && field_step(&field, &in)) changed = strcmp(before, query) != 0;
            else {
                if (ui_list_step(&rows, &in) && (in.pointer_kind == UI_POINTER_CLICK || in.pointer_kind == UI_POINTER_DOUBLE)) {
                    open_idx = rows.selected;
                    break;
                }
                if (e && e->pressed && (e->button == BTN_LEFT || e->button == BTN_RIGHT) &&
                    (e->col < b.col || e->col >= b.col + b.cols || e->row < b.row || e->row >= b.row + b.rows)) break;
                continue;
            }
        } else {
            const char *commit = NULL, *notice = NULL;
            int taken = prompt_ime(&in, &commit, &notice, NULL);
            changed = commit && *commit;
            if (notice) say_toast(notice);
            if (changed) ui_edit_replace(&field, commit);
            if (!taken) {
                if (key == '\n') { open_idx = rows.selected; break; }
                if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN) {
                    ui_list_step(&rows, &in);
                    continue;
                }
                int rkey = real_key(key, mods);
                field_step(&field, &(struct ui_input){ .key = rkey, .mods = mods, .action = key_meaning(rkey, mods) });
                changed |= strcmp(before, query) != 0;
            }
        }
        if (changed) {
            size_t len = strcspn(query, ":");
            if (strlen(pattern) != len || strncmp(pattern, query, len)) {
                snprintf(pattern, sizeof pattern, "%.*s", (int)len, query);
                qo_filter(pattern);
            }
            rows.selected = total_views > 1 && qo.nshown > 1 && !query[0];
            rows.top = 0;
        }
    }
    /* slotReturnPressed: the document shown, or the file opened, in the active
     * view; then the line and column after the text's ":". */
    if (open_idx >= 0 && open_idx < qo.nshown) {
        struct qo_entry *e = &qo.e[qo.shown[open_idx]];
        struct doc *d = live_document(e->doc);
        if (d) { show_doc(active, d); follow_project(); }
        else if (e->path[0]) d = open_file(e->path);
        struct tab *t = cur_tab();
        const char *colon = strchr(query, ':');
        if (d && t && t->doc == d && colon) {
            char *end;
            long line = strtol(colon + 1, &end, 10), col = 1;
            if (end != colon + 1) {
                if (*end == ':') col = strtol(end + 1, NULL, 10);
                line = line < 1 ? 1 : (size_t)line > d->buf.lines ? (long)d->buf.lines : line;
                size_t ls = line_start(d, (size_t)line - 1);
                t->cursor = t->anchor = ls + MIN(col > 1 ? (size_t)col - 1 : 0, buffer_line_length(&d->buf, (size_t)line - 1));
                show_cursor(active, t, 1);
            }
        }
        editor_focus_set(FOCUS_VIEW);
    }
    qo_free();
}
