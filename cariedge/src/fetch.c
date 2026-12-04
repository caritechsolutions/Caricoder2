/*
 * cariedge - a small HTTP/HTTPS client (one request per connection)
 */
#include "edge.h"

#include <errno.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

void buf_add(struct buf *b, const void *p, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 4096;
        while (c < b->len + n + 1) c *= 2;
        b->d = realloc(b->d, c); b->cap = c;
    }
    if (n) memcpy(b->d + b->len, p, n);
    b->len += n;
    b->d[b->len] = 0;
}
void buf_str(struct buf *b, const char *s) { buf_add(b, s, strlen(s)); }
void buf_printf(struct buf *b, const char *fmt, ...)
{
    char tmp[2048];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { buf_add(b, tmp, (size_t)n); return; }
    char *big = malloc((size_t)n + 1);
    va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
    buf_add(b, big, (size_t)n); free(big);
}
void buf_free(struct buf *b) { free(b->d); memset(b, 0, sizeof *b); }
int64_t now_ms(void) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }

static SSL_CTX *client_ctx(void)
{
    static SSL_CTX *ctx;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!ctx) {
        ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_default_verify_paths(ctx);
    }
    pthread_mutex_unlock(&mu);
    return ctx;
}

struct conn { int fd; SSL *ssl; };
static ssize_t c_read(struct conn *c, void *p, size_t n) { return c->ssl ? SSL_read(c->ssl, p, (int)n) : recv(c->fd, p, n, 0); }
static bool c_write(struct conn *c, const void *p, size_t n)
{
    const uint8_t *d = p;
    while (n) {
        ssize_t w = c->ssl ? SSL_write(c->ssl, d, (int)n) : send(c->fd, d, n, MSG_NOSIGNAL);
        if (w <= 0) return false;
        d += w; n -= (size_t)w;
    }
    return true;
}

/* A server named by its address on the local network (a VOD server beside the edge):
 * a certificate cannot name such an address, so there is nothing to check it against. */
static bool private_address(const char *host)
{
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) != 1) return false;
    uint32_t ip = ntohl(a.s_addr);
    return (ip >> 24) == 10 || (ip >> 24) == 127 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8;
}

int http_fetch(const char *url, const struct fetch_opts *o, struct buf *out, char *cache_ctl, size_t cc_len)
{
    bool tls = !strncmp(url, "https://", 8);
    if (!tls && strncmp(url, "http://", 7)) return -1;
    const char *h = url + (tls ? 8 : 7);
    const char *path = strchr(h, '/');
    char host[256], port[8];
    snprintf(host, sizeof host, "%.*s", (int)(path ? path - h : (long)strlen(h)), h);
    if (!path) path = "/";
    char *colon = strrchr(host, ':');
    if (colon) { snprintf(port, sizeof port, "%s", colon + 1); *colon = 0; } else snprintf(port, sizeof port, "%s", tls ? "443" : "80");
    if (cache_ctl && cc_len) cache_ctl[0] = 0;
    int timeout = o && o->timeout_s ? o->timeout_s : 10;

    struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return -1;
    struct conn c = { -1, NULL };
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        c.fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (c.fd < 0) continue;
        struct timeval tv = { timeout, 0 };
        setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(c.fd, a->ai_addr, a->ai_addrlen) == 0) break;
        close(c.fd); c.fd = -1;
    }
    freeaddrinfo(res);
    if (c.fd < 0) return -1;
    int status = -1;
    if (tls) {
        c.ssl = SSL_new(client_ctx());
        SSL_set_fd(c.ssl, c.fd);
        SSL_set_tlsext_host_name(c.ssl, host);
        if (g.verify && !private_address(host)) { SSL_set_verify(c.ssl, SSL_VERIFY_PEER, NULL); SSL_set1_host(c.ssl, host); }
        if (SSL_connect(c.ssl) != 1) goto done;
    }
    {
        struct buf rq = { 0 };
        const char *m = o && o->method ? o->method : "GET";
        buf_printf(&rq, "%s %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: cariedge/%s\r\nAccept: */*\r\nConnection: close\r\n", m, path, host,
                   colon ? ":" : "", colon ? port : "", CARIEDGE_VERSION);
        if (o && o->auth) buf_printf(&rq, "Authorization: %s\r\n", o->auth);
        if (o && o->body) buf_printf(&rq, "Content-Type: %s\r\nContent-Length: %zu\r\n", o->ctype ? o->ctype : "application/octet-stream", o->body_len);
        buf_str(&rq, "\r\n");
        bool ok = c_write(&c, rq.d, rq.len) && (!(o && o->body) || c_write(&c, o->body, o->body_len));
        buf_free(&rq);
        if (!ok) goto done;
    }
    {
        struct buf in = { 0 };
        char tmp[16384];
        char *hend = NULL;
        while (!hend) {
            ssize_t r = c_read(&c, tmp, sizeof tmp);
            if (r <= 0) break;
            buf_add(&in, tmp, (size_t)r);
            hend = strstr((char *)in.d, "\r\n\r\n");
            if (in.len > 65536 && !hend) break;
        }
        if (!hend) { buf_free(&in); goto done; }
        size_t hlen = (size_t)(hend - (char *)in.d) + 4;
        int st = 0;
        if (sscanf((char *)in.d, "HTTP/%*d.%*d %d", &st) != 1) { buf_free(&in); goto done; }
        long clen = -1; bool chunked = false;
        *hend = 0;
        for (char *l = strstr((char *)in.d, "\r\n"); l; l = strstr(l + 2, "\r\n")) {
            l += 2;
            if (!strncasecmp(l, "Content-Length:", 15)) clen = strtol(l + 15, NULL, 10);
            else if (!strncasecmp(l, "Transfer-Encoding:", 18)) {
                const char *e = strstr(l, "\r\n"), *k = strcasestr(l, "chunked");
                if (k && (!e || k < e)) chunked = true;
            }
            else if (cache_ctl && !strncasecmp(l, "Cache-Control:", 14)) {
                const char *v = l + 14; while (*v == ' ') v++;
                const char *e = strstr(v, "\r\n");
                snprintf(cache_ctl, cc_len, "%.*s", (int)(e ? e - v : (long)strlen(v)), v);
            }
            l -= 2;
        }
        struct buf body = { 0 };
        buf_add(&body, in.d + hlen, in.len - hlen);
        buf_free(&in);
        const size_t LIMIT = 64u << 20;
        while ((clen < 0 || body.len < (size_t)clen) && body.len < LIMIT) {
            ssize_t r = c_read(&c, tmp, sizeof tmp);
            if (r <= 0) break;
            buf_add(&body, tmp, (size_t)r);
            if (chunked && body.len >= 5 && !memcmp(body.d + body.len - 5, "0\r\n\r\n", 5)) break;
        }
        bool whole = clen < 0 || body.len >= (size_t)clen;
        if (chunked) {                                  /* undo the chunk framing */
            struct buf plain = { 0 };
            size_t p = 0; whole = false;
            while (p < body.len) {
                char *e = memmem(body.d + p, body.len - p, "\r\n", 2);
                if (!e) break;
                size_t sz = strtoul((char *)body.d + p, NULL, 16);
                p = (size_t)(e - (char *)body.d) + 2;
                if (sz == 0) { whole = true; break; }
                if (p + sz > body.len) break;
                buf_add(&plain, body.d + p, sz);
                p += sz + 2;
            }
            buf_free(&body); body = plain;
        } else if (clen >= 0 && body.len > (size_t)clen) body.len = (size_t)clen;
        if (whole) { buf_add(out, body.d, body.len); status = st; }
        buf_free(&body);
    }
done:
    if (c.ssl) { SSL_shutdown(c.ssl); SSL_free(c.ssl); }
    close(c.fd);
    return status;
}
