/* The production bar hot-corner state machine, no compositor or devices. */
#define main bar_main
#include "../progs/bar.c"
#undef main
#include <assert.h>

static void push(struct bar *b, uint32_t start, unsigned hold)
{
    assert(!corner_push(b, .25, .25, -1, -1, start, hold));
    assert(!corner_push(b, .25, .25, -1, 0, start + hold - 1, hold));
    assert(corner_push(b, .25, .25, 0, -1, start + hold, hold));
    assert(!b->corner_attempt);
}

static void test_hold(unsigned hold, unsigned quiet)
{
    struct bar left = { 0 }, right = { 0 }, b = { 0 };
    push(&left, 1000, hold);
    assert(!right.corner_attempt && !right.corner_triggered);
    push(&right, 1010, hold);

    /* Continuous pushing extends the quiet period; its exact boundary rearms. */
    uint32_t t = 1000 + hold;
    for (int i = 0; i < 70; i++) {
        t += quiet - 1;
        assert(!corner_push(&left, 0, 0, -2, -2, t, hold));
    }
    push(&left, t + quiet, hold);

    assert(!corner_push(&b, 0, 0, -1, -1, 1000, hold));
    assert(!corner_push(&b, 32, 0, -1, 0, 1050, hold));
    assert(!b.corner_attempt);
    push(&b, 1075, hold);

    b = (struct bar){ 0 };
    assert(!corner_push(&b, 0, 0, -1, -1, 1000, hold));
    assert(corner_push(&b, 0, 0, -1, -1, 1350, hold));
    b = (struct bar){ 0 };
    assert(!corner_push(&b, 0, 0, -1, -1, 1000, hold));
    push(&b, 1351, hold);

    b = (struct bar){ 0 };
    assert(!corner_push(&b, 0, 0, -1, -1, 1000, hold));
    assert(!corner_push(&b, 0, 0, 1, -1, 1040, hold));
    assert(!b.corner_attempt);
    assert(!corner_push(&b, -1, 0, -1, 0, 1075, hold));
    assert(!corner_push(&b, 1, 0, -1, 0, 1150, hold));
    assert(!corner_push(&b, 0, 1, 0, -1, 1225, hold));
    assert(!b.corner_attempt);

    pointer_bar = &left;
    left.corner_attempt = 4000;
    pointer_clear(NULL);
    assert(!pointer_bar && !left.corner_attempt);
    left.corner_attempt = left.corner_triggered = 5000;
    destroy_bar_surface(&left);
    assert(!left.corner_attempt && !left.corner_triggered);
    printf("PASS %u ms corner: per-output tracking, cooldown, expiry, retreat and cleanup\n", hold);
}

int main(void)
{
    test_hold(75, 275);
    test_hold(150, 200);
    assert(corner_hold == 250);
    test_hold((unsigned)corner_hold, 100);
    test_hold(300, 50);
    assert(corner_expiry(400) == 450);

    struct bar b = { .corner_attempt = 1000 };
    assert(!corner_push(&b, 0, 0, -1, -1, 1250, 0));
    assert(!b.corner_attempt && !b.corner_triggered);
    puts("PASS disabled corner has no action");

    assert(!corner_strength(-.1, 0) && !corner_strength(0, 40) && !corner_strength(40, 0));
    assert(corner_strength(0, 0) == 255 && corner_strength(20, 20) == 128 && corner_strength(20, 0) == 128);
    assert(corner_strength(10, 5) > corner_strength(15, 5) && corner_strength(39, 0) > 0);
    puts("PASS glow: brightest in the corner, fading with the distance");
    return 0;
}
