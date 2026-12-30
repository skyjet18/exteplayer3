/*
 * GPL
 * duckbox 2010
 */

/* ***************************** */
/* Includes                      */
/* ***************************** */

#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <sys/types.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <libavutil/time.h>

#include "playback.h"
#include "debug.h"
#include "common.h"
#include "misc.h"

/* ***************************** */
/* Macros/Constants              */
/* ***************************** */
#define cERR_PLAYBACK_NO_ERROR      0
#define cERR_PLAYBACK_ERROR        -1

#define cMaxSpeed_ff   128 /* fixme: revise */
#define cMaxSpeed_fr   -320 /* fixme: revise */

#define MAX_PLAYBACK_DIE_NOW_CALLBACKS 10

static pthread_mutex_t continue_mutex = PTHREAD_MUTEX_INITIALIZER;
static int64_t last_continue_us;
static uint32_t playback_stamp;

/* The stamp of the read position (playback->stamp): the play thread takes it
 * before it reads a packet, a seek (and the DASH audio switch) changes it
 * before it queues the seek and clears the output, the stop sets it to -1.
 * The buffered output (-b) drops the packets of an old stamp. Without it the
 * play thread compares the stamp right before it writes a packet (Write() in
 * container_ffmpeg.c) and drops the packet when it has changed. The command
 * thread does not wait for a write: a packet that is already in the write
 * when the clear comes can still get through (a short window, the write is
 * short); the one read before the seek and written after the clear, which
 * the container lock released for the write let through, is dropped. */
static void PlaybackStampSet(Context_t *context, void *stamp)
{
    __atomic_store_n(&context->playback->stamp, stamp, __ATOMIC_SEQ_CST);
}

static void PlaybackStampNew(Context_t *context)
{
    playback_stamp += 1;
    PlaybackStampSet(context, (void *)(uintptr_t)playback_stamp);
}

/* the time of a continue, set before the decoders run again: a write that
 * blocked through the pause returns with OUTPUT_CONTINUE, and the play thread
 * must not see isPaused 0 with the time of an earlier continue (a long gap,
 * the video output reinitialized) */
static void PlaybackStampContinue(void)
{
    pthread_mutex_lock(&continue_mutex);
    last_continue_us = av_gettime_relative();
    pthread_mutex_unlock(&continue_mutex);
}

int64_t PlaybackLastContinue(void)
{
    int64_t value;
    pthread_mutex_lock(&continue_mutex);
    value = last_continue_us;
    pthread_mutex_unlock(&continue_mutex);
    return value;
}

/* A change of the play state (continue, stop, seek, audio switch) for the
 * threads that wait for one in PlaybackWaitChange() instead of polling. */
static pthread_mutex_t change_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change_cond = PTHREAD_COND_INITIALIZER;
static uint32_t change_serial;

static void PlaybackChanged(void)
{
    pthread_mutex_lock(&change_mutex);
    change_serial++;
    pthread_cond_broadcast(&change_cond);
    pthread_mutex_unlock(&change_mutex);
}

uint32_t PlaybackChangeSerial(void)
{
    uint32_t serial;
    pthread_mutex_lock(&change_mutex);
    serial = change_serial;
    pthread_mutex_unlock(&change_mutex);
    return serial;
}

/* Returns after a change of the play state since PlaybackChangeSerial() gave
 * serial, or after timeoutMs. The caller takes the serial before it looks at
 * the state: a change in between ends the wait at once. */
void PlaybackWaitChange(uint32_t serial, int32_t timeoutMs)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeoutMs / 1000;
    until.tv_nsec += (long)(timeoutMs % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L)
    {
        until.tv_sec += 1;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&change_mutex);
    while (change_serial == serial &&
           0 == pthread_cond_timedwait(&change_cond, &change_mutex, &until));
    pthread_mutex_unlock(&change_mutex);
}

/* ***************************** */
/* Variables                     */
/* ***************************** */

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
extern void set_pause_timeout(uint8_t pause);
static int32_t PlaybackTerminate(Context_t  *context);

/* Set once by the first PlaybackDieNow(1), from the stop of main() or the end
 * of the play thread; the callbacks (wake-ups of threads that wait in a poll)
 * are registered by the threads of the output while it may already be set.
 * dieNow is a 32-bit int with __atomic access, the exchange decides which
 * caller runs the callbacks. The slots and dieNow are sequentially consistent:
 * a callback stored before the stop went through the slots is called by it,
 * and a thread that stores its callback later sees dieNow set at its next
 * PlaybackDieNow(0), which every waiting loop asks before it waits. The
 * registration does not call the callback itself: a wake-up may register on
 * its first call (pthread_once in the writer), it would run inside itself. */
static int32_t dieNow = 0;
static PlaybackDieNowCallback playbackDieNowCallbacks[MAX_PLAYBACK_DIE_NOW_CALLBACKS] = {NULL};

/* ***************************** */
/* MISC Functions                */
/* ***************************** */
int8_t PlaybackDieNow(int8_t val)
{
    if(val && 0 == __atomic_exchange_n(&dieNow, 1, __ATOMIC_SEQ_CST))
    {
        uint32_t i = 0;
        while (i < MAX_PLAYBACK_DIE_NOW_CALLBACKS)
        {
            PlaybackDieNowCallback callback = __atomic_load_n(&playbackDieNowCallbacks[i], __ATOMIC_SEQ_CST);
            if (callback == NULL)
            {
                break;
            }
            callback();
            i += 1;
        }
        PlaybackChanged();
    }
    return (int8_t)__atomic_load_n(&dieNow, __ATOMIC_SEQ_CST);
}

bool PlaybackDieNowRegisterCallback(PlaybackDieNowCallback callback)
{
    bool ret = false;
    if (callback)
    {
        uint32_t i = 0;
        while (i < MAX_PLAYBACK_DIE_NOW_CALLBACKS)
        {
            PlaybackDieNowCallback slot = __atomic_load_n(&playbackDieNowCallbacks[i], __ATOMIC_SEQ_CST);
            if (slot == callback)
            {
                ret = true;
                break;
            }

            if (slot == NULL)
            {
                /* another thread may take the slot at the same time: then
                 * the same slot is looked at again */
                if (__atomic_compare_exchange_n(&playbackDieNowCallbacks[i], &slot, callback, false,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                {
                    ret = true;
                    break;
                }
                continue;
            }
            i += 1;
        }
    }
    return ret;
}

/* ***************************** */
/* Functions                     */
/* ***************************** */

static int PlaybackStop(Context_t  *context);

static int PlaybackOpen(Context_t  *context, PlayFiles_t *pFiles)
{
    if (context->playback->isPlaying)
    {
        PlaybackStop(context);
    }
    
    char *uri = pFiles->szFirstFile;
    
    playback_printf(10, "URI=%s\n", uri);

    if (context->playback->isPlaying)
    { // shouldn't happen
        playback_err("playback already running\n");
        return cERR_PLAYBACK_ERROR;
    }

    char * extension = NULL;
    /* the uri of an earlier open that failed: only a stop frees it */
    char *old_uri = context->playback->uri;

    context->playback->uri = strdup(uri);
    if (old_uri != uri)
        free(old_uri);
    if (!context->playback->uri)
    {
        playback_err("cannot allocate the uri\n");
        return cERR_PLAYBACK_ERROR;
    }

    context->playback->isFile = 0;
    context->playback->isHttp = 0;

    if (!strncmp("file://", uri, 7) || !strncmp("myts://", uri, 7)) 
    {
        context->playback->isFile = 1;
        if (!strncmp("myts://", uri, 7)) 
        {
            memcpy(context->playback->uri, "file", 4);
            context->playback->noprobe = 1;
        } 
        else
        {
            context->playback->noprobe = 0;
        }

        extension = getExtension(context->playback->uri+7);
        if(!extension)
        {
            playback_err("Wrong extension (%s)\n", context->playback->uri+7);
            return cERR_PLAYBACK_ERROR;
        }
    } 
    else if (strstr(uri, "://")) 
    {
        context->playback->isHttp = 1;
        extension = "mp3";
        if (!strncmp("mms://", uri, 6)) 
        {
            // mms is in reality called rtsp, and ffmpeg expects this
            char * tUri = (char*)malloc(strlen(uri) + 2);
            if (!tUri)
            {
                playback_err("cannot allocate the uri\n");
                return cERR_PLAYBACK_ERROR;
            }
            strncpy(tUri+1, uri, strlen(uri)+1);
            strncpy(tUri, "rtsp", 4);
            free(context->playback->uri);
            context->playback->uri = tUri;
        }
    }
    else
    {
        playback_err("Unknown stream (%s)\n", uri);
        return cERR_PLAYBACK_ERROR;
    }

    pFiles->szFirstFile = context->playback->uri;
    if ((context->container->Command(context, CONTAINER_ADD, extension) < 0)
        ||  (!context->container->selectedContainer)
        ||  (context->container->selectedContainer->Command(context, CONTAINER_INIT, pFiles) < 0))
    {
        playback_err("CONTAINER_ADD failed\n");
        return cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value 0\n");

    return cERR_PLAYBACK_NO_ERROR;
}

static int PlaybackClose(Context_t  *context) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (context->container->Command(context, CONTAINER_DEL, NULL) < 0)
    {
        playback_err("container delete failed\n");
    }

    context->manager->audio->Command(context, MANAGER_DEL, NULL);
    context->manager->video->Command(context, MANAGER_DEL, NULL);

    context->playback->isPaused     = 0;
    context->playback->isPlaying    = 0;
    context->playback->isForwarding = 0;
    context->playback->BackWard     = 0;
    context->playback->SlowMotion   = 0;
    context->playback->Speed        = 0;
    if(context->playback->uri) 
    {
        free(context->playback->uri);
        context->playback->uri = NULL;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int PlaybackPlay(Context_t  *context) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (!context->playback->isPlaying) 
    {
        context->playback->AVSync = 1;
        ret = context->output->Command(context, OUTPUT_AVSYNC, NULL);
        if (ret != 0 && context->playback->isDash)
        {
            playback_err("DASH hardware A/V sync setup failed\n");
            return ret;
        }

        context->playback->isCreationPhase = 1;	// allows the created thread to go into wait mode
        ret = context->output->Command(context, OUTPUT_PLAY, NULL);

        if (ret != 0) 
        {
            playback_err("OUTPUT_PLAY failed!\n");
            playback_err("clearing isCreationPhase!\n");
            context->playback->isCreationPhase = 0;	// allow thread to go into next state
            context->playback->isPlaying       = 0;
            context->playback->isPaused        = 0;
            context->playback->isForwarding    = 0;
            context->playback->BackWard        = 0;
            context->playback->SlowMotion      = 0;
            context->playback->Speed           = 0;
            context->container->selectedContainer->Command(context, CONTAINER_STOP, NULL);
        }
        else 
        {
            context->playback->isPlaying    = 1;
            context->playback->isPaused     = 0;
            context->playback->isForwarding = 0;
            context->playback->BackWard     = 0;
            context->playback->SlowMotion   = 0;
            context->playback->Speed        = 1;

            playback_printf(10, "clearing isCreationPhase!\n");

            context->playback->isCreationPhase = 0;	// allow thread to go into next state

            ret = context->container->selectedContainer->Command(context, CONTAINER_PLAY, NULL);
            if (ret != 0) {
                playback_err("CONTAINER_PLAY failed!\n");
            }

        }
    }
    else
    {
        playback_err("playback already running\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackSeekCmd(Context_t  *context, int64_t *pos, ContainerCmd_t containerCmd);

#ifdef HAVE_KEYFRAME_TRICK
static int32_t PlaybackContinue(Context_t  *context);

/* the stream PTS to play on from after the trick play */
static int64_t trickResumePts = INVALID_PTS_VALUE;

/* linuxdvb: the hardware A/V sync (DASH) is off while it winds, no audio
 * is written then; the output reads isForwarding/BackWard.
 * The Dreambox audio service keeps its sync. */
static void PlaybackTrickSync(Context_t *context)
{
#ifndef HAVE_DREAMNEXTGEN
    if (context->playback->AVSync)
        context->output->Command(context, OUTPUT_AVSYNC, NULL);
#else
    (void)context;
#endif
}

/* Smooth fast forward: the video decoder gets every frame and plays them at
 * the speed, no audio is written. Forwards up to this speed; above it,
 * backwards and where the output refuses it the player winds on keyframes.
 * EP3_SMOOTH_FF=<speed> sets another limit, 0 is off.
 * The driver of a Vu+ Uno 4K SE takes less data the higher the speed is: at 8x
 * the picture stands once the buffered seconds are gone, at 4x with some
 * files. PlaybackSmoothCheck() goes on with keyframes before that. */
#define SMOOTH_FF_MAX 4
/* Pixels the decoder has to do in a second: 1080p50 at 4x, 4K with 25 frames at
 * 2x. 4K with 50 frames has too little data at 2x already. */
#define SMOOTH_FF_PIXELS 500000000LL
static bool smoothForward = false;
static bool smoothRefused = false;  /* by the output */
/* where it started: the decoder has no position before its first picture */
static int64_t smoothFromPts = 0;
static int32_t smoothTooFast = 0;   /* a speed the decoder got too little data at */
static int64_t smoothLeadMax = 0;   /* the most video ahead of the position */
static int64_t smoothLastPts = 0;   /* the last position, and since when */
static int64_t smoothLastMs = 0;
static int32_t PlaybackPts(Context_t *context, int64_t *pts);

static int32_t PlaybackSmoothMax(void)
{
    static int32_t max = -1;
    if (max < 0)
    {
        const char *env = getenv("EP3_SMOOTH_FF");
        max = env && *env ? atoi(env) : SMOOTH_FF_MAX;
        if (max < 0)
            max = 0;
    }
    return max;
}

/* the decoder back to its normal pace */
static void PlaybackSmoothEnd(Context_t *context)
{
    smoothForward = false;
    context->playback->isForwarding = 0;
    context->playback->Speed        = 1;
    context->output->Command(context, OUTPUT_FASTFORWARD, NULL);
}

static bool PlaybackSmoothUsable(Context_t *context, int32_t speed)
{
    int64_t length = 0;
    Track_t *track = NULL;

    if (smoothRefused || speed <= 1 || speed > PlaybackSmoothMax() || !context->playback->isVideo ||
        (smoothTooFast && speed >= smoothTooFast))
        return false;
    context->manager->video->Command(context, MANAGER_GET_TRACK, &track);
    if (track && track->width > 0 && track->height > 0 &&
        (int64_t)track->width * track->height * track->frame_rate / 1000 * speed > SMOOTH_FF_PIXELS)
        return false;
    /* a live input has nothing ahead */
    return !context->playback->isTSLiveMode &&
           context->container->selectedContainer->Command(context, CONTAINER_LENGTH, &length) == 0 && length > 0;
}

static bool PlaybackSmoothStart(Context_t *context, int32_t speed)
{
    /* set first: the output and the play thread read them */
    smoothForward = true;
    smoothLeadMax = 0;
    smoothLastPts = INVALID_PTS_VALUE;
    context->playback->Speed        = speed;
    context->playback->isForwarding = 1;
    if (context->output->Command(context, OUTPUT_FASTFORWARD, NULL) != 0)
    {
        smoothRefused = true;
        PlaybackSmoothEnd(context);
        return false;
    }
    return true;
}

static void PlaybackTrickEnd(Context_t *context)
{
    int64_t pts = 0;

    if (smoothForward)
    {
        /* audio and video start together again at the picture on screen */
        if (PlaybackPts(context, &pts) == 0 && pts > 0)
            trickResumePts = pts;
        PlaybackSmoothEnd(context);
    }
    else if (context->container->selectedContainer->Command(context, CONTAINER_TRICK, &pts) == 0 && pts != INVALID_PTS_VALUE)
    {
        trickResumePts = pts;
    }
    context->playback->isForwarding = 0;
    context->playback->BackWard     = 0;
    context->playback->Speed        = 1;
    PlaybackTrickSync(context);
}

/* A seek while it winds, or while the picture stands after a trick play
 * that failed (enigma2 then winds with jumps, gf after gf, and sends no c
 * in between): the trick play ends as with c, at the picture on screen,
 * which a relative seek goes from; then the seek is done as any other. */
static void PlaybackTrickEndForSeek(Context_t *context)
{
    if (!context->playback->isPlaying || context->playback->isPaused ||
        !(context->playback->isForwarding || context->playback->BackWard))
    {
        return;
    }
    playback_printf(10, "seek while winding: the trick play ends\n");
    PlaybackTrickEnd(context);
    /* (no video gap to mark as after a pause: keyframes came all along) */
    context->output->Command(context, OUTPUT_CONTINUE, NULL);
    context->playback->SlowMotion = 0;
    PlaybackChanged();
}

/* Wind forwards (speed > 1) or backwards (speed < 0). */
static int32_t PlaybackTrick(Context_t *context, int32_t speed)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;
    int64_t arg = speed;

    playback_printf(10, "speed %d\n", speed);

    if (speed == 0 || speed == 1)
    {
        return PlaybackContinue(context);
    }
    if (!context->playback->isPlaying || context->playback->isSeeking || context->playback->SlowMotion)
    {
        playback_err("trick play not possible\n");
        return cERR_PLAYBACK_ERROR;
    }
    bool wasWinding = context->playback->isForwarding || context->playback->BackWard;
    bool smooth = false;
    if (PlaybackSmoothUsable(context, speed))
    {
        int64_t from = 0;
        PlaybackPts(context, &from);
        smoothFromPts = from;
        /* a winding on keyframes ends first, with its seek */
        if (wasWinding && !smoothForward)
        {
            PlaybackContinue(context);
            wasWinding = false;
        }
        smooth = PlaybackSmoothStart(context, speed);
    }
    else if (smoothForward)
    {
        PlaybackSmoothEnd(context);
        wasWinding = false;
    }
    if (!smooth && context->container->selectedContainer->Command(context, CONTAINER_TRICK, &arg) != 0)
    {
        return cERR_PLAYBACK_ERROR;
    }
    if (context->playback->isPaused)
    {
        set_pause_timeout(0);
        PlaybackStampContinue();
        context->output->Command(context, OUTPUT_CONTINUE, NULL);
        context->playback->isPaused = 0;
    }
    trickResumePts = INVALID_PTS_VALUE;
    context->playback->isForwarding = speed > 0;
    context->playback->BackWard     = speed < 0;
    context->playback->Speed        = speed;
    if (!wasWinding)
        PlaybackTrickSync(context);
    PlaybackChanged();

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

/* True while a smooth fast forward runs. When the video ahead of the position runs
 * out, or the picture stands, the winding goes on with keyframes at the same
 * speed, and this speed is not tried again. Not at the end of the input. */
static bool PlaybackSmoothCheck(Context_t *context)
{
    int64_t pts = 0, last = INVALID_PTS_VALUE, length = 0, ms, lead;
    int32_t speed = context->playback->Speed;
    struct timespec now;

    if (!smoothForward || !context->playback->isPlaying || context->playback->isPaused)
        return false;
    if (PlaybackPts(context, &pts) != 0 ||
        context->container->selectedContainer->Command(context, CONTAINER_LAST_PTS, &last) != 0 ||
        last == INVALID_PTS_VALUE ||
        context->container->selectedContainer->Command(context, CONTAINER_LENGTH, &length) != 0 ||
        last >= (length - 2) * 90000)
        return true;

    clock_gettime(CLOCK_MONOTONIC, &now);
    ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    if (pts != smoothLastPts)
    {
        smoothLastPts = pts;
        smoothLastMs = ms;
    }
    lead = last - pts;
    if (lead > smoothLeadMax)
        smoothLeadMax = lead;
    /* 0.4 s at the speed: two checks */
    if ((smoothLeadMax > 2 * 90000 && lead < smoothLeadMax / 3 && lead < speed * 36000LL) ||
        ms - smoothLastMs >= 800)
    {
        playback_printf(10, "smooth fast forward at %d: %"PRId64" ms of video left, on with keyframes\n",
                        speed, lead / 90);
        smoothTooFast = speed;
        PlaybackTrick(context, speed);
    }
    return smoothForward;
}
#endif

static int PlaybackPause(Context_t  *context) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (context->playback->isPlaying && !context->playback->isPaused) 
    {
#ifdef HAVE_KEYFRAME_TRICK
        /* the picture of the trick play stays, continue goes on from it */
        if (context->playback->isForwarding || context->playback->BackWard)
        {
            PlaybackTrickEnd(context);
        }
#endif
        set_pause_timeout(1);
        /* left over from a pause that ended with winding or slow motion */
        context->playback->seekOnContinue = 0;
        
        context->playback->isPaused     = 1;
        
        context->output->Command(context, OUTPUT_PAUSE, NULL);

        //context->playback->isPlaying  = 1;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 1;
    }
    else
    {
        playback_err("playback not playing or already in pause mode\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackContinue(Context_t  *context) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (context->playback->isPlaying &&
       (context->playback->isPaused || context->playback->isForwarding || 
        context->playback->BackWard || context->playback->SlowMotion)) 
    {
        /* only from the pause itself: winding and slow motion moved on */
        bool audioSwitched = context->playback->seekOnContinue && context->playback->isPaused &&
                             !context->playback->SlowMotion;

        context->playback->seekOnContinue = 0;
        set_pause_timeout(0);

#ifdef HAVE_KEYFRAME_TRICK
        if (context->playback->isForwarding || context->playback->BackWard)
        {
            PlaybackTrickEnd(context);
        }
#endif

        PlaybackStampContinue();
        context->output->Command(context, OUTPUT_CONTINUE, NULL);

        context->playback->isPaused     = 0;
        //context->playback->isPlaying  = 1;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 1;
        PlaybackChanged();

#ifdef HAVE_KEYFRAME_TRICK
        /* play on from the last picture of the trick play */
        if (trickResumePts != INVALID_PTS_VALUE)
        {
            /* to the ms of the picture, not to the whole second before it */
            int64_t ms = trickResumePts / 90;
            trickResumePts = INVALID_PTS_VALUE;
            PlaybackSeekCmd(context, &ms, CONTAINER_SEEK_ABS_MS);
            audioSwitched = false;
        }
#endif
        /* The audio track was switched in the pause, which refuses the seek of
         * the switch: done now. Without it the new track is heard only from
         * the read position on. Refused (an input that cannot seek back) it
         * stays at that. */
        if (audioSwitched)
        {
            int64_t ms = context->playback->seekOnContinuePts / 90;
            PlaybackSeekCmd(context, &ms, CONTAINER_SEEK_ABS_MS);
        }
    }
    else
    {
        playback_err("continue not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackStop(Context_t  *context) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");
    
    PlaybackDieNow(1);
    /* no clear follows that a write would have to come before: no wait */
    if (context && context->playback)
        __atomic_store_n(&context->playback->stamp, (void *)-1, __ATOMIC_SEQ_CST);

    if (context && context->playback && context->playback->isPlaying) 
    {

        context->playback->isPaused     = 0;
        context->playback->isPlaying    = 0;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 0;

        context->output->Command(context, OUTPUT_STOP, NULL);
        context->container->selectedContainer->Command(context, CONTAINER_STOP, NULL);

    }
    else
    {
        playback_err("stop not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackTerminate(Context_t  *context) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");
    
    PlaybackDieNow(1);

    if ( context && context->playback && context->playback->isPlaying ) 
    {
        //First Flush and than delete container, else e2 can't read length of file anymore

        if (context->output->Command(context, OUTPUT_FLUSH, NULL) < 0)
        {
            playback_err("failed to flush output.\n");
        }

        ret = context->container->selectedContainer->Command(context, CONTAINER_STOP, NULL);

        context->playback->isPaused     = 0;
        context->playback->isPlaying    = 0;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 0;

    } 
    else
    {
        playback_err("%p %p %d\n", context, context ? context->playback : NULL,
                     context && context->playback ? context->playback->isPlaying : -1);

        /* fixme: konfetti: we should return an error here but this seems to be a condition which
         * can happen and is not a real error, which leads to a dead neutrino. should investigate
         * here later.
         */
    }

    playback_printf(20, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackSeekCmd(Context_t  *context, int64_t *pos, ContainerCmd_t containerCmd);

static int32_t PlaybackSeek(Context_t  *context, int64_t *pos, uint8_t absolute)
{
    return PlaybackSeekCmd(context, pos, absolute ? CONTAINER_SEEK_ABS : CONTAINER_SEEK);
}

/* containerCmd: CONTAINER_SEEK (pos in s from the position), CONTAINER_SEEK_ABS
 * (pos in s), CONTAINER_SEEK_ABS_MS or CONTAINER_SEEK_ABS_MS_AFTER (pos in ms) */
static int32_t PlaybackSeekCmd(Context_t  *context, int64_t *pos, ContainerCmd_t containerCmd)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "pos: %"PRIu64"\n", *pos);

#ifdef HAVE_KEYFRAME_TRICK
    PlaybackTrickEndForSeek(context);
#endif
    if (context->playback->isPlaying && !context->playback->isForwarding && !context->playback->BackWard && !context->playback->SlowMotion && !context->playback->isPaused) 
    {
        uint8_t wasSeeking = context->playback->isSeeking;
        void *old_stamp = __atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST);
        context->playback->isSeeking = 1;
        PlaybackChanged();
        /* We changing current stamp, so all frames with old stamps will be skipped
         * Without this there could be situation when the ffmpeg thread is
         * in the av_read_frame(), so, even if we flushed data,  still
         * data from the old position were written (buffered output: the
         * buffer drops them; without it the write, see PlaybackStampSet())
         */
        PlaybackStampNew(context);
        ret = context->container->selectedContainer->Command(context, containerCmd, pos);
        if (ret == 0)
        {
#ifdef HAVE_KEYFRAME_TRICK
            /* the position was the picture of the trick play until now */
            trickResumePts = INVALID_PTS_VALUE;
#endif
            ret = context->output->Command(context, OUTPUT_CLEAR, NULL);
            if (ret < 0)
                playback_err("failed to clear output for seek\n");
        }
        else
        {
            PlaybackStampSet(context, old_stamp);
            playback_err("failed to queue seek\n");
        }
        context->playback->isSeeking = wasSeeking;
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackPts(Context_t  *context, int64_t *pts)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");

    *pts = 0;

    if (context->playback->isPlaying)
    {
        ret = context->output->Command(context, OUTPUT_PTS, pts);
#ifdef HAVE_KEYFRAME_TRICK
        /* the position in the stream, not the scaled PTS of the trick play */
        if (ret == 0 && (context->playback->isForwarding || context->playback->BackWard))
        {
            context->container->selectedContainer->Command(context, CONTAINER_TRICK_PTS, pts);
            if (smoothForward && *pts < smoothFromPts)
                *pts = smoothFromPts;
        }
        else if (ret == 0 && trickResumePts != INVALID_PTS_VALUE)
        {
            *pts = trickResumePts;
        }
#endif
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(20, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackGetFrameCount(Context_t  *context, int64_t *frameCount) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");

    *frameCount = 0;

    if (context->playback->isPlaying) 
    {
        ret = context->output->Command(context, OUTPUT_GET_FRAME_COUNT, frameCount);
    } else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(20, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackLength(Context_t  *context, int64_t *length) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");

    *length = -1;

    if (context->playback->isPlaying) 
    {
        if (context->container && context->container->selectedContainer)
        {
            context->container->selectedContainer->Command(context, CONTAINER_LENGTH, length);
        }
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(20, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackSwitchAudio(Context_t  *context, int32_t *track)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;
    int32_t curtrackid = 0;
    int32_t nextrackid = 0;

    playback_printf(10, "\n");

    if (context && context->playback && context->playback->isPlaying)
    {
        uint8_t wasSeeking;
        uint8_t wasSwitching;

        /* no track, an index that is not in the list: -1 would deselect the
         * audio of the manager */
        if (!track || *track < 0)
        {
            playback_err("switch audio: no such track\n");
            return cERR_PLAYBACK_ERROR;
        }

        /* The track that plays already (ServiceApp restores its cached track
         * right after the start): nothing to do. Without this the demuxer was
         * held (isSeeking) during the selection, which came while the DD+
         * passthrough start of the Vu+ Ultimo 4K / Duo 4K SE was being
         * restarted and left it silent. */
        if (track && context->manager && context->manager->audio &&
            context->manager->audio->Command(context, MANAGER_GET, &curtrackid) == 0 &&
            curtrackid == *track)
        {
            playback_printf(10, "track %d plays already\n", *track);
            if (context->playback->isDash)
                container_ffmpeg_audio_preference(*track);
            return cERR_PLAYBACK_NO_ERROR;
        }

#ifdef HAVE_KEYFRAME_TRICK
        /* the switch stops the audio decoder: not in a smooth fast forward */
        if (smoothForward)
            PlaybackContinue(context);
#endif

        wasSeeking = context->playback->isSeeking;
        wasSwitching = context->playback->isAudioSwitching;
        context->playback->isSeeking = 1;
        PlaybackChanged();
        if (context->manager && context->manager->audio) 
        {
            ret = context->manager->audio->Command(context, MANAGER_GET, &curtrackid);
            if (ret == 0)
                ret = context->manager->audio->Command(context, MANAGER_SET, track);
            if (ret == 0)
                ret = context->manager->audio->Command(context, MANAGER_GET, &nextrackid);
        }
        else
        {
            playback_err("switch audio not possible\n");
            ret = cERR_PLAYBACK_ERROR;
        }

        if(ret == 0 && nextrackid != curtrackid)
        {
            /* a seek of the container for the switch changes it */
            void *stamp = __atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST);
            if (context->container && context->container->selectedContainer)
            {
                ret = context->container->selectedContainer->Command(context, CONTAINER_SWITCH_AUDIO, &nextrackid);
            }
            else
                ret = cERR_PLAYBACK_ERROR;
            if (ret != 0)
            {
                if (context->manager->audio->Command(context, MANAGER_SET, &curtrackid) < 0)
                    playback_err("failed to restore audio selection\n");
                playback_err("failed to prepare audio switch\n");
            }
            else if (context->output && context->output->audio)
            {
                /* DASH without that seek (live): the new representation starts
                 * at the read position, nothing read before it may play on */
                if (context->playback->isDash &&
                    __atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST) == stamp)
                {
                    PlaybackStampNew(context);
                    ret = context->output->Command(context, OUTPUT_CLEAR, NULL);
                    if (ret < 0)
                        playback_err("failed to reset DASH A/V buffers\n");
                }
                if (ret == 0)
                    ret = context->output->audio->Command(context, OUTPUT_SWITCH, (void*)"audio");
                if (ret < 0)
                    playback_err("failed to switch audio output\n");
            }
        }
        context->playback->isSeeking = wasSeeking;
        context->playback->isAudioSwitching = wasSwitching;
    } 
    else
    {
        playback_err("switch audio not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackSwitchSubtitle(Context_t  *context, int32_t *track) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;
    int32_t curtrackid = -1;
    int32_t nextrackid = -1;

    playback_printf(10, "Track: %d\n", *track);

    if (context && context->playback && context->playback->isPlaying )
    {
        if (context->manager && context->manager->subtitle) 
        {
            context->manager->subtitle->Command(context, MANAGER_GET, &curtrackid);
            context->manager->subtitle->Command(context, MANAGER_SET, track);
            context->manager->subtitle->Command(context, MANAGER_GET, &nextrackid);
          
            if (curtrackid != nextrackid)
            {
                if (context->output && context->output->subtitle)
                {
                    context->output->subtitle->Command(context, OUTPUT_SWITCH, (void*)"subtitle");
                }

                if (context->container && context->container->selectedContainer)
                {
                    context->container->selectedContainer->Command(context, CONTAINER_SWITCH_SUBTITLE, &nextrackid);
                }
            }
        } 
        else
        {
            ret = cERR_PLAYBACK_ERROR;
            playback_err("no subtitle\n");
        }
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackInfo(Context_t  *context, char **infoString) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    /* konfetti comment: 
     * removed if clause here (playback running) because its 
     * not necessary for all container. e.g. in case of ffmpeg 
     * container playback must not play to get the info.
     */
    if (context->container && context->container->selectedContainer)
    {
        context->container->selectedContainer->Command(context, CONTAINER_INFO, infoString);
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t Command(void* _context, PlaybackCmd_t command, void *argument) 
{
    Context_t* context = (Context_t*) _context; /* to satisfy compiler */
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "Command %d\n", command);


    switch(command) 
    {
        case PLAYBACK_OPEN: 
        {
            ret = PlaybackOpen(context, (PlayFiles_t*)argument);
            break;
        }
        case PLAYBACK_CLOSE: 
        {
            ret = PlaybackClose(context);
            break;
        }
        case PLAYBACK_PLAY: 
        {
            ret = PlaybackPlay(context);
            break;
        }
        case PLAYBACK_STOP: 
        {
            ret = PlaybackStop(context);
            break;
        }
        case PLAYBACK_PAUSE: 
        {
            ret = PlaybackPause(context);
            break;
        }
        case PLAYBACK_CONTINUE: 
        {
            ret = PlaybackContinue(context);
            break;
        }
        case PLAYBACK_TERM: 
        {
            ret = PlaybackTerminate(context);
            break;
        }
        case PLAYBACK_SEEK: 
        {
            ret = PlaybackSeek(context, (int64_t*)argument, 0);
            break;
        }
        case PLAYBACK_SEEK_ABS: 
        {
            ret = PlaybackSeek(context, (int64_t*)argument, -1);
            break;
        }
        case PLAYBACK_SEEK_ABS_MS:
        {
            ret = PlaybackSeekCmd(context, (int64_t*)argument, CONTAINER_SEEK_ABS_MS);
            break;
        }
        case PLAYBACK_SEEK_ABS_MS_AFTER:
        {
            ret = PlaybackSeekCmd(context, (int64_t*)argument, CONTAINER_SEEK_ABS_MS_AFTER);
            break;
        }
#ifdef HAVE_KEYFRAME_TRICK
        case PLAYBACK_SMOOTH_CHECK:
        {
            *((bool*)argument) = PlaybackSmoothCheck(context);
            break;
        }
#endif
        case PLAYBACK_PTS: 
        {
            ret = PlaybackPts(context, (int64_t*)argument);
            break;
        }
        case PLAYBACK_LENGTH: 
        {
            ret = PlaybackLength(context, (int64_t*)argument);
            break;
        }
        case PLAYBACK_SWITCH_AUDIO: 
        {
            ret = PlaybackSwitchAudio(context, (int*)argument);
            break;
        }
        case PLAYBACK_SWITCH_SUBTITLE: 
        {
            ret = PlaybackSwitchSubtitle(context, (int*)argument);
            break;
        }
        case PLAYBACK_INFO: 
        {
            ret = PlaybackInfo(context, (char**)argument);
            break;
        }
#ifdef HAVE_KEYFRAME_TRICK
        case PLAYBACK_FASTFORWARD:
        {
            ret = PlaybackTrick(context, *(int32_t *)argument);
            break;
        }
        case PLAYBACK_FASTBACKWARD:
        {
            ret = PlaybackTrick(context, -*(int32_t *)argument);
            break;
        }
#endif
        case PLAYBACK_GET_FRAME_COUNT: 
        { 
            ret = PlaybackGetFrameCount(context, (uint64_t*)argument);
            break;
        }
        default:
            playback_err("PlaybackCmd %d not supported!\n", command);
            ret = cERR_PLAYBACK_ERROR;
            break;
    }

    playback_printf(20, "exiting with value %d\n", ret);

    return ret;
}

/*
 * This is very unreadable and must be changed
 */
PlaybackHandler_t PlaybackHandler = {
    "Playback", //name
    -1,         //fd
    0,          //isFile
    0,          //isHttp
    0,          //isPlaying
    0,          //isPaused
    0,          //isForwarding
    0,          //isSeeking
    0,          //isAudioSwitching
    0,          //isDash
    0,          //isCreationPhase
    0,          //BackWard
    0,          //SlowMotion
    0,          //Speed
    0,          //AVSync
    0,          //isVideo
    0,          //isAudio
    0,          //isSubtitle
    0,          //abortRequested
    &Command,   //Command
    NULL,       //uri: an open frees the one before
    0,          //size
    0,          //noprobe
    0,          //isLoopMode
    0,          //isTSLiveMode
	10000,      //httpTimeout
    NULL,       //stamp
};
