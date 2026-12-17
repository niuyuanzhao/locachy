/* Linux HID controller transport: physical hidraw and virtual UHID. */
#include "periph-internal.h"
#include "base.h"
#include "file-io.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/hidraw.h>
#include <linux/uhid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static const char digits[] = "0123456789";

static int hidraw_entry(const struct dirent *de)
{
    const char *name = de->d_name;
    return !strncmp(name, "hidraw", 6) && name[6] && !name[6 + strspn(name + 6, digits)];
}

static int hidraw_order(const struct dirent **a, const struct dirent **b)
{
    int order = natural_cmp((*a)->d_name, (*b)->d_name, 1);
    return order ? order : strcmp((*a)->d_name, (*b)->d_name);
}

static int hidraw_identity(int fd, const struct periph_hid_dev *dev)
{
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISCHR(st.st_mode) || major(st.st_rdev) != dev->rdev_major ||
        minor(st.st_rdev) != dev->rdev_minor) {
        errno = ENODEV;
        return -1;
    }
    return 0;
}

static int hidraw_descriptor(int fd, struct hidraw_report_descriptor *desc)
{
    int size = 0;
    if (ioctl(fd, HIDIOCGRDESCSIZE, &size) < 0) return -1;
    if (size <= 0 || (size_t)size > sizeof desc->value || (size_t)size > PERIPH_HID_RDESC_MAX) {
        errno = EINVAL;
        return -1;
    }
    *desc = (struct hidraw_report_descriptor){ .size = (uint32_t)size };
    if (ioctl(fd, HIDIOCGRDESC, desc) < 0) return -1;
    if (!desc->size || desc->size > (uint32_t)size) { errno = EPROTO; return -1; }
    return 0;
}

int periph_hid_scan(const char *sysfs_hidraw, const char *dev_root,
                    struct periph_hid_dev *out, int max)
{
    if (max <= 0) return 0;
    if (!out) { errno = EINVAL; return -1; }
    if (!sysfs_hidraw) sysfs_hidraw = "/sys/class/hidraw";
    if (!dev_root) dev_root = "/dev";
    struct dirent **entries;
    int count = scandir(sysfs_hidraw, &entries, hidraw_entry, hidraw_order);
    if (count < 0) return errno == ENOENT ? 0 : -1;
    enum { WORD_BITS = CHAR_BIT * sizeof(unsigned long), WORDS = KEY_MAX / WORD_BITS + 1 };
    int n = 0;
    for (int i = 0; i < count; i++) {
        if (n < max) {
            const char *name = entries[i]->d_name;
            struct periph_hid_dev dev = {0};
            char node[PATH_MAX], resolved[PATH_MAX], line[32], *end;
            if (base_path_join(node, sizeof node, sysfs_hidraw, name) < 0 ||
                base_path_join(resolved, sizeof resolved, node, "device") < 0 ||
                !realpath(resolved, node) || strstr(node, "/virtual/") || strstr(node, "/uhid") ||
                base_read_attr(sysfs_hidraw, name, "dev", line, sizeof line) < 0 ||
                base_path_join(dev.path, sizeof dev.path, dev_root, name) < 0)
                goto next;
            errno = 0;
            unsigned long ma = strtoul(line, &end, 10);
            if (errno || *end != ':' || end != line + strspn(line, digits) || !ma || ma > UINT32_MAX) goto next;
            const char *minor_text = end + 1;
            unsigned long mi = strtoul(minor_text, &end, 10);
            if (errno || end == minor_text || *end || end != minor_text + strspn(minor_text, digits) ||
                mi > UINT32_MAX) goto next;
            dev.rdev_major = (uint32_t)ma;
            dev.rdev_minor = (uint32_t)mi;
            if (base_path_join(resolved, sizeof resolved, node, "input") == 0) {
                DIR *dir = opendir(resolved);
                for (const struct dirent *entry; dir && !dev.has_gamepad_sibling && (entry = readdir(dir));) {
                    const char *in = entry->d_name;
                    if (strncmp(in, "input", 5) || !in[5] || in[5 + strspn(in + 5, digits)]) continue;
                    char cap[WORDS * (2 * sizeof(unsigned long) + 1) + 1];
                    if (base_read_attr(resolved, in, "capabilities/key", cap, sizeof cap) < 0) continue;
                    unsigned long bits[WORDS] = {0};
                    /* Linux input_print_bitmap writes the most significant word first. */
                    size_t w = 0;
                    char *tail = cap + strlen(cap);
                    while (tail > cap && w < WORDS) {
                        while (tail > cap && (tail[-1] == ' ' || tail[-1] == '\t')) --tail;
                        char *start = tail;
                        while (start > cap && start[-1] != ' ' && start[-1] != '\t') --start;
                        if (start == tail) break;
                        *tail = '\0';
                        char *p;
                        errno = 0;
                        bits[w] = strtoul(start, &p, 16);
                        if (errno || p != tail || *start == '-' || *start == '+') break;
                        w++;
                        tail = start;
                    }
                    if (tail == cap && w) dev.has_gamepad_sibling = gamepad_match_bits(bits, NULL);
                }
                if (dir) closedir(dir);
            }
            const char *number = name + 6;
            while (number[0] == '0' && number[1]) ++number;
            int idlen = snprintf(dev.id, sizeof dev.id, "hid-%s", number);
            if (idlen < 0 || (size_t)idlen >= sizeof dev.id) goto next;
            int fd = open(dev.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) goto next;
            struct hidraw_report_descriptor desc;
            struct hidraw_devinfo raw = {0};
            struct periph_hid_info info;
            if (hidraw_identity(fd, &dev) == 0 && hidraw_descriptor(fd, &desc) == 0 &&
                ioctl(fd, HIDIOCGRAWINFO, &raw) >= 0 &&
                periph_hid_classify(desc.value, desc.size, &info) == 0 &&
                periph_hid_controller_allowed(&info, dev.has_gamepad_sibling)) {
                if (ioctl(fd, HIDIOCGRAWNAME(sizeof dev.name), dev.name) < 0) dev.name[0] = '\0';
                dev.name[sizeof dev.name - 1] = '\0';
                if (!dev.name[0]) base_copy_z(dev.name, sizeof dev.name, dev.id);
                dev.bustype = raw.bustype;
                dev.vid = raw.vendor;
                dev.pid = raw.product;
                dev.rdesc_len = desc.size;
                memcpy(dev.rdesc, desc.value, desc.size);
                out[n++] = dev;
            }
            close(fd);
        }
next:
        free(entries[i]);
    }
    free(entries);
    return n;
}

struct hid_link {
    int fd, mock_sock;
    uint16_t slot;
    periph_send_fn send;
    void *ctx;
};

/* The hidraw socket fixture multiplexes control reports and ordinary report I/O. */
enum { MOCK_GET_REPORT = 0xfe, MOCK_SET_REPORT = 0xfd };

static int hid_open(struct hid_link *link, const char *path, int allow_mock)
{
    struct stat st;
    if (allow_mock && stat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        static const char procfd[] = "/proc/self/fd/";
        link->mock_sock = 1;
        if (strncmp(path, procfd, sizeof procfd - 1) == 0) {
            const char *number = path + sizeof procfd - 1;
            if (!*number || number[strspn(number, digits)]) { errno = EINVAL; return -1; }
            errno = 0;
            long fd = strtol(number, NULL, 10);
            if (errno || fd > INT_MAX) { errno = EINVAL; return -1; }
            link->fd = fcntl((int)fd, F_DUPFD_CLOEXEC, 0);
        } else link->fd = base_unix_connect(path, SOCK_SEQPACKET | SOCK_NONBLOCK, NULL);
    } else link->fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    return link->fd < 0 ? -1 : 0;
}

static int hid_write(const struct hid_link *link, const void *buf, size_t len)
{
    if (link->mock_sock) return base_packet_send(link->fd, buf, len, NULL, 0, MSG_DONTWAIT);
    ssize_t n;
    do n = write(link->fd, buf, len); while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    if ((size_t)n != len) { errno = EIO; return -1; }
    return 0;
}

static ssize_t hid_read(const struct hid_link *link, void *buf, size_t len)
{
    ssize_t n;
    if (link->mock_sock) n = base_packet_recv(link->fd, buf, len, NULL, 0, NULL, MSG_DONTWAIT);
    else do n = read(link->fd, buf, len); while (n < 0 && errno == EINTR);
    if (!n) { errno = ENODEV; return -1; }
    return n;
}

static int hid_send_io(const struct hid_link *link, uint8_t type, uint8_t rtype,
                       uint8_t *packet, uint16_t len)
{
    periph_put_be(packet, 2, link->slot);
    packet[2] = rtype;
    periph_put_be(packet + 3, 2, len);
    return link->send(link->ctx, type, packet, PERIPH_HID_IO_HDR_LEN + len);
}

struct periph_hid_export {
    struct hid_link link;
};

struct periph_hid_export *periph_hid_export_open(const struct periph_hid_dev *dev,
                                                 uint16_t slot,
                                                 int *poll_fd, periph_send_fn send_cb, void *send_ctx)
{
    if (!dev || !poll_fd || !send_cb || !memchr(dev->path, '\0', sizeof dev->path)) { errno = EINVAL; return NULL; }
    struct periph_hid_export *e = malloc(sizeof *e);
    if (!e) return NULL;
    e->link = (struct hid_link){ .fd = -1, .slot = slot, .send = send_cb, .ctx = send_ctx };
    if (hid_open(&e->link, dev->path, !dev->rdev_major) < 0) goto fail;
    if (dev->rdev_major) {
        struct hidraw_report_descriptor desc;
        if (hidraw_identity(e->link.fd, dev) < 0 || hidraw_descriptor(e->link.fd, &desc) < 0) goto fail;
        /* A hotplug can reuse the same minor between discovery and export. */
        if (desc.size != dev->rdesc_len || memcmp(desc.value, dev->rdesc, desc.size)) {
            errno = ENODEV;
            goto fail;
        }
    }
    *poll_fd = e->link.fd;
    return e;
fail:;
    int error = errno;
    periph_hid_export_close(e);
    errno = error;
    return NULL;
}

int periph_hid_export_poll(struct periph_hid_export *e)
{
    uint8_t packet[PERIPH_HID_IO_HDR_LEN + PERIPH_HID_DATA_MAX];
    for (unsigned i = 0; i < 16; i++) {
        ssize_t n = hid_read(&e->link, packet + PERIPH_HID_IO_HDR_LEN, PERIPH_HID_DATA_MAX);
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
        if (hid_send_io(&e->link, PERIPH_MSG_HID_INPUT, PERIPH_HID_RT_INPUT, packet, (uint16_t)n) < 0)
            return -1;
    }
    return 0;
}

static int hidraw_output(const struct hid_link *link, uint8_t rtype, const uint8_t *data, uint16_t len)
{
    if (link->mock_sock || rtype != PERIPH_HID_RT_FEATURE) return hid_write(link, data, len);
    uint8_t buf[PERIPH_HID_DATA_MAX];
    memcpy(buf, data, len);
    return ioctl(link->fd, HIDIOCSFEATURE(len), buf) < 0 ? -1 : 0;
}

int periph_hid_export_on_msg(struct periph_hid_export *e, uint8_t type,
                             const uint8_t *payload, uint32_t len)
{
    const struct hid_link *link = &e->link;
    if (!payload || len < 2 || periph_get_be(payload, 2) != link->slot) goto malformed;
    if (type == PERIPH_MSG_HID_OUTPUT) {
        if (len < PERIPH_HID_IO_HDR_LEN || payload[2] < PERIPH_HID_RT_INPUT ||
            payload[2] > PERIPH_HID_RT_FEATURE) goto malformed;
        uint16_t n = periph_get_be(payload + 3, 2);
        if (!n || n > PERIPH_HID_DATA_MAX || len != PERIPH_HID_IO_HDR_LEN + n) goto malformed;
        return hidraw_output(link, payload[2], payload + PERIPH_HID_IO_HDR_LEN, n);
    }
    int is_get = type == PERIPH_MSG_HID_GET_REPORT;
    if (!is_get && type != PERIPH_MSG_HID_SET_REPORT) goto malformed;
    uint32_t hdr = is_get ? PERIPH_HID_GET_HDR_LEN : PERIPH_HID_SET_HDR_LEN;
    if (len < hdr || payload[6] < PERIPH_HID_RT_INPUT || payload[6] > PERIPH_HID_RT_FEATURE) goto malformed;
    uint8_t rtype = payload[6], rnum = payload[7];
    uint16_t n = periph_get_be(payload + 8, 2), status = EIO;
    uint8_t reply[PERIPH_HID_GET_REPLY_HDR_LEN + PERIPH_HID_DATA_MAX];
    memcpy(reply, payload, 6); /* slot and request ID */
    if (is_get) {
        if (len != hdr || n > PERIPH_HID_DATA_MAX) goto malformed;
        uint8_t *data = reply + PERIPH_HID_GET_REPLY_HDR_LEN;
        int got = -1;
        if (n && link->mock_sock) {
            const uint8_t req[] = { MOCK_GET_REPORT, rtype, rnum };
            const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 200 };
            got = (int)base_packet_exchange(link->fd, req, sizeof req, -1, data, n, NULL, &deadline, BP_STRICT_CMSG);
        } else if (n) {
            unsigned long request = 0;
            switch (rtype) {
            case PERIPH_HID_RT_FEATURE: request = HIDIOCGFEATURE(n); break;
#ifdef HIDIOCGINPUT
            case PERIPH_HID_RT_INPUT: request = HIDIOCGINPUT(n); break;
#endif
#ifdef HIDIOCGOUTPUT
            case PERIPH_HID_RT_OUTPUT: request = HIDIOCGOUTPUT(n); break;
#endif
            }
            data[0] = rnum;
            if (request) got = ioctl(link->fd, request, data);
        }
        if (got > 0 && got <= n) status = 0;
        n = status ? 0 : (uint16_t)got; /* preserve all ioctl bytes, including report ID 0 */
        periph_put_be(reply + 8, 2, n);
    } else {
        if (!n || n > PERIPH_HID_DATA_MAX || len != hdr + n) goto malformed;
        const uint8_t *data = payload + hdr;
        if (link->mock_sock) {
            uint8_t req[3 + PERIPH_HID_DATA_MAX] = { MOCK_SET_REPORT, rtype, rnum };
            memcpy(req + 3, data, n);
            if (hid_write(link, req, 3u + n) >= 0) status = 0;
        } else if (rtype != PERIPH_HID_RT_INPUT && hidraw_output(link, rtype, data, n) >= 0) status = 0;
    }
    periph_put_be(reply + 6, 2, status);
    return link->send(link->ctx, is_get ? PERIPH_MSG_HID_GET_REPORT_REPLY : PERIPH_MSG_HID_SET_REPORT_REPLY,
                      reply, is_get ? PERIPH_HID_GET_REPLY_HDR_LEN + n : PERIPH_HID_SET_REPLY_HDR_LEN);
malformed:
    errno = EPROTO;
    return -1;
}

void periph_hid_export_close(struct periph_hid_export *e)
{
    if (!e) return;
    if (e->link.fd >= 0) close(e->link.fd);
    free(e);
}

struct hid_pending {
    uint32_t req_id, uhid_id;
    int is_get;
    int64_t deadline_ms;
};

struct periph_hid_import {
    struct hid_link link;
    uint8_t rdesc[PERIPH_HID_RDESC_MAX];
    uint16_t rdesc_len;
    int uses_report_ids;
    uint32_t next_req;
    struct hid_pending pending[8];
};

struct periph_hid_import *periph_hid_import_open(const struct periph_hid_dev *meta,
                                                 uint16_t slot,
                                                 int *poll_fd, periph_send_fn send_cb, void *send_ctx)
{
    struct periph_hid_info info;
    /* The descriptor alone decides: whatever the peer claims, only fields that
     * Linux hid-input maps to controller buttons and absolute axes pass. */
    if (!meta || !poll_fd || !send_cb || meta->rdesc_len > sizeof meta->rdesc ||
        periph_hid_classify(meta->rdesc, meta->rdesc_len, &info) < 0 ||
        !periph_hid_controller_allowed(&info, 1)) {
        errno = EINVAL;
        return NULL;
    }
    struct periph_hid_import *im = calloc(1, sizeof *im);
    if (!im) return NULL;
    im->link = (struct hid_link){ .fd = -1, .slot = slot, .send = send_cb, .ctx = send_ctx };
    memcpy(im->rdesc, meta->rdesc, meta->rdesc_len);
    im->rdesc_len = meta->rdesc_len;
    im->uses_report_ids = info.uses_report_ids;
    const char *path = getenv("LOCACHY_PERIPH_UHID_PATH");
    int override = path && *path;
    if (hid_open(&im->link, override ? path : "/dev/uhid", override) == 0) {
        /* A neutral identity, not the peer's: the bus, vendor and product
         * select kernel HID drivers and quirks (hid_match_device, hid_quirks)
         * and udev hwdb key remaps match them and the name (60-keyboard.hwdb,
         * evdev:input: and evdev:name:), any of which could turn a vetted
         * field into a key or a pointer. hid-generic binds any bus, so the
         * field policy above stays the whole of what the device can do. */
        struct uhid_event ev = { .type = UHID_CREATE2, .u.create2 = {
            .rd_size = meta->rdesc_len, .bus = BUS_VIRTUAL,
        } };
        base_copy_z((char *)ev.u.create2.name, sizeof ev.u.create2.name, "LOCachy shared controller");
        memcpy(ev.u.create2.rd_data, meta->rdesc, meta->rdesc_len);
        if (hid_write(&im->link, &ev, sizeof ev) == 0) {
            *poll_fd = im->link.fd;
            return im;
        }
    }
    int error = errno;
    if (im->link.fd >= 0) close(im->link.fd);
    free(im);
    errno = error;
    return NULL;
}

static int uhid_reply(const struct periph_hid_import *im, int is_get, uint32_t id,
                      uint16_t status, const uint8_t *data, uint16_t len)
{
    struct uhid_event ev = { .type = is_get ? UHID_GET_REPORT_REPLY : UHID_SET_REPORT_REPLY };
    if (is_get) {
        ev.u.get_report_reply.id = id;
        ev.u.get_report_reply.err = status;
        if (!status && len) { ev.u.get_report_reply.size = len; memcpy(ev.u.get_report_reply.data, data, len); }
    } else { ev.u.set_report_reply.id = id; ev.u.set_report_reply.err = status; }
    return hid_write(&im->link, &ev, sizeof ev);
}

static const uint8_t wire_rtypes[] = {
    [UHID_FEATURE_REPORT] = PERIPH_HID_RT_FEATURE,
    [UHID_OUTPUT_REPORT] = PERIPH_HID_RT_OUTPUT,
    [UHID_INPUT_REPORT] = PERIPH_HID_RT_INPUT,
};

int periph_hid_import_poll(struct periph_hid_import *im, int64_t now_ms)
{
    if (periph_hid_import_expire(im, now_ms, EIO) < 0) return -1;
    for (unsigned i = 0; i < 16; i++) {
        /* The UHID ABI specifies zero extension of events shorter than the full union. */
        struct uhid_event ev = {0};
        ssize_t n = hid_read(&im->link, &ev, sizeof ev);
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
        if ((size_t)n < sizeof ev.type) { errno = EPROTO; return -1; }
        switch (ev.type) {
        case UHID_OUTPUT: {
            uint16_t len = ev.u.output.size;
            uint8_t type = ev.u.output.rtype, rtype = type < sizeof wire_rtypes ? wire_rtypes[type] : 0;
            if (!rtype || !len || len > PERIPH_HID_DATA_MAX || len > sizeof ev.u.output.data) {
                errno = EPROTO;
                return -1;
            }
            uint8_t msg[PERIPH_HID_IO_HDR_LEN + PERIPH_HID_DATA_MAX];
            memcpy(msg + PERIPH_HID_IO_HDR_LEN, ev.u.output.data, len);
            if (hid_send_io(&im->link, PERIPH_MSG_HID_OUTPUT, rtype, msg, len) < 0) return -1;
            break;
        }
        case UHID_GET_REPORT:
        case UHID_SET_REPORT: {
            int is_get = ev.type == UHID_GET_REPORT, sent = 0;
            uint32_t id = is_get ? ev.u.get_report.id : ev.u.set_report.id;
            uint8_t type = is_get ? ev.u.get_report.rtype : ev.u.set_report.rtype;
            uint8_t rtype = type < sizeof wire_rtypes ? wire_rtypes[type] : 0;
            uint8_t rnum = is_get ? ev.u.get_report.rnum : ev.u.set_report.rnum;
            size_t len = is_get ? periph_hid_report_len(im->rdesc, im->rdesc_len, rtype, rnum) : ev.u.set_report.size;
            if (is_get) {
                /* Hidraw reserves byte zero even when the report has no numbered ID. */
                if (!len) len = 65;
                else if (!rnum && !im->uses_report_ids && len < PERIPH_HID_DATA_MAX) ++len;
                if (len > PERIPH_HID_DATA_MAX) len = PERIPH_HID_DATA_MAX;
            }
            if (rtype && len && len <= PERIPH_HID_DATA_MAX) {
                for (size_t k = 0; k < sizeof im->pending / sizeof im->pending[0]; k++) {
                    struct hid_pending *p = &im->pending[k];
                    if (p->req_id) continue;
                    if (!++im->next_req) ++im->next_req;
                    *p = (struct hid_pending){ im->next_req, id, is_get,
                        now_ms > INT64_MAX - 1500 ? INT64_MAX : now_ms + 1500 };
                    uint8_t msg[PERIPH_HID_SET_HDR_LEN + PERIPH_HID_DATA_MAX];
                    periph_put_be(msg, 2, im->link.slot);
                    periph_put_be(msg + 2, 4, p->req_id);
                    msg[6] = rtype;
                    msg[7] = rnum;
                    periph_put_be(msg + 8, 2, (uint16_t)len);
                    if (!is_get) memcpy(msg + PERIPH_HID_SET_HDR_LEN, ev.u.set_report.data, len);
                    if (im->link.send(im->link.ctx, is_get ? PERIPH_MSG_HID_GET_REPORT : PERIPH_MSG_HID_SET_REPORT,
                                      msg, is_get ? PERIPH_HID_GET_HDR_LEN : PERIPH_HID_SET_HDR_LEN + (uint32_t)len) == 0)
                        sent = 1;
                    else p->req_id = 0;
                    break;
                }
            }
            if (!sent && uhid_reply(im, is_get, id, EIO, NULL, 0) < 0) return -1;
            break;
        }
        default: break;
        }
    }
    return 0;
}

int periph_hid_import_expire(struct periph_hid_import *im, int64_t now_ms, uint16_t status)
{
    int rc = 0;
    for (size_t i = 0; i < sizeof im->pending / sizeof im->pending[0]; i++) {
        struct hid_pending *p = &im->pending[i];
        if (!p->req_id || now_ms < p->deadline_ms) continue;
        p->req_id = 0;
        if (uhid_reply(im, p->is_get, p->uhid_id, status, NULL, 0) < 0) rc = -1;
    }
    return rc;
}

int64_t periph_hid_import_deadline(const struct periph_hid_import *im)
{
    int64_t next = INT64_MAX;
    for (size_t i = 0; i < sizeof im->pending / sizeof im->pending[0]; i++) {
        const struct hid_pending *p = &im->pending[i];
        if (p->req_id && p->deadline_ms < next) next = p->deadline_ms;
    }
    return next;
}

int periph_hid_import_on_msg(struct periph_hid_import *im, uint8_t type,
                             const uint8_t *payload, uint32_t len)
{
    if (!payload || len < 2 || periph_get_be(payload, 2) != im->link.slot) goto malformed;
    if (type == PERIPH_MSG_HID_INPUT) {
        if (len < PERIPH_HID_IO_HDR_LEN || payload[2] != PERIPH_HID_RT_INPUT) goto malformed;
        uint16_t n = periph_get_be(payload + 3, 2);
        if (!n || n > PERIPH_HID_DATA_MAX || len != PERIPH_HID_IO_HDR_LEN + n) goto malformed;
        struct uhid_event ev = { .type = UHID_INPUT2 };
        ev.u.input2.size = n > UHID_DATA_MAX ? UHID_DATA_MAX : n;
        memcpy(ev.u.input2.data, payload + PERIPH_HID_IO_HDR_LEN, ev.u.input2.size);
        return hid_write(&im->link, &ev, sizeof ev);
    }
    int is_get = type == PERIPH_MSG_HID_GET_REPORT_REPLY;
    if (!is_get && type != PERIPH_MSG_HID_SET_REPORT_REPLY) goto malformed;
    uint32_t hdr = is_get ? PERIPH_HID_GET_REPLY_HDR_LEN : PERIPH_HID_SET_REPLY_HDR_LEN;
    if (len < hdr) goto malformed;
    uint16_t n = is_get ? periph_get_be(payload + 8, 2) : 0;
    if (n > PERIPH_HID_DATA_MAX || len != hdr + n || n > UHID_DATA_MAX) goto malformed;
    uint32_t req_id = periph_get_be(payload + 2, 4);
    if (!req_id) goto malformed;
    for (size_t i = 0; i < sizeof im->pending / sizeof im->pending[0]; i++) {
        struct hid_pending *p = &im->pending[i];
        if (p->req_id != req_id || p->is_get != is_get) continue;
        p->req_id = 0;
        return uhid_reply(im, is_get, p->uhid_id, periph_get_be(payload + 6, 2), payload + hdr, n);
    }
    return 0; /* A late reply after local expiry has no kernel request to complete. */
malformed:
    errno = EPROTO;
    return -1;
}

void periph_hid_import_close(struct periph_hid_import *im)
{
    if (!im) return;
    if (periph_hid_import_expire(im, INT64_MAX, ENODEV) < 0)
        say("periph-hid: ending pending UHID reports: %s", strerror(errno));
    /* Unregistering the input device releases every held key and button
     * (input_disconnect_device in drivers/input/input.c); closing the UHID
     * descriptor destroys the device as well if this write fails. */
    const struct uhid_event ev = { .type = UHID_DESTROY };
    if (hid_write(&im->link, &ev, sizeof ev) < 0)
        say("periph-hid: destroying UHID device: %s", strerror(errno));
    close(im->link.fd);
    free(im);
}
