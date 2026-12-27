#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "tls.h"

#ifdef CONFIG_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>

static CRYPTO_ONCE alpn_once = CRYPTO_ONCE_STATIC_INIT;
static int alpn_index = -1;

static void tls_alpn_free(void *parent, void *ptr, CRYPTO_EX_DATA *ad, int idx, long argl, void *argp)
{
    (void)parent; (void)ad; (void)idx; (void)argl; (void)argp;
    free(ptr);
}

static void tls_alpn_init(void)
{
    alpn_index = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, tls_alpn_free);
}

static int tls_alpn_list(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                         const unsigned char *in, unsigned int inlen, void *arg)
{
    unsigned char *wire = arg;
    for (; *wire; wire += 1u + *wire)
        if (base_tls_alpn_select(ssl, out, outlen, in, inlen, wire) == SSL_TLSEXT_ERR_OK)
            return SSL_TLSEXT_ERR_OK;
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

static int tls_require_alpn(SSL *ssl, int *alert, void *arg)
{
    (void)arg;
    if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, NULL, NULL))
        return SSL_CLIENT_HELLO_SUCCESS;
    *alert = SSL_AD_NO_APPLICATION_PROTOCOL;
    return SSL_CLIENT_HELLO_ERROR;
}

SSL_CTX *base_tls_ctx_new(int server, int min_ver, int max_ver, const unsigned char *alpn_wire, size_t alpn_len)
{
    if ((!alpn_wire && alpn_len) || alpn_len > UINT16_MAX - 2) { errno = EINVAL; return NULL; }
    for (size_t i = 0; i < alpn_len;) {
        size_t n = alpn_wire[i++];
        if (!n || n > alpn_len - i) { errno = EINVAL; return NULL; }
        i += n;
    }
    SSL_CTX *ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE);
    if (!SSL_CTX_set_min_proto_version(ctx, min_ver) || !SSL_CTX_set_max_proto_version(ctx, max_ver) ||
        !SSL_CTX_set_num_tickets(ctx, 0)) goto fail;
    if (alpn_len && server) {
        if (!CRYPTO_THREAD_run_once(&alpn_once, tls_alpn_init) || alpn_index < 0) goto fail;
        unsigned char *copy = malloc(alpn_len + 1);
        if (!copy) goto fail;
        memcpy(copy, alpn_wire, alpn_len);
        copy[alpn_len] = 0;
        if (!SSL_CTX_set_ex_data(ctx, alpn_index, copy)) { free(copy); goto fail; }
        SSL_CTX_set_client_hello_cb(ctx, tls_require_alpn, NULL);
        SSL_CTX_set_alpn_select_cb(ctx, tls_alpn_list, copy);
    } else if (alpn_len && SSL_CTX_set_alpn_protos(ctx, alpn_wire, (unsigned)alpn_len)) goto fail;
    return ctx;
fail:
    SSL_CTX_free(ctx);
    return NULL;
}

static short tls_wait(int error)
{
    return error == SSL_ERROR_WANT_READ ? POLLIN : error == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
}

int base_tls_handshake_step(SSL *ssl, int server, short *want, const char **reason)
{
    if (want) *want = 0;
    if (reason) *reason = NULL;
    ERR_clear_error();
    errno = 0;
    int rc = server ? SSL_accept(ssl) : SSL_connect(ssl);
    if (rc == 1) return BASE_IO_OK;
    short wait = tls_wait(SSL_get_error(ssl, rc));
    if (wait) { if (want) *want = wait; return BASE_IO_AGAIN; }
    if (reason) {
        *reason = ERR_reason_error_string(ERR_peek_last_error());
        if (!*reason) *reason = "transport error during TLS handshake";
    }
    return BASE_IO_ERR;
}
#endif

ssize_t base_tls_io_rw(struct base_tls_io *io, void *buf, size_t len, int writing)
{
    short *wait = writing ? &io->write_wait : &io->read_wait;
    if (!buf || !len || len > SSIZE_MAX) { errno = EINVAL; return BASE_IO_ERR; }
    *wait = 0;
    if (io->ssl) {
#ifdef CONFIG_OPENSSL
        size_t done = 0;
        ERR_clear_error();
        errno = 0;
        int rc = writing ? SSL_write_ex(io->ssl, buf, len, &done) : SSL_read_ex(io->ssl, buf, len, &done);
        if (rc == 1) return (ssize_t)done;
        int e = SSL_get_error(io->ssl, rc);
        if ((*wait = tls_wait(e))) return BASE_IO_AGAIN;
        unsigned long error = ERR_peek_last_error();
        if (e == SSL_ERROR_ZERO_RETURN && (SSL_get_shutdown(io->ssl) & SSL_RECEIVED_SHUTDOWN)) return BASE_IO_EOF;
        if ((e == SSL_ERROR_SYSCALL && (!errno || errno == EPIPE || errno == ECONNRESET || (!writing && errno == ETIMEDOUT))) ||
            (e == SSL_ERROR_SSL && ERR_GET_LIB(error) == ERR_LIB_SSL &&
             ERR_GET_REASON(error) == SSL_R_UNEXPECTED_EOF_WHILE_READING)) {
            if (!errno) errno = ECONNRESET;
            return BASE_IO_LOST;
        }
        if (!errno) errno = EPROTO;
#else
        errno = ENOTSUP;
#endif
        return BASE_IO_ERR;
    }
    ssize_t n;
    do n = writing ? send(io->fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT) : recv(io->fd, buf, len, MSG_DONTWAIT);
    while (n < 0 && errno == EINTR);
    if (n > 0) return n;
    if (n == 0) return BASE_IO_EOF;
    if (errno == EPIPE || errno == ECONNRESET) return BASE_IO_LOST;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        *wait = writing ? POLLOUT : POLLIN;
        return BASE_IO_AGAIN;
    }
    return BASE_IO_ERR;
}

short base_tls_io_poll(const struct base_tls_io *io, int want_read, int want_write, int *ssl_pending)
{
    if (ssl_pending) *ssl_pending = 0;
    if (io->ssl) {
        if (io->write_wait == POLLIN) return POLLIN;
        if (io->read_wait == POLLOUT) return POLLOUT;
#ifdef CONFIG_OPENSSL
        if (want_read && ssl_pending) *ssl_pending = SSL_pending(io->ssl) > 0;
#endif
    }
    return (want_read ? POLLIN : 0) | (want_write ? POLLOUT : 0);
}

size_t base_be_frame_want(const struct base_be_framer *f)
{
    size_t total = f->size ? f->size : sizeof(uint32_t);
    return total >= f->used ? total - f->used : 0;
}

int base_be_frame_take(struct base_be_framer *f, const void *header, size_t n, size_t min, size_t max)
{
    if (n > base_be_frame_want(f)) { errno = EINVAL; return -1; }
    f->used += n;
    if (!f->size && f->used == sizeof(uint32_t)) {
        uint32_t wire;
        memcpy(&wire, header, sizeof wire);
        size_t len = ntohl(wire);
        if (len < min || len > max || len > SIZE_MAX - sizeof wire) { errno = EMSGSIZE; return -1; }
        f->size = sizeof wire + len;
    }
    return f->size && f->used == f->size;
}

int base_tx_push(struct base_tx_queue *q, const void *prefix, size_t prefix_len,
                 const void *data, size_t len, unsigned tag)
{
    if ((prefix_len && !prefix) || (len && !data) || (!prefix_len && !len)) { errno = EINVAL; return -1; }
    if (prefix_len > SIZE_MAX - len || prefix_len + len > (size_t)SSIZE_MAX ||
        prefix_len + len > SIZE_MAX - sizeof(struct base_tx_node) || prefix_len + len > SIZE_MAX - q->bytes) {
        errno = EOVERFLOW;
        return -1;
    }
    size_t total = prefix_len + len;
    struct base_tx_node *node = malloc(sizeof *node + total);
    if (!node) return -1;
    *node = (struct base_tx_node){ .len = total, .tag = tag };
    if (prefix_len) memcpy(node->data, prefix, prefix_len);
    if (len) memcpy(node->data + prefix_len, data, len);
    if (q->tail) q->tail->next = node;
    else q->head = node;
    q->tail = node;
    q->bytes += total;
    q->count++;
    return 0;
}

int base_tx_drain(struct base_tx_queue *q, struct base_tls_io *io,
                  void (*sent)(const struct base_tx_node *, void *), void *arg)
{
    while (q->head) {
        struct base_tx_node *node = q->head;
        ssize_t n = base_tls_io_rw(io, node->data + node->off, node->len - node->off, 1);
        if (n <= 0) return (int)n;
        if ((node->off += (size_t)n) != node->len) continue;
        if (!(q->head = node->next)) q->tail = NULL;
        q->bytes -= node->len;
        q->count--;
        if (sent) sent(node, arg);
        free(node);
    }
    return BASE_IO_OK;
}

void base_tx_clear(struct base_tx_queue *q)
{
    while (q->head) {
        struct base_tx_node *node = q->head;
        q->head = node->next;
        free(node);
    }
    *q = (struct base_tx_queue){0};
}
