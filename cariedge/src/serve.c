/*
 * cariedge - the HTTPS server viewers talk to
 *
 *   /t/TOKEN/NAME/live/master.m3u8        (and every address the packager has)
 *   /t/TOKEN/vod1_movie-4/master.m3u8     (a film or episode from VOD server 1)
 *   /health
 *
 * One thread per connection, connections kept open between requests.
 */
#include "edge.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "log.h"

/* ---- sessions: who is watching what ----------------------------------- */
#define SBUCKETS 16384
/* One entry per token in use. A player gets a new token whenever it moves between
 * live and replay or renews its address, so a new token from the same subscriber,
 * address and player takes the place of the older one instead of adding a viewer.
 * If the older token is still being used after that, it is a second device of the
 * same kind behind the same address, and it counts again. */
struct sess { struct sess *next; uint64_t id, who; int64_t last_ms, gone_ms; char ch[64]; char cc[4]; };
static struct sess *stab[SBUCKETS];
static pthread_mutex_t smu = PTHREAD_MUTEX_INITIALIZER;
#define SESSION_ALIVE_MS 30000
#define SESSION_LATE_MS  6000       /* requests already on their way when the player moved on */

static uint64_t mix(uint64_t h, const void *d, size_t n)
{
    for (const uint8_t *p = d; n--; p++) { h ^= *p; h *= 1099511628211ULL; }
    return h;
}

void session_touch(const struct token *t, uint64_t who, const char *channel, size_t bytes)
{
    __atomic_fetch_add(&g.bytes_out, bytes, __ATOMIC_RELAXED);
    if (!strcmp(t->scope, "*")) return;                 /* another edge, not a viewer */
    who = mix(who, &t->uid, sizeof t->uid);
    int64_t now = now_ms();
    pthread_mutex_lock(&smu);
    struct sess *s = stab[t->id % SBUCKETS];
    while (s && s->id != t->id) s = s->next;
    if (!s) {
        for (int i = 0; i < SBUCKETS; i++)
            for (struct sess *o = stab[i]; o; o = o->next)
                if (o->who == who && !o->gone_ms) o->gone_ms = now;
        s = calloc(1, sizeof *s);
        s->id = t->id;
        s->who = who;
        snprintf(s->cc, sizeof s->cc, "%s", t->cc);
        s->next = stab[t->id % SBUCKETS]; stab[t->id % SBUCKETS] = s;
    } else if (s->gone_ms && now - s->gone_ms > SESSION_LATE_MS) s->gone_ms = 0;
    snprintf(s->ch, sizeof s->ch, "%s", channel);
    s->last_ms = now;
    pthread_mutex_unlock(&smu);
}

/* recently asked for, by a viewer or by another edge on a viewer's behalf */
#define ACT 256
static struct { char ch[64]; int64_t last_ms; } act[ACT];
static pthread_mutex_t amu = PTHREAD_MUTEX_INITIALIZER;
static void channel_seen(const char *ch)
{
    int64_t now = now_ms();
    int slot = -1;
    pthread_mutex_lock(&amu);
    for (int i = 0; i < ACT; i++) {
        if (!strcmp(act[i].ch, ch)) { slot = i; break; }
        if (slot < 0 && (!act[i].ch[0] || now - act[i].last_ms > 600000)) slot = i;
    }
    if (slot >= 0) { snprintf(act[slot].ch, sizeof act[slot].ch, "%s", ch); act[slot].last_ms = now; }
    pthread_mutex_unlock(&amu);
}
bool channel_active(const char *ch)
{
    bool yes = false;
    int64_t now = now_ms();
    pthread_mutex_lock(&amu);
    for (int i = 0; i < ACT; i++) if (!strcmp(act[i].ch, ch) && now - act[i].last_ms < 120000) yes = true;
    pthread_mutex_unlock(&amu);
    return yes;
}

struct count { char k[64]; int n; };
static void bump(struct count *c, int *n, int max, const char *k)
{
    for (int i = 0; i < *n; i++) if (!strcmp(c[i].k, k)) { c[i].n++; return; }
    if (*n < max) { snprintf(c[*n].k, sizeof c[*n].k, "%s", k); c[(*n)++].n = 1; }
}
void sessions_json(struct buf *b)
{
    static struct count ch[512], cc[300];
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&one);
    int nch = 0, ncc = 0, total = 0;
    int64_t now = now_ms();
    pthread_mutex_lock(&smu);
    for (int i = 0; i < SBUCKETS; i++)
        for (struct sess **pp = &stab[i]; *pp; ) {
            struct sess *s = *pp;
            if (now - s->last_ms > SESSION_ALIVE_MS) { *pp = s->next; free(s); continue; }
            pp = &s->next;
            if (s->gone_ms) continue;
            total++; bump(ch, &nch, 512, s->ch); bump(cc, &ncc, 300, s->cc[0] ? s->cc : "XX");
        }
    pthread_mutex_unlock(&smu);
    buf_printf(b, "\"sessions\":%d,\"channels\":{", total);
    for (int i = 0; i < nch; i++) buf_printf(b, "%s\"%s\":%d", i ? "," : "", ch[i].k, ch[i].n);
    buf_str(b, "},\"countries\":{");
    for (int i = 0; i < ncc; i++) buf_printf(b, "%s\"%s\":%d", i ? "," : "", cc[i].k, cc[i].n);
    buf_str(b, "}");
    pthread_mutex_unlock(&one);
}

/* ---- TLS -------------------------------------------------------------- */
static SSL_CTX *srv_ctx;
static pthread_rwlock_t ctx_lock = PTHREAD_RWLOCK_INITIALIZER;
static char cert_sha[65] = "";

void cert_fingerprint(char out[65])
{
    pthread_rwlock_rdlock(&ctx_lock);
    memcpy(out, cert_sha, 65);
    pthread_rwlock_unlock(&ctx_lock);
}

/* Until a certificate arrives, a self-signed one: enough to start and to test. */
static bool self_signed(SSL_CTX *ctx)
{
    EVP_PKEY *k = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
    X509 *x = X509_new();
    if (!k || !x) return false;
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 3650L * 86400);
    X509_set_pubkey(x, k);
    X509_NAME *n = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC, (const unsigned char *)"cariedge (self-signed)", -1, -1, 0);
    X509_set_issuer_name(x, n);
    bool ok = X509_sign(x, k, EVP_sha256()) > 0 && SSL_CTX_use_certificate(ctx, x) == 1 && SSL_CTX_use_PrivateKey(ctx, k) == 1;
    X509_free(x); EVP_PKEY_free(k);
    return ok;
}

bool tls_reload(char *err, size_t errlen)
{
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_SERVER);
    char sha[65] = "self-signed";
    struct stat st;
    if (g.cert_file[0] && stat(g.cert_file, &st) == 0 && stat(g.key_file, &st) == 0) {
        if (SSL_CTX_use_certificate_chain_file(ctx, g.cert_file) != 1 || SSL_CTX_use_PrivateKey_file(ctx, g.key_file, SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(ctx) != 1) {
            snprintf(err, errlen, "the certificate in %s and the key in %s cannot be used", g.cert_file, g.key_file);
            SSL_CTX_free(ctx);
            return false;
        }
        FILE *f = fopen(g.cert_file, "rb");
        if (f) {
            char *d = malloc((size_t)st.st_size + 65536);
            size_t n = fread(d, 1, 65536, f);
            fclose(f);
            sha256_hex(d, n, sha);
            free(d);
        }
    } else if (!self_signed(ctx)) {
        snprintf(err, errlen, "cannot make a certificate");
        SSL_CTX_free(ctx);
        return false;
    }
    pthread_rwlock_wrlock(&ctx_lock);
    SSL_CTX *old = srv_ctx;
    srv_ctx = ctx;
    memcpy(cert_sha, sha, 65);
    pthread_rwlock_unlock(&ctx_lock);
    if (old) SSL_CTX_free(old);       /* connections made with it keep it alive until they close */
    return true;
}

/* ---- one connection --------------------------------------------------- */
static bool s_write(SSL *ssl, const void *p, size_t n)
{
    const uint8_t *d = p;
    while (n) {
        int w = SSL_write(ssl, d, n > 65536 ? 65536 : (int)n);
        if (w <= 0) return false;
        d += w; n -= (size_t)w;
    }
    return true;
}

static bool respond(SSL *ssl, bool head, int status, const char *type, const char *cache, const void *body, size_t len, bool keep)
{
    char h[640];
    const char *text = status == 200 ? "OK" : status == 204 ? "No Content" : status == 403 ? "Forbidden" : status == 404 ? "Not Found" :
                       status == 405 ? "Method Not Allowed" : status == 503 ? "Service Unavailable" : status == 502 ? "Bad Gateway" : "Error";
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: %s\r\n"
                     "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Range, Content-Type\r\nServer: cariedge\r\nConnection: %s\r\n\r\n",
                     status, text, type, len, cache, keep ? "keep-alive" : "close");
    if (!s_write(ssl, h, (size_t)n)) return false;
    if (len && !head && !s_write(ssl, body, len)) return false;
    return true;
}
static bool say(SSL *ssl, bool head, int status, const char *text, bool keep)
{
    return respond(ssl, head, status, "text/plain", "no-store", text, strlen(text), keep);
}

static bool safe_rel(const char *s)
{
    if (!*s || strstr(s, "..") || strstr(s, "//")) return false;
    for (const char *p = s; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.' && *p != '/') return false;
    return true;
}

/* Returns false when the connection should close. */
static bool handle(SSL *ssl, uint64_t who, char *req, size_t hlen, size_t have)
{
    const char *ua = strcasestr(req, "\r\nUser-Agent:");
    if (ua && (size_t)(ua - req) < hlen) who = mix(who, ua + 13, strcspn(ua + 13, "\r"));

    char method[8] = "", path[1500] = "";
    if (sscanf(req, "%7s %1499s", method, path) != 2) return false;
    bool head = !strcmp(method, "HEAD");
    char *q = strchr(path, '?');
    if (q) *q = 0;
    __atomic_fetch_add(&g.requests, 1, __ATOMIC_RELAXED);
    if (!strcmp(method, "OPTIONS")) return respond(ssl, true, 204, "text/plain", "max-age=86400", "", 0, true);
    if (!strcmp(path, "/health")) return say(ssl, head, 200, "ok\n", true);
    if (strncmp(path, "/t/", 3)) return say(ssl, head, 404, "not found\n", true);

    char *tok = path + 3, *name = strchr(tok, '/');
    if (!name) return say(ssl, head, 404, "not found\n", true);
    *name++ = 0;
    char *rest = strchr(name, '/');
    struct token t; const char *why;

    /* one edge telling another what the packager has just written */
    if (!strcmp(name, "_announce") && !strcmp(method, "POST")) {
        if (token_check(tok, NULL, &t, &why) != 0 || strcmp(t.scope, "*")) return say(ssl, head, 403, "token\n", false);
        long clen = 0;
        const char *cl = strcasestr(req, "\r\nContent-Length:");
        if (cl) clen = strtol(cl + 17, NULL, 10);
        if (clen <= 0 || clen > 65536) return say(ssl, head, 404, "nothing\n", false);
        char *body = malloc((size_t)clen + 1);
        size_t got = have - hlen;
        if (got > (size_t)clen) got = (size_t)clen;
        memcpy(body, req + hlen, got);
        while (got < (size_t)clen) { int r = SSL_read(ssl, body + got, (int)((size_t)clen - got)); if (r <= 0) break; got += (size_t)r; }
        body[got] = 0;
        if (got == (size_t)clen) announce(body, got);
        free(body);
        return say(ssl, head, 200, "ok\n", false);
    }
    if (strcmp(method, "GET") && !head) return say(ssl, head, 405, "GET only\n", true);
    if (!rest || !*name) return say(ssl, head, 404, "not found\n", true);
    *rest++ = 0;
    if (token_check(tok, name, &t, &why) != 0) {
        __atomic_fetch_add(&g.denied, 1, __ATOMIC_RELAXED);
        char msg[64];
        snprintf(msg, sizeof msg, "token: %s\n", why);
        return say(ssl, head, 403, msg, true);
    }
    char rel[1400];
    snprintf(rel, sizeof rel, "%s/%s", name, rest);
    if (!safe_rel(rel)) return say(ssl, head, 404, "not found\n", true);
    bool film = vod_name(name, NULL, NULL);
    if (!film) channel_seen(name);

    size_t n = strlen(rest);
    struct blob b; bool hit = false; int st;
    const char *type; char cache[64];
    if (film) {
        /* a film or an episode: one folder of playlists, .ts segments and subtitles, and its key */
        bool flat = !strchr(rest, '/');
        if (flat && n > 3 && !strcmp(rest + n - 3, ".ts")) {
            st = cache_chunk(rel, &b, &hit);
            type = "video/mp2t";
            snprintf(cache, sizeof cache, "private, max-age=86400, immutable");
        } else if (flat && n > 4 && !strcmp(rest + n - 4, ".vtt")) {
            st = cache_chunk(rel, &b, &hit);
            type = "text/vtt; charset=utf-8";
            snprintf(cache, sizeof cache, "private, max-age=3600");
        } else if (!strncmp(rest, "k/", 2) && n > 6 && !strcmp(rest + n - 4, ".key") && !strchr(rest + 2, '/')) {
            char id[64];
            snprintf(id, sizeof id, "%.*s", (int)(n - 6), rest + 2);
            if (!vod_key_known(name, id)) return say(ssl, head, 404, "not found\n", true);
            st = cache_small(rel, &b, &hit, true);
            type = "application/octet-stream";
            snprintf(cache, sizeof cache, "private, no-store");
        } else if (flat && n > 5 && !strcmp(rest + n - 5, ".m3u8")) {
            st = cache_small(rel, &b, &hit, false);
            type = "application/vnd.apple.mpegurl";
            snprintf(cache, sizeof cache, "private, max-age=%d", b.max_age > 0 ? b.max_age : 1);
        } else return say(ssl, head, 404, "not found\n", true);
    } else if (!strncmp(rest, "c/", 2) && n > 6 && (!strcmp(rest + n - 4, ".m4s") || !strcmp(rest + n - 4, ".mp4"))) {
        st = cache_chunk(rel, &b, &hit);
        type = "video/mp4";
        snprintf(cache, sizeof cache, "private, max-age=%d, immutable", g.keep_hours * 3600);
    } else if (!strncmp(rest, "k/", 2) && n > 6 && !strcmp(rest + n - 4, ".key")) {
        st = cache_small(rel, &b, &hit, true);
        type = "application/octet-stream";
        snprintf(cache, sizeof cache, "private, no-store");
    } else if (n > 5 && !strcmp(rest + n - 5, ".m3u8")) {
        st = cache_small(rel, &b, &hit, false);
        type = "application/vnd.apple.mpegurl";
        snprintf(cache, sizeof cache, "private, max-age=%d", b.max_age > 0 ? b.max_age : 1);
    } else return say(ssl, head, 404, "not found\n", true);
    __atomic_fetch_add(hit ? &g.hits : &g.misses, 1, __ATOMIC_RELAXED);
    bool ok;
    if (st == 200) {
        ok = respond(ssl, head, 200, type, cache, b.d, b.len, true);
        session_touch(&t, who, name, head ? 0 : b.len);
    } else ok = say(ssl, head, st == 404 ? 404 : (st == 503 ? 503 : 502), st == 404 ? "not found\n" : "the stream is not reachable right now\n", true);
    free(b.d);
    return ok;
}

static void *conn_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    pthread_rwlock_rdlock(&ctx_lock);
    SSL *ssl = SSL_new(srv_ctx);
    pthread_rwlock_unlock(&ctx_lock);
    SSL_set_fd(ssl, fd);
    uint64_t who = 1469598103934665603ULL;
    struct sockaddr_storage pa; socklen_t pl = sizeof pa;
    if (getpeername(fd, (struct sockaddr *)&pa, &pl) == 0) {
        if (pa.ss_family == AF_INET) who = mix(who, &((struct sockaddr_in *)&pa)->sin_addr, 4);
        else if (pa.ss_family == AF_INET6) who = mix(who, &((struct sockaddr_in6 *)&pa)->sin6_addr, 16);
    }
    if (SSL_accept(ssl) == 1) {
        char *buf = malloc(16385);
        size_t have = 0;
        for (;;) {
            char *end = NULL;
            while (!(have && (buf[have] = 0, end = strstr(buf, "\r\n\r\n")))) {
                if (have >= 16384) goto out;
                int r = SSL_read(ssl, buf + have, (int)(16384 - have));
                if (r <= 0) goto out;
                have += (size_t)r;
            }
            size_t hlen = (size_t)(end - buf) + 4;
            bool is_post = !strncmp(buf, "POST", 4);
            if (!handle(ssl, who, buf, hlen, have) || is_post || g.stop) break;
            memmove(buf, buf + hlen, have - hlen);
            have -= hlen;
        }
out:
        free(buf);
        SSL_shutdown(ssl);
    }
    SSL_free(ssl);
    close(fd);
    __atomic_fetch_sub(&g.connections, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void *accept_thread(void *arg)
{
    int ls = (int)(intptr_t)arg;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    while (!g.stop) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) { if (errno != EINTR && errno != EAGAIN) usleep(10000); continue; }
        if (__atomic_load_n(&g.connections, __ATOMIC_RELAXED) >= g.max_conn) { close(fd); continue; }
        struct timeval tv = { 30, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        __atomic_fetch_add(&g.connections, 1, __ATOMIC_RELAXED);
        pthread_t th;
        if (pthread_create(&th, &at, conn_thread, (void *)(intptr_t)fd) != 0) { close(fd); __atomic_fetch_sub(&g.connections, 1, __ATOMIC_RELAXED); }
    }
    return NULL;
}

int serve_start(char *err, size_t errlen)
{
    if (!tls_reload(err, errlen)) return -1;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g.port) };
    inet_pton(AF_INET, g.bind[0] ? g.bind : "0.0.0.0", &a.sin_addr);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 1024) != 0) {
        snprintf(err, errlen, "port %d: %s", g.port, strerror(errno));
        close(ls);
        return -1;
    }
    pthread_t th;
    pthread_create(&th, NULL, accept_thread, (void *)(intptr_t)ls);
    pthread_detach(th);
    return 0;
}
