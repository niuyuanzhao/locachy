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
 *   Every way to close or replace a document with unsaved changes asks to
 *   save or discard them (pdf_release, Okular's queryClose); going to
 *   another tab does not: the changed document stays open, in its renderer.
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
        if (tools[t].gesture & TOOL_POINTS) {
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
        if (style->icon && (op == VIEW_PDF_CREATE || (mask & VIEW_SET_ICON)))
            base_copy_z(j.req.icon, sizeof j.req.icon, style->icon);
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

/* Okular's caption and geometry capabilities by PDF subtype. */
enum { AN_MOVE = 1, AN_RESIZE = 2, AN_COLOR = 4, AN_WIDTH = 8, AN_ICON = 16 };
static const struct { const char *caption; unsigned flags; } annot_types[VIEW_ANNOT_OTHER] = {
    [VIEW_ANNOT_TEXT] = { N_("Pop-up Note"), AN_MOVE | AN_COLOR | AN_ICON },
    [VIEW_ANNOT_FREE_TEXT] = { N_("Typewriter"), AN_MOVE | AN_RESIZE | AN_WIDTH },
    [VIEW_ANNOT_LINE] = { N_("Straight Line"), AN_MOVE | AN_COLOR | AN_WIDTH },
    [VIEW_ANNOT_SQUARE] = { N_("Rectangle"), AN_MOVE | AN_RESIZE | AN_COLOR | AN_WIDTH },
    [VIEW_ANNOT_CIRCLE] = { N_("Ellipse"), AN_MOVE | AN_RESIZE | AN_COLOR | AN_WIDTH },
    [VIEW_ANNOT_POLYGON] = { N_("Polygon"), AN_MOVE | AN_COLOR | AN_WIDTH },
    [VIEW_ANNOT_POLY_LINE] = { N_("Polygon"), AN_MOVE | AN_COLOR | AN_WIDTH },
    [VIEW_ANNOT_HIGHLIGHT] = { N_("Highlight"), AN_COLOR },
    [VIEW_ANNOT_UNDERLINE] = { N_("Underline"), AN_COLOR },
    [VIEW_ANNOT_SQUIGGLY] = { N_("Squiggle"), AN_COLOR },
    [VIEW_ANNOT_STRIKE_OUT] = { N_("Strike Out"), AN_COLOR },
    [VIEW_ANNOT_STAMP] = { N_("Stamp"), AN_MOVE | AN_RESIZE | AN_COLOR | AN_ICON },
    [VIEW_ANNOT_INK] = { N_("Freehand Line"), AN_MOVE | AN_COLOR | AN_WIDTH },
};
static int annot_can(const struct view_annot *a, unsigned capability)
{
    return a->editable && (unsigned)a->type < VIEW_ANNOT_OTHER && !(a->flags & (AF_READ_ONLY | AF_LOCKED)) &&
           (pdf.flags & VIEW_PDF_CAN_ANNOTATE) && (!capability || (annot_types[a->type].flags & capability));
}

static const char *annot_caption(const struct view_annot *a)
{
    static const struct base_label others[] = {
        { "Caret", N_("Caret") }, { "FileAttachment", N_("File Attachment") },
        { "Sound", N_("Sound") }, { "Movie", N_("Movie") },
        { "Screen", N_("Screen") }, { "RichMedia", N_("Rich Media") },
    };
    if (a->type == VIEW_ANNOT_FREE_TEXT && a->width > 0) return _("Inline Note");
    if (a->type >= 0 && a->type < VIEW_ANNOT_OTHER) return _(annot_types[a->type].caption);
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
    struct view_rect r = live ? pdf.orig : (struct view_rect){ a->x0, a->y0, a->x1, a->y1, 0 };
    if (live) {
        double dx = pdf.bx - pdf.ax, dy = pdf.by - pdf.ay;
        if (!pdf.handle) {
            /* A moved annotation stays on its page. */
            dx = fmax(-r.x0, fmin(doc.pw[pdf.dpage] - r.x1, dx));
            dy = fmax(-r.y0, fmin(doc.ph[pdf.dpage] - r.y1, dy));
            return (struct view_rect){ r.x0 + (float)dx, r.y0 + (float)dy, r.x1 + (float)dx, r.y1 + (float)dy, 0 };
        }
        if (pdf.handle & H_L) r.x0 += (float)dx;
        if (pdf.handle & H_R) r.x1 += (float)dx;
        if (pdf.handle & H_T) r.y0 += (float)dy;
        if (pdf.handle & H_B) r.y1 += (float)dy;
    }
    struct view_rect n = { fminf(r.x0, r.x1), fminf(r.y0, r.y1), fmaxf(r.x0, r.x1), fmaxf(r.y0, r.y1), 0 };
    if (live && n.x1 - n.x0 < 1) n.x1 = n.x0 + 1;
    if (live && n.y1 - n.y0 < 1) n.y1 = n.y0 + 1;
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
    unsigned gesture = tools[pdf.tool].gesture;
    if (gesture & TOOL_SQUARE) {
        double side = fmax(fabs(dx), fabs(dy));
        *bx = pdf.ax + (dx < 0 ? -side : side);
        *by = pdf.ay + (dy < 0 ? -side : side);
    } else if (gesture & TOOL_ANGLE) {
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
        for (int k = 0; annot_can(a, AN_RESIZE) && k < 8; k++) {
            int fl = handles[k];
            double sx, sy;
            handle_point(page, r, fl, &sx, &sy);
            int x = (int)screen_coord(sx), y = (int)screen_coord(sy);
            paint_box((struct pixel_rect){ x - h, y - h, x + h, y + h }, 0, SELECTED, 256);
        }
    }
    if (!(drag_flags[ptr.drag == D_SCROLL ? ptr.saved_drag : ptr.drag] & DF_DRAW) || pdf.dpage != page) return;
    uint32_t rgb = pdf.tool ? pdf.set[pdf.tool].rgb : ACCENT;
    unsigned gesture = tools[pdf.tool].gesture;
    int lines = !!(gesture & TOOL_ANGLE);
    double bx = pdf.bx, by = pdf.by;
    constrained(&bx, &by); /* from ax, ay: the line's start, the polygon's last corner, a box's corner */
    if (gesture & TOOL_POINTS) {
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
        paint_box(screen_box(page, pdf.ax, pdf.ay, bx, by), 1, gesture & TOOL_MARKUP ? SELECTED : rgb, 256);
    }
}

static void pdf_lost(void)
{
    /* TRANSLATORS: %.200s is the file name. */
    toast(1, _("The document renderer stopped: the unsaved changes to %.200s were lost."), basename(doc.path));
}

/* A reply's state of the session (rep != NULL), or document open/reopen (rep == NULL). */
static void pdf_state(const struct view_reply *rep)
{
    int rows = pdf_bars(NULL), revised = rep && rep->revision != pdf.revision;
    if (!rep) {
        if (strcmp(doc.format, "PDF")) return;
        drag_cancel(DR_SELECT);
        pdf.attached = pdf.sigs = pdf.pending = pdf.flags = 0;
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
    if (pdf_bars(NULL) != rows) relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT);
    if (rep) ui.dirty = 1;
    else { struct job j = job_at(J_PDF_STATUS, -1); push_job(&j, 0); }
}

static void pdf_text_ask(const char *question, const char *initial, const struct ui_edit_spec *spec, const struct job *edit)
{
    prompt_open(P_PDF_TEXT, question, initial, spec);
    prompt.edit = *edit;
    base_copy_z(prompt.edit.req.text, sizeof prompt.edit.req.text, prompt.in.text); /* unchanged: nothing to enter (pdf_settle) */
}

static void view_underlay(void *arg) { (void)arg; paint(); }

/* The keys of a question, the page going on being drawn under it. arg: the
 * renderer is waited for, and its answer ends the question. */
static int question_key(void *arg)
{
    if (!arg) schedule();
    struct pollfd p = { sock, POLLIN, 0 };
    int key = key_poll_many(&p, sock >= 0, -1);
    if (sock >= 0 && p.revents) renderer_read();
    if (arg && !fly.busy) *(int *)arg = 1;
    return key;
}

/* A question over the page: the button, or cancel (Esc, Ctrl+Q and the
 * window's close too). answered: it ends by itself at the renderer's answer. */
static int view_ask(const char *title, const char *text, const char *const *buttons, int n, int def, int cancel, int *answered)
{
    int cols = screen_cols(), width = cols * 3 / 5;
    int r = ui_ask_buttons_run(&(struct ui_buttons){ .title = title, .text = text, .buttons = buttons, .n = n,
        .def = def, .cancel = cancel, .width = width > 50 ? width : cols - 2, .flags = UI_ASK_CENTER | UI_ASK_MNEMONIC,
        .arg = answered, .modal = { .underlay = view_underlay, .wait = question_key, .quit_flag = answered } });
    relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT);
    if (r != UI_FORM_QUIT) return r;
    key_close_kept();
    return cancel;
}

/* A change on its way is a change, and a file on its way is wanted: wait for
 * the answers, and for what a kept document has. 1: all are here; 2: the rest
 * waits for a question about a file (save.kind). A renderer that takes longer
 * than a person waits without a word is told about: 0, stay with the document;
 * -1 (closing only), give up what it has. */
static int patience_ms = 1000;
static int pdf_wait(int closing)
{
    for (;;) {
        int waits = doc.held;
        for (int k = -1; !waits && k < nqueue; k++) {
            const int kind = k >= 0 ? queue[k].kind : fly.busy ? fly.job.kind : J_NONE;
            waits = kind == J_PDF_EDIT || kind == J_PDF_WRITE || kind == J_SAVE || kind == J_EXPORT;
        }
        if (!waits) return 1;
        schedule();
        if (sock < 0) return 1;
        if (!fly.busy) return 2;
        struct pollfd p = { sock, POLLIN, 0 };
        int r = poll(&p, 1, patience_ms), answered = 0;
        if (r > 0) renderer_read();
        if (r) continue;
        char text[600];
        /* TRANSLATORS: %.300s is the file name. */
        snprintf(text, sizeof text, _("The document renderer is still busy with a change to \"%.300s\" or with saving it."), basename(doc.path));
        const char *const buttons[] = { _("&Discard"), _("&Cancel") };
        r = view_ask(_("Waiting for the Document"), text, buttons + !closing, 1 + closing, closing, closing, &answered);
        if (fly.busy) return closing && !r ? -1 : 0;
    }
}

/* Before a document is judged or put away: text typed and not entered yet is
 * a change too, and a question about a file is answered with no. */
static int pdf_settle(int closing)
{
    int r;
    if (prompt.kind == P_PDF_TEXT && strcmp(prompt.in.text, prompt.edit.req.text)) prompt_done('\n');
    do {
        if (save.kind) save_step(&save, SAVE_NO, NULL, -1);
        r = pdf_wait(closing);
    } while (r > 0 && save.kind);
    return r;
}

/* 1: the document in front may be closed or replaced: it has no changes, they
 * are saved now, or they are given up. Okular's "Close Document" question
 * (part.cpp, queryClose). Every way to close goes through here. */
static int pdf_release(void)
{
    const unsigned told = ui.errors;
    int r = pdf_settle(1);
    if (r <= 0) return r < 0;
    if (ui.errors != told) return 0; /* a refused text, a lost change: to be read while the document is here */
    if (r == 1 && !pdf_modified()) return 1;
    char text[600];
    /* TRANSLATORS: %.300s is the file name. */
    snprintf(text, sizeof text, _("Do you want to save your changes to \"%.300s\" or discard them?"), basename(doc.path));
    r = view_ask(_("Close Document"), text, (const char *const[]){ _("&Save"), _("&Discard"), _("&Cancel") }, 3, 2, 2, NULL);
    if (r) return r == 1;
    save_named(P_NONE, NULL, NULL, NULL);
    while ((r = pdf_wait(1)) > 0 && save.kind) { /* a signature, or another program's changes */
        base_copy_z(text, sizeof text, prompt.question);
        r = view_ask(_("Close Document"), text, (const char *const[]){ _("&Save"), _("&Cancel") }, 2, 1, 1, NULL);
        save_step(&save, r ? SAVE_NO : prompts[prompt.kind].yes_event, NULL, -1);
    }
    return r > 0 ? ui.errors == told && !pdf_modified() : r < 0;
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
static int save_step(struct view_save *s, enum save_event event, const struct view_reply *rep, int fd)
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
            if (!prompt.kind) return save_step(&save, SAVE_ASK, NULL, -1);
            return 1;
        }
        int export = j->kind == J_EXPORT, error = 0;
        if (export && !rep->status) {
            char buf[65536];
            int previous = '\n';
            for (uint64_t off = 0; off < rep->size;) {
                size_t want = rep->size - off < sizeof buf ? (size_t)(rep->size - off) : sizeof buf;
                ssize_t n = pread(fd, buf, want, (off_t)off);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { error = n ? errno : EIO; break; }
                off += (size_t)n;
                size_t used = 0;
                for (ssize_t k = 0; k < n; k++) {
                    int c = buf[k];
                    if (c != '\f' || previous != '\n') buf[used++] = c == '\f' ? '\n' : (char)c;
                    previous = c;
                }
                if (base_write_all(j->target->file.fd, buf, used, 0) < 0) { error = errno; break; }
            }
        }
        if (!error && !rep->status && base_save_commit(&j->target->file) < 0) error = errno;
        if (is_pdf && !rep->status) {
            pdf_unpublished = !!error;
            pdf_published = !error;
            pdf_state(rep);
        }
        if (rep->status || error) {
            const char *reason = !error ? rep->text : error == EEXIST || error == ESTALE ? _("The target changed; choose the name again to confirm it.") : strerror(error);
            /* TRANSLATORS: the first %.200s is the file path; the second is the reason. */
            if (is_pdf) toast(1, _("File could not be saved in '%.200s': %.200s. Try to save it to another location."), path, reason);
            else if (export) {
                if (rep->status) toast(1, _("Cannot export: %.200s"), reason);
                else toast(1, _("Cannot write %.200s: %s."), path, reason);
            } else toast(1, _("Cannot save %.200s: %.200s"), basename(path), reason);
            return 0;
        }
        if (j->tx) {
            /* Save As: the document is that file now, as in Okular. */
            base_copy_z(doc.path, sizeof doc.path, path);
            tab_rename(doc.path);
            ui.changed = base_monotonic();
        }
        if (is_pdf) { doc.st = j->target->file.old; doc.held = 0; }
        toast(0, export ? _("Exported to %.200s.") : _("Saved %.200s."), basename(path));
        return 1;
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
    if (event == SAVE_NAME || event == SAVE_WRITE) {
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
        if (t->file.exists && (!direct || (doc.st.st_ino && !base_stat_matches(&doc.st, &t->file.old, BASE_STAT_CONTENT)))) {
            char q[600];
            /* TRANSLATORS: %.300s is the file name; y and N are keys; keep y/N. */
            snprintf(q, sizeof q, direct ? _("Another program has changed %.300s. Saving replaces its changes. Save anyway? y/N") :
                     _("A file named %.300s already exists. Overwrite it? y/N"), base_path_name(t->path));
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
    toast(1, _("File not saved: %.200s: %s."), path, error == EEXIST || error == ESTALE ? _("The target changed; choose the name again to confirm it.") : strerror(error));
    return 0;
}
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
            const char *choices[24];
            char labels[23][96];
            unsigned checked = 0;
            int n = f->options > 23 ? 23 : f->options;
            for (int k = 0; k < n; k++) {
                const struct view_option *o = &pg->option[f->first_option + k];
                snprintf(labels[k], sizeof labels[k], "%.90s", o->label[0] ? o->label : o->value);
                choices[k] = labels[k];
                if (o->selected) checked |= 1u << k;
            }
            if (f->options > n) toast(0, _("Only the first 23 of the %d options are listed."), f->options);
            if (f->editable_choice) choices[n] = _("Other value...");
            if (!n && !f->editable_choice) return;
            int a = menu_pick(col, row, choices, n + !!f->editable_choice, checked);
            if (a < 0) return;
            if (a < n) {
                const struct view_option *chosen = &pg->option[f->first_option + a];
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
        struct job j = pdf_edit(VIEW_PDF_SET, page, f->object, f->generation, NULL, 0, NULL);
        j.req.count = 1;
        pdf_text_ask(q, f->value, &(struct ui_edit_spec){ .max_bytes = VIEW_TEXT - 1,
            .max_chars = text ? (size_t)f->max_length : 0, .flags = text && (f->flags & TX_MULTILINE) ? UI_EDIT_SHIFT_ENTER : 0 }, &j);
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
static void edit_selected(int author)
{
    const struct view_annot *a = selected();
    char q[400];
    if (!a) return;
    if (!annot_can(a, 0) || (!author && (a->flags & AF_LOCKED_CONTENTS))) { toast(1, "%s", _("The text of this annotation cannot be changed.")); return; }
    if (a->truncated) { toast(1, "%s", _("This annotation's text is too long to edit here.")); return; }
    if (!author) snprintf(q, sizeof q, "%s (%.100s):", annot_caption(a), a->author[0] ? a->author : _("Unknown"));
    struct job j = pdf_edit(VIEW_PDF_UPDATE, pdf.spage, a->object, a->generation,
                            NULL, author ? VIEW_SET_AUTHOR : VIEW_SET_CONTENTS, NULL);
    pdf_text_ask(!author ? q : _("Author:"), !author ? a->contents : a->author,
                 &(struct ui_edit_spec){ .max_bytes = !author ? VIEW_TEXT - 1 : sizeof a->author - 1,
                                         .flags = !author ? UI_EDIT_SHIFT_ENTER : 0 }, &j);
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
        static const struct { int slot; unsigned requires; } props[] = {
            { PS_COLOR, AN_COLOR }, { PS_OPACITY, 0 }, { PS_WIDTH, AN_WIDTH }, { PS_ICON, AN_ICON },
        };
        for (size_t i = 0; i < sizeof props / sizeof *props; i++) {
            int sl = props[i].slot;
            if (props[i].requires && !(annot_types[type].flags & props[i].requires)) continue;
            pdf_style_label(labels[n], sizeof labels[n], sl, &s, type);
            it[n] = (struct ui_command){ .name = labels[n], .id = PROP_STYLE + sl };
            n++;
        }
        int choice = run_menu(col, row, it, n);
        if (choice == PROP_CONTENTS || choice == PROP_AUTHOR) { edit_selected(choice == PROP_AUTHOR); return; }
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
    float start = opacity ? .1f : 1.f, step = opacity ? .1f : .5f;
    char text[10][40];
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
            if (opacity) snprintf(text[k], sizeof text[k], "%d%%", (k + 1) * 10);
            else snprintf(text[k], sizeof text[k], _("Width %g"), start + k * step);
            choices[k] = text[k];
            on = opacity ? lround(s.opacity * 10) == k + 1 : fabs(s.width - (start + k * step)) < 0.01;
        }
        if (on) checked |= 1u << k;
    }
    int k = menu_pick(col, row, choices, count, checked);
    if (k < 0) return;
    if (slot == PS_COLOR) { s.rgb = colors[k].rgb; s.has_rgb = 1; }
    else if (slot == PS_ICON) s.icon = icons[k];
    else if (opacity) s.opacity = (k + 1) / 10.0f;
    else s.width = start + k * step;
    if (toolbar_slot) {
        if (slot == PS_ICON) {
            base_copy_z(pdf.stamp, sizeof pdf.stamp, s.icon);
            if (t != T_STAMP) choose_tool(T_STAMP);
        } else { pdf.set[t].rgb = s.rgb; pdf.set[t].width = s.width; pdf.set[t].opacity = s.opacity; }
        relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT); /* a label's width may add/remove a row */
        return;
    }
    const struct view_annot *a = selected();
    if (!a || pdf.spage != page || a->object != object || a->generation != gen) return;
    struct job j = pdf_edit(VIEW_PDF_UPDATE, page, object, gen, NULL, masks[slot], &s);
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
        if (!pdf.toolbar) { pdf.toolbar = 1; relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT); }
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
