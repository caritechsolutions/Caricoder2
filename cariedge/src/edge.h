/*
 * cariedge - the edge: checks tokens, caches and serves streams over HTTPS
 * Copyright (c) 2026 CariTech Solutions
 */
#ifndef CARIEDGE_H
#define CARIEDGE_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CARIEDGE_VERSION "0.2.0"

struct buf { uint8_t *d; size_t len, cap; };
void buf_add(struct buf *b, const void *p, size_t n);
void buf_str(struct buf *b, const char *s);
void buf_printf(struct buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void buf_free(struct buf *b);
int64_t now_ms(void);

/* ---- configuration and shared state ---------------------------------- */
#define MAX_KEYS     8
#define MAX_REVOKED  512
#define MAX_CHILDREN 32
#define MAX_VOD      8

struct sign_key { char kid[12]; uint8_t key[64]; int len; };
struct revoked  { long long uid; int64_t before; };          /* tokens of uid issued at or before */
struct vod_origin { int id; char url[256]; };                /* a VOD server: films and episodes */

struct edge {
    char name[64];
    int port, admin_port;
    char bind[64], admin_bind[64];
    char cache_dir[400];
    double cache_gb;
    int keep_hours;
    char origin[256];               /* the packager (an edge beside it), or empty: a parent from the middleware */
    char middleware[256];
    char edge_id[32], edge_secret[160];
    char cert_file[400], key_file[400];
    int max_conn;
    int sweep_s;                    /* how often the cache limits are applied */
    bool verify;                    /* check certificates of the middleware and the parent */
    bool prefetch_all;

    /* from the middleware (under lock) */
    pthread_rwlock_t lock;
    struct sign_key keys[MAX_KEYS]; int n_keys;
    struct revoked revoked[MAX_REVOKED]; int n_revoked;
    char parent[256];
    char children[MAX_CHILDREN][200]; int n_children;
    struct vod_origin vod[MAX_VOD]; int n_vod;
    int report_s;
    int64_t last_report_ok_ms;
    char report_note[200];

    int64_t started_ms;
    volatile bool stop;
    /* counters */
    uint64_t bytes_out, requests, hits, misses, upstream_fetches, upstream_errors, denied, prefetched;
    int connections;
    uint64_t cache_bytes; long cache_files;
    double mbps;
};
extern struct edge g;

/* ---- token.c ---------------------------------------------------------- */
struct token { char kid[12]; int64_t iat, exp; long long uid; char cc[4]; char scope[64]; uint64_t id; };
/* 0 valid; otherwise a reason is written (short, safe to send). */
int  token_check(const char *tok, const char *channel, struct token *out, const char **why);
/* A token of this edge's own, for asking its parent or telling its children. */
bool token_mint(char *out, size_t len, const char *scope, int seconds);
void sha256_hex(const void *d, size_t n, char out[65]);

/* ---- fetch.c ---------------------------------------------------------- */
struct fetch_opts { const char *method, *auth, *ctype; const void *body; size_t body_len; int timeout_s; };
/* The status, or -1 when the server could not be reached. cache_ctl (may be NULL) gets Cache-Control. */
int http_fetch(const char *url, const struct fetch_opts *o, struct buf *out, char *cache_ctl, size_t cc_len);

/* ---- cache.c ---------------------------------------------------------- */
struct blob { uint8_t *d; size_t len; int status; int max_age; };     /* d is malloc'd: free it */
int  cache_init(void);
/* A chunk or an initialisation: from disk, or fetched once however many ask. */
int  cache_chunk(const char *rel, struct blob *out, bool *hit);
/* A playlist or a key: kept in memory for as long as upstream allows. */
int  cache_small(const char *rel, struct blob *out, bool *hit, bool is_key);
void cache_sweep(void);                                               /* age and size limits */
bool upstream_url(const char *rel, char *url, size_t len);
/* Films and episodes are addressed as vod<server>_<folder>/<file>, e.g. vod1_movie-4/master.m3u8.
 * True for such a name; the server's number and the folder are given back. */
bool vod_name(const char *name, int *server, const char **folder);
/* Whether a playlist of this title named this key (or the key is named after the folder). */
bool vod_key_known(const char *name, const char *id);

/* ---- sessions (serve.c) ----------------------------------------------- */
void session_touch(const struct token *t, uint64_t who, const char *channel, size_t bytes);
bool channel_active(const char *channel);
/* Counts into JSON: "sessions":N,"channels":{..},"countries":{..} (no braces around) */
void sessions_json(struct buf *b);

/* ---- serve.c ---------------------------------------------------------- */
int  serve_start(char *err, size_t errlen);
bool tls_reload(char *err, size_t errlen);
void cert_fingerprint(char out[65]);

/* ---- report.c --------------------------------------------------------- */
void *report_thread(void *arg);
void announce(const char *body, size_t len);        /* fetch what was announced, tell the children */
int  admin_start(char *err, size_t errlen);

#endif
