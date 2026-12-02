/*
 * cariedge - tokens
 *
 *   kid.iat.exp.uid.cc.scope.nonce.signature
 *
 * signature = base64url(HMAC-SHA256(key[kid], everything before the last dot)).
 * scope is the channel's name on the packager, or * (edges among themselves).
 */
#include "edge.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

static void b64url(const uint8_t *in, int n, char *out)
{
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    int o = 0;
    for (int i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = T[v >> 18 & 63]; out[o++] = T[v >> 12 & 63];
        if (i + 1 < n) out[o++] = T[v >> 6 & 63];
        if (i + 2 < n) out[o++] = T[v & 63];
    }
    out[o] = 0;
}

void sha256_hex(const void *d, size_t n, char out[65])
{
    uint8_t h[32]; unsigned hl = 0;
    EVP_Digest(d, n, h, &hl, EVP_sha256(), NULL);
    for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", h[i]);
}

static bool sign(const char *kid, const char *msg, size_t n, char sig[48])
{
    uint8_t key[64]; int kl = 0;
    pthread_rwlock_rdlock(&g.lock);
    for (int i = 0; i < g.n_keys; i++)
        if (!strcmp(g.keys[i].kid, kid)) { kl = g.keys[i].len; memcpy(key, g.keys[i].key, (size_t)kl); }
    pthread_rwlock_unlock(&g.lock);
    if (!kl) return false;
    uint8_t mac[32]; unsigned ml = 0;
    HMAC(EVP_sha256(), key, kl, (const uint8_t *)msg, n, mac, &ml);
    b64url(mac, 32, sig);
    return true;
}

int token_check(const char *tok, const char *channel, struct token *t, const char **why)
{
    memset(t, 0, sizeof *t);
    size_t n = strlen(tok);
    *why = "invalid";
    if (n < 20 || n > 300) return -1;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)tok[i]) && tok[i] != '.' && tok[i] != '-' && tok[i] != '_' && tok[i] != '*') return -1;
    char w[320];
    memcpy(w, tok, n + 1);
    char *f[8]; int nf = 0;
    for (char *p = w; nf < 8; ) { f[nf++] = p; p = strchr(p, '.'); if (!p) break; *p++ = 0; }
    if (nf != 8) return -1;
    if (strlen(f[0]) >= sizeof t->kid || strlen(f[4]) >= sizeof t->cc || strlen(f[5]) >= sizeof t->scope) return -1;
    const char *last = strrchr(tok, '.');
    char sig[48];
    if (!sign(f[0], tok, (size_t)(last - tok), sig)) { *why = "unknown key"; return -1; }
    if (strlen(sig) != strlen(f[7]) || CRYPTO_memcmp(sig, f[7], strlen(sig)) != 0) return -1;
    snprintf(t->kid, sizeof t->kid, "%s", f[0]);
    t->iat = strtoll(f[1], NULL, 10);
    t->exp = strtoll(f[2], NULL, 10);
    t->uid = strtoll(f[3], NULL, 10);
    snprintf(t->cc, sizeof t->cc, "%s", f[4]);
    snprintf(t->scope, sizeof t->scope, "%s", f[5]);
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = f[7]; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ULL; }
    t->id = h;
    int64_t now = now_ms() / 1000;
    if (t->exp <= now) { *why = "expired"; return -1; }
    if (t->iat > now + 300) return -1;
    if (strcmp(t->scope, "*") && (!channel || strcmp(t->scope, channel))) { *why = "wrong channel"; return -1; }
    if (t->uid > 0) {
        bool cut = false;
        pthread_rwlock_rdlock(&g.lock);
        for (int i = 0; i < g.n_revoked; i++) if (g.revoked[i].uid == t->uid && t->iat <= g.revoked[i].before) cut = true;
        pthread_rwlock_unlock(&g.lock);
        if (cut) { *why = "revoked"; return -1; }
    }
    return 0;
}

bool token_mint(char *out, size_t len, const char *scope, int seconds)
{
    char kid[12] = "";
    pthread_rwlock_rdlock(&g.lock);
    if (g.n_keys) snprintf(kid, sizeof kid, "%s", g.keys[0].kid);
    pthread_rwlock_unlock(&g.lock);
    if (!kid[0]) return false;
    uint8_t r[9]; char nonce[16];
    RAND_bytes(r, sizeof r);
    b64url(r, sizeof r, nonce);
    long long now = now_ms() / 1000;
    char msg[256], sig[48];
    int n = snprintf(msg, sizeof msg, "%s.%lld.%lld.0.XX.%s.%s", kid, now, now + seconds, scope, nonce);
    if (!sign(kid, msg, (size_t)n, sig)) return false;
    snprintf(out, len, "%s.%s", msg, sig);
    return true;
}
