/*
 * The Documents tool view and Ctrl+Tab's list of documents, two of Kate's
 * default plugins (apps/lib/katepluginmanager.cpp: katefiletreeplugin,
 * tabswitcherplugin). Included in edit.c.
 *
 * Documents (addons/filetree, the handbook's "The Documents List"): in the
 * left sidebar, its toolbar shown; Tree Mode, the folders around the open
 * documents (the deepest folder holding a group of them a root, roots of the
 * same name told apart by their parents, as KateFileTreeModel builds them),
 * folders first, sorted by document name; the active document selected and
 * its folders opened; a modified one with its mark; the recently viewed and
 * edited ones shaded. A click shows a document; the context menu closes
 * documents, reloads them, copies their location, and sets the view mode
 * and the sorting. Alt+Up and Alt+Down are Previous and Next Document.
 *
 * Document Switcher (addons/tabswitcher): Ctrl+Tab and Ctrl+Shift+Tab open
 * the list of documents, the last used first, at the next or the previous
 * one; with Ctrl held, Tab and Shift+Tab, Up, Down, Home, End and a letter
 * move in it, Ctrl+W closes the selected document, Esc cancels; Ctrl's
 * release, or a click, switches to the selected one.
 */
enum { DOCS_SORT_NAME, DOCS_SORT_PATH, DOCS_SORT_OPENING };
static int docs_list_mode;   /* listMode: off, Tree Mode */
static int docs_sort;        /* sortRole: Qt::DisplayRole, the document's name */
static char **docs_open_dirs;   /* the folders expanded */
static int ndocs_open_dirs;
static struct doc *docs_shown_active; /* the active document the last time the list was made */

#define DOCS_MAX_ROWS 2048
#define DOCS_EMPTY    DOCS_MAX_ROWS /* the list's empty part */
struct docrow {
    struct doc *doc;         /* NULL: a folder */
    char *path;              /* the folder's */
    char name[256];
    int depth;
};
static struct docrow docs_rows[DOCS_MAX_ROWS];
static int ndocs_rows;
static unsigned long docs_open_dirs_gen;
/* What the rows were made from; compared whole, so it has no padding. */
static struct docs_rows_key {
    uint64_t hash;
    unsigned long dirs_gen;
    struct doc *active;
    int valid, ndocs, list_mode, sort;
} docs_rows_key;

static struct {
    int valid, ndocs, nspaces;
    uint32_t base, focus;
    uint64_t hash;
    uint32_t *colors;        /* in the order of docs */
    int cap;
} docs_shade_cache;

static const char *last_part(const char *path)
{
    const char *s = strrchr(path, '/');
    return s && s[1] ? s + 1 : path;
}

/* on < 0: query; on == 0: collapse; on > 0: expand. Returns 1 if expanded. */
static int docs_expanded_op(const char *path, int on)
{
    for (int i = 0; i < ndocs_open_dirs; i++) {
        if (strcmp(docs_open_dirs[i], path) == 0) {
            if (on == 0) {
                free(docs_open_dirs[i]);
                docs_open_dirs[i] = docs_open_dirs[--ndocs_open_dirs];
                docs_open_dirs_gen++;
                return 0;
            }
            return 1;
        }
    }
    if (on > 0) {
        char **more = realloc(docs_open_dirs, (size_t)(ndocs_open_dirs + 1) * sizeof *more);
        if (more) {
            docs_open_dirs = more;
            if ((docs_open_dirs[ndocs_open_dirs] = strdup(path))) { ndocs_open_dirs++; docs_open_dirs_gen++; return 1; }
        }
    }
    return 0;
}

struct docchild {
    struct doc *doc;
    char *path;
    const char *name;
    int order;
};

static int docchild_cmp(const void *pa, const void *pb)
{
    const struct docchild *a = pa, *b = pb;
    if (!a->doc != !b->doc) return a->doc ? 1 : -1; /* folders first */
    if (docs_sort == DOCS_SORT_OPENING) return a->order - b->order;
    if (docs_sort == DOCS_SORT_PATH) {
        int c = strcmp(a->doc ? a->doc->path : a->path, b->doc ? b->doc->path : b->path);
        if (c) return c;
    }
    int c = natural_cmp(a->name, b->name, 0); /* base/text.c: QCollator, case-insensitive, numeric */
    return c ? c : a->order - b->order;
}

/* Sorted children of either the virtual root or a folder in Tree Mode. */
static void docs_children(struct docrow *rows, int *n, int max, struct docchild *kids, int nk, const char *dir,
                          int depth, int all, struct doc *reveal)
{
    if (dir) {
        kids = calloc((size_t)ndocs + 1, sizeof *kids);
        size_t dl = strcmp(dir, "/") == 0 ? 0 : strlen(dir);
        for (int i = 0; kids && i < ndocs; i++) {
            struct doc *d = docs[i];
            if (!d->path[0] || !base_path_has_prefix(d->path, dir)) continue;
            const char *rest = d->path + dl + 1, *slash = strchr(rest, '/');
            if (!slash) { kids[nk++] = (struct docchild){ d, NULL, last_part(d->path), i }; continue; }
            char sub[PATH_MAX];
            snprintf(sub, sizeof sub, "%.*s", (int)(slash - d->path), d->path);
            int k = 0;
            while (k < nk && !(kids[k].path && strcmp(kids[k].path, sub) == 0)) k++;
            if (k == nk) {
                char *name = strdup(sub);
                if (name) kids[nk++] = (struct docchild){ NULL, name, last_part(name), i };
            }
        }
    }
    if (nk > 1) qsort(kids, (size_t)nk, sizeof *kids, docchild_cmp);
    for (int k = 0; k < nk; k++) {
        struct docchild *c = &kids[k];
        if (!c->doc && reveal && reveal->path[0] && base_path_has_prefix(reveal->path, c->path))
            docs_expanded_op(c->path, 1);
        if (*n < max) {
            struct docrow *r = &rows[(*n)++];
            r->doc = c->doc;
            r->path = c->path ? strdup(c->path) : NULL;
            base_copy_z(r->name, sizeof r->name, c->name);
            r->depth = depth;
        }
        if (!c->doc && (all || docs_expanded_op(c->path, -1))) docs_children(rows, n, max, NULL, 0, c->path, depth + 1, all, reveal);
    }
    if (dir) {
        for (int k = 0; k < nk; k++) free(kids[k].path);
        free(kids);
    }
}

/* The list's rows: with all, every folder open (the documents' order for
 * Previous and Next Document). reveal: the folders of that document opened. */
static void docs_build(int all, struct doc *reveal)
{
    for (int i = 0; i < ndocs_rows; i++) free(docs_rows[i].path);
    docs_rows_key.valid = 0;
    int n = 0, nroots = 0, nt = 0;
    struct docchild *top = calloc((size_t)ndocs + 1, sizeof *top);
    char **roots = docs_list_mode ? NULL : calloc((size_t)(ndocs ? ndocs : 1), sizeof *roots);
    for (int i = 0; roots && i < ndocs; i++) {
        if (!docs[i]->path[0]) continue;
        char dir[PATH_MAX], other[PATH_MAX];
        if (base_path_parent(docs[i]->path, dir, sizeof dir) < 0) continue;
        int held = 0;
        for (int k = 0; k < ndocs && !held; k++) {
            if (k == i || !docs[k]->path[0]) continue;
            if (base_path_parent(docs[k]->path, other, sizeof other) < 0) continue;
            held = strcmp(other, dir) != 0 && base_path_has_prefix(dir, other);
        }
        for (int k = 0; k < nroots && !held; k++) held = strcmp(roots[k], dir) == 0;
        if (!held && (roots[nroots] = strdup(dir))) nroots++;
    }
    for (int round = 0; roots && round < 64; round++) {
        int changed = 0;
        for (int i = 0; i < nroots && !changed; i++)
            for (int k = i + 1; k < nroots && !changed; k++)
                if (strcmp(last_part(roots[i]), last_part(roots[k])) == 0)
                    for (int j = 0; j < 2; j++) {
                        char *r = roots[j ? k : i], *slash = strrchr(r, '/');
                        if (slash && slash != r) { *slash = '\0'; changed = 1; }
                    }
        if (!changed) break;
        for (int i = 0; i < nroots; i++)
            for (int k = 0; k < nroots; k++)
                if (k != i && roots[i] && roots[k] && base_path_has_prefix(roots[k], roots[i])) {
                    free(roots[k]); roots[k] = NULL;
                }
        int w = 0;
        for (int i = 0; i < nroots; i++) if (roots[i]) roots[w++] = roots[i];
        nroots = w;
    }
    for (int i = 0; top && i < nroots; i++) {
        int order = ndocs;
        for (int k = 0; k < ndocs; k++)
            if (docs[k]->path[0] && base_path_has_prefix(docs[k]->path, roots[i]) && k < order) order = k;
        top[nt++] = (struct docchild){ NULL, roots[i], last_part(roots[i]), order };
    }
    char dname[ndocs ? ndocs : 1][256];
    for (int i = 0; top && i < ndocs; i++) {
        if (!docs_list_mode && docs[i]->path[0]) continue;
        doc_name(docs[i], dname[i], sizeof dname[i]); /* List Mode, and documents without a file: documentName */
        top[nt++] = (struct docchild){ docs[i], NULL, dname[i], i };
    }
    docs_children(docs_rows, &n, DOCS_MAX_ROWS, top, nt, NULL, 0, all, reveal);
    for (int i = 0; i < nroots; i++) free(roots[i]);
    free(roots);
    free(top);
    ndocs_rows = n;
}

static int long_desc_cmp(const void *pa, const void *pb)
{
    long a = *(const long *)pa, b = *(const long *)pb;
    return a < b ? 1 : a > b ? -1 : 0;
}

static const struct { const char *label; enum editor_action action; } docs_toolbar[] = {
    { N_("New"), EA_NEW }, { N_("Open"), EA_OPEN }, { N_("Save"), EA_SAVE },
    { N_("Save As"), EA_SAVE_AS }, { N_("Prev"), EA_PREV_DOCUMENT }, { N_("Next"), EA_NEXT_DOCUMENT },
};

static void docs_draw_row(int i, struct ui_rect area, int selected, void *arg)
{
    (void)selected;
    struct docrow *r = &docs_rows[i];
    int on = r->doc && r->doc == arg;
    int idx = r->doc ? ui_of(r->doc)->shade_idx : -1;
    uint32_t bg = on ? C_FOCUS : docs_shade_cache.valid && idx >= 0 && idx < ndocs ?
                  docs_shade_cache.colors[idx] : C_WINDOW;
    const char *mark = !r->doc ? (docs_expanded_op(r->path, -1) ? "- " : "+ ") :
                       r->doc->disk != DISK_NONE ? "! " : doc_modified(r->doc) ? "* " : "  ";
    side_row(area, r->depth, mark, r->name, on ? C_ON_FOCUS(0xFFFFFF) : !r->doc ? C_LINK : C_WTEXT, bg);
}

static void docs_prepare(void)
{
    struct tab *cur = cur_tab();
    struct doc *a = cur ? cur->doc : NULL;
    uint64_t h = UINT64_C(14695981039346656037);
    for (int i = 0; i < ndocs; i++) {
        struct doc *d = docs[i];
        struct docui *u = ui_of(d);
        h = base_fnv1a(h, &d, sizeof d);
        h = base_fnv1a(h, d->path, strlen(d->path) + 1);
        h = base_fnv1a(h, u->base, strlen(u->base) + 1);
        h = base_fnv1a(h, &u->number, sizeof u->number);
    }
    struct docs_rows_key key = { .hash = h, .dirs_gen = docs_open_dirs_gen, .active = a,
                                 .valid = 1, .ndocs = ndocs, .list_mode = docs_list_mode, .sort = docs_sort };
    int height = screen_rows() - 4;
    if (memcmp(&key, &docs_rows_key, sizeof key) != 0) {
        docs_build(0, a != docs_shown_active ? a : NULL);
        if (a != docs_shown_active) {
            docs_shown_active = a;
            for (int i = 0; i < ndocs_rows; i++) {
                if (docs_rows[i].doc && docs_rows[i].doc == a) {
                    if (i < docs_top) docs_top = i; /* scrollTo */
                    if (height > 0 && i >= docs_top + height) docs_top = i - height + 1;
                }
            }
        }
        docs_rows_key = key;
    }
    int x = 1;
    for (size_t i = 0; i < G_N_ELEMENTS(docs_toolbar); i++) {
        const char *btn = _(docs_toolbar[i].label);
        int n = ui_cells(btn);
        if (x + n > SIDE_W - 1) break;
        ui_put_fit(x, 3, btn, SIDE_W - x, 0, C_LINK, C_WINDOW);
        ui_hit(x, 3, n, 1, HIT_DOCBAR + i);
        x += n + 1;
    }
    ui_hit(0, 4, SIDE_W, height, HIT_DOCROW + DOCS_EMPTY);
    /* The shading of the history (KateFileTreeModel::updateBackgrounds): the
     * last ten documents viewed in the view shade, the last ten edited in the
     * edit shade blended in, the most recent strongest. */
    uint32_t base = C_WINDOW, focus = C_FOCUS;
    uint64_t sh = UINT64_C(14695981039346656037);
    for (int i = 0; i < ndocs; i++) {
        struct doc *di = docs[i];
        long ed = ui_of(di)->edited;
        sh = base_fnv1a(base_fnv1a(sh, &di, sizeof di), &ed, sizeof ed);
    }
    for (int s = 0; s < nspaces; s++) {
        sh = base_fnv1a(sh, &spaces[s].ntabs, sizeof spaces[s].ntabs);
        for (int k = 0; k < spaces[s].ntabs; k++) {
            struct doc *td = spaces[s].tabs[k].doc;
            long used = spaces[s].tabs[k].used;
            sh = base_fnv1a(base_fnv1a(sh, &td, sizeof td), &used, sizeof used);
        }
    }
    if (!(docs_shade_cache.valid && docs_shade_cache.ndocs == ndocs && docs_shade_cache.nspaces == nspaces &&
          docs_shade_cache.base == base && docs_shade_cache.focus == focus && docs_shade_cache.hash == sh)) {
        if (ndocs > docs_shade_cache.cap) {
            int cap = docs_shade_cache.cap ? docs_shade_cache.cap : 32;
            while (cap < ndocs) cap *= 2;
            uint32_t *more = reallocarray(docs_shade_cache.colors, (size_t)cap, sizeof *more);
            if (!more) { docs_shade_cache.valid = 0; goto ready; }
            docs_shade_cache.colors = more; docs_shade_cache.cap = cap;
        }
        enum { HISTORY = 10 };
        long *lv_all = calloc(3 * (size_t)(ndocs ? ndocs : 1), sizeof *lv_all);
        if (!lv_all) { docs_shade_cache.valid = 0; goto ready; }
        long *lv_sorted = lv_all + ndocs, *ed_sorted = lv_sorted + ndocs;
        for (int i = 0; i < ndocs; i++) ui_of(docs[i])->shade_idx = i;
        for (int s = 0; s < nspaces; s++) for (int k = 0; k < spaces[s].ntabs; k++) {
            struct doc *td = spaces[s].tabs[k].doc;
            int idx = ui_of(td)->shade_idx;
            if (idx >= 0 && idx < ndocs && docs[idx] == td && spaces[s].tabs[k].used > lv_all[idx])
                lv_all[idx] = spaces[s].tabs[k].used;
        }
        int n_lv = 0, n_ed = 0;
        for (int i = 0; i < ndocs; i++) {
            if (lv_all[i] > 0) lv_sorted[n_lv++] = lv_all[i];
            if (ui_of(docs[i])->edited > 0) ed_sorted[n_ed++] = ui_of(docs[i])->edited;
        }
        if (n_lv > 1) qsort(lv_sorted, (size_t)n_lv, sizeof *lv_sorted, long_desc_cmp);
        if (n_ed > 1) qsort(ed_sorted, (size_t)n_ed, sizeof *ed_sorted, long_desc_cmp);
        int hc = MIN(n_lv, HISTORY), ec = MIN(n_ed, HISTORY);
        uint32_t vshade = theme_mix(base, 0x9B59B6, 77), eshade = theme_mix(base, focus, 77);
        for (int i = 0; i < ndocs; i++) {
            long vals[2] = { lv_all[i], ui_of(docs[i])->edited };
            const long *arrs[2] = { lv_sorted, ed_sorted };
            int counts[2] = { n_lv, n_ed }, ranks[2] = { 0, 0 };
            for (int k = 0; k < 2; k++) if (vals[k] > 0) {
                int lo = 0, hi = counts[k];
                while (lo < hi) {
                    int mid = lo + (hi - lo) / 2;
                    if (arrs[k][mid] >= vals[k]) lo = mid + 1; else hi = mid;
                }
                if (lo <= HISTORY) ranks[k] = lo;
            }
            int view = ranks[0], edit = ranks[1];
            if (!view && !edit) { docs_shade_cache.colors[i] = base; continue; }
            uint32_t shade = vshade;
            if (edit > 0) {
                int v = hc - view, e = (ec - edit + 1) * (ec - edit + 1);
                shade = theme_mix(shade, eshade, e * 255 / MAX(v + e, 1));
            }
            double t = hc ? (double)(hc - view + 1) / hc : 1;
            docs_shade_cache.colors[i] = theme_mix(base, shade, t >= 1 ? 255 : (int)(t * 255));
        }
        free(lv_all);
        docs_shade_cache.valid = 1; docs_shade_cache.ndocs = ndocs; docs_shade_cache.nspaces = nspaces;
        docs_shade_cache.base = base; docs_shade_cache.focus = focus; docs_shade_cache.hash = sh;
    }
ready:
    sidebar_rows = (struct ui_list){ .area = { 0, 4, SIDE_W, height }, .count = ndocs_rows, .top = docs_top,
        .selected = -1, .wheel_rows = WHEEL_LINES, .flags = UI_LIST_WHEEL_SCROLL, .hit_base = HIT_DOCROW,
        .draw = docs_draw_row, .arg = a };
}

static void docs_forget(struct doc *d)
{
    if (docs_shown_active == d) docs_shown_active = NULL;
    docs_rows_key.valid = docs_shade_cache.valid = 0;
}

static void docs_activate(struct doc *d)
{
    if (!d) return;
    show_doc(active, d);
    bar.focus = FOCUS_VIEW;
    tree_focus = 0;
    follow_project();
}

enum { DOCS_OPEN, DOCS_COPY, DOCS_RELOAD, DOCS_CLOSE, DOCS_CLOSE_OTHER, DOCS_EXPAND, DOCS_COLLAPSE, DOCS_TREE,
       DOCS_LIST, DOCS_BY_NAME, DOCS_BY_PATH, DOCS_BY_OPENING };

static unsigned docs_command_state(int id, void *arg)
{
    int row = *(const int *)arg;
    const struct docrow *r = row >= 0 && row < ndocs_rows ? &docs_rows[row] : NULL;
    int folder = r && !r->doc, file = r && r->doc && r->doc->path[0];
    switch (id) {
    case DOCS_OPEN: case DOCS_RELOAD: return folder || file ? 0 : UI_CMD_HIDDEN;
    case DOCS_COPY: case DOCS_CLOSE_OTHER: return file ? 0 : UI_CMD_HIDDEN;
    case DOCS_CLOSE: return r ? 0 : UI_CMD_HIDDEN;
    case DOCS_EXPAND: case DOCS_COLLAPSE: return folder ? 0 : UI_CMD_HIDDEN;
    default:
        return UI_CMD_RADIO | ((id < DOCS_BY_NAME ? docs_list_mode == id - DOCS_TREE :
                                                   docs_sort == id - DOCS_BY_NAME) ? UI_CMD_CHECKED : 0);
    }
}

static int docs_command(int id, void *arg)
{
    int row = *(const int *)arg;
    struct docrow *r = row >= 0 && row < ndocs_rows ? &docs_rows[row] : NULL;
    if (id >= DOCS_BY_NAME) { docs_sort = id - DOCS_BY_NAME; return 1; }
    if (id >= DOCS_TREE) { docs_list_mode = id - DOCS_TREE; return 1; }
    if (id == DOCS_RELOAD || id == DOCS_CLOSE || id == DOCS_CLOSE_OTHER) {
        const struct docrow *parent = r;
        if (id == DOCS_CLOSE_OTHER) {
            parent = NULL;
            for (int i = row - 1; i >= 0; i--) if (!docs_rows[i].doc && docs_rows[i].depth < r->depth) {
                parent = &docs_rows[i];
                break;
            }
        }
        struct doc *list[ndocs ? ndocs : 1];
        int count = 0;
        for (int i = 0; i < ndocs; i++) {
            struct doc *d = docs[i];
            if (id == DOCS_CLOSE_OTHER && d == r->doc) continue;
            if (!parent || (parent->doc ? d == parent->doc : base_path_has_prefix(d->path, parent->path)))
                list[count++] = d;
        }
        for (int i = 0; i < count; i++) {
            struct doc *d = list[i];
            if (id == DOCS_RELOAD) {
                if (d->path[0] && (!doc_modified(d) || query_close(d))) reload(d);
            } else {
                int live = 0;
                for (int j = 0; j < ndocs; j++) live |= docs[j] == d;
                if (live && !close_doc(d)) break;
            }
        }
        if (id != DOCS_RELOAD) follow_project();
        return 1;
    }
    switch (id) {
    case DOCS_OPEN: editor_dispatch(EA_OPEN, active, 0); break;
    case DOCS_COPY: clipboard_set(0, r->doc->path, strlen(r->doc->path)); break;
    case DOCS_EXPAND:
    case DOCS_COLLAPSE:
        for (int i = row; i < ndocs_rows && (i == row || docs_rows[i].depth > r->depth); i++)
            if (!docs_rows[i].doc) docs_expanded_op(docs_rows[i].path, id == DOCS_EXPAND);
        if (id == DOCS_EXPAND) {
            /* Expand the unseen descendants of this folder, too. */
            char path[PATH_MAX];
            base_copy_z(path, sizeof path, r->path);
            docs_build(1, NULL);
            for (int i = 0; i < ndocs_rows; i++)
                if (!docs_rows[i].doc && base_path_has_prefix(docs_rows[i].path, path))
                    docs_expanded_op(docs_rows[i].path, 1);
        }
        break;
    }
    return 1;
}

static int docs_pointer(int id, const struct pointer_event *e)
{
    if (id >= HIT_DOCBAR && id < HIT_DOCBAR + (int)(sizeof docs_toolbar / sizeof *docs_toolbar) && e->button == BTN_LEFT)
        return editor_dispatch(docs_toolbar[id - HIT_DOCBAR].action, active, 0);
    if (id < HIT_DOCROW || id > HIT_DOCROW + DOCS_EMPTY) return 0;
    int row = id - HIT_DOCROW;
    if (e->button == BTN_RIGHT) {
        static const char *const labels[] = {
            [DOCS_OPEN] = N_("Open..."), [DOCS_COPY] = N_("Copy Location"), [DOCS_RELOAD] = N_("Reload"),
            [DOCS_CLOSE] = N_("Close"), [DOCS_CLOSE_OTHER] = N_("Close Other"), [DOCS_EXPAND] = N_("Expand Recursively"),
            [DOCS_COLLAPSE] = N_("Collapse Recursively"), [DOCS_TREE] = N_("Tree Mode"), [DOCS_LIST] = N_("List Mode"),
            [DOCS_BY_NAME] = N_("Sort By Document Name"), [DOCS_BY_PATH] = N_("Sort By Document Path"),
            [DOCS_BY_OPENING] = N_("Sort By Opening Order"),
        };
        int target = row == DOCS_EMPTY ? -1 : row;
        struct ui_command rows[G_N_ELEMENTS(labels)];
        for (size_t i = 0; i < G_N_ELEMENTS(rows); i++) rows[i] =
            (struct ui_command){ .id = (int)i, .projections = UI_CMD_MENU, .name = labels[i], .state = docs_command_state };
        edit_modal_result(ui_command_menu(&(struct ui_command_set){ rows, G_N_ELEMENTS(rows), docs_command, &target }, e->col, e->row));
        return 1;
    }
    if (e->button != BTN_LEFT) return 0;
    struct ui_input in = { .key = K_POINTER, .pointer_kind = UI_POINTER_CLICK, .pointer.hit = id };
    if (ui_list_step(&sidebar_rows, &in)) {
        struct docrow *r = &docs_rows[sidebar_rows.selected];
        if (r->doc) docs_activate(r->doc);
        else if (side_row_opens(e, 1, r->depth)) docs_expanded_op(r->path, !docs_expanded_op(r->path, -1));
    }
    return 1;
}

/*
 * The document switcher.
 */
static struct {
    struct ui_list rows;
    int held;                /* opened with Ctrl held: its release switches */
    struct doc **list;
    int path_cols;
    size_t prefix;
} doc_switcher;

static int switcher_open(void)
{
    return doc_switcher.rows.count > 0;
}

static int sw_by_use(const void *pa, const void *pb)
{
    long a = ui_of(*(struct doc *const *)pa)->raised, b = ui_of(*(struct doc *const *)pb)->raised;
    return a < b ? 1 : a > b ? -1 : 0;
}

/* The documents, the last raised (shown, or created) first. */
static void switcher_list(void)
{
    free(doc_switcher.list);
    doc_switcher.list = malloc((size_t)(ndocs ? ndocs : 1) * sizeof *doc_switcher.list);
    doc_switcher.rows.count = doc_switcher.list ? ndocs : 0;
    if (doc_switcher.rows.count) memcpy(doc_switcher.list, docs, (size_t)doc_switcher.rows.count * sizeof *docs);
    if (doc_switcher.rows.count > 1) qsort(doc_switcher.list, (size_t)doc_switcher.rows.count, sizeof *doc_switcher.list, sw_by_use);
}

static void switcher_close(int activate)
{
    if (activate && doc_switcher.rows.selected >= 0 && doc_switcher.rows.selected < doc_switcher.rows.count) docs_activate(doc_switcher.list[doc_switcher.rows.selected]);
    free(doc_switcher.list);
    doc_switcher.list = NULL;
    doc_switcher.rows.count = 0;
    doc_switcher.rows.top = 0;
}

/* walk(from, to): opening at from + step, then on, round. */
static void switcher_walk(int backward)
{
    if (!switcher_open()) {
        switcher_list();
        if (doc_switcher.rows.count <= 1) { switcher_close(0); return; }
        doc_switcher.rows.selected = backward ? doc_switcher.rows.count - 2 : 1;
    } else doc_switcher.rows.selected = (doc_switcher.rows.selected + (backward ? doc_switcher.rows.count - 1 : 1)) % doc_switcher.rows.count;
}

/* A row's two columns (TabswitcherFilesModel): the folder after the common
 * prefix of all, and the document's name. */
static void switcher_texts(int i, size_t prefix, char *name, size_t nsize, char *path, size_t psize)
{
    struct doc *d = doc_switcher.list[i];
    doc_name(d, name, nsize);
    path[0] = '\0';
    if (d->path[0] && strlen(d->path) > prefix) {
        const char *base = strrchr(d->path, '/');
        int len = (int)(base - d->path) - (int)prefix;
        if (len > 0) snprintf(path, psize, "%.*s", len, d->path + prefix);
    }
}

static void switcher_row(int i, struct ui_rect r, int selected, void *arg)
{
    (void)arg;
    uint32_t bg = selected ? C_FOCUS : C_WINDOW;
    char name[256], path[512];
    switcher_texts(i, doc_switcher.prefix, name, sizeof name, path, sizeof path);
    screen_fill(r.col, r.row, r.cols, 1, bg);
    int pw = doc_switcher.path_cols, pc = ui_cells(path);
    ui_put_fit(r.col + 1 + MAX(pw - pc, 0), r.row, path, MIN(pw, pc), 0, selected ? C_ON_FOCUS(0x2A2E32) : C_DIM, bg);
    ui_put_fit(r.col + 2 + pw, r.row, name, r.cols - pw - 3, 0, selected ? C_ON_FOCUS(0xFFFFFF) : C_WTEXT, bg);
}

static void switcher_draw(void)
{
    if (!switcher_open()) return;
    int cols = screen_cols(), rows = screen_rows(), wide = 0, wpath = 0, paths = 0;
    const char *first = NULL;
    size_t prefix = 0;
    for (int i = 0; i < doc_switcher.rows.count; i++) {
        const char *p = doc_switcher.list[i]->path;
        if (!p[0]) continue;
        paths++;
        if (!first) { first = p; prefix = strlen(p); continue; }
        size_t k = 0;
        while (k < prefix && p[k] == first[k]) k++;
        prefix = k;
    }
    if (paths < 2 || !first) prefix = 0;
    else { while (prefix > 0 && first[prefix - 1] != '/') prefix--; if (prefix <= 1) prefix = 0; }
    char name[256], path[512];
    for (int i = 0; i < doc_switcher.rows.count; i++) {
        switcher_texts(i, prefix, name, sizeof name, path, sizeof path);
        int n = ui_cells(name), p = ui_cells(path);
        wide = n > wide ? n : wide;
        wpath = p > wpath ? p : wpath;
    }
    int w = MIN(wpath + wide + 5, cols * 3 / 4), h = MIN(MAX(doc_switcher.rows.count, 6), rows * 3 / 4);
    doc_switcher.rows.area = (struct ui_rect){ (cols - w) / 2, (rows - h) / 2, w, h };
    doc_switcher.path_cols = MAX(0, MIN(wpath, w - wide - 4));
    doc_switcher.prefix = prefix;
    doc_switcher.rows.wheel_rows = 1;
    doc_switcher.rows.hit_base = HIT_SWITCHER;
    doc_switcher.rows.draw = switcher_row;
    screen_fill(doc_switcher.rows.area.col, doc_switcher.rows.area.row, w, h, C_WINDOW);
    ui_list_draw(&doc_switcher.rows);
}

static int switcher_pointer(int id, const struct pointer_event *e)
{
    if (!switcher_open()) return 0;
    struct ui_rect area = doc_switcher.rows.area;
    struct ui_input in = ui_input_decode(K_POINTER, keys_modifiers(), 0);
    int inside = e->col >= area.col && e->col < area.col + area.cols &&
                 e->row >= area.row && e->row < area.row + area.rows;
    if (inside && ui_list_step(&doc_switcher.rows, &in)) {
        if (id >= HIT_SWITCHER && (in.pointer_kind == UI_POINTER_CLICK || in.pointer_kind == UI_POINTER_DOUBLE))
            switcher_close(1);
    } else if (!inside && e->button && e->pressed && !e->cancelled) switcher_close(0);
    screen_cursor(CURSOR_ARROW);
    return 1;
}
