/*
 * extdisplay's end of extdisplay-worker: local native-endian SOCK_SEQPACKET messages of one
 * fixed size, no pointers and no peer strings toward the frontend. Pictures
 * come as one sealed memfd per FRAME, mapped read-only after its size and
 * seals are checked. The frontend never passes descriptors to the worker.
 */
#ifndef LOCACHY_EXTDISPLAY_IPC_H
#define LOCACHY_EXTDISPLAY_IPC_H
#include <stdint.h>
#include <sys/types.h>

#ifdef EXTDISPLAY_WORKER_TEST_PATH
#define EXTDISPLAY_WORKER_PATH EXTDISPLAY_WORKER_TEST_PATH /* tests only; never chosen at run time */
#else
#define EXTDISPLAY_WORKER_PATH "/usr/local/lib/locachy/extdisplay-worker"
#endif
#define EXTDISPLAY_IPC_MAGIC 0x4c4b5631u
#define EXTDISPLAY_IPC_TEXT 1024u
#define EXTDISPLAY_IPC_FD 3        /* the worker's: this channel */
#define EXTDISPLAY_TRANSPORT_FD 4  /* the worker's: the paired stream */
#define EXTDISPLAY_RENDER_FD 5     /* optional DRM render node for VA-API (the only DRM fd the worker gets) */
#define EXTDISPLAY_CANCEL_WAIT_MS 150 /* session.h's owner waits 250 ms for the ACK */

enum extdisplay_ipc_op {
    /* frontend to worker */
    EXTDISPLAY_IPC_HELLO = 1,  /* text: the hello JSON */
    EXTDISPLAY_IPC_INPUT,      /* text: one input JSON; dropped unless the stream is active */
    EXTDISPLAY_IPC_STOP,       /* cancel to the peer, then exit */
    EXTDISPLAY_IPC_FRAME_ACK,  /* frame done; width: retired slot + 1 (1..3), 0, or EXTDISPLAY_DMABUF_RELEASE_ALL */
    EXTDISPLAY_IPC_CANCEL,     /* cancel to the peer now, answered by CANCELLED once written */
    EXTDISPLAY_IPC_DMABUF_OFF, /* frontend cannot import dma-bufs: send sealed memfd */
    EXTDISPLAY_IPC_REFRESH,          /* re-export the last dma-buf frame after VT/lease restore */
    EXTDISPLAY_IPC_CAPS_LOCK_TOGGLE, /* frontend to worker; no payload */
    EXTDISPLAY_IPC_INPUT_MOTION,    /* input JSON that may be shed under backpressure */
    /* worker to frontend */
    EXTDISPLAY_IPC_READY = 16,       /* width: decoders (1 H.264, 2 HEVC, 4 HW H.264, 8 HW HEVC420, 16 HW HEVC444) */
    EXTDISPLAY_IPC_ACTIVE,           /* streamConfig accepted, decoder open; width: negotiated EXTDISPLAY_INPUT_* */
    EXTDISPLAY_IPC_FRAME,            /* width, height, bytes; one memfd */
    EXTDISPLAY_IPC_UNAVAILABLE,
    EXTDISPLAY_IPC_FAILED,
    EXTDISPLAY_IPC_CANCELLED,        /* the cancel is in the transport */
    EXTDISPLAY_IPC_DMABUF,           /* width, height, text=extdisplay_dmabuf; 1..4 fds, or 0 fds for cached slot */
    EXTDISPLAY_IPC_CAPS_LOCK_STATE,  /* worker to frontend; width: absolute boolean (0 or 1), no fd */
    EXTDISPLAY_IPC_SCREEN_STATE,     /* worker to frontend; width: the sender's screen is on (1) or off (0), no fd */
    EXTDISPLAY_IPC_RELEASE,          /* peer released; no payload or fds. Drop with broker before stopping worker. */
};
#define EXTDISPLAY_DMABUF_MAX_PLANES 4u
#define EXTDISPLAY_DMABUF_SLOTS 3u
#define EXTDISPLAY_DMABUF_RELEASE_ALL 0xFFFFFFFFu
struct extdisplay_dmabuf {
    uint32_t fourcc;
    uint32_t num_planes;
    uint32_t num_objects;
    uint32_t slot;
    uint32_t generation;
    uint32_t object_index[EXTDISPLAY_DMABUF_MAX_PLANES];
    uint32_t pitches[EXTDISPLAY_DMABUF_MAX_PLANES];
    uint32_t offsets[EXTDISPLAY_DMABUF_MAX_PLANES];
    uint64_t modifiers[EXTDISPLAY_DMABUF_MAX_PLANES];
};
struct extdisplay_ipc {
    uint32_t magic, op, width, height;
    uint64_t bytes;
    uint32_t length, reserved;
    char text[EXTDISPLAY_IPC_TEXT];
};
/* transport: the broker's paired AF_UNIX stream (never a raw TCP socket). */
pid_t extdisplay_worker_spawn_hw(int transport, int render_fd, int *ipc);
int extdisplay_ipc_send(int fd, struct extdisplay_ipc *message);
/* One message with up to max_fds ancillary descriptors (*nfds set to count):
 * 0, or -1 (errno EAGAIN: nothing there; EPROTO: the worker failed). */
int extdisplay_ipc_recv_fds(int fd, struct extdisplay_ipc *message, int *fds, unsigned max_fds, unsigned *nfds);
void *extdisplay_frame_map(int fd, const struct extdisplay_ipc *message);
#endif
