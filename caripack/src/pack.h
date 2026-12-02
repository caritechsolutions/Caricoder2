/*
 * caripack - CMAF packager and timeshift recorder
 * Copyright (c) 2026 CariTech Solutions
 *
 * Takes a channel's MPEG-TS (every rendition as a program of one stream,
 * the audio shared, as caricoder3 sends it), cuts it into CMAF chunks at
 * key frames, encrypts them (AES-128, key by URL), records them with a
 * time index and serves live, start-over and catch-up HLS playlists.
 */
#ifndef CARIPACK_H
#define CARIPACK_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_TRACKS      10
#define MAX_PROGS       12
#define MAX_CHANNELS    512
#define NOTS            INT64_MIN

/* ---- growing byte buffer --------------------------------------------- */
struct buf { uint8_t *d; size_t len, cap; };
void buf_add(struct buf *b, const void *p, size_t n);
void buf_u8(struct buf *b, unsigned v);
void buf_u16(struct buf *b, unsigned v);
void buf_u24(struct buf *b, unsigned v);
void buf_u32(struct buf *b, uint32_t v);
void buf_u64(struct buf *b, uint64_t v);
void buf_str(struct buf *b, const char *s);          /* without the NUL */
void buf_zero(struct buf *b, size_t n);
void buf_free(struct buf *b);
void buf_printf(struct buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- codecs ----------------------------------------------------------- */
enum { TK_H264 = 1, TK_HEVC = 2, TK_AAC = 3 };

struct codec_cfg {
    int kind;                       /* TK_* */
    int width, height;              /* video */
    int rate, channels, aot;        /* audio: sample rate, channel count, object type */
    char codecs[48];                /* the CODECS= string of this track */
    uint8_t vps[256]; int vps_len;  /* parameter sets, NAL header included */
    uint8_t sps[512]; int sps_len;
    uint8_t pps[256]; int pps_len;
    /* HEVC, read from the SPS for the hvcC box */
    uint8_t ptl[12];                /* general profile_tier_level */
    int chroma, depth_luma, depth_chroma;
};

/* Fills width/height/codecs (and the hvcC fields) from the parameter sets
 * already copied into c. False while something is still missing. */
bool codec_video_ready(struct codec_cfg *c);
/* An ADTS header at p (at least 7 bytes): frame length, or 0 if it is not one. */
int adts_parse(const uint8_t *p, size_t len, int *rate, int *channels, int *aot, int *hdr);

/* ---- fragmented MP4 --------------------------------------------------- */
struct sample {
    uint32_t off, size;             /* in the chunk's data buffer */
    uint32_t dur;                   /* in the track's timescale */
    int32_t  cts;                   /* pts - dts, same scale */
    bool     key;
    int64_t  pts, dts;              /* 90 kHz, for the cutting logic */
};

void fmp4_init(struct buf *out, const struct codec_cfg *c, uint32_t timescale);
void fmp4_chunk(struct buf *out, const struct codec_cfg *c, uint32_t seq, uint64_t base_time,
                const struct sample *s, int n, const uint8_t *data);

/* ---- a channel -------------------------------------------------------- */
struct row {                        /* one chunk of the recording, every track */
    uint32_t seq;                   /* media sequence number, never reused */
    int64_t  start_ms;              /* wall clock, UTC */
    uint32_t dur_ms;
    uint16_t layout;                /* which set of tracks / init files */
    uint16_t keyday;                /* which key encrypted it; 0 = clear */
    uint32_t dseq;                  /* discontinuities before this chunk */
    bool     disc;                  /* a discontinuity precedes this chunk */
};

struct ltrack {                     /* a track as a layout describes it */
    char name[8];                   /* v0, v1 ... a0 */
    int kind, width, height, rate, channels;
    char codecs[48];
    double fps;
    int bandwidth, avg_bandwidth;   /* bits per second, audio included for video */
};
struct layout {
    int id, n;
    struct ltrack t[MAX_TRACKS];
};

struct chunkbuf {                   /* a chunk being filled, or closed and waiting */
    struct buf data;
    struct sample *s; int n, cap;
};

struct track {
    char name[8];
    int kind, pid;
    struct codec_cfg cfg, pending;  /* pending: parameter sets as they arrive */
    bool ready;
    uint32_t timescale;
    /* PES assembly */
    struct buf pes; bool pes_open; int cc;
    int64_t last_pts;               /* for unwrapping */
    /* audio */
    struct buf adts; int64_t next_apts; int64_t a_count;
    /* samples of the run */
    struct chunkbuf cur;            /* samples not yet assigned to a closed chunk */
    int64_t base;                   /* decode time of cur's first sample, track scale */
    int closed;                     /* chunks of this run closed so far */
    struct buf done[8]; uint32_t done_dur[8]; int done_n[8]; int n_done;   /* closed, not yet published */
    int64_t last_data_ns;
    uint64_t bytes;
};

struct channel {
    char name[64], input[256];
    int hours, chunk_s;
    bool encrypt;
    char dir[512];

    pthread_t th;
    pthread_mutex_t lock;           /* rows, layouts, statistics */
    struct row *rows; int n_rows, cap_rows;
    struct layout *layouts; int n_layouts;
    uint32_t next_seq, dseq;

    /* input */
    struct track tr[MAX_TRACKS]; int n_tr;
    int master;                     /* index of the track that decides the cuts */
    bool have_pat; int n_prog;
    struct { int number, pmt_pid; bool parsed; } prog[MAX_PROGS];
    void *pat_asm, *pmt_asm[MAX_PROGS];
    /* the run in progress */
    bool running;                   /* a first key frame was seen, chunks are being cut */
    bool need_disc;
    int64_t epoch;                  /* 90 kHz: decode time 0 of this run */
    int64_t bound[64]; int n_bound; /* pts of the cuts declared in this run */
    int published;                  /* chunks of this run published */
    int64_t run_start_ms;           /* wall time of the run's first chunk */
    int64_t next_start_ms;
    int cur_layout;
    int64_t master_last_dts;
    /* statistics */
    uint64_t packets, cc_errors, chunks, gaps;
    /* receiving: a thread of its own takes datagrams off the socket into this queue,
     * so that nothing the packaging does (disk, encryption) can make the socket overflow */
    pthread_t rx_th;
    pthread_mutex_t rx_lock; pthread_cond_t rx_cv;
    uint8_t *rxq; size_t rx_cap, rx_r, rx_w, rx_used, rx_peak;
    uint64_t sock_dropped;          /* datagrams the kernel threw away: socket buffer full */
    uint64_t queue_dropped;         /* datagrams this queue had no room for */
    int rcvbuf;                     /* the socket buffer the kernel granted, bytes */
    int64_t last_rx_ns;
    uint64_t rx_bytes;              /* received, in all (written by the receive thread) */
    uint64_t rate_bytes; int64_t rate_ns; double rx_bps;   /* the input's bit rate, sampled */
    uint64_t disk_bytes;            /* what the channel holds on disk */
    char note[160];
    uint8_t key[16]; int keyday;
};

#define MAX_ANNOUNCE 8
struct pack {
    char dir[400];
    int port;
    char bind[64];
    char announce[MAX_ANNOUNCE][200]; int n_announce;   /* edges told of each new chunk (their status port) */
    uint64_t announced, announce_failed;
    int admin_port;                 /* status page and numbers: never the port a proxy is pointed at */
    char admin_bind[64];
    int64_t started_ms;
    struct channel *ch[MAX_CHANNELS]; int n_ch;
    volatile bool stop;
};

/* chan.c */
int  chan_open(struct channel *c, char *err, size_t errlen);     /* loads the index */
void *chan_thread(void *arg);
void chan_retention(struct channel *c, int64_t now_ms);
void chan_measure(struct channel *c);                            /* counts what is on disk (at start) */
int  chan_key(struct channel *c, int keyday, uint8_t key[16], bool create);
int64_t now_ms(void);

const char *caripack_version(void);

/* announce.c */
void announce_start(void);
void announce_stop(void);
void announce_chunk(char *body);

/* web.c */
int web_start(struct pack *p, char *err, size_t errlen);

extern struct pack g_pack;

#endif
