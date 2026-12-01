/*
 * caripack - buffers, and the little codec syntax a packager needs
 * Copyright (c) 2026 CariTech Solutions
 */
#include "pack.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- buffer ----------------------------------------------------------- */
static void buf_need(struct buf *b, size_t n)
{
    if (b->len + n <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2 : 4096;
    while (cap < b->len + n) cap *= 2;
    b->d = realloc(b->d, cap);
    if (!b->d) abort();
    b->cap = cap;
}
void buf_add(struct buf *b, const void *p, size_t n) { buf_need(b, n); if (n) memcpy(b->d + b->len, p, n); b->len += n; }
void buf_zero(struct buf *b, size_t n) { buf_need(b, n); memset(b->d + b->len, 0, n); b->len += n; }
void buf_u8(struct buf *b, unsigned v) { uint8_t x = (uint8_t)v; buf_add(b, &x, 1); }
void buf_u16(struct buf *b, unsigned v) { uint8_t x[2] = { (uint8_t)(v >> 8), (uint8_t)v }; buf_add(b, x, 2); }
void buf_u24(struct buf *b, unsigned v) { uint8_t x[3] = { (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; buf_add(b, x, 3); }
void buf_u32(struct buf *b, uint32_t v) { uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; buf_add(b, x, 4); }
void buf_u64(struct buf *b, uint64_t v) { buf_u32(b, (uint32_t)(v >> 32)); buf_u32(b, (uint32_t)v); }
void buf_str(struct buf *b, const char *s) { buf_add(b, s, strlen(s)); }
void buf_free(struct buf *b) { free(b->d); b->d = NULL; b->len = b->cap = 0; }
void buf_printf(struct buf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof tmp) n = sizeof tmp - 1;
    buf_add(b, tmp, (size_t)n);
}

/* ---- bit reader over an RBSP (emulation prevention removed) ----------- */
struct br { const uint8_t *d; int len, pos; bool bad; };

static int rbsp(const uint8_t *nal, int len, uint8_t *out, int max)
{
    int n = 0, zeros = 0;
    for (int i = 0; i < len && n < max; i++) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        out[n++] = nal[i];
        zeros = nal[i] == 0 ? zeros + 1 : 0;
    }
    return n;
}
static unsigned br_bits(struct br *b, int n)
{
    unsigned v = 0;
    while (n-- > 0) {
        if (b->pos >= b->len * 8) { b->bad = true; return 0; }
        v = (v << 1) | ((b->d[b->pos >> 3] >> (7 - (b->pos & 7))) & 1);
        b->pos++;
    }
    return v;
}
static unsigned br_ue(struct br *b)
{
    int z = 0;
    while (!br_bits(b, 1)) { if (b->bad || ++z > 31) { b->bad = true; return 0; } }
    return z ? ((1u << z) - 1 + br_bits(b, z)) : 0;
}
static int br_se(struct br *b)
{
    unsigned u = br_ue(b);
    return (u & 1) ? (int)((u + 1) / 2) : -(int)(u / 2);
}

/* ---- H.264 SPS: size ------------------------------------------------- */
static bool h264_sps(struct codec_cfg *c)
{
    uint8_t r[512];
    int n = rbsp(c->sps + 1, c->sps_len - 1, r, sizeof r);
    if (n < 4) return false;
    struct br b = { r, n, 0, false };
    unsigned profile = br_bits(&b, 8);
    unsigned compat = br_bits(&b, 8);
    unsigned level = br_bits(&b, 8);
    br_ue(&b);                                      /* sps id */
    unsigned chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
        profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
        profile == 139 || profile == 134 || profile == 135) {
        chroma = br_ue(&b);
        if (chroma == 3) br_bits(&b, 1);
        br_ue(&b); br_ue(&b); br_bits(&b, 1);
        if (br_bits(&b, 1)) {                       /* scaling matrix */
            int lists = chroma != 3 ? 8 : 12;
            for (int i = 0; i < lists; i++) {
                if (!br_bits(&b, 1)) continue;
                int size = i < 6 ? 16 : 64, last = 8, next = 8;
                for (int j = 0; j < size; j++) {
                    if (next) next = (last + br_se(&b) + 256) % 256;
                    last = next ? next : last;
                }
            }
        }
    }
    br_ue(&b);                                      /* log2_max_frame_num */
    unsigned poc = br_ue(&b);
    if (poc == 0) br_ue(&b);
    else if (poc == 1) {
        br_bits(&b, 1); br_se(&b); br_se(&b);
        unsigned k = br_ue(&b);
        for (unsigned i = 0; i < k && !b.bad; i++) br_se(&b);
    }
    br_ue(&b); br_bits(&b, 1);
    unsigned wmb = br_ue(&b) + 1, hmap = br_ue(&b) + 1;
    unsigned frame_only = br_bits(&b, 1);
    if (!frame_only) br_bits(&b, 1);
    br_bits(&b, 1);
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (br_bits(&b, 1)) { cl = br_ue(&b); cr = br_ue(&b); ct = br_ue(&b); cb = br_ue(&b); }
    if (b.bad) return false;
    unsigned cx = chroma == 0 ? 1 : (chroma == 3 ? 1 : 2);
    unsigned cy = (chroma == 1 ? 2 : 1) * (2 - frame_only);
    if (chroma == 0) cy = 2 - frame_only;
    c->width = (int)(wmb * 16 - (cl + cr) * cx);
    c->height = (int)(hmap * 16 * (2 - frame_only) - (ct + cb) * cy);
    snprintf(c->codecs, sizeof c->codecs, "avc1.%02x%02x%02x", profile, compat, level);
    return c->width > 0 && c->height > 0;
}

/* ---- HEVC SPS: profile, size, chroma, depth -------------------------- */
static bool hevc_sps(struct codec_cfg *c)
{
    uint8_t r[512];
    int n = rbsp(c->sps + 2, c->sps_len - 2, r, sizeof r);
    if (n < 14) return false;
    struct br b = { r, n, 0, false };
    br_bits(&b, 4);
    unsigned sub = br_bits(&b, 3);
    br_bits(&b, 1);
    for (int i = 0; i < 12; i++) c->ptl[i] = (uint8_t)br_bits(&b, 8);
    bool sp[8] = { 0 }, sl[8] = { 0 };
    for (unsigned i = 0; i < sub; i++) { sp[i] = br_bits(&b, 1); sl[i] = br_bits(&b, 1); }
    if (sub > 0) for (unsigned i = sub; i < 8; i++) br_bits(&b, 2);
    for (unsigned i = 0; i < sub; i++) {
        if (sp[i]) br_bits(&b, 32), br_bits(&b, 32), br_bits(&b, 24);
        if (sl[i]) br_bits(&b, 8);
    }
    br_ue(&b);                                      /* sps id */
    unsigned chroma = br_ue(&b);
    if (chroma == 3) br_bits(&b, 1);
    unsigned w = br_ue(&b), h = br_ue(&b);
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (br_bits(&b, 1)) { cl = br_ue(&b); cr = br_ue(&b); ct = br_ue(&b); cb = br_ue(&b); }
    unsigned dl = br_ue(&b) + 8, dc = br_ue(&b) + 8;
    if (b.bad) return false;
    unsigned sx = (chroma == 1 || chroma == 2) ? 2 : 1, sy = chroma == 1 ? 2 : 1;
    c->width = (int)(w - (cl + cr) * sx);
    c->height = (int)(h - (ct + cb) * sy);
    c->chroma = (int)chroma; c->depth_luma = (int)dl; c->depth_chroma = (int)dc;

    /* hvc1.[space]profile.compat(reversed bits, hex).[L|H]level[.constraint bytes] */
    unsigned space = c->ptl[0] >> 6, tier = (c->ptl[0] >> 5) & 1, prof = c->ptl[0] & 31;
    uint32_t compat = ((uint32_t)c->ptl[1] << 24) | ((uint32_t)c->ptl[2] << 16) | ((uint32_t)c->ptl[3] << 8) | c->ptl[4];
    uint32_t rev = 0;
    for (int i = 0; i < 32; i++) if (compat & (1u << i)) rev |= 1u << (31 - i);
    char s[48];
    int k = snprintf(s, sizeof s, "hvc1.%s%u.%X.%c%u", space == 1 ? "A" : space == 2 ? "B" : space == 3 ? "C" : "",
                     prof, rev, tier ? 'H' : 'L', c->ptl[11]);
    int last = 5;
    while (last >= 0 && c->ptl[5 + last] == 0) last--;
    for (int i = 0; i <= last && k < (int)sizeof s - 4; i++) k += snprintf(s + k, sizeof s - (size_t)k, ".%X", c->ptl[5 + i]);
    snprintf(c->codecs, sizeof c->codecs, "%s", s);
    return c->width > 0 && c->height > 0;
}

bool codec_video_ready(struct codec_cfg *c)
{
    if (c->kind == TK_H264) return c->sps_len > 4 && c->pps_len > 0 && h264_sps(c);
    if (c->kind == TK_HEVC) return c->vps_len > 2 && c->sps_len > 16 && c->pps_len > 2 && hevc_sps(c);
    return false;
}

/* ---- ADTS ------------------------------------------------------------- */
int adts_parse(const uint8_t *p, size_t len, int *rate, int *channels, int *aot, int *hdr)
{
    static const int rates[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                   16000, 12000, 11025, 8000, 7350, 0, 0, 0 };
    if (len < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return 0;
    int r = rates[(p[2] >> 2) & 15];
    int ch = ((p[2] & 1) << 2) | (p[3] >> 6);
    int flen = ((p[3] & 3) << 11) | (p[4] << 3) | (p[5] >> 5);
    int h = (p[1] & 1) ? 7 : 9;
    if (!r || flen < h || (p[6] & 3) != 0) return 0;     /* one raw block per frame only */
    *rate = r; *channels = ch ? (ch == 7 ? 8 : ch) : 2; *aot = (p[2] >> 6) + 1; *hdr = h;
    return flen;
}
