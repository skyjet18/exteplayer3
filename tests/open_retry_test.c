#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <libavutil/time.h>
#include <libavformat/avformat.h>

/* The retry of a transient http(s) open failure. avformat_open_input() is
 * the test's: it fails as a CDN edge in trouble does for the first attempts,
 * then opens a local file that stands in for what the server sends. */
static int test_open_input(AVFormatContext **ps, const char *url, const AVInputFormat *format,
                           AVDictionary **options);
#define avformat_open_input test_open_input
#include "../container/container_ffmpeg.c"
#undef avformat_open_input

#define MAX_FAILS 8

static PlaybackHandler_t playback;
static int fails[MAX_FAILS];     /* the error of each attempt, 0: open */
static int stop_at_attempt;      /* the attempt that a stop follows, 0: none */
static int opens;
static int ff_errors;
static int8_t die_now;
static char notification[4096];
static char http_url[] = "http://127.0.0.1:9/media.ts";
static char udp_url[] = "udp://127.0.0.1:9";
/* in the working directory of the test run, not in a shared temporary directory */
static char wav[] = "exteplayer3-retry-XXXXXX";

static int test_open_input(AVFormatContext **ps, const char *name, const AVInputFormat *format,
                           AVDictionary **options)
{
    int err;
    (void)name;
    (void)format;
    /* each attempt: a context with the interrupt callback, the options of
     * the player (set by container_ffmpeg_init_av_context for http) */
    assert(*ps && (*ps)->interrupt_callback.callback == interrupt_cb);
    if (!strncmp(name, "http", 4))
        assert(options && av_dict_get(*options, "seg_max_retry", NULL, 0));
    err = opens < MAX_FAILS ? fails[opens] : 0;
    opens++;
    if (opens == stop_at_attempt)
    {
        __atomic_store_n(&playback.abortRequested, 1, __ATOMIC_RELEASE);
        die_now = 1;
    }
    if (err)
    {
        /* a failed open frees the context and takes options from the dict */
        avformat_free_context(*ps);
        *ps = NULL;
        if (options)
            av_dict_set(options, "seg_max_retry", NULL, 0);
        return err;
    }
    avformat_free_context(*ps);
    *ps = NULL;
    return avformat_open_input(ps, wav, NULL, NULL);
}

int8_t PlaybackDieNow(int8_t value)
{
    (void)value;
    return die_now;
}

void E2iSendMsg(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(notification, sizeof(notification), format, args);
    va_end(args);
    if (strstr(notification, "FF_ERROR"))
        ff_errors++;
}

int64_t PlaybackLastContinue(void)
{
    return 0;
}

uint32_t PlaybackChangeSerial(void)
{
    return 0;
}

void PlaybackWaitChange(uint32_t serial, int32_t timeoutMs)
{
    (void)serial;
    (void)timeoutMs;
}

void LinuxDvbBuffSetStamp(void *stamp)
{
    (void)stamp;
}

static int32_t output_command(void *opaque, OutputCmd_t command, void *argument)
{
    (void)opaque;
    (void)command;
    *(uint32_t *)argument = 0;
    return 0;
}

static int track_command(void *opaque, ManagerCmd_t command, void *argument)
{
    (void)opaque;
    (void)command;
    *(Track_t **)argument = NULL;
    return 0;
}

static OutputHandler_t output = {.Command = output_command};
static Manager_t other = {.Command = track_command};
static ManagerHandler_t managers = {.video = &other, .audio = &other, .subtitle = &other};
static Context_t context = {.playback = &playback, .output = &output, .manager = &managers};

static int32_t open_input(char *name)
{
    playback.httpTimeout = 10000;
    return container_ffmpeg_init_av_context(&context, name, 0, NULL, 0, 0);
}

static int64_t now_ms(void)
{
    return av_gettime_relative() / 1000;
}

static int notified(int code)
{
    char text[48];
    snprintf(text, sizeof(text), "\"code\":%d}", code);
    return strstr(notification, text) != NULL;
}

/* 503 twice, then the media: opened at the third attempt */
static void server_error_then_media(void)
{
    int64_t start = now_ms();
    fails[0] = fails[1] = AVERROR_HTTP_SERVER_ERROR;
    assert(!open_input(http_url));
    assert(opens == 3 && avContextTab[0] && !ff_errors);
    /* the pauses: 500 ms and 1000 ms */
    assert(now_ms() - start >= 1400);
}

/* an error page under 200 every time: three attempts, then the error */
static void error_page_every_time(void)
{
    fails[0] = fails[1] = fails[2] = AVERROR_INVALIDDATA;
    assert(open_input(http_url) == cERR_CONTAINER_FFMPEG_OPEN);
    assert(opens == 3 && !avContextTab[0] && notified(AVERROR_INVALIDDATA));
}

/* a reset connection, a connection closed before the answer, then the media */
static void reset_then_media(void)
{
    fails[0] = AVERROR(ECONNRESET);
    fails[1] = AVERROR_EOF;
    assert(!open_input(http_url));
    assert(opens == 3);
}

/* 404 is not transient: one attempt */
static void not_found_once(void)
{
    fails[0] = fails[1] = AVERROR_HTTP_NOT_FOUND;
    assert(open_input(http_url) == cERR_CONTAINER_FFMPEG_OPEN);
    assert(opens == 1 && notified(AVERROR_HTTP_NOT_FOUND));
}

/* only http(s) is tried again */
static void udp_once(void)
{
    fails[0] = fails[1] = AVERROR_INVALIDDATA;
    assert(open_input(udp_url) == cERR_CONTAINER_FFMPEG_OPEN);
    assert(opens == 1);
}

/* q after the first failure: no second attempt, the pause ends at once, no
 * FF_ERROR (the open was stopped, it did not fail) */
static void stop_during_the_pause(void)
{
    int64_t start = now_ms();
    fails[0] = fails[1] = AVERROR_HTTP_SERVER_ERROR;
    stop_at_attempt = 1;
    assert(open_input(http_url) == cERR_CONTAINER_FFMPEG_OPEN);
    assert(opens == 1 && !ff_errors);
    assert(now_ms() - start < 300);
}

static int run(const char *name, void (*test)(void))
{
    int status;
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        alarm(5);
        test();
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    if (WIFEXITED(status) && !WEXITSTATUS(status))
        return 0;
    fprintf(stderr, "open_retry: %s failed\n", name);
    return 1;
}

int main(void)
{
    static const uint8_t header[44] = {
        'R', 'I', 'F', 'F', 100, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0,
        1, 0, 1, 0, 0x40, 0x1f, 0, 0, 0x80, 0x3e, 0, 0, 2, 0, 16, 0,
        'd', 'a', 't', 'a', 64, 0, 0, 0};
    uint8_t samples[64] = {0};
    int failed = 0;
    int file = mkstemp(wav);
    assert(file >= 0 && write(file, header, sizeof(header)) == sizeof(header));
    assert(write(file, samples, sizeof(samples)) == sizeof(samples) && !close(file));
    ffmpeg_buf_size = 0; /* no read-ahead thread behind the http input */
    failed += run("503 twice, then the media", server_error_then_media);
    failed += run("error page every time", error_page_every_time);
    failed += run("reset, then the media", reset_then_media);
    failed += run("404 once", not_found_once);
    failed += run("udp once", udp_once);
    failed += run("stop during the pause", stop_during_the_pause);
    unlink(wav);
    return failed ? 1 : 0;
}
