/*
 * caripack - telling the edges what has just been written
 *
 * Each published chunk is posted to every "announce" address of the
 * configuration (an edge's status port), so the edge has it before the first
 * viewer asks. A thread of its own does the posting: a slow or absent edge
 * never holds up the recording.
 *
 *   POST /announce      body: one "NAME c/v0/HOUR/SEQ.m4s" per line
 */
#include "pack.h"

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "log.h"

#define QMAX 256
static char *queue[QMAX]; static int q_head, q_tail, q_len;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t th; static bool started;

static bool post(const char *target, const char *body)
{
    if (strncmp(target, "http://", 7)) return false;
    char host[200], port[8] = "80";
    snprintf(host, sizeof host, "%s", target + 7);
    char *slash = strchr(host, '/'); if (slash) *slash = 0;
    char *colon = strrchr(host, ':'); if (colon) { snprintf(port, sizeof port, "%s", colon + 1); *colon = 0; }
    struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return false;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    struct timeval tv = { 2, 0 };
    bool ok = false;
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(fd, res->ai_addr, res->ai_addrlen) == 0) {
            char head[400];
            int n = snprintf(head, sizeof head, "POST /announce HTTP/1.1\r\nHost: %s:%s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                             host, port, strlen(body));
            if (send(fd, head, (size_t)n, MSG_NOSIGNAL) == n && send(fd, body, strlen(body), MSG_NOSIGNAL) == (ssize_t)strlen(body)) {
                char r[64];
                ssize_t got = recv(fd, r, sizeof r - 1, 0);
                ok = got > 12 && !strncmp(r + 9, "200", 3);
            }
        }
        close(fd);
    }
    freeaddrinfo(res);
    return ok;
}

static void *run(void *arg)
{
    (void)arg;
    bool down[MAX_ANNOUNCE] = { false };
    for (;;) {
        pthread_mutex_lock(&mu);
        while (!q_len && !g_pack.stop) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1;
            pthread_cond_timedwait(&cv, &mu, &ts);
        }
        if (!q_len) { pthread_mutex_unlock(&mu); return NULL; }
        char *body = queue[q_head]; q_head = (q_head + 1) % QMAX; q_len--;
        pthread_mutex_unlock(&mu);
        for (int i = 0; i < g_pack.n_announce; i++) {
            bool ok = post(g_pack.announce[i], body);
            if (!ok && !down[i]) log_err("announce: %s does not answer (viewers there wait for chunks until it does)", g_pack.announce[i]);
            if (ok && down[i]) log_info("announce: %s answers again", g_pack.announce[i]);
            down[i] = !ok;
            __atomic_fetch_add(ok ? &g_pack.announced : &g_pack.announce_failed, 1, __ATOMIC_RELAXED);
        }
        free(body);
    }
}

void announce_start(void)
{
    if (!g_pack.n_announce) return;
    started = true;
    pthread_create(&th, NULL, run, NULL);
}
void announce_stop(void) { if (started) { pthread_cond_broadcast(&cv); pthread_join(th, NULL); } }

/* Takes body (malloc'd). */
void announce_chunk(char *body)
{
    if (!started) { free(body); return; }
    pthread_mutex_lock(&mu);
    if (q_len == QMAX) { free(body); pthread_mutex_unlock(&mu); return; }     /* the edges are behind: they will fetch on demand */
    queue[q_tail] = body; q_tail = (q_tail + 1) % QMAX; q_len++;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
}
