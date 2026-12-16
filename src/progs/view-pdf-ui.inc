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
        size_t len = pass == 0 ? strcspn(src, ",") : strlen(src);
        if (!base_utf8_valid(src, len)) continue;
        size_t k = len < sizeof name - 1 ? len : sizeof name - 1;
        if (k < len) while (k > 0 && ((unsigned char)src[k] & 0xC0) == 0x80) k--;
        memcpy(name, src, k);
        name[k] = '\0';
    }
    return name;
}

/* An edit of the annotation or field (page, object, generation). */
static struct job pdf_edit(int op, int page, int object, int gen, int tool,
                           const struct view_rect *box, unsigned mask, uint32_t rgb,
                           float opacity, float width, const char *icon)
{
    struct job j = job_at(J_PDF_EDIT, op, page);
    j.req.object = object;
    j.req.generation = gen;
    j.req.mask = mask;
    if (tool) {
        j.req.mode = tools[tool].type;
        rgb = pdf.set[tool].rgb; opacity = pdf.set[tool].opacity; width = pdf.set[tool].width;
        if (tool == T_STAMP || tool == T_POPUP) icon = tool == T_STAMP ? pdf.stamp : "Note";
        base_copy_z(j.req.author, sizeof j.req.author, user_name());
        if (tool == T_LINE || tool == T_POLYGON || tool == T_INK) {
            j.req.count = pdf.npts;
            if (tool == T_INK) { j.req.strokes = 1; j.req.stroke[0] = pdf.npts; }
            memcpy(j.req.points, pdf.pts, sizeof pdf.pts[0] * 2 * (size_t)pdf.npts);
        }
    }
    if (tool || mask) {
        j.req.color_n = 3;
        for (int k = 0; k < 3; k++) j.req.color[k] = (float)(rgb >> (16 - 8 * k) & 0xFF) / 255;
        j.req.opacity = opacity;
        j.req.width = width;
    }
    if (icon) base_copy_z(j.req.icon, sizeof j.req.icon, icon);
    if (box) {
        j.req.ax = fminf(box->x0, box->x1); j.req.ay = fminf(box->y0, box->y1);
        j.req.bx = fmaxf(box->x0, box->x1); j.req.by = fmaxf(box->y0, box->y1);
    }
    return j;
}

enum pdf_style_slot { PS_COLOR, PS_WIDTH, PS_OPACITY, PS_ICON, PS_KEEP, PS_HIDE, PS_COUNT };
struct pdf_style {
    uint32_t rgb;
    float width, opacity;
    const char *icon;
    int has_rgb;
};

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
        else snprintf(label, size, "%s", _("Width: -"));
        break;
    case PS_OPACITY:
        if (s) snprintf(label, size, _("Opacity: %d%%"), (int)lround(s->opacity * 100));
        else snprintf(label, size, "%s", _("Opacity: -"));
        break;
    case PS_ICON:
        snprintf(label, size, type < 0 ? _("Stamp: %s") : type == VIEW_ANNOT_STAMP ?
                 _("Stamp symbol: %.60s") : _("Icon: %.60s"), s->icon);
        break;
    default:
        snprintf(label, size, "%s", slot == PS_KEEP ? _("Keep Active") : _("Hide"));
        break;
    }
}

/* The toolbar and the bars over the pages. */
static int tool_button(int col, int row, const char *label, int id, int on)
{
    int n = ui_cells(label) + 2;
    if (col + n > ncols) return col + n + 1;
    return on ? ui_button_colored(col, row, label, id, ON_ACCENT, ACCENT) : ui_button(col, row, label, id);
}

/* The toolbar from row (drawn or not): the rows it takes. */
static int toolbar(int row, int draw)
{
    int start = (ax + cw - 1) / cw, col = start, rows = 1, cur = pdf.tool;
    struct pdf_style style = { pdf.set[cur].rgb, pdf.set[cur].width, pdf.set[cur].opacity, pdf.stamp, 1 };
    char label[64];
    for (int k = 1; k < T_COUNT + PS_COUNT; k++) {
        int t = k < T_COUNT ? k : 0, s = k - T_COUNT;
        if (t) snprintf(label, sizeof label, "%s", _(tools[t].name));
        else pdf_style_label(label, sizeof label, s, cur || s == PS_ICON ? &style : NULL, -1);
        int n = ui_cells(label) + 3;
        if (col + n > ncols && col > start) {
            col = start;
            row++;
            rows++;
        }
        if (draw) tool_button(col, row, label, t ? HIT_PDF_TOOL + t : HIT_PDF_SET + s,
                              t ? cur == t : s == PS_KEEP && pdf.keep);
        col += n;
    }
    return rows;
}

static int pdf_rows(void)
{
    if (!pdf_on()) return 0;
    return (pdf.toolbar ? toolbar(0, 0) : 0) +
           (((pdf.flags & (VIEW_PDF_HAS_FORMS | VIEW_PDF_HAS_XFA)) && !pdf.forms_closed) ? 1 : 0) +
           ((pdf.nsig_fields > 0 && !pdf.sigbar_closed) ? 1 : 0);
}

/* The bars' rows changed: the pages laid out again, where they were. */
static void pdf_relayout(void)
{
    struct anchor a = anchor_at(ax, ay);
    relayout_keep(&a, 1);
    viewport_reflow();
    ui.dirty = 1;
}

static const struct view_field *focused_field(int *page, int *index);

static void pdf_draw(void)
{
    static const char *const kinds[] = {
        N_("text"), N_("check box"), N_("radio button"), N_("combo box"), N_("list box"),
        N_("push button"), N_("signature"), N_("field"),
    };
    int rows = pdf_rows();
    if (!rows) return;
    int start = (ax + cw - 1) / cw, row = 2 + (tabs.n > 1);
    if (ax > side_px) screen_fill_px(side_px, top + row * ch, ax - side_px, rows * ch, BG);
    screen_fill(start, row, ncols - start, rows, BG);
    if (pdf.toolbar) row += toolbar(row, 1);
    for (int bar = 0; bar < 2; bar++) {
        int show = bar == 0 ? ((pdf.flags & (VIEW_PDF_HAS_FORMS | VIEW_PDF_HAS_XFA)) && !pdf.forms_closed)
                            : (pdf.nsig_fields > 0 && !pdf.sigbar_closed);
        if (!show) continue;
        char text[700], shown[700];
        int col;
        if (bar == 0) {
            /* Okular's View > Show Forms, a toggle: shown pressed when on. */
            col = tool_button(start, row, _("Show Forms"), HIT_PDF_BAR + 0, pdf.forms);
            col = ui_button(col, row, "x", HIT_PDF_BAR + 1);
            int page, index;
            const struct view_field *f = focused_field(&page, &index);
            if (pdf.flags & VIEW_PDF_HAS_XFA) snprintf(text, sizeof text, "%s", _("This document has XFA forms, which are currently unsupported."));
            else if (pdf.forms && f) {
                const struct page *pg = &doc.page[page];
                char value[600] = "", more[64] = "";
                int type = f->type >= 0 && f->type <= VIEW_FIELD_OTHER ? f->type : VIEW_FIELD_OTHER;
                if (type == VIEW_FIELD_CHECKBOX) snprintf(value, sizeof value, "%s", strcmp(f->value, f->on_value) ? _("not checked") : _("checked"));
                else if (type == VIEW_FIELD_RADIO) snprintf(value, sizeof value, "%s", strcmp(f->value, f->on_value) ? _("not selected") : _("selected"));
                else if (type == VIEW_FIELD_COMBO || type == VIEW_FIELD_LIST) {
                    size_t n = 0;
                    for (int k = 0; k < f->options; k++) {
                        const struct view_option *o = &pg->option[f->first_option + k];
                        if (o->selected && n + 2 < sizeof value) {
                            n += (size_t)snprintf(value + n, sizeof value - n, "%s%.200s", n ? ", " : "", o->label[0] ? o->label : o->value);
                            if (n >= sizeof value) n = sizeof value - 1;
                        }
                    }
                    if (!n) snprintf(value, sizeof value, "%.500s", f->value);
                } else snprintf(value, sizeof value, "%.500s", f->value);
                if (f->max_length)
                    snprintf(more, sizeof more, P_(", at most %d character", ", at most %d characters", (unsigned long)f->max_length), f->max_length);
                snprintf(text, sizeof text, "%.200s (%s%s%s%s): %.300s", f->name, _(kinds[type]),
                         f->required ? _(", required") : "", f->readonly ? _(", read-only") : "", more, value);
            } else snprintf(text, sizeof text, "%s", _("This document has forms. Click on the button to interact with them, or use View -> Show Forms."));
        } else {
            col = ui_button(start, row, _("Show Signatures Panel"), HIT_PDF_BAR + 2);
            col = ui_button(col, row, "x", HIT_PDF_BAR + 3);
            /* Okular's text when not every signature is valid and trusted: none
             * is, with no verifier here. */
            snprintf(text, sizeof text, "%s", pdf.flags & VIEW_PDF_HAS_SIGNED ?
                     _("This document is digitally signed. Some of the signatures could not be validated properly.") :
                     _("This document has signature placeholder fields."));
        }
        if (col < ncols - 1) {
            fit(shown, sizeof shown, text, ncols - col - 1);
            screen_text(col, row, shown, FG, BG);
        }
        row++;
    }
}

/* The annotations and fields of the pages, as view-render listed them. */
static int is_markup(int type) { return type >= VIEW_ANNOT_HIGHLIGHT && type <= VIEW_ANNOT_STRIKE_OUT; }

static int annot_editable(const struct view_annot *a)
{
    return a->editable && a->type != VIEW_ANNOT_OTHER && !(a->flags & (AF_READ_ONLY | AF_LOCKED)) && (pdf.flags & VIEW_PDF_CAN_ANNOTATE);
}
/* Okular's canBeResized (notes, typewriter, stamps, shapes). */
static int annot_resizable(const struct view_annot *a)
{
    return annot_editable(a) && (a->type == VIEW_ANNOT_FREE_TEXT || a->type == VIEW_ANNOT_STAMP ||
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
static void unselect(void) { pdf.sobject = pdf.pending = 0; ui.dirty = 1; }
static void select_annot(int page, const struct view_annot *a)
{
    pdf.spage = page; pdf.sobject = a->object; pdf.sgen = a->generation; pdf.pending = 0; ui.dirty = 1;
}

/* The annotation at page's point (topmost with 3px slack), or -1. */
static int annot_at(int page, double px, double py)
{
    const struct page *pg = &doc.page[page];
    double e = 3 / (doc.item[page].zoom > 0 ? doc.item[page].zoom : 1);
    for (int k = pg->nannot - 1; k >= 0; k--) {
        const struct view_annot *a = &pg->annot[k];
        if (px >= fmin(a->x0, a->x1) - e && px <= fmax(a->x0, a->x1) + e &&
            py >= fmin(a->y0, a->y1) - e && py <= fmax(a->y0, a->y1) + e) return k;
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

static void handle_point(const struct view_rect *r, int h, double *x, double *y)
{
    *x = h & H_L ? r->x0 : h & H_R ? r->x1 : (r->x0 + r->x1) / 2.0;
    *y = h & H_T ? r->y0 : h & H_B ? r->y1 : (r->y0 + r->y1) / 2.0;
}

static struct view_rect annot_rect(const struct view_annot *a)
{
    return (struct view_rect){ fminf(a->x0, a->x1), fminf(a->y0, a->y1), fmaxf(a->x0, a->x1), fmaxf(a->y0, a->y1), 0 };
}

/* The selected one's rectangle as the drag has it. */
static struct view_rect drag_rect(void)
{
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

static void ovl_segment(int page, double xa, double ya, double xb, double yb, uint32_t rgb)
{
    double X0, Y0, X1, Y1;
    to_screen(page, xa, ya, &X0, &Y0);
    to_screen(page, xb, yb, &X1, &Y1);
    int steps = (int)(fmax(fabs(X1 - X0), fabs(Y1 - Y0)) / 2) + 1;
    for (int k = 0; k <= steps && k < 4000; k++) {
        int x = (int)lround(X0 + (X1 - X0) * k / steps), y = (int)lround(Y0 + (Y1 - Y0) * k / steps);
        paint_box((struct pixel_rect){ x - 1, y - 1, x + 1, y + 1 }, 0, rgb, 256);
    }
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
            uint32_t hint = f->readonly ? theme_rgb(THEME_DIM, 0x808080) : theme_rgb(THEME_ACCENT, 0x80B0FF);
            paint_box(box, 0, hint, 50);
            if (f->required) paint_box(box, 1, theme_rgb(THEME_ERROR, 0xE04040), 256);
            if (page == fpage && k == findex) paint_box(box, 2, ACCENT, 256);
        }
    }
    const struct view_annot *a = selected();
    if (a && pdf.spage == page) {
        struct view_rect r = pdf.pending ? pdf.pending_rect : ptr.drag == D_SELECT ? drag_rect() : annot_rect(a);
        struct pixel_rect box = screen_box(page, r.x0, r.y0, r.x1, r.y1);
        paint_box(box, 1, SELECTED, 256);
        for (int k = 0; annot_resizable(a) && k < 8; k++) {
            double x, y, sx, sy;
            handle_point(&r, handles[k], &x, &y);
            to_screen(page, x, y, &sx, &sy);
            int h = (int)lround(5 * scale);
            paint_box((struct pixel_rect){ (int)sx - h, (int)sy - h, (int)sx + h, (int)sy + h }, 0, SELECTED, 256);
        }
    }
    if (pdf_drag_mode() < D_DRAW || pdf.dpage != page) return;
    uint32_t rgb = pdf.tool ? pdf.set[pdf.tool].rgb : ACCENT;
    int lines = pdf.tool == T_LINE || pdf.tool == T_POLYGON;
    double bx = pdf.bx, by = pdf.by;
    constrained(&bx, &by); /* from ax, ay: the line's start, the polygon's last corner, a box's corner */
    for (int k = 0; (lines || pdf.tool == T_INK) && k + 1 < pdf.npts; k++)
        ovl_segment(page, pdf.pts[2 * k], pdf.pts[2 * k + 1], pdf.pts[2 * k + 2], pdf.pts[2 * k + 3], rgb);
    if (lines) {
        ovl_segment(page, pdf.ax, pdf.ay, bx, by, rgb);
    } else if (pdf.tool != T_INK) {
        struct pixel_rect box = screen_box(page, pdf.ax, pdf.ay, bx, by);
        paint_box(box, 1, is_markup(tools[pdf.tool].type) ? SELECTED : rgb, 256);
    }
}

/* The document: opened, closed (reset=1: everything back to initial defaults). */
static void pdf_opened(int again)
{
    if (strcmp(doc.format, "PDF") != 0) return;
    if (again) {
        if (pdf_modified())
            /* TRANSLATORS: %.200s is the file name. */
            toast(1, _("The document renderer stopped: the unsaved changes to %.200s were lost."), basename(doc.path));
        int rows = pdf_rows();
        for (int i = 0; i < doc.pages; i++) doc.page[i].annots = doc.page[i].fields = 0;
        pdf_cancel_drag();
        pdf.attached = pdf.sigs = pdf.pending = 0;
        pdf.flags = 0;
        if (pdf_rows() != rows) pdf_relayout();
    }
    struct job j = new_job(J_PDF_STATUS, VIEW_PDF_STATUS);
    push_job(&j, 0);
}

/* A reply's state of the session; with a new revision, the pages anew. */
static void pdf_state(const struct view_reply *rep)
{
    int rows = pdf_rows();
    pdf.attached = 1;
    pdf.flags = rep->flags & ~VIEW_PDF_MORE;
    if (rep->revision != pdf.revision) {
        pdf.revision = rep->revision;
        for (int i = 0; i < doc.pages; i++) doc.page[i].annots = doc.page[i].fields = 0;
        if (pdf.sigs == 2) pdf.sigs = 0;
        pix_flush();
    }
    if (pdf_rows() != rows) pdf_relayout();
    ui.dirty = 1;
}

/* An action closing the document with unsaved changes: held, and asked
 * about (Okular's "Close Document" question). 1: held. */
static int pdf_guard(int action, int arg)
{
    if (!pdf_modified() || pdf.discard) return 0;
    if (prompt.kind == P_PDF_UNSAVED || prompt.kind == P_PDF_CONSENT || pdf_writes) return 1;
    char q[600];
    save.kind = P_PDF_UNSAVED;
    save.job = new_job(J_PDF_WRITE, VIEW_PDF_WRITE);
    save.job.resume = action;
    save.job.resume_arg = arg;
    /* TRANSLATORS: %.300s is the file name; s, d and Esc are keys; keep them. */
    snprintf(q, sizeof q, _("Do you want to save your changes to \"%.300s\" or discard them? s: Save, d: Discard, Esc: Cancel"),
             basename(doc.path));
    prompt_open(P_PDF_UNSAVED, q, "", NULL);
    return 1;
}

/* The editor owns only the pending question. Each queued write owns its path,
 * document generation and continuation; consent retries just that write. */
static int save_step(struct view_save *s, enum save_event event, const struct view_reply *rep)
{
    struct job *j = &s->job;
    char *path = j->req.text;
    if (event == SAVE_REPLY) {
        if (pdf_writes) pdf_writes--;
        if (rep->status == EPERM && !j->req.mode) {
            consent_job = *j;
            if (!prompt.kind) return save_step(&save, SAVE_ASK, NULL);
            return 1;
        }
        if (rep->status) {
            /* TRANSLATORS: the first %.200s is the file path; the second is the reason. */
            toast(1, _("File could not be saved in '%.200s': %.200s. Try to save it to another location."), path, rep->text);
            return 0;
        }
        pdf_state(rep);
        if (j->tx) {
            /* Save As: the document is that file now, as in Okular. */
            base_copy_z(doc.path, sizeof doc.path, path);
            if (tabs.n && tabs.current < tabs.n) {
                char *p = strdup(doc.path);
                if (p) {
                    free(tabs.path[tabs.current]);
                    tabs.path[tabs.current] = p;
                }
            }
            ui.changed = base_monotonic();
        }
        toast(0, _("Saved %.200s."), basename(path));
        goto resume;
    }

    if (event == SAVE_ASK) {
        char q[600];
        *j = consent_job;
        s->kind = P_PDF_CONSENT;
        /* TRANSLATORS: %.300s is the file name; y and N are keys; keep y/N. */
        snprintf(q, sizeof q, _("Saving the changes will invalidate the digital signatures of %.300s. Save anyway? y/N"),
                 basename(doc.path));
        prompt_open(P_PDF_CONSENT, q, "", NULL);
        return 1;
    }
    if (event == SAVE_NAME) {
        const char *name = prompt.in.text;
        size_t size = sizeof s->job.req.text;
        if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..") ||
            base_path_join(path, size, s->dir, name) < 0) {
            prompt_close();
            /* TRANSLATORS: %.200s is the invalid file name typed by the user. */
            if (s->kind == P_IMAGE) toast(1, _("File not saved: %.200s cannot be a file's name here."), name);
            else toast(1, _("%.200s cannot be a file's name here."), name);
            s->kind = 0;
            return 0;
        }
        struct stat st;
        int switched = base_as_user(1) == 0;
        int error = switched ? 0 : errno;
        int exists = switched && lstat(path, &st) == 0;
        if (switched) restore_fs_ids();
        prompt_close();
        if (error) {
            s->kind = 0;
            /* TRANSLATORS: %.200s is the file path; %s is the system error message. */
            toast(1, _("File not saved: %.200s: %s."), path, strerror(error));
            return 0;
        }
        if (exists) {
            char q[600];
            /* TRANSLATORS: %.300s is the file name; y and N are keys; keep y/N. */
            snprintf(q, sizeof q, _("A file named %.300s already exists. Overwrite it? y/N"), name);
            prompt_open(P_OVERWRITE, q, "", NULL);
            return 0;
        }
    }
    int question = prompt.kind, kind = s->kind;
    if (event != SAVE_NAME && event != SAVE_WRITE) prompt_close();
    s->kind = 0;
    if (kind == P_PDF_CONSENT) consent_job.kind = 0;
    if (event == SAVE_NO) {
        if (kind == P_PDF_SAVE_AS || kind == P_PDF_CONSENT || question == P_OVERWRITE) toast(0, "%s", _("Not saved."));
        return 0;
    }
    if (j->gen != doc.gen) return 0;
    if (event == SAVE_DISCARD) goto resume;
    if (kind == P_IMAGE) {
        int switched = base_as_user(1) == 0;
        int fd = switched ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644) : -1;
        if (switched) restore_fs_ids();
        FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
        int error = 0;
        if (f) {
            if (base_png_write_rgb(f, capture.px, (size_t)capture.w,
                                   (uint32_t)capture.w, (uint32_t)capture.h, -1) < 0) error = errno;
            if (fclose(f) != 0 && !error) error = errno;
        } else {
            error = errno;
            if (fd >= 0) close(fd);
        }
        /* TRANSLATORS: the two %d values are the image width and height in pixels. */
        if (!error) toast(0, _("Image [%d x %d] saved to PNG file."), capture.w, capture.h);
        /* TRANSLATORS: %.200s is the file path; %s is the system error message. */
        else toast(1, _("File not saved: %.200s: %s."), path, strerror(error));
        return 1;
    }
    if (event == SAVE_CONSENT) j->req.mode = VIEW_PDF_INVALIDATE_SIGNATURES;
    if (kind == P_PDF_UNSAVED || event == SAVE_WRITE) {
        if (snprintf(j->req.text, sizeof j->req.text, "%s", doc.path) >= (int)sizeof j->req.text) {
            /* TRANSLATORS: %.200s is the file path. */
            toast(1, _("The path %.200s is too long."), doc.path);
            return 0;
        }
    }
    if (push_job(j, event == SAVE_CONSENT) < 0) return 0;
    if (j->kind == J_PDF_WRITE) pdf_writes++;
    if (j->kind == J_EXPORT) toast(0, _("Exporting to %.200s ..."), basename(path));
    return 1;

resume:
    if (j->resume) {
        /* The held action may now close the document. */
        pdf.discard = 1;
        if (j->resume == A_TAB_SWITCH) tab_switch(j->resume_arg);
        else if (j->resume == A_CLOSE_TAB) {
            if (j->resume_arg >= 0 && j->resume_arg != tabs.current) tab_switch(j->resume_arg);
            tab_close();
        } else do_action(j->resume);
        pdf.discard = 0;
    }
    return 1;
}

/* Consume the pending PDF edit after the prompt closes; NULL cancels it. */
static void pdf_prompt_done(const char *text)
{
    int what = pdf.ed.what;
    pdf.ed.what = E_NONE;
    if (!text || what == E_NONE) return;
    struct job j = what == E_NEW ? pdf.ed.create :
        pdf_edit(what == E_FIELD ? VIEW_PDF_SET : VIEW_PDF_UPDATE,
                 pdf.ed.page, pdf.ed.object, pdf.ed.gen, 0, NULL, 0, 0, 0, 0, NULL);
    if (what == E_AUTHOR) {
        size_t n = strlen(text), k = n < sizeof j.req.author - 1 ? n : sizeof j.req.author - 1;
        if (k < n) while (k > 0 && ((unsigned char)text[k] & 0xC0) == 0x80) k--;
        memcpy(j.req.author, text, k);
        j.req.author[k] = '\0';
        j.req.mask = VIEW_SET_AUTHOR;
    } else {
        base_copy_z(j.req.text, sizeof j.req.text, text);
        if (what == E_CONTENTS) j.req.mask = VIEW_SET_CONTENTS;
        else if (what == E_FIELD) j.req.count = 1;
    }
    push_job(&j, 0);
}

/* Form fields. */
static int can_fill(void)
{
    if (pdf.flags & VIEW_PDF_CAN_FILL) return 1;
    toast(1, "%s", _("This document does not allow filling in its forms."));
    return 0;
}

static void field_set(int page, const struct view_field *f, int count, const char *const *values)
{
    if (f->truncated) return; /* Never send a value cut short by the renderer. */
    struct job j = pdf_edit(VIEW_PDF_SET, page, f->object, f->generation, 0, NULL, 0, 0, 0, 0, NULL);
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
    if (box.x0 < ax || box.y0 < ay || box.x1 > ax + aw || box.y1 > ay + ah) go(pos_point(page, 0, fmax(0, f->y0 - 24)));
    ui.dirty = 1;
}

/* The field used: Okular's widget's click, or Space on it. */
static void field_activate(int page, int index, int col, int row)
{
    const struct page *pg = &doc.page[page];
    const struct view_field *f = &pg->field[index];
    if (f->readonly) {
        /* TRANSLATORS: %.200s is the form field's name. */
        toast(0, _("%.200s is read-only."), f->name);
        return;
    }
    focus_field(page, f);
    int type = f->type, text = type == VIEW_FIELD_TEXT;
    if (type >= VIEW_FIELD_TEXT && type <= VIEW_FIELD_LIST && !can_fill()) return;
    switch (type) {
    case VIEW_FIELD_TEXT:
    case VIEW_FIELD_COMBO:
    case VIEW_FIELD_LIST:
        if (f->truncated) {
            /* TRANSLATORS: %.200s is the form field's name. */
            toast(1, text ? _("The text of %.200s is too long to edit here.") :
                             _("The options of %.200s are too long to choose here."), f->name);
            return;
        }
        if (!text) {
            struct item it[24];
            char labels[23][96];
            int n = f->options > 23 ? 23 : f->options;
            for (int k = 0; k < n; k++) {
                const struct view_option *o = &pg->option[f->first_option + k];
                snprintf(labels[k], sizeof labels[k], "%.90s", o->label[0] ? o->label : o->value);
                it[k] = (struct item){ labels[k], "", k + 1, o->selected };
            }
            if (f->options > n) toast(0, _("Only the first 23 of the %d options are listed."), f->options);
            enum { OTHER_VALUE = 1000 };
            if (f->editable_choice) it[n++] = (struct item){ _("Other value..."), "", OTHER_VALUE, 0 };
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
    case VIEW_FIELD_CHECKBOX:
    case VIEW_FIELD_RADIO: {
        int on = strcmp(f->value, f->on_value) == 0;
        /* A radio button chosen again stays chosen, as Qt's. */
        if (!on || type == VIEW_FIELD_CHECKBOX) {
            const char *values[] = { on ? "Off" : f->on_value };
            field_set(page, f, 1, values);
        }
        break;
    }
    case VIEW_FIELD_SIGNATURE:
        if (!settings.sidebar) sidebar(1);
        ui.tab = TAB_SIGNATURES;
        break;
    default:
        toast(0, "%s", _("Push buttons and their actions are not run here."));
        break;
    }
}

/* The screen cell under a field, for its menu. */
static void field_cell(int page, const struct view_field *f, int *col, int *row)
{
    struct pixel_rect box = screen_box(page, f->x0, f->y0, f->x1, f->y1);
    *col = base_clamp(box.x0 / cw, 0, ncols - 1);
    *row = base_clamp((box.y1 - top) / ch, 0, nrows - 1);
}

static int field_key(int key, int mods)
{
    int page, index;
    const struct view_field *f = focused_field(&page, &index);
    if (!f) return 0;
    int col, row, plain = !(mods & (KEYS_CTRL | KEYS_ALT));
    field_cell(page, f, &col, &row);
    if (f->type == VIEW_FIELD_TEXT) {
        if (key == '\n' || key == K_F1 + 1) {
            field_activate(page, index, col, row);
            return 1;
        }
        const char *typed = keys_typed(key);
        if (plain && (typed || key == '\b' || key == K_DEL)) {
            /* Tabbed into, a line edit has its text selected: typing replaces it. */
            field_activate(page, index, col, row);
            if (pdf_editing()) {
                ui_edit_reset(&prompt.in.edit, typed);
            }
            return 1;
        }
        return 0;
    }
    if (key == ' ' || (key == '\n' && f->type != VIEW_FIELD_CHECKBOX && f->type != VIEW_FIELD_RADIO)) {
        field_activate(page, index, col, row);
        return 1;
    }
    if ((key == K_UP || key == K_DOWN) && (f->type == VIEW_FIELD_COMBO || (f->type == VIEW_FIELD_LIST && !f->multiselect))) {
        /* Qt's combo box: the previous or next option. */
        const struct page *pg = &doc.page[page];
        int cur = -1;
        for (int k = 0; k < f->options; k++) if (pg->option[f->first_option + k].selected) cur = k;
        int next = base_clamp(cur + (key == K_DOWN ? 1 : -1), 0, f->options - 1);
        if (f->options && next != cur && can_fill() && !f->truncated) {
            const struct view_option *option = &pg->option[f->first_option + next];
            const char *values[] = { option->value };
            if (!option->truncated) field_set(page, f, 1, values);
        }
        return 1;
    }
    return 0;
}

/* Annotations: made with the tools, and changed. */
static void add_point(double x, double y)
{
    if (pdf.npts == VIEW_PDF_POINTS) {
        /* Full: every other point kept, the stroke's shape with half of them. */
        for (int k = 1; k < VIEW_PDF_POINTS / 2; k++) {
            pdf.pts[2 * k] = pdf.pts[4 * k];
            pdf.pts[2 * k + 1] = pdf.pts[4 * k + 1];
        }
        pdf.npts = VIEW_PDF_POINTS / 2;
    }
    pdf.pts[2 * pdf.npts] = (float)x;
    pdf.pts[2 * pdf.npts + 1] = (float)y;
    pdf.npts++;
}

/* Annotations can be made here: else why not is shown. */
static int can_annotate(void)
{
    if (!pdf_on()) toast(0, "%s", _("Annotations can be added to PDF documents."));
    else if (!(pdf.flags & VIEW_PDF_CAN_ANNOTATE)) toast(1, "%s", _("This document does not allow annotations."));
    else return 1;
    return 0;
}

static void delete_selected(void)
{
    const struct view_annot *a = selected();
    if (!a) return;
    if (!annot_editable(a)) { toast(1, "%s", _("This annotation cannot be deleted.")); return; }
    struct job j = pdf_edit(VIEW_PDF_DELETE, pdf.spage, a->object, a->generation, 0, NULL, 0, 0, 0, 0, NULL);
    push_job(&j, 0);
}

/* Okular's Open Pop-up Note and its properties' text: the contents edited. */
static void edit_selected(int what)
{
    const struct view_annot *a = selected();
    char q[400];
    if (!a) return;
    if (!annot_editable(a) || (what == E_CONTENTS && (a->flags & AF_LOCKED_CONTENTS))) { toast(1, "%s", _("The text of this annotation cannot be changed.")); return; }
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

/* Both style editors use the same menu choices. Only the picked member changes. */
static unsigned pdf_pick_setting(int col, int row, int slot, int stamp, struct pdf_style *s)
{
    static const unsigned masks[] = {
        [PS_COLOR] = VIEW_SET_COLOR, [PS_WIDTH] = VIEW_SET_WIDTH,
        [PS_OPACITY] = VIEW_SET_OPACITY, [PS_ICON] = VIEW_SET_ICON,
    };
    const char *const *icons = stamp ? stamps : note_icons;
    int nicons = stamp ? (int)(sizeof stamps / sizeof *stamps) : (int)(sizeof note_icons / sizeof *note_icons);
    int opacity = slot == PS_OPACITY;
    char text[10][40];
    float values[10];
    const char *labels[MENU_ITEMS];
    unsigned checked = 0;
    int n = slot == PS_COLOR ? NCOLORS : slot == PS_ICON ? nicons : opacity ? 10 : 9;
    for (int k = 0; k < n; k++) {
        int on;
        if (slot == PS_COLOR) {
            labels[k] = _(colors[k].name);
            on = s->has_rgb && colors[k].rgb == s->rgb;
        } else if (slot == PS_ICON) {
            labels[k] = icons[k];
            on = !strcmp(icons[k], s->icon);
        } else {
            values[k] = opacity ? (k + 1) / 10.0f : (k + 2) / 2.0f;
            if (opacity) snprintf(text[k], sizeof text[k], "%d%%", (k + 1) * 10);
            else snprintf(text[k], sizeof text[k], _("Width %g"), values[k]);
            labels[k] = text[k];
            on = opacity ? lround(s->opacity * 10) == k + 1 : fabs(s->width - values[k]) < 0.01;
        }
        if (on) checked |= 1u << k;
    }
    int k = menu_pick(col, row, labels, n, checked);
    if (k < 0) return 0;
    if (slot == PS_COLOR) { s->rgb = colors[k].rgb; s->has_rgb = 1; }
    else if (slot == PS_ICON) s->icon = icons[k];
    else if (opacity) s->opacity = values[k];
    else s->width = values[k];
    return masks[slot];
}

static void pdf_toolbar_setting(int col, int row, int slot)
{
    int t = pdf.tool;
    if (slot < PS_COLOR || slot >= PS_COUNT) return;
    if (slot == PS_KEEP) pdf.keep = !pdf.keep;
    else if (slot == PS_HIDE) do_action(A_ANNOTATE);
    else if (slot != PS_ICON && !t) toast(0, "%s", _("Choose an annotation tool first."));
    else {
        struct pdf_style s = { pdf.set[t].rgb, pdf.set[t].width, pdf.set[t].opacity, pdf.stamp, 1 };
        if (!pdf_pick_setting(col, row, slot, 1, &s)) return;
        if (slot == PS_ICON) {
            base_copy_z(pdf.stamp, sizeof pdf.stamp, s.icon);
            if (t != T_STAMP) choose_tool(T_STAMP);
        } else {
            pdf.set[t].rgb = s.rgb;
            pdf.set[t].width = s.width;
            pdf.set[t].opacity = s.opacity;
        }
        pdf_relayout(); /* a label's width may add/remove a row */
    }
}

static void pdf_annot_properties(int col, int row)
{
    const struct view_annot *a = selected();
    if (!a) return;
    if (!annot_editable(a)) { toast(1, "%s", _("This annotation cannot be changed here.")); return; }
    int type = a->type, page = pdf.spage, object = a->object, gen = a->generation;
    char icon[sizeof a->icon];
    base_copy_z(icon, sizeof icon, a->icon);
    struct pdf_style s = { 0, a->width, a->opacity, icon, a->color_n == 3 };
    for (int k = 0; s.has_rgb && k < 3; k++)
        s.rgb = s.rgb << 8 | (uint32_t)lround(fmin(1, fmax(0, a->color[k])) * 255);
    enum { PROP_CONTENTS = 1, PROP_AUTHOR, PROP_STYLE };
    struct item it[6];
    char labels[6][160];
    snprintf(labels[0], sizeof labels[0], _("Contents: %.60s"), a->contents);
    snprintf(labels[1], sizeof labels[1], _("Author: %.60s"), a->author);
    for (char *c = labels[0]; *c; c++) if ((unsigned char)*c < ' ') *c = ' ';
    it[0] = (struct item){ labels[0], "", PROP_CONTENTS, 0 };
    it[1] = (struct item){ labels[1], "", PROP_AUTHOR, 0 };
    int n = 2;
    const int order[] = { PS_COLOR, PS_OPACITY, PS_WIDTH, PS_ICON };
    for (size_t i = 0; i < sizeof order / sizeof *order; i++) {
        int slot = order[i];
        /* A typewriter's colour is kept in its font setting. */
        if (slot == PS_COLOR && type == VIEW_ANNOT_FREE_TEXT) continue;
        if (slot == PS_WIDTH && !((type >= VIEW_ANNOT_FREE_TEXT && type <= VIEW_ANNOT_POLY_LINE) || type == VIEW_ANNOT_INK)) continue;
        if (slot == PS_ICON && type != VIEW_ANNOT_TEXT && type != VIEW_ANNOT_STAMP) continue;
        pdf_style_label(labels[n], sizeof labels[n], slot, &s, type);
        it[n] = (struct item){ labels[n], "", PROP_STYLE + slot, 0 };
        n++;
    }
    int choice = run_menu(col, row, it, n);
    if (choice == PROP_CONTENTS || choice == PROP_AUTHOR) {
        edit_selected(choice == PROP_CONTENTS ? E_CONTENTS : E_AUTHOR);
        return;
    }
    if (choice < PROP_STYLE || choice > PROP_STYLE + PS_ICON) return;
    unsigned mask = pdf_pick_setting(col, row, choice - PROP_STYLE, type == VIEW_ANNOT_STAMP, &s);
    a = selected();
    if (!mask || !a || pdf.spage != page || a->object != object || a->generation != gen) return;
    struct job j = pdf_edit(VIEW_PDF_UPDATE, page, object, gen, 0, NULL, mask,
                            mask == VIEW_SET_COLOR ? s.rgb : 0, mask == VIEW_SET_OPACITY ? s.opacity : 1,
                            mask == VIEW_SET_WIDTH ? s.width : 0, mask == VIEW_SET_ICON ? s.icon : NULL);
    push_job(&j, 0);
}

/* The right button on an annotation (Browse): Okular's annotation menu. */
static int pdf_context_menu(int X, int Y, int col, int row)
{
    if (!pdf_on() || settings.tool != TOOL_BROWSE || pdf.tool) return 0;
    double px, py;
    int i = page_point(X, Y, 0, &px, &py), k = i >= 0 ? annot_at(i, px, py) : -1;
    if (k < 0) return 0;
    const struct view_annot *a = &doc.page[i].annot[k];
    select_annot(i, a);
    struct item it[4];
    int n = 0;
    it[n++] = (struct item){ _("Open Pop-up Note"), "", A_ANNOT_OPEN, 0 };
    if (a->contents[0]) it[n++] = (struct item){ _("Copy Text to Clipboard"), "", A_ANNOT_COPY, 0 };
    it[n++] = (struct item){ _("Delete"), "Del", A_ANNOT_DELETE, 0 };
    it[n++] = (struct item){ _("Properties"), "", A_ANNOT_PROPERTIES, 0 };
    do_action(run_menu(col, row, it, n));
    return 1;
}

static void choose_tool(int t)
{
    if (!can_annotate()) return;
    pdf_cancel_drag();
    /* Okular: the tool's button again stops annotating. */
    pdf.tool = pdf.tool == t ? T_NONE : t;
    cursor_shape(CURSOR_ARROW);
    if (pdf.tool) {
        unselect();
        if (!pdf.toolbar) { pdf.toolbar = 1; pdf_relayout(); }
        if (settings.tool != TOOL_BROWSE) do_action(A_BROWSE);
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
        if (pg->annots != 2 && !pg->annot) *loading = 1;
        for (int k = -1; pg->nannot && k < pg->nannot; k++) {
            if (narows == arows_size) {
                struct arow *r = realloc(arows, sizeof *r * (size_t)(arows_size + 64));
                if (!r) return narows;
                arows = r;
                arows_size += 64;
            }
            arows[narows++] = (struct arow){ i, k };
        }
    }
    return narows;
}
