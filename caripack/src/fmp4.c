/*
 * caripack - fragmented MP4 (CMAF) writer: one track per file
 * Copyright (c) 2026 CariTech Solutions
 */
#include "pack.h"

#include <string.h>

static size_t box_open(struct buf *b, const char *type)
{
    size_t at = b->len;
    buf_u32(b, 0);
    buf_add(b, type, 4);
    return at;
}
static void box_close(struct buf *b, size_t at)
{
    uint32_t n = (uint32_t)(b->len - at);
    b->d[at] = (uint8_t)(n >> 24); b->d[at + 1] = (uint8_t)(n >> 16);
    b->d[at + 2] = (uint8_t)(n >> 8); b->d[at + 3] = (uint8_t)n;
}
static size_t fullbox(struct buf *b, const char *type, unsigned version, unsigned flags)
{
    size_t at = box_open(b, type);
    buf_u8(b, version);
    buf_u24(b, flags);
    return at;
}
static void matrix(struct buf *b)
{
    static const uint32_t m[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) buf_u32(b, m[i]);
}

static void avcc(struct buf *b, const struct codec_cfg *c)
{
    size_t at = box_open(b, "avcC");
    buf_u8(b, 1);
    buf_u8(b, c->sps[1]); buf_u8(b, c->sps[2]); buf_u8(b, c->sps[3]);
    buf_u8(b, 0xFF);                                /* 4-byte NAL lengths */
    buf_u8(b, 0xE1);                                /* one SPS */
    buf_u16(b, (unsigned)c->sps_len); buf_add(b, c->sps, (size_t)c->sps_len);
    buf_u8(b, 1);
    buf_u16(b, (unsigned)c->pps_len); buf_add(b, c->pps, (size_t)c->pps_len);
    unsigned profile = c->sps[1];
    if (profile == 100 || profile == 110 || profile == 122 || profile == 144) {
        buf_u8(b, 0xFC | 1);                        /* chroma 4:2:0 */
        buf_u8(b, 0xF8);                            /* 8-bit luma */
        buf_u8(b, 0xF8);
        buf_u8(b, 0);
    }
    box_close(b, at);
}

static void hvcc(struct buf *b, const struct codec_cfg *c)
{
    size_t at = box_open(b, "hvcC");
    buf_u8(b, 1);
    buf_add(b, c->ptl, 1);                          /* space, tier, profile */
    buf_add(b, c->ptl + 1, 4);                      /* compatibility flags */
    buf_add(b, c->ptl + 5, 6);                      /* constraint flags */
    buf_u8(b, c->ptl[11]);                          /* level */
    buf_u16(b, 0xF000);                             /* min spatial segmentation */
    buf_u8(b, 0xFC);                                /* parallelism: unknown */
    buf_u8(b, 0xFC | (unsigned)(c->chroma & 3));
    buf_u8(b, 0xF8 | (unsigned)((c->depth_luma - 8) & 7));
    buf_u8(b, 0xF8 | (unsigned)((c->depth_chroma - 8) & 7));
    buf_u16(b, 0);                                  /* average frame rate: unknown */
    buf_u8(b, 0x0F);                                /* 1 temporal layer assumed, nested, 4-byte lengths */
    buf_u8(b, 3);
    const uint8_t *ps[3] = { c->vps, c->sps, c->pps };
    const int len[3] = { c->vps_len, c->sps_len, c->pps_len };
    const unsigned type[3] = { 32, 33, 34 };
    for (int i = 0; i < 3; i++) {
        buf_u8(b, 0x80 | type[i]);                  /* array complete */
        buf_u16(b, 1);
        buf_u16(b, (unsigned)len[i]);
        buf_add(b, ps[i], (size_t)len[i]);
    }
    box_close(b, at);
}

static void esds(struct buf *b, const struct codec_cfg *c)
{
    static const int rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                   16000, 12000, 11025, 8000, 7350 };
    unsigned idx = 4;
    for (unsigned i = 0; i < 13; i++) if (rates[i] == c->rate) idx = i;
    unsigned chc = c->channels == 8 ? 7 : (unsigned)c->channels;
    uint8_t asc[2] = { (uint8_t)(((unsigned)c->aot << 3) | (idx >> 1)), (uint8_t)((idx << 7) | (chc << 3)) };
    size_t at = fullbox(b, "esds", 0, 0);
    buf_u8(b, 0x03); buf_u8(b, 3 + (2 + 17) + (2 + 1));        /* ES descriptor */
    buf_u16(b, 1); buf_u8(b, 0);
    buf_u8(b, 0x04); buf_u8(b, 13 + 2 + 2);                   /* decoder config */
    buf_u8(b, 0x40); buf_u8(b, 0x15);
    buf_u24(b, 0); buf_u32(b, 0); buf_u32(b, 0);
    buf_u8(b, 0x05); buf_u8(b, 2); buf_add(b, asc, 2);        /* AudioSpecificConfig */
    buf_u8(b, 0x06); buf_u8(b, 1); buf_u8(b, 2);
    box_close(b, at);
}

void fmp4_init(struct buf *b, const struct codec_cfg *c, uint32_t timescale)
{
    bool video = c->kind != TK_AAC;
    size_t at = box_open(b, "ftyp");
    buf_str(b, "cmfc"); buf_u32(b, 0);
    buf_str(b, "iso6"); buf_str(b, "cmfc");
    box_close(b, at);

    size_t moov = box_open(b, "moov");
    at = fullbox(b, "mvhd", 0, 0);
    buf_u32(b, 0); buf_u32(b, 0); buf_u32(b, timescale); buf_u32(b, 0);
    buf_u32(b, 0x10000); buf_u16(b, 0x0100); buf_zero(b, 10);
    matrix(b); buf_zero(b, 24); buf_u32(b, 2);
    box_close(b, at);

    size_t trak = box_open(b, "trak");
    at = fullbox(b, "tkhd", 0, 7);
    buf_u32(b, 0); buf_u32(b, 0); buf_u32(b, 1); buf_u32(b, 0); buf_u32(b, 0);
    buf_zero(b, 8); buf_u16(b, 0); buf_u16(b, 0); buf_u16(b, video ? 0 : 0x0100); buf_u16(b, 0);
    matrix(b);
    buf_u32(b, video ? (uint32_t)c->width << 16 : 0); buf_u32(b, video ? (uint32_t)c->height << 16 : 0);
    box_close(b, at);

    size_t mdia = box_open(b, "mdia");
    at = fullbox(b, "mdhd", 0, 0);
    buf_u32(b, 0); buf_u32(b, 0); buf_u32(b, timescale); buf_u32(b, 0);
    buf_u16(b, 0x55C4); buf_u16(b, 0);                        /* language: und */
    box_close(b, at);
    at = fullbox(b, "hdlr", 0, 0);
    buf_u32(b, 0); buf_str(b, video ? "vide" : "soun"); buf_zero(b, 12);
    buf_add(b, video ? "video" : "audio", 6);
    box_close(b, at);

    size_t minf = box_open(b, "minf");
    if (video) { at = fullbox(b, "vmhd", 0, 1); buf_zero(b, 8); box_close(b, at); }
    else { at = fullbox(b, "smhd", 0, 0); buf_zero(b, 4); box_close(b, at); }
    size_t dinf = box_open(b, "dinf");
    at = fullbox(b, "dref", 0, 0); buf_u32(b, 1);
    size_t url = fullbox(b, "url ", 0, 1); box_close(b, url);
    box_close(b, at);
    box_close(b, dinf);

    size_t stbl = box_open(b, "stbl");
    size_t stsd = fullbox(b, "stsd", 0, 0);
    buf_u32(b, 1);
    if (video) {
        at = box_open(b, c->kind == TK_H264 ? "avc1" : "hvc1");
        buf_zero(b, 6); buf_u16(b, 1); buf_zero(b, 16);
        buf_u16(b, (unsigned)c->width); buf_u16(b, (unsigned)c->height);
        buf_u32(b, 0x480000); buf_u32(b, 0x480000); buf_u32(b, 0); buf_u16(b, 1);
        buf_zero(b, 32); buf_u16(b, 0x18); buf_u16(b, 0xFFFF);
        if (c->kind == TK_H264) avcc(b, c); else hvcc(b, c);
        box_close(b, at);
    } else {
        at = box_open(b, "mp4a");
        buf_zero(b, 6); buf_u16(b, 1); buf_zero(b, 8);
        buf_u16(b, (unsigned)c->channels); buf_u16(b, 16); buf_u32(b, 0);
        buf_u32(b, (uint32_t)c->rate << 16);
        esds(b, c);
        box_close(b, at);
    }
    box_close(b, stsd);
    at = fullbox(b, "stts", 0, 0); buf_u32(b, 0); box_close(b, at);
    at = fullbox(b, "stsc", 0, 0); buf_u32(b, 0); box_close(b, at);
    at = fullbox(b, "stsz", 0, 0); buf_u32(b, 0); buf_u32(b, 0); box_close(b, at);
    at = fullbox(b, "stco", 0, 0); buf_u32(b, 0); box_close(b, at);
    box_close(b, stbl);
    box_close(b, minf);
    box_close(b, mdia);
    box_close(b, trak);

    size_t mvex = box_open(b, "mvex");
    at = fullbox(b, "trex", 0, 0);
    buf_u32(b, 1); buf_u32(b, 1); buf_u32(b, 0); buf_u32(b, 0); buf_u32(b, 0);
    box_close(b, at);
    box_close(b, mvex);
    box_close(b, moov);
}

void fmp4_chunk(struct buf *b, const struct codec_cfg *c, uint32_t seq, uint64_t base_time,
                const struct sample *s, int n, const uint8_t *data)
{
    bool video = c->kind != TK_AAC;
    size_t at = box_open(b, "styp");
    buf_str(b, "msdh"); buf_u32(b, 0); buf_str(b, "msdh"); buf_str(b, "msix");
    box_close(b, at);

    size_t moof = box_open(b, "moof");
    at = fullbox(b, "mfhd", 0, 0); buf_u32(b, seq); box_close(b, at);
    size_t traf = box_open(b, "traf");
    at = fullbox(b, "tfhd", 0, 0x020000);                     /* default-base-is-moof */
    buf_u32(b, 1);
    box_close(b, at);
    at = fullbox(b, "tfdt", 1, 0); buf_u64(b, base_time); box_close(b, at);
    /* trun: data offset, and per sample duration, size, flags (video: + composition offset) */
    unsigned flags = 0x000001 | 0x000100 | 0x000200 | 0x000400 | (video ? 0x000800 : 0);
    at = fullbox(b, "trun", 1, flags);
    buf_u32(b, (uint32_t)n);
    size_t off_at = b->len;
    buf_u32(b, 0);
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        buf_u32(b, s[i].dur);
        buf_u32(b, s[i].size);
        buf_u32(b, video ? (s[i].key ? 0x02000000u : 0x01010000u) : 0x02000000u);
        if (video) buf_u32(b, (uint32_t)s[i].cts);
        total += s[i].size;
    }
    box_close(b, at);
    box_close(b, traf);
    box_close(b, moof);
    uint32_t data_off = (uint32_t)(b->len - moof + 8);
    b->d[off_at] = (uint8_t)(data_off >> 24); b->d[off_at + 1] = (uint8_t)(data_off >> 16);
    b->d[off_at + 2] = (uint8_t)(data_off >> 8); b->d[off_at + 3] = (uint8_t)data_off;
    buf_u32(b, (uint32_t)(total + 8));
    buf_str(b, "mdat");
    for (int i = 0; i < n; i++) buf_add(b, data + s[i].off, s[i].size);
}
