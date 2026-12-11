#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../container/live_preroll.c"

/* The start buffer of a live http TS (container/live_preroll.c) with a
 * reader that hands out made-up packets: a video stream (25 fps, 90 kHz)
 * and an audio stream; the time of the test moves with each read. */

static AVCodecParameters vpar = {.codec_type = AVMEDIA_TYPE_VIDEO};
static AVCodecParameters apar = {.codec_type = AVMEDIA_TYPE_AUDIO};
static AVStream vst, ast;
static AVStream *streams[2];
static AVInputFormat mpegts = {.name = "mpegts"};
static AVInputFormat hls = {.name = "hls"};
static AVFormatContext av;
/* the live url, put together in main(): scheme "http" + "://host/..." */
static char live_url[64];

static int64_t now_ms;
static int64_t step_ms;      /* wall time per read */
static int64_t next_pts;     /* of the next video packet */
static int64_t jump_at;      /* a new clock from this read on, -1 none */
static int reads;
static int fail_at;          /* read number that fails, -1 none */
static int audio_only;

static int fake_read(AVFormatContext *s, AVPacket *pkt)
{
    assert(s == &av);
    if (reads == fail_at)
    {
        reads++;
        return AVERROR_EOF;
    }
    if (av_new_packet(pkt, 1000) < 0)
        abort();
    if (reads == jump_at)
        next_pts += 90000LL * 60;
    /* every third packet audio */
    if (audio_only || reads % 3 == 2)
    {
        pkt->stream_index = audio_only ? 0 : 1;
        pkt->pts = next_pts;
        if (audio_only)
            next_pts += 3600;
    }
    else
    {
        pkt->stream_index = 0;
        pkt->pts = next_pts;
        next_pts += 3600;
    }
    pkt->data[0] = (uint8_t)reads;
    reads++;
    now_ms += step_ms;
    return 0;
}

static void setup(const char *url, int64_t step)
{
    memset(&av, 0, sizeof(av));
    memset(&vst, 0, sizeof(vst));
    memset(&ast, 0, sizeof(ast));
    vst.codecpar = audio_only ? &apar : &vpar;
    vst.time_base = (AVRational){1, 90000};
    ast.codecpar = &apar;
    ast.time_base = (AVRational){1, 90000};
    streams[0] = &vst;
    streams[1] = &ast;
    av.streams = streams;
    av.nb_streams = 2;
    av.iformat = &mpegts;
    av.url = (char *)url;
    av.duration = AV_NOPTS_VALUE;
    now_ms = 1000000;
    step_ms = step;
    next_pts = 90000;
    jump_at = -1;
    reads = 0;
    fail_at = -1;
}

/* Reads until a packet comes; returns the reads that were held (PENDING). */
static int read_one(LivePreroll_t *p, AVPacket *pkt, int *ret)
{
    int pending = 0;
    for (;;)
    {
        *ret = live_preroll_read(p, &av, pkt, now_ms, fake_read);
        if (*ret != LIVE_PREROLL_PENDING)
            return pending;
        pending++;
        assert(pending < 100000);
    }
}

/* The packets come out in the order read, none lost or doubled. */
static void check_order(LivePreroll_t *p, int total, int expect_held)
{
    AVPacket *pkt = av_packet_alloc();
    int i, ret;
    assert(pkt);
    for (i = 0; i < total; i++)
    {
        int pending = read_one(p, pkt, &ret);
        assert(ret == 0);
        if (i == 0)
            assert(pending == expect_held - 1 || expect_held < 0);
        else
            assert(pending == 0);
        assert(pkt->data[0] == (uint8_t)i);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
}

static void wanted(void)
{
    setup(live_url, 0);
    assert(live_preroll_wanted(&av, 0, 0));
    assert(!live_preroll_wanted(&av, 0, 1));         /* custom I/O */
    av.url = (char *)"/media/hdd/movie/a.ts";
    assert(!live_preroll_wanted(&av, 1, 0));          /* a file */
    av.url = (char *)"https://host/live/1.ts";
    assert(live_preroll_wanted(&av, 0, 0));
    av.url = (char *)"httpx://host/live/1.ts";
    assert(!live_preroll_wanted(&av, 0, 0));          /* another scheme */
    av.url = (char *)"hls+https://host/live/1.m3u8";  /* not at the start */
    assert(!live_preroll_wanted(&av, 0, 0));
    av.url = (char *)"https://host/live/1.ts";
    av.iformat = &hls;
    assert(!live_preroll_wanted(&av, 0, 0));          /* HLS: own buffers */
    av.iformat = &mpegts;
    av.duration = 3600LL * AV_TIME_BASE;              /* a recording ... */
    assert(live_preroll_wanted(&av, 0, 0));           /* ... without pb */
    assert(live_preroll_wanted(&av, 1, 0));           /* -v */
    assert(!live_preroll_wanted(NULL, 1, 0));
}

/* No burst: real time, 40 ms of media per 40 ms. Held until 2 s of video. */
static void real_time(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    assert(p);
    setup(live_url, 13);
    live_preroll_start(p, &av, now_ms);
    assert(p->state == LIVE_PREROLL_FILL && p->stream == 0);
    /* 2 s of video = 51 video packets (first at 0, last at 2.0 s), with
     * every third an audio packet: 76 packets */
    check_order(p, 200, 76);
    assert(p->state == LIVE_PREROLL_OFF && p->count == 0);
    free(p);
}

/* A burst: no time passes, the buffer is full at once. */
static void burst(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    assert(p);
    setup(live_url, 0);
    live_preroll_start(p, &av, now_ms);
    check_order(p, 100, 76);
    free(p);
}

/* Slow: 1 s of wall time per packet, the time limit ends it. */
static void time_limit(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    assert(p);
    setup(live_url, 1000);
    live_preroll_start(p, &av, now_ms);
    check_order(p, 20, 6);
    free(p);
}

/* A read error while it fills: the held packets, then the error, then the
 * reads go on directly (the TS live mode reconnects). */
static void read_error(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    AVPacket *pkt = av_packet_alloc();
    int ret, i;
    assert(p && pkt);
    setup(live_url, 0);
    fail_at = 3;
    live_preroll_start(p, &av, now_ms);
    assert(read_one(p, pkt, &ret) == 3);
    for (i = 0; i < 3; i++)
    {
        if (i)
            assert(read_one(p, pkt, &ret) == 0);
        assert(ret == 0 && pkt->data[0] == i);
        av_packet_unref(pkt);
    }
    assert(read_one(p, pkt, &ret) == 0 && ret == AVERROR_EOF);
    assert(p->state == LIVE_PREROLL_OFF);
    assert(read_one(p, pkt, &ret) == 0 && ret == 0 && pkt->data[0] == 4);
    av_packet_unref(pkt);
    av_packet_free(&pkt);
    free(p);
}

/* A new clock in the stream: the buffer ends there. */
static void ts_jump(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    assert(p);
    setup(live_url, 0);
    jump_at = 9; /* a video packet */
    live_preroll_start(p, &av, now_ms);
    check_order(p, 30, 10);
    free(p);
}

/* A seek (or the end) drops what is held; leaks show in ASan. */
static void drop(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    AVPacket *pkt = av_packet_alloc();
    int i;
    assert(p && pkt);
    setup(live_url, 0);
    live_preroll_start(p, &av, now_ms);
    for (i = 0; i < 10; i++)
        assert(live_preroll_read(p, &av, pkt, now_ms, fake_read) == LIVE_PREROLL_PENDING);
    assert(p->count == 10);
    live_preroll_drop(p);
    assert(p->state == LIVE_PREROLL_OFF && p->count == 0 && p->bytes == 0);
    /* off: a direct read */
    assert(live_preroll_read(p, &av, pkt, now_ms, fake_read) == 0 && pkt->data[0] == 10);
    av_packet_unref(pkt);
    av_packet_free(&pkt);
    free(p);
}

/* Audio only: the audio stream is counted. */
static void audio(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    assert(p);
    audio_only = 1;
    setup(live_url, 0);
    live_preroll_start(p, &av, now_ms);
    assert(p->stream == 0 && p->state == LIVE_PREROLL_FILL);
    check_order(p, 60, 51);
    audio_only = 0;
    free(p);
}

/* EP3_LIVE_PREROLL_MS: the length, 0 off. */
static void env(void)
{
    LivePreroll_t *p = calloc(1, sizeof(*p));
    assert(p);
    assert(!setenv("EP3_LIVE_PREROLL_MS", "0", 1));
    setup(live_url, 0);
    live_preroll_start(p, &av, now_ms);
    assert(p->state == LIVE_PREROLL_OFF);
    assert(!setenv("EP3_LIVE_PREROLL_MS", "400", 1));
    live_preroll_start(p, &av, now_ms);
    assert(p->state == LIVE_PREROLL_FILL && p->targetUs == 400000);
    /* 400 ms = 11 video packets, with audio 16 */
    check_order(p, 30, 16);
    assert(!unsetenv("EP3_LIVE_PREROLL_MS"));
    free(p);
}

int main(void)
{
    snprintf(live_url, sizeof(live_url), "%s://host/live/1.ts", "http");
    wanted();
    real_time();
    burst();
    time_limit();
    read_error();
    ts_jump();
    drop();
    audio();
    env();
    printf("live_preroll_test: all passed\n");
    return 0;
}
