/*
 * cariedge - the cache
 *
 * Chunks and initialisations never change: they are kept on disk, fetched
 * once however many viewers ask at the same moment. Playlists and keys are
 * small and short-lived: they are kept in memory (keys never touch the disk).
 */
#include "edge.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"

#define BUCKETS 4096

struct entry {
    struct entry *next;
    char *key;
    bool loading;                   /* someone is fetching it: wait */
    uint8_t *d; size_t len; int status, max_age;
    int64_t expires_ms;
    bool memory;                    /* a playlist or key held here (not a marker for a disk fetch) */
};
static struct entry *tab[BUCKETS];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;

static unsigned hash(const char *s) { unsigned h = 2166136261u; for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; } return h % BUCKETS; }
static struct entry *find(const char *key) { for (struct entry *e = tab[hash(key)]; e; e = e->next) if (!strcmp(e->key, key)) return e; return NULL; }
static struct entry *make(const char *key)
{
    struct entry *e = calloc(1, sizeof *e);
    e->key = strdup(key);
    unsigned h = hash(key);
    e->next = tab[h]; tab[h] = e;
    return e;
}
static void drop(struct entry *x)
{
    struct entry **pp = &tab[hash(x->key)];
    while (*pp && *pp != x) pp = &(*pp)->next;
    if (*pp) *pp = x->next;
    free(x->key); free(x->d); free(x);
}

int cache_init(void)
{
    if (mkdir(g.cache_dir, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

bool upstream_url(const char *rel, char *url, size_t len)
{
    if (g.origin[0]) { snprintf(url, len, "%s/%s", g.origin, rel); return true; }
    char parent[256], tok[320];
    pthread_rwlock_rdlock(&g.lock);
    snprintf(parent, sizeof parent, "%s", g.parent);
    pthread_rwlock_unlock(&g.lock);
    if (!parent[0] || !token_mint(tok, sizeof tok, "*", 120)) return false;
    snprintf(url, len, "%s/t/%s/%s", parent, tok, rel);
    return true;
}

static int from_upstream(const char *rel, struct buf *body, int *max_age)
{
    char url[1400], cc[200] = "";
    *max_age = 0;
    if (!upstream_url(rel, url, sizeof url)) return 503;
    struct fetch_opts o = { .timeout_s = 10 };
    __atomic_fetch_add(&g.upstream_fetches, 1, __ATOMIC_RELAXED);
    int st = http_fetch(url, &o, body, cc, sizeof cc);
    if (st < 0) { __atomic_fetch_add(&g.upstream_errors, 1, __ATOMIC_RELAXED); return 502; }
    const char *m = strstr(cc, "max-age=");
    if (m) *max_age = atoi(m + 8);
    if (strstr(cc, "no-store")) *max_age = 0;
    return st;
}

static void mkdirs(char *path)
{
    for (char *p = path + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(path, 0755); *p = '/'; }
}

static bool read_file(const char *path, struct blob *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode)) { fclose(f); return false; }
    out->d = malloc((size_t)st.st_size + 1);
    out->len = fread(out->d, 1, (size_t)st.st_size, f);
    fclose(f);
    out->status = 200; out->max_age = g.keep_hours * 3600;
    return out->len == (size_t)st.st_size;
}

int cache_chunk(const char *rel, struct blob *out, bool *hit)
{
    memset(out, 0, sizeof *out);
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", g.cache_dir, rel);
    *hit = true;
    if (read_file(path, out)) return 200;
    free(out->d); out->d = NULL;

    pthread_mutex_lock(&mu);
    struct entry *e = find(rel);
    if (e && e->loading) {                      /* someone else is fetching this chunk: wait for them */
        while ((e = find(rel)) && e->loading) pthread_cond_wait(&cv, &mu);
        pthread_mutex_unlock(&mu);
        if (read_file(path, out)) return 200;
        free(out->d); out->d = NULL;
        out->status = 502;
        return 502;
    }
    if (e && !e->loading && e->expires_ms > now_ms()) {     /* a recent failure: do not hammer upstream */
        int st = e->status;
        pthread_mutex_unlock(&mu);
        out->status = st;
        return st;
    }
    if (e) drop(e);
    e = make(rel);
    e->loading = true;
    pthread_mutex_unlock(&mu);

    *hit = false;
    struct buf body = { 0 };
    int max_age = 0;
    int st = from_upstream(rel, &body, &max_age);
    if (st == 200 && body.len) {
        char tmp[1300];
        snprintf(tmp, sizeof tmp, "%s.%lx.tmp", path, (unsigned long)pthread_self());
        mkdirs(tmp);
        FILE *f = fopen(tmp, "wb");
        bool ok = f && fwrite(body.d, 1, body.len, f) == body.len;
        if (f) ok = fclose(f) == 0 && ok;
        if (ok && rename(tmp, path) == 0) {
            __atomic_fetch_add(&g.cache_bytes, body.len, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g.cache_files, 1, __ATOMIC_RELAXED);
        } else { unlink(tmp); log_info("cache: cannot store %s: %s", path, strerror(errno)); }
        out->d = body.d; out->len = body.len; out->status = 200; out->max_age = g.keep_hours * 3600;
    } else {
        buf_free(&body);
        if (st == 200) st = 502;
        out->status = st;
    }
    pthread_mutex_lock(&mu);
    e = find(rel);
    if (e) {
        if (st == 200) drop(e);
        else { e->loading = false; e->status = st; e->expires_ms = now_ms() + 1000; }
    }
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return st;
}

int cache_small(const char *rel, struct blob *out, bool *hit, bool is_key)
{
    memset(out, 0, sizeof *out);
    *hit = true;
    pthread_mutex_lock(&mu);
    for (;;) {
        struct entry *e = find(rel);
        if (e && e->loading) { pthread_cond_wait(&cv, &mu); continue; }
        if (e && e->expires_ms > now_ms()) {
            out->status = e->status; out->max_age = e->max_age;
            if (e->len) { out->d = malloc(e->len + 1); memcpy(out->d, e->d, e->len); out->len = e->len; }
            pthread_mutex_unlock(&mu);
            return out->status;
        }
        if (e) drop(e);
        break;
    }
    struct entry *e = make(rel);
    e->loading = true; e->memory = true;
    pthread_mutex_unlock(&mu);

    *hit = false;
    struct buf body = { 0 };
    int max_age = 0;
    int st = from_upstream(rel, &body, &max_age);
    /* how long this answer may be reused here: what upstream says; a key for a few minutes; a failure for a second */
    int keep_ms = st == 200 ? (is_key ? 300000 : (max_age > 0 ? max_age * 1000 : 500)) : 1000;
    pthread_mutex_lock(&mu);
    e = find(rel);
    if (e) {
        e->loading = false; e->status = st; e->max_age = is_key ? 0 : max_age;
        e->expires_ms = now_ms() + keep_ms;
        if (st == 200 && body.len) { e->d = malloc(body.len); memcpy(e->d, body.d, body.len); e->len = body.len; }
    }
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    out->status = st; out->max_age = is_key ? 0 : max_age;
    if (st == 200) { out->d = body.d; out->len = body.len; } else buf_free(&body);
    return st;
}

/* ---- limits: age and size --------------------------------------------- */
struct item { char *path; off_t size; time_t mtime; };
static struct item *items; static size_t n_items, cap_items;

static void walk(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1300];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { walk(p); rmdir(p); /* goes only when empty */ continue; }
        if (n_items == cap_items) { cap_items = cap_items ? cap_items * 2 : 8192; items = realloc(items, cap_items * sizeof *items); }
        items[n_items++] = (struct item){ strdup(p), st.st_size, st.st_mtime };
    }
    closedir(d);
}
static int by_age(const void *a, const void *b)
{
    const struct item *x = a, *y = b;
    return x->mtime < y->mtime ? -1 : x->mtime > y->mtime;
}

void cache_sweep(void)
{
    n_items = 0;
    walk(g.cache_dir);
    qsort(items, n_items, sizeof *items, by_age);
    uint64_t total = 0; long files = 0;
    for (size_t i = 0; i < n_items; i++) total += (uint64_t)items[i].size;
    uint64_t limit = (uint64_t)(g.cache_gb * 1e9);
    time_t oldest = time(NULL) - (time_t)g.keep_hours * 3600;
    /* over the limit: the oldest go until there is a tenth to spare */
    uint64_t target = (limit && total > limit) ? limit - limit / 10 : UINT64_MAX;
    long gone = 0;
    for (size_t i = 0; i < n_items; i++) {
        bool old = items[i].mtime < oldest;
        bool stale_tmp = strstr(items[i].path, ".tmp") && items[i].mtime < time(NULL) - 120;
        if (!old && !stale_tmp && total <= target) continue;
        if (unlink(items[i].path) == 0) { total -= (uint64_t)items[i].size; gone++; }
    }
    files = (long)n_items - gone;
    for (size_t k = 0; k < n_items; k++) free(items[k].path);
    __atomic_store_n(&g.cache_bytes, total, __ATOMIC_RELAXED);
    __atomic_store_n(&g.cache_files, files, __ATOMIC_RELAXED);

    /* memory entries that have run out */
    pthread_mutex_lock(&mu);
    int64_t now = now_ms();
    for (int b = 0; b < BUCKETS; b++)
        for (struct entry **pp = &tab[b]; *pp; ) {
            struct entry *e = *pp;
            if (!e->loading && e->expires_ms < now) { *pp = e->next; free(e->key); free(e->d); free(e); }
            else pp = &e->next;
        }
    pthread_mutex_unlock(&mu);
}
