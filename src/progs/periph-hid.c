/* Linux game controller transport: the evdev nodes a controller's own driver
 * creates on the computer it is plugged into, and uinput devices on the
 * computer using it. The driver (vendor or generic) runs only where the
 * controller is; what crosses is its standard gamepad, axis and motion
 * sensor events, limited to periph_pad_allowed, so the computer using the
 * controller never binds a driver or applies a quirk on the other's word. */
#include "periph-internal.h"
#include "file-io.h"
#include "internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static const char digits[] = "0123456789";

_Static_assert(sizeof ((struct periph_pad_part *)0)->absinfo / sizeof(struct input_absinfo) > ABS_HAT3Y,
               "absinfo covers every allowed axis");

static int part_valid(const struct periph_pad_part *p, int pad)
{
    int keys = 0;
    for (unsigned code = 0; code < KEY_CNT; code++) {
        if (!base_input_bit(p->keys, code)) continue;
        if (!periph_pad_allowed(EV_KEY, code)) return 0;
        keys = 1;
    }
    for (unsigned code = 0; code < ABS_CNT; code++) {
        if (!base_input_bit(p->abs, code)) continue;
        if (!periph_pad_allowed(EV_ABS, code)) return 0;
        /* The ranges uinput_validate_absinfo() in drivers/input/misc/uinput.c accepts. */
        const struct input_absinfo *a = &p->absinfo[code];
        int64_t range = (int64_t)a->maximum - a->minimum;
        if (range < 0 || a->fuzz < 0 || a->flat < 0 || a->fuzz > range || a->flat > range) return 0;
    }
    if (!memchr(p->name, '\0', sizeof p->name) || !p->name[0] || p->effects > PERIPH_PAD_EFFECTS) return 0;
    return pad ? !p->accel && periph_pad_eligible(p->keys) : p->accel && !keys && !p->effects;
}

int periph_hid_dev_valid(const struct periph_hid_dev *dev)
{
    if (!dev || !dev->nparts || dev->nparts > PERIPH_PAD_PARTS) return 0;
    for (unsigned i = 0; i < dev->nparts; i++)
        if (!part_valid(&dev->part[i], i == 0)) return 0;
    return 1;
}

/* Read a node's capabilities, keeping only allowed codes. */
static int read_part(int fd, struct periph_pad_part *p, int *eligible, struct input_id *id)
{
    unsigned long keys[KEY_CNT / PERIPH_LONG_BITS] = {0}, abs[ABS_CNT / PERIPH_LONG_BITS] = {0},
                  msc[1] = {0}, ff[FF_CNT / PERIPH_LONG_BITS] = {0}, props[1] = {0}; /* MSC_CNT, INPUT_PROP_CNT <= 32 */
    char name[PERIPH_NAME_MAX] = "";
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 ||
        ioctl(fd, EVIOCGBIT(EV_MSC, sizeof msc), msc) < 0 || ioctl(fd, EVIOCGBIT(EV_FF, sizeof ff), ff) < 0 ||
        ioctl(fd, EVIOCGPROP(sizeof props), props) < 0 || ioctl(fd, EVIOCGID, id) < 0 ||
        ioctl(fd, EVIOCGNAME(sizeof name - 1), name) < 0) return -1;
    memset(p->keys, 0, sizeof p->keys);
    memset(p->abs, 0, sizeof p->abs);
    *eligible = periph_pad_eligible(keys);
    for (unsigned code = 0; code < KEY_CNT; code++)
        if (base_input_bit(keys, code) && periph_pad_allowed(EV_KEY, code))
            p->keys[code / PERIPH_LONG_BITS] |= 1UL << (code % PERIPH_LONG_BITS);
    for (unsigned code = 0; code < ABS_CNT; code++) {
        if (!base_input_bit(abs, code) || !periph_pad_allowed(EV_ABS, code)) continue;
        if (ioctl(fd, EVIOCGABS(code), &p->absinfo[code]) < 0) return -1;
        p->abs[code / PERIPH_LONG_BITS] |= 1UL << (code % PERIPH_LONG_BITS);
    }
    /* The name crosses as text the other computer accepts (periphd text_ok). */
    for (char *c = name; *c; c++) if ((unsigned char)*c < 32 || *c == 127) *c = ' ';
    base_copy_z(p->name, sizeof p->name, name[0] && base_utf8_valid(name, strlen(name)) ? name : "Game controller");
    p->accel = base_input_bit(props, INPUT_PROP_ACCELEROMETER);
    p->timestamp = base_input_bit(msc, MSC_TIMESTAMP);
    int effects = 0;
    p->effects = base_input_bit(ff, FF_RUMBLE) && ioctl(fd, EVIOCGEFFECTS, &effects) == 0 && effects > 0 ?
                 (effects > (int)PERIPH_PAD_EFFECTS ? PERIPH_PAD_EFFECTS : (unsigned)effects) : 0;
    return 0;
}

int periph_node_named(const struct dirent *entry, const char *prefix)
{
    size_t n = strlen(prefix);
    const char *number = entry->d_name + n;
    return !strncmp(entry->d_name, prefix, n) && *number && !number[strspn(number, digits)];
}

int periph_node_order(const struct dirent **a, const struct dirent **b) { return natural_cmp((*a)->d_name, (*b)->d_name, 1); }

static int event_entry(const struct dirent *entry) { return periph_node_named(entry, "event"); }

static int same_node(int fd, const struct periph_pad_part *p)
{
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISCHR(st.st_mode) || major(st.st_rdev) != p->rdev_major || minor(st.st_rdev) != p->rdev_minor) {
        errno = ENODEV;
        return -1;
    }
    return 0;
}

struct scan_node {
    struct periph_pad_part part;
    struct input_id id;
    char parent[PATH_MAX];
    unsigned number;
    int eligible;
};

int periph_hid_scan(const char *sysfs_input, const char *dev_root,
                    struct periph_hid_dev *out, int max)
{
    if (max <= 0) return 0;
    if (!out) { errno = EINVAL; return -1; }
    if (!sysfs_input) sysfs_input = "/sys/class/input";
    if (!dev_root) dev_root = "/dev/input";
    struct dirent **entries;
    int count = scandir(sysfs_input, &entries, event_entry, periph_node_order);
    if (count < 0) return errno == ENOENT ? 0 : -1;
    struct scan_node *nodes = calloc(count ? (size_t)count : 1, sizeof *nodes);
    int found = 0, n = 0;
    for (int i = 0; i < count; i++) {
        const char *name = entries[i]->d_name;
        struct scan_node *s = nodes ? &nodes[found] : NULL;
        char path[PATH_MAX], resolved[PATH_MAX], line[32];
        /* eventN/device is the input device and its device the physical one;
         * uinput devices sit under /devices/virtual/input with no parent. */
        if (!s || base_path_join(path, sizeof path, sysfs_input, name) < 0 ||
            base_path_join(resolved, sizeof resolved, path, "device") < 0 || !realpath(resolved, path) ||
            strstr(path, "/devices/virtual/input/") ||
            base_path_join(resolved, sizeof resolved, path, "device") < 0 || !realpath(resolved, s->parent) ||
            base_read_attr(sysfs_input, name, "dev", line, sizeof line) < 0 ||
            base_path_join(s->part.path, sizeof s->part.path, dev_root, name) < 0)
            goto next;
        /* The node's MAJOR:MINOR, as sysfs "dev" spells it. */
        char *end, *minor_text;
        errno = 0;
        unsigned long ma = strtoul(line, &end, 10), mi;
        if (errno || *end != ':' || end != line + strspn(line, digits) || !ma || ma > UINT32_MAX) goto next;
        minor_text = end + 1;
        mi = strtoul(minor_text, &end, 10);
        if (errno || end == minor_text || *end || end != minor_text + strspn(minor_text, digits) || mi > UINT32_MAX)
            goto next;
        s->part.rdev_major = (uint32_t)ma;
        s->part.rdev_minor = (uint32_t)mi;
        int fd = open(s->part.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) goto next;
        if (same_node(fd, &s->part) == 0 && read_part(fd, &s->part, &s->eligible, &s->id) == 0) {
            s->number = (unsigned)strtoul(name + 5, NULL, 10);
            found++;
        }
        close(fd);
next:
        free(entries[i]);
    }
    free(entries);
    for (int i = 0; i < found && n < max; i++) {
        const struct scan_node *s = &nodes[i];
        if (!s->eligible) continue;
        struct periph_hid_dev dev = {
            .bustype = s->id.bustype, .vid = s->id.vendor, .pid = s->id.product, .version = s->id.version,
            .part = { s->part }, .nparts = 1,
        };
        /* The motion sensors a driver adds share the pad's physical device. */
        for (int k = 0; k < found && dev.nparts < PERIPH_PAD_PARTS; k++)
            if (k != i && nodes[k].part.accel && !strcmp(nodes[k].parent, s->parent) && part_valid(&nodes[k].part, 0))
                dev.part[dev.nparts++] = nodes[k].part;
        snprintf(dev.id, sizeof dev.id, "hid-%u", s->number);
        if (periph_hid_dev_valid(&dev)) out[n++] = dev;
    }
    free(nodes);
    return nodes || !count ? n : -1;
}

/* A part's endpoint: an evdev or uinput node, or, in the loopback test, a
 * Unix packet socket that carries the same event records. */
struct pad_link {
    int fd, mock;
};

static int link_open(struct pad_link *link, const char *path, int allow_mock)
{
    struct stat st;
    link->mock = allow_mock && stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
    link->fd = link->mock ? base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL) :
                            open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    return link->fd < 0 ? -1 : 0;
}

static int link_write(const struct pad_link *link, const void *buf, size_t len)
{
    if (link->mock) return base_packet_send(link->fd, buf, len, NULL, 0, MSG_DONTWAIT);
    ssize_t n;
    do n = write(link->fd, buf, len); while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    if ((size_t)n != len) { errno = EIO; return -1; }
    return 0;
}

static ssize_t link_read(const struct pad_link *link, void *buf, size_t len)
{
    ssize_t n;
    if (link->mock) n = base_packet_recv(link->fd, buf, len, NULL, 0, NULL, MSG_DONTWAIT);
    else do n = read(link->fd, buf, len); while (n < 0 && errno == EINTR);
    if (!n) { errno = ENODEV; return -1; }
    return n;
}

static void put_event(uint8_t *frame, unsigned *n, unsigned type, unsigned code, int32_t value)
{
    uint8_t *e = frame + PERIPH_PAD_EVENTS_HDR_LEN + *n * PERIPH_PAD_EVENT_LEN;
    periph_put_be(e, 2, type);
    periph_put_be(e + 2, 2, code);
    periph_put_be(e + 4, 4, (uint32_t)value);
    ++*n;
}

/* An event the part declared, as both computers judge it. */
static int part_event(const struct periph_pad_part *p, unsigned type, unsigned code, int32_t value)
{
    switch (type) {
    case EV_KEY: return code < KEY_CNT && base_input_bit(p->keys, code) && (value == 0 || value == 1);
    case EV_ABS: return code < ABS_CNT && base_input_bit(p->abs, code);
    case EV_MSC: return code == MSC_TIMESTAMP && p->timestamp;
    }
    return 0;
}

struct hid_session {
    int ep;
    enum periph_hid_direction direction;
    uint16_t slot;
    periph_send_fn send;
    void *ctx;
    unsigned nparts;
    struct hid_part {
        struct pad_link link;
        struct periph_pad_part caps;
    } part[PERIPH_PAD_PARTS];
    struct export_part {
        int effect[PERIPH_PAD_EFFECTS]; /* the node's effect id for each of the peer's, or -1 */
        int dropped;
        unsigned n;
        uint8_t frame[PERIPH_PAD_EVENTS_MAX_LEN];
    } export[];
};

static int send_frame(struct hid_session *hid, unsigned index)
{
    struct export_part *p = &hid->export[index];
    if (!p->n) return 0;
    periph_put_be(p->frame, 2, hid->slot);
    p->frame[2] = (uint8_t)index;
    p->frame[3] = (uint8_t)p->n;
    uint32_t len = PERIPH_PAD_EVENTS_HDR_LEN + p->n * PERIPH_PAD_EVENT_LEN;
    p->n = 0;
    return hid->send(hid->ctx, PERIPH_MSG_PAD_EVENTS, p->frame, len);
}

/* After SYN_DROPPED the evdev client rereads the state
 * (Documentation/input/event-codes.rst); every declared button and axis is
 * sent, so the other computer ends up in the same state. */
static int resync(struct hid_session *hid, unsigned index)
{
    const struct hid_part *node = &hid->part[index];
    struct export_part *p = &hid->export[index];
    unsigned long down[KEY_CNT / PERIPH_LONG_BITS] = {0};
    if (node->link.mock) return 0;
    if (ioctl(node->link.fd, EVIOCGKEY(sizeof down), down) < 0) return -1;
    for (unsigned code = 0; code < KEY_CNT; code++)
        if (base_input_bit(node->caps.keys, code)) put_event(p->frame, &p->n, EV_KEY, code, base_input_bit(down, code));
    for (unsigned code = 0; code < ABS_CNT; code++) {
        struct input_absinfo a;
        if (!base_input_bit(node->caps.abs, code)) continue;
        if (ioctl(node->link.fd, EVIOCGABS(code), &a) < 0) return -1;
        put_event(p->frame, &p->n, EV_ABS, code, a.value);
    }
    return send_frame(hid, index);
}

void periph_hid_close(struct hid_session *hid)
{
    if (!hid) return;
    /* Closing evdev ends the grab and erases rumble effects. Unregistering
     * uinput (also done by close) releases held buttons. See input_flush_device
     * and input_disconnect_device in drivers/input/input.c. */
    for (unsigned i = 0; i < hid->nparts; i++) {
        const struct pad_link *link = &hid->part[i].link;
        if (hid->direction == PERIPH_HID_IMPORT && !link->mock &&
            ioctl(link->fd, UI_DEV_DESTROY) < 0 && errno != EINVAL)
            say("periph-hid: removing the shared controller: %s", strerror(errno));
        close(link->fd);
    }
    if (hid->ep >= 0) close(hid->ep);
    free(hid);
}

static int export_events(struct hid_session *hid, unsigned index, const struct input_event *evs, size_t n)
{
    const struct periph_pad_part *caps = &hid->part[index].caps;
    struct export_part *p = &hid->export[index];
    for (size_t k = 0; k < n; k++) {
        const struct input_event *ev = &evs[k];
        if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
            p->dropped = 1;
            p->n = 0;
        } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
            int rc = p->dropped ? resync(hid, index) : send_frame(hid, index);
            p->dropped = 0;
            if (rc < 0) return -1;
        } else if (!p->dropped && part_event(caps, ev->type, ev->code, ev->value)) {
            /* A frame longer than one message continues in the next. */
            if (p->n == PERIPH_PAD_EVENTS_MAX && send_frame(hid, index) < 0) return -1;
            put_event(p->frame, &p->n, ev->type, ev->code, ev->value);
        }
    }
    return 0;
}

static int play_rumble(struct hid_session *hid, const uint8_t *payload)
{
    const struct hid_part *p = &hid->part[payload[2]];
    if (payload[3] >= p->caps.effects || payload[4] < PERIPH_RUMBLE_SET || payload[4] > PERIPH_RUMBLE_ERASE) {
        errno = EPROTO;
        return -1;
    }
    int *local = &hid->export[payload[2]].effect[payload[3]], rc = 0;
    if (p->link.mock) {
        /* The test endpoint sees each request as it arrived. */
        uint8_t copy[1 + PERIPH_PAD_RUMBLE_LEN] = { 0xfe };
        memcpy(copy + 1, payload, PERIPH_PAD_RUMBLE_LEN);
        return link_write(&p->link, copy, sizeof copy);
    }
    switch (payload[4]) {
    case PERIPH_RUMBLE_SET: {
        struct ff_effect fx = {
            .type = FF_RUMBLE, .id = (int16_t)*local,
            .u.rumble = { .strong_magnitude = (uint16_t)periph_get_be(payload + 5, 2),
                          .weak_magnitude = (uint16_t)periph_get_be(payload + 7, 2) },
            .replay = { .length = (uint16_t)periph_get_be(payload + 9, 2),
                        .delay = (uint16_t)periph_get_be(payload + 11, 2) },
        };
        if ((rc = ioctl(p->link.fd, EVIOCSFF, &fx)) == 0) *local = fx.id;
        break;
    }
    case PERIPH_RUMBLE_PLAY:
        if (*local >= 0) {
            const struct input_event ev = { .type = EV_FF, .code = (uint16_t)*local,
                                            .value = (int32_t)(uint32_t)periph_get_be(payload + 13, 4) };
            rc = link_write(&p->link, &ev, sizeof ev);
        }
        break;
    default:
        if (*local >= 0) rc = ioctl(p->link.fd, EVIOCRMFF, *local);
        *local = -1;
        break;
    }
    /* A controller that refuses an effect keeps working without it. */
    if (rc < 0) say("periph-hid: rumble request on %s: %s", p->caps.name, strerror(errno));
    return 0;
}

/* Set up one uinput device for a part (Documentation/input/uinput.rst);
 * the test endpoint receives the part itself instead. */
static int uinput_create(const struct hid_part *p, const struct periph_hid_dev *dev)
{
    const struct periph_pad_part *c = &p->caps;
    if (p->link.mock) return link_write(&p->link, c, sizeof *c);
    int fd = p->link.fd, keys = 0, axes = 0;
    for (unsigned code = 0; code < KEY_CNT; code++) {
        if (!base_input_bit(c->keys, code)) continue;
        keys = 1;
        if (ioctl(fd, UI_SET_KEYBIT, code) < 0) return -1;
    }
    for (unsigned code = 0; code < ABS_CNT; code++) {
        if (!base_input_bit(c->abs, code)) continue;
        const struct uinput_abs_setup abs = { .code = (uint16_t)code, .absinfo = c->absinfo[code] };
        axes = 1;
        if (ioctl(fd, UI_SET_ABSBIT, code) < 0 || ioctl(fd, UI_ABS_SETUP, &abs) < 0) return -1;
    }
    struct uinput_setup setup = {
        .id = { .bustype = dev->bustype, .vendor = dev->vid, .product = dev->pid, .version = dev->version },
        .ff_effects_max = c->effects,
    };
    base_copy_z(setup.name, sizeof setup.name, c->name);
    if ((keys && ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0) || (axes && ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0) ||
        (c->timestamp && (ioctl(fd, UI_SET_EVBIT, EV_MSC) < 0 || ioctl(fd, UI_SET_MSCBIT, MSC_TIMESTAMP) < 0)) ||
        (c->accel && ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_ACCELEROMETER) < 0) ||
        (c->effects && (ioctl(fd, UI_SET_EVBIT, EV_FF) < 0 || ioctl(fd, UI_SET_FFBIT, FF_RUMBLE) < 0)))
        return -1;
    return ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0 ? -1 : 0;
}

struct hid_session *periph_hid_open(const struct periph_hid_dev *dev, enum periph_hid_direction direction,
                                    uint16_t slot, int *poll_fd, periph_send_fn send, void *ctx)
{
    if (!poll_fd || !send || !periph_hid_dev_valid(dev) ||
        (direction != PERIPH_HID_EXPORT && direction != PERIPH_HID_IMPORT)) { errno = EINVAL; return NULL; }
    int importing = direction == PERIPH_HID_IMPORT;
    struct hid_session *hid = calloc(1, sizeof *hid + (importing ? 0 : dev->nparts * sizeof *hid->export));
    if (!hid) return NULL;
    hid->ep = -1;
    hid->direction = direction;
    hid->slot = slot;
    hid->send = send;
    hid->ctx = ctx;
    const char *uinput = importing ? getenv("LOCACHY_PERIPH_UINPUT_PATH") : NULL;
    int override = uinput && *uinput;
    for (unsigned i = 0; i < dev->nparts; i++) {
        struct hid_part *p = &hid->part[i];
        const struct periph_pad_part *want = &dev->part[i];
        p->caps = *want;
        if (!importing && !memchr(want->path, '\0', sizeof want->path)) { errno = EINVAL; goto fail; }
        const char *path = importing ? (override ? uinput : "/dev/uinput") : want->path;
        if (link_open(&p->link, path, importing ? override : !want->rdev_major) < 0) goto fail;
        hid->nparts++;
        if (importing) {
            if (uinput_create(p, dev) < 0) goto fail;
            continue;
        }
        for (unsigned k = 0; k < PERIPH_PAD_EFFECTS; k++) hid->export[i].effect[k] = -1;
        if (p->link.mock) continue;
        /* A hotplug can reuse the node number between the scan and now. */
        struct periph_pad_part now = *want;
        struct input_id id;
        int eligible;
        if (same_node(p->link.fd, want) < 0 || read_part(p->link.fd, &now, &eligible, &id) < 0) goto fail;
        if (memcmp(now.keys, want->keys, sizeof now.keys) || memcmp(now.abs, want->abs, sizeof now.abs) ||
            (!i && (id.vendor != dev->vid || id.product != dev->pid))) {
            errno = ENODEV;
            goto fail;
        }
        /* Lent, not shared: EBUSY if another program already has the grab. */
        if (ioctl(p->link.fd, EVIOCGRAB, 1) < 0) goto fail;
    }
    /* One epoll descriptor represents every part in periphd's poll set. */
    if ((hid->ep = epoll_create1(EPOLL_CLOEXEC)) < 0) goto fail;
    for (unsigned i = 0; i < hid->nparts; i++) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = i };
        if (epoll_ctl(hid->ep, EPOLL_CTL_ADD, hid->part[i].link.fd, &ev) < 0) goto fail;
    }
    *poll_fd = hid->ep;
    return hid;
fail:;
    int error = errno;
    periph_hid_close(hid);
    errno = error;
    return NULL;
}

static int send_rumble(const struct hid_session *hid, unsigned index, unsigned effect, uint8_t op,
                       const struct ff_effect *fx, int32_t count)
{
    uint8_t msg[PERIPH_PAD_RUMBLE_LEN] = {0};
    periph_put_be(msg, 2, hid->slot);
    msg[2] = (uint8_t)index;
    msg[3] = (uint8_t)effect;
    msg[4] = op;
    if (fx) {
        periph_put_be(msg + 5, 2, fx->u.rumble.strong_magnitude);
        periph_put_be(msg + 7, 2, fx->u.rumble.weak_magnitude);
        periph_put_be(msg + 9, 2, fx->replay.length);
        periph_put_be(msg + 11, 2, fx->replay.delay);
    }
    periph_put_be(msg + 13, 4, (uint32_t)count);
    return hid->send(hid->ctx, PERIPH_MSG_PAD_RUMBLE, msg, sizeof msg);
}

/* Answer a uinput force feedback request: a program stored or erased an
 * effect (UI_FF_UPLOAD, UI_FF_ERASE in Documentation/input/uinput.rst). The
 * test endpoint sends the request structure after the event and receives
 * the answer back. */
static int ff_request(const struct hid_session *hid, unsigned index, unsigned code, uint32_t request)
{
    const struct hid_part *p = &hid->part[index];
    int upload = code == UI_FF_UPLOAD;
    union { struct uinput_ff_upload up; struct uinput_ff_erase er; } rq;
    size_t size = upload ? sizeof rq.up : sizeof rq.er;
    memset(&rq, 0, sizeof rq);
    if (p->link.mock) {
        struct pollfd next = { p->link.fd, POLLIN, 0 };
        if (poll(&next, 1, 1000) != 1 || link_read(&p->link, &rq, size) != (ssize_t)size) { errno = EPROTO; return -1; }
    } else {
        if (upload) rq.up.request_id = request;
        else rq.er.request_id = request;
        if (ioctl(p->link.fd, upload ? UI_BEGIN_FF_UPLOAD : UI_BEGIN_FF_ERASE, &rq) < 0) return -1;
    }
    /* Input core only stores effects of a declared type within
     * ff_effects_max (input_ff_upload in drivers/input/ff-core.c). */
    int id = upload ? rq.up.effect.id : (int)rq.er.effect_id;
    int ok = id >= 0 && (unsigned)id < p->caps.effects && (!upload || rq.up.effect.type == FF_RUMBLE) &&
             send_rumble(hid, index, (unsigned)id, upload ? PERIPH_RUMBLE_SET : PERIPH_RUMBLE_ERASE,
                         upload ? &rq.up.effect : NULL, 0) == 0;
    if (upload) rq.up.retval = ok ? 0 : -EINVAL;
    else rq.er.retval = ok ? 0 : -EINVAL;
    if (p->link.mock) return link_write(&p->link, &rq, size);
    return ioctl(p->link.fd, upload ? UI_END_FF_UPLOAD : UI_END_FF_ERASE, &rq) < 0 ? -1 : 0;
}

int periph_hid_poll(struct hid_session *hid)
{
    struct epoll_event ready[PERIPH_PAD_PARTS];
    int n = epoll_wait(hid->ep, ready, PERIPH_PAD_PARTS, 0);
    if (n < 0) return errno == EINTR ? 0 : -1;
    unsigned mask = 0;
    for (int i = 0; i < n; i++) {
        if (ready[i].events & (EPOLLERR | EPOLLHUP)) { errno = ENODEV; return -1; }
        mask |= 1u << ready[i].data.u32;
    }
    int importing = hid->direction == PERIPH_HID_IMPORT;
    for (unsigned i = 0; i < hid->nparts; i++) {
        if (!(mask & (1u << i))) continue;
        for (unsigned round = 0; round < 16; round++) {
            struct input_event evs[64];
            /* Import reads one record: a mock request's structure follows its event. */
            ssize_t got = link_read(&hid->part[i].link, evs, importing ? sizeof *evs : sizeof evs);
            if (got < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return -1;
            }
            if (!importing) {
                if (export_events(hid, i, evs, (size_t)got / sizeof *evs) < 0) return -1;
                continue;
            }
            if (got != (ssize_t)sizeof *evs) { errno = EPROTO; return -1; }
            const struct input_event *ev = evs;
            if (ev->type == EV_UINPUT && (ev->code == UI_FF_UPLOAD || ev->code == UI_FF_ERASE)) {
                if (ff_request(hid, i, ev->code, (uint32_t)ev->value) < 0) return -1;
            } else if (ev->type == EV_FF && ev->code < hid->part[i].caps.effects) {
                if (send_rumble(hid, i, ev->code, PERIPH_RUMBLE_PLAY, NULL, ev->value) < 0) return -1;
            }
        }
    }
    return 0;
}

int periph_hid_on_msg(struct hid_session *hid, uint8_t type, const uint8_t *payload, uint32_t len)
{
    if (!payload || len < PERIPH_PAD_EVENTS_HDR_LEN ||
        periph_get_be(payload, 2) != hid->slot || payload[2] >= hid->nparts) goto malformed;
    if (hid->direction == PERIPH_HID_EXPORT) {
        if (type != PERIPH_MSG_PAD_RUMBLE || len != PERIPH_PAD_RUMBLE_LEN) goto malformed;
        return play_rumble(hid, payload);
    }
    unsigned n = payload[3];
    if (type != PERIPH_MSG_PAD_EVENTS || !n || n > PERIPH_PAD_EVENTS_MAX ||
        len != PERIPH_PAD_EVENTS_HDR_LEN + n * PERIPH_PAD_EVENT_LEN) goto malformed;
    const struct hid_part *p = &hid->part[payload[2]];
    struct input_event evs[PERIPH_PAD_EVENTS_MAX + 1];
    memset(evs, 0, sizeof evs);
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *e = payload + PERIPH_PAD_EVENTS_HDR_LEN + i * PERIPH_PAD_EVENT_LEN;
        evs[i].type = (uint16_t)periph_get_be(e, 2);
        evs[i].code = (uint16_t)periph_get_be(e + 2, 2);
        evs[i].value = (int32_t)(uint32_t)periph_get_be(e + 4, 4);
        if (!part_event(&p->caps, evs[i].type, evs[i].code, evs[i].value)) goto malformed;
    }
    evs[n] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT };
    return link_write(&p->link, evs, (n + 1) * sizeof *evs);
malformed:
    errno = EPROTO;
    return -1;
}
