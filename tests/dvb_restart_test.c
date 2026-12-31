#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/types.h>
#ifndef VIDEO_GET_PTS
#define VIDEO_GET_PTS _IOR('o', 57, __u64)
#endif
#ifndef AUDIO_GET_PTS
#define AUDIO_GET_PTS _IOR('o', 19, __u64)
#endif
#define ioctl test_ioctl
int test_ioctl(int fd, unsigned long request, ...);
#include "../output/linuxdvb_mipsel.c"
#undef ioctl

/* The decoder restarts of the DVB output: the audio restart behind a buffer
 * clear and the video restart of OUTPUT_SWITCH "video". The driver records
 * its requests and rejects the one the case names. Every case runs in a
 * child of its own, so that one failure does not hide the others. */

static unsigned long requests[16];
static int request_count;
static unsigned long failing_request;
static int audio_resets, video_resets, buffering_closes, requested_sync;

int test_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    assert(request_count < 16);
    requests[request_count++] = request;
    if (request == AUDIO_SET_AV_SYNC) {
        va_list args;
        va_start(args, request);
        requested_sync = va_arg(args, int);
        va_end(args);
    }
    if (request == failing_request) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int8_t die_now;
int8_t PlaybackDieNow(int8_t value) { if (value) die_now = 1; return die_now; }
static stb_type_t stb_type = STB_VUPLUS;
stb_type_t GetSTBType(void) { return stb_type; }

static int reset_audio(void) { audio_resets++; return 0; }
static int reset_video(void) { video_resets++; return 0; }
static WriterCaps_t pcm_caps = {.name = "pcm", .dvbStreamType = AUDIOTYPE_RAW};
static WriterCaps_t eac3_caps = {.name = "eac3", .dvbStreamType = AUDIOTYPE_AC3_PLUS};
static WriterCaps_t mpeg2_caps = {.name = "mpeg2", .dvbStreamType = STREAMTYPE_MPEG2};
static Writer_t pcm_writer = {.reset = reset_audio, .caps = &pcm_caps};
static Writer_t eac3_writer = {.caps = &eac3_caps};
static Writer_t mpeg2_writer = {.reset = reset_video, .caps = &mpeg2_caps};
Writer_t *getWriter(char *encoding)
{
    if (!strcmp(encoding, "A_IPCM"))
        return &pcm_writer;
    if (!strcmp(encoding, "A_EAC3"))
        return &eac3_writer;
    assert(!strcmp(encoding, "V_MPEG2"));
    return &mpeg2_writer;
}

int32_t LinuxDvbBuffOpen(Context_t *context, char *type, int outfd, void *mtx)
{
    (void)context;
    (void)type;
    (void)outfd;
    (void)mtx;
    return 0;
}
int32_t LinuxDvbBuffClose(Context_t *context) { (void)context; buffering_closes++; return 0; }
int32_t LinuxDvbBuffFlush(Context_t *context) { (void)context; return 0; }
int32_t LinuxDvbBuffFlushAudio(Context_t *context) { (void)context; return 0; }
int32_t LinuxDvbBuffResume(Context_t *context) { (void)context; return 0; }
int32_t LinuxDvbBuffDrain(Context_t *context, const char *type) { (void)context; (void)type; return 0; }
void WriterWakeUp(void) {}
int32_t LinuxDvbBuffSetSize(const uint32_t size) { (void)size; return 0; }
uint32_t LinuxDvbBuffGetSize(void) { return 0; }

static const char *audio_encoding = "A_IPCM";
static int audio_command(void *ctx, ManagerCmd_t command, void *argument)
{
    (void)ctx;
    assert(command == MANAGER_GETENCODING);
    *(char **)argument = strdup(audio_encoding);
    return 0;
}

static int video_command(void *ctx, ManagerCmd_t command, void *argument)
{
    (void)ctx;
    /* the play asks for the track for a fallback frame rate: none */
    if (command != MANAGER_GETENCODING)
    {
        assert(command == MANAGER_GET_TRACK);
        return -1;
    }
    *(char **)argument = strdup("V_MPEG2");
    return 0;
}

static PlaybackHandler_t playback = {.isPlaying = 1};
static Manager_t audio = {.Command = audio_command};
static Manager_t video = {.Command = video_command};
static ManagerHandler_t managers = {.audio = &audio, .video = &video};
static Context_t context = {.playback = &playback, .manager = &managers};

static void start(void)
{
    assert(!pthread_mutex_init(&LinuxDVBmutex, NULL));
    audiofd = 1;
    videofd = 2;
}

/* The buffer is cleared; the PCM decoder that still runs rejects AUDIO_PLAY. */
static void clear_with_play_rejected(void)
{
    start();
    failing_request = AUDIO_PLAY;
    assert(!LinuxDvbClear(&context, "audio"));
    assert(request_count == 4 && requests[0] == AUDIO_CLEAR_BUFFER);
    assert(requests[1] == AUDIO_SET_BYPASS_MODE && requests[2] == AUDIO_PLAY);
    assert(requests[3] == AUDIO_CONTINUE && audio_resets == 1);
}

static void clear_with_continue_rejected(void)
{
    start();
    failing_request = AUDIO_CONTINUE;
    assert(!LinuxDvbClear(&context, "audio"));
    assert(request_count == 4 && requests[3] == AUDIO_CONTINUE);
}

/* The clear itself still reports its failure. */
static void clear_rejected(void)
{
    start();
    failing_request = AUDIO_CLEAR_BUFFER;
    assert(LinuxDvbClear(&context, "audio") < 0);
}

static void dash_hisilicon_eac3_clear_keeps_decoder_running(void)
{
    start();
    stb_type = STB_HISILICON;
    playback.isDash = 1;
    audio_encoding = "A_EAC3";
    audioRunning = true;
    assert(!LinuxDvbClear(&context, "audio"));
    assert(request_count == 2 && requests[0] == AUDIO_CLEAR_BUFFER &&
           requests[1] == AUDIO_CONTINUE);
}

static void non_dash_hisilicon_eac3_clear_still_restarts(void)
{
    start();
    stb_type = STB_HISILICON;
    audio_encoding = "A_EAC3";
    audioRunning = true;
    assert(!LinuxDvbClear(&context, "audio"));
    assert(request_count == 5 && requests[0] == AUDIO_CLEAR_BUFFER &&
           requests[1] == AUDIO_STOP && requests[2] == AUDIO_SET_BYPASS_MODE &&
           requests[3] == AUDIO_PLAY && requests[4] == AUDIO_CONTINUE);
}

/* From TrueHD of bcm_ao.c to another codec: its output is given back while the
 * DVB decoder is stopped, in the switch and in a seek that comes before it. */
extern int bcm_ao_stub_running;
extern void (*bcm_ao_stub_released)(void);
static int truehd_released;
static void truehd_release(void)
{
    truehd_released++;
    assert(request_count && requests[request_count - 1] == AUDIO_STOP);
}

static void start_truehd(void)
{
    start();
    bcm_ao_stub_running = 1;
    bcm_ao_stub_released = truehd_release;
    audioRunning = true;
    currentAudioBypass = AUDIOTYPE_AC3;
    audio_encoding = "A_EAC3";
}

static void truehd_switch_stops_first(void)
{
    start_truehd();
    assert(!LinuxDvbSwitch(&context, "audio"));
    assert(truehd_released == 1 && audioRunning);
    assert(requests[0] == AUDIO_STOP && requests[1] == AUDIO_CLEAR_BUFFER);
    assert(requests[2] == AUDIO_SET_BYPASS_MODE && requests[3] == AUDIO_PLAY);
}

static void truehd_clear_stops_first(void)
{
    start_truehd();
    audio_encoding = "A_IPCM";
    assert(!LinuxDvbClear(&context, "audio"));
    assert(truehd_released == 1 && audioRunning);
    assert(requests[1] == AUDIO_STOP && requests[2] == AUDIO_PLAY);
}

/* After the stop nothing starts a decoder again: the FFMPEG thread can still
 * be in a packet and restart the video output after a long gap, or play,
 * clear and continue (a VIDEO_PLAY right after the stop crashed the Vu+ Solo
 * SE driver). Only the requests before the decoder start may still come. */
static void no_start_after_stop(void)
{
    int i;
    start();
    PlaybackDieNow(1);
    assert(!LinuxDvbStop(&context, "video"));
    assert(!LinuxDvbStop(&context, "audio"));
    request_count = 0;
    assert(!LinuxDvbSwitch(&context, "video"));
    assert(!LinuxDvbSwitch(&context, "audio"));
    assert(!LinuxDvbClear(&context, "video"));
    assert(!LinuxDvbClear(&context, "audio"));
    assert(!LinuxDvbContinue(&context, "video"));
    assert(!LinuxDvbContinue(&context, "audio"));
    LinuxDvbPlay(&context, "video");
    LinuxDvbPlay(&context, "audio");
    for (i = 0; i < request_count; i++)
        assert(requests[i] == VIDEO_SET_STREAMTYPE || requests[i] == AUDIO_SET_BYPASS_MODE);
}

/* The restarted video decoder gets the codec data again: the writer is reset
 * before VIDEO_SET_STREAMTYPE, the audio writer is left alone. */
static void video_restart_resets_the_writer(void)
{
    start();
    assert(!LinuxDvbSwitch(&context, "video"));
    assert(video_resets == 1 && !audio_resets);
    assert(request_count == 4 && requests[0] == VIDEO_STOP && requests[1] == VIDEO_CLEAR_BUFFER);
    assert(requests[2] == VIDEO_SET_STREAMTYPE && requests[3] == VIDEO_PLAY);
}

static void dash_video_restart_continues(void)
{
    start();
    playback.isDash = 1;
    assert(!LinuxDvbSwitch(&context, "video"));
    assert(request_count == 5 && requests[3] == VIDEO_PLAY && requests[4] == VIDEO_CONTINUE);
}

static void dash_audio_restart_continues(void)
{
    start();
    playback.isDash = 1;
    assert(!LinuxDvbSwitch(&context, "audio"));
    assert(request_count >= 2 && requests[request_count - 2] == AUDIO_PLAY &&
           requests[request_count - 1] == AUDIO_CONTINUE);
}

static void dash_hisilicon_audio_reconfigures_without_stop(void)
{
    start();
    stb_type = STB_HISILICON;
    playback.isDash = 1;
    audioRunning = true;
    currentAudioBypass = AUDIOTYPE_AC3_PLUS;
    assert(!LinuxDvbSwitch(&context, "audio"));
    assert(request_count == 2 && requests[0] == AUDIO_CLEAR_BUFFER &&
           requests[1] == AUDIO_SET_BYPASS_MODE);
    assert(audio_resets == 1 && audioRunning && currentAudioBypass == AUDIOTYPE_RAW);
}

static void dash_hisilicon_audio_reconfigure_rejected(void)
{
    start();
    stb_type = STB_HISILICON;
    playback.isDash = 1;
    audioRunning = true;
    currentAudioBypass = AUDIOTYPE_AC3_PLUS;
    failing_request = AUDIO_SET_BYPASS_MODE;
    assert(LinuxDvbSwitch(&context, "audio") < 0);
    assert(request_count == 3 && currentAudioBypass == AUDIOTYPE_AC3_PLUS);
}

static void dash_video_codec_rejected(void)
{
    start();
    playback.isDash = 1;
    failing_request = VIDEO_SET_STREAMTYPE;
    assert(LinuxDvbSwitch(&context, "video") < 0);
    assert(request_count == 4 && requests[0] == VIDEO_STOP && requests[1] == VIDEO_CLEAR_BUFFER);
    assert(requests[2] == VIDEO_SET_STREAMTYPE && requests[3] == VIDEO_SET_STREAMTYPE);
    assert(!videoRunning);
}

static void dash_video_stop_rejected(void)
{
    start();
    playback.isDash = 1;
    failing_request = VIDEO_STOP;
    assert(LinuxDvbSwitch(&context, "video") < 0);
    assert(request_count == 1 && requests[0] == VIDEO_STOP && !video_resets);
}

static void dash_video_restart_paused(void)
{
    start();
    playback.isDash = playback.isPaused = 1;
    assert(!LinuxDvbSwitch(&context, "video"));
    assert(request_count == 5 && requests[3] == VIDEO_PLAY && requests[4] == VIDEO_FREEZE);
}

static void dash_missing_video(void)
{
    start();
    playback.isDash = playback.isAudio = playback.AVSync = 1;
    playback.isVideo = 0;
    isBufferedOutput = videoRunning = audioRunning = true;
    assert(!LinuxDvbSuspendMedia(&context, "video"));
    assert(request_count == 3 && requests[0] == VIDEO_STOP && requests[1] == VIDEO_CLEAR_BUFFER &&
           requests[2] == AUDIO_SET_AV_SYNC && !requested_sync);
    assert(!buffering_closes && !videoRunning && audioRunning && !videoStopped);
    request_count = 0;
    assert(!LinuxDvbSuspendMedia(&context, "video"));
    assert(request_count == 1 && requests[0] == AUDIO_SET_AV_SYNC);
    playback.isVideo = 1;
    assert(!LinuxDvbAVSync(&context, "audio") && requested_sync == 1);
}

static int run(const char *name, void (*test)(void))
{
    int status;
    pid_t child = fork();
    assert(child >= 0);
    if (!child)
    {
        test();
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    if (WIFEXITED(status) && !WEXITSTATUS(status))
        return 0;
    fprintf(stderr, "dvb_restart: %s failed\n", name);
    return 1;
}

int main(void)
{
    int failed = 0;
    failed += run("clear, AUDIO_PLAY rejected", clear_with_play_rejected);
    failed += run("clear, AUDIO_CONTINUE rejected", clear_with_continue_rejected);
    failed += run("clear, AUDIO_CLEAR_BUFFER rejected", clear_rejected);
    failed += run("DASH HiSilicon E-AC-3 clear", dash_hisilicon_eac3_clear_keeps_decoder_running);
    failed += run("non-DASH HiSilicon E-AC-3 clear", non_dash_hisilicon_eac3_clear_still_restarts);
    failed += run("video restart resets the writer", video_restart_resets_the_writer);
    failed += run("DASH video restart continues", dash_video_restart_continues);
    failed += run("DASH audio restart continues", dash_audio_restart_continues);
    failed += run("DASH HiSilicon audio reconfigure", dash_hisilicon_audio_reconfigures_without_stop);
    failed += run("DASH HiSilicon audio reconfigure rejected", dash_hisilicon_audio_reconfigure_rejected);
    failed += run("TrueHD to E-AC-3", truehd_switch_stops_first);
    failed += run("TrueHD to PCM, seek first", truehd_clear_stops_first);
    failed += run("no decoder start after the stop", no_start_after_stop);
    failed += run("DASH video codec rejected", dash_video_codec_rejected);
    failed += run("DASH video stop rejected", dash_video_stop_rejected);
    failed += run("DASH video restart paused", dash_video_restart_paused);
    failed += run("DASH missing video preserves audio queue", dash_missing_video);
    return failed ? 1 : 0;
}
