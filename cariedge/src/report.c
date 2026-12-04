/*
 * cariedge - talking to the middleware, announcements, and the status port
 */
#include "edge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "http.h"
#include "json.h"
#include "log.h"

/* ---- the middleware --------------------------------------------------- */
static int unhex(const char *s, uint8_t *out, int max)
{
    int n = 0;
    for (; s[0] && s[1] && n < max; s += 2) { unsigned v; if (sscanf(s, "%2x", &v) != 1) return 0; out[n++] = (uint8_t)v; }
    return n;
}

static bool write_private(const char *path, const char *text)
{
    char tmp[500];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    chmod(tmp, 0600);
    bool ok = fwrite(text, 1, strlen(text), f) == strlen(text);
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return false; }
    return true;
}

static void take_reply(const char *text)
{
    struct json_doc *d = malloc(sizeof *d);
    char err[128];
    if (json_parse(d, text, err, sizeof err) < 0) { snprintf(g.report_note, sizeof g.report_note, "the middleware's answer was not understood: %s", err); free(d); return; }
    struct sign_key keys[MAX_KEYS]; int nk = 0;
    int a = json_get(d, 0, "keys");
    for (int i = a >= 0 ? d->node[a].first_child : -1; i >= 0 && nk < MAX_KEYS; i = d->node[i].next) {
        const char *kid = json_get_str(d, i, "kid", ""), *key = json_get_str(d, i, "key", "");
        if (!*kid || strlen(kid) >= sizeof keys[nk].kid) continue;
        snprintf(keys[nk].kid, sizeof keys[nk].kid, "%s", kid);
        keys[nk].len = unhex(key, keys[nk].key, sizeof keys[nk].key);
        if (keys[nk].len >= 16) nk++;
    }
    pthread_rwlock_wrlock(&g.lock);
    if (nk) { memcpy(g.keys, keys, sizeof keys); g.n_keys = nk; }
    g.n_revoked = 0;
    a = json_get(d, 0, "revoked");
    for (int i = a >= 0 ? d->node[a].first_child : -1; i >= 0 && g.n_revoked < MAX_REVOKED; i = d->node[i].next)
        g.revoked[g.n_revoked++] = (struct revoked){ (long long)json_get_num(d, i, "uid", 0), (int64_t)json_get_num(d, i, "before", 0) };
    snprintf(g.parent, sizeof g.parent, "%s", json_get_str(d, 0, "parent", ""));
    g.n_children = 0;
    a = json_get(d, 0, "children");
    for (int i = a >= 0 ? d->node[a].first_child : -1; i >= 0 && g.n_children < MAX_CHILDREN; i = d->node[i].next)
        if (d->node[i].type == JSON_STRING) snprintf(g.children[g.n_children++], sizeof g.children[0], "%s", d->node[i].str);
    g.n_vod = 0;
    a = json_get(d, 0, "vod");
    for (int i = a >= 0 ? d->node[a].first_child : -1; i >= 0 && g.n_vod < MAX_VOD; i = d->node[i].next) {
        const char *u = json_get_str(d, i, "url", "");
        size_t ul = strlen(u);
        while (ul && u[ul - 1] == '/') ul--;
        if ((strncmp(u, "http://", 7) && strncmp(u, "https://", 8)) || ul >= sizeof g.vod[0].url) continue;
        g.vod[g.n_vod].id = (int)json_get_num(d, i, "id", 0);
        snprintf(g.vod[g.n_vod++].url, sizeof g.vod[0].url, "%.*s", (int)ul, u);
    }
    int iv = (int)json_get_num(d, 0, "interval", 10);
    g.report_s = iv < 2 ? 2 : iv > 120 ? 120 : iv;
    pthread_rwlock_unlock(&g.lock);

    int c = json_get(d, 0, "cert");
    if (c >= 0 && g.cert_file[0]) {
        const char *chain = json_get_str(d, c, "fullchain", ""), *key = json_get_str(d, c, "privkey", "");
        if (strstr(chain, "BEGIN CERTIFICATE") && strstr(key, "PRIVATE KEY")) {
            char e2[300];
            if (write_private(g.key_file, key) && write_private(g.cert_file, chain) && tls_reload(e2, sizeof e2))
                log_info("a new certificate was installed");
            else log_err("the certificate from the middleware could not be installed");
        }
    }
    snprintf(g.report_note, sizeof g.report_note, "%s", json_get_str(d, 0, "note", ""));
    free(d);
}

static void status_json(struct buf *b, bool for_middleware)
{
    char sha[65];
    cert_fingerprint(sha);
    struct statvfs sv; unsigned long long total = 0, avail = 0;
    if (statvfs(g.cache_dir, &sv) == 0) { total = (unsigned long long)sv.f_blocks * sv.f_frsize; avail = (unsigned long long)sv.f_bavail * sv.f_frsize; }
    buf_printf(b, "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"uptime\":%lld,\"connections\":%d,\"mbps\":%.2f,"
               "\"requests\":%llu,\"hits\":%llu,\"misses\":%llu,\"upstream_fetches\":%llu,\"upstream_errors\":%llu,\"denied\":%llu,"
               "\"prefetched\":%llu,\"cache_bytes\":%llu,\"cache_files\":%ld,\"cache_limit_bytes\":%.0f,\"disk_total_bytes\":%llu,"
               "\"disk_free_bytes\":%llu,\"cert_sha\":\"%s\",\"port\":%d,",
               g.edge_id, g.name, CARIEDGE_VERSION, (long long)((now_ms() - g.started_ms) / 1000), g.connections, g.mbps,
               (unsigned long long)g.requests, (unsigned long long)g.hits, (unsigned long long)g.misses,
               (unsigned long long)g.upstream_fetches, (unsigned long long)g.upstream_errors, (unsigned long long)g.denied,
               (unsigned long long)g.prefetched, (unsigned long long)g.cache_bytes, g.cache_files, g.cache_gb * 1e9, total, avail, sha, g.port);
    sessions_json(b);
    if (!for_middleware) {
        pthread_rwlock_rdlock(&g.lock);
        buf_str(b, ",\"vod\":[");
        for (int i = 0; i < g.n_vod; i++) buf_printf(b, "%s\"%s\"", i ? "," : "", (g.origin[0] || !g.parent[0]) ? g.vod[i].url : g.parent);
        buf_str(b, "]");
        buf_printf(b, ",\"upstream\":\"%s\",\"middleware\":\"%s\",\"keys\":%d,\"children\":%d,\"middleware_seconds_ago\":%lld,\"note\":\"%s\"",
                   g.origin[0] ? g.origin : (g.parent[0] ? g.parent : ""), g.middleware, g.n_keys, g.n_children,
                   g.last_report_ok_ms ? (long long)((now_ms() - g.last_report_ok_ms) / 1000) : -1LL, g.report_note);
        pthread_rwlock_unlock(&g.lock);
    }
    buf_str(b, "}");
}

void *report_thread(void *arg)
{
    (void)arg;
    uint64_t last_bytes = 0; int64_t last_ms = now_ms(), last_sweep = 0;
    while (!g.stop) {
        int64_t now = now_ms();
        uint64_t bytes = __atomic_load_n(&g.bytes_out, __ATOMIC_RELAXED);
        if (now > last_ms) g.mbps = (double)(bytes - last_bytes) * 8.0 / 1e6 / ((double)(now - last_ms) / 1000.0);
        last_bytes = bytes; last_ms = now;
        if (now - last_sweep > g.sweep_s * 1000LL) { last_sweep = now; cache_sweep(); }

        if (g.middleware[0]) {
            struct buf body = { 0 }, reply = { 0 };
            status_json(&body, true);
            char url[400], auth[240];
            snprintf(url, sizeof url, "%s/api/v1/edge/report", g.middleware);
            snprintf(auth, sizeof auth, "Bearer %s:%s", g.edge_id, g.edge_secret);
            struct fetch_opts o = { .method = "POST", .auth = auth, .ctype = "application/json", .body = body.d, .body_len = body.len, .timeout_s = 10 };
            int st = http_fetch(url, &o, &reply, NULL, 0);
            if (st == 200 && reply.len) {
                take_reply((const char *)reply.d);
                if (!g.last_report_ok_ms) log_info("registered with the middleware (%d signing key(s))", g.n_keys);
                g.last_report_ok_ms = now_ms();
            } else {
                snprintf(g.report_note, sizeof g.report_note, st < 0 ? "the middleware cannot be reached" : "the middleware answered %d", st);
                static int64_t said;
                if (now - said > 60000) { said = now; log_err("%s (%s)", g.report_note, url); }
            }
            buf_free(&body); buf_free(&reply);
        }
        for (int i = 0; i < g.report_s * 10 && !g.stop; i++) usleep(100000);
    }
    return NULL;
}

/* ---- announcements ----------------------------------------------------- */
#define QMAX 4096
static char *queue[QMAX]; static int q_head, q_tail, q_len;
static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcv = PTHREAD_COND_INITIALIZER;

static void q_put(char *job)
{
    pthread_mutex_lock(&qmu);
    if (q_len == QMAX) { free(job); pthread_mutex_unlock(&qmu); return; }
    queue[q_tail] = job; q_tail = (q_tail + 1) % QMAX; q_len++;
    pthread_cond_signal(&qcv);
    pthread_mutex_unlock(&qmu);
}

static void *worker(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&qmu);
        while (!q_len) pthread_cond_wait(&qcv, &qmu);
        char *job = queue[q_head]; q_head = (q_head + 1) % QMAX; q_len--;
        pthread_mutex_unlock(&qmu);
        if (job[0] == '>') {                    /* pass an announcement on to one child: ">URL\nBODY" */
            char *nl = strchr(job, '\n');
            if (nl) {
                *nl = 0;
                char tok[320], url[600];
                if (token_mint(tok, sizeof tok, "*", 60)) {
                    snprintf(url, sizeof url, "%s/t/%s/_announce", job + 1, tok);
                    struct buf r = { 0 };
                    struct fetch_opts o = { .method = "POST", .ctype = "text/plain", .body = nl + 1, .body_len = strlen(nl + 1), .timeout_s = 5 };
                    http_fetch(url, &o, &r, NULL, 0);
                    buf_free(&r);
                }
            }
        } else {
            struct blob b; bool hit;
            if (cache_chunk(job, &b, &hit) == 200 && !hit) __atomic_fetch_add(&g.prefetched, 1, __ATOMIC_RELAXED);
            free(b.d);
        }
        free(job);
    }
    return NULL;
}

/* body: one "NAME c/v0/HOUR/SEQ.m4s" per line */
void announce(const char *body, size_t len)
{
    static bool started;
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&once);
    if (!started) { started = true; for (int i = 0; i < 4; i++) { pthread_t th; pthread_create(&th, NULL, worker, NULL); pthread_detach(th); } }
    pthread_mutex_unlock(&once);

    char *copy = malloc(len + 1);
    memcpy(copy, body, len); copy[len] = 0;
    struct buf wanted = { 0 };                  /* the lines for channels being watched somewhere below */
    char *save = NULL;
    for (char *l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char name[64], rest[400];
        if (sscanf(l, "%63s %399s", name, rest) != 2 || strstr(rest, "..") || strncmp(rest, "c/", 2)) continue;
        if (!g.prefetch_all && !channel_active(name)) continue;
        char *job = malloc(strlen(name) + strlen(rest) + 2);
        sprintf(job, "%s/%s", name, rest);
        q_put(job);
        buf_printf(&wanted, "%s %s\n", name, rest);
    }
    free(copy);
    if (wanted.len) {
        pthread_rwlock_rdlock(&g.lock);
        for (int i = 0; i < g.n_children; i++) {
            char *job = malloc(strlen(g.children[i]) + wanted.len + 3);
            sprintf(job, ">%s\n%s", g.children[i], (char *)wanted.d);
            q_put(job);
        }
        pthread_rwlock_unlock(&g.lock);
    }
    buf_free(&wanted);
}

/* ---- the status port (local network only) ----------------------------- */
static const char PAGE[] =
#include "page.inc"
;

static void admin(void *opaque, const struct http_req *q, struct http_resp *r)
{
    (void)opaque;
    if (q->forwarded) { http_resp_text(r, 403, "text/plain", "not available through a proxy\n"); return; }
    if (!strcmp(q->method, "POST") && !strcmp(q->path, "/announce")) {
        if (q->body && q->body_len) announce(q->body, q->body_len);
        http_resp_text(r, 200, "text/plain", "ok\n");
        return;
    }
    if (strcmp(q->method, "GET")) { http_resp_text(r, 405, "text/plain", "GET only\n"); return; }
    if (!strcmp(q->path, "/status")) {
        struct buf b = { 0 };
        status_json(&b, false);
        buf_str(&b, "\n");
        http_resp_text(r, 200, "application/json", (const char *)b.d);
        buf_free(&b);
        return;
    }
    if (!strcmp(q->path, "/")) { http_resp_text(r, 200, "text/html; charset=utf-8", PAGE); return; }
    http_resp_text(r, 404, "text/plain", "not found\n");
}

int admin_start(char *err, size_t errlen)
{
    const char *b = g.admin_bind[0] ? g.admin_bind : (g.bind[0] ? g.bind : "0.0.0.0");
    return http_start(b, g.admin_port, admin, NULL, err, errlen) ? 0 : -1;
}
