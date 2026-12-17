/* Text a program shows, selected with the pointer as in term and copied
 * (textsel.c): what it draws with textsel_put is kept cell by cell, from
 * textsel_frame at the start of each picture. A drag selects from where it
 * was pressed to where it is, a double click a word, a triple click a line;
 * the program offers what was selected as the primary selection when it is
 * made (TEXTSEL_MADE), and to the clipboard with Ctrl+C. */
#ifndef LOCACHY_TEXTSEL_H
#define LOCACHY_TEXTSEL_H

#include <stddef.h>
#include <stdint.h>

#include "base.h"

enum { TEXTSEL_NONE, TEXTSEL_ON, TEXTSEL_MADE };

void textsel_frame(void); /* a new picture: nothing shown yet */
/* screen_text, and the text kept where it is shown. */
void textsel_put(int col, int row, const char *s, uint32_t fg, uint32_t bg);
/* ui_put_fit on the screen (cut to width cells with an ellipsis), with the
 * whole of s kept: selecting the line copies all of it, as before the cut. */
void textsel_put_fit(int col, int row, const char *s, int width, int pad, uint32_t fg, uint32_t bg);
/* Wrap a shell command across rows at space boundaries with " \" continuations
 * so every argument stays visible and selectable within cols cells. Line 1
 * starts at col and continuation lines at cont_col. When bottom < 0, dry-run
 * only and return the row count needed; otherwise draw while row < bottom and
 * return the next row. */
int textsel_put_command(int col, int cont_col, int row, int bottom, int cols,
                        const char *command, uint32_t fg, uint32_t bg);
/* The selected cells drawn again in fg on bg (after the picture). */
void textsel_draw(uint32_t fg, uint32_t bg);
/* A pointer event: TEXTSEL_NONE when it is not about a selection (a press
 * starts one only where may_start), TEXTSEL_ON when it is, TEXTSEL_MADE when
 * it made one (a release after a drag, a double or triple click). */
int textsel_pointer(const struct pointer_event *e, int may_start);
/* Like textsel_pointer, also publish a completed selection to PRIMARY.
 * notice receives the clipboard.h status and a message valid during the call. */
int textsel_pointer_copy(const struct pointer_event *, int may_start,
                         void (*notice)(int status, const char *msg, void *), void *);
/* The selected text, rows without their trailing blanks, joined by newlines
 * (malloc'd), or NULL with nothing selected. */
char *textsel_get(void);
int textsel_active(void);
void textsel_clear(void);
/* text to the primary selection (primary) or the clipboard (clipboard.h);
 * what to tell into msg: why not when it failed (1); what did and did not
 * get it when it was copied in part, over a terminal (2: copied, shown as a
 * notice, not an error); what was copied to the clipboard, "" for the
 * primary selection (0). */
int textsel_copy(int primary, const char *text, char *msg, size_t size);

struct ui_notice;
/* Callback for textsel_pointer_copy; PRIMARY success has an empty message. */
void textsel_copy_notice(int status, const char *msg, void *arg);
/* Copies and updates the notice; returns 1 only for full success. */
int textsel_copy_to_notice(int primary, const char *text, struct ui_notice *n);

#endif
