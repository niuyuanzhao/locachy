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
static const struct { const char *title; int alt; } editor_titles[] = {
    [MENU_FILE] = { N_("File"), 'f' }, [MENU_EDIT] = { N_("Edit"), 'e' },
    [MENU_SELECTION] = { N_("Selection"), 'c' }, [MENU_GO] = { NULL, 'g' },
    [MENU_VIEW] = { NULL, 'v' }, [MENU_LSP] = { N_("LSP Client"), 'l' },
    [MENU_TOOLS] = { N_("Tools"), 't' }, [MENU_SESSIONS] = { N_("Sessions"), 'i' },
};

/* A state query leaves the flag alone; availability only gates menu use. */
static int editor_view_flag(int id, struct tab *t, unsigned *state)
{
    enum { NEEDS_SCROLLBAR = 1, REVEAL_CARET = 2, RESET_SCROLL = 4 };
    static const struct { int id; size_t offset; unsigned effects; } flags[] = {
        { EA_WRAP, offsetof(struct tab, wrap), REVEAL_CARET | RESET_SCROLL },
        { EA_NUMBERS, offsetof(struct tab, numbers), REVEAL_CARET },
        { EA_ICON_BORDER, offsetof(struct tab, icons), REVEAL_CARET },
        { EA_SCROLLBAR_MARKS, offsetof(struct tab, marks), NEEDS_SCROLLBAR },
        { EA_MINIMAP, offsetof(struct tab, minimap), NEEDS_SCROLLBAR | REVEAL_CARET },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(flags); i++) if (flags[i].id == id) {
        unsigned effects = flags[i].effects;
        int *value = t ? (int *)((char *)t + flags[i].offset) : NULL;
        if (state) {
            int enabled = t && (!(effects & NEEDS_SCROLLBAR) || t->scrollbar);
            *state = (enabled ? 0 : UI_CMD_DISABLED) | (value && *value ? UI_CMD_CHECKED : 0);
        } else if (value) {
            *value = !*value;
            if (effects & RESET_SCROLL) t->sub = t->left = 0;
            if (effects & REVEAL_CARET) show_cursor(active, t, 0);
        }
        return 1;
    }
    return 0;
}

/* These constraints describe menu availability; key handlers retain their own focus rules. */
static unsigned editor_command_state(int id, void *arg)
{
    if (!arg) return 0;
    struct tab *t = cur_tab();
    unsigned state;
    if (editor_view_flag(id, t, &state)) return state;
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
    case EA_NEW: case EA_OPEN: case EA_QUIT: case EA_FIND_FILES: case EA_FILE_RESULTS: case EA_QUICK_OPEN: case EA_SESSION_MANAGE:
        enabled = 1; break;
    }
    return (enabled ? 0 : UI_CMD_DISABLED) | (checked ? UI_CMD_CHECKED : 0);
}

static int editor_invoke(int id, void *arg) { return editor_dispatch(id, active, arg ? EDITOR_MENU : EDITOR_KEY); }

enum { EDITOR_WINDOW = 1 << 8, BOOKMARK_MENU_LIMIT = 24 };
static int menu_origin; /* a non-NULL set argument enables menu availability checks */
static struct ui_command_set bookmarks_menu;
static const struct ui_command_set editor_sets[FIRST_SHORTCUTS + 1];

static const struct ui_command sub_find_variants_rows[] = {
    { .id = EA_NEXT_MATCH, .name = N_("Find Next"), .shortcut = "F3", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_FIND_NEXT },
    { .id = EA_PREV_MATCH, .name = N_("Find Previous"), .shortcut = "Shift+F3", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_FIND_PREV },
    { .id = EA_FIND_SELECTED, .name = N_("Find Selected"), .shortcut = "Ctrl+H", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'h', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_FIND_SELECTED_BACK, .name = N_("Find Selected Backwards"), .shortcut = "Ctrl+Shift+H", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'h', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
};
static const struct ui_command sub_bookmarks_rows[] = {
    { .id = EA_SET_BOOKMARK, .name = N_("Toggle Bookmark"), .shortcut = "Ctrl+B", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'b', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_CLEAR_BOOKMARKS, .name = N_("Clear All Bookmarks"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_PREV_BOOKMARK, .name = N_("Previous Bookmark"), .shortcut = "Alt+PgUp", .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { K_PGUP, KEYS_ALT } }, .nchords = 1 },
    { .id = EA_NEXT_BOOKMARK, .name = N_("Next Bookmark"), .shortcut = "Alt+PgDown", .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { K_PGDN, KEYS_ALT } }, .nchords = 1 },
};
static const struct ui_command sub_split_view_rows[] = {
    { .id = EA_PREV_VIEW, .name = N_("Previous Split View"), .shortcut = "Shift+F8", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { K_F1 + 7, KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_NEXT_VIEW, .name = N_("Next Split View"), .shortcut = "F8", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { K_F1 + 7, 0 } }, .nchords = 1 },
    { .id = EA_SPLIT_V, .name = N_("Split Vertical"), .shortcut = "Ctrl+Shift+L", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { 'l', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_SPLIT_H, .name = N_("Split Horizontal"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_TOGGLE_SPLIT, .name = N_("Toggle Orientation"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_CLOSE_VIEW, .name = N_("Close Current View"), .shortcut = "Ctrl+Shift+R", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'r', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_CLOSE_OTHER_VIEWS, .name = N_("Close Inactive Views"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command sub_tool_views_rows[] = {
    { .id = EA_SIDEBARS, .name = N_("Show Sidebars"), .shortcut = "Ctrl+Alt+Shift+F", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { 'f', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_DOCUMENTS, .name = N_("Show Documents"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_PROJECTS, .name = N_("Show Projects"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command sub_word_wrap_rows[] = {
    { .id = EA_WRAP, .name = N_("Dynamic Word Wrap"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command sub_borders_rows[] = {
    { .id = EA_ICON_BORDER, .name = N_("Show Icon Border"), .shortcut = "F6", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { K_F1 + 5, 0 } }, .nchords = 1 },
    { .id = EA_NUMBERS, .name = N_("Show Line Numbers"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_SCROLLBAR_MARKS, .name = N_("Show Scrollbar Marks"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_MINIMAP, .name = N_("Show Scrollbar Mini-Map"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command sub_code_folding_rows[] = {
    { .id = EA_FOLD_CURRENT, .name = N_("Fold Current Node"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_UNFOLD_CURRENT, .name = N_("Unfold Current Node"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_FOLD_TOP, .name = N_("Fold Toplevel Nodes"), .shortcut = "Ctrl+Shift+[", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { '{', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_UNFOLD_TOP, .name = N_("Unfold Toplevel Nodes"), .shortcut = "Ctrl+Shift+]", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { '}', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_FOLD_ALL, .name = N_("Fold All Recursively"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_UNFOLD_ALL, .name = N_("Unfold All Recursively"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command menu_file_rows[] = {
    { .id = EA_NEW, .name = N_("New"), .shortcut = "Ctrl+N", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_NEW },
    { .id = EA_OPEN, .name = N_("Open..."), .shortcut = "Ctrl+O", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_OPEN },
    { .id = EA_SAVE, .name = N_("Save"), .shortcut = "Ctrl+S", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_SAVE },
    { .id = EA_SAVE_AS, .name = N_("Save As..."), .shortcut = "Ctrl+Shift+S", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_SAVE_AS },
    { .id = EA_SAVE_ALL, .name = N_("Save All"), .shortcut = "Ctrl+L", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { 'l', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_RELOAD, .name = N_("Reload"), .shortcut = "F5", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_RELOAD },
    { .id = EA_CLOSE, .name = N_("Close"), .shortcut = "Ctrl+W", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_CLOSE_TAB },
    { .id = EA_CLOSE_ALL, .name = N_("Close All"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_QUIT, .name = N_("Quit"), .shortcut = "Ctrl+Q", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command menu_edit_rows[] = {
    { .id = EA_UNDO, .name = N_("Undo"), .shortcut = "Ctrl+Z", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_UNDO },
    { .id = EA_REDO, .name = N_("Redo"), .shortcut = "Ctrl+Shift+Z", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_REDO },
    { .id = EA_CUT, .name = N_("Cut"), .shortcut = "Ctrl+X", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_CUT },
    { .id = EA_COPY, .name = N_("Copy"), .shortcut = "Ctrl+C", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_COPY },
    { .id = EA_PASTE, .name = N_("Paste"), .shortcut = "Ctrl+V", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_PASTE },
    { .id = EA_PASTE_SELECTION, .name = N_("Paste Selection"), .shortcut = "Ctrl+Shift+Ins", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_OVERWRITE, .name = N_("Overwrite Mode"), .shortcut = "Ins", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_READONLY, .name = N_("Read Only Mode"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_FIND, .name = N_("Find..."), .shortcut = "Ctrl+F", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_FIND },
    { .id = EA_SUBMENU + SUB_FIND_VARIANTS, .name = N_("Find Variants"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_FIND_VARIANTS] },
    { .id = EA_REPLACE, .name = N_("Replace..."), .shortcut = "Ctrl+R", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'r', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_FIND_FILES, .name = N_("Find in Files..."), .shortcut = "Ctrl+Shift+F", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_FIND_IN_FILES },
    { .id = EA_FILE_RESULTS, .name = N_("Find in Files Results..."), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command menu_selection_rows[] = {
    { .id = EA_SELECT_ALL, .name = N_("Select All"), .shortcut = "Ctrl+A", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_SELECT_ALL },
    { .id = EA_DESELECT, .name = N_("Deselect"), .shortcut = "Ctrl+Shift+A", .state = editor_command_state, .projections = UI_CMD_MENU, .action = ACT_DESELECT },
    { .id = EA_BLOCK, .name = N_("Block Selection Mode"), .shortcut = "Ctrl+Shift+B", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'b', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_TOGGLE_COMMENT, .name = N_("Toggle Comment"), .shortcut = "Ctrl+/", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { '/', KEYS_CTRL }, { '/', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 2 },
    { .id = EA_COMMENT, .name = N_("Comment"), .shortcut = "Ctrl+D", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'd', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_UNCOMMENT, .name = N_("Uncomment"), .shortcut = "Ctrl+Shift+D", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'd', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_ADD_ABOVE, .name = N_("Add Caret above Cursor"), .shortcut = "Ctrl+Alt+Up", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { K_UP, KEYS_CTRL | KEYS_ALT } }, .nchords = 1 },
    { .id = EA_ADD_BELOW, .name = N_("Add Caret below Cursor"), .shortcut = "Ctrl+Alt+Down", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { K_DOWN, KEYS_CTRL | KEYS_ALT } }, .nchords = 1 },
    { .id = EA_LINE_CARETS, .name = N_("Add Cursors to Line Ends"), .shortcut = "Shift+Alt+I", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'i', KEYS_ALT | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_NEXT_OCCURRENCE, .name = N_("Find and Select Next Occurrence"), .shortcut = "Alt+J", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'j', KEYS_ALT } }, .nchords = 1 },
    { .id = EA_ALL_OCCURRENCES, .name = N_("Find and Select All Occurrences"), .shortcut = "Ctrl+Alt+Shift+J", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'j', KEYS_ALT | KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_SKIP_OCCURRENCE, .name = N_("Mark Currently Selected Occurrence as Skipped"), .shortcut = "Alt+K", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'k', KEYS_ALT } }, .nchords = 1 },
    { .id = EA_REMOVE_EMPTY, .name = N_("Remove Cursors from Empty Lines"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_CLEAR_CARETS, .name = N_("Remove Additional Cursors"), .shortcut = "Esc", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command menu_go_rows[] = {
    { .id = EA_QUICK_OPEN, .name = N_("Quick Open"), .shortcut = "Ctrl+Alt+O", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { 'o', KEYS_CTRL | KEYS_ALT } }, .nchords = 1 },
    { .id = EA_LAST_USED, .name = N_("Last Used Views"), .shortcut = "Ctrl+Tab", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_LAST_USED_REVERSE, .name = N_("Last Used Views (Reverse)"), .shortcut = "Ctrl+Shift+Tab", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_GOTO, .name = N_("Go to Line..."), .shortcut = "Ctrl+G", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'g', KEYS_CTRL }, { 'g', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 2 },
    { .id = EA_PREV_DOCUMENT, .name = N_("Previous Document"), .shortcut = "Alt+Up", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_UP },
    { .id = EA_NEXT_DOCUMENT, .name = N_("Next Document"), .shortcut = "Alt+Down", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { K_DOWN, KEYS_ALT } }, .nchords = 1 },
    { .id = EA_NEXT_TAB, .name = N_("Next Tab"), .shortcut = "Alt+Right", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_FORWARD },
    { .id = EA_PREV_TAB, .name = N_("Previous Tab"), .shortcut = "Alt+Left", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_BACK },
    { .id = EA_PREV_MODIFIED, .name = N_("Go to Previous Modified Line"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_NEXT_MODIFIED, .name = N_("Go to Next Modified Line"), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_MATCH_BRACKET, .name = N_("Go to Matching Bracket"), .shortcut = "Ctrl+6", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { K_CTRL_0 + 6, KEYS_CTRL }, { K_CTRL_0 + 6, KEYS_CTRL | KEYS_SHIFT } }, .nchords = 2 },
    { .id = EA_SELECT_BRACKET, .name = N_("Select to Matching Bracket"), .shortcut = "Ctrl+Shift+6", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 0x1E, KEYS_CTRL }, { 0x1E, KEYS_CTRL | KEYS_SHIFT } }, .nchords = 2 },
    { .id = EA_SUBMENU + SUB_BOOKMARKS, .name = N_("Bookmarks"), .projections = UI_CMD_MENU, .submenu = &bookmarks_menu },
};
static const struct ui_command menu_view_rows[] = {
    { .id = EA_SUBMENU + SUB_SPLIT_VIEW, .name = N_("Split View"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_SPLIT_VIEW] },
    { .id = EA_SUBMENU + SUB_TOOL_VIEWS, .name = N_("Tool Views"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_TOOL_VIEWS] },
    { .id = EA_FONT_UP, .name = N_("Enlarge Font"), .shortcut = "Ctrl++", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_ZOOM_IN },
    { .id = EA_FONT_DOWN, .name = N_("Shrink Font"), .shortcut = "Ctrl+-", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_ZOOM_OUT },
    { .id = EA_FONT_RESET, .name = N_("Reset Font Size"), .shortcut = "Ctrl+0", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW, .action = ACT_ZOOM_RESET },
    { .id = EA_SUBMENU + SUB_WORD_WRAP, .name = N_("Word Wrap"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_WORD_WRAP] },
    { .id = EA_SUBMENU + SUB_BORDERS, .name = N_("Borders"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_BORDERS] },
    { .id = EA_SUBMENU + SUB_CODE_FOLDING, .name = N_("Code Folding"), .projections = UI_CMD_MENU, .submenu = &editor_sets[SUB_CODE_FOLDING] },
};
static const struct ui_command menu_lsp_rows[] = {
    { .id = EA_LANGUAGE, .name = N_("Language Server..."), .shortcut = "Ctrl+Alt+K", .state = editor_command_state, .projections = UI_CMD_MENU | EDITOR_WINDOW,
      .chords = (const struct ui_chord[]){ { 'k', KEYS_CTRL | KEYS_ALT }, { 'k', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }, { 'K', KEYS_CTRL | KEYS_ALT }, { 'K', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT } }, .nchords = 4 },
};
static const struct ui_command menu_tools_rows[] = {
    { .id = EA_REOPEN_ENCODING, .name = N_("Reopen with Encoding..."), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
    { .id = EA_INDENT, .name = N_("Indent"), .shortcut = "Ctrl+I", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'i', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_UNINDENT, .name = N_("Unindent"), .shortcut = "Ctrl+Shift+I", .state = editor_command_state, .projections = UI_CMD_MENU, .chords = (const struct ui_chord[]){ { 'i', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 1 },
};
static const struct ui_command menu_sessions_rows[] = {
    { .id = EA_SESSION_MANAGE, .name = N_("Manage Sessions..."), .shortcut = "", .state = editor_command_state, .projections = UI_CMD_MENU },
};
static const struct ui_command editor_keys_rows[] = {
    { .id = EA_LSP_METHOD + ED_LSP_COMPLETION, .name = N_("Code Completion"), .shortcut = "Ctrl+Alt+Space", .projections = EDITOR_WINDOW,
      .chords = (const struct ui_chord[]){ { ' ', KEYS_CTRL | KEYS_ALT }, { ' ', KEYS_CTRL | KEYS_ALT | KEYS_SHIFT } }, .nchords = 2 },
    { .id = EA_LSP_METHOD + ED_LSP_DEFINITION, .name = N_("Go to Definition"), .shortcut = "F12", .projections = EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { K_F1 + 11, 0 } }, .nchords = 1 },
    { .id = EA_LSP_METHOD + ED_LSP_DECLARATION, .name = N_("Go to Declaration"), .shortcut = "Shift+F12", .projections = EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { K_F1 + 11, KEYS_SHIFT } }, .nchords = 1 },
    { .id = EA_LSP_METHOD + ED_LSP_RENAME, .name = N_("Rename Symbol"), .shortcut = "Ctrl+F2", .projections = EDITOR_WINDOW,
      .chords = (const struct ui_chord[]){ { K_F1 + 1, KEYS_CTRL }, { K_F1 + 1, KEYS_CTRL | KEYS_ALT }, { K_F1 + 1, KEYS_CTRL | KEYS_SHIFT }, { K_F1 + 1, KEYS_CTRL | KEYS_ALT | KEYS_SHIFT } }, .nchords = 4 },
    { .id = EA_LSP_METHOD + ED_LSP_CODE_ACTION, .name = N_("Code Actions"), .shortcut = "Ctrl+.", .projections = EDITOR_WINDOW, .chords = (const struct ui_chord[]){ { '.', KEYS_CTRL } }, .nchords = 1 },
    { .id = EA_DELETE_LINES, .name = N_("Delete the Line"), .shortcut = "Ctrl+K", .chords = (const struct ui_chord[]){ { 'k', KEYS_CTRL }, { 'k', KEYS_CTRL | KEYS_SHIFT } }, .nchords = 2 },
    { .id = EA_CONTEXT_MENU, .name = N_("The Edit menu"), .shortcut = "Shift+F10", .projections = EDITOR_WINDOW, .action = ACT_CONTEXT_MENU },
};

static const struct ui_command_set editor_sets[] = {
    [MENU_FILE] = { menu_file_rows, G_N_ELEMENTS(menu_file_rows), editor_invoke, &menu_origin }, [MENU_EDIT] = { menu_edit_rows, G_N_ELEMENTS(menu_edit_rows), editor_invoke, &menu_origin },
    [MENU_SELECTION] = { menu_selection_rows, G_N_ELEMENTS(menu_selection_rows), editor_invoke, &menu_origin }, [MENU_GO] = { menu_go_rows, G_N_ELEMENTS(menu_go_rows), editor_invoke, &menu_origin },
    [MENU_VIEW] = { menu_view_rows, G_N_ELEMENTS(menu_view_rows), editor_invoke, &menu_origin }, [MENU_LSP] = { menu_lsp_rows, G_N_ELEMENTS(menu_lsp_rows), editor_invoke, &menu_origin },
    [MENU_TOOLS] = { menu_tools_rows, G_N_ELEMENTS(menu_tools_rows), editor_invoke, &menu_origin }, [MENU_SESSIONS] = { menu_sessions_rows, G_N_ELEMENTS(menu_sessions_rows), editor_invoke, &menu_origin },
    [SUB_FIND_VARIANTS] = { sub_find_variants_rows, G_N_ELEMENTS(sub_find_variants_rows), editor_invoke, &menu_origin }, [SUB_BOOKMARKS] = { sub_bookmarks_rows, G_N_ELEMENTS(sub_bookmarks_rows), editor_invoke, &menu_origin },
    [SUB_SPLIT_VIEW] = { sub_split_view_rows, G_N_ELEMENTS(sub_split_view_rows), editor_invoke, &menu_origin }, [SUB_TOOL_VIEWS] = { sub_tool_views_rows, G_N_ELEMENTS(sub_tool_views_rows), editor_invoke, &menu_origin },
    [SUB_WORD_WRAP] = { sub_word_wrap_rows, G_N_ELEMENTS(sub_word_wrap_rows), editor_invoke, &menu_origin }, [SUB_BORDERS] = { sub_borders_rows, G_N_ELEMENTS(sub_borders_rows), editor_invoke, &menu_origin },
    [SUB_CODE_FOLDING] = { sub_code_folding_rows, G_N_ELEMENTS(sub_code_folding_rows), editor_invoke, &menu_origin }, [FIRST_SHORTCUTS] = { editor_keys_rows, G_N_ELEMENTS(editor_keys_rows), editor_invoke, &menu_origin },
};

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
            size_t start = line_start(t->doc, line_of(t->doc, t->cursor)), idx;
            int found = anchors_get(a, start, &idx) != 0;
            size_t next = idx + found;
            const size_t neighbours[] = { idx ? a->at[idx - 1] : SIZE_MAX, next < a->n ? a->at[next] : SIZE_MAX };
            size_t count = 2 + (a->n < BOOKMARK_MENU_LIMIT ? a->n : BOOKMARK_MENU_LIMIT);
            for (size_t k = 0; k < count; k++) {
                size_t pos = k < 2 ? neighbours[k] : a->at[k - 2];
                if (pos == SIZE_MAX) continue;
                size_t line = line_of(t->doc, pos), at = line_start(t->doc, line);
                size_t len = MIN(line_end(t->doc, line) - at, (size_t)(k < 2 ? 24 : 40));
                char text[48], *raw = buffer_dup(&t->doc->buf, at, len);
                base_copy_z(text, sizeof text, raw ? raw : "");
                free(raw);
                for (char *p = text; *p; p++) if (*p == '\t') *p = ' ';
                if (k < 2) {
                    /* TRANSLATORS: %ld is the bookmark's line number, %s is the start of that line's text. */
                    snprintf(bookmark_labels[k], sizeof bookmark_labels[k], k ? _("Next: %ld - \"%s\"") : _("Previous: %ld - \"%s\""),
                             (long)line + 1, text);
                    rows[n] = sub_bookmarks_rows[k + 2];
                    rows[n++].label = bookmark_command_label;
                } else {
                    snprintf(bookmark_labels[k], sizeof bookmark_labels[k], "%zu - \"%s\"", line + 1, text);
                    rows[n++] = (struct ui_command){ .id = EA_BOOKMARK + (int)(k - 2), .label = bookmark_command_label,
                                                     .shortcut = "", .projections = UI_CMD_MENU };
                }
            }
        }
        bookmarks_menu = (struct ui_command_set){ rows, n, editor_invoke, &menu_origin };
    }
    return menu == SUB_BOOKMARKS ? &bookmarks_menu : &editor_sets[menu];
}

/* Shortcuts can reveal the text caret; menu choices keep their input focus. */
static int editor_dispatch(enum editor_action action, int space, enum editor_origin origin)
{
    struct tab *t = tab_of(space);
    if (editor_view_flag(action, t, NULL)) return 1;
    switch (action) {
    case EA_NEW: new_document(); break;
    case EA_OPEN: {
        char dir[PATH_MAX], path[PATH_MAX];
        picker_start_dir(t ? t->doc : NULL, dir, sizeof dir);
        /* TRANSLATORS: (Enter) is the key to choose a file in the file picker; keep it. */
        if (!files_pick(dir, NULL, "", _("Open File: choose a file (Enter)."), path, sizeof path)) break;
        struct stat st;
        if (file_as_user(1) < 0) { say("edit: cannot check %s: %s", path, strerror(errno)); break; }
        int big = stat(path, &st) == 0 && st.st_size > 10L * 1024 * 1024;
        file_as_user(0);
        if (big) {
            const char *const go[] = { _("C&ontinue"), _("Stop") };
            char text[PATH_MAX + 300];
            snprintf(text, sizeof text,
                     _("You are attempting to open one or more large files:\n  %s (%lldMB)\nDo you want to proceed?\n"
                       "Beware that edit may stop responding for some time when opening large files."),
                     strrchr(path, '/') + 1, (long long)(st.st_size / 1024 / 1024));
            if (ask(_("Opening Large File"), text, go, 2, 0, 1) != 0) break;
        }
        open_file(path);
        break;
    }
    case EA_SAVE: if (t) save(t->doc); break;
    case EA_SAVE_AS: if (t) save_as(t->doc); break;
    case EA_SAVE_ALL: for (int i = 0; i < ndocs; i++) if (doc_modified(docs[i])) save(docs[i]); break;
    case EA_RELOAD: if (t && t->doc->path[0] && (!doc_modified(t->doc) || query_close(t->doc))) reload(t->doc); break;
    case EA_CLOSE: if (t) close_tab(space, spaces[space].cur); break;
    case EA_CLOSE_ALL:
        if (query_close(NULL)) {
            for (int s = 0; s < nspaces; s++) while (spaces[s].ntabs) drop_tab(s, 0);
            while (ndocs) free_doc(docs[0]);
        }
        break;
    case EA_QUIT: quit_requested = 1; handle_quit_request(); break;
    case EA_UNDO: case EA_REDO: if (t) undo_redo(space, t, action == EA_REDO); break;
    case EA_CUT: if (t) { copy_selection(t, 1, 0); if (origin != EDITOR_MENU) show_cursor(space, t, 0); } break;
    case EA_COPY: if (t) copy_selection(t, 0, 0); break;
    case EA_PASTE: case EA_PASTE_SELECTION: if (t) paste(space, t, action == EA_PASTE_SELECTION); break;
    case EA_OVERWRITE: if (t) t->doc->overwrite = !t->doc->overwrite; break;
    case EA_SELECT_ALL: if (t) { mc_clear(t); t->anchor = 0; t->cursor = doc_len(t->doc); copy_selection(t, 0, 1); } break;
    case EA_DESELECT: if (t) mc_deselect(t); break;
    case EA_SPLIT_V: case EA_SPLIT_H: split_direction(action == EA_SPLIT_V); break;
    case EA_TOGGLE_SPLIT: edit_layout_toggle(&view_layout, active); break;
    case EA_CLOSE_VIEW: drop_space(active); break;
    case EA_CLOSE_OTHER_VIEWS: while (nspaces > 1) drop_space(active == 0 ? nspaces - 1 : 0); break;
    case EA_NEXT_VIEW: case EA_PREV_VIEW:
        if (nspaces > 1) {
            active = (space + (action == EA_NEXT_VIEW ? 1 : nspaces - 1)) % nspaces;
            if (origin != EDITOR_MENU) editor_focus_set(FOCUS_VIEW);
            follow_project();
        }
        break;
    case EA_SIDEBARS: toggle_sidebar(); break;
    case EA_DOCUMENTS: case EA_PROJECTS: {
        int view = action == EA_DOCUMENTS ? SIDE_DOCUMENTS : SIDE_PROJECTS;
        if (sidebar && side_view == view) toggle_sidebar();
        else { side_view = view; sidebar = 0; toggle_sidebar(); }
        break;
    }
    case EA_FIND: case EA_REPLACE: if (t) open_search(action == EA_REPLACE); break;
    case EA_NEXT_MATCH: case EA_PREV_MATCH:
        if (t) { if (!bar.find.text[0]) open_search(0); else find_or_replace(active, action == EA_PREV_MATCH, NULL); }
        break;
    case EA_FIND_SELECTED: case EA_FIND_SELECTED_BACK:
        if (t) {
            struct doc *d = t->doc;
            if (!has_sel(t)) { word_at(d, t->cursor, &t->anchor, &t->cursor); break; }
            size_t a, b;
            sel_range(t, &a, &b);
            char *text = buffer_dup(&d->buf, a, b - a);
            if (!text) break;
            struct search one = { 0 };
            if (search_compile(&one, text, SEARCH_PLAIN, 1) == 0) {
                int back = action == EA_FIND_SELECTED_BACK;
                size_t len = doc_len(d);
                search_select(active, t, &one, back, back ? (a ? a : SIZE_MAX) : b, 0, len, back ? a : len, WRAP_SILENT, 0);
            }
            search_free(&one);
            free(text);
        }
        break;
    case EA_GOTO: if (t) open_goto(); break;
    case EA_COMMENT: case EA_UNCOMMENT: case EA_TOGGLE_COMMENT:
        if (t) mc_apply(t, &(struct mc_request){ .operation = MC_COMMENT, .s = space,
            .arg = action == EA_COMMENT ? COMMENT : action == EA_UNCOMMENT ? UNCOMMENT : TOGGLE_COMMENT });
        break;
    case EA_INDENT: case EA_UNINDENT:
        if (t) { mc_apply(t, &(struct mc_request){ .operation = MC_INDENT, .s = space, .arg = action == EA_INDENT ? 1 : -1 }); if (origin != EDITOR_MENU) show_cursor(space, t, 0); }
        break;
    case EA_DELETE_LINES: if (t) mc_apply(t, &(struct mc_request){ .operation = MC_LINES, .s = space }); break;
    case EA_MATCH_BRACKET: case EA_SELECT_BRACKET: if (t) mc_apply(t, &(struct mc_request){ .operation = MC_BRACKET, .s = active, .arg = action == EA_SELECT_BRACKET }); break;
    case EA_READONLY: if (t) toggle_readonly(t->doc); break;
    case EA_REOPEN_ENCODING: if (t) reopen_encoding(t->doc); break;
    case EA_FONT_UP: case EA_FONT_DOWN: case EA_FONT_RESET:
        if (t) {
            if (action == EA_FONT_RESET) t->font_px = 0;
            else {
                int cw, ch, top, delta = action == EA_FONT_UP ? 2 : -2;
                screen_cells(&cw, &ch, &top);
                int size = base_clamp((t->font_px ? t->font_px : ch - 2) + delta, CONTENT_FONT_MIN_PX, CONTENT_FONT_MAX_PX);
                if (!editor_font) editor_font = content_font_new(NULL, size);
                if (!editor_font || content_font_set_size_px(editor_font, size) < 0) {
                    post(t->doc, NOTE_ERROR, 0, 4, "%s", _("The content font could not be loaded."));
                    break;
                }
                t->font_px = size;
            }
            t->sub = 0;
            show_cursor(active, t, 0);
        }
        break;
    case EA_LANGUAGE: if (origin != EDITOR_MENU && !t) return 0; language_menu(); break;
    case EA_SESSION_MANAGE: session_menu(); break;
    case EA_ADD_ABOVE: case EA_ADD_BELOW: if (t) mc_add_vertical(space, t, action == EA_ADD_ABOVE ? -1 : 1); break;
    case EA_LINE_CARETS:
        if (t) {
            struct edit_multicursor *m = mc_state(t);
            if (!m) break;
            int selection = m->rectangle;
            for (size_t i = 0; !selection && i < m->n; i++) selection = m->carets[i].cursor != m->carets[i].anchor;
            if (!selection) break;
            size_t primary_line = line_of(t->doc, t->cursor), n = m->n;
            struct mc_caret *original = malloc(n * sizeof *original);
            if (!original) break;
            memcpy(original, m->carets, n * sizeof *original);
            m->n = 0; m->rectangle = 0;
            for (size_t i = 0; i < n; i++) {
                size_t a = MIN(original[i].cursor, original[i].anchor), b = MAX(original[i].cursor, original[i].anchor);
                for (size_t line = line_of(t->doc, a), last = line_of(t->doc, b); line <= last; line++) {
                    size_t at = line_end(t->doc, line);
                    if (mc_append_caret(m, (struct mc_caret){ at, at, -1, -1, -1 }, 0) == SIZE_MAX) break;
                }
            }
            free(original);
            if (!m->n) { m->n = 1; m->carets[0] = (struct mc_caret){ t->cursor, t->anchor, t->goal, -1, -1 }; }
            for (size_t i = 0; i < m->n; i++) if (line_of(t->doc, m->carets[i].cursor) == primary_line) { mc_promote(t, m, i); break; }
            mc_promote(t, m, 0);
            mc_normalize(t);
            doc_safe_point(t->doc); show_cursor(space, t, 0);
        }
        break;
    case EA_NEXT_OCCURRENCE: case EA_ALL_OCCURRENCES: if (t) mc_occurrence(space, t, action == EA_ALL_OCCURRENCES); break;
    case EA_SKIP_OCCURRENCE: {
        struct edit_multicursor *m = t ? mc_state(t) : NULL;
        if (m) m->skip = 1;
        break;
    }
    case EA_BLOCK: {
        struct edit_multicursor *m = t ? mc_state(t) : NULL;
        if (!m) break;
        if ((m->block = !m->block)) {
            m->aline = line_of(t->doc, t->anchor); m->cline = line_of(t->doc, t->cursor);
            m->acol = line_cells(t->doc, t->anchor); m->ccol = line_cells(t->doc, t->cursor);
            mc_rectangle(t);
        } else mc_clear(t);
        doc_safe_point(t->doc);
        break;
    }
    case EA_REMOVE_EMPTY: if (t) mc_remove_empty(t); break;
    case EA_CLEAR_CARETS: if (t) mc_clear(t); break;
    case EA_FOLD_CURRENT: case EA_UNFOLD_CURRENT: if (t) fold_action(t, FOLD_CARET, 0, action == EA_FOLD_CURRENT, 0); break;
    case EA_FOLD_TOP: case EA_UNFOLD_TOP: case EA_FOLD_ALL: case EA_UNFOLD_ALL:
        if (t) fold_action(t, FOLD_TOP, 0, action == EA_FOLD_TOP || action == EA_FOLD_ALL, action == EA_FOLD_ALL || action == EA_UNFOLD_ALL);
        break;
    case EA_FIND_FILES: filesearch_menu(); break;
    case EA_FILE_RESULTS: filesearch_results_ui(); break;
    case EA_QUICK_OPEN: quick_open(); break;
    case EA_LAST_USED: case EA_LAST_USED_REVERSE:
        if (editor_focus != FOCUS_SWITCHER) {
            switcher_walk(action == EA_LAST_USED_REVERSE);
            if (editor_focus == FOCUS_SWITCHER) doc_switcher.held = origin == EDITOR_HELD_CTRL;
        }
        break;
    case EA_PREV_DOCUMENT: case EA_NEXT_DOCUMENT: {
        docs_build(1, NULL);
        int count = 0, at = -1;
        struct doc *order[DOCS_MAX_ROWS], *a = cur_tab() ? cur_tab()->doc : NULL;
        for (int i = 0; i < ndocs_rows; i++) if (docs_rows[i].doc) {
            if (docs_rows[i].doc == a) at = count;
            order[count++] = docs_rows[i].doc;
        }
        if (count) docs_activate(order[at < 0 ? 0 : (at + (action == EA_PREV_DOCUMENT ? -1 : 1) + count) % count]);
        break;
    }
    case EA_NEXT_TAB: case EA_PREV_TAB: {
        struct space *sp = &spaces[active];
        if (sp->ntabs > 0) {
            show_tab(active, ((sp->cur < 0 ? 0 : sp->cur) + (action == EA_NEXT_TAB ? 1 : -1) + sp->ntabs) % sp->ntabs);
            follow_project();
        }
        break;
    }
    case EA_SET_BOOKMARK:
        if (t) {
            size_t line = line_of(t->doc, t->cursor);
            bookmark_set(t->doc, line, !bookmarked(t->doc, line));
        }
        break;
    case EA_CLEAR_BOOKMARKS:
        if (t) {
            struct docui *u = ui_of(t->doc);
            if (u->bookmarks.n) { u->bookmarks.n = 0; u->bm_gen++; }
        }
        break;
    case EA_PREV_BOOKMARK: case EA_NEXT_BOOKMARK: case EA_PREV_MODIFIED: case EA_NEXT_MODIFIED:
        if (t) {
            struct doc *d = t->doc;
            struct docui *u = ui_of(d);
            int bookmark = action == EA_PREV_BOOKMARK || action == EA_NEXT_BOOKMARK;
            int dir = action == EA_PREV_BOOKMARK || action == EA_PREV_MODIFIED ? -1 : 1;
            if (!bookmark) lines_sync(d, 0);
            struct anchors *a = bookmark ? &u->bookmarks : &u->lines;
            unsigned char flags = bookmark ? 1 : LINE_MODIFIED | LINE_SAVED;
            size_t cur = line_start(d, line_of(d, t->cursor)), i;
            int found = anchors_get(a, cur, &i) != 0;
            if (dir > 0) i += found;
            for (size_t tried = 0; tried < a->n; tried++) {
                if (dir < 0) { if (!i && !bookmark) break; i = i ? i - 1 : a->n - 1; }
                else if (i == a->n) { if (!bookmark) break; i = 0; }
                if (a->flag[i] & flags) { move_to(active, t, a->at[i], 0, 0); break; }
                if (dir > 0) i++;
            }
        }
        break;
    case EA_CONTEXT_MENU: editor_menu(MENU_EDIT); break;
    default:
        if (action >= EA_TAB_NUMBER && action < EA_TAB_NUMBER + 10) {
            int i = action - EA_TAB_NUMBER;
            if (i < spaces[space].ntabs) { show_tab(space, i); follow_project(); }
        } else if (action >= EA_LSP_METHOD && action <= EA_LSP_METHOD + ED_LSP_SWITCH_SOURCE_HEADER) {
            if (!t) return 0;
            language_request_action(action - EA_LSP_METHOD);
        } else if (t && action >= EA_BOOKMARK && (size_t)(action - EA_BOOKMARK) < ui_of(t->doc)->bookmarks.n) {
            move_to(space, t, ui_of(t->doc)->bookmarks.at[action - EA_BOOKMARK], 0, 0);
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

/* menu < 0: draw the menu bar; menu >= 0: open that menu dropdown. */
static void editor_menu(int menu)
{
    if (menu < 0) screen_fill(0, 1, screen_cols(), 1, C_WINDOW);
    for (int i = 0, x = 1; i < EDITOR_MENUS; i++) {
        if (menu == i) { edit_modal_result(ui_command_menu(editor_menu_set(i), x, 2)); return; }
        const char *title = i == MENU_GO ? C_("menu", "Go") : i == MENU_VIEW ? C_("menu", "View") : _(editor_titles[i].title);
        int w = ui_cells(title) + 2;
        if (menu < 0) {
            ui_put_fit(x, 1, title, screen_cols() - x, 0, C_WTEXT, C_WINDOW);
            ui_hit(x - 1, 1, w, 1, HIT_MENU + i);
        }
        x += w;
    }
    if (menu < 0 && sidebar && SIDE_W > 2 && screen_rows() > 2) {
        screen_text(SIDE_W - 2, 2, "x", C_WTEXT, C_WINDOW);
        ui_hit(SIDE_W - 2, 2, 1, 1, HIT_TREE_CLOSE);
    }
}
