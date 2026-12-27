/*
 * view-pdf-ui.inc, a part of view.c: a PDF's annotations, form fields,
 * signatures and saving, as Okular has them, by view-render's VIEW_PDF_*
 * (view-pdf.c on MuPDF's journal: the document is edited there, and only
 * what view-render answers is shown here).
 *
 * From Okular's handbook (Annotations, Forms, Signatures, the File and Edit
 * menus) and its sources (part/annotationactionhandler.cpp's tools and keys,
 * part/data/tools.xml's defaults, part/pageviewmouseannotation.cpp's
 * selection, core/annotations.cpp's canBeMoved and canBeResized,
 * part/formwidgets.cpp, part/annotationmodel.cpp, gui/signaturemodel.cpp
 * and gui/signatureguiutils.cpp's texts):
 *   F6 (Tools > Annotations): the annotation toolbar. Its tools, and Alt+1
 *   to Alt+8 and Alt+0: Highlighter, Underline, Squiggle, Strike Out,
 *   Typewriter, Inline Note, Popup Note, Freehand Line, Rectangle; with the
 *   toolbar shown, 1 to 9 its first nine. Esc stops annotating; Keep Active
 *   (Okular's default) keeps the tool after use. Shift: squares and circles,
 *   lines at 15 degree steps.
 *   Browse: a click on an annotation selects it; dragged it moves (not the
 *   text markups), by one of its 8 handles it is resized (Inline Note,
 *   Typewriter, Stamp, Rectangle, Ellipse); Del deletes it, Esc unselects
 *   it, a double click edits its text; the right button: Open Pop-up Note,
 *   Copy Text to Clipboard, Delete, Properties.
 *   Ctrl+Z, Ctrl+Shift+Z: undo, redo. Ctrl+S, Ctrl+Shift+S: Save, Save As.
 *   Closing, reloading or quitting with unsaved changes asks to save or
 *   discard them (Okular's queryClose).
 *   View > Show Forms: Tab and Shift+Tab go from field to field; Space
 *   toggles a check box, chooses a radio button, opens a choice's options;
 *   Up and Down choose in a combo box; a text field takes what is typed
 *   (Enter edits its text), up to its MaxLen; a value the document's
 *   validation rejects is shown, and the field keeps its old one.
 *   The sidebar's Annotations panel (by page) and, when there are some,
 *   its Signatures panel.
 */

static int utf8_count(const char *s)
{
    int n = 0;
    for (; *s; s++) n += ((unsigned char)*s & 0xC0) != 0x80;
    return n;
}

/* The author of new annotations: the user's full name (Okular's identity). */
static const char *user_name(void)
{
    static char name[256];
    struct passwd *pw = getpwuid(VIEW_USER);
    name[0] = '\0';
    for (int pass = 0; pass < 2 && !name[0]; pass++) {
        const char *src = !pw ? NULL : pass == 0 ? pw->pw_gecos : pw->pw_name;
        if (!src || !*src) continue;
        size_t len = pass == 0 ? strcspn(src, ",") : strlen(src), room = sizeof name - 1;
        if (base_utf8_valid(src, len)) base_copy_z(name, ui_cut(src, INT_MAX, len < room ? len : room) + 1, src);
    }
    return name;
}

/* An edit of an annotation or a field. For creation, object is the drawing tool. */
static struct job pdf_edit(int op, int page, int object, int generation,
                           const struct view_rect *box, unsigned mask, const struct pdf_style *style)
{
    struct job j = job_at(J_PDF_EDIT, page);
    j.req.op = op; j.req.mask = mask;
    struct pdf_style defaults;
    if (op != VIEW_PDF_CREATE) {
        j.req.object = object; j.req.generation = generation;
    } else {
        int t = object;
        j.req.mode = tools[t].type;
        defaults = (struct pdf_style){ pdf.set[t].rgb, pdf.set[t].width, pdf.set[t].opacity,
            t == T_STAMP ? pdf.stamp : t == T_POPUP ? "Note" : NULL, 1 };
        style = &defaults;
        base_copy_z(j.req.author, sizeof j.req.author, user_name());
        if (t == T_LINE || t == T_POLYGON || t == T_INK) {
            j.req.count = pdf.npts;
            if (t == T_INK) { j.req.strokes = 1; j.req.stroke[0] = pdf.npts; }
            memcpy(j.req.points, pdf.pts, sizeof pdf.pts[0] * 2 * (size_t)pdf.npts);
        }
    }
    if (style) {
        j.req.color_n = 3;
        for (int k = 0; k < 3; k++) j.req.color[k] = (float)(style->rgb >> (16 - 8 * k) & 0xFF) / 255;
        j.req.opacity = style->opacity;
        j.req.width = style->width;
        if (style->icon) base_copy_z(j.req.icon, sizeof j.req.icon, style->icon);
    }
    if (box) {
        j.req.ax = fminf(box->x0, box->x1); j.req.ay = fminf(box->y0, box->y1);
        j.req.bx = fmaxf(box->x0, box->x1); j.req.by = fmaxf(box->y0, box->y1);
    }
    return j;
}

enum pdf_style_slot { PS_COLOR, PS_WIDTH, PS_OPACITY, PS_ICON, PS_KEEP, PS_HIDE, PS_COUNT };
/* Tool defaults and existing annotations show the same style values. */
static void pdf_style_label(char *label, size_t size, int slot, const struct pdf_style *s, int type)
{
    switch (slot) {
    case PS_COLOR: {
        const char *name = "-";
        char hex[16];
        if (s && s->has_rgb) {
            snprintf(hex, sizeof hex, "#%06X", s->rgb & 0xFFFFFF);
            name = hex;
            for (int k = 0; k < NCOLORS; k++) if (colors[k].rgb == s->rgb) { name = _(colors[k].name); break; }
        }
        snprintf(label, size, _("Color: %s"), name);
        break;
    }
    case PS_WIDTH:
        if (s) snprintf(label, size, _("Width: %g"), s->width);
        else base_copy_z(label, size, _("Width: -"));
        break;
    case PS_OPACITY:
        if (s) snprintf(label, size, _("Opacity: %d%%"), (int)lround(s->opacity * 100));
        else base_copy_z(label, size, _("Opacity: -"));
        break;
    case PS_ICON:
        snprintf(label, size, type < 0 ? _("Stamp: %s") : type == VIEW_ANNOT_STAMP ?
                 _("Stamp symbol: %.60s") : _("Icon: %.60s"), s->icon);
        break;
    default:
        base_copy_z(label, size, slot == PS_KEEP ? _("Keep Active") : _("Hide"));
        break;
    }
}

/* The toolbar from row (drawn or not): the rows it takes. */
static int toolbar(int row, int draw)
{
    int start = (ax + cw - 1) / cw, col = start, rows = 1, cur = pdf.tool;
    struct pdf_style style = { pdf.set[cur].rgb, pdf.set[cur].width, pdf.set[cur].opacity, pdf.stamp, 1 };
    char label[64];
    for (int k = 1; k < T_COUNT + PS_COUNT; k++) {
        int t = k < T_COUNT ? k : 0, s = k - T_COUNT;
        if (t) base_copy_z(label, sizeof label, _(tools[t].name));
        else pdf_style_label(label, sizeof label, s, cur || s == PS_ICON ? &style : NULL, -1);
        int n = ui_cells(label) + 3;
        if (col + n > ncols && col > start) { col = start; row++; rows++; }
        if (draw && col + n - 1 <= ncols) {
            int id = t ? HIT_PDF_TOOL + t : HIT_PDF_SET + s, on = t ? cur == t : s == PS_KEEP && pdf.keep;
            if (on) ui_button_colored(col, row, label, id, ON_ACCENT, ACCENT);
            else ui_button(col, row, label, id);
        }
        col += n;
    }
    return rows;
}

/* Rows above the pages: the optional toolbar and the two dismissible notices. */
static int pdf_bars(unsigned *visible)
{
    unsigned bars = 0;
    if (pdf_on()) {
        if (pdf.flags & (VIEW_PDF_HAS_FORMS | VIEW_PDF_HAS_XFA)) bars |= PDF_BAR_FORMS;
        if (pdf.nsig_fields > 0) bars |= PDF_BAR_SIG;
        bars &= ~pdf.closed_bars;
    }
    if (visible) *visible = bars;
    return (pdf_on() && pdf.toolbar ? toolbar(0, 0) : 0) + !!(bars & PDF_BAR_FORMS) + !!(bars & PDF_BAR_SIG);
}

/* The annotations and fields of the pages, as view-render listed them. */
static int annot_can(const struct view_annot *a, int resize)
{
    int ed = a->editable && a->type != VIEW_ANNOT_OTHER && !(a->flags & (AF_READ_ONLY | AF_LOCKED)) && (pdf.flags & VIEW_PDF_CAN_ANNOTATE);
    return !resize ? ed : ed && (a->type == VIEW_ANNOT_FREE_TEXT || a->type == VIEW_ANNOT_STAMP ||
                                 a->type == VIEW_ANNOT_SQUARE || a->type == VIEW_ANNOT_CIRCLE);
}

/* Okular's caption of an annotation (gui/guiutils.cpp): by its type (a free
 * text with a border is an Inline Note), else by its PDF subtype. */
static const char *annot_caption(const struct view_annot *a)
{
    static const char *const captions[VIEW_ANNOT_OTHER] = {
        [VIEW_ANNOT_TEXT] = N_("Pop-up Note"), [VIEW_ANNOT_FREE_TEXT] = N_("Typewriter"),
        [VIEW_ANNOT_LINE] = N_("Straight Line"), [VIEW_ANNOT_SQUARE] = N_("Rectangle"),
        [VIEW_ANNOT_CIRCLE] = N_("Ellipse"), [VIEW_ANNOT_POLYGON] = N_("Polygon"), [VIEW_ANNOT_POLY_LINE] = N_("Polygon"),
        [VIEW_ANNOT_HIGHLIGHT] = N_("Highlight"), [VIEW_ANNOT_UNDERLINE] = N_("Underline"),
        [VIEW_ANNOT_SQUIGGLY] = N_("Squiggle"), [VIEW_ANNOT_STRIKE_OUT] = N_("Strike Out"),
        [VIEW_ANNOT_STAMP] = N_("Stamp"), [VIEW_ANNOT_INK] = N_("Freehand Line"),
    };
    static const struct base_label others[] = {
        { "Caret", N_("Caret") }, { "FileAttachment", N_("File Attachment") },
        { "Sound", N_("Sound") }, { "Movie", N_("Movie") },
        { "Screen", N_("Screen") }, { "RichMedia", N_("Rich Media") },
    };
    if (a->type == VIEW_ANNOT_FREE_TEXT && a->width > 0) return _("Inline Note");
    if (a->type >= 0 && a->type < VIEW_ANNOT_OTHER) return _(captions[a->type]);
    const char *label = base_label_lookup(others, sizeof others / sizeof *others, a->subtype, NULL);
    return label ? _(label) : _("Annotation");
}

static const struct view_annot *selected(void)
{
    if (pdf.spage < 0 || pdf.spage >= doc.pages || !pdf.sobject) return NULL;
    const struct page *pg = &doc.page[pdf.spage];
    for (int k = 0; k < pg->nannot; k++)
        if (pg->annot[k].object == pdf.sobject && pg->annot[k].generation == pdf.sgen) return &pg->annot[k];
    return NULL;
}
static void select_annot(int page, const struct view_annot *a)
{
    if (a) { pdf.spage = page; pdf.sobject = a->object; pdf.sgen = a->generation; } else pdf.sobject = 0;
    pdf.pending = 0; ui.dirty = 1;
}

/* Topmost item; annotations allow three screen pixels of slack. */
static int pdf_hit(int page, double px, double py, int field)
{
    const struct page *pg = &doc.page[page];
    double pad = field ? 0 : 3 / (doc.item[page].zoom > 0 ? doc.item[page].zoom : 1);
    for (int k = (field ? pg->nfield : pg->nannot) - 1; k >= 0; k--) {
        if (field ? box_hit(px, py, pg->field[k].x0, pg->field[k].y0, pg->field[k].x1, pg->field[k].y1, pad)
                  : box_hit(px, py, pg->annot[k].x0, pg->annot[k].y0, pg->annot[k].x1, pg->annot[k].y1, pad)) return k;
    }
    return -1;
}

static const struct view_field *focused_field(int *page, int *index)
{
    if (!pdf.fobject || pdf.fpage < 0 || pdf.fpage >= doc.pages) return NULL;
    const struct page *pg = &doc.page[pdf.fpage];
    for (int k = 0; k < pg->nfield; k++)
        if (pg->field[k].object == pdf.fobject && pg->field[k].generation == pdf.fgen) { *page = pdf.fpage; *index = k; return &pg->field[k]; }
    return NULL;
}

static struct view_rect annot_bounds(const struct view_annot *a, int live)
{
    if (!live) return (struct view_rect){ fminf(a->x0, a->x1), fminf(a->y0, a->y1), fmaxf(a->x0, a->x1), fmaxf(a->y0, a->y1), 0 };
    struct view_rect r = pdf.orig;
    double dx = pdf.bx - pdf.ax, dy = pdf.by - pdf.ay, pw = doc.pw[pdf.dpage], ph = doc.ph[pdf.dpage];
    if (!pdf.handle) {
        /* Moved, it stays on its page, as Okular keeps it. */
        if (r.x1 + dx > pw) dx = pw - r.x1;
        if (r.x0 + dx < 0) dx = -r.x0;
        if (r.y1 + dy > ph) dy = ph - r.y1;
        if (r.y0 + dy < 0) dy = -r.y0;
        return (struct view_rect){ r.x0 + (float)dx, r.y0 + (float)dy, r.x1 + (float)dx, r.y1 + (float)dy, 0 };
    }
    if (pdf.handle & H_L) r.x0 += (float)dx;
    if (pdf.handle & H_R) r.x1 += (float)dx;
    if (pdf.handle & H_T) r.y0 += (float)dy;
    if (pdf.handle & H_B) r.y1 += (float)dy;
    struct view_rect n = { fminf(r.x0, r.x1), fminf(r.y0, r.y1), fmaxf(r.x0, r.x1), fmaxf(r.y0, r.y1), 0 };
    if (n.x1 - n.x0 < 1) n.x1 = n.x0 + 1; /* a rectangle with an area */
    if (n.y1 - n.y0 < 1) n.y1 = n.y0 + 1;
    return n;
}

static void handle_point(int page, struct view_rect r, int fl, double *x, double *y)
{
    to_screen(page, fl & H_L ? r.x0 : fl & H_R ? r.x1 : (r.x0 + r.x1) / 2.0,
              fl & H_T ? r.y0 : fl & H_B ? r.y1 : (r.y0 + r.y1) / 2.0, x, y);
}

/* A drag's end: with Shift, Okular's square shapes and 15 degree lines. */
static void constrained(double *bx, double *by)
{
    double dx = *bx - pdf.ax, dy = *by - pdf.ay;
    if (!(keys_modifiers() & KEYS_SHIFT)) return;
    if (pdf.tool == T_RECT || pdf.tool == T_ELLIPSE) {
        double side = fmax(fabs(dx), fabs(dy));
        *bx = pdf.ax + (dx < 0 ? -side : side);
        *by = pdf.ay + (dy < 0 ? -side : side);
    } else if (pdf.tool == T_LINE || pdf.tool == T_POLYGON) {
        double len = hypot(dx, dy), step = M_PI / 12, angle = round(atan2(dy, dx) / step) * step;
        *bx = pdf.ax + len * cos(angle);
        *by = pdf.ay + len * sin(angle);
    }
}

static void pdf_overlays(int page)
{
    if (!pdf_on()) return;
    const struct page *pg = &doc.page[page];
    int fpage = -1, findex = -1;
    if (pdf.forms) {
        focused_field(&fpage, &findex);
        for (int k = 0; k < pg->nfield; k++) {
            const struct view_field *f = &pg->field[k];
            struct pixel_rect box = screen_box(page, f->x0, f->y0, f->x1, f->y1);
            paint_box(box, 0, f->readonly ? theme_rgb(THEME_DIM, 0x808080) : theme_rgb(THEME_ACCENT, 0x80B0FF), 50);
            if (f->required) paint_box(box, 1, theme_rgb(THEME_ERROR, 0xE04040), 256);
            if (page == fpage && k == findex) paint_box(box, 2, ACCENT, 256);
        }
    }
    const struct view_annot *a = selected();
    if (a && pdf.spage == page) {
        struct view_rect r = pdf.pending ? pdf.pending_rect : annot_bounds(a, ptr.drag == D_SELECT);
        paint_box(screen_box(page, r.x0, r.y0, r.x1, r.y1), 1, SELECTED, 256);
        int h = (int)lround(5 * scale);
        for (int k = 0; annot_can(a, 1) && k < 8; k++) {
            int fl = handles[k];
            double sx, sy;
            handle_point(page, r, fl, &sx, &sy);
            int x = (int)screen_coord(sx), y = (int)screen_coord(sy);
            paint_box((struct pixel_rect){ x - h, y - h, x + h, y + h }, 0, SELECTED, 256);
        }
    }
    if ((ptr.drag == D_SCROLL ? ptr.saved_drag : ptr.drag) < D_DRAW || pdf.dpage != page) return;
    uint32_t rgb = pdf.tool ? pdf.set[pdf.tool].rgb : ACCENT;
    int lines = pdf.tool == T_LINE || pdf.tool == T_POLYGON;
    double bx = pdf.bx, by = pdf.by;
    constrained(&bx, &by); /* from ax, ay: the line's start, the polygon's last corner, a box's corner */
    if (lines || pdf.tool == T_INK) {
        int segs = (pdf.npts > 0 ? pdf.npts - 1 : 0) + lines;
        for (int k = 0; k < segs; k++) {
            int last = lines && k == segs - 1;
            double X0, Y0, X1, Y1;
            to_screen(page, last ? pdf.ax : pdf.pts[2 * k], last ? pdf.ay : pdf.pts[2 * k + 1], &X0, &Y0);
            to_screen(page, last ? bx : pdf.pts[2 * k + 2], last ? by : pdf.pts[2 * k + 3], &X1, &Y1);
            int steps = (int)(fmax(fabs(X1 - X0), fabs(Y1 - Y0)) / 2) + 1;
            for (int s = 0; s <= steps && s < 4000; s++) {
                int x = (int)lround(X0 + (X1 - X0) * s / steps), y = (int)lround(Y0 + (Y1 - Y0) * s / steps);
                paint_box((struct pixel_rect){ x - 1, y - 1, x + 1, y + 1 }, 0, rgb, 256);
            }
        }
    } else {
        int tt = tools[pdf.tool].type;
        paint_box(screen_box(page, pdf.ax, pdf.ay, bx, by), 1,
                  tt >= VIEW_ANNOT_HIGHLIGHT && tt <= VIEW_ANNOT_STRIKE_OUT ? SELECTED : rgb, 256);
    }
}

/* A reply's state of the session (rep != NULL), or document open/reopen (rep == NULL). */
static void pdf_state(const struct view_reply *rep)
{
    int rows = pdf_bars(NULL), revised = rep && rep->revision != pdf.revision;
    if (!rep) {
        if (strcmp(doc.format, "PDF")) return;
        if (pdf_modified())
            /* TRANSLATORS: %.200s is the file name. */
            toast(1, _("The document renderer stopped: the unsaved changes to %.200s were lost."), basename(doc.path));
        drag_cancel(DR_SELECT);
        pdf.attached = pdf.sigs = pdf.pending = pdf.flags = pdf_unpublished = 0;
    } else {
        pdf.attached = 1;
        pdf.flags = rep->flags & ~VIEW_PDF_MORE;
        if (revised) {
            pdf.revision = rep->revision;
            if (pdf.sigs == 2) pdf.sigs = 0;
            pix_flush();
        }
    }
    if (!rep || revised)
        for (int i = 0; i < doc.pages; i++) doc.page[i].query[PG_ANNOTS] = doc.page[i].query[PG_FIELDS] = 0;
    if (pdf_bars(NULL) != rows) refresh_at(anchor_at(ax, ay), 1, 0);
    if (rep) ui.dirty = 1;
    else push_op(J_PDF_STATUS, -1);
}

/* An action closing the document with unsaved changes: held, and asked
 * about (Okular's "Close Document" question). 1: held. */
static int pdf_guard(int action, int arg)
{
    if (!pdf_modified() || pdf.discard) return 0;
    if (prompt.kind == P_PDF_UNSAVED || prompt.kind == P_PDF_CONSENT || pdf_writes) return 1;
    char q[600];
    release_target(&save.job);
    save.kind = P_PDF_UNSAVED;
    save.job = job_at(J_PDF_WRITE, -1);
    save.job.resume = action;
    save.job.resume_arg = arg;
    /* TRANSLATORS: %.300s is the file name; s, d and Esc are keys; keep them. */
    snprintf(q, sizeof q, _("Do you want to save your changes to \"%.300s\" or discard them? s: Save, d: Discard, Esc: Cancel"),
             basename(doc.path));
    prompt_open(P_PDF_UNSAVED, q, "", NULL);
    return 1;
}

static const char *save_reason(int error)
{
    return error == EEXIST || error == ESTALE ? _("The target changed; choose the name again to confirm it.") : strerror(error);
}

/* Preserve a valid symlink and recreate a missing plain name. Do not follow a
 * dangling symlink: base_save_pin will reject a link installed after this check. */
static int pdf_save_path(const char *path, char resolved[PATH_MAX])
{
    int entered = base_user_enter();
    if (entered < 0) return -1;
    int result = 0;
    struct stat st;
    if (!realpath(path, resolved)) {
        if (errno != ENOENT) result = -1;
        else if (lstat(path, &st) == 0) { errno = S_ISLNK(st.st_mode) ? ELOOP : ESTALE; result = -1; }
        else if (errno != ENOENT) result = -1;
        else base_copy_z(resolved, PATH_MAX, path);
    }
    return base_user_leave(entered, result);
}

/* The editor owns only the pending question. Each queued write owns its pinned
 * target, document generation and continuation; consent retries just that write. */
static int save_step(struct view_save *s, enum save_event event, const struct view_reply *rep)
{
    struct job *j = &s->job;
    char path[PATH_MAX];
    if (event == SAVE_REPLY) {
        if (!j->target) return 0;
        base_copy_z(path, sizeof path, j->target->path);
        int is_pdf = j->kind == J_PDF_WRITE;
        if (is_pdf && pdf_writes) pdf_writes--;
        if (is_pdf && rep->status == EPERM && !(j->req.mode & VIEW_PDF_INVALIDATE_SIGNATURES)) {
            consent_job = *j;
            j->target = NULL;
            if (!prompt.kind) return save_step(&save, SAVE_ASK, NULL);
            return 1;
        }
        int error = !rep->status && base_save_commit(&j->target->file) < 0 ? errno : 0;
        if (is_pdf && !rep->status) {
            pdf_unpublished = !!error;
            pdf_published = !error;
            pdf_state(rep);
        }
        if (rep->status || error) {
            const char *reason = error ? save_reason(error) : rep->text;
            /* TRANSLATORS: the first %.200s is the file path; the second is the reason. */
            if (is_pdf) toast(1, _("File could not be saved in '%.200s': %.200s. Try to save it to another location."), path, reason);
            else toast(1, _("Cannot save %.200s: %.200s"), basename(path), reason);
            return 0;
        }
        if (j->tx) {
            /* Save As: the document is that file now, as in Okular. */
            base_copy_z(doc.path, sizeof doc.path, path);
            if (tabs.n && tabs.current < tabs.n) {
                char *p = strdup(doc.path);
                if (p) { free(tabs.path[tabs.current]); tabs.path[tabs.current] = p; }
            }
            ui.changed = base_monotonic();
        }
        toast(0, _("Saved %.200s."), basename(path));
        goto resume;
    }

    if (event == SAVE_ASK) {
        char q[600];
        release_target(j);
        *j = consent_job;
        consent_job.target = NULL;
        s->kind = P_PDF_CONSENT;
        /* TRANSLATORS: %.300s is the file name; y and N are keys; keep y/N. */
        snprintf(q, sizeof q, _("Saving the changes will invalidate the digital signatures of %.300s. Save anyway? y/N"),
                 basename(doc.path));
        prompt_open(P_PDF_CONSENT, q, "", NULL);
        return 1;
    }
    if (event == SAVE_NAME) {
        const char *name = prompt.in.text;
        if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..") ||
            base_path_join(path, sizeof path, s->dir, name) < 0) {
            prompt_open(P_NONE, NULL, NULL, NULL);
            /* TRANSLATORS: %.200s is the invalid file name typed by the user. */
            toast(1, s->kind == P_IMAGE ? _("File not saved: %.200s cannot be a file's name here.") :
                                          _("%.200s cannot be a file's name here."), name);
            s->kind = 0; return 0;
        }
        prompt_open(P_NONE, NULL, NULL, NULL);
    }
    int question = prompt.kind, kind = s->kind;
    if (event == SAVE_NAME || event == SAVE_WRITE || (event == SAVE_YES && kind == P_PDF_UNSAVED)) {
        int direct = event != SAVE_NAME;
        if (direct) base_copy_z(path, sizeof path, doc.path);
        struct save_target *t = malloc(sizeof *t);
        if (!t) goto failure;
        char resolved[PATH_MAX];
        const char *pin = t->path;
        base_copy_z(t->path, sizeof t->path, path);
        if (j->kind == J_PDF_WRITE) {
            if (pdf_save_path(path, resolved) < 0) { free(t); goto failure; }
            pin = resolved;
        }
        if (base_save_pin(&t->file, pin) < 0) { free(t); goto failure; }
        j->target = t;
        if (!direct && t->file.exists) {
            char q[600];
            /* TRANSLATORS: %.300s is the file name; y and N are keys; keep y/N. */
            snprintf(q, sizeof q, _("A file named %.300s already exists. Overwrite it? y/N"), base_path_name(t->path));
            prompt_open(P_OVERWRITE, q, "", NULL); return 0;
        }
    }
    if (event != SAVE_NAME && event != SAVE_WRITE) prompt_open(P_NONE, NULL, NULL, NULL);
    s->kind = 0;
    if (kind == P_PDF_CONSENT) consent_job.kind = 0;
    if (event == SAVE_NO || j->gen != doc.gen) {
        if (kind == P_PDF_SAVE_AS || kind == P_PDF_CONSENT || question == P_OVERWRITE) toast(0, "%s", _("Not saved."));
        release_target(j);
        return 0;
    }
    if (event == SAVE_DISCARD) goto resume;
    if (!j->target) return 0;
    struct base_save *file = &j->target->file;
    base_copy_z(path, sizeof path, j->target->path);
    if (file->fd < 0 && base_save_open(file, j->kind == J_PDF_WRITE ? 0600 : 0644) < 0) goto failure;
    if (kind == P_IMAGE) {
        int fd = fcntl(file->fd, F_DUPFD_CLOEXEC, 0);
        FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
        if (!f) { base_close(fd); goto failure; }
        int error = base_png_write_rgb(f, capture.px, (size_t)capture.w, (uint32_t)capture.w, (uint32_t)capture.h, -1) < 0 ? errno : 0;
        if (fclose(f) != 0 && !error) error = errno;
        if (error) { errno = error; goto failure; }
        if (base_save_commit(file) < 0) goto failure;
        release_target(j);
        /* TRANSLATORS: the two %d values are the image width and height in pixels. */
        toast(0, _("Image [%d x %d] saved to PNG file."), capture.w, capture.h);
        return 1;
    }
    if (event == SAVE_CONSENT) j->req.mode |= VIEW_PDF_INVALIDATE_SIGNATURES;
    if (push_job(j, event == SAVE_CONSENT) < 0) { release_target(j); return 0; }
    j->target = NULL; /* ownership moved to the queue */
    if (j->kind == J_PDF_WRITE) pdf_writes++;
    if (j->kind == J_EXPORT) toast(0, _("Exporting to %.200s ..."), basename(path));
    return 1;

failure: {
    int error = errno;
    release_target(j);
    if (prompt.kind) prompt_open(P_NONE, NULL, NULL, NULL);
    s->kind = 0;
    /* TRANSLATORS: %.200s is the file path; %s is the system error message. */
    toast(1, _("File not saved: %.200s: %s."), path, save_reason(error));
    return 0;
}

resume:
    if (j->resume) {
        /* The held action may now close the document. */
        pdf.discard = 1;
        if (j->resume == A_TAB_SWITCH) tab_switch(j->resume_arg);
        else if (j->resume == A_CLOSE_TAB) {
            if (j->resume_arg >= 0 && j->resume_arg != tabs.current) tab_switch(j->resume_arg);
            tab_close();
        } else do_action(j->resume, NULL);
        pdf.discard = 0;
    }
    return 1;
}

/* Form fields and annotations permission check. */
static int pdf_allow(int fill)
{
    if (fill) {
        if (pdf.flags & VIEW_PDF_CAN_FILL) return 1;
        toast(1, "%s", _("This document does not allow filling in its forms."));
    } else if (!pdf_on()) toast(0, "%s", _("Annotations can be added to PDF documents."));
    else if (!(pdf.flags & VIEW_PDF_CAN_ANNOTATE)) toast(1, "%s", _("This document does not allow annotations."));
    else return 1;
    return 0;
}

static void field_set(int page, const struct view_field *f, int count, const char *const *values)
{
    if (f->truncated) return; /* Never send a value cut short by the renderer. */
    struct job j = pdf_edit(VIEW_PDF_SET, page, f->object, f->generation, NULL, 0, NULL);
    size_t at = 0;
    j.req.count = count;
    for (int i = 0; i < count; i++) {
        size_t len = strlen(values[i]);
        if (at + len + 1 > sizeof j.req.text - 1) {
            /* TRANSLATORS: %.200s is the form field's name. */
            toast(1, _("The values of %.200s are too long to set."), f->name);
            return;
        }
        memcpy(j.req.text + at, values[i], len + 1);
        at += len + 1;
    }
    push_job(&j, 0);
}

static void focus_field(int page, const struct view_field *f)
{
    pdf.fpage = page; pdf.fobject = f->object; pdf.fgen = f->generation;
    struct pixel_rect box = screen_box(page, f->x0, f->y0, f->x1, f->y1);
    if (box.x0 < ax || box.y0 < ay || box.x1 > ax + aw || box.y1 > ay + ah) nav_go(0, pos_point(page, 0, fmax(0, f->y0 - 24)));
    ui.dirty = 1;
}

/* The field used: Okular's widget's click, or Space on it. */
static void field_activate(int page, int index)
{
    const struct page *pg = &doc.page[page];
    const struct view_field *f = &pg->field[index];
    struct pixel_rect box = screen_box(page, f->x0, f->y0, f->x1, f->y1);
    int col = base_clamp(box.x0 / cw, 0, ncols - 1), row = base_clamp((box.y1 - top) / ch, 0, nrows - 1);
    /* TRANSLATORS: %.200s is the form field's name. */
    if (f->readonly) { toast(0, _("%.200s is read-only."), f->name); return; }
    focus_field(page, f);
    int type = f->type, text = type == VIEW_FIELD_TEXT;
    if (type >= VIEW_FIELD_TEXT && type <= VIEW_FIELD_LIST && !pdf_allow(1)) return;
    switch (type) {
    case VIEW_FIELD_TEXT: case VIEW_FIELD_COMBO: case VIEW_FIELD_LIST:
        if (f->truncated) {
            /* TRANSLATORS: %.200s is the form field's name. */
            toast(1, text ? _("The text of %.200s is too long to edit here.") :
                             _("The options of %.200s are too long to choose here."), f->name);
            return;
        }
        if (!text) {
            struct ui_command it[24];
            char labels[23][96];
            int n = f->options > 23 ? 23 : f->options;
            for (int k = 0; k < n; k++) {
                const struct view_option *o = &pg->option[f->first_option + k];
                snprintf(labels[k], sizeof labels[k], "%.90s", o->label[0] ? o->label : o->value);
                it[k] = (struct ui_command){ .name = labels[k], .id = (k + 1) | (o->selected ? POPUP_CHECKED : 0), .state = view_command_state };
            }
            if (f->options > n) toast(0, _("Only the first 23 of the %d options are listed."), f->options);
            enum { OTHER_VALUE = 1000 };
            if (f->editable_choice) it[n++] = (struct ui_command){ .name = _("Other value..."), .id = OTHER_VALUE };
            if (!n) return;
            int a = run_menu(col, row, it, n);
            if (a != OTHER_VALUE) {
                if (a < 1 || a > f->options) return;
                const struct view_option *chosen = &pg->option[f->first_option + a - 1];
                if (chosen->truncated) return;
                const char *values[64] = { chosen->value };
                int count = 1;
                if (f->multiselect) {
                    count = 0;
                    for (int k = 0; k < f->options && count < 64; k++) {
                        const struct view_option *o = &pg->option[f->first_option + k];
                        if ((o == chosen) == (o->selected != 0)) continue;
                        if (o->truncated) return; /* Do not resubmit a shortened selected value. */
                        values[count++] = o->value;
                    }
                }
                field_set(page, f, count, values);
                return;
            }
        }
        char q[300];
        snprintf(q, sizeof q, "%.200s:", f->name);
        pdf.ed.page = page; pdf.ed.object = f->object; pdf.ed.gen = f->generation;
        pdf.ed.what = E_FIELD;
        prompt_open(P_PDF_TEXT, q, f->value, &(struct ui_edit_spec){ .max_bytes = VIEW_TEXT - 1,
            .max_chars = text ? (size_t)f->max_length : 0, .flags = text && (f->flags & TX_MULTILINE) ? UI_EDIT_SHIFT_ENTER : 0 });
        break;
    case VIEW_FIELD_CHECKBOX: case VIEW_FIELD_RADIO: {
        int on = strcmp(f->value, f->on_value) == 0;
        /* A radio button chosen again stays chosen, as Qt's. */
        if (!on || type == VIEW_FIELD_CHECKBOX) { const char *v = on ? "Off" : f->on_value; field_set(page, f, 1, &v); }
        break;
    }
    case VIEW_FIELD_SIGNATURE: if (!settings.sidebar) panel_show(PANEL_SIDE, 1); ui.tab = TAB_SIGNATURES; break;
    default: toast(0, "%s", _("Push buttons and their actions are not run here.")); break;
    }
}

/* Annotations: made with the tools, and changed. */
/* Okular's Open Pop-up Note and its properties' text: the contents edited. */
static void edit_selected(int what)
{
    const struct view_annot *a = selected();
    char q[400];
    if (!a) return;
    if (!annot_can(a, 0) || (what == E_CONTENTS && (a->flags & AF_LOCKED_CONTENTS))) { toast(1, "%s", _("The text of this annotation cannot be changed.")); return; }
    if (a->truncated) { toast(1, "%s", _("This annotation's text is too long to edit here.")); return; }
    pdf.ed.page = pdf.spage; pdf.ed.object = a->object; pdf.ed.gen = a->generation;
    if (what == E_CONTENTS) {
        snprintf(q, sizeof q, "%s (%.100s):", annot_caption(a), a->author[0] ? a->author : _("Unknown"));
    }
    pdf.ed.what = what;
    prompt_open(P_PDF_TEXT, what == E_CONTENTS ? q : _("Author:"), what == E_CONTENTS ? a->contents : a->author,
                &(struct ui_edit_spec){ .max_bytes = what == E_CONTENTS ? VIEW_TEXT - 1 : sizeof a->author - 1,
                                      .flags = what == E_CONTENTS ? UI_EDIT_SHIFT_ENTER : 0 });
}

/* Toolbar setting menu (slot >= 0) or selected annotation Properties menu (slot < 0). */
static void pdf_style_menu(int col, int row, int slot)
{
    int toolbar_slot = slot >= 0, t = pdf.tool;
    if (slot >= PS_COUNT) return;
    if (slot == PS_KEEP) { pdf.keep = !pdf.keep; return; }
    if (slot == PS_HIDE) { do_action(A_ANNOTATE, NULL); return; }
    if (toolbar_slot && slot != PS_ICON && !t) { toast(0, "%s", _("Choose an annotation tool first.")); return; }
    int type = VIEW_ANNOT_STAMP, page = -1, object = 0, gen = 0;
    char icon[sizeof ((struct view_annot *)0)->icon];
    struct pdf_style s = { pdf.set[t].rgb, pdf.set[t].width, pdf.set[t].opacity, pdf.stamp, 1 };
    if (!toolbar_slot) {
        const struct view_annot *a = selected();
        if (!a) return;
        if (!annot_can(a, 0)) { toast(1, "%s", _("This annotation cannot be changed here.")); return; }
        type = a->type; page = pdf.spage; object = a->object; gen = a->generation;
        char labels[6][160];
        base_copy_z(icon, sizeof icon, a->icon);
        s = (struct pdf_style){ 0, a->width, a->opacity, icon, a->color_n == 3 };
        for (int k = 0; s.has_rgb && k < 3; k++)
            s.rgb = s.rgb << 8 | (uint32_t)lround(fmin(1, fmax(0, a->color[k])) * 255);
        enum { PROP_CONTENTS = 1, PROP_AUTHOR, PROP_STYLE };
        struct ui_command it[6];
        snprintf(labels[0], sizeof labels[0], _("Contents: %.60s"), a->contents);
        snprintf(labels[1], sizeof labels[1], _("Author: %.60s"), a->author);
        for (char *c = labels[0]; *c; c++) if ((unsigned char)*c < ' ') *c = ' ';
        it[0] = (struct ui_command){ .name = labels[0], .id = PROP_CONTENTS };
        it[1] = (struct ui_command){ .name = labels[1], .id = PROP_AUTHOR };
        int n = 2;
        const int order[] = { PS_COLOR, PS_OPACITY, PS_WIDTH, PS_ICON };
        for (size_t i = 0; i < sizeof order / sizeof *order; i++) {
            int sl = order[i];
            /* A typewriter's colour is kept in its font setting. */
            if (sl == PS_COLOR && type == VIEW_ANNOT_FREE_TEXT) continue;
            if (sl == PS_WIDTH && !((type >= VIEW_ANNOT_FREE_TEXT && type <= VIEW_ANNOT_POLY_LINE) || type == VIEW_ANNOT_INK)) continue;
            if (sl == PS_ICON && type != VIEW_ANNOT_TEXT && type != VIEW_ANNOT_STAMP) continue;
            pdf_style_label(labels[n], sizeof labels[n], sl, &s, type);
            it[n] = (struct ui_command){ .name = labels[n], .id = PROP_STYLE + sl };
            n++;
        }
        int choice = run_menu(col, row, it, n);
        if (choice == PROP_CONTENTS || choice == PROP_AUTHOR) { edit_selected(choice == PROP_CONTENTS ? E_CONTENTS : E_AUTHOR); return; }
        if (choice < PROP_STYLE || choice > PROP_STYLE + PS_ICON) return;
        slot = choice - PROP_STYLE;
    }
    int stamp = type == VIEW_ANNOT_STAMP;
    static const unsigned masks[] = {
        [PS_COLOR] = VIEW_SET_COLOR, [PS_WIDTH] = VIEW_SET_WIDTH,
        [PS_OPACITY] = VIEW_SET_OPACITY, [PS_ICON] = VIEW_SET_ICON,
    };
    const char *const *icons = stamp ? stamps : note_icons;
    int nicons = stamp ? (int)(sizeof stamps / sizeof *stamps) : (int)(sizeof note_icons / sizeof *note_icons);
    int opacity = slot == PS_OPACITY;
    char text[10][40];
    float values[10];
    const char *choices[MENU_ITEMS];
    unsigned checked = 0;
    int count = slot == PS_COLOR ? NCOLORS : slot == PS_ICON ? nicons : opacity ? 10 : 9;
    for (int k = 0; k < count; k++) {
        int on;
        if (slot == PS_COLOR) {
            choices[k] = _(colors[k].name);
            on = s.has_rgb && colors[k].rgb == s.rgb;
        } else if (slot == PS_ICON) {
            choices[k] = icons[k];
            on = !strcmp(icons[k], s.icon);
        } else {
            values[k] = opacity ? (k + 1) / 10.0f : (k + 2) / 2.0f;
            if (opacity) snprintf(text[k], sizeof text[k], "%d%%", (k + 1) * 10);
            else snprintf(text[k], sizeof text[k], _("Width %g"), values[k]);
            choices[k] = text[k];
            on = opacity ? lround(s.opacity * 10) == k + 1 : fabs(s.width - values[k]) < 0.01;
        }
        if (on) checked |= 1u << k;
    }
    int k = menu_pick(col, row, choices, count, checked);
    if (k < 0) return;
    if (slot == PS_COLOR) { s.rgb = colors[k].rgb; s.has_rgb = 1; }
    else if (slot == PS_ICON) s.icon = icons[k];
    else if (opacity) s.opacity = values[k];
    else s.width = values[k];
    unsigned mask = masks[slot];
    if (toolbar_slot) {
        if (slot == PS_ICON) {
            base_copy_z(pdf.stamp, sizeof pdf.stamp, s.icon);
            if (t != T_STAMP) choose_tool(T_STAMP);
        } else { pdf.set[t].rgb = s.rgb; pdf.set[t].width = s.width; pdf.set[t].opacity = s.opacity; }
        refresh_at(anchor_at(ax, ay), 1, 0); /* a label's width may add/remove a row */
        return;
    }
    const struct view_annot *a = selected();
    if (!mask || !a || pdf.spage != page || a->object != object || a->generation != gen) return;
    struct job j = pdf_edit(VIEW_PDF_UPDATE, page, object, gen, NULL, mask, &(struct pdf_style){
        mask == VIEW_SET_COLOR ? s.rgb : 0, mask == VIEW_SET_WIDTH ? s.width : 0,
        mask == VIEW_SET_OPACITY ? s.opacity : 1, mask == VIEW_SET_ICON ? s.icon : NULL, 1 });
    push_job(&j, 0);
}

static void choose_tool(int t)
{
    if (!pdf_allow(0)) return;
    drag_cancel(DR_SELECT);
    /* Okular: the tool's button again stops annotating. */
    pdf.tool = pdf.tool == t ? T_NONE : t;
    cursor_shape(CURSOR_ARROW);
    if (pdf.tool) {
        select_annot(0, NULL);
        if (!pdf.toolbar) { pdf.toolbar = 1; refresh_at(anchor_at(ax, ay), 1, 0); }
        if (settings.tool != TOOL_BROWSE) do_action(A_BROWSE, NULL);
    }
    ui.dirty = 1;
}

/* The sidebar's panels: Okular's Annotations (by page: an annotation's
 * text, else its caption) and Signatures (signaturemodel.cpp's rows). */
static int annot_rows(int *loading)
{
    narows = 0;
    *loading = 0;
    for (int i = 0; i < doc.pages; i++) {
        const struct page *pg = &doc.page[i];
        if (pg->query[PG_ANNOTS] != 2 && !pg->annot) *loading = 1;
        for (int k = -1; pg->nannot && k < pg->nannot; k++) {
            if (!base_grow(&arows, &arows_size, narows + 1, sizeof *arows)) return narows;
            arows[narows++] = (struct arow){ i, k };
        }
    }
    return narows;
}
