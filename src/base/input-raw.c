#include "include/base.h"
#include <string.h>
#define RAW_QUEUE 256u
#define RAW_MOD_MASK (KEYS_SHIFT | KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR)
static enum base_raw_mode mode;
static struct base_raw_key queue[RAW_QUEUE];
static unsigned head, length;
static unsigned mod_count[5]; /* the momentary KEYS_* bits, in bit order */
static struct {
    uint32_t device;
    uint32_t symbols[BASE_RAW_CODES];
    unsigned char down[BASE_RAW_CODES], local[BASE_RAW_CODES];
} held[BASE_RAW_DEVICES];

static void raw_reset_keys(int cancel)
{
    memset(held, 0, sizeof held);
    memset(mod_count, 0, sizeof mod_count);
    head = 0;
    length = cancel;
    if (cancel) queue[0] = (struct base_raw_key){ .state = 3 };
}

enum base_raw_mode base_raw_enable(enum base_raw_mode next)
{
    enum base_raw_mode old = mode;
    mode = next;
    raw_reset_keys(0);
    return old;
}

int base_raw_exclusive(void) { return mode == BASE_RAW_EXCLUSIVE; }
int base_raw_pending(void) { return mode != BASE_RAW_OFF && length != 0; }

int base_raw_next(struct base_raw_key *out)
{
    if (!base_raw_pending() || !out) return 0;
    *out = queue[head]; head = (head + 1) % RAW_QUEUE; length--;
    return 1;
}

void base_raw_cancel(void)
{
    if (mode == BASE_RAW_OFF) return;
    raw_reset_keys(1);
}

void base_raw_emit(uint32_t device, uint32_t code, uint32_t sym, uint32_t mods,
                   uint32_t locks, uint32_t state, int local)
{
    if (mode == BASE_RAW_OFF || !device || code >= BASE_RAW_CODES || state > 2) return;
    if (length == RAW_QUEUE) { base_raw_cancel(); return; }
    unsigned i;
    for (i = 0; i < BASE_RAW_DEVICES; i++) if (held[i].device == device) break;
    if (i == BASE_RAW_DEVICES) {
        for (i = 0; i < BASE_RAW_DEVICES; i++) if (!held[i].device) break;
        if (i == BASE_RAW_DEVICES) { base_raw_cancel(); return; }
        held[i].device = device;
    }
    /* Derive non-lock modifier bits strictly from keys currently held in the
     * raw session, so a prior base_raw_cancel() never leaks stale modifiers. */
    uint32_t active_mods = mods & ~RAW_MOD_MASK;
    for (unsigned bit = 0; bit < 5; bit++) {
        if (mod_count[bit]) active_mods |= 1u << bit;
    }
    if (state == 1) {
        if (held[i].down[code]) { base_raw_cancel(); return; }
        local = mode == BASE_RAW_SHARED && local;
        held[i].down[code] = 1; held[i].symbols[code] = sym; held[i].local[code] = (unsigned char)local;
        unsigned modifier = (unsigned)keys_sym_modifier(sym); /* Caps Lock's bit is past the five counted */
        for (unsigned bit = 0; bit < 5; bit++) {
            if (modifier & (1u << bit)) mod_count[bit]++;
        }
    } else {
        /* Do not synthesize repeats/releases for keys pressed before focus. */
        if (!held[i].down[code]) return;
        sym = held[i].symbols[code]; local = held[i].local[code];
        if (!state) {
            unsigned modifier = (unsigned)keys_sym_modifier(sym);
            held[i].down[code] = 0;
            for (unsigned bit = 0; bit < 5; bit++) {
                if (modifier & (1u << bit) && mod_count[bit]) mod_count[bit]--;
            }
        }
    }
    queue[(head + length++) % RAW_QUEUE] = (struct base_raw_key){
        .device = device, .code = code, .keysym = sym, .modifiers = active_mods,
        .locks = locks, .state = state, .flags = local ? BASE_RAW_LOCAL : 0 };
}
