#ifndef BASE_IME_MENU_H
#define BASE_IME_MENU_H

/* What is being composed, from Rime's context: the preedit, the candidates of
 * the menu's page (default.custom.yaml's menu/page_size of them, at most
 * IME_MENU_MAX), the page's number and whether it is the last, and the
 * candidate highlighted (English mode: the completion Tab moved to, -1 none). */
#define IME_MENU_MAX 32
struct ime_menu {
    char preedit[96];
    char cand[IME_MENU_MAX][48];
    int n, page, page_size, last_page, highlighted;
};

#endif /* BASE_IME_MENU_H */
