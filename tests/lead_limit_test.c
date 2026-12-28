#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define clock_gettime test_clock_gettime
int test_clock_gettime(clockid_t clock, struct timespec *now);
#include "../container/lead_limit.c"
#undef clock_gettime

/* The lead limit (EP3_LEAD_LIMIT_MS) against decoder clocks that run with a
 * test clock: every wait of the code under test moves the time by 40 ms and
 * the running decoder clocks with it. The environment is read once per
 * process, so every case runs in a child of its own. */

#define SECOND 90000LL

static int64_t now_ms = 1000000;
static int64_t waited_ms;
static int stopped;
static uint32_t change_serial;
/* the decoder clocks (90 kHz, <= 0 none) and whether they run */
static int64_t video_clock = 100 * SECOND, audio_clock = 100 * SECOND;
static int clocks_run = 1;
/* called after every wait: the "other thread" of a case */
static void (*after_wait)(void);

int test_clock_gettime(clockid_t clock, struct timespec *now)
{
    assert(clock == CLOCK_MONOTONIC);
    now->tv_sec = now_ms / 1000;
    now->tv_nsec = (now_ms % 1000) * 1000000;
    return 0;
}

int8_t PlaybackDieNow(int8_t value)
{
    (void)value;
    return stopped;
}

uint32_t PlaybackChangeSerial(void)
{
    return change_serial;
}

void PlaybackWaitChange(uint32_t serial, int32_t timeoutMs)
{
    assert(serial == change_serial && timeoutMs > 0 && timeoutMs <= 1000);
    now_ms += timeoutMs;
    waited_ms += timeoutMs;
    if (clocks_run)
    {
        video_clock += timeoutMs * 90;
        audio_clock += timeoutMs * 90;
    }
    if (after_wait)
        after_wait();
}

void LinuxDvbDiag(LinuxDvbDiag_t *diag)
{
    memset(diag, 0, sizeof(*diag));
    diag->videoPts = video_clock;
    diag->audioPts = audio_clock;
}

static PlaybackHandler_t playback = {.isPlaying = 1};
static Context_t context = {.playback = &playback};

/* Returns the ms the packet was held: the packet as it comes. */
static int64_t raw(int32_t audio, int64_t pts)
{
    int64_t before = waited_ms;
    LeadLimitWait(&context, audio, pts);
    return waited_ms - before;
}

/* The same, as the next packet of a stream the decoder plays already: the
 * run began a second before its clock, the last packet was 40 ms before. */
static int64_t held(int32_t audio, int64_t pts)
{
    if (g_lead_stamp == playback.stamp)
    {
        if (g_lead_run[audio] < 0)
            g_lead_run[audio] = (audio ? audio_clock : video_clock) - SECOND;
        g_lead_last[audio] = pts - 3600;
    }
    return raw(audio, pts);
}

static void limit(const char *ms)
{
    assert(!setenv("EP3_LEAD_LIMIT_MS", ms, 1));
}

/* Unset: 15 s. Held until the clock is 15 s behind the packet. */
static void default_limit(void)
{
    assert(LeadLimitMs() == 15000);
    assert(!held(0, video_clock + 15 * SECOND));
    assert(held(0, video_clock + 17 * SECOND) == 2000);
    assert(!g_lead_held_ms[1] && g_lead_held_ms[0] == 2000);
}

static void off(void)
{
    limit("0");
    assert(LeadLimitMs() == 0);
    assert(!held(0, video_clock + 60 * SECOND));
}

static void off_negative(void) { limit("-5"); off(); }
static void off_text(void) { limit("fast"); assert(LeadLimitMs() == 0); }

static void empty_is_default(void)
{
    limit("");
    assert(LeadLimitMs() == 15000);
}

/* Audio is held against the audio clock, not the video one. */
static void audio_own_clock(void)
{
    limit("5000");
    video_clock = 200 * SECOND;
    assert(!held(1, audio_clock + 4 * SECOND));
    assert(held(1, audio_clock + 6 * SECOND) == 1000);
    assert(g_lead_held_ms[1] == 1000 && !g_lead_held_ms[0]);
}

/* No clock (sh4, a decoder that has not started or answers 0): nothing held. */
static void no_clock(void)
{
    limit("5000");
    video_clock = 0;
    assert(!held(0, 60 * SECOND));
    video_clock = -1;
    assert(!held(0, 60 * SECOND));
}

static void no_timestamp(void)
{
    limit("5000");
    assert(!held(0, (int64_t)INVALID_PTS_VALUE));
    assert(!held(0, -1));
}

/* Far beyond: a jump of the stream or the clock, not a full buffer. */
static void far_ahead(void)
{
    limit("5000");
    assert(!held(0, video_clock + 400 * SECOND));
}

/* Behind the clock: written at once. */
static void behind(void)
{
    limit("5000");
    assert(!held(0, video_clock - 10 * SECOND));
}

/* Over the 33 bit wrap of the decoder clock. */
static void wrap(void)
{
    limit("5000");
    video_clock = LEAD_PTS_MASK + 1 - 2 * SECOND;
    /* 8 s ahead, written as a timestamp after the wrap */
    assert(held(0, 6 * SECOND) == 3000);
    /* the clock now stands after the wrap, the packet before it is behind */
    assert(!held(0, LEAD_PTS_MASK - 4 * SECOND));
}

static void clock_stands(void)
{
    limit("5000");
    clocks_run = 0;
    assert(held(0, video_clock + 10 * SECOND) == LEAD_STUCK_MS);
}

static void do_seek(void)
{
    if (waited_ms >= 1000)
        playback.stamp = &playback;
}

static void seek_ends_the_wait(void)
{
    limit("5000");
    after_wait = do_seek;
    assert(held(0, video_clock + 20 * SECOND) == 1000);
    /* the first packet after the seek: the clock is still the old one */
    after_wait = NULL;
    assert(!held(0, video_clock + 6 * SECOND));
}

/* After a seek forward the clock shows the old position until the decoder
 * plays the new data: nothing is held until it has reached the run. */
static void run_after_a_seek(void)
{
    int64_t start = video_clock, p;

    limit("5000");
    assert(!held(0, start + SECOND));
    playback.stamp = &playback;
    for (p = start + 60 * SECOND; p <= start + 80 * SECOND; p += SECOND)
        assert(!raw(0, p));
    /* the clear came with the first packet, the decoder plays the run */
    video_clock = start + 60 * SECOND;
    assert(raw(0, start + 81 * SECOND) == 16000);
    assert(g_lead_run[0] == start + 60 * SECOND);
}

/* The same for a jump of the timestamps within the stream (a new segment,
 * an ad break): forward more than 5 s or back more than 1 s. */
static void jump_in_the_stream(void)
{
    int64_t start = video_clock, p;

    limit("5000");
    assert(!held(0, start + SECOND));
    for (p = start + 2 * SECOND; p <= start + 4 * SECOND; p += SECOND)
        assert(!raw(0, p));
    assert(raw(0, start + 7 * SECOND) == 2000);
    /* forward by a minute: the decoder still plays out the old run */
    for (p = start + 70 * SECOND; p <= start + 90 * SECOND; p += SECOND)
        assert(!raw(0, p));
    video_clock = start + 70 * SECOND;
    assert(raw(0, start + 91 * SECOND) == 16000);
    /* back by 2 s: a new run again */
    assert(!raw(0, start + 89 * SECOND));
    assert(!raw(0, start + 92 * SECOND));
    video_clock = start + 89 * SECOND;
    assert(raw(0, start + 96 * SECOND) == 2000);
    assert(g_lead_run[0] == start + 89 * SECOND);
}

static void do_stop(void)
{
    if (waited_ms >= 1000)
        stopped = 1;
}

static void stop_ends_the_wait(void)
{
    limit("5000");
    after_wait = do_stop;
    assert(held(0, video_clock + 20 * SECOND) == 1000);
    assert(!held(0, video_clock + 20 * SECOND));
}

/* paused from 1 s to 6 s of the wait: the clocks stand meanwhile */
static void do_pause(void)
{
    if (waited_ms >= 1000 && waited_ms < 6000)
    {
        playback.isPaused = 1;
        clocks_run = 0;
    }
    else if (waited_ms >= 6000)
    {
        playback.isPaused = 0;
        clocks_run = 1;
    }
}

/* A pause does not end the wait, and its standing clock is no stuck decoder:
 * the buffer would fill up to what the driver takes meanwhile. */
static void pause_keeps_the_wait(void)
{
    limit("5000");
    after_wait = do_pause;
    assert(held(0, video_clock + 20 * SECOND) == 20000);
}

static void stop_after_5s(void)
{
    if (waited_ms >= 5000)
        stopped = 1;
}

/* Paused before the packet came: held until the pause ends (here a stop). */
static void held_in_a_pause(void)
{
    limit("5000");
    playback.isPaused = 1;
    clocks_run = 0;
    after_wait = stop_after_5s;
    assert(held(0, video_clock + 20 * SECOND) == 5000);
    assert(!held(0, video_clock + 20 * SECOND));
}

/* The audio switch of static DASH in a pause: the position is noted for the
 * continue, both decoders are cleared (some clocks answer 0 then) and the
 * stamp changes. Released by it, the next packets are held against the noted
 * position until the continue seeks there. */
static int64_t switch_ms, continue_ms, clock_after_switch;
static int seeks_on_continue = 1;

static void do_switch_and_continue(void)
{
    if (waited_ms == switch_ms)
    {
        playback.seekOnContinue = seeks_on_continue;
        playback.seekOnContinuePts = video_clock;
        video_clock = audio_clock = clock_after_switch;
        playback.stamp = &playback;
    }
    else if (waited_ms == continue_ms)
    {
        playback.seekOnContinue = 0;
        playback.isPaused = 0;
        playback.stamp = &context;
    }
}

static void switch_in_a_pause(void)
{
    int64_t start = video_clock;

    limit("5000");
    switch_ms = 1000;
    continue_ms = 4000;
    playback.isPaused = 1;
    clocks_run = 0;
    after_wait = do_switch_and_continue;
    assert(held(0, start + 6 * SECOND) == 1000);
    /* within the limit of the noted position: written */
    assert(!raw(1, start + 4 * SECOND));
    assert(raw(0, start + 6 * SECOND + 3600) == 3000);
    /* the seek of the continue: a new run, nothing to compare with yet */
    video_clock = audio_clock = start;
    assert(!raw(0, start + SECOND));
}

static void switch_in_a_pause_clock_stays(void)
{
    clock_after_switch = video_clock;
    switch_in_a_pause();
}

static void switch_in_a_pause_audio(void)
{
    int64_t start = audio_clock;

    limit("5000");
    switch_ms = 1000;
    continue_ms = 4000;
    playback.isPaused = 1;
    clocks_run = 0;
    after_wait = do_switch_and_continue;
    assert(held(1, start + 6 * SECOND) == 1000);
    assert(raw(1, start + 6 * SECOND + 3600) == 3000);
}

/* Live DASH does not seek on the continue: the new data plays from the read
 * position, which the clock reaches only with it. Not held, as after a seek. */
static void switch_in_a_pause_live(void)
{
    int64_t start = video_clock;

    limit("5000");
    switch_ms = 1000;
    clock_after_switch = start;
    seeks_on_continue = 0;
    playback.isPaused = 1;
    clocks_run = 0;
    after_wait = do_switch_and_continue;
    assert(held(0, start + 6 * SECOND) == 1000);
    assert(!raw(0, start + 7 * SECOND));
    assert(!raw(0, start + 12 * SECOND));
}

static void trick_play(void)
{
    limit("5000");
    playback.isForwarding = 1;
    assert(!held(0, video_clock + 20 * SECOND));
    playback.isForwarding = 0;
    playback.BackWard = 1;
    assert(!held(0, video_clock + 20 * SECOND));
    playback.BackWard = 0;
    playback.SlowMotion = 2;
    assert(!held(0, video_clock + 20 * SECOND));
    playback.SlowMotion = 0;
    playback.isSeeking = 1;
    assert(!held(0, video_clock + 20 * SECOND));
}

/* One log line per hold: logged again only after the lead fell 2 s below
 * the limit or after a seek. */
static void logged_once(void)
{
    limit("5000");
    assert(held(0, video_clock + 6 * SECOND) == 1000 && g_lead_logged[0]);
    assert(held(0, video_clock + 5 * SECOND + SECOND / 2) == 520);
    /* within the limit, but not 2 s below it: still logged */
    assert(!held(0, video_clock + 4 * SECOND) && g_lead_logged[0]);
    assert(!held(0, video_clock + 2 * SECOND) && !g_lead_logged[0]);
    assert(held(0, video_clock + 6 * SECOND) == 1000 && g_lead_logged[0]);
    playback.stamp = &context;
    assert(!held(0, video_clock) && !g_lead_logged[0]);
    assert(!g_lead_logged[1]);
}

static const struct
{
    const char *name;
    void (*test)(void);
} cases[] = {
    {"15 s without EP3_LEAD_LIMIT_MS", default_limit},
    {"off with 0", off},
    {"off with a negative value", off_negative},
    {"off with text", off_text},
    {"empty is the default", empty_is_default},
    {"audio against its own clock", audio_own_clock},
    {"no decoder clock", no_clock},
    {"no timestamp", no_timestamp},
    {"far beyond the limit", far_ahead},
    {"behind the clock", behind},
    {"over the 33 bit wrap", wrap},
    {"a clock that stands", clock_stands},
    {"a seek ends the wait", seek_ends_the_wait},
    {"not held before the clock reached the run after a seek", run_after_a_seek},
    {"a jump of the timestamps starts a new run", jump_in_the_stream},
    {"a stop ends the wait", stop_ends_the_wait},
    {"a pause keeps the wait", pause_keeps_the_wait},
    {"held in a pause", held_in_a_pause},
    {"an audio switch in a pause, decoder clock 0 after it", switch_in_a_pause},
    {"an audio switch in a pause, decoder clock stays", switch_in_a_pause_clock_stays},
    {"an audio switch in a pause, audio held", switch_in_a_pause_audio},
    {"an audio switch in a pause, live", switch_in_a_pause_live},
    {"trick play and seeking", trick_play},
    {"one log line per hold", logged_once},
};

/* every case in a child of its own, see above */
int main(void)
{
    size_t i;
    int failed = 0;
    unsetenv("EP3_LEAD_LIMIT_MS");
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int status = -1;
        pid_t child = fork();
        if (child == 0)
        {
            cases[i].test();
            _exit(0);
        }
        if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        {
            fprintf(stderr, "lead_limit: %s failed\n", cases[i].name);
            failed++;
        }
    }
    return failed ? 1 : 0;
}
