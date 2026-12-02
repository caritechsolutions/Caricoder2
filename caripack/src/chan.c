/*
 * caripack - one channel: transport stream in, CMAF chunks and index out
 * Copyright (c) 2026 CariTech Solutions
 */
#include "pack.h"

#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/rand.h>

#include "clock.h"
#include "log.h"
#include "psi.h"
#include "udp.h"

#define TOL_V       4500            /* 90 kHz: a key frame this close to a cut belongs after it */
#define TOL_A       1000
#define JUMP        (10 * 90000LL)  /* a time stamp this far from the last one starts a new run */

int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void note(struct channel *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(struct channel *c, const char *fmt, ...)
{
    char t[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&c->lock);
    snprintf(c->note, sizeof c->note, "%s", t);
    pthread_mutex_unlock(&c->lock);
    log_info("%s: %s", c->name, t);
}

/* ---- files ------------------------------------------------------------ */
static int write_file(const char *path, const void *d, size_t len)
{
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    bool ok = fwrite(d, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void save_layouts(struct channel *c)
{
    struct buf b = { 0 };
    for (int i = 0; i < c->n_layouts; i++) {
        const struct layout *l = &c->layouts[i];
        buf_printf(&b, "L %d %d\n", l->id, l->n);
        for (int k = 0; k < l->n; k++) {
            const struct ltrack *t = &l->t[k];
            buf_printf(&b, "T %s %d %s %d %d %d %d %.3f %d %d\n", t->name, t->kind, t->codecs, t->width, t->height,
                       t->rate, t->channels, t->fps, t->bandwidth, t->avg_bandwidth);
        }
    }
    char path[640];
    snprintf(path, sizeof path, "%s/layouts.txt", c->dir);
    if (write_file(path, b.d, b.len) != 0) log_err("%s: cannot write %s: %s", c->name, path, strerror(errno));
    buf_free(&b);
}

static void save_index(struct channel *c)
{
    struct buf b = { 0 };
    for (int i = 0; i < c->n_rows; i++) {
        const struct row *r = &c->rows[i];
        buf_printf(&b, "%u %lld %u %u %u %u %d\n", r->seq, (long long)r->start_ms, r->dur_ms, r->layout, r->keyday, r->dseq, r->disc);
    }
    char path[640];
    snprintf(path, sizeof path, "%s/index.txt", c->dir);
    if (write_file(path, b.d ? b.d : (const uint8_t *)"", b.len) != 0)
        log_err("%s: cannot write %s: %s", c->name, path, strerror(errno));
    buf_free(&b);
}

int chan_key(struct channel *c, int keyday, uint8_t key[16], bool create)
{
    char path[640];
    snprintf(path, sizeof path, "%s/keys/%d.key", c->dir, keyday);
    FILE *f = fopen(path, "rb");
    if (f) {
        bool ok = fread(key, 1, 16, f) == 16;
        fclose(f);
        if (ok) return 0;
    }
    if (!create) return -1;
    if (RAND_bytes(key, 16) != 1) return -1;
    char dir[600];
    snprintf(dir, sizeof dir, "%s/keys", c->dir);
    mkdir(dir, 0700);
    if (write_file(path, key, 16) != 0) return -1;
    chmod(path, 0600);
    return 0;
}

int chan_open(struct channel *c, char *err, size_t errlen)
{
    pthread_mutex_init(&c->lock, NULL);
    if (mkdir(c->dir, 0755) != 0 && errno != EEXIST) {
        snprintf(err, errlen, "%s: %s", c->dir, strerror(errno));
        return -1;
    }
    char path[640], line[256];
    snprintf(path, sizeof path, "%s/layouts.txt", c->dir);
    FILE *f = fopen(path, "r");
    if (f) {
        struct layout *l = NULL;
        while (fgets(line, sizeof line, f)) {
            int id, n;
            if (sscanf(line, "L %d %d", &id, &n) == 2) {
                c->layouts = realloc(c->layouts, sizeof *c->layouts * (size_t)(c->n_layouts + 1));
                l = &c->layouts[c->n_layouts++];
                memset(l, 0, sizeof *l);
                l->id = id;
            } else if (l && line[0] == 'T' && l->n < MAX_TRACKS) {
                struct ltrack *t = &l->t[l->n];
                if (sscanf(line, "T %7s %d %47s %d %d %d %d %lf %d %d", t->name, &t->kind, t->codecs, &t->width, &t->height,
                           &t->rate, &t->channels, &t->fps, &t->bandwidth, &t->avg_bandwidth) == 10) l->n++;
            }
        }
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/index.txt", c->dir);
    f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            struct row r = { 0 };
            long long st; unsigned seq, dur, lay, kd, ds; int disc;
            if (sscanf(line, "%u %lld %u %u %u %u %d", &seq, &st, &dur, &lay, &kd, &ds, &disc) != 7) continue;
            r.seq = seq; r.start_ms = st; r.dur_ms = dur; r.layout = (uint16_t)lay; r.keyday = (uint16_t)kd; r.dseq = ds; r.disc = disc != 0;
            if (c->n_rows == c->cap_rows) {
                c->cap_rows = c->cap_rows ? c->cap_rows * 2 : 4096;
                c->rows = realloc(c->rows, sizeof *c->rows * (size_t)c->cap_rows);
            }
            c->rows[c->n_rows++] = r;
        }
        fclose(f);
    }
    if (c->n_rows) {
        c->next_seq = c->rows[c->n_rows - 1].seq + 1;
        c->dseq = c->rows[c->n_rows - 1].dseq;
        c->need_disc = true;
    } else {
        c->next_seq = 1;
    }
    c->cur_layout = -1;
    c->master = -1;
    return 0;
}

/* ---- retention -------------------------------------------------------- */
/* Removes a directory of files; returns the bytes it held. */
static uint64_t rm_tree(const char *path)
{
    uint64_t freed = 0;
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char p[1300];
            snprintf(p, sizeof p, "%s/%s", path, e->d_name);
            struct stat st;
            if (stat(p, &st) == 0) freed += (uint64_t)st.st_size;
            unlink(p);
        }
        closedir(d);
    }
    rmdir(path);
    return freed;
}

/* What the channel holds on disk: counted once at start, then kept as chunks come and go. */
void chan_measure(struct channel *c)
{
    uint64_t total = 0;
    DIR *d = opendir(c->dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] != 'v' && e->d_name[0] != 'a') continue;
        char td[700];
        snprintf(td, sizeof td, "%s/%s", c->dir, e->d_name);
        DIR *t = opendir(td);
        if (!t) continue;
        struct dirent *h;
        while ((h = readdir(t))) {
            if (h->d_name[0] == '.') continue;
            char hp[1000];
            snprintf(hp, sizeof hp, "%s/%s", td, h->d_name);
            struct stat st;
            if (stat(hp, &st) != 0) continue;
            if (!S_ISDIR(st.st_mode)) { total += (uint64_t)st.st_size; continue; }
            DIR *hd = opendir(hp);
            if (!hd) continue;
            struct dirent *f;
            while ((f = readdir(hd))) {
                if (f->d_name[0] == '.') continue;
                char fp[1300];
                snprintf(fp, sizeof fp, "%s/%s", hp, f->d_name);
                if (stat(fp, &st) == 0) total += (uint64_t)st.st_size;
            }
            closedir(hd);
        }
        closedir(t);
    }
    closedir(d);
    pthread_mutex_lock(&c->lock);
    c->disk_bytes = total;
    pthread_mutex_unlock(&c->lock);
}

void chan_retention(struct channel *c, int64_t now)
{
    int64_t cutoff = now - (int64_t)c->hours * 3600000LL;
    /* a nearly full disk gives up the oldest hours early rather than stop recording */
    struct statvfs sv;
    if (statvfs(c->dir, &sv) == 0 && sv.f_blocks > 0) {
        double free_frac = (double)sv.f_bavail / (double)sv.f_blocks;
        double free_gb = (double)sv.f_bavail * (double)sv.f_frsize / 1e9;
        if (free_frac < 0.03 || free_gb < 2.0) {
            pthread_mutex_lock(&c->lock);
            int64_t oldest = c->n_rows ? c->rows[0].start_ms : now;
            pthread_mutex_unlock(&c->lock);
            if (oldest + 3600000LL > cutoff) cutoff = oldest + 3600000LL;
            note(c, "DISK NEARLY FULL (%.1f GB free): giving up the oldest hour early", free_gb);
        }
    }
    pthread_mutex_lock(&c->lock);
    int drop = 0;
    while (drop < c->n_rows - 1 && c->rows[drop].start_ms + c->rows[drop].dur_ms < cutoff) drop++;
    if (drop) {
        memmove(c->rows, c->rows + drop, sizeof *c->rows * (size_t)(c->n_rows - drop));
        c->n_rows -= drop;
        save_index(c);
    }
    int64_t keep_hour = c->n_rows ? c->rows[0].start_ms / 3600000LL : now / 3600000LL;
    pthread_mutex_unlock(&c->lock);

    DIR *d = opendir(c->dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] != 'v' && e->d_name[0] != 'a') continue;
        char td[700];
        snprintf(td, sizeof td, "%s/%s", c->dir, e->d_name);
        DIR *t = opendir(td);
        if (!t) continue;
        struct dirent *h;
        while ((h = readdir(t))) {
            char *end;
            long long hour = strtoll(h->d_name, &end, 10);
            if (end == h->d_name || *end || hour <= 0 || hour >= keep_hour) continue;
            char hp[1000];
            snprintf(hp, sizeof hp, "%s/%s", td, h->d_name);
            uint64_t freed = rm_tree(hp);
            pthread_mutex_lock(&c->lock);
            c->disk_bytes = c->disk_bytes > freed ? c->disk_bytes - freed : 0;
            pthread_mutex_unlock(&c->lock);
        }
        closedir(t);
    }
    closedir(d);
}

/* ---- the run ---------------------------------------------------------- */
static void chunk_clear(struct chunkbuf *b)
{
    b->data.len = 0;
    b->n = 0;
}

static void run_reset(struct channel *c, const char *why)
{
    if (c->running || why) log_info("%s: new run: %s", c->name, why ? why : "");
    c->running = false;
    c->need_disc = true;
    c->n_bound = 0;
    c->published = 0;
    for (int i = 0; i < c->n_tr; i++) {
        struct track *t = &c->tr[i];
        chunk_clear(&t->cur);
        for (int k = 0; k < t->n_done; k++) buf_free(&t->done[k]);
        t->n_done = 0;
        t->closed = 0;
        t->next_apts = NOTS;
        t->adts.len = 0;
    }
}

static void add_sample(struct track *t, const uint8_t *d, size_t len, int64_t pts, int64_t dts, bool key, uint32_t dur)
{
    struct chunkbuf *b = &t->cur;
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 256;
        b->s = realloc(b->s, sizeof *b->s * (size_t)b->cap);
    }
    if (b->n > 0 && t->kind != TK_AAC) {
        int64_t dd = dts - b->s[b->n - 1].dts;
        b->s[b->n - 1].dur = dd > 0 && dd < 90000 ? (uint32_t)dd : 3600;
    }
    struct sample *s = &b->s[b->n++];
    s->off = (uint32_t)b->data.len;
    s->size = (uint32_t)len;
    s->dur = dur;
    s->cts = (int32_t)(pts - dts);
    s->key = key;
    s->pts = pts; s->dts = dts;
    buf_add(&b->data, d, len);
}

/* Drops the first n samples of the track's waiting list. */
static void drop_head(struct track *t, int n)
{
    struct chunkbuf *b = &t->cur;
    if (n <= 0) return;
    if (n >= b->n) { chunk_clear(b); return; }
    uint32_t off = b->s[n].off;
    memmove(b->data.d, b->data.d + off, b->data.len - off);
    b->data.len -= off;
    memmove(b->s, b->s + n, sizeof *b->s * (size_t)(b->n - n));
    b->n -= n;
    for (int i = 0; i < b->n; i++) b->s[i].off -= off;
}

/* The first sample at or after a cut at `pts` (a key frame for video); -1: not here yet. */
static int find_cut(const struct track *t, int64_t pts, int from)
{
    const struct chunkbuf *b = &t->cur;
    for (int i = from; i < b->n; i++) {
        if (t->kind == TK_AAC) { if (b->s[i].pts >= pts - TOL_A) return i; }
        else if (b->s[i].key && b->s[i].pts >= pts - TOL_V) return i;
    }
    return -1;
}

static int64_t base_of(const struct channel *c, const struct track *t, const struct sample *s)
{
    if (t->kind == TK_AAC) return (int64_t)(((double)(s->pts - c->epoch) * t->cfg.rate) / 90000.0 + 0.5);
    return s->dts - c->epoch;
}

static void encrypt_chunk(struct channel *c, struct buf *b, uint32_t seq)
{
    uint8_t iv[16] = { 0 };
    iv[12] = (uint8_t)(seq >> 24); iv[13] = (uint8_t)(seq >> 16); iv[14] = (uint8_t)(seq >> 8); iv[15] = (uint8_t)seq;
    struct buf out = { 0 };
    buf_zero(&out, b->len + 16);
    int n1 = 0, n2 = 0;
    EVP_CIPHER_CTX *x = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(x, EVP_aes_128_cbc(), NULL, c->key, iv);
    EVP_EncryptUpdate(x, out.d, &n1, b->d, (int)b->len);
    EVP_EncryptFinal_ex(x, out.d + n1, &n2);
    EVP_CIPHER_CTX_free(x);
    out.len = (size_t)(n1 + n2);
    buf_free(b);
    *b = out;
}

static bool same_file(const char *path, const struct buf *b)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t *tmp = malloc(b->len + 1);
    size_t n = fread(tmp, 1, b->len + 1, f);
    fclose(f);
    bool same = n == b->len && memcmp(tmp, b->d, n) == 0;
    free(tmp);
    return same;
}

/* The layout of the run that starts now: the last one if nothing changed, else a new one. */
static void pick_layout(struct channel *c, const uint32_t *bytes, const int *nsamp, uint32_t dur_ms)
{
    struct layout l = { 0 };
    int audio_bw = 0;
    for (int i = 0; i < c->n_tr; i++) {
        const struct track *t = &c->tr[i];
        struct ltrack *lt = &l.t[l.n++];
        snprintf(lt->name, sizeof lt->name, "%s", t->name);
        lt->kind = t->kind;
        lt->width = t->cfg.width; lt->height = t->cfg.height;
        lt->rate = t->cfg.rate; lt->channels = t->cfg.channels;
        snprintf(lt->codecs, sizeof lt->codecs, "%s", t->cfg.codecs);
        lt->fps = dur_ms ? nsamp[i] * 1000.0 / dur_ms : 0;
        lt->avg_bandwidth = dur_ms ? (int)((uint64_t)bytes[i] * 8000 / dur_ms) : 0;
        lt->bandwidth = lt->avg_bandwidth + lt->avg_bandwidth / 4;
        if (t->kind == TK_AAC) audio_bw = lt->bandwidth;
    }
    for (int i = 0; i < l.n; i++)
        if (l.t[i].kind != TK_AAC) { l.t[i].bandwidth += audio_bw; l.t[i].avg_bandwidth += audio_bw; }

    struct buf init[MAX_TRACKS] = { { 0 } };
    for (int i = 0; i < c->n_tr; i++) fmp4_init(&init[i], &c->tr[i].cfg, c->tr[i].timescale);

    bool reuse = false;
    if (c->n_layouts) {
        const struct layout *o = &c->layouts[c->n_layouts - 1];
        reuse = o->n == l.n;
        for (int i = 0; reuse && i < l.n; i++) {
            char path[700];
            snprintf(path, sizeof path, "%s/%s/init_%d.mp4", c->dir, l.t[i].name, o->id);
            reuse = !strcmp(o->t[i].name, l.t[i].name) && !strcmp(o->t[i].codecs, l.t[i].codecs) && same_file(path, &init[i]);
        }
        if (reuse) c->cur_layout = o->id;
    }
    if (!reuse) {
        l.id = c->n_layouts ? c->layouts[c->n_layouts - 1].id + 1 : 1;
        for (int i = 0; i < l.n; i++) {
            char path[700];
            snprintf(path, sizeof path, "%s/%s", c->dir, l.t[i].name);
            mkdir(path, 0755);
            snprintf(path, sizeof path, "%s/%s/init_%d.mp4", c->dir, l.t[i].name, l.id);
            if (write_file(path, init[i].d, init[i].len) != 0) log_err("%s: cannot write %s: %s", c->name, path, strerror(errno));
        }
        pthread_mutex_lock(&c->lock);
        for (int i = 0; i < l.n; i++) c->disk_bytes += init[i].len;
        c->layouts = realloc(c->layouts, sizeof *c->layouts * (size_t)(c->n_layouts + 1));
        c->layouts[c->n_layouts++] = l;
        save_layouts(c);
        pthread_mutex_unlock(&c->lock);
        c->cur_layout = l.id;
        log_info("%s: layout %d: %d track(s)", c->name, l.id, l.n);
    }
    for (int i = 0; i < c->n_tr; i++) buf_free(&init[i]);
}

static void publish(struct channel *c)
{
    for (;;) {
        for (int i = 0; i < c->n_tr; i++) if (c->tr[i].n_done == 0) return;

        uint32_t dur_ms = c->tr[c->master].done_dur[0];
        int64_t now = now_ms();
        int64_t start = c->published == 0 ? now - dur_ms : c->next_start_ms;
        if (start > now || now - start > (int64_t)dur_ms + 5000) start = now - dur_ms;   /* keep to the wall clock */

        uint32_t bytes[MAX_TRACKS]; int nsamp[MAX_TRACKS];
        for (int i = 0; i < c->n_tr; i++) { bytes[i] = (uint32_t)c->tr[i].done[0].len; nsamp[i] = c->tr[i].done_n[0]; }
        if (c->published == 0 || c->cur_layout < 0) pick_layout(c, bytes, nsamp, dur_ms);

        int keyday = 0;
        if (c->encrypt) {
            keyday = (int)(start / 86400000LL);
            if (keyday != c->keyday) {
                if (chan_key(c, keyday, c->key, true) != 0) { log_err("%s: cannot make a key: not recording", c->name); run_reset(c, "no key"); return; }
                c->keyday = keyday;
            }
        }
        uint32_t seq = c->next_seq;
        bool ok = true;
        uint64_t wrote = 0;
        for (int i = 0; i < c->n_tr; i++) {
            struct track *t = &c->tr[i];
            /* the chunk's own sequence number goes into its header */
            if (c->encrypt) encrypt_chunk(c, &t->done[0], seq);
            char path[800];
            snprintf(path, sizeof path, "%s/%s/%lld", c->dir, t->name, (long long)(start / 3600000LL));
            mkdir(path, 0755);
            snprintf(path, sizeof path, "%s/%s/%lld/%u.m4s", c->dir, t->name, (long long)(start / 3600000LL), seq);
            if (write_file(path, t->done[0].d, t->done[0].len) != 0) {
                log_err("%s: cannot write %s: %s", c->name, path, strerror(errno));
                ok = false;
            }
            t->bytes += t->done[0].len;
            wrote += t->done[0].len;      /* as stored: encrypted chunks are padded */
            buf_free(&t->done[0]);
            memmove(&t->done[0], &t->done[1], sizeof t->done[0] * 7);
            memmove(&t->done_dur[0], &t->done_dur[1], sizeof t->done_dur[0] * 7);
            memmove(&t->done_n[0], &t->done_n[1], sizeof t->done_n[0] * 7);
            memset(&t->done[7], 0, sizeof t->done[7]);
            t->n_done--;
            t->closed--;
        }
        memmove(&c->bound[0], &c->bound[1], sizeof c->bound[0] * (size_t)(c->n_bound - 1));
        c->n_bound--;
        c->next_start_ms = start + dur_ms;
        c->published++;
        if (!ok) { pthread_mutex_lock(&c->lock); c->gaps++; pthread_mutex_unlock(&c->lock); run_reset(c, "write failed"); return; }

        struct row r = { .seq = seq, .start_ms = start, .dur_ms = dur_ms, .layout = (uint16_t)c->cur_layout,
                         .keyday = (uint16_t)keyday, .disc = c->need_disc };
        pthread_mutex_lock(&c->lock);
        if (r.disc) c->dseq++;
        r.dseq = c->dseq;
        if (c->n_rows == c->cap_rows) {
            c->cap_rows = c->cap_rows ? c->cap_rows * 2 : 4096;
            c->rows = realloc(c->rows, sizeof *c->rows * (size_t)c->cap_rows);
        }
        c->rows[c->n_rows++] = r;
        if (g_pack.n_announce) {
            struct buf ab = { 0 };
            for (int i = 0; i < c->n_tr; i++) buf_printf(&ab, "%s c/%s/%lld/%u.m4s\n", c->name, c->tr[i].name, (long long)(start / 3600000LL), seq);
            buf_u8(&ab, 0);
            announce_chunk((char *)ab.d);
        }
        c->next_seq = seq + 1;
        c->chunks++;
        c->disk_bytes += wrote;
        if (r.disc && c->n_rows > 1) c->gaps++;
        /* a layout's bit rates follow what the encoder really sends */
        struct layout *l = c->n_layouts ? &c->layouts[c->n_layouts - 1] : NULL;
        bool grew = false;
        if (l && l->id == c->cur_layout && dur_ms) {
            int audio = 0;
            for (int i = 0; i < l->n && i < c->n_tr; i++) if (l->t[i].kind == TK_AAC) audio = (int)((uint64_t)bytes[i] * 8000 / dur_ms);
            for (int i = 0; i < l->n && i < c->n_tr; i++) {
                int bw = (int)((uint64_t)bytes[i] * 8000 / dur_ms) + (l->t[i].kind == TK_AAC ? 0 : audio);
                if (bw > l->t[i].bandwidth) { l->t[i].bandwidth = bw + bw / 10; grew = true; }
            }
            if (grew) save_layouts(c);
        }
        char path[640];
        snprintf(path, sizeof path, "%s/index.txt", c->dir);
        FILE *f = fopen(path, "a");
        if (f) {
            fprintf(f, "%u %lld %u %u %u %u %d\n", r.seq, (long long)r.start_ms, r.dur_ms, r.layout, r.keyday, r.dseq, r.disc);
            fclose(f);
        }
        pthread_mutex_unlock(&c->lock);
        c->need_disc = false;
    }
}

/* Closes every chunk of this track whose end has been declared and reached. */
static void try_close(struct channel *c, struct track *t)
{
    while (c->running && c->n_bound > t->closed + 1 && t->n_done < 7) {
        int cut = find_cut(t, c->bound[t->closed + 1], 1);
        if (cut < 0) break;
        struct chunkbuf *b = &t->cur;
        uint64_t total = 0;
        for (int i = 0; i < cut; i++) total += b->s[i].dur;
        struct buf *out = &t->done[t->n_done];
        out->len = 0;
        fmp4_chunk(out, &t->cfg, c->next_seq + (uint32_t)t->closed, (uint64_t)t->base, b->s, cut, b->data.d);
        t->done_dur[t->n_done] = (uint32_t)(total * 1000 / t->timescale);
        t->done_n[t->n_done] = cut;                              /* sample count, for the frame rate */
        t->n_done++;
        t->closed++;
        t->base += (int64_t)total;
        drop_head(t, cut);
    }
    publish(c);
}

/* A key frame of the track that decides the cuts. */
static void master_key(struct channel *c, int64_t pts, int64_t dts)
{
    if (!c->running) {
        for (int i = 0; i < c->n_tr; i++) if (!c->tr[i].ready) return;      /* wait until every track is known */
        c->running = true;
        c->epoch = dts - 45000;
        c->n_bound = 0;
        c->bound[c->n_bound++] = pts;
        c->published = 0;
        for (int i = 0; i < c->n_tr; i++) {
            struct track *t = &c->tr[i];
            int at = find_cut(t, pts, 0);
            if (at < 0) chunk_clear(&t->cur); else drop_head(t, at);
            t->closed = 0;
            if (t->cur.n) t->base = base_of(c, t, &t->cur.s[0]);
        }
        return;
    }
    if (pts - c->bound[c->n_bound - 1] >= (int64_t)c->chunk_s * 90000 - 9000) {
        if (c->n_bound >= 60) { run_reset(c, "a track stopped: cuts are piling up"); return; }
        c->bound[c->n_bound++] = pts;
    }
}

static void video_au(struct channel *c, struct track *t, const uint8_t *d, size_t len, int64_t pts, int64_t dts)
{
    struct buf au = { 0 };
    bool key = false, ps_seen = false;
    size_t i = 0;
    while (i + 3 < len) {                           /* find each start code */
        if (!(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) { i++; continue; }
        size_t st = i + 3, j = st;
        while (j + 3 <= len && !(d[j] == 0 && d[j + 1] == 0 && (d[j + 2] == 1 || (j + 3 < len && d[j + 2] == 0 && d[j + 3] == 1)))) j++;
        size_t end = (j + 3 <= len) ? j : len;
        while (end > st && d[end - 1] == 0) end--;
        size_t n = end - st;
        i = (j + 3 <= len) ? j : len;
        if (n == 0) continue;
        const uint8_t *nal = d + st;
        bool keep = true;
        if (t->kind == TK_H264) {
            unsigned type = nal[0] & 31;
            if (type == 7 && n <= sizeof t->pending.sps) { memcpy(t->pending.sps, nal, n); t->pending.sps_len = (int)n; keep = false; ps_seen = true; }
            else if (type == 8 && n <= sizeof t->pending.pps) { memcpy(t->pending.pps, nal, n); t->pending.pps_len = (int)n; keep = false; }
            else if (type == 9 || type == 12) keep = false;
            else if (type == 5) key = true;
        } else {
            unsigned type = (nal[0] >> 1) & 63;
            if (type == 32 && n <= sizeof t->pending.vps) { memcpy(t->pending.vps, nal, n); t->pending.vps_len = (int)n; keep = false; }
            else if (type == 33 && n <= sizeof t->pending.sps) { memcpy(t->pending.sps, nal, n); t->pending.sps_len = (int)n; keep = false; ps_seen = true; }
            else if (type == 34 && n <= sizeof t->pending.pps) { memcpy(t->pending.pps, nal, n); t->pending.pps_len = (int)n; keep = false; }
            else if (type == 35 || type == 38) keep = false;
            else if (type >= 16 && type <= 21) key = true;
        }
        if (keep) { buf_u32(&au, (uint32_t)n); buf_add(&au, nal, n); }
    }
    if (au.len == 0) { buf_free(&au); return; }

    if (key && ps_seen) {
        t->pending.kind = t->kind;
        bool changed = !t->ready || t->pending.sps_len != t->cfg.sps_len || memcmp(t->pending.sps, t->cfg.sps, (size_t)t->cfg.sps_len) ||
                       t->pending.pps_len != t->cfg.pps_len || memcmp(t->pending.pps, t->cfg.pps, (size_t)t->cfg.pps_len);
        if (changed && codec_video_ready(&t->pending)) {
            if (t->ready) run_reset(c, "video parameters changed");
            t->cfg = t->pending;
            t->ready = true;
            t->timescale = 90000;
            log_info("%s: %s %s %dx%d", c->name, t->name, t->cfg.codecs, t->cfg.width, t->cfg.height);
        }
    }
    if (!t->ready) { buf_free(&au); return; }

    /* not in a run: hold on to the picture group in progress only */
    if (!c->running && key) chunk_clear(&t->cur);
    if (!c->running && t->cur.n == 0 && !key) { buf_free(&au); return; }
    if (c->running && t->cur.n == 0) {
        /* joining a run: from the first key frame at or after the chunk being filled */
        if (!key || pts < c->bound[t->closed] - TOL_V) { buf_free(&au); return; }
        t->base = dts - c->epoch;
    }
    add_sample(t, au.d, au.len, pts, dts, key, 3600);
    buf_free(&au);
    if (key && t == &c->tr[c->master]) master_key(c, pts, dts);
    try_close(c, t);
    /* a track that has stopped must not hold the others up for ever */
    if (c->running && t == &c->tr[c->master] && t->n_done >= 4) run_reset(c, "a track has no data");
}

static void audio_pes(struct channel *c, struct track *t, const uint8_t *d, size_t len, int64_t pts)
{
    if (pts != NOTS && t->adts.len == 0) {
        if (t->next_apts != NOTS && llabs(pts - t->next_apts) > 9000 && c->running) run_reset(c, "audio time stamps jumped");
        if (t->next_apts == NOTS || llabs(pts - t->next_apts) > 9000) t->next_apts = pts;
    }
    buf_add(&t->adts, d, len);
    size_t at = 0;
    while (t->adts.len - at >= 7) {
        int rate, ch, aot, hdr;
        int flen = adts_parse(t->adts.d + at, t->adts.len - at, &rate, &ch, &aot, &hdr);
        if (!flen) { at++; continue; }              /* not a frame start: look on */
        if ((size_t)flen > t->adts.len - at) break;
        if (!t->ready || rate != t->cfg.rate || ch != t->cfg.channels || aot != t->cfg.aot) {
            if (t->ready) run_reset(c, "audio format changed");
            memset(&t->cfg, 0, sizeof t->cfg);
            t->cfg.kind = TK_AAC; t->cfg.rate = rate; t->cfg.channels = ch; t->cfg.aot = aot;
            snprintf(t->cfg.codecs, sizeof t->cfg.codecs, "mp4a.40.%d", aot);
            t->timescale = (uint32_t)rate;
            t->ready = true;
            log_info("%s: %s %s %d Hz %d ch", c->name, t->name, t->cfg.codecs, rate, ch);
        }
        if (t->next_apts != NOTS) {
            int64_t pts_f = t->next_apts;
            bool take = true;
            if (!c->running) {
                /* keep about two seconds in hand for the run to start from */
                while (t->cur.n > 0 && pts_f - t->cur.s[0].pts > 2 * 90000) drop_head(t, 1);
            } else if (t->cur.n == 0) {
                if (pts_f < c->bound[t->closed] - TOL_A) take = false;
                else t->base = (int64_t)(((double)(pts_f - c->epoch) * rate) / 90000.0 + 0.5);
            }
            if (take) add_sample(t, t->adts.d + at + hdr, (size_t)(flen - hdr), pts_f, pts_f, true, 1024);
            t->a_count++;
            t->next_apts += (int64_t)(1024.0 * 90000.0 / rate + 0.5);
        }
        at += (size_t)flen;
    }
    if (at) { memmove(t->adts.d, t->adts.d + at, t->adts.len - at); t->adts.len -= at; }
    if (t->adts.len > 65536) t->adts.len = 0;
    try_close(c, t);
}

/* ---- PES -------------------------------------------------------------- */
static int64_t unwrap(int64_t last, int64_t v33)
{
    if (last == NOTS) return v33;
    int64_t base = last & ~((1LL << 33) - 1);
    int64_t v = base | v33;
    if (v - last > (1LL << 32)) v -= 1LL << 33;
    else if (last - v > (1LL << 32)) v += 1LL << 33;
    return v;
}
static int64_t rd_ts(const uint8_t *p)
{
    return ((int64_t)(p[0] & 0x0E) << 29) | ((int64_t)p[1] << 22) | ((int64_t)(p[2] & 0xFE) << 14) | ((int64_t)p[3] << 7) | (p[4] >> 1);
}

static void pes_done(struct channel *c, struct track *t)
{
    const uint8_t *d = t->pes.d;
    size_t len = t->pes.len;
    if (len < 9 || d[0] || d[1] || d[2] != 1) return;
    size_t hl = (size_t)d[8] + 9;
    if (hl > len) return;
    int64_t pts = NOTS, dts = NOTS;
    if ((d[7] & 0x80) && hl >= 14) pts = rd_ts(d + 9);
    if ((d[7] & 0x40) && hl >= 19) dts = rd_ts(d + 14);
    if (pts != NOTS) {
        int64_t lead = dts != NOTS ? ((pts - dts) & ((1LL << 33) - 1)) : 0;    /* how far decoding runs ahead */
        if (lead > 10 * 90000) lead = 0;
        int64_t u = unwrap(t->last_pts, pts);
        if (t->last_pts != NOTS && llabs(u - t->last_pts) > JUMP) {
            run_reset(c, "time stamps jumped");
            /* the other tracks follow the same clock: let them start afresh too */
            for (int i = 0; i < c->n_tr; i++) c->tr[i].last_pts = NOTS;
            u = pts;
        }
        t->last_pts = u;
        pts = u;
        dts = u - lead;
    }
    t->last_data_ns = clock_now_ns();
    if (t->kind == TK_AAC) audio_pes(c, t, d + hl, len - hl, pts);
    else if (pts != NOTS) video_au(c, t, d + hl, len - hl, pts, dts);
}

/* ---- transport stream -------------------------------------------------- */
struct pmt_ctx { struct channel *c; int idx; };

static void tracks_from_pmts(struct channel *c, const struct program *progs)
{
    struct { int pid, kind; } want[MAX_TRACKS];
    int n = 0, nv = 0, na = 0;
    bool other_audio = false;
    for (int p = 0; p < c->n_prog; p++) {
        for (int e = 0; e < progs[p].n_es; e++) {
            int st = progs[p].es[e].stream_type, kind = 0, pid = progs[p].es[e].pid;
            if (st == 0x1B) kind = TK_H264; else if (st == 0x24) kind = TK_HEVC; else if (st == 0x0F) kind = TK_AAC;
            if (st == 0x03 || st == 0x04 || st == 0x11 || st == 0x81 || st == 0x06) other_audio = true;
            if (!kind) continue;
            bool dup = false;
            for (int i = 0; i < n; i++) if (want[i].pid == pid) dup = true;
            if (dup) continue;
            if (kind == TK_AAC) { if (na >= 1) continue; na++; }       /* one audio track for now */
            else nv++;
            if (n < MAX_TRACKS) { want[n].pid = pid; want[n].kind = kind; n++; }
        }
    }
    bool same = n == c->n_tr;
    for (int i = 0; same && i < n; i++) same = c->tr[i].pid == want[i].pid && c->tr[i].kind == want[i].kind;
    if (same) return;

    run_reset(c, "the stream's programs changed");
    for (int i = 0; i < c->n_tr; i++) {
        struct track *t = &c->tr[i];
        buf_free(&t->pes); buf_free(&t->adts); buf_free(&t->cur.data); free(t->cur.s);
    }
    memset(c->tr, 0, sizeof c->tr);
    c->n_tr = n;
    c->master = -1;
    int vi = 0, ai = 0;
    for (int i = 0; i < n; i++) {
        struct track *t = &c->tr[i];
        t->pid = want[i].pid; t->kind = want[i].kind; t->cc = -1;
        t->last_pts = NOTS; t->next_apts = NOTS;
        if (t->kind == TK_AAC) snprintf(t->name, sizeof t->name, "a%d", ai++);
        else { snprintf(t->name, sizeof t->name, "v%d", vi++); if (c->master < 0) c->master = i; }
    }
    c->cur_layout = -1;
    if (c->master < 0) note(c, "no H.264 or HEVC video in the stream");
    else if (na == 0 && other_audio) note(c, "%d video rendition(s), NO SOUND: the audio is not AAC (ADTS), which is all that can be packaged", nv);
    else note(c, "%d video rendition(s), %d audio", nv, na);
}

static void on_pmt(void *opaque, const uint8_t *sec, int len)
{
    struct pmt_ctx *x = opaque;
    struct channel *c = x->c;
    static __thread struct program *progs;
    if (!progs) progs = calloc(MAX_PROGS, sizeof *progs);
    if (!psi_section_ok(sec, len, 2)) return;
    struct program p;
    memset(&p, 0, sizeof p);
    if (!psi_parse_pmt(sec, len, &p)) return;
    if (p.number != c->prog[x->idx].number) return;
    progs[x->idx] = p;
    c->prog[x->idx].parsed = true;
    for (int i = 0; i < c->n_prog; i++) if (!c->prog[i].parsed) return;
    tracks_from_pmts(c, progs);
}

static void on_pat(void *opaque, const uint8_t *sec, int len)
{
    struct channel *c = opaque;
    if (!psi_section_ok(sec, len, 0)) return;
    uint16_t ts_id, number, pmt_pid; uint8_t ver;
    if (!psi_pat_find(sec, len, 0, &ts_id, &ver, &number, &pmt_pid)) return;
    uint16_t on[MAX_PROGS], op[MAX_PROGS];
    int k = psi_pat_others(sec, len, number, on, op, MAX_PROGS - 1);
    int n = 1 + k;
    bool same = c->have_pat && n == c->n_prog && c->prog[0].number == number && c->prog[0].pmt_pid == pmt_pid;
    for (int i = 0; same && i < k; i++) same = c->prog[i + 1].number == on[i] && c->prog[i + 1].pmt_pid == op[i];
    if (same) return;
    c->have_pat = true;
    c->n_prog = n;
    c->prog[0].number = number; c->prog[0].pmt_pid = pmt_pid; c->prog[0].parsed = false;
    for (int i = 0; i < k; i++) { c->prog[i + 1].number = on[i]; c->prog[i + 1].pmt_pid = op[i]; c->prog[i + 1].parsed = false; }
    for (int i = 0; i < n; i++) section_asm_reset(c->pmt_asm[i]);
}

static void ts_packet(struct channel *c, const uint8_t *p)
{
    int pid = ((p[1] & 0x1F) << 8) | p[2];
    bool pusi = p[1] & 0x40;
    int afc = (p[3] >> 4) & 3, cc = p[3] & 15;
    if (pid == 0x1FFF || (p[1] & 0x80) || !(afc & 1)) return;
    int off = 4;
    if (afc & 2) off += 1 + p[4];
    if (off >= 188) return;
    const uint8_t *pl = p + off;
    int plen = 188 - off;

    if (pid == 0) { section_asm_push(c->pat_asm, pl, plen, pusi, on_pat, c); return; }
    for (int i = 0; i < c->n_prog; i++) {
        if (pid == c->prog[i].pmt_pid) {
            struct pmt_ctx x = { c, i };
            section_asm_push(c->pmt_asm[i], pl, plen, pusi, on_pmt, &x);
            return;
        }
    }
    for (int i = 0; i < c->n_tr; i++) {
        struct track *t = &c->tr[i];
        if (t->pid != pid) continue;
        if (t->cc >= 0 && cc == t->cc) return;                         /* duplicate */
        if (t->cc >= 0 && cc != ((t->cc + 1) & 15)) {
            /* what exactly went missing, for telling a lost datagram (7 packets, every
             * track at once) from a fault in one stream of the source */
            bool flagged = (afc & 2) && p[4] > 0 && (p[5] & 0x80);
            int missing = (cc - t->cc - 1) & 15;
            log_info("%s: %s (pid %d) skipped %d packet(s) or more: counter %d then %d%s", c->name, t->name, pid, missing,
                     t->cc, cc, flagged ? " (the source marked a discontinuity here)" : "");
            c->cc_errors++;
            t->pes_open = false;                                      /* this unit is broken */
            /* a hole in either kind of track would leave sound and picture out of step: start cleanly */
            if (c->running) run_reset(c, "packets lost");
            t->next_apts = NOTS; t->adts.len = 0;
        }
        t->cc = cc;
        if (pusi) {
            if (t->pes_open) pes_done(c, t);
            t->pes.len = 0;
            t->pes_open = true;
        }
        if (t->pes_open) {
            buf_add(&t->pes, pl, (size_t)plen);
            if (t->pes.len > 8 * 1024 * 1024) t->pes_open = false;
            /* an audio unit says how long it is: no need to wait for the next one */
            if (t->kind == TK_AAC && t->pes.len >= 6) {
                size_t want = ((size_t)t->pes.d[4] << 8) | t->pes.d[5];
                if (want && t->pes.len >= want + 6) { pes_done(c, t); t->pes_open = false; t->pes.len = 0; }
            }
        }
        return;
    }
}

/* ---- receiving ---------------------------------------------------------- */
#define RXQ_BYTES (32u * 1024 * 1024)

static void rxq_put(struct channel *c, const uint8_t *d, size_t n)
{
    pthread_mutex_lock(&c->rx_lock);
    if (c->rx_used + n + 2 > c->rx_cap) {
        c->queue_dropped++;
    } else {
        uint8_t h[2] = { (uint8_t)(n >> 8), (uint8_t)n };
        for (int k = 0; k < 2; k++) { c->rxq[c->rx_w] = h[k]; c->rx_w = (c->rx_w + 1) % c->rx_cap; }
        size_t first = c->rx_cap - c->rx_w < n ? c->rx_cap - c->rx_w : n;
        memcpy(c->rxq + c->rx_w, d, first);
        memcpy(c->rxq, d + first, n - first);
        c->rx_w = (c->rx_w + n) % c->rx_cap;
        c->rx_used += n + 2;
        if (c->rx_used > c->rx_peak) c->rx_peak = c->rx_used;
        pthread_cond_signal(&c->rx_cv);
    }
    pthread_mutex_unlock(&c->rx_lock);
}

/* One datagram into d (65536 bytes); 0 after waiting half a second for nothing. */
static size_t rxq_get(struct channel *c, uint8_t *d)
{
    size_t n = 0;
    pthread_mutex_lock(&c->rx_lock);
    if (c->rx_used == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 500000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&c->rx_cv, &c->rx_lock, &ts);
    }
    if (c->rx_used >= 2) {
        n = (size_t)c->rxq[c->rx_r] << 8; c->rx_r = (c->rx_r + 1) % c->rx_cap;
        n |= c->rxq[c->rx_r]; c->rx_r = (c->rx_r + 1) % c->rx_cap;
        size_t first = c->rx_cap - c->rx_r < n ? c->rx_cap - c->rx_r : n;
        memcpy(d, c->rxq + c->rx_r, first);
        memcpy(d + first, c->rxq, n - first);
        c->rx_r = (c->rx_r + n) % c->rx_cap;
        c->rx_used -= n + 2;
    }
    pthread_mutex_unlock(&c->rx_lock);
    return n;
}

static void *rx_thread(void *arg)
{
    struct channel *c = arg;
    char err[256];
    struct udp_addr a;
    struct udp_join j;
    int fd = -1;
    if (udp_parse(c->input, &a, err, sizeof err) != 0) { note(c, "input: %s", err); return NULL; }
    if (a.bufsize == 0) a.bufsize = 16 * 1024 * 1024;
    int64_t last_rx = 0;
    uint8_t dg[65536];
    while (!g_pack.stop) {
        if (fd < 0) {
            fd = udp_open_rx_join(&a, &j, err, sizeof err);
            if (fd < 0) { note(c, "input: %s", err); sleep(2); continue; }
            int got = 0; socklen_t gl = sizeof got;
            if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &gl) == 0) c->rcvbuf = got;
            if (got < 4 * 1024 * 1024)
                log_warn("%s: the socket buffer is only %d kB (net.core.rmem_max limits it): bursts may be lost", c->name, got / 1024);
        }
        struct pollfd pf = { fd, POLLIN, 0 };
        int r = poll(&pf, 1, 500);
        int64_t now_ns = clock_now_ns();
        if (r > 0) {
            struct iovec iov = { dg, sizeof dg };
            char ctl[64];
            struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
            ssize_t n = recvmsg(fd, &m, 0);
            if (n > 0) {
                for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
                    if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SO_RXQ_OVFL) {
                        uint32_t v; memcpy(&v, CMSG_DATA(h), sizeof v);
                        c->sock_dropped = v;
                    }
                rxq_put(c, dg, (size_t)n);
                __atomic_fetch_add(&c->rx_bytes, (uint64_t)n, __ATOMIC_RELAXED);
                last_rx = now_ns;
                c->last_rx_ns = now_ns;
            }
        } else {
            udp_join_tick(&j, fd, last_rx, now_ns);
        }
    }
    if (fd >= 0) close(fd);
    return NULL;
}

void *chan_thread(void *arg)
{
    struct channel *c = arg;
    c->pat_asm = calloc(1, sizeof(struct section_asm));
    for (int i = 0; i < MAX_PROGS; i++) c->pmt_asm[i] = calloc(1, sizeof(struct section_asm));
    pthread_mutex_init(&c->rx_lock, NULL);
    pthread_cond_init(&c->rx_cv, NULL);
    c->rx_cap = RXQ_BYTES;
    c->rxq = malloc(c->rx_cap);
    pthread_create(&c->rx_th, NULL, rx_thread, c);

    int64_t last_min = 0;
    uint8_t *dg = malloc(65536);
    while (!g_pack.stop) {
        ssize_t n = (ssize_t)rxq_get(c, dg);
        if (n > 0) {
            const uint8_t *d = dg;
            if (n >= 12 + 188 && (d[0] & 0xC0) == 0x80 && d[0] != 0x47 && d[12] == 0x47) { d += 12; n -= 12; }   /* RTP */
            for (ssize_t i = 0; i + 188 <= n; i += 188) {
                if (d[i] != 0x47) continue;
                c->packets++;
                ts_packet(c, d + i);
            }
        } else {
            int64_t last = c->last_rx_ns;
            if (c->running && last && clock_now_ns() - last > 5000000000LL) run_reset(c, "the input stopped");
        }
        int64_t ms = now_ms();
        if (ms - last_min > 60000) { last_min = ms; chan_retention(c, ms); }
        /* the input's bit rate, over the last few seconds */
        int64_t ns = clock_now_ns();
        if (ns - c->rate_ns > 3000000000LL) {
            uint64_t got = __atomic_load_n(&c->rx_bytes, __ATOMIC_RELAXED);
            pthread_mutex_lock(&c->lock);
            c->rx_bps = c->rate_ns ? (double)(got - c->rate_bytes) * 8e9 / (double)(ns - c->rate_ns) : 0;
            c->rate_bytes = got; c->rate_ns = ns;
            pthread_mutex_unlock(&c->lock);
        }
    }
    pthread_join(c->rx_th, NULL);
    free(dg);
    return NULL;
}
