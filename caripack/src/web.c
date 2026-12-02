/*
 * caripack - HTTP: playlists written from the index, chunks, keys, status
 * Copyright (c) 2026 CariTech Solutions
 *
 *   /NAME/live/master.m3u8           live
 *   /NAME/from-START/master.m3u8     start-over: from START (UTC seconds), still growing
 *   /NAME/START-END/master.m3u8      catch-up: closed once END has passed
 *   /NAME/<one of those>/v0.m3u8     a track's playlist
 *   /NAME/c/v0/init_1.mp4            a track's initialisation
 *   /NAME/c/v0/HOUR/SEQ.m4s          a chunk (the same address whatever playlist named it)
 *   /NAME/k/DAY.key                  the key of a day
 *   /health                          "ok"
 *
 * On the status port (admin_port, the stream port + 1 unless set), local network only:
 *   /                                the status page
 *   /status                          every channel, as JSON
 */
#include "pack.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#include "clock.h"
#include "http.h"
#include "log.h"

#define LIVE_WINDOW 6

static void reply(const struct http_req *q, struct http_resp *r, int status, const char *type,
                  const char *cache, const void *body, size_t len)
{
    char h[512];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: %s\r\n"
                     "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                     status, status == 200 ? "OK" : status == 404 ? "Not Found" : "Error", type, len, cache);
    if (http_send(q->fd, h, (size_t)n) && len && strcmp(q->method, "HEAD")) http_send(q->fd, body, len);
    r->handled = true;
}
static void fail(const struct http_req *q, struct http_resp *r, int status, const char *text)
{
    reply(q, r, status, "text/plain", "no-store", text, strlen(text));
}

static struct channel *find_channel(const char *name)
{
    for (int i = 0; i < g_pack.n_ch; i++) if (!strcmp(g_pack.ch[i]->name, name)) return g_pack.ch[i];
    return NULL;
}
static const struct layout *find_layout(const struct channel *c, int id)
{
    for (int i = 0; i < c->n_layouts; i++) if (c->layouts[i].id == id) return &c->layouts[i];
    return NULL;
}

/* Which rows a range names. Returns false for a range that is not one. */
struct range { int from, to; bool growing, sliding; };

static bool pick_rows(const struct channel *c, const char *spec, struct range *g)
{
    memset(g, 0, sizeof *g);
    int n = c->n_rows;
    if (!strcmp(spec, "live")) {
        g->to = n; g->from = n > LIVE_WINDOW ? n - LIVE_WINDOW : 0;
        /* the window never reaches back over a break in the recording */
        g->growing = g->sliding = true;
        return true;
    }
    long long s = 0, e = 0;
    char *end;
    if (!strncmp(spec, "from-", 5)) {
        s = strtoll(spec + 5, &end, 10);
        if (end == spec + 5 || *end) return false;
        e = 0;
    } else {
        s = strtoll(spec, &end, 10);
        if (end == spec || *end != '-') return false;
        const char *p = end + 1;
        e = strtoll(p, &end, 10);
        if (end == p || *end || e <= s) return false;
    }
    int64_t sm = s * 1000, em = e * 1000;
    int a = 0;
    while (a < n && c->rows[a].start_ms + c->rows[a].dur_ms <= sm) a++;
    int b = n;
    if (e) { b = a; while (b < n && c->rows[b].start_ms < em) b++; }
    g->from = a; g->to = b;
    /* still to come: the end has not been recorded yet */
    g->growing = !e || (b == n && now_ms() < em + 3LL * c->chunk_s * 1000);
    return true;
}

static void pdt(struct buf *b, int64_t ms)
{
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    buf_printf(b, "#EXT-X-PROGRAM-DATE-TIME:%04d-%02d-%02dT%02d:%02d:%02d.%03dZ\n", tm.tm_year + 1900, tm.tm_mon + 1,
               tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(ms % 1000));
}

static bool media_playlist(const struct channel *c, const struct range *g, const char *track, struct buf *b)
{
    if (g->from >= g->to) return false;
    unsigned target = (unsigned)c->chunk_s;
    for (int i = g->from; i < g->to; i++) if ((c->rows[i].dur_ms + 999) / 1000 > target) target = (c->rows[i].dur_ms + 999) / 1000;
    const struct row *first = &c->rows[g->from];
    buf_printf(b, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:%u\n#EXT-X-MEDIA-SEQUENCE:%u\n", target, first->seq);
    buf_printf(b, "#EXT-X-DISCONTINUITY-SEQUENCE:%u\n#EXT-X-INDEPENDENT-SEGMENTS\n", first->dseq);
    if (!g->sliding) buf_printf(b, "#EXT-X-PLAYLIST-TYPE:%s\n", g->growing ? "EVENT" : "VOD");
    /* start-over: begin at the start asked for, not at the live edge */
    if (!g->sliding && g->growing) buf_str(b, "#EXT-X-START:TIME-OFFSET=0\n");
    int layout = -1;
    bool keyed = false;
    for (int i = g->from; i < g->to; i++) {
        const struct row *r = &c->rows[i];
        bool disc = r->disc && i > g->from;
        if (disc) buf_str(b, "#EXT-X-DISCONTINUITY\n");
        if (r->layout != layout) {
            const struct layout *l = find_layout(c, r->layout);
            bool has = false;
            for (int k = 0; l && k < l->n; k++) if (!strcmp(l->t[k].name, track)) has = true;
            if (!has) return false;
            /* an initialisation is never encrypted: say so before naming one after a key */
            if (keyed) { buf_str(b, "#EXT-X-KEY:METHOD=NONE\n"); keyed = false; }
            buf_printf(b, "#EXT-X-MAP:URI=\"../c/%s/init_%d.mp4\"\n", track, r->layout);
            layout = r->layout;
        }
        if (i == g->from || disc) pdt(b, r->start_ms);
        if (r->keyday) {
            buf_printf(b, "#EXT-X-KEY:METHOD=AES-128,URI=\"../k/%u.key\",IV=0x%032x\n", r->keyday, r->seq);
            keyed = true;
        } else if (keyed) {
            buf_str(b, "#EXT-X-KEY:METHOD=NONE\n");
            keyed = false;
        }
        buf_printf(b, "#EXTINF:%.3f,\n../c/%s/%lld/%u.m4s\n", r->dur_ms / 1000.0, track, (long long)(r->start_ms / 3600000LL), r->seq);
    }
    if (!g->growing) buf_str(b, "#EXT-X-ENDLIST\n");
    return true;
}

static bool master_playlist(const struct channel *c, const struct range *g, struct buf *b)
{
    if (g->from >= g->to) return false;
    const struct layout *l = find_layout(c, g->sliding ? c->rows[g->to - 1].layout : c->rows[g->from].layout);
    if (!l) return false;
    const struct ltrack *audio = NULL;
    for (int i = 0; i < l->n; i++) if (l->t[i].kind == TK_AAC) audio = &l->t[i];
    buf_str(b, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-INDEPENDENT-SEGMENTS\n");
    if (!g->sliding && g->growing) buf_str(b, "#EXT-X-START:TIME-OFFSET=0\n");
    if (audio)
        buf_printf(b, "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"Audio\",DEFAULT=YES,AUTOSELECT=YES,CHANNELS=\"%d\",URI=\"%s.m3u8\"\n",
                   audio->channels, audio->name);
    for (int i = 0; i < l->n; i++) {
        const struct ltrack *t = &l->t[i];
        if (t->kind == TK_AAC) continue;
        buf_printf(b, "#EXT-X-STREAM-INF:BANDWIDTH=%d,AVERAGE-BANDWIDTH=%d,RESOLUTION=%dx%d", t->bandwidth, t->avg_bandwidth, t->width, t->height);
        if (t->fps > 1) buf_printf(b, ",FRAME-RATE=%.3f", t->fps);
        if (audio) buf_printf(b, ",CODECS=\"%s,%s\",AUDIO=\"aud\"\n", t->codecs, audio->codecs);
        else buf_printf(b, ",CODECS=\"%s\"\n", t->codecs);
        buf_printf(b, "%s.m3u8\n", t->name);
    }
    return true;
}

static bool safe_rel(const char *s)
{
    if (!*s || strstr(s, "..")) return false;
    for (const char *p = s; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '.' && *p != '/') return false;
    return true;
}

static const char PAGE[] =
#include "page.inc"
;

static void status(const struct http_req *q, struct http_resp *r)
{
    struct buf b = { 0 };
    int64_t now = now_ms();
    unsigned long long total = 0, avail = 0;
    struct statvfs sv;
    if (statvfs(g_pack.dir, &sv) == 0) {
        total = (unsigned long long)sv.f_blocks * sv.f_frsize;
        avail = (unsigned long long)sv.f_bavail * sv.f_frsize;
    }
    buf_printf(&b, "{\"version\":\"%s\",\"now_ms\":%lld,\"uptime_seconds\":%lld,\"dir\":\"%s\","
               "\"disk_total_bytes\":%llu,\"disk_free_bytes\":%llu,\"announce_targets\":%d,\"announced\":%llu,\"announce_failed\":%llu,\"channels\":[",
               caripack_version(), (long long)now, (long long)((now - g_pack.started_ms) / 1000), g_pack.dir, total, avail,
               g_pack.n_announce, (unsigned long long)g_pack.announced, (unsigned long long)g_pack.announce_failed);
    for (int i = 0; i < g_pack.n_ch; i++) {
        struct channel *c = g_pack.ch[i];
        pthread_mutex_lock(&c->lock);
        int64_t first = c->n_rows ? c->rows[0].start_ms : 0;
        int64_t last = c->n_rows ? c->rows[c->n_rows - 1].start_ms + c->rows[c->n_rows - 1].dur_ms : 0;
        /* what is held: the chunks themselves, not the span (a break in the recording holds nothing) */
        int64_t held_ms = 0;
        for (int k = 0; k < c->n_rows; k++) held_ms += c->rows[k].dur_ms;
        uint64_t bytes = 0;
        for (int k = 0; k < c->n_tr; k++) bytes += c->tr[k].bytes;
        bool recording = last && now - last < 4000LL * c->chunk_s;
        /* the clock is read afresh: a datagram may have arrived since this request began */
        int64_t rx_ns = c->last_rx_ns;
        double idle = rx_ns ? (clock_now_ns() - rx_ns) / 1e9 : -1.0;
        if (rx_ns && idle < 0) idle = 0;
        buf_printf(&b, "%s{\"name\":\"%s\",\"input\":\"%s\",\"recording\":%s,\"encrypted\":%s,\"keep_hours\":%d,"
                   "\"chunks\":%d,\"held_seconds\":%lld,\"first_ms\":%lld,\"last_ms\":%lld,\"behind_seconds\":%.1f,"
                   "\"tracks\":%d,\"breaks\":%llu,"
                   "\"lost_packets\":%llu,\"socket_dropped\":%llu,\"queue_dropped\":%llu,\"queue_peak_kb\":%zu,"
                   "\"socket_buffer_kb\":%d,\"input_idle_seconds\":%.1f,\"input_kbps\":%.0f,\"bytes_written\":%llu,"
                   "\"disk_bytes\":%llu,\"renditions\":[",
                   i ? "," : "", c->name, c->input, recording ? "true" : "false",
                   c->encrypt ? "true" : "false", c->hours, c->n_rows, (long long)(held_ms / 1000),
                   (long long)first, (long long)last,
                   last ? (now - last) / 1000.0 : -1.0, c->n_tr, (unsigned long long)c->gaps,
                   (unsigned long long)c->cc_errors, (unsigned long long)c->sock_dropped, (unsigned long long)c->queue_dropped,
                   c->rx_peak / 1024, c->rcvbuf / 1024, idle, (rx_ns && idle < 5) ? c->rx_bps / 1000.0 : 0.0,
                   (unsigned long long)bytes, (unsigned long long)c->disk_bytes);
        const struct layout *l = c->n_rows ? find_layout(c, c->rows[c->n_rows - 1].layout) : NULL;
        int audio_bps = 0;
        for (int k = 0; l && k < l->n; k++) if (l->t[k].kind == TK_AAC) audio_bps = l->t[k].avg_bandwidth;
        for (int k = 0; l && k < l->n; k++) {
            const struct ltrack *t = &l->t[k];
            /* a layout's video figures include the audio (what a playlist must say): here, the track alone */
            int bps = t->kind == TK_AAC ? t->avg_bandwidth : t->avg_bandwidth - audio_bps;
            if (bps < 0) bps = 0;
            buf_printf(&b, "%s{\"name\":\"%s\",\"kind\":\"%s\",\"width\":%d,\"height\":%d,\"kbps\":%d,\"codecs\":\"%s\"}",
                       k ? "," : "", t->name, t->kind == TK_AAC ? "audio" : "video", t->width, t->height, bps / 1000, t->codecs);
        }
        buf_printf(&b, "],\"note\":\"%s\"}", c->note);
        pthread_mutex_unlock(&c->lock);
    }
    buf_str(&b, "]}\n");
    reply(q, r, 200, "application/json", "no-store", b.d, b.len);
    buf_free(&b);
}

/* The status port: the page and its numbers, for the local network only. A request that
 * arrived through a proxy is refused, so pointing a proxy at this port shows nothing. */
static void handle_admin(void *opaque, const struct http_req *q, struct http_resp *r)
{
    (void)opaque;
    if (strcmp(q->method, "GET") && strcmp(q->method, "HEAD")) { fail(q, r, 405, "GET only\n"); return; }
    if (q->forwarded) { fail(q, r, 403, "the status page is not available through a proxy\n"); return; }
    if (!strcmp(q->path, "/status")) { status(q, r); return; }
    if (!strcmp(q->path, "/") || !strcmp(q->path, "/index.html")) {
        reply(q, r, 200, "text/html; charset=utf-8", "no-store", PAGE, sizeof PAGE - 1);
        return;
    }
    fail(q, r, 404, "not found\n");
}

static void handle(void *opaque, const struct http_req *q, struct http_resp *r)
{
    (void)opaque;
    if (strcmp(q->method, "GET") && strcmp(q->method, "HEAD")) { fail(q, r, 405, "GET only\n"); return; }
    /* the numbers live on the status port; here only "is it up" */
    if (!strcmp(q->path, "/health")) { fail(q, r, 200, "ok\n"); return; }

    char path[1024];
    snprintf(path, sizeof path, "%s", q->path);
    char *name = path + 1, *kind = strchr(name, '/');
    if (path[0] != '/' || !kind) { fail(q, r, 404, "not found\n"); return; }
    *kind++ = 0;
    char *rest = strchr(kind, '/');
    if (!rest) { fail(q, r, 404, "not found\n"); return; }
    *rest++ = 0;
    struct channel *c = find_channel(name);
    if (!c) { fail(q, r, 404, "no such channel\n"); return; }

    if (!strcmp(kind, "c")) {                       /* a chunk or an initialisation */
        size_t n = strlen(rest);
        if (!safe_rel(rest) || n < 5 || (strcmp(rest + n - 4, ".m4s") && strcmp(rest + n - 4, ".mp4"))) { fail(q, r, 404, "not found\n"); return; }
        char file[1600];
        snprintf(file, sizeof file, "%s/%s", c->dir, rest);
        FILE *f = fopen(file, "rb");
        struct stat st;
        if (!f || fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode)) { if (f) fclose(f); fail(q, r, 404, "not found\n"); return; }
        uint8_t *d = malloc((size_t)st.st_size + 1);
        size_t got = fread(d, 1, (size_t)st.st_size, f);
        fclose(f);
        char cache[64];
        snprintf(cache, sizeof cache, "public, max-age=%d, immutable", c->hours * 3600);
        reply(q, r, 200, "video/mp4", cache, d, got);
        free(d);
        return;
    }
    if (!strcmp(kind, "k")) {                       /* a key */
        char *end;
        long day = strtol(rest, &end, 10);
        uint8_t key[16];
        if (end == rest || strcmp(end, ".key") || day <= 0 || chan_key(c, (int)day, key, false) != 0) { fail(q, r, 404, "not found\n"); return; }
        reply(q, r, 200, "application/octet-stream", "private, no-store", key, 16);
        return;
    }

    size_t n = strlen(rest);
    if (n < 6 || strcmp(rest + n - 5, ".m3u8") || strchr(rest, '/')) { fail(q, r, 404, "not found\n"); return; }
    rest[n - 5] = 0;
    struct buf b = { 0 };
    struct range g;
    pthread_mutex_lock(&c->lock);
    bool ok = pick_rows(c, kind, &g);
    if (ok) ok = !strcmp(rest, "master") ? master_playlist(c, &g, &b) : media_playlist(c, &g, rest, &b);
    pthread_mutex_unlock(&c->lock);
    if (!ok) { buf_free(&b); fail(q, r, 404, "nothing recorded for that\n"); return; }
    reply(q, r, 200, "application/vnd.apple.mpegurl", g.growing ? "public, max-age=1" : "public, max-age=3600", b.d, b.len);
    buf_free(&b);
}

int web_start(struct pack *p, char *err, size_t errlen)
{
    if (!http_start(p->bind[0] ? p->bind : "0.0.0.0", p->port, handle, p, err, errlen)) return -1;
    const char *ab = p->admin_bind[0] ? p->admin_bind : (p->bind[0] ? p->bind : "0.0.0.0");
    return http_start(ab, p->admin_port, handle_admin, p, err, errlen) ? 0 : -1;
}
