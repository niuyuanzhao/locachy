#ifndef LOCACHY_STATUS_H
#define LOCACHY_STATUS_H

#include "base.h"

/* Bits returned by base_status_poll_dispatch(); zero means no change. */
enum base_status_change {
    BASE_STATUS_CHANGED = 1 << 0,
    BASE_STATUS_TABLET = 1 << 1,
    BASE_STATUS_AWAKE = 1 << 2,
};

#endif
