/* The real actions exposed by the menu, shared with existing key handlers.
 * Included after editing/navigation functions so no second command path is
 * needed for saving, selection, search or document-change prompts.
 *
 * The menu bar is Kate's at kate dc92991f (apps/lib/data/kateui.rc) with
 * KTextEditor's bed9523 merged in (src/data/katepart5ui.rc) and the default
 * plugins' (addons/{search,filetree,tabswitcher,lspclient}/ui.rc): File, Edit,
 * Selection, Go, View, LSP Client, Tools, Sessions, in that order, each item
 * under the menu and submenu those files give it. Items edit has that Kate
 * keeps out of its menus (they only have shortcuts there) are put with their
 * kind, so that each stays reachable. */
/* Their Alt keys are EDITOR_MNEMONICS (edit.c): &File, &Edit, Sele&ction,
 * &Go, &View, &LSP Client, &Tools, Sess&ions. */
enum { MENU_FILE, MENU_EDIT, MENU_SELECTION, MENU_GO, MENU_VIEW, MENU_LSP, MENU_TOOLS, MENU_SESSIONS,
       EDITOR_MENUS,
       /* The submenus. */
       SUB_FIND_VARIANTS = EDITOR_MENUS, SUB_BOOKMARKS, SUB_SPLIT_VIEW, SUB_TOOL_VIEWS, SUB_WORD_WRAP, SUB_BORDERS,
       SUB_CODE_FOLDING, FIRST_SHORTCUTS };

static const char *const editor_titles[] = {
    [MENU_FILE] = N_("File"), [MENU_EDIT] = N_("Edit"), [MENU_SELECTION] = N_("Selection"),
    [MENU_LSP] = N_("LSP Client"), [MENU_TOOLS] = N_("Tools"), [MENU_SESSIONS] = N_("Sessions"),
};

static const char *editor_menu_title(int menu)
{
    if (menu == MENU_GO) return C_("menu", "Go");
    if (menu == MENU_VIEW) return C_("menu", "View");
    return _(editor_titles[menu]);
}

/* A line's text for a menu, at most n bytes of it (KStringHandler::rsqueeze's
 * part), tabs as spaces. */
static void line_label(struct doc *d, size_t line, size_t n, char *out, size_t size)
{
    size_t at = line_start(d, line), len = min_z(line_end(d, line) - at, n);
    char *text = buffer_dup(&d->buf, at, len);
    snprintf(out, size, "%s", text ? text : "");
    free(text);
    for (char *p = out; *p; p++) {
        if (*p == '\t') *p = ' ';
    }
}

/* These constraints describe menu availability; key handlers retain their own focus rules. */
static unsigned editor_command_state(int id, void *arg)
{
    if (!arg) return 0;
    struct tab *t = cur_tab();
    int enabled = t != NULL, checked = 0;
    switch (id) {
    case EA_SAVE_ALL: case EA_CLOSE_ALL: case EA_PREV_DOCUMENT: case EA_NEXT_DOCUMENT: enabled = ndocs > 0; break;
    case EA_RELOAD: case EA_REOPEN_ENCODING: enabled = t && t->doc->path[0]; break;
    case EA_UNDO: enabled = t && t->doc->done > 0; break;
    case EA_REDO: enabled = t && t->doc->done < t->doc->count; break;
    case EA_CUT: case EA_COPY: case EA_DESELECT: enabled = t && has_sel(t); break;
    case EA_PASTE: case EA_PASTE_SELECTION: enabled = t && !t->doc->readonly; break;
    case EA_OVERWRITE: checked = t && t->doc->overwrite; break;
    case EA_READONLY: checked = t && t->doc->readonly; break;
    case EA_BLOCK: checked = t && mc_block(t); break;
    case EA_CLEAR_CARETS: enabled = t && mc_count(t) > 1; break;
    case EA_LAST_USED: case EA_LAST_USED_REVERSE: enabled = ndocs > 1; break;
    case EA_NEXT_TAB: case EA_PREV_TAB: enabled = spaces[active].ntabs > 1; break;
    case EA_SET_BOOKMARK: checked = t && bookmarked(t->doc, line_of(t->doc, t->cursor)); break;
    case EA_CLEAR_BOOKMARKS: enabled = t && ui_of(t->doc)->bookmarks.n; break;
    case EA_PREV_VIEW: case EA_NEXT_VIEW: case EA_TOGGLE_SPLIT: case EA_CLOSE_VIEW: case EA_CLOSE_OTHER_VIEWS:
        enabled = nspaces > 1; break;
    case EA_SPLIT_V: case EA_SPLIT_H: enabled = nspaces < MAX_SPACES; break;
    case EA_SIDEBARS: enabled = 1; checked = sidebar; break;
    case EA_DOCUMENTS: case EA_PROJECTS:
        enabled = 1; checked = sidebar && side_view == (id == EA_DOCUMENTS ? SIDE_DOCUMENTS : SIDE_PROJECTS); break;
    case EA_WRAP: checked = t && t->wrap; break;
    case EA_ICON_BORDER: checked = t && t->icons; break;
    case EA_NUMBERS: checked = t && t->numbers; break;
    case EA_SCROLLBAR_MARKS: case EA_MINIMAP:
        enabled = t && t->scrollbar; checked = t && (id == EA_MINIMAP ? t->minimap : t->marks); break;
    case EA_NEW: case EA_OPEN: case EA_QUIT: case EA_FIND_FILES: case EA_FILE_RESULTS: case EA_QUICK_OPEN: case EA_SESSION_MANAGE:
        enabled = 1; break;
    }
    return (enabled ? 0 : UI_CMD_DISABLED) | (checked ? UI_CMD_CHECKED : 0);
}

static int editor_invoke(int id, void *arg)
{
    return editor_dispatch(id, active, arg ? EDITOR_MENU : EDITOR_KEY);
}

enum { EDITOR_WINDOW = 1 << 8, BOOKMARK_MENU_LIMIT = 24 };
static int menu_origin; /* a non-NULL set argument enables menu availability checks */
static struct ui_command_set bookmarks_menu;
static const struct ui_command_set editor_sets[FIRST_SHORTCUTS + 1];

#define EDITOR_COMMAND(id_, name_, keys_, flags_) \
    .id = id_, .name = name_, .shortcut = keys_, .state = editor_command_state, .projections = UI_CMD_MENU | (flags_)
#define MENU_COMMAND(id_, name_, keys_) EDITOR_COMMAND(id_, name_, keys_, 0)
#define WINDOW_COMMAND(id_, name_, keys_) EDITOR_COMMAND(id_, name_, keys_, EDITOR_WINDOW)
#define CHORDS(...) .chords = (const struct ui_chord[]){ __VA_ARGS__ }, \
                    .nchords = G_N_ELEMENTS(((const struct ui_chord[]){ __VA_ARGS__ }))

static const struct ui_command sub_find_variants_rows[] = {
    { MENU_COMMAND(EA_NEXT_MATCH, N_("Find Next"), "F3"), .action = ACT_FIND_NEXT },
    { MENU_COMMAND(EA_PREV_MATCH, N_("Find Previous"), "Shift+F3"), .action = ACT_FIND_PREV },
    { MENU_COMMAND(EA_FIND_SELECTED, N_("Find Selected"), "Ctrl+H"), CHORDS({ 'h', KEYS_CTRL }) },
    { MENU_COMMAND(EA_FIND_SELECTED_BACK, N_("Find Selected Backwards"), "Ctrl+Shift+H"), CHORDS({ 'h', KEYS_CTRL | KEYS_SHIFT }) },
};

static const struct ui_command sub_bookmarks_rows[] = {
    { MENU_COMMAND(EA_SET_BOOKMARK, N_("Toggle Bookmark"), "Ctrl+B"), CHORDS({ 'b', KEYS_CTRL }) },
    { MENU_COMMAND(EA_CLEAR_BOOKMARKS, N_("Clear All Bookmarks"), "") },
    { .id = EA_PREV_BOOKMARK, .shortcut = "Alt+PgUp", .projections = UI_CMD_MENU, CHORDS({ K_PGUP, KEYS_ALT }) },
    { .id = EA_NEXT_BOOKMARK, .shortcut = "Alt+PgDown", .projections = UI_CMD_MENU, CHORDS({ K_PGDN, KEYS_ALT }) },
};

static const struct ui_command sub_split_view_rows[] = {
    { WINDOW_COMMAND(EA_PREV_VIEW, N_("Previous Split View"), "Shift+F8"), CHORDS({ K_F1 + 7, KEYS_SHIFT }) },
    { WINDOW_COMMAND(EA_NEXT_VIEW, N_("Next Split View"), "F8"), CHORDS({ K_F1 + 7, 0 }) },
    { WINDOW_COMMAND(EA_SPLIT_V, N_("Split Vertical"), "Ctrl+Shift+L"), CHORDS({ 'l', KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_SPLIT_H, N_("Split Horizontal"), "") },
    { MENU_COMMAND(EA_TOGGLE_SPLIT, N_("Toggle Orientation"), "") },
    { MENU_COMMAND(EA_CLOSE_VIEW, N_("Close Current View"), "Ctrl+Shift+R"), CHORDS({ 'r', KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_CLOSE_OTHER_VIEWS, N_("Close Inactive Views"), "") },
};

static const struct ui_command sub_tool_views_rows[] = {
    { WINDOW_COMMAND(EA_SIDEBARS, N_("Show Sidebars"), "Ctrl+Alt+Shift+F"), CHORDS({ 'f', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_DOCUMENTS, N_("Show Documents"), "") },
    { MENU_COMMAND(EA_PROJECTS, N_("Show Projects"), "") },
};

static const struct ui_command sub_word_wrap_rows[] = {
    { MENU_COMMAND(EA_WRAP, N_("Dynamic Word Wrap"), "") },
};

static const struct ui_command sub_borders_rows[] = {
    { MENU_COMMAND(EA_ICON_BORDER, N_("Show Icon Border"), "F6"), CHORDS({ K_F1 + 5, 0 }) },
    { MENU_COMMAND(EA_NUMBERS, N_("Show Line Numbers"), "") },
    { MENU_COMMAND(EA_SCROLLBAR_MARKS, N_("Show Scrollbar Marks"), "") },
    { MENU_COMMAND(EA_MINIMAP, N_("Show Scrollbar Mini-Map"), "") },
};

static const struct ui_command sub_code_folding_rows[] = {
    { MENU_COMMAND(EA_FOLD_CURRENT, N_("Fold Current Node"), "") },
    { MENU_COMMAND(EA_UNFOLD_CURRENT, N_("Unfold Current Node"), "") },
    { WINDOW_COMMAND(EA_FOLD_TOP, N_("Fold Toplevel Nodes"), "Ctrl+Shift+["), CHORDS({ '{', KEYS_CTRL | KEYS_SHIFT }) },
    { WINDOW_COMMAND(EA_UNFOLD_TOP, N_("Unfold Toplevel Nodes"), "Ctrl+Shift+]"), CHORDS({ '}', KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_FOLD_ALL, N_("Fold All Recursively"), "") },
    { MENU_COMMAND(EA_UNFOLD_ALL, N_("Unfold All Recursively"), "") },
};

static const struct ui_command menu_file_rows[] = {
    { WINDOW_COMMAND(EA_NEW, N_("New"), "Ctrl+N"), .action = ACT_NEW },
    { WINDOW_COMMAND(EA_OPEN, N_("Open..."), "Ctrl+O"), .action = ACT_OPEN },
    { MENU_COMMAND(EA_SAVE, N_("Save"), "Ctrl+S"), .action = ACT_SAVE },
    { MENU_COMMAND(EA_SAVE_AS, N_("Save As..."), "Ctrl+Shift+S"), .action = ACT_SAVE_AS },
    { WINDOW_COMMAND(EA_SAVE_ALL, N_("Save All"), "Ctrl+L"), CHORDS({ 'l', KEYS_CTRL }) },
    { WINDOW_COMMAND(EA_RELOAD, N_("Reload"), "F5"), .action = ACT_RELOAD },
    { MENU_COMMAND(EA_CLOSE, N_("Close"), "Ctrl+W"), .action = ACT_CLOSE_TAB },
    { MENU_COMMAND(EA_CLOSE_ALL, N_("Close All"), "") },
    { MENU_COMMAND(EA_QUIT, N_("Quit"), "Ctrl+Q") },
};

static const struct ui_command menu_edit_rows[] = {
    { MENU_COMMAND(EA_UNDO, N_("Undo"), "Ctrl+Z"), .action = ACT_UNDO },
    { MENU_COMMAND(EA_REDO, N_("Redo"), "Ctrl+Shift+Z"), .action = ACT_REDO },
    { MENU_COMMAND(EA_CUT, N_("Cut"), "Ctrl+X"), .action = ACT_CUT },
    { MENU_COMMAND(EA_COPY, N_("Copy"), "Ctrl+C"), .action = ACT_COPY },
    { MENU_COMMAND(EA_PASTE, N_("Paste"), "Ctrl+V"), .action = ACT_PASTE },
    { MENU_COMMAND(EA_PASTE_SELECTION, N_("Paste Selection"), "Ctrl+Shift+Ins") },
    { MENU_COMMAND(EA_OVERWRITE, N_("Overwrite Mode"), "Ins") },
    { MENU_COMMAND(EA_READONLY, N_("Read Only Mode"), "") },
    { MENU_COMMAND(EA_FIND, N_("Find..."), "Ctrl+F"), .action = ACT_FIND },
    { .id = EA_SUBMENU + SUB_FIND_VARIANTS, .name = N_("Find Variants"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_FIND_VARIANTS] },
    { MENU_COMMAND(EA_REPLACE, N_("Replace..."), "Ctrl+R"), CHORDS({ 'r', KEYS_CTRL }) },
    { WINDOW_COMMAND(EA_FIND_FILES, N_("Find in Files..."), "Ctrl+Shift+F"), .action = ACT_FIND_IN_FILES },
    { MENU_COMMAND(EA_FILE_RESULTS, N_("Find in Files Results..."), "") },
};

static const struct ui_command menu_selection_rows[] = {
    { MENU_COMMAND(EA_SELECT_ALL, N_("Select All"), "Ctrl+A"), .action = ACT_SELECT_ALL },
    { MENU_COMMAND(EA_DESELECT, N_("Deselect"), "Ctrl+Shift+A"), .action = ACT_DESELECT },
    { MENU_COMMAND(EA_BLOCK, N_("Block Selection Mode"), "Ctrl+Shift+B"), CHORDS({ 'b', KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_TOGGLE_COMMENT, N_("Toggle Comment"), "Ctrl+/"), CHORDS({ '/', KEYS_CTRL }, { '/', KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_COMMENT, N_("Comment"), "Ctrl+D"), CHORDS({ 'd', KEYS_CTRL }) },
    { MENU_COMMAND(EA_UNCOMMENT, N_("Uncomment"), "Ctrl+Shift+D"), CHORDS({ 'd', KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_ADD_ABOVE, N_("Add Caret above Cursor"), "Ctrl+Alt+Up"), CHORDS({ K_UP, KEYS_CTRL | KEYS_ALT }) },
    { MENU_COMMAND(EA_ADD_BELOW, N_("Add Caret below Cursor"), "Ctrl+Alt+Down"), CHORDS({ K_DOWN, KEYS_CTRL | KEYS_ALT }) },
    { MENU_COMMAND(EA_LINE_CARETS, N_("Add Cursors to Line Ends"), "Shift+Alt+I"), CHORDS({ 'i', KEYS_ALT | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_NEXT_OCCURRENCE, N_("Find and Select Next Occurrence"), "Alt+J"), CHORDS({ 'j', KEYS_ALT }) },
    { MENU_COMMAND(EA_ALL_OCCURRENCES, N_("Find and Select All Occurrences"), "Ctrl+Alt+Shift+J"), CHORDS({ 'j', KEYS_ALT | KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_SKIP_OCCURRENCE, N_("Mark Currently Selected Occurrence as Skipped"), "Alt+K"), CHORDS({ 'k', KEYS_ALT }) },
    { MENU_COMMAND(EA_REMOVE_EMPTY, N_("Remove Cursors from Empty Lines"), "") },
    { MENU_COMMAND(EA_CLEAR_CARETS, N_("Remove Additional Cursors"), "Esc") },
};

static const struct ui_command menu_go_rows[] = {
    { WINDOW_COMMAND(EA_QUICK_OPEN, N_("Quick Open"), "Ctrl+Alt+O"), CHORDS({ 'o', KEYS_CTRL | KEYS_ALT }) },
    { MENU_COMMAND(EA_LAST_USED, N_("Last Used Views"), "Ctrl+Tab") },
    { MENU_COMMAND(EA_LAST_USED_REVERSE, N_("Last Used Views (Reverse)"), "Ctrl+Shift+Tab") },
    { MENU_COMMAND(EA_GOTO, N_("Go to Line..."), "Ctrl+G"), CHORDS({ 'g', KEYS_CTRL }, { 'g', KEYS_CTRL | KEYS_SHIFT }) },
    { WINDOW_COMMAND(EA_PREV_DOCUMENT, N_("Previous Document"), "Alt+Up"), .action = ACT_UP },
    { WINDOW_COMMAND(EA_NEXT_DOCUMENT, N_("Next Document"), "Alt+Down"), CHORDS({ K_DOWN, KEYS_ALT }) },
    { WINDOW_COMMAND(EA_NEXT_TAB, N_("Next Tab"), "Alt+Right"), .action = ACT_FORWARD },
    { WINDOW_COMMAND(EA_PREV_TAB, N_("Previous Tab"), "Alt+Left"), .action = ACT_BACK },
    { MENU_COMMAND(EA_PREV_MODIFIED, N_("Go to Previous Modified Line"), "") },
    { MENU_COMMAND(EA_NEXT_MODIFIED, N_("Go to Next Modified Line"), "") },
    { MENU_COMMAND(EA_MATCH_BRACKET, N_("Go to Matching Bracket"), "Ctrl+6"), CHORDS({ K_CTRL_0 + 6, KEYS_CTRL }, { K_CTRL_0 + 6, KEYS_CTRL | KEYS_SHIFT }) },
    { MENU_COMMAND(EA_SELECT_BRACKET, N_("Select to Matching Bracket"), "Ctrl+Shift+6"), CHORDS({ 0x1E, KEYS_CTRL }, { 0x1E, KEYS_CTRL | KEYS_SHIFT }) },
    { .id = EA_SUBMENU + SUB_BOOKMARKS, .name = N_("Bookmarks"), .projections = UI_CMD_MENU, .submenu = &bookmarks_menu },
};

static const struct ui_command menu_view_rows[] = {
    { .id = EA_SUBMENU + SUB_SPLIT_VIEW, .name = N_("Split View"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_SPLIT_VIEW] },
    { .id = EA_SUBMENU + SUB_TOOL_VIEWS, .name = N_("Tool Views"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_TOOL_VIEWS] },
    { WINDOW_COMMAND(EA_FONT_UP, N_("Enlarge Font"), "Ctrl++"), .action = ACT_ZOOM_IN },
    { WINDOW_COMMAND(EA_FONT_DOWN, N_("Shrink Font"), "Ctrl+-"), .action = ACT_ZOOM_OUT },
    { WINDOW_COMMAND(EA_FONT_RESET, N_("Reset Font Size"), "Ctrl+0"), .action = ACT_ZOOM_RESET },
    { .id = EA_SUBMENU + SUB_WORD_WRAP, .name = N_("Word Wrap"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_WORD_WRAP] },
    { .id = EA_SUBMENU + SUB_BORDERS, .name = N_("Borders"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_BORDERS] },
    { .id = EA_SUBMENU + SUB_CODE_FOLDING, .name = N_("Code Folding"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_CODE_FOLDING] },
};

static const struct ui_command menu_lsp_rows[] = {
    { WINDOW_COMMAND(EA_LANGUAGE, N_("Language Server..."), "Ctrl+Alt+K"), CHORDS({ 'k', KEYS_CTRL | KEYS_ALT }, { 'k', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }, { 'K', KEYS_CTRL | KEYS_ALT }, { 'K', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }) },
};

static const struct ui_command menu_tools_rows[] = {
    { MENU_COMMAND(EA_REOPEN_ENCODING, N_("Reopen with Encoding..."), "") },
    { MENU_COMMAND(EA_INDENT, N_("Indent"), "Ctrl+I"), CHORDS({ 'i', KEYS_CTRL }) },
    { MENU_COMMAND(EA_UNINDENT, N_("Unindent"), "Ctrl+Shift+I"), CHORDS({ 'i', KEYS_CTRL | KEYS_SHIFT }) },
};

static const struct ui_command menu_sessions_rows[] = {
    { MENU_COMMAND(EA_SESSION_MANAGE, N_("Manage Sessions..."), "") },
};

static const struct ui_command editor_keys_rows[] = {
    { .id = EA_LSP_METHOD + ED_LSP_COMPLETION, .projections = EDITOR_WINDOW,
      CHORDS({ ' ', KEYS_CTRL | KEYS_ALT }, { ' ', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }) },
    { .id = EA_LSP_METHOD + ED_LSP_DEFINITION, .projections = EDITOR_WINDOW, CHORDS({ K_F1 + 11, 0 }) },
    { .id = EA_LSP_METHOD + ED_LSP_DECLARATION, .projections = EDITOR_WINDOW, CHORDS({ K_F1 + 11, KEYS_SHIFT }) },
    { .id = EA_LSP_METHOD + ED_LSP_RENAME, .projections = EDITOR_WINDOW,
      CHORDS({ K_F1 + 1, KEYS_CTRL }, { K_F1 + 1, KEYS_CTRL | KEYS_ALT }, { K_F1 + 1, KEYS_CTRL | KEYS_SHIFT }, { K_F1 + 1, KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }) },
    { .id = EA_LSP_METHOD + ED_LSP_CODE_ACTION, .projections = EDITOR_WINDOW, CHORDS({ '.', KEYS_CTRL }) },
    { .id = EA_DELETE_LINES, CHORDS({ 'k', KEYS_CTRL }, { 'k', KEYS_CTRL | KEYS_SHIFT }) },
    { .id = EA_CONTEXT_MENU, .projections = EDITOR_WINDOW, .action = ACT_CONTEXT_MENU },
};

#undef CHORDS
#undef WINDOW_COMMAND
#undef MENU_COMMAND
#undef EDITOR_COMMAND

#define EDITOR_SET(rows) { rows, G_N_ELEMENTS(rows), editor_invoke, &menu_origin }
static const struct ui_command_set editor_sets[] = {
    [MENU_FILE] = EDITOR_SET(menu_file_rows),
    [MENU_EDIT] = EDITOR_SET(menu_edit_rows),
    [MENU_SELECTION] = EDITOR_SET(menu_selection_rows),
    [MENU_GO] = EDITOR_SET(menu_go_rows),
    [MENU_VIEW] = EDITOR_SET(menu_view_rows),
    [MENU_LSP] = EDITOR_SET(menu_lsp_rows),
    [MENU_TOOLS] = EDITOR_SET(menu_tools_rows),
    [MENU_SESSIONS] = EDITOR_SET(menu_sessions_rows),
    [SUB_FIND_VARIANTS] = EDITOR_SET(sub_find_variants_rows),
    [SUB_BOOKMARKS] = EDITOR_SET(sub_bookmarks_rows),
    [SUB_SPLIT_VIEW] = EDITOR_SET(sub_split_view_rows),
    [SUB_TOOL_VIEWS] = EDITOR_SET(sub_tool_views_rows),
    [SUB_WORD_WRAP] = EDITOR_SET(sub_word_wrap_rows),
    [SUB_BORDERS] = EDITOR_SET(sub_borders_rows),
    [SUB_CODE_FOLDING] = EDITOR_SET(sub_code_folding_rows),
    [FIRST_SHORTCUTS] = EDITOR_SET(editor_keys_rows),
};
#undef EDITOR_SET

static char bookmark_labels[BOOKMARK_MENU_LIMIT + 2][128];

static const char *bookmark_command_label(int id, void *arg)
{
    (void)arg;
    return bookmark_labels[id == EA_PREV_BOOKMARK ? 0 : id == EA_NEXT_BOOKMARK ? 1 : id - EA_BOOKMARK + 2];
}

static const struct ui_command_set *editor_menu_set(int menu)
{
    if (menu == MENU_GO || menu == SUB_BOOKMARKS) {
        static struct ui_command rows[G_N_ELEMENTS(sub_bookmarks_rows) + BOOKMARK_MENU_LIMIT];
        struct tab *t = cur_tab();
        size_t n = G_N_ELEMENTS(sub_bookmarks_rows) - 2;
        memcpy(rows, sub_bookmarks_rows, n * sizeof *rows);
        if (t) {
            struct anchors *a = &ui_of(t->doc)->bookmarks;
            size_t start = line_start(t->doc, line_of(t->doc, t->cursor)), i = anchors_find(a, start);
            size_t next = i + (i < a->n && a->at[i] == start);
            const size_t neighbours[] = { i ? a->at[i - 1] : SIZE_MAX, next < a->n ? a->at[next] : SIZE_MAX };
            for (size_t k = 0; k < G_N_ELEMENTS(neighbours); k++) if (neighbours[k] != SIZE_MAX) {
                size_t line = line_of(t->doc, neighbours[k]);
                char text[48];
                line_label(t->doc, line, 24, text, sizeof text);
                /* TRANSLATORS: %ld is the bookmark's line number, %s is the start of that line's text. */
                snprintf(bookmark_labels[k], sizeof bookmark_labels[k], k ? _("Next: %ld - \"%s\"") : _("Previous: %ld - \"%s\""),
                         (long)line + 1, text);
                rows[n] = sub_bookmarks_rows[k + 2];
                rows[n++].label = bookmark_command_label;
            }
        }
        for (size_t i = 0; t && i < ui_of(t->doc)->bookmarks.n && i < BOOKMARK_MENU_LIMIT; i++) {
            size_t line = line_of(t->doc, ui_of(t->doc)->bookmarks.at[i]);
            char text[48];
            line_label(t->doc, line, 40, text, sizeof text);
            snprintf(bookmark_labels[i + 2], sizeof bookmark_labels[i + 2], "%zu - \"%s\"", line + 1, text);
            rows[n++] = (struct ui_command){ .id = EA_BOOKMARK + (int)i, .label = bookmark_command_label,
                                             .shortcut = "", .projections = UI_CMD_MENU };
        }
        bookmarks_menu = (struct ui_command_set){ rows, n, editor_invoke, &menu_origin };
    }
    return menu == SUB_BOOKMARKS ? &bookmarks_menu : &editor_sets[menu];
}

/* Shortcuts can reveal the text caret; menu choices keep their input focus. */
static int editor_dispatch(enum editor_action action, int space, enum editor_origin origin)
{
    struct tab *t = tab_of(space);
    switch (action) {
    case EA_NEW: new_document(); break;
    case EA_OPEN: open_dialog(); break;
    case EA_SAVE: if (t) save(t->doc); break;
    case EA_SAVE_AS: if (t) save_as(t->doc); break;
    case EA_SAVE_ALL: save_all(); break;
    case EA_RELOAD:
        if (t && t->doc->path[0] && (!doc_modified(t->doc) || query_close(t->doc))) reload(t->doc);
        break;
    case EA_CLOSE: if (t) close_tab(space, spaces[space].cur); break;
    case EA_CLOSE_ALL:
        if (query_quit()) {
            for (int s = 0; s < nspaces; s++) while (spaces[s].ntabs) drop_tab(s, 0);
            while (ndocs) free_doc(docs[0]);
        }
        break;
    case EA_QUIT: quit_requested = 1; handle_quit_request(); break;
    case EA_UNDO: if (t) undo_redo(space, t, 0); break;
    case EA_REDO: if (t) undo_redo(space, t, 1); break;
    case EA_CUT:
        if (t) { copy(t, 1); if (origin != EDITOR_MENU) show_cursor(space, t, 0); }
        break;
    case EA_COPY: if (t) copy(t, 0); break;
    case EA_PASTE: if (t) paste(space, t, 0); break;
    case EA_PASTE_SELECTION: if (t) paste(space, t, 1); break;
    case EA_OVERWRITE: if (t) t->doc->overwrite = !t->doc->overwrite; break;
    case EA_SELECT_ALL: if (t) mc_select_all(t); break;
    case EA_DESELECT: if (t) mc_deselect(t); break;
    case EA_SPLIT_V: split_direction(1); break;
    case EA_SPLIT_H: split_direction(0); break;
    case EA_TOGGLE_SPLIT: edit_layout_toggle(&view_layout, active); break;
    case EA_CLOSE_VIEW: drop_space(active); break;
    case EA_CLOSE_OTHER_VIEWS:
        while (nspaces > 1) drop_space(active == 0 ? nspaces - 1 : 0);
        break;
    case EA_NEXT_VIEW:
    case EA_PREV_VIEW:
        if (nspaces > 1) {
            active = (space + (action == EA_NEXT_VIEW ? 1 : nspaces - 1)) % nspaces;
            if (origin != EDITOR_MENU) { bar.focus = FOCUS_VIEW; tree_focus = 0; }
            follow_project();
        }
        break;
    case EA_SIDEBARS: toggle_sidebar(); break;
    case EA_PROJECTS: show_tool_view(SIDE_PROJECTS); break;
    case EA_WRAP:
        if (t) { t->wrap = !t->wrap; t->sub = t->left = 0; show_cursor(active, t, 0); }
        break;
    case EA_NUMBERS: if (t) { t->numbers = !t->numbers; show_cursor(active, t, 0); } break;
    case EA_ICON_BORDER: if (t) { t->icons = !t->icons; show_cursor(active, t, 0); } break;
    case EA_FIND: if (t) open_search(0); break;
    case EA_REPLACE: if (t) open_search(1); break;
    case EA_NEXT_MATCH: if (t) find_next(0); break;
    case EA_PREV_MATCH: if (t) find_next(1); break;
    case EA_FIND_SELECTED: if (t) find_selected(active, 0); break;
    case EA_FIND_SELECTED_BACK: if (t) find_selected(active, 1); break;
    case EA_GOTO: if (t) open_goto(); break;
    case EA_COMMENT:
    case EA_UNCOMMENT:
    case EA_TOGGLE_COMMENT:
        if (t) comment(space, t, action == EA_COMMENT ? COMMENT : action == EA_UNCOMMENT ? UNCOMMENT : TOGGLE_COMMENT);
        break;
    case EA_INDENT:
    case EA_UNINDENT:
        if (t) {
            indent_selection(t, action == EA_INDENT ? 1 : -1);
            if (origin != EDITOR_MENU) show_cursor(space, t, 0);
        }
        break;
    case EA_DELETE_LINES: if (t) delete_lines(space, t); break;
    case EA_MATCH_BRACKET: if (t) to_bracket(active, t, 0); break;
    case EA_SELECT_BRACKET: if (t) to_bracket(active, t, 1); break;
    case EA_READONLY: if (t) toggle_readonly(t->doc); break;
    case EA_REOPEN_ENCODING: if (t) reopen_encoding(t->doc); break;
    case EA_FONT_UP: font_zoom(1, 0); break;
    case EA_FONT_DOWN: font_zoom(-1, 0); break;
    case EA_FONT_RESET: font_zoom(0, 1); break;
    case EA_LANGUAGE:
        if ((origin != EDITOR_MENU) && !t) return 0;
        language_menu();
        break;
    case EA_SESSION_MANAGE: session_menu(); break;
    case EA_ADD_ABOVE:
    case EA_ADD_BELOW:
        if (t) mc_add_vertical(space, t, action == EA_ADD_ABOVE ? -1 : 1);
        break;
    case EA_LINE_CARETS: if (t) mc_line_ends(space, t); break;
    case EA_NEXT_OCCURRENCE:
    case EA_ALL_OCCURRENCES:
        if (t) mc_occurrence(space, t, action == EA_ALL_OCCURRENCES);
        break;
    case EA_SKIP_OCCURRENCE: if (t) mc_skip(t); break;
    case EA_BLOCK: if (t) mc_toggle_block(t); break;
    case EA_REMOVE_EMPTY: if (t) mc_remove_empty(t); break;
    case EA_CLEAR_CARETS: if (t) mc_clear(t); break;
    case EA_FOLD_CURRENT: if (t) fold_current(t, 1, 0); break;
    case EA_UNFOLD_CURRENT: if (t) fold_current(t, 0, 0); break;
    case EA_FOLD_TOP: if (t) fold_top_level(t, 1, 0); break;
    case EA_UNFOLD_TOP: if (t) fold_top_level(t, 0, 0); break;
    case EA_FOLD_ALL: if (t) fold_top_level(t, 1, 1); break;
    case EA_UNFOLD_ALL: if (t) fold_top_level(t, 0, 1); break;
    case EA_FIND_FILES: filesearch_menu(); break;
    case EA_FILE_RESULTS: filesearch_results_ui(); break;
    case EA_QUICK_OPEN: quick_open(); break;
    case EA_LAST_USED:
    case EA_LAST_USED_REVERSE:
        if (!switcher_open()) {
            switcher_walk(action == EA_LAST_USED_REVERSE);
            doc_switcher.held = origin == EDITOR_HELD_CTRL;
        }
        break;
    case EA_PREV_DOCUMENT: docs_step(-1); break;
    case EA_NEXT_DOCUMENT: docs_step(1); break;
    case EA_NEXT_TAB: tab_step(1); break;
    case EA_PREV_TAB: tab_step(-1); break;
    case EA_DOCUMENTS: show_tool_view(SIDE_DOCUMENTS); break;
    case EA_SCROLLBAR_MARKS: if (t) t->marks = !t->marks; break;
    case EA_MINIMAP:
        if (t) { t->minimap = !t->minimap; show_cursor(active, t, 0); }
        break;
    case EA_SET_BOOKMARK: if (t) bookmark_toggle(t); break;
    case EA_CLEAR_BOOKMARKS: if (t) bookmarks_clear(t->doc); break;
    case EA_PREV_BOOKMARK: if (t) bookmark_step(active, t, -1); break;
    case EA_NEXT_BOOKMARK: if (t) bookmark_step(active, t, 1); break;
    case EA_PREV_MODIFIED: if (t) modified_line_step(active, t, -1); break;
    case EA_NEXT_MODIFIED: if (t) modified_line_step(active, t, 1); break;
    case EA_CONTEXT_MENU: editor_menu(MENU_EDIT); break;
    default:
        if (action >= EA_TAB_NUMBER && action < EA_TAB_NUMBER + 10) {
            int i = action - EA_TAB_NUMBER;
            if (i < spaces[space].ntabs) { show_tab(space, i); follow_project(); }
        } else if (action >= EA_LSP_METHOD && action <= EA_LSP_METHOD + ED_LSP_SWITCH_SOURCE_HEADER) {
            if (!t) return 0;
            language_request_action(action - EA_LSP_METHOD);
        } else if (t && action >= EA_BOOKMARK && (size_t)(action - EA_BOOKMARK) < ui_of(t->doc)->bookmarks.n) {
            bookmark_go(space, t, line_of(t->doc, ui_of(t->doc)->bookmarks.at[action - EA_BOOKMARK]));
        } else return 0;
    }
    return 1;
}

/* Window commands precede the focused bar; view commands follow it. */
static int editor_shortcut(int window, int key, int mods, int action)
{
    int chord = mods & (KEYS_CTRL | KEYS_ALT | KEYS_SHIFT);
    if (window && chord == KEYS_ALT && key >= '0' && key <= '9')
        return editor_dispatch(EA_TAB_NUMBER + (key == '0' ? 9 : key - '1'), active, EDITOR_KEY);
    if (window && action == ACT_NEXT_TAB) return editor_dispatch(EA_NEXT_TAB, active, EDITOR_KEY);
    if (window && action == ACT_PREV_TAB) return editor_dispatch(EA_PREV_TAB, active, EDITOR_KEY);
    int shared = (mods & KEYS_CTRL) && key >= 'a' && key <= 'z' && action ? key & 0x1F : key;
    for (size_t i = 0; i < G_N_ELEMENTS(editor_sets); i++) {
        struct ui_command_set set = editor_sets[i];
        set.arg = NULL;
        const struct ui_command *match = ui_command_match(&set, shared, mods, 0);
        if (match && (action == ACT_UP || action == ACT_BACK || action == ACT_FORWARD) && chord != KEYS_ALT) continue;
        if (match && !!(match->projections & EDITOR_WINDOW) == window &&
            (match->id != EA_ICON_BORDER || !mods) && ui_command_invoke(&set, match->id)) return 1;
    }
    return 0;
}

/* Main window commands, then the focused part's commands and text input. */
static void global_or_view_key(int key, int mods)
{
    int act = key_meaning(key, mods);
    int bar_focused = bar_kind && bar.focus == FOCUS_BAR;
    if ((mods & (KEYS_ALT | KEYS_CTRL | KEYS_SHIFT)) == KEYS_ALT && !bar_focused) {
        const char *mnemonics = EDITOR_MNEMONICS;
        const char *m = key > 0 && key < 0x80 ? strchr(mnemonics, key) : NULL;
        if (m) { editor_menu((int)(m - mnemonics)); return; }
    }
    if (editor_shortcut(1, key, mods, act)) return;
    if (tree_focus && sidebar) { tree_key(key, mods); return; }
    struct tab *t = cur_tab();
    if (!t || (bar_focused && bar_key(key, mods))) return;
    if (editor_shortcut(0, key, mods, act)) return;
    if (act == ACT_CANCEL && bar_kind) close_bar(); /* Esc: the bar first */
    else if (!bar_focused) view_key(active, t, key, mods);
}

static void draw_menubar(void)
{
    screen_fill(0, 1, screen_cols(), 1, C_WINDOW);
    int x = 1;
    for (int i = 0; i < EDITOR_MENUS; i++) {
        const char *title = editor_menu_title(i);
        int w = ui_cells(title) + 2;
        put_text(x, 1, screen_cols(), title, C_WTEXT, C_WINDOW);
        ui_hit(x - 1, 1, w, 1, HIT_MENU + i);
        x += w;
    }
    if (sidebar && SIDE_W > 2 && screen_rows() > 2) {
        screen_text(SIDE_W - 2, 2, "x", C_WTEXT, C_WINDOW);
        ui_hit(SIDE_W - 2, 2, 1, 1, HIT_TREE_CLOSE);
    }
}

static void editor_menu(int menu)
{
    int x = 1;
    for (int i = 0; i < menu; i++) x += ui_cells(editor_menu_title(i)) + 2;
    edit_modal_result(ui_command_menu(editor_menu_set(menu), x, 2));
}
