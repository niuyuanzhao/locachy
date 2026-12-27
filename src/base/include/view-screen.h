/* A view's screen: a screen that is shared memory, so that what a direct
 * program shows can be sent to another computer. A memfd, sealed against
 * another size, has the header below and, from VIEW_SCREEN_PIXELS on, height
 * rows of stride bytes of XRGB8888. The side that sends the picture makes it,
 * with an eventfd; process 1 gives both to the program on that screen.
 *
 * Each side checks what it was given (view_screen_check) and from then on uses
 * the numbers it checked, never the shared header's again. */
#ifndef LOCACHY_VIEW_SCREEN_H
#define LOCACHY_VIEW_SCREEN_H

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#include "file-io.h"

#define VIEW_SCREEN_MAGIC 0x3153564Cu /* "LVS1" */
#define VIEW_SCREEN_PIXELS 4096       /* the picture's offset */
#define VIEW_SCREEN_MAX 16384         /* pixels a side, as a window's canvas */

struct view_screen_header {
    uint32_t magic, width, height, stride;
    _Atomic uint32_t seq;             /* odd while a program writes the picture */
};
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "seq is shared between processes");

/* The bytes of memfd's picture, header included, with the header's numbers in
 * *head (not seq); 0 with errno when they, the size or the seals are wrong. */
static inline size_t view_screen_check(int memfd, struct view_screen_header *head)
{
    const size_t numbers = offsetof(struct view_screen_header, seq);
    ssize_t got = pread(memfd, head, numbers, 0);
    if (got < 0) return 0;
    if ((size_t)got != numbers || head->magic != VIEW_SCREEN_MAGIC ||
        !head->width || head->width > VIEW_SCREEN_MAX || !head->height || head->height > VIEW_SCREEN_MAX ||
        head->stride % 4 || head->stride < head->width * 4) {
        errno = EINVAL;
        return 0;
    }
    size_t size = VIEW_SCREEN_PIXELS + (size_t)head->stride * head->height;
    return base_memfd_check(memfd, size, F_SEAL_SHRINK | F_SEAL_GROW, 0) == 0 ? size : 0;
}

/* A sequence lock with one writer, the program on the screen (the fences are
 * those of Boehm, "Can seqlocks get along with programming language memory
 * models?", 2012). Writing: begin, the pixels, end, then 1 added to the
 * eventfd. A program that ended in the middle leaves seq odd; the next one's
 * first picture makes it even again. */
static inline void view_screen_begin(struct view_screen_header *head)
{
    uint32_t seq = atomic_load_explicit(&head->seq, memory_order_relaxed);
    atomic_store_explicit(&head->seq, seq | 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release); /* odd before any pixel */
}

static inline void view_screen_end(struct view_screen_header *head)
{
    uint32_t seq = atomic_load_explicit(&head->seq, memory_order_relaxed);
    atomic_store_explicit(&head->seq, (seq | 1u) + 1u, memory_order_release); /* every pixel before even */
}

/* Reading: 1 when the picture can be copied now, and after the copy 1 when it
 * is whole. Otherwise it is left: the writer's next event brings all of it. */
static inline int view_screen_copy_begin(const struct view_screen_header *head, uint32_t *seq)
{
    *seq = atomic_load_explicit(&head->seq, memory_order_acquire);
    return !(*seq & 1u);
}

static inline int view_screen_copy_end(const struct view_screen_header *head, uint32_t seq)
{
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&head->seq, memory_order_relaxed) == seq;
}

/* The screen, program side (screen.c): show the shadow buffer on this memory
 * instead of a lease (screen_take), w by h pixels with text at scale; name is
 * process 1's for the screen, as in "screens". Both descriptors are taken,
 * also on failure. 1, or 0 with process 1 told, as for an unusable lease. */
int screen_take_view(const char *name, int memfd, int eventfd, uint32_t w, uint32_t h, double scale);

#endif
