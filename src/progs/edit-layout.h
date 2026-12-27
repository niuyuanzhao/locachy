/* Kate's recursive view splitter layout, independent of the screen API.
 * Coordinates are character cells; splitting/resizing never changes documents. */
#ifndef LOCACHY_EDIT_LAYOUT_H
#define LOCACHY_EDIT_LAYOUT_H

struct edit_rect { int x, y, w, h; };
struct edit_split {
    int view;                    /* leaf >= 0; -1: splitter */
    int vertical;                /* left/right, otherwise top/bottom */
    int ratio;                   /* first child, ten-thousandths */
    struct edit_split *first, *second;
};
struct edit_layout { struct edit_split *root; };

int edit_layout_init(struct edit_layout *layout);
void edit_layout_free(struct edit_layout *layout);
enum edit_layout_op { EDIT_LAYOUT_HORIZONTAL, EDIT_LAYOUT_VERTICAL, EDIT_LAYOUT_REMOVE, EDIT_LAYOUT_TOGGLE };
/* Toggle returns 1 if the parent changed, or 0. Split and remove return 0 or -1. */
int edit_layout_change(struct edit_layout *, int view, enum edit_layout_op, int inserted);
/* Find the leaf with this view index, or with view == -1 find the
 * separator at (x,y). Return the node and optionally its full area. */
struct edit_split *edit_layout_locate(struct edit_split *root, struct edit_rect area, int view,
                                      int x, int y, struct edit_rect *out);
/* Resize from a point in the full split area; keep both sides usable. */
void edit_layout_resize(struct edit_split *split, struct edit_rect area, int x, int y, int minimum);
/* Strict session encoding: leaves are indices, splits V(ratio,a,b)/H(...).
 * Decoder validates exactly views distinct leaves and leaves old state intact
 * on malformed input. Caller owns the encoded string. */
char *edit_layout_encode(const struct edit_layout *layout);
int edit_layout_decode(struct edit_layout *layout, const char *text, int views);

#endif
