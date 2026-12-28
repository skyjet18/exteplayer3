#include <assert.h>
#include "../output/linuxdvb_buffering.c"

static int8_t die_now;

int8_t PlaybackDieNow(int8_t value)
{
    (void)value;
    return die_now;
}

bool PlaybackDieNowRegisterCallback(PlaybackDieNowCallback callback)
{
    (void)callback;
    return true;
}

static void drain_queue(void)
{
    PlaybackHandler_t playback = {.isPlaying = 1};
    Context_t context = {.playback = &playback};
    struct iovec vector = {"old", 3};
    int out[2];
    char bytes[3];
    assert(!pipe(out));
    assert(!LinuxDvbBuffOpen(&context, "video", out[1], NULL));
    assert(BufferingWriteV(out[1], &vector, 1) == 3);
    assert(!LinuxDvbBuffDrain(&context, "video"));
    assert(read(out[0], bytes, sizeof(bytes)) == 3 && !memcmp(bytes, "old", 3));
    playback.isSeeking = 1;
    assert(LinuxDvbBuffDrain(&context, "video") < 0);
    playback.isSeeking = 0;
    assert(!LinuxDvbBuffDrain(&context, "video"));
    assert(!LinuxDvbBuffClose(&context));
    close(out[0]);
    close(out[1]);
}

static BufferingNode_t *node(OutputType_t type)
{
    BufferingNode_t *result = calloc(1, sizeof(*result) + 4);
    assert(result);
    result->dataSize = 4;
    result->dataType = type;
    return result;
}

int main(void)
{
    PlaybackHandler_t playback = {.isDash = 1, .isAudioSwitching = 1};
    Context_t context = {.playback = &playback};
    BufferingNode_t *first = node(OUTPUT_VIDEO), *last = node(OUTPUT_VIDEO);
    BufferingNode_t *audio = node(OUTPUT_AUDIO);
    int output_pipe[2];
    char data;

    assert(!pthread_mutex_init(&bufferingMtx, NULL));
    assert(!pthread_cond_init(&bufferingDataConsumedCond, NULL));
    assert(!pthread_cond_init(&bufferingWriteFinishedCond, NULL));
    assert(!pipe(g_pfd) && !pipe(output_pipe));
    assert(fcntl(g_pfd[0], F_SETFL, O_NONBLOCK) >= 0);
    bufferingQueueHead = node(OUTPUT_AUDIO);
    bufferingQueueHead->next = first;
    first->next = audio;
    audio->next = last;
    last->next = node(OUTPUT_AUDIO);
    bufferingQueueTail = last->next;
    bufferingDataSize = 5 * (sizeof(BufferingNode_t) + 4);
    assert(!LinuxDvbBuffFlushAudio(&context));
    assert(bufferingQueueHead == first && first->next == last && !last->next);
    assert(bufferingQueueTail == last);
    assert(bufferingDataSize == 2 * (sizeof(BufferingNode_t) + 4));
    assert(!LinuxDvbBuffFlushAudio(&context)); /* Idempotent, no video loss. */
    FlushPipe(g_pfd[0]);
    assert(!WriteWithRetry(&context, g_pfd[0], output_pipe[1], NULL, "v", 1, 1));
    assert(read(output_pipe[0], &data, 1) == 1 && data == 'v');
    assert(!WriteWithRetry(&context, g_pfd[0], output_pipe[1], NULL, "a", 1, 0));
    assert(fcntl(output_pipe[0], F_SETFL, O_NONBLOCK) >= 0);
    assert(read(output_pipe[0], &data, 1) == -1 && errno == EAGAIN);
    free(first);
    free(last);
    bufferingQueueHead = bufferingQueueTail = NULL;
    bufferingDataSize = 0;
    assert(!LinuxDvbBuffFlushAudio(&context));
    playback.isPaused = 1;
    bufferingQueueHead = node(OUTPUT_AUDIO);
    bufferingQueueTail = bufferingQueueHead->next = node(OUTPUT_VIDEO);
    bufferingDataSize = 2 * (sizeof(BufferingNode_t) + 4);
    assert(!LinuxDvbBuffDrain(&context, "video"));
    assert(bufferingQueueHead && bufferingQueueHead->dataType == OUTPUT_AUDIO &&
           !bufferingQueueHead->next && bufferingQueueTail == bufferingQueueHead);
    assert(bufferingDataSize == sizeof(BufferingNode_t) + 4);
    free(bufferingQueueHead);
    bufferingQueueHead = bufferingQueueTail = NULL;
    bufferingDataSize = 0;
    playback.isPaused = 0;
    /* -b, the audio device could not be opened: the audio writes come with
     * fd -1, the value kept for a device the buffering was not given.
     * Nothing is queued for it. */
    videofd = output_pipe[1];
    audiofd = -1;
    {
        struct iovec vector = {&data, 1};
        assert(BufferingWriteV(-1, &vector, 1) < 0);
        assert(!bufferingQueueHead && !bufferingDataSize);
        assert(BufferingWriteV(videofd, &vector, 1) == 1);
        assert(bufferingQueueHead && bufferingQueueHead->dataType == OUTPUT_VIDEO);
        free(bufferingQueueHead);
        bufferingQueueHead = bufferingQueueTail = NULL;
        bufferingDataSize = 0;
        /* the stop has closed the buffering (LinuxDvbBuffClose() forgets
         * the devices) while the play thread still writes: dropped without
         * an error once the playback is terminated, an error before */
        videofd = -1;
        assert(BufferingWriteV(output_pipe[1], &vector, 1) < 0);
        die_now = 1;
        assert(BufferingWriteV(output_pipe[1], &vector, 1) == 1);
        assert(!bufferingQueueHead && !bufferingDataSize);
        die_now = 0;
    }
    close(output_pipe[0]);
    close(output_pipe[1]);
    close(g_pfd[0]);
    close(g_pfd[1]);
    pthread_mutex_destroy(&bufferingMtx);
    pthread_cond_destroy(&bufferingDataConsumedCond);
    pthread_cond_destroy(&bufferingWriteFinishedCond);
    drain_queue();
    return 0;
}
