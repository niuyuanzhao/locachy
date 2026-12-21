/* Shared OpenSSL helpers for TLS daemons and clients (CONFIG_OPENSSL). */
#ifndef LOCACHY_BASE_TLS_H
#define LOCACHY_BASE_TLS_H

#include <openssl/ssl.h>

/* Server ALPN callback matching one wire-encoded { len, bytes... } entry in arg. */
int base_tls_alpn_select(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                         const unsigned char *in, unsigned int inlen, void *arg);

#endif
