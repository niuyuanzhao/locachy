/* edit's documents (edit-doc.c): the text, its file and format, its syntax
 * highlighting, and undo and redo as KTextEditor's undo manager groups them.
 * Positions are byte offsets of the text. */
#ifndef LOCACHY_EDIT_DOC_H
#define LOCACHY_EDIT_DOC_H

#include <limits.h>
#include <stddef.h>
#include <sys/stat.h>

#include "edit-buffer.h"
#include "edit-file.h"
#include "edit-syntax.h"

enum { UNDO_INSERT, UNDO_REMOVE, UNDO_MANY };

struct undo_item {
    int type;
    size_t at, len;           /* UNDO_INSERT, UNDO_REMOVE: len bytes of text at at */
    char *text;
    struct replacement *r;    /* UNDO_MANY: what was replaced, in the text after it, */
    size_t n;                 /* with the text replaced in each r[i].text */
};

struct undo_group {
    struct undo_item *items;
    size_t n, cursor_before, anchor_before, cursor_after, anchor_after;
    int size, safe;           /* safe: a safe point, nothing more merges into it */
};

struct doc {
    struct buffer buf;
    char path[PATH_MAX];      /* "" while it has none (Untitled) */
    struct file_format format;
    int flags;                /* FILE_BROKEN, FILE_WRAPPED */
    int readonly;
    int overwrite;            /* Insert's mode: a document's setting in KTextEditor */
    int auto_reload;          /* the prompt's Enable Auto Reload */
    int lang;                 /* syntax_detect's, or -1 */
    struct syntax *syntax;
    char syntax_why[640];     /* why it has no highlighting */
    struct undo_group *groups;
    size_t done, count;       /* groups [0, done) are done, [done, count) can be redone */
    int size;
    long saved;               /* done when it was last saved (or loaded); -1: none */
    struct undo_group *open;  /* the edit being made (doc_begin .. doc_end) */
    struct stat st;           /* the file as last read or written (st_ino 0: none) */
    uint8_t digest[DIGEST_SIZE]; /* of its bytes then (KTextEditor's checksum) */
    int watch;                /* inotify's (of its folder), or -1 */
    int disk, disk_shown;     /* DISK_*: what happened to it, and what was last asked */
    /* Called for each change of the text, to move the positions of views. */
    void (*moved)(struct doc *d, size_t at, size_t removed, size_t inserted);
    struct docui *ui;                 /* the program's own about it */
};

enum { DISK_NONE, DISK_MODIFIED, DISK_CREATED, DISK_DELETED };

int doc_init(struct doc *d);
void doc_free(struct doc *d);
enum doc_text_ownership { DOC_TEXT_COPY, DOC_TEXT_TAKE };
/* Replace text and clear undo. TAKE consumes a malloc'd buffer even on failure. */
int doc_set_text(struct doc *d, const char *text, size_t len, enum doc_text_ownership ownership);
int doc_modified(const struct doc *d);
void doc_mark_saved(struct doc *d);
/* Language and highlighting for the document's name and text. */
void doc_detect_syntax(struct doc *d);

/* An edit: doc_begin, any insertions and removals, doc_end with where the
 * cursor and selection anchor are then. Outside one they are an edit each. */
void doc_begin(struct doc *d, size_t cursor, size_t anchor);
/* Insert len bytes of text, or remove len bytes when text is NULL. */
int doc_edit(struct doc *d, size_t at, const char *text, size_t len);
/* Apply borrowed replacement texts in one undo step. Update r's at and len
 * to the new ranges on success; all other fields remain the caller's. */
int doc_replace_many(struct doc *d, struct replacement *r, size_t n);
void doc_end(struct doc *d, size_t cursor, size_t anchor);
/* Kate's undoSafePoint: the next edit starts a group of its own. */
void doc_safe_point(struct doc *d);
enum doc_history_direction { DOC_UNDO, DOC_REDO };
/* 1 and the cursor and anchor to show, or 0 if there is no step. */
int doc_history_step(struct doc *d, enum doc_history_direction direction, size_t *cursor, size_t *anchor);

/* Line and the byte in it of a position. */
void doc_line_col(const struct doc *d, size_t at, size_t *line, size_t *col);

#endif
