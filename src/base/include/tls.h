/* Shared OpenSSL helpers for TLS daemons and clients (CONFIG_OPENSSL). */
#ifndef LOCACHY_BASE_TLS_H
#define LOCACHY_BASE_TLS_H

#include <stddef.h>
#include <sys/types.h>

#ifdef CONFIG_OPENSSL
#include <openssl/ssl.h>
#endif

/* Keep the header usable without OpenSSL and with callers that include it later.
 * The following three exports are built only with CONFIG_OPENSSL. */
typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;

/* Server ALPN callback matching one wire-encoded { len, bytes... } entry in arg. */
int base_tls_alpn_select(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                         const unsigned char *in, unsigned int inlen, void *arg);
/* Optional ALPN list in wire format, in server preference order. With a list,
 * the server requires ALPN. Authentication is configured and checked by the caller. */
SSL_CTX *base_tls_ctx_new(int server, int min_ver, int max_ver, const unsigned char *alpn_wire, size_t alpn_len);
/* Done (1), retry (0, want is POLLIN or POLLOUT), or fatal (-1, reason if supplied). */
int base_tls_handshake_step(SSL *ssl, int server, short *want, const char **reason);

enum base_io_rc { BASE_IO_OK = 1, BASE_IO_AGAIN = 0, BASE_IO_ERR = -1, BASE_IO_EOF = -2, BASE_IO_LOST = -3 };
struct base_tls_io { int fd; void *ssl; short read_wait, write_wait; };
/* Nonblocking read or write; return a byte count, AGAIN, EOF (orderly close),
 * LOST (abrupt disconnect) or ERR. The fd must already be nonblocking for TLS.
 * Wait fields start at zero and
 * are set on retry; retry the same write buffer and length until it advances. */
ssize_t base_tls_io_rw(struct base_tls_io *io, void *buf, size_t len, int writing);
/* A write that waits to read, or a read that waits to write, comes before
 * anything else. A write that only waits for room does not stop reading: two
 * peers whose writes are both blocked would wait for each other for ever.
 * ssl_pending is optional and reports whether eligible reads can run now. */
short base_tls_io_poll(const struct base_tls_io *io, int want_read, int want_write, int *ssl_pending);

/* Four-byte BE payload length, followed by that many bytes. Zero-initialize
 * for each frame; size includes the header, and is zero until it is parsed. */
struct base_be_framer { size_t used, size; };
size_t base_be_frame_want(const struct base_be_framer *f);
/* Account for n bytes already read, up to frame_want; header points to the
 * saved four-byte prefix. 1 complete, 0 incomplete, -1 invalid length. */
int base_be_frame_take(struct base_be_framer *f, const void *header, size_t n, size_t min, size_t max);

struct base_tx_node {
    struct base_tx_node *next;
    size_t len, off;
    unsigned tag;
    unsigned char data[];
};
struct base_tx_queue { struct base_tx_node *head, *tail; size_t bytes, count; };
/* Copies prefix and payload into stable storage. The caller sets queue limits;
 * bytes counts full nodes (including partially sent ones). */
int base_tx_push(struct base_tx_queue *q, const void *prefix, size_t prefix_len,
                 const void *data, size_t len, unsigned tag);
/* The optional callback sees each completed node before it is freed. Returns
 * OK when drained, AGAIN when still pending, or a negative stream result. */
int base_tx_drain(struct base_tx_queue *q, struct base_tls_io *io,
                  void (*sent)(const struct base_tx_node *, void *), void *arg);
void base_tx_clear(struct base_tx_queue *q);

#endif
