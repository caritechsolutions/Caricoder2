/*
 * cariedge - the edge of the CARI-IPTV delivery chain
 * Copyright (c) 2026 CariTech Solutions
 *
 *   cariedge serve --config /etc/cariedge/cariedge.conf
 *
 * The configuration, one setting per line:
 *   name edge1
 *   port 8843                      HTTPS for viewers
 *   admin_port 8844                status page and announcements: local network only
 *   bind 0.0.0.0                   (admin_bind too)
 *   cache_dir /var/lib/cariedge
 *   cache_gb 50                    the most the cache may hold
 *   keep_hours 48                  nothing is kept longer than this
 *   origin http://10.0.0.5:8560    the packager, for an edge beside it. Without it the
 *                                  edge fetches from the parent the middleware names.
 *   middleware https://tv.example.com
 *   edge_id 3
 *   edge_secret ...                both from the middleware's Edges page
 *   cert /etc/cariedge/cert.pem    kept up to date by the middleware once it has one;
 *   key /etc/cariedge/key.pem      until then the edge makes a self-signed one
 *   max_connections 4000
 *   prefetch active|all            which announced chunks to fetch ahead of viewers
 *   verify yes|no                  check certificates of the middleware, the parent and VOD servers
 *                                  (never for a server named by a local network address)
 */
#include "edge.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"

struct edge g;

static void on_signal(int sig) { (void)sig; g.stop = true; }

static void trim_slash(char *s) { size_t n = strlen(s); while (n && s[n - 1] == '/') s[--n] = 0; }

static int load_config(const char *path, char *err, size_t errlen)
{
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); return -1; }
    snprintf(g.name, sizeof g.name, "edge");
    snprintf(g.cache_dir, sizeof g.cache_dir, "/var/lib/cariedge");
    g.port = 8843; g.cache_gb = 20; g.keep_hours = 48; g.max_conn = 4000; g.verify = true; g.report_s = 10; g.sweep_s = 60;
    char line[1024]; int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *k = strtok(line, " \t\r\n"), *v = strtok(NULL, " \t\r\n");
        if (!k) continue;
        if (!v) { snprintf(err, errlen, "line %d: %s needs a value", ln, k); fclose(f); return -1; }
#define STR(name, field) if (!strcmp(k, name)) { snprintf(field, sizeof field, "%s", v); continue; }
        STR("name", g.name) STR("bind", g.bind) STR("admin_bind", g.admin_bind) STR("cache_dir", g.cache_dir)
        STR("origin", g.origin) STR("middleware", g.middleware) STR("edge_id", g.edge_id) STR("edge_secret", g.edge_secret)
        STR("cert", g.cert_file) STR("key", g.key_file)
        if (!strcmp(k, "port")) g.port = atoi(v);
        else if (!strcmp(k, "admin_port")) g.admin_port = atoi(v);
        else if (!strcmp(k, "cache_gb")) g.cache_gb = atof(v);
        else if (!strcmp(k, "keep_hours")) g.keep_hours = atoi(v);
        else if (!strcmp(k, "max_connections")) g.max_conn = atoi(v);
        else if (!strcmp(k, "sweep_seconds")) g.sweep_s = atoi(v) > 0 ? atoi(v) : 60;
        else if (!strcmp(k, "prefetch")) g.prefetch_all = !strcmp(v, "all");
        else if (!strcmp(k, "verify")) g.verify = strcmp(v, "no") != 0;
        else { snprintf(err, errlen, "line %d: %s is not a setting", ln, k); fclose(f); return -1; }
    }
    fclose(f);
    trim_slash(g.origin); trim_slash(g.middleware);
    if (!g.admin_port) g.admin_port = g.port + 1;
    if (g.port <= 0 || g.admin_port == g.port) { snprintf(err, errlen, "port and admin_port must be set and differ"); return -1; }
    if (g.keep_hours < 1 || g.cache_gb <= 0 || g.max_conn < 1) { snprintf(err, errlen, "keep_hours, cache_gb and max_connections must be above zero"); return -1; }
    if (!g.middleware[0]) { snprintf(err, errlen, "middleware is not set: the edge gets its signing keys from it"); return -1; }
    if (!g.edge_id[0] || !g.edge_secret[0]) { snprintf(err, errlen, "edge_id and edge_secret are not set (the middleware's Edges page gives them)"); return -1; }
    if ((g.cert_file[0] != 0) != (g.key_file[0] != 0)) { snprintf(err, errlen, "cert and key go together"); return -1; }
    return 0;
}

int main(int argc, char **argv)
{
    const char *config = "/etc/cariedge/cariedge.conf";
    if (argc >= 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "version"))) { printf("cariedge %s\n", CARIEDGE_VERSION); return 0; }
    if (argc < 2 || strcmp(argv[1], "serve")) { fprintf(stderr, "cariedge %s\nusage: cariedge serve [--config FILE]\n", CARIEDGE_VERSION); return 2; }
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) config = argv[++i];
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    char err[400];
    pthread_rwlock_init(&g.lock, NULL);
    if (load_config(config, err, sizeof err) != 0) { fprintf(stderr, "cariedge: %s\n", err); return 1; }
    if (cache_init() != 0) { fprintf(stderr, "cariedge: %s: %s\n", g.cache_dir, strerror(errno)); return 1; }
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal); signal(SIGPIPE, SIG_IGN);
    g.started_ms = now_ms();
    if (serve_start(err, sizeof err) != 0) { fprintf(stderr, "cariedge: %s\n", err); return 1; }
    if (admin_start(err, sizeof err) != 0) { fprintf(stderr, "cariedge: status port %d: %s\n", g.admin_port, err); return 1; }
    char sha[65];
    cert_fingerprint(sha);
    log_info("cariedge %s (%s): viewers on port %d (HTTPS%s), status page on port %d, cache in %s (%.0f GB, %d h)", CARIEDGE_VERSION, g.name,
            g.port, !strcmp(sha, "self-signed") ? ", self-signed certificate for now" : "", g.admin_port, g.cache_dir, g.cache_gb, g.keep_hours);
    pthread_t rt;
    pthread_create(&rt, NULL, report_thread, NULL);
    while (!g.stop) usleep(200000);
    pthread_join(rt, NULL);
    log_info("stopped");
    return 0;
}
