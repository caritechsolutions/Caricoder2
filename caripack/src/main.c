/*
 * caripack - CMAF packager and timeshift recorder
 * Copyright (c) 2026 CariTech Solutions
 *
 *   caripack serve --config /etc/caripack/caripack.conf
 *
 * The configuration, one setting per line:
 *   dir /var/lib/caripack          where the recordings are kept
 *   port 8560                      streams (the only port to put behind a proxy)
 *   announce http://10.0.0.6:8844  an edge's status port: told of each new chunk (may repeat)
 *   admin_port 8561                status page and numbers (port + 1 unless set); admin_bind too
 *   bind 0.0.0.0
 *   channel NAME udp://239.1.1.1:5000 [hours=24] [chunk=4] [encrypt=yes]
 */
#include "pack.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"

#define CARIPACK_VERSION "0.3.0"

const char *caripack_version(void) { return CARIPACK_VERSION; }

struct pack g_pack;

static void on_signal(int sig) { (void)sig; g_pack.stop = true; }

static int load_config(const char *path, char *err, size_t errlen)
{
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); return -1; }
    snprintf(g_pack.dir, sizeof g_pack.dir, "/var/lib/caripack");
    g_pack.port = 8560;
    char line[1024];
    int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *w[16]; int n = 0;
        for (char *t = strtok(line, " \t\r\n"); t && n < 16; t = strtok(NULL, " \t\r\n")) w[n++] = t;
        if (n == 0) continue;
        if (!strcmp(w[0], "dir") && n == 2) snprintf(g_pack.dir, sizeof g_pack.dir, "%s", w[1]);
        else if (!strcmp(w[0], "port") && n == 2) g_pack.port = atoi(w[1]);
        else if (!strcmp(w[0], "bind") && n == 2) snprintf(g_pack.bind, sizeof g_pack.bind, "%s", w[1]);
        else if (!strcmp(w[0], "announce") && n == 2) {
            if (g_pack.n_announce >= MAX_ANNOUNCE || strncmp(w[1], "http://", 7)) { snprintf(err, errlen, "line %d: announce takes http://ADDRESS:PORT (an edge's status port), %d at most", ln, MAX_ANNOUNCE); fclose(f); return -1; }
            snprintf(g_pack.announce[g_pack.n_announce++], sizeof g_pack.announce[0], "%s", w[1]);
        }
        else if (!strcmp(w[0], "admin_port") && n == 2) g_pack.admin_port = atoi(w[1]);
        else if (!strcmp(w[0], "admin_bind") && n == 2) snprintf(g_pack.admin_bind, sizeof g_pack.admin_bind, "%s", w[1]);
        else if (!strcmp(w[0], "channel") && n >= 3) {
            if (g_pack.n_ch >= MAX_CHANNELS) { snprintf(err, errlen, "too many channels"); fclose(f); return -1; }
            for (const char *p = w[1]; *p; p++)
                if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) {
                    snprintf(err, errlen, "line %d: a channel name is letters, digits, - and _ only", ln); fclose(f); return -1;
                }
            if (!strcmp(w[1], "status") || !strcmp(w[1], "health")) { snprintf(err, errlen, "line %d: a channel cannot be called %s", ln, w[1]); fclose(f); return -1; }
            struct channel *c = calloc(1, sizeof *c);
            snprintf(c->name, sizeof c->name, "%s", w[1]);
            snprintf(c->input, sizeof c->input, "%s", w[2]);
            c->hours = 24; c->chunk_s = 4; c->encrypt = true;
            for (int i = 3; i < n; i++) {
                if (!strncmp(w[i], "hours=", 6)) c->hours = atoi(w[i] + 6);
                else if (!strncmp(w[i], "chunk=", 6)) c->chunk_s = atoi(w[i] + 6);
                else if (!strncmp(w[i], "encrypt=", 8)) c->encrypt = !strcmp(w[i] + 8, "yes");
                else { snprintf(err, errlen, "line %d: unknown setting %s", ln, w[i]); fclose(f); return -1; }
            }
            if (c->hours < 1 || c->chunk_s < 1 || c->chunk_s > 30) { snprintf(err, errlen, "line %d: hours must be 1 or more, chunk 1 to 30", ln); fclose(f); return -1; }
            g_pack.ch[g_pack.n_ch++] = c;
        } else { snprintf(err, errlen, "line %d: not understood", ln); fclose(f); return -1; }
    }
    fclose(f);
    if (!g_pack.admin_port) g_pack.admin_port = g_pack.port + 1;
    if (g_pack.admin_port == g_pack.port) { snprintf(err, errlen, "admin_port must differ from port"); return -1; }
    return 0;
}

int main(int argc, char **argv)
{
    const char *config = "/etc/caripack/caripack.conf";
    if (argc >= 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "version"))) { printf("caripack %s\n", CARIPACK_VERSION); return 0; }
    if (argc < 2 || strcmp(argv[1], "serve")) {
        fprintf(stderr, "caripack %s\nusage: caripack serve [--config FILE] [--verbose]\n", CARIPACK_VERSION);
        return 2;
    }
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) config = argv[++i];
        else if (!strcmp(argv[i], "--verbose")) log_level = LOG_DBG;
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    char err[256];
    if (load_config(config, err, sizeof err) != 0) { fprintf(stderr, "caripack: %s\n", err); return 1; }
    if (mkdir(g_pack.dir, 0755) != 0 && errno != EEXIST) { fprintf(stderr, "caripack: %s: %s\n", g_pack.dir, strerror(errno)); return 1; }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < g_pack.n_ch; i++) {
        struct channel *c = g_pack.ch[i];
        snprintf(c->dir, sizeof c->dir, "%s/%s", g_pack.dir, c->name);
        if (chan_open(c, err, sizeof err) != 0) { fprintf(stderr, "caripack: %s\n", err); return 1; }
        chan_retention(c, now_ms());
        chan_measure(c);
    }
    g_pack.started_ms = now_ms();
    if (web_start(&g_pack, err, sizeof err) != 0) { fprintf(stderr, "caripack: http: %s\n", err); return 1; }
    log_info("caripack %s: %d channel(s), recordings in %s, streams on port %d, status page on port %d", CARIPACK_VERSION, g_pack.n_ch, g_pack.dir, g_pack.port, g_pack.admin_port);
    announce_start();
    for (int i = 0; i < g_pack.n_ch; i++) pthread_create(&g_pack.ch[i]->th, NULL, chan_thread, g_pack.ch[i]);
    while (!g_pack.stop) usleep(200000);
    for (int i = 0; i < g_pack.n_ch; i++) pthread_join(g_pack.ch[i]->th, NULL);
    announce_stop();
    log_info("stopped");
    return 0;
}
