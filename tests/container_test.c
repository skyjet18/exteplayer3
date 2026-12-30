#include <assert.h>
#include <libavutil/time.h>

static int dash_fake_clock;
static int64_t dash_fake_now;
static int64_t dash_test_time(void)
{
    return dash_fake_clock ? dash_fake_now : av_gettime_relative();
}
#define av_gettime_relative dash_test_time
#include "../container/container_ffmpeg.c"
#undef av_gettime_relative

extern ManagerHandler_t ManagerHandler;

static char notification[4096];
static int notifications;
void E2iSendMsg(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(notification, sizeof(notification), format, args);
    va_end(args);
    notifications++;
}

/* misc.c is not linked: the box type is the one of the case. */
static stb_type_t stb_type = STB_OTHER;
stb_type_t GetSTBType(void) { return stb_type; }
const char *GetGraphicSubPath(void) { return NULL; }

/* Neither is external/ffmpeg/src/mpeg4audio.c; Codec2Encoding() asks it for
 * AAC only: the configuration of the case, when there is one. */
static MPEG4AudioConfig aac_config;
static int aac_config_set;
int avpriv_mpeg4audio_get_config(MPEG4AudioConfig *c, const uint8_t *buf,
                                 int bit_size, int sync_extension)
{
    (void)buf;
    (void)bit_size;
    (void)sync_extension;
    if (!aac_config_set)
        abort();
    *c = aac_config;
    return 16;
}

uint8_t get_chan_config(int channels)
{
    (void)channels;
    abort();
}

const int avpriv_mpeg4audio_sample_rates[16] = {
    96000, 88200, 64000, 48000, 44100, 32000,
    24000, 22050, 16000, 12000, 11025, 8000, 7350
};
int8_t PlaybackDieNow(int8_t val) { (void)val; return 0; }
uint32_t PlaybackChangeSerial(void) { return 0; }
void PlaybackWaitChange(uint32_t serial, int32_t timeout) { (void)serial; (void)timeout; }

int avpriv_copy_pce_data(PutBitContext *pb, GetBitContext *gb)
{
    (void)pb;
    (void)gb;
    abort();
}

static Track_t seek_track;
static Track_t live_tracks[2];

static int live_audio_manager(void *opaque, ManagerCmd_t command, void *argument)
{
    if (command == MANAGER_REF_LIST)
        *(Track_t **)argument = live_tracks;
    else {
        assert(command == MANAGER_REF_LIST_SIZE);
        *(int32_t *)argument = 2;
    }
    return 0;
}

static int seek_manager(void *opaque, ManagerCmd_t command, void *argument)
{
    assert(command == MANAGER_GET_TRACK);
    *(Track_t **)argument = &seek_track;
    return 0;
}

static int seek_playback(void *opaque, PlaybackCmd_t command, void *argument)
{
    if (command == PLAYBACK_LENGTH)
        *(int64_t *)argument = 100;
    else {
        assert(command == PLAYBACK_PTS);
        *(int64_t *)argument = 2013750;
    }
    return 0;
}

/* PLAYBACK_SEEK of an audio switch: relative 0, from the playback position */
static int switch_seeks, switch_seek_error;

static int switch_playback(void *opaque, PlaybackCmd_t command, void *argument)
{
    assert(command == PLAYBACK_SEEK && *(int64_t *)argument == 0);
    switch_seeks++;
    return switch_seek_error;
}

static Track_t *subtitle_selected;
static int subtitle_seeks;

static int subtitle_manager(void *opaque, ManagerCmd_t command, void *argument)
{
    assert(command == MANAGER_GET_TRACK);
    *(Track_t **)argument = subtitle_selected;
    return 0;
}

static int subtitle_playback(void *opaque, PlaybackCmd_t command, void *argument)
{
    assert(command == PLAYBACK_SEEK && *(int64_t *)argument == 0);
    subtitle_seeks++;
    return 0;
}

/* The audio PTS dejitter with DTS core frames of 512 samples (NBLKS 15) at a
 * core rate of 48 kHz (SFREQ 13), 10.667 ms or 960 ticks apart, stamped with
 * up to 5 ms of jitter. The stream has the rate of the decoder output: 96 kHz
 * for DTS 96/24 and DTS-HD over that core, 192 kHz for DTS-HD MA 192 kHz.
 * The PTS that go out are the frame positions; with the stream rate they
 * advanced by 480 (or 240) ticks a frame and jumped back to the stream PTS
 * every 200 ms. */
static void dts_dejitter_case(int little_endian, int stream_rate, uint8_t sfreq, int smoothed)
{
    AacPtsDejitter_t dejitter;
    AVStream stream = {0};
    uint8_t frame[32] = {0x7F, 0xFE, 0x80, 0x01, 0xFC, 0x3C, 0x00, 0x00};
    AVPacket packet = {0};
    int i;

    frame[8] = (uint8_t)(sfreq << 2);
    if (little_endian) {
        for (i = 0; i < (int)sizeof(frame); i += 2) {
            uint8_t byte = frame[i];
            frame[i] = frame[i + 1];
            frame[i + 1] = byte;
        }
    }
    stream.codecpar = avcodec_parameters_alloc();
    assert(stream.codecpar);
    stream.codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream.codecpar->codec_id = AV_CODEC_ID_DTS;
    stream.codecpar->sample_rate = stream_rate;
    packet.data = frame;
    packet.size = sizeof(frame);
    aac_pts_dejitter_ms = 200;
    aac_pts_dejitter_reset(&dejitter);
    for (i = 0; i < 300; i++) {
        int64_t position = 900000 + (int64_t)i * 960;
        int64_t stamped = position + (i % 2) * 450;
        int64_t pts = aac_pts_dejitter(&dejitter, &packet, &stream, 1, 0, stamped);
        assert(pts == (smoothed ? position : stamped));
    }
    avcodec_parameters_free(&stream.codecpar);
}

/* AAC whose timestamps go on by offset from the hundredth frame on, with 5 ms
 * of jitter: taken back within seconds, up to 100 ms in steps below 1 ms, a
 * larger offset at once after a second. */
static void aac_offset_case(int64_t offset)
{
    AacPtsDejitter_t dejitter;
    AVStream stream = {0};
    uint8_t frame[8] = {0xFF, 0xF1, 0x4C, 0x80, 0, 0, 0xFC}; /* ADTS, 48 kHz, 1024 samples */
    AVPacket packet = {.data = frame, .size = sizeof(frame)};
    int64_t last = 0, steps = 0;
    int i;

    stream.codecpar = avcodec_parameters_alloc();
    assert(stream.codecpar);
    stream.codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream.codecpar->codec_id = AV_CODEC_ID_AAC;
    aac_pts_dejitter_ms = 200;
    aac_pts_dejitter_reset(&dejitter);
    for (i = 0; i < 600; i++) {
        int64_t position = 900000 + (int64_t)i * 1920 + (i < 100 ? 0 : offset);
        int64_t pts = aac_pts_dejitter(&dejitter, &packet, &stream, 1, 0, position + (i % 2) * 450);
        if (i < 100)
            assert(pts == position);
        if (i && pts - last != 1920) {
            steps++;
            assert(FFABS(pts - last - 1920) <= (FFABS(offset) > 9000 ? FFABS(offset) : 90));
        }
        if (i >= 100 + 47 + 200)
            assert(FFABS(pts - position) <= 450);
        last = pts;
    }
    if (FFABS(offset) < 450)
        assert(!steps);
    else
        assert(FFABS(offset) > 9000 ? steps == 1 : steps > 1);
    avcodec_parameters_free(&stream.codecpar);
}

/* Where a selected track goes on when a part of the stream has other PIDs. */
static void follow_stream_case(void)
{
    AVFormatContext *av = avformat_alloc_context();
    AVInputFormat hls = {.name = "hls"}, ts = {.name = "mpegts"}, mkv = {.name = "matroska"};
    AVStream *st[6];
    Track_t video = {.Id = 0}, audio = {.Id = 1};
    AVProgram *program;
    int i;

    /* 0 video and 1 audio of the programme, 2 and 3 of the advert, 4 audio of
     * another codec, 5 audio of another playlist */
    for (i = 0; i < 6; i++) {
        st[i] = avformat_new_stream(av, NULL);
        st[i]->id = i == 5;
        st[i]->codecpar->codec_type = i == 0 || i == 2 ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
        st[i]->codecpar->codec_id = i == 0 || i == 2 ? AV_CODEC_ID_H264 : i == 4 ? AV_CODEC_ID_AC3 : AV_CODEC_ID_AAC;
    }
    avContextTab[0] = av;
    av->iformat = &hls;
    startStreams = 2;
    memset(trackFollow, 0, sizeof(trackFollow));
    video.stream = st[0];
    audio.stream = st[1];
    assert(stream_is_replacement(av, st[2]) && stream_is_replacement(av, st[3]));
    assert(!stream_is_replacement(av, st[0]) && !stream_is_replacement(av, st[4]) && !stream_is_replacement(av, st[5]));
    track_follow_stream(&audio, st[4], 1, 1);
    track_follow_stream(&audio, st[5], 1, 1);
    track_follow_stream(&audio, st[2], 1, 1);
    assert(audio.stream == st[1]);
    track_follow_stream(NULL, st[3], 1, 1);
    /* the advert, then the programme again, twice */
    for (i = 0; i < 2 * 200; i++) {
        AVStream *now = st[i / 100 % 2 ? 3 : 1];
        track_follow_stream(&audio, now, 1, 1);
        track_follow_stream(&video, st[i / 100 % 2 ? 2 : 0], 0, 1);
        assert(audio.stream == now && video.stream == st[i / 100 % 2 ? 2 : 0]);
    }
    /* A last frame of the advert, given out late: video waits for a keyframe,
     * audio is back at once, and the next advert is followed all the same. */
    track_follow_stream(&video, st[0], 0, 1);
    track_follow_stream(&audio, st[1], 1, 1);
    for (i = 0; i < 10; i++) {
        track_follow_stream(&video, st[0], 0, 0);
        track_follow_stream(&audio, st[1], 1, 1);
    }
    track_follow_stream(&video, st[2], 0, 0);
    track_follow_stream(&audio, st[3], 1, 1);
    assert(video.stream == st[0]);
    for (i = 0; i < 100; i++) {
        track_follow_stream(&video, st[0], 0, 0);
        track_follow_stream(&audio, st[1], 1, 1);
        assert(video.stream == st[0] && audio.stream == st[1]);
    }
    track_follow_stream(&video, st[2], 0, 1);
    track_follow_stream(&audio, st[3], 1, 1);
    assert(video.stream == st[2] && audio.stream == st[3]);
    /* a stream without keyframe flags is followed after a second */
    for (i = 0; i < TRACK_FOLLOW_BESIDE; i++) {
        assert(video.stream == st[2]);
        track_follow_stream(&video, st[0], 0, 0);
    }
    assert(video.stream == st[0]);
    /* a second audio track beside the first one */
    audio.stream = st[1];
    memset(trackFollow, 0, sizeof(trackFollow));
    for (i = 0; i < 100; i++) {
        track_follow_stream(&audio, st[1], 1, 1);
        if (i > 0)
            assert(audio.stream == st[1]);
        if (i < 50 && st[3]->discard != AVDISCARD_ALL)
            track_follow_stream(&audio, st[3], 1, 1);
    }
    assert(audio.stream == st[1] && st[3]->discard == AVDISCARD_ALL && !stream_is_replacement(av, st[3]));
    /* two audio streams of the playlist at the start: which one is not known */
    av_dict_free(&st[3]->metadata);
    startStreams = 5;
    track_follow_stream(&audio, st[3], 1, 1);
    assert(audio.stream == st[1]);
    /* MPEG-TS: by the program */
    av->iformat = &ts;
    program = av_new_program(av, 1);
    av_program_add_stream_index(av, 1, 0);
    av_program_add_stream_index(av, 1, 1);
    av_program_add_stream_index(av, 1, 3);
    track_follow_stream(&audio, st[3], 1, 1);
    assert(audio.stream == st[1]);
    program->nb_stream_indexes = 0;
    av_program_add_stream_index(av, 1, 2);
    av_program_add_stream_index(av, 1, 3);
    av_program_add_stream_index(av, 1, 5);
    track_follow_stream(&audio, st[5], 1, 1);
    assert(audio.stream == st[1]);
    track_follow_stream(&audio, st[3], 1, 1);
    assert(audio.stream == st[3] && !stream_is_replacement(av, st[3]));
    /* no program lists 0 and 1 now: kept open, unlike what one lists */
    assert(stream_waits(av, st[0]) && stream_waits(av, st[1]) && !stream_waits(av, st[2]));
    av->iformat = &hls;
    assert(!stream_waits(av, st[0]));
    av->iformat = &ts;
    /* The advert has a PMT of another PID; back at the first one the demuxer
     * keeps the streams of the advert in the program. */
    av->iformat = &ts;
    memset(trackFollow, 0, sizeof(trackFollow));
    audio.stream = st[1];
    program->nb_stream_indexes = 0;
    program->pmt_pid = 0x1000;
    av_program_add_stream_index(av, 1, 0);
    av_program_add_stream_index(av, 1, 1);
    track_follow_stream(&audio, st[1], 1, 1);
    program->pmt_pid = 0x1100;
    program->nb_stream_indexes = 0;
    av_program_add_stream_index(av, 1, 2);
    av_program_add_stream_index(av, 1, 3);
    for (i = 0; i < 100; i++)
        track_follow_stream(&audio, st[3], 1, 1);
    assert(audio.stream == st[3]);
    track_follow_stream(&audio, st[1], 1, 1);
    assert(audio.stream == st[3]);
    program->pmt_pid = 0x1000;
    track_follow_stream(&audio, st[1], 1, 1);
    assert(audio.stream == st[1] && program->stream_index[1] == 1);
    track_follow_stream(&audio, st[3], 1, 1);
    assert(audio.stream == st[1]);
    audio.stream = st[3];
    /* no other container */
    av->iformat = &mkv;
    track_follow_stream(&audio, st[1], 1, 1);
    assert(audio.stream == st[3]);
    startStreams = 0;
    memset(trackFollow, 0, sizeof(trackFollow));
    avContextTab[0] = NULL;
    av->iformat = NULL;
    avformat_free_context(av);
}

static void description_case(void)
{
    AVStream stream = {0};
    static const struct { const char *name; int description; } names[] = {
        {"English", 0}, {"English Audio Description", 1}, {"Audiodeskription", 1},
        {"audiodescription", 1}, {"Audiodescripci\xc3\xb3n", 1}, {"Director's commentary", 0},
    };
    unsigned int i;

    assert(!is_description_track(&stream));
    stream.disposition = AV_DISPOSITION_VISUAL_IMPAIRED | AV_DISPOSITION_DEFAULT;
    assert(is_description_track(&stream));
    stream.disposition = AV_DISPOSITION_DEFAULT;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        av_dict_set(&stream.metadata, "comment", names[i].name, 0);
        assert(is_description_track(&stream) == names[i].description);
    }
    av_dict_free(&stream.metadata);
}

/* E-AC-3 syncframe header of 16 bytes (frmsiz 7), 48 kHz, 6 blocks, bsid 16:
 * independent (strmtyp 0) or dependent (strmtyp 1) of substream 0. */
static void eac3_header(uint8_t *f, unsigned int strmtyp, unsigned int acmod, unsigned int lfeon)
{
    memset(f, 0, 16);
    f[0] = 0x0b;
    f[1] = 0x77;
    f[2] = (uint8_t)(strmtyp << 6);           /* substreamid 0, frmsiz high bits 0 */
    f[3] = 7;                                 /* frmsiz: 16 bytes */
    f[4] = (uint8_t)(0x30 | (acmod << 1) | lfeon); /* fscod 0, numblkscod 3 */
    f[5] = 0x80;                              /* bsid 16, dialnorm 0 */
}

/* The channel count of passthrough audio from the frame headers: AC-3,
 * E-AC-3 (7.1 with a dependent substream), ADTS AAC, and the three packets
 * in a row before a new count is taken. */
static void header_channels_case(void)
{
    uint8_t ac3_51[128] = {0x0b, 0x77, 0, 0, 0x00, 0x40, 0xE1}; /* 48 kHz 32 kbit/s, bsid 8, acmod 7, lfe */
    uint8_t ac3_20[128] = {0x0b, 0x77, 0, 0, 0x00, 0x40, 0x40}; /* acmod 2, dsurmod 0, no lfe */
    uint8_t eac3_51[16], eac3_71[32], core_71[144];
    uint8_t adts[8] = {0xFF, 0xF1, 0x50, 0x80, 0, 0, 0};
    AVStream stream = {0};
    AudioStreamInfo_t info;
    const char *description;
    int channels, i;

    assert(ac3_packet_channels(ac3_51, sizeof(ac3_51)) == 6);
    assert(ac3_packet_channels(ac3_20, sizeof(ac3_20)) == 2);
    eac3_header(eac3_51, 0, 7, 1);
    assert(ac3_packet_channels(eac3_51, sizeof(eac3_51)) == 6);
    eac3_header(eac3_51, 0, 2, 0);
    assert(ac3_packet_channels(eac3_51, sizeof(eac3_51)) == 2);
    /* 5.1 plus a dependent frame with chanmape and the chanmap Lrs/Rrs
     * (location 6): dialnorm 31, compre 0, chanmape 1, chanmap 0x0200 */
    eac3_header(eac3_71, 0, 7, 1);
    eac3_header(eac3_71 + 16, 1, 2, 0);
    eac3_71[16 + 5] = 0x87;
    eac3_71[16 + 6] = 0xD0;
    eac3_71[16 + 7] = 0x20;
    assert(ac3_packet_channels(eac3_71, sizeof(eac3_71)) == 8);
    /* the dependent frame alone gives no count */
    assert(ac3_packet_channels(eac3_71 + 16, 16) == 0);
    /* an AC-3 5.1 core in front of the same dependent frame */
    memcpy(core_71, ac3_51, sizeof(ac3_51));
    memcpy(core_71 + 128, eac3_71 + 16, 16);
    assert(ac3_packet_channels(core_71, sizeof(core_71)) == 8);
    /* a dependent frame without a chanmap adds nothing */
    eac3_71[16 + 6] = 0xC0;
    assert(ac3_packet_channels(eac3_71, sizeof(eac3_71)) == 6);
    assert(ac3_packet_channels(eac3_71, 7) == 0);
    assert(ac3_packet_channels(adts, sizeof(adts)) == 0);

    assert(adts_packet_channels(adts, sizeof(adts)) == 2);
    assert(adts_packet_rate(adts, sizeof(adts)) == 44100);  /* sampling_frequency_index 4 */
    adts[2] = 0x4C;                             /* index 3, channel_configuration 2 */
    assert(adts_packet_rate(adts, sizeof(adts)) == 48000);
    adts[2] = 0x7C;                             /* index 15: none */
    assert(adts_packet_rate(adts, sizeof(adts)) == 0);
    assert(adts_packet_rate(adts, 6) == 0);
    assert(adts_packet_rate(ac3_51, sizeof(ac3_51)) == 0);
    adts[2] = 0x51;                             /* channel_configuration 6 */
    assert(adts_packet_channels(adts, sizeof(adts)) == 6);
    adts[3] = 0xC0;                             /* 7: 8 channels */
    assert(adts_packet_channels(adts, sizeof(adts)) == 8);
    adts[2] = 0x50;
    adts[3] = 0x00;                             /* 0: a program config element */
    assert(adts_packet_channels(adts, sizeof(adts)) == 0);
    assert(adts_packet_channels(ac3_51, sizeof(ac3_51)) == 0);

    stream.codecpar = avcodec_parameters_alloc();
    assert(stream.codecpar);
    stream.codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream.codecpar->codec_id = AV_CODEC_ID_EAC3;
    audio_live_packet(7, &stream, eac3_71, sizeof(eac3_71));
    eac3_71[16 + 6] = 0xD0;
    for (i = 0; i < 3; i++) {
        channels = -1;
        assert(container_ffmpeg_audio_live_info(7, &channels, &description, &info));
        assert(channels == 0);
        audio_live_header_channels(7, &stream, eac3_71, sizeof(eac3_71));
    }
    assert(container_ffmpeg_audio_live_info(7, &channels, &description, &info) && channels == 8);
    /* 2.0 in between: taken only after three packets in a row */
    eac3_header(eac3_51, 0, 2, 0);
    audio_live_header_channels(7, &stream, eac3_51, sizeof(eac3_51));
    audio_live_header_channels(7, &stream, eac3_51, sizeof(eac3_51));
    audio_live_header_channels(7, &stream, eac3_71, sizeof(eac3_71));
    audio_live_header_channels(7, &stream, eac3_51, sizeof(eac3_51));
    audio_live_header_channels(7, &stream, eac3_51, sizeof(eac3_51));
    assert(container_ffmpeg_audio_live_info(7, &channels, &description, &info) && channels == 8);
    audio_live_header_channels(7, &stream, eac3_51, sizeof(eac3_51));
    assert(container_ffmpeg_audio_live_info(7, &channels, &description, &info) && channels == 2);
    /* a packet without a header changes nothing */
    audio_live_header_channels(7, &stream, adts, sizeof(adts));
    assert(container_ffmpeg_audio_live_info(7, &channels, &description, &info) && channels == 2);
    /* another track: the count starts again */
    stream.codecpar->codec_id = AV_CODEC_ID_AAC;
    adts[2] = 0x51;
    adts[3] = 0x80;
    audio_live_packet(8, &stream, adts, sizeof(adts));
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 0);
    for (i = 0; i < 3; i++)
        audio_live_header_channels(8, &stream, adts, sizeof(adts));
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 6);
    assert(!container_ffmpeg_audio_live_info(7, &channels, &description, &info));
    /* read ahead of the playback: a change waits for its PTS */
    container_ffmpeg_audio_live_position(10 * 90000);
    adts[2] = 0x50;
    adts[3] = 0x80;                             /* channel_configuration 2 */
    audio_live_read_pts = 40 * 90000;
    for (i = 0; i < 3; i++)
        audio_live_header_channels(8, &stream, adts, sizeof(adts));
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 6);
    adts[2] = 0x51;                             /* 6 again at 80 s */
    audio_live_read_pts = 80 * 90000;
    for (i = 0; i < 3; i++)
        audio_live_header_channels(8, &stream, adts, sizeof(adts));
    container_ffmpeg_audio_live_position(39 * 90000);
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 6);
    container_ffmpeg_audio_live_position(40 * 90000);
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 2);
    container_ffmpeg_audio_live_position(80 * 90000);
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 6);
    /* a seek gives what waits at once */
    adts[2] = 0x50;
    audio_live_read_pts = 100 * 90000;
    for (i = 0; i < 3; i++)
        audio_live_header_channels(8, &stream, adts, sizeof(adts));
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 6);
    audio_live_seek();
    assert(container_ffmpeg_audio_live_info(8, &channels, &description, &info) && channels == 2);
    container_ffmpeg_audio_live_position(-1);
    audio_live_read_pts = INVALID_PTS_VALUE;
    avcodec_parameters_free(&stream.codecpar);

    /* DTS:X as eServiceMP3 names it */
#ifdef AV_PROFILE_DTS_HD_MA_X
    assert(!strcmp(Codec2AudioDescription(AV_CODEC_ID_DTS, AV_PROFILE_DTS_HD_MA_X), "DTS-HD MA + DTS:X"));
#endif
#ifdef AV_PROFILE_DTS_HD_MA_X_IMAX
    assert(!strcmp(Codec2AudioDescription(AV_CODEC_ID_DTS, AV_PROFILE_DTS_HD_MA_X_IMAX), "DTS-HD MA + DTS:X IMAX"));
#endif
    assert(!strcmp(Codec2AudioDescription(AV_CODEC_ID_DTS, AV_PROFILE_DTS_HD_MA), "DTS-HD MA"));
}

#if HAVE_CH_LAYOUT && defined(AV_CHANNEL_LAYOUT_7POINT1POINT4_BACK)
/* One 7.1.4 frame (the layout of the AC-4 decoder) through swresample the
 * way the PCM path sets it up: front left at value fl, or every channel at
 * value all. Gives the front left of the S16 output and its lowest sample
 * (a wrapped sum would turn negative). */
static void pcm_714_downmix(int out_ch, double maxval, float fl, float all, int *out_fl, int *lowest)
{
    enum { N = 256 };
    AVChannelLayout in = AV_CHANNEL_LAYOUT_7POINT1POINT4_BACK, out;
    static float planes[12][N];
    static int16_t dst[N * 8];
    const uint8_t *src[12];
    uint8_t *d[1] = {(uint8_t *)dst};
    SwrContext *swr = swr_alloc();
    int i, k, n;

    assert(swr);
    av_channel_layout_default(&out, out_ch);
    av_opt_set_chlayout(swr, "in_chlayout", &in, 0);
    av_opt_set_chlayout(swr, "out_chlayout", &out, 0);
    av_opt_set_int(swr, "in_sample_rate", 48000, 0);
    av_opt_set_int(swr, "out_sample_rate", 48000, 0);
    av_opt_set_int(swr, "in_sample_fmt", AV_SAMPLE_FMT_FLTP, 0);
    av_opt_set_int(swr, "out_sample_fmt", AV_SAMPLE_FMT_S16, 0);
    if (maxval > 0)
        av_opt_set_double(swr, "rematrix_maxval", maxval, 0);
    assert(swr_init(swr) == 0);
    for (i = 0; i < 12; i++) {
        for (k = 0; k < N; k++)
            planes[i][k] = i == 0 ? fl + all : all;
        src[i] = (const uint8_t *)planes[i];
    }
    n = swr_convert(swr, d, N, src, N);
    assert(n == N);
    *out_fl = dst[0];
    *lowest = 0;
    for (k = 0; k < n * out_ch; k++)
        if (dst[k] < *lowest)
            *lowest = dst[k];
    swr_free(&swr);
    av_channel_layout_uninit(&out);
}
#endif

/* AC-4: the software decoder on every receiver; more than 8 decoded channels
 * go to the PCM writer as 7.1 at the level of the source. */
static void ac4_pcm_case(void)
{
    int32_t version = 0;
    static const stb_type_t types[] = {STB_VUPLUS, STB_DREAMBOX, STB_HISILICON, STB_OTHER};
    unsigned i;

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 21, 100)
    for (i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        stb_type = types[i];
        assert(!strcmp(Codec2Encoding(AV_CODEC_ID_AC4, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), "A_IPCM"));
    }
    stb_type = STB_OTHER;
#else
    (void)version;
    (void)types;
    (void)i;
#endif
    assert(pcm_out_channels(1) == 1);
    assert(pcm_out_channels(2) == 2);
    assert(pcm_out_channels(6) == 6);
    assert(pcm_out_channels(8) == 8);
    assert(pcm_out_channels(12) == 8);
    assert(pcm_out_channels(24) == 8);
    assert(pcm_rematrix_maxval(2) == 0.0);
    assert(pcm_rematrix_maxval(6) == 0.0);
    assert(pcm_rematrix_maxval(8) == 0.0);
    assert(pcm_rematrix_maxval(12) == 3.0);

#if HAVE_CH_LAYOUT && defined(AV_CHANNEL_LAYOUT_7POINT1POINT4_BACK)
    {
        int fl_default, fl_kept, lowest;
        const int quarter = 8192; /* 0.25 in S16 */

        /* 7.1: the swresample default scales the front left down,
         * 3.0 keeps it */
        pcm_714_downmix(pcm_out_channels(12), 0, 0.25f, 0, &fl_default, &lowest);
        pcm_714_downmix(pcm_out_channels(12), pcm_rematrix_maxval(12), 0.25f, 0, &fl_kept, &lowest);
        assert(fl_default < quarter - 2000);
        assert(fl_kept >= quarter - 2 && fl_kept <= quarter + 2);
        /* stereo (-s): the coefficients of a front output add up to more
         * than 3, so 3.0 still scales, but three times less than the
         * default */
        pcm_714_downmix(2, 0, 0.25f, 0, &fl_default, &lowest);
        pcm_714_downmix(2, pcm_rematrix_maxval(12), 0.25f, 0, &fl_kept, &lowest);
        assert(fl_default < quarter / 2);
        assert(fl_kept >= 3 * fl_default - 3 && fl_kept <= quarter + 2);
        /* all twelve channels at full scale: the sum saturates, it does
         * not wrap around */
        pcm_714_downmix(pcm_out_channels(12), pcm_rematrix_maxval(12), 0, 1.0f, &fl_kept, &lowest);
        assert(fl_kept == 32767 && lowest >= 0);
        pcm_714_downmix(2, pcm_rematrix_maxval(12), 0, 1.0f, &fl_kept, &lowest);
        assert(fl_kept == 32767 && lowest >= 0);
    }
#endif
}

/* The byte counters of "BR": -1 until a track had a packet, empty packets
 * do not count, 32 bit wrap. */
static void bitrate_bytes_case(void)
{
    int64_t v, a;

    container_ffmpeg_get_bitrate_bytes(&v, &a);
    assert(v == -1 && a == -1);
    bitrate_bytes_add(&bitrate_audio_bytes, &bitrate_have_audio, &bitratePlayed[1], 0);
    bitrate_bytes_add(&bitrate_audio_bytes, &bitrate_have_audio, &bitratePlayed[1], -5);
    container_ffmpeg_get_bitrate_bytes(&v, &a);
    assert(v == -1 && a == -1);
    bitrate_bytes_add(&bitrate_audio_bytes, &bitrate_have_audio, &bitratePlayed[1], 1000);
    bitrate_bytes_add(&bitrate_audio_bytes, &bitrate_have_audio, &bitratePlayed[1], 24);
    container_ffmpeg_get_bitrate_bytes(&v, &a);
    assert(v == -1 && a == 1024);
    bitrate_video_bytes = UINT32_MAX - 99;
    bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 100);
    container_ffmpeg_get_bitrate_bytes(&v, &a);
    assert(v == 0 && a == 1024);
    bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 4096);
    container_ffmpeg_get_bitrate_bytes(&v, &a);
    assert(v == 4096 && a == 1024);
    bitrate_video_bytes = bitrate_audio_bytes = 0;
    bitrate_have_video = bitrate_have_audio = 0;
    memset(bitratePlayed, 0, sizeof(bitratePlayed));
}

/* "BR" counts what is played: a file read 10 s ahead gives the bytes up to
 * the playback position; it stands while the position stands, never goes
 * back, and goes on from its value after a seek and a PTS jump back. */
static void bitrate_played_case(void)
{
    int64_t v, a;
    int i;

    memset(bitratePlayed, 0, sizeof(bitratePlayed));
    container_ffmpeg_get_played_bytes(0, &v, &a);
    assert(v == -1 && a == -1);
    for (i = 0; i < 100; i++)
    {
        latestPts = (int64_t)i * 9000;                  /* 100 ms apart */
        bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 1000);
    }
    container_ffmpeg_get_played_bytes(0, &v, &a);
    assert(v == 1000 && a == -1);
    container_ffmpeg_get_played_bytes(45000, &v, &a);   /* 0.5 s */
    assert(v == 6000);
    container_ffmpeg_get_played_bytes(-1, &v, &a);      /* no position: stands */
    assert(v == 6000);
    container_ffmpeg_get_played_bytes(0, &v, &a);       /* never back */
    assert(v == 6000);
    container_ffmpeg_get_played_bytes(99 * 9000, &v, &a);
    assert(v == 100000);

    /* packets within 100 ms add to the last sample */
    latestPts = 99 * 9000 + 4500;
    bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 7);
    assert(bitratePlayed[0].count == 100);
    container_ffmpeg_get_played_bytes(99 * 9000, &v, &a);
    assert(v == 100007);

    /* a seek: the old samples are void, the counter goes on from 100007 */
    bitrate_played_reset();
    latestPts = 2700000;                                /* 30 s */
    bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 500);
    container_ffmpeg_get_played_bytes(99 * 9000, &v, &a);  /* still the old position */
    assert(v == 100007);
    container_ffmpeg_get_played_bytes(2700000, &v, &a);
    assert(v == 100507);

    /* a PTS jump back of more than 1 s: a new start, the counter goes on */
    latestPts = 0;
    bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 200);
    container_ffmpeg_get_played_bytes(0, &v, &a);
    assert(v == 100707);

    /* more samples than kept: the oldest go, the counter still never goes back */
    for (i = 1; i <= BITRATE_SAMPLES + 10; i++)
    {
        latestPts = (int64_t)i * 9000;
        bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], 1);
    }
    assert(bitratePlayed[0].count == BITRATE_SAMPLES);
    container_ffmpeg_get_played_bytes(9000, &v, &a);
    assert(v == 100707);
    container_ffmpeg_get_played_bytes((int64_t)(BITRATE_SAMPLES + 10) * 9000, &v, &a);
    assert(v == 100707 + BITRATE_SAMPLES + 10);

    latestPts = 0;
    bitrate_video_bytes = bitrate_audio_bytes = 0;
    bitrate_have_video = bitrate_have_audio = 0;
    memset(bitratePlayed, 0, sizeof(bitratePlayed));
}

/* MPEG-TS stream_type 0x11 whose codec the short probe lost: set to AAC LATM;
 * other streams and other containers are left alone */
static void latm_codec_case(void)
{
    AVFormatContext *av = avformat_alloc_context();
    AVStream *lost, *other;

    assert(av);
    av->iformat = av_find_input_format("mpegts");
    assert(av->iformat);
    lost = avformat_new_stream(av, NULL);
    other = avformat_new_stream(av, NULL);
    assert(lost && other);
    lost->codecpar->codec_tag = 0x11;
    other->codecpar->codec_tag = 0x06;
    mpegts_latm_codec_fix(av);
    assert(lost->codecpar->codec_id == AV_CODEC_ID_AAC_LATM);
    assert(lost->codecpar->codec_type == AVMEDIA_TYPE_AUDIO);
    assert(other->codecpar->codec_id == AV_CODEC_ID_NONE);

    lost->codecpar->codec_id = AV_CODEC_ID_NONE;
    av->iformat = av_find_input_format("matroska");
    if (av->iformat)
    {
        mpegts_latm_codec_fix(av);
        assert(lost->codecpar->codec_id == AV_CODEC_ID_NONE);
    }
    av->iformat = NULL;
    avformat_free_context(av);
}

/* The two "Will reconnect" lines of libavformat/http.c (open and read; "Will
 * retry" since FFmpeg 9.1 when the connection was kept open) become a reconnect
 * message; other lines and lines below the warning level do not. */
static void reconnect_message_case(void)
{
    int before = notifications;

    ffmpeg_log_note(AV_LOG_WARNING, "[http @ 0x55aa] Will reconnect at 0 in 1 second(s).\n");
    assert(notifications == before + 1);
    assert(!strcmp(notification, "{\"reconnect\":{\"at\":0,\"delay\":1}}\n"));

    ffmpeg_log_note(AV_LOG_WARNING,
                    "[http @ 0x55aa] Will reconnect at 5368709120 in 0 second(s), error=End of file.\n");
    assert(notifications == before + 2);
    assert(!strcmp(notification, "{\"reconnect\":{\"at\":5368709120,\"delay\":0}}\n"));

    ffmpeg_log_note(AV_LOG_ERROR, "[http @ 0x55aa] Failed to reconnect at 4096.\n");
    ffmpeg_log_note(AV_LOG_VERBOSE, "[http @ 0x55aa] Will reconnect at 7 in 1 second(s).\n");
    ffmpeg_log_note(AV_LOG_WARNING, "[http @ 0x55aa] Will reconnect at soon\n");
    ffmpeg_log_note(AV_LOG_WARNING, "[http @ 0x55aa] Will retry at soon\n");
    assert(notifications == before + 2);

    ffmpeg_log_note(AV_LOG_WARNING,
                    "[http @ 0x55aa] Will retry at 4096 in 3 second(s), error=Input/output error.\n");
    assert(notifications == before + 3);
    assert(!strcmp(notification, "{\"reconnect\":{\"at\":4096,\"delay\":3}}\n"));
    /* the cases after this one count their own messages from 0 */
    notifications = before;
    notification[0] = '\0';
}

/* a server that sends data before the range (fake_range_*) */
static void fake_range_case(void)
{
    FakeRange_t f;
    const int64_t s = AV_TIME_BASE;

    fake_range_reset(&f);
    /* an honest server: the seek lands near the target, nothing dropped */
    fake_range_seek(&f, 38 * s, 1);
    assert(!fake_range_packet(&f, 37 * s, 1, 1, 1));
    assert(!fake_range_packet(&f, 37 * s + s / 25, 1, 1, 0));
    /* a target near the start and an input that is not checked: no check */
    fake_range_seek(&f, 5 * s, 1);
    assert(!fake_range_packet(&f, s / 10, 1, 1, 1));
    fake_range_seek(&f, 38 * s, 0);
    assert(!fake_range_packet(&f, s / 10, 1, 1, 1));
    /* a landing within the slack before the target: kept */
    fake_range_seek(&f, 38 * s, 1);
    assert(!fake_range_packet(&f, 29 * s, 1, 1, 1));

    /* the start of the minute before, far before the target: read on to it */
    fake_range_seek(&f, 109 * s, 1);
    assert(fake_range_packet(&f, 60 * s, 1, 1, 1) == 1);
    assert(fake_range_packet(&f, 100 * s, 1, 1, 1) == 1);
    assert(fake_range_packet(&f, 109 * s, 1, 1, 0) == 1);
    assert(!fake_range_packet(&f, 109 * s + s / 2, 1, 1, 1));
    assert(!fake_range_packet(&f, 110 * s, 1, 0, 0));
    /* the next seek is checked again: it lands */
    /* with a new request, the answer read so far is off */
    assert(fake_range_seek(&f, 200 * s, 1) == 1);
    assert(!fake_range_packet(&f, 199 * s, 1, 1, 1));
    assert(fake_range_seek(&f, 210 * s, 1) == 0);
    assert(!fake_range_packet(&f, 209 * s, 1, 1, 1));
    /* a new seek ends the reading on of the one before */
    fake_range_seek(&f, 109 * s, 1);
    assert(fake_range_packet(&f, 60 * s, 1, 1, 1) == 1);
    fake_range_seek(&f, 70 * s, 1);
    assert(!fake_range_packet(&f, 69 * s, 1, 1, 1));

    /* the start of the file after a seek to 38 s: from byte 0, read on */
    fake_range_seek(&f, 38 * s, 1);
    assert(fake_range_packet(&f, s / 10, 1, 1, 1) == 2);
    assert(fake_range_packet(&f, s / 10, 1, 1, 1) == 1);
    assert(fake_range_packet(&f, AV_NOPTS_VALUE, 1, 0, 0));
    assert(fake_range_packet(&f, 20 * s, 1, 0, 0));
    /* at the target: audio and a video frame that is not a key wait */
    assert(fake_range_packet(&f, 38 * s, 1, 0, 0));
    assert(fake_range_packet(&f, 38 * s, 1, 1, 0));
    assert(!fake_range_packet(&f, 38 * s + s / 2, 1, 1, 1));
    assert(!fake_range_packet(&f, 38 * s + s / 2, 1, 0, 0));
    assert(!fake_range_packet(&f, AV_NOPTS_VALUE, 1, 0, 0));
    /* read from byte 0 the answer is right: no new request needed */
    assert(fake_range_seek(&f, 45 * s, 1) == 0);

    /* audio only needs no keyframe */
    fake_range_seek(&f, 50 * s, 1);
    assert(fake_range_packet(&f, 30 * s, 0, 0, 0) == 1);
    assert(fake_range_packet(&f, 45 * s, 0, 0, 0));
    assert(!fake_range_packet(&f, 50 * s, 0, 0, 0));

    fake_range_reset(&f);
    assert(f.checkUs == AV_NOPTS_VALUE && f.skipUntilUs == AV_NOPTS_VALUE && !f.skipWaitKey);
}

static void dash_period_selection_case(void)
{
    AVFormatContext *av = avformat_alloc_context();
    AVCodecParameters *saved = NULL;
    Track_t tracks[4] = {{0}};
    char *languages[] = {"en", "cs", "en", "pt"};
    int i;
    assert(av);
    for (i = 0; i < 4; i++)
    {
        AVStream *stream = avformat_new_stream(av, NULL);
        assert(stream);
        stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        stream->codecpar->codec_id = AV_CODEC_ID_AAC;
        tracks[i].Id = i;
        tracks[i].Name = languages[i];
        tracks[i].stream = stream;
        av_dict_set(&stream->metadata, "language", languages[i], 0);
        av_dict_set(&stream->metadata, "role", i == 2 ? "commentary" : "main", 0);
    }
    av->streams[3]->disposition = AV_DISPOSITION_DEFAULT;
    assert(!dash_audio_preference(av->streams[0]));
    assert(dash_preferred_audio(tracks, 4, 1) == 0);
    tracks[0].pending = 1;
    assert(dash_preferred_audio(tracks, 4, 1) == 2);
    tracks[2].pending = 1;
    assert(dash_preferred_audio(tracks, 4, 1) == 3);
    tracks[0].pending = 0;
    assert(dash_preferred_audio(tracks, 4, 1) == 0);
    assert(!dash_audio_preference(av->streams[3]));
    assert(dash_preferred_audio(tracks, 4, 1) == 3);
    av->streams[3]->disposition = 0;
    assert(dash_preferred_audio(tracks, 3, 1) == 1);

    tracks[1].Name = "en";
    tracks[0].channels = 6;
    tracks[1].channels = 2;
    av_dict_set(&av->streams[1]->metadata, "language", "en", 0);
    assert(!dash_audio_preference(av->streams[1]));
    assert(dash_preferred_audio(tracks, 4, 0) == 1);
    tracks[1].pending = 1;
    assert(dash_preferred_audio(tracks, 4, 0) == 0);
    tracks[1].pending = 0;
    assert(dash_preferred_audio(tracks, 4, 0) == 1);

    av->streams[0]->codecpar->extradata = av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE);
    assert(av->streams[0]->codecpar->extradata);
    av->streams[0]->codecpar->extradata_size = 2;
    av->streams[0]->codecpar->extradata[0] = 0x12;
    av->streams[0]->codecpar->extradata[1] = 0x10;
    assert(!dash_snapshot(&saved, &tracks[0]));
    assert(dash_configuration_equal(saved, av->streams[0]->codecpar));
    av->streams[0]->codecpar->extradata[0] = 0x13;
    assert(saved->extradata[0] == 0x12);
    assert(!dash_configuration_equal(saved, av->streams[0]->codecpar));
    {
        AVCodecContext *codec;
        av_dict_set(&av->streams[0]->metadata, "dash_generation", "1", 0);
        av->streams[0]->codecpar->sample_rate = 48000;
        codec = wrapped_avcodec_get_context(0, av->streams[0]);
        assert(codec);
        codec->sample_rate = 96000;
        assert(wrapped_avcodec_get_context(0, av->streams[0]) == codec);
        av->streams[0]->codecpar->sample_rate = 32000;
        codec = wrapped_avcodec_get_context(0, av->streams[0]);
        assert(codec && codec->sample_rate == 32000);
        free_all_stored_avcodec_context();
    }
    avcodec_parameters_free(&saved);
    av_freep(&dashAudioLanguage);
    av_freep(&dashAudioRole);
    avformat_free_context(av);
}

static int dash_clock_calls, dash_clock_error;
static uint64_t dash_clock_values[] = {175499, 175500};
static int dash_clock_progress;
static int64_t dash_raw_video_pts = -1, dash_raw_audio_pts = -1;
void LinuxDvbDiag(LinuxDvbDiag_t *diag)
{
    memset(diag, 0, sizeof(*diag));
    diag->videoPts = dash_raw_video_pts;
    diag->audioPts = dash_raw_audio_pts;
}

static int dash_clock_command(void *opaque, OutputCmd_t command, void *argument)
{
    (void)opaque;
    assert(command == OUTPUT_PTS);
    dash_clock_calls++;
    if (dash_fake_clock)
        dash_fake_now += 2000000;
    *(uint64_t *)argument = dash_clock_progress ?
        90000 + (dash_clock_calls - 1) * 15000 :
        dash_clock_values[dash_clock_calls == 1 ? 0 : 1];
    return dash_clock_error;
}

/* as the play thread: asks until the decoders are there */
static int dash_boundary_wait(Context_t *context, const Track_t *video, const Track_t *audio)
{
    int ret;
    while ((ret = dash_output_boundary(context, video, audio)) == DASH_UPDATE_WAIT)
        ;
    return ret;
}

static void dash_boundary_case(void)
{
    int before = notifications;
    PlaybackHandler_t playback = {.isPlaying = 1};
    Output_t video = {.Command = dash_clock_command};
    OutputHandler_t outputs = {.video = &video, .audio = &video};
    Context_t context = {.playback = &playback, .output = &outputs};
    Track_t track = {.pts = 180000};
    assert(!dash_boundary_wait(&context, &track, NULL));
    assert(dash_clock_calls == 2);
    track.pts = PTS_CLOCK_WRAP - 1000;
    dash_clock_values[0] = PTS_CLOCK_WRAP - 5501;
    dash_clock_values[1] = 2000;
    dash_clock_calls = 0;
    assert(!dash_boundary_wait(&context, &track, NULL) && dash_clock_calls == 2);
    playback.isPaused = 1;
    dash_clock_calls = 0;
    /* a paused decoder plays the rest after the continue, however long it takes */
    dash_fake_clock = 1;
    dash_fake_now = 0;
    assert(dash_output_boundary(&context, &track, NULL) == DASH_UPDATE_WAIT && !dash_clock_calls);
    dash_fake_now = 60000000;
    assert(dash_output_boundary(&context, &track, NULL) == DASH_UPDATE_WAIT && !dash_clock_calls);
    playback.isPaused = 0;
    dash_clock_values[0] = PTS_CLOCK_WRAP - 5501;
    assert(dash_output_boundary(&context, &track, NULL) == DASH_UPDATE_WAIT && dash_clock_calls == 1);
    assert(!dash_boundary_wait(&context, &track, NULL));
    dash_fake_clock = 0;
    dash_clock_error = -1;
    assert(dash_boundary_wait(&context, &track, NULL) < 0);
    assert(strstr(notification, "decoder_clock_failed"));
    dash_clock_error = 0;
    track.pts = 180000;
    dash_fake_clock = dash_clock_progress = 1;
    dash_fake_now = dash_clock_calls = 0;
    assert(!dash_boundary_wait(&context, &track, NULL));
    assert(dash_clock_calls == 7 && dash_fake_now > 10000000);
    {
        Track_t audio = {.pts = 180000};
        dash_clock_progress = 0;
        dash_fake_now = dash_clock_calls = 0;
        dash_clock_values[0] = dash_clock_values[1] = 90000;
        dash_raw_audio_pts = 175000;
        assert(!dash_boundary_wait(&context, NULL, &audio) && dash_clock_calls == 1);
        dash_fake_now = dash_clock_calls = 0;
        dash_clock_values[0] = dash_clock_values[1] = 165000;
        dash_raw_video_pts = 165000;
        assert(!dash_boundary_wait(&context, &track, &audio));
        assert(strstr(notification, "decoder_boundary_stalled"));
        dash_clock_values[0] = dash_clock_values[1] = 90000;
        dash_raw_video_pts = 90000;
        dash_fake_now = dash_clock_calls = 0;
        assert(dash_boundary_wait(&context, &track, &audio) < 0);
        assert(strstr(notification, "decoder_boundary_timeout"));
    }
    dash_fake_clock = 0;
    dash_raw_video_pts = dash_raw_audio_pts = -1;
    playback.isSeeking = 1;
    dash_clock_calls = 0;
    assert(dash_output_boundary(&context, &track, NULL) == DASH_UPDATE_WAIT && !dash_clock_calls);
    playback.isPlaying = 0;
    assert(dash_output_boundary(&context, &track, NULL) < 0 && !dash_clock_calls);
    notifications = before;
    notification[0] = '\0';
}

static uint64_t dash_position = 12 * 90000;
static int dash_video_switches, dash_audio_switches, dash_drains, dash_rejections, dash_pts_reads;
static int dash_transition_output(void *opaque, OutputCmd_t command, void *argument)
{
    Context_t *context = opaque;
    int video;
    Track_t *track = NULL;
    if (command == OUTPUT_PTS)
    {
        dash_pts_reads++;
        *(uint64_t *)argument = dash_position;
        return 0;
    }
    video = !strcmp(argument, "video");
    if (command == OUTPUT_DRAIN)
    {
        dash_drains++;
        return 0;
    }
    if (command == OUTPUT_SUSPEND_MEDIA || command == OUTPUT_AVSYNC)
        return 0;
    assert(command == OUTPUT_OPEN || command == OUTPUT_SWITCH || command == OUTPUT_PLAY);
    if (command == OUTPUT_OPEN)
        return 0;
    (video ? context->manager->video : context->manager->audio)->Command(context, MANAGER_GET_TRACK, &track);
    assert(track);
    if (video && get_codecpar(track->stream)->codec_id == AV_CODEC_ID_HEVC)
    {
        dash_rejections++;
        return -1;
    }
    if (video)
        dash_video_switches++;
    else
        dash_audio_switches++;
    return 0;
}

static AVStream *dash_timing_stream(AVFormatContext *av, enum AVCodecID codec, const char *language)
{
    AVStream *stream = avformat_new_stream(av, NULL);
    assert(stream);
    stream->id = stream->index;
    stream->time_base = (AVRational){1, 90000};
    stream->codecpar->codec_type = language ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_VIDEO;
    stream->codecpar->codec_id = codec;
    if (language)
    {
        stream->codecpar->sample_rate = 48000;
        av_dict_set(&stream->metadata, "language", language, 0);
    }
    else
        stream->codecpar->width = stream->codecpar->height = 64;
    av_dict_set(&stream->metadata, "dash_available", "1", 0);
    return stream;
}

static Track_t *dash_timing_track(Context_t *context, int audio)
{
    Track_t *track = NULL;
    (audio ? context->manager->audio : context->manager->video)->Command(context, MANAGER_GET_TRACK, &track);
    assert(track);
    return track;
}

static int dash_timing_count(Context_t *context)
{
    Track_t *tracks = NULL;
    int count = 0, valid = 0, i;
    context->manager->audio->Command(context, MANAGER_REF_LIST, &tracks);
    context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &count);
    for (i = 0; i < count; i++)
        valid += !tracks[i].pending && tracks[i].Id >= 0;
    return valid;
}

/* The demuxer is ahead of the picture: it has read the first packet of the
 * next period (video 10 s) while the decoders are at 4 s. */
static void dash_timing_case(void)
{
    int before = notifications, changes, drains, reads;
    AVInputFormat format = {.name = "dash"};
    AVFormatContext *av = avformat_alloc_context();
    PlaybackHandler_t playback = {.isPlaying = 1, .isDash = 1, .uri = "fixture"};
    Output_t output = {.Command = dash_transition_output};
    OutputHandler_t outputs = {.video = &output, .audio = &output};
    Context_t context = {.playback = &playback, .output = &outputs, .manager = &ManagerHandler};
    AVStream *video, *en, *de;
    int id;
    assert(av);
    av->iformat = &format;
    av->duration = 30 * AV_TIME_BASE;
    avContextTab[0] = av;
    video = dash_timing_stream(av, AV_CODEC_ID_H264, NULL);
    en = dash_timing_stream(av, AV_CODEC_ID_EAC3, "en");
    de = dash_timing_stream(av, AV_CODEC_ID_EAC3, "de");
    av_dict_set(&av->metadata, "dash_catalog_generation", "1", 0);
    getMutex(__FILE__, __FUNCTION__, __LINE__);
    assert(!update_tracks(&context, NULL, 0, -1));
    assert(!dash_update(&context, 0, 1, &changes, NULL));
    assert(dash_timing_track(&context, 1)->Id == en->id);
    dash_video_switches = dash_audio_switches = 0;
    drains = dash_drains;

    /* another codec: nothing changes before the picture is there, paused or not */
    dash_position = 4 * 90000;
    dash_timing_track(&context, 0)->pts = dash_timing_track(&context, 1)->pts = 10 * 90000;
    video->codecpar->width = 128;
    en->codecpar->codec_id = AV_CODEC_ID_AC3;
    av_dict_set(&av->metadata, "dash_catalog_generation", "2", 0);
    assert(dash_update(&context, 0, 0, &changes, NULL) == DASH_UPDATE_WAIT && !changes);
    playback.isPaused = 1;
    reads = dash_pts_reads;
    assert(dash_update(&context, 0, 0, &changes, NULL) == DASH_UPDATE_WAIT && !changes);
    assert(dash_pts_reads == reads && dash_drains == drains);
    assert(!dash_video_switches && !dash_audio_switches);
    assert(!strcmp(dash_timing_track(&context, 1)->Encoding, "A_EAC3"));
    assert(dash_timing_track(&context, 0)->pts == 10 * 90000);
    /* nor by the command thread, which lists the tracks */
    releaseMutex(__FILE__, __FUNCTION__, __LINE__);
    assert(!container_ffmpeg_update_tracks(&context, NULL, 0));
    getMutex(__FILE__, __FUNCTION__, __LINE__);
    assert(!strcmp(dash_timing_track(&context, 1)->Encoding, "A_EAC3"));
    playback.isPaused = 0;

    /* a seek back into the period that plays: nothing has to be restarted */
    playback.stamp = (void *)(uintptr_t)11;
    video->codecpar->width = 64;
    en->codecpar->codec_id = AV_CODEC_ID_EAC3;
    av_dict_set(&av->metadata, "dash_catalog_generation", "3", 0);
    assert(!dash_update(&context, 0, 0, &changes, NULL) && !changes);
    assert(!dash_video_switches && !dash_audio_switches);

    /* the same again, and the picture arrives */
    dash_timing_track(&context, 0)->pts = dash_timing_track(&context, 1)->pts = 10 * 90000;
    en->codecpar->codec_id = AV_CODEC_ID_AC3;
    av_dict_set(&av->metadata, "dash_catalog_generation", "4", 0);
    assert(dash_update(&context, 0, 0, &changes, NULL) == DASH_UPDATE_WAIT);
    dash_position = 10 * 90000;
    assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
    assert(dash_audio_switches == 1 && !dash_video_switches);
    assert(!strcmp(dash_timing_track(&context, 1)->Encoding, "A_AC3"));

    /* "de" is not in the next period, "en" plays on: reading goes on, "de"
     * stays in the list and can be selected until the picture is there */
    dash_position = 14 * 90000;
    dash_timing_track(&context, 0)->pts = dash_timing_track(&context, 1)->pts = 20 * 90000;
    av_dict_set(&de->metadata, "dash_available", "0", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "5", 0);
    assert(!dash_update(&context, 0, 0, &changes, NULL) && !changes);
    assert(dash_timing_count(&context) == 2);
    id = de->id;
    assert(!context.manager->audio->Command(&context, MANAGER_SET, &id));
    assert(dash_timing_track(&context, 1)->Id == de->id);
    id = en->id;
    assert(!context.manager->audio->Command(&context, MANAGER_SET, &id));
    /* later packets move the last timestamp, not the end of the period */
    dash_timing_track(&context, 0)->pts = dash_timing_track(&context, 1)->pts = 29 * 90000;
    assert(!dash_update(&context, 0, 0, &changes, NULL) && dash_timing_count(&context) == 2);
    dash_position = 20 * 90000;
    assert(!dash_update(&context, 0, 0, &changes, NULL) && !changes);
    assert(dash_timing_count(&context) == 1);
    assert(!dash_change_pending(&context));

    /* the preferred language comes back: that is a switch, it waits */
    assert(!dash_audio_preference(de));
    av_dict_set(&de->metadata, "dash_available", "1", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "6", 0);
    assert(dash_update(&context, 0, 0, &changes, NULL) == DASH_UPDATE_WAIT);
    dash_position = 29 * 90000;
    assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
    assert(dash_timing_track(&context, 1)->Id == de->id);

#ifdef HAVE_KEYFRAME_TRICK
    /* winding: the clock stands far before the period, the keyframe is due */
    dash_position = 4 * 90000;
    dash_timing_track(&context, 0)->pts = 30 * 90000;
    video->codecpar->width = 256;
    av_dict_set(&av->metadata, "dash_catalog_generation", "20", 0);
    assert(dash_update(&context, 0, 0, &changes, NULL) == DASH_UPDATE_WAIT && !changes);
    trickSpeed = 4;
    dash_video_switches = 0;
    drains = dash_drains;
    assert(!dash_update(&context, 0, 0, &changes, NULL) && (changes & 2));
    assert(dash_video_switches == 1 && dash_drains == drains);
    assert(!dash_update(&context, 0, 0, &changes, NULL) && !changes);
    trickSpeed = 0;
#endif
    releaseMutex(__FILE__, __FUNCTION__, __LINE__);
    dash_position = 12 * 90000;
    dash_video_switches = dash_audio_switches = dash_drains = dash_pts_reads = 0;
    assert(!context.manager->audio->Command(&context, MANAGER_DEL, NULL));
    assert(!context.manager->video->Command(&context, MANAGER_DEL, NULL));
    avcodec_parameters_free(&dashPlayback[0].audio);
    avcodec_parameters_free(&dashPlayback[0].video);
    memset(&dashPlayback[0], 0, sizeof(dashPlayback[0]));
    av_freep(&dashAudioLanguage);
    av_freep(&dashAudioRole);
    free_all_stored_avcodec_context();
    avContextTab[0] = NULL;
    av->iformat = NULL;
    avformat_free_context(av);
    notifications = before;
    notification[0] = '\0';
}

static void dash_catalog_case(void)
{
    int before = notifications, changes;
    AVInputFormat format = {.name = "dash"};
    AVFormatContext *av = avformat_alloc_context();
    PlaybackHandler_t playback = {.isPlaying = 1, .isDash = 1, .uri = "fixture"};
    Output_t output = {.Command = dash_transition_output};
    OutputHandler_t outputs = {.video = &output, .audio = &output};
    Context_t context = {.playback = &playback, .output = &outputs, .manager = &ManagerHandler};
    Track_t *selected = NULL;
    const char *languages[] = {"", "en", "cs", "sk", "", "pt"};
    int i;
    assert(av);
    av->iformat = &format;
    av->duration = 18 * AV_TIME_BASE;
    avContextTab[0] = av;
    for (i = 0; i < 23; i++)
    {
        AVStream *stream = avformat_new_stream(av, NULL);
        assert(stream);
        stream->id = i;
        stream->time_base = (AVRational){1, 90000};
        stream->codecpar->codec_type = i == 0 || i == 4 ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
        stream->codecpar->codec_id = i == 0 || i == 4 ? AV_CODEC_ID_H264 : AV_CODEC_ID_EAC3;
        stream->codecpar->width = 64;
        stream->codecpar->height = 64;
        stream->codecpar->sample_rate = 48000;
#if HAVE_CH_LAYOUT
        av_channel_layout_default(&stream->codecpar->ch_layout, 2);
#else
        stream->codecpar->channels = 2;
        stream->codecpar->channel_layout = AV_CH_LAYOUT_STEREO;
#endif
        av_dict_set(&stream->metadata, "language", i < 6 ? languages[i] : "zz", 0);
        av_dict_set(&stream->metadata, "dash_generation", "1", 0);
        av_dict_set(&stream->metadata, "dash_available", i < 2 || i >= 6 ? "1" : "0", 0);
        av_dict_set(&stream->metadata, "variant_bitrate", i == 4 ? "500" : "1000", 0);
    }
    av->streams[1]->disposition = AV_DISPOSITION_DEFAULT;
    av_dict_set(&av->metadata, "dash_catalog_generation", "1", 0);
    getMutex(__FILE__, __FUNCTION__, __LINE__);
    assert(!update_tracks(&context, NULL, 0, -1));
    assert(!dash_update(&context, 0, 1, &changes, NULL));
    context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && selected->Id == 1);

    /* A seek clears both decoder queues even when only one stream has
     * announced its new configuration. A later audio update must not wait
     * for the discarded pre-seek audio timestamp. */
    selected->pts = selected->dts = 140 * 90000;
    context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
    selected->pts = selected->dts = 140 * 90000;
    playback.stamp = (void *)(uintptr_t)1;
    assert(!dash_update(&context, 0, 0, &changes, NULL) && !changes);
    context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && !selected->pts && !selected->dts);
    selected->pts = 115 * 90000;
    context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && !selected->pts && !selected->dts);
    {
        int reads = dash_pts_reads;
        av->streams[1]->codecpar->sample_rate = 44100;
        assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
        assert(dash_pts_reads == reads);
        context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
        assert(selected);
        selected->pts = selected->dts = 90000;
        av->streams[1]->codecpar->sample_rate = 48000;
        assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
        context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
        assert(selected && !selected->pts && !selected->dts);
    }
    {
        AudioTranscoder_t transcoder = {0};
        int reads = dash_pts_reads;
        selected->transcode = AUDIO_XCODE_EAC3;
        selected->pts = 30 * 90000;
        transcoder.stream = selected->stream;
        transcoder.have_output_pts = 1;
        transcoder.last_output_pts = 90000;
        av->streams[1]->codecpar->sample_rate = 44100;
        assert(!dash_update(&context, 0, 0, &changes, &transcoder) && changes == 1);
        assert(dash_pts_reads == reads + 1);
        av->streams[1]->codecpar->sample_rate = 48000;
        assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
    }
    {
        int reads;
        context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
        assert(selected && selected->Id == 0);
        selected->pts = selected->dts = 90000;
        av->streams[0]->codecpar->width = 80;
        assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 2);
        context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
        assert(selected && !selected->pts && !selected->dts);
        reads = dash_pts_reads;
        av->streams[0]->codecpar->width = 96;
        assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 2);
        assert(dash_pts_reads == reads);
        dash_video_switches = 0;
    }

    audio_live_packet(1, av->streams[1], NULL, 0);
    container_ffmpeg_audio_info_gen();
    context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected);
    selected->pts = 12 * 90000;
    playback.stamp = (void *)(uintptr_t)2;
    av->streams[1]->codecpar->codec_id = AV_CODEC_ID_AC3;
    av->streams[1]->codecpar->sample_rate = 44100;
#if HAVE_CH_LAYOUT
    av_channel_layout_uninit(&av->streams[1]->codecpar->ch_layout);
    av_channel_layout_default(&av->streams[1]->codecpar->ch_layout, 1);
#else
    av->streams[1]->codecpar->channels = 1;
    av->streams[1]->codecpar->channel_layout = AV_CH_LAYOUT_MONO;
#endif
    assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
    context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && !strcmp(selected->Encoding, "A_AC3") &&
           selected->audio_info.sample_rate == 44100 &&
           !strcmp(selected->audio_info.channel_layout, "mono"));
    av->streams[1]->codecpar->codec_id = AV_CODEC_ID_EAC3;
    av->streams[1]->codecpar->sample_rate = 48000;
#if HAVE_CH_LAYOUT
    av_channel_layout_uninit(&av->streams[1]->codecpar->ch_layout);
    av_channel_layout_default(&av->streams[1]->codecpar->ch_layout, 2);
#else
    av->streams[1]->codecpar->channels = 2;
    av->streams[1]->codecpar->channel_layout = AV_CH_LAYOUT_STEREO;
#endif
    assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
    dash_audio_switches = 0;

    av_dict_set(&av->streams[2]->metadata, "dash_available", "1", 0);
    av_dict_set(&av->streams[3]->metadata, "dash_available", "1", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "2", 0);
    {
        int drains = dash_drains;
        context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
        assert(selected);
        selected->pts = 12 * 90000;
        assert(!dash_update(&context, 0, 0, &changes, NULL) && !changes);
        assert(dash_drains == drains);
        context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
        assert(selected && selected->pts == 12 * 90000);
    }
    {
        int count = 0;
        assert(!context.manager->audio->Command(&context, MANAGER_REF_LIST_SIZE, &count) && count == 20);
    }

    av->streams[0]->codecpar->codec_id = AV_CODEC_ID_HEVC;
    av_dict_set(&av->streams[4]->metadata, "dash_available", "1", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "3", 0);
    assert(!dash_update(&context, 0, 0, &changes, NULL) && (changes & 2));
    assert(dash_pts_reads);
    context.manager->video->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && selected->Id == 4 && dash_rejections == 1 && dash_video_switches == 1);

    av_dict_set(&av->streams[4]->metadata, "dash_available", "0", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "4", 0);
    assert(!dash_update(&context, 0, 0, &changes, NULL));
    assert(!playback.isVideo && playback.isAudio && dash_rejections == 2);

    av->streams[0]->codecpar->codec_id = AV_CODEC_ID_H264;
    for (i = 1; i < av->nb_streams; i++)
        av_dict_set(&av->streams[i]->metadata, "dash_available", "0", 0);
    av_dict_set(&av->streams[5]->metadata, "dash_available", "1", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "5", 0);
    assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 3);
    context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && selected->Id == 5 && playback.isVideo && playback.isAudio);

    for (i = 1; i < 4; i++)
        av_dict_set(&av->streams[i]->metadata, "dash_available", "1", 0);
    av_dict_set(&av->streams[5]->metadata, "dash_available", "0", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "6", 0);
    assert(!dash_update(&context, 0, 0, &changes, NULL) && changes == 1);
    context.manager->audio->Command(&context, MANAGER_GET_TRACK, &selected);
    assert(selected && selected->Id == 1 && dash_audio_switches == 2 && dash_drains);

    for (i = 0; i < av->nb_streams; i++)
        av_dict_set(&av->streams[i]->metadata, "dash_available", "0", 0);
    av_dict_set(&av->metadata, "dash_catalog_generation", "7", 0);
    assert(dash_update(&context, 0, 0, &changes, NULL) < 0);
    assert(!playback.isVideo && !playback.isAudio && strstr(notification, "no_playable_media"));
    releaseMutex(__FILE__, __FUNCTION__, __LINE__);
    assert(!context.manager->audio->Command(&context, MANAGER_DEL, NULL));
    assert(!context.manager->video->Command(&context, MANAGER_DEL, NULL));
    avcodec_parameters_free(&dashPlayback[0].audio);
    avcodec_parameters_free(&dashPlayback[0].video);
    memset(&dashPlayback[0], 0, sizeof(dashPlayback[0]));
    av_freep(&dashAudioLanguage);
    av_freep(&dashAudioRole);
    free_all_stored_avcodec_context();
    avContextTab[0] = NULL;
    av->iformat = NULL;
    avformat_free_context(av);
    notifications = before;
    notification[0] = '\0';
}

#if HAVE_AUDIO_XCODE
static int AudioTranscoderDrain(AudioTranscoder_t *state, Context_t *context);
static int transcode_packets;
static int transcode_write_error;
static int64_t transcode_last_pts;

static int transcode_write(void *opaque, void *data)
{
    AudioVideoOut_t *out = data;
    (void)opaque;
    if (transcode_write_error)
        return -1;
    assert(out->len > 0);
    assert(!transcode_packets || out->pts > transcode_last_pts);
    transcode_packets++;
    transcode_last_pts = out->pts;
    return 0;
}

static void transcode_tail_case(int complete, int fail)
{
    AudioTranscoder_t state = {0};
    PlaybackHandler_t playback = {.isPlaying = 1};
    Output_t audio = {.Write = transcode_write};
    Output_t subtitle = {0};
    OutputHandler_t outputs = {.audio = &audio, .subtitle = &subtitle};
    Context_t context = {.playback = &playback, .output = &outputs};
    AVFrame *input = av_frame_alloc();
    uint8_t **samples = NULL;
    int total, packets_before;

    assert(input);
    input->sample_rate = 48000;
    input->format = AV_SAMPLE_FMT_FLTP;
#if HAVE_CH_LAYOUT
    av_channel_layout_default(&input->ch_layout, 2);
#else
    input->channels = 2;
    input->channel_layout = AV_CH_LAYOUT_STEREO;
#endif
    state.target = AUDIO_XCODE_EAC3;
    state.in_channels = 2;
    state.in_rate = input->sample_rate;
    state.in_format = input->format;
    assert(!AudioTranscoderInit(&state, input));
    state.base_pts = 90000;
    transcode_packets = 0;
    total = state.encoder->frame_size * (complete ? 4 : 3) + (complete ? 0 : 500);
    assert(av_samples_alloc_array_and_samples(&samples, NULL, state.out_channels,
                                              total, state.encoder->sample_fmt, 0) >= 0);
    assert(av_samples_set_silence(samples, 0, total, state.out_channels,
                                  state.encoder->sample_fmt) >= 0);
    assert(av_audio_fifo_write(state.fifo, (void **)samples, total) == total);
    av_freep(&samples[0]);
    av_freep(&samples);
    getMutex(__FILE__, __FUNCTION__, __LINE__);
    assert(!AudioTranscoderEncode(&state, &context));
    packets_before = transcode_packets;
    transcode_write_error = fail;
    if (fail)
        assert(AudioTranscoderDrain(&state, &context) < 0);
    else {
        assert(!AudioTranscoderDrain(&state, &context));
        assert(transcode_packets > packets_before);
        assert(transcode_packets == (complete ? 5 : 4));
        assert(state.have_output_pts && state.last_output_pts == transcode_last_pts);
    }
    transcode_write_error = 0;
    releaseMutex(__FILE__, __FUNCTION__, __LINE__);
    AudioTranscoderClose(&state);
    av_frame_free(&input);
}
#endif

int main(void)
{
    CustomIOCtx_t io = {0};
    dash_period_selection_case();
    dash_boundary_case();
    dash_timing_case();
    dash_catalog_case();
#if HAVE_AUDIO_XCODE
    transcode_tail_case(0, 0);
    transcode_tail_case(1, 0);
    transcode_tail_case(0, 1);
#endif
    reconnect_message_case();
    fake_range_case();
    latm_codec_case();
    header_channels_case();
    bitrate_bytes_case();
    bitrate_played_case();
    ac4_pcm_case();
    uint8_t bytes[8];
    dts_dejitter_case(0, 48000, 13, 1);
    dts_dejitter_case(0, 96000, 13, 1);
    dts_dejitter_case(1, 96000, 13, 1);
    dts_dejitter_case(0, 192000, 13, 1);
    /* no valid core rate: the stream PTS go out as they are */
    dts_dejitter_case(0, 96000, 0, 0);
    aac_offset_case(0);
    aac_offset_case(360);
    aac_offset_case(2700);
    aac_offset_case(-2700);
    aac_offset_case(8900);
    aac_offset_case(13500);
    aac_offset_case(-13500);
    follow_stream_case();
    description_case();
    {
        AVStream video = {.id = 11}, audio = {.id = 11};
        Track_t selected_video = {.Id = 11, .AVIdx = 0, .stream = &video};
        Track_t selected_audio = {.Id = 11, .AVIdx = 0, .stream = &audio};
        AVFormatContext av = {0};
        AVInputFormat format = {.name = "hls,applehttp"};
        /* The old ID-only video-first dispatch consumes this audio packet. */
        assert(selected_video.Id == audio.id);
        assert(!packet_matches_track(&selected_video, 0, &audio));
        assert(packet_matches_track(&selected_audio, 0, &audio));
        assert(!packet_matches_track(&selected_audio, 1, &audio));
        assert(!packet_matches_track(NULL, 0, &audio));
        av.iformat = &format;
        assert(is_hls_input(&av));
        format.name = "hls";
        assert(is_hls_input(&av));
        format.name = "applehttp";
        assert(is_hls_input(&av));
        format.name = "dash";
        assert(!is_hls_input(&av));
        format.name = "not-hls";
        assert(!is_hls_input(&av));
        av.iformat = NULL;
        assert(!is_hls_input(&av));
    }
    assert(network_read_retry(100, 100));
    assert(network_read_retry(100, 100 + 10 * AV_TIME_BASE - 1));
    assert(!network_read_retry(100, 100 + 10 * AV_TIME_BASE));
    assert(!network_read_retry(100, 99));
    {
        AVFormatContext av = {0};
        AVStream stream = {0};
        char *last = NULL, *message;
        char control[] = {'"', '\\', '\n', 1, '\t', 0};
        message = json_escape_metadata(control);
        assert(!strcmp(message, "\\\"\\\\\\u000a\\u0001\\u0009"));
        av_free(message);
        message = json_escape_metadata("\xc3\xa9\xff");
        assert(!strcmp(message, "\xc3\xa9\\u00ff"));
        av_free(message);
        message = radio_icy_message("StreamTitle='Artist - Title';StreamUrl='';");
        assert(!strcmp(message, "{\"m_t\":{\"rt\":\"Artist - Title\",\"t\":\"Title\",\"a\":\"Artist\"}}\n"));
        av_free(message);
        message = radio_icy_message("StreamTitle='';");
        assert(!strcmp(message, "{\"m_t\":{\"rt\":\"\",\"t\":\"\",\"a\":\"\"}}\n"));
        av_free(message);
        assert(!radio_icy_message("StreamTitle='broken"));
        av_dict_set(&av.metadata, "title", "Song", 0);
        av_dict_set(&av.metadata, "artist", "Artist", 0);
        radio_metadata_update(&av, NULL, &last, 1);
        assert(!notifications && !last);
        radio_metadata_update(&av, NULL, &last, 0);
        assert(notifications == 1 && strstr(notification, "\"rt\":\"Artist - Song\""));
        av.event_flags = AVFMT_EVENT_FLAG_METADATA_UPDATED;
        radio_metadata_update(&av, NULL, &last, 0);
        assert(notifications == 1 && !av.event_flags);
        av_dict_free(&av.metadata);
        av.event_flags = AVFMT_EVENT_FLAG_METADATA_UPDATED;
        radio_metadata_update(&av, NULL, &last, 0);
        assert(notifications == 2 && strstr(notification, "\"t\":\"\""));
        av_dict_set(&stream.metadata, "TIT2", "Stream tag", 0);
        stream.event_flags = AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
        radio_metadata_update(&av, &stream, &last, 0);
        assert(notifications == 3 && strstr(notification, "Stream tag") && !stream.event_flags);
        av_freep(&last);
        radio_metadata_update(&av, &stream, &last, 0);
        assert(notifications == 3);
        stream.event_flags = AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
        radio_metadata_update(&av, &stream, &last, 0);
        assert(notifications == 4);
        av_free(last);
        av_dict_free(&stream.metadata);
    }
    {
        AVStream stream = {0};
        assert(!subtitle_is_forced(&stream));
        av_dict_set(&stream.metadata, "language", "eng", 0);
        assert(!subtitle_is_forced(&stream));
        av_dict_set(&stream.metadata, "title", "English [FORCED]", 0);
        assert(subtitle_is_forced(&stream));
        av_dict_set(&stream.metadata, "title", "unforced", 0);
        assert(!subtitle_is_forced(&stream));
        stream.disposition = AV_DISPOSITION_FORCED;
        assert(subtitle_is_forced(&stream));
        av_dict_free(&stream.metadata);
    }
    {
        AVFormatContext *av = avformat_alloc_context();
        AVInputFormat adaptive = {.name = "dash"}, embedded = {.name = "matroska"};
        AVStream *one = avformat_new_stream(av, NULL);
        AVStream *two = avformat_new_stream(av, NULL);
        one->codecpar->codec_type = two->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
        one->id = 1;
        two->id = 2;
        av->iformat = &adaptive;
        select_subtitle_stream(av, 2);
        assert(one->discard == AVDISCARD_ALL && two->discard == AVDISCARD_DEFAULT);
        select_subtitle_stream(av, -1);
        assert(one->discard == AVDISCARD_ALL && two->discard == AVDISCARD_ALL);
        av->iformat = &embedded;
        one->discard = two->discard = AVDISCARD_DEFAULT;
        select_subtitle_stream(av, -1);
        assert(one->discard == AVDISCARD_DEFAULT && two->discard == AVDISCARD_DEFAULT);
        av->iformat = NULL;
        avformat_free_context(av);
    }
    {
        /* Switching subtitles on seeks by 0 to read the cues again; off
         * still reaches the streams, but reads nothing again: no seek. */
        AVFormatContext *av = avformat_alloc_context();
        AVInputFormat adaptive = {.name = "dash"};
        AVStream *stream;
        Track_t track = {.Id = 1, .AVIdx = 0};
        PlaybackHandler_t playback = {.Command = subtitle_playback, .isPlaying = 1};
        Manager_t subtitles = {.Command = subtitle_manager};
        ManagerHandler_t managers = {.subtitle = &subtitles};
        Context_t context = {.playback = &playback, .manager = &managers};
        int32_t id = 1;
        assert(av);
        stream = avformat_new_stream(av, NULL);
        assert(stream);
        stream->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
        stream->id = 1;
        av->iformat = &adaptive;
        avContextTab[0] = av;
        subtitle_selected = &track;
        assert(!container_ffmpeg_switch_subtitle(&context, &id));
        assert(stream->discard == AVDISCARD_DEFAULT && subtitle_seeks == 1);
        subtitle_selected = NULL;
        id = -1;
        assert(!container_ffmpeg_switch_subtitle(&context, &id));
        assert(stream->discard == AVDISCARD_ALL && subtitle_seeks == 1);
        avContextTab[0] = NULL;
        av->iformat = NULL;
        avformat_free_context(av);
    }
    assert(ts_seek_position(500, 1000, 188000, 188) == 94000);
    assert(ts_seek_position(500, 1000, 192000, 192) == 96000);
    assert(ts_seek_position(500, 1000, 204000, 204) == 102000);
    assert(ts_seek_position(1000, 1000, 188000, 188) == 187812);
    assert(ts_seek_position(500, AV_NOPTS_VALUE, 188000, 188) == -1);
    assert(ts_seek_position(-1, 1000, 188000, 188) == -1);
    assert(ts_seek_position(500, 1000, 188000, 189) == -1);
    {
        AVFormatContext av = {0};
        av.duration = AV_NOPTS_VALUE;
        assert(!context_duration_ms(&av));
        av.duration = -1000;
        assert(!context_duration_ms(&av));
        av.duration = 1234567;
        assert(context_duration_ms(&av) == 1234);
    }
    io.pFile = tmpfile();
    assert(io.pFile);
    assert(fwrite("abc", 1, 3, io.pFile) == 3);
    rewind(io.pFile);
    assert(SAM_SeekFunc(&io, 0, AVSEEK_SIZE) == 3);
    assert(ftello(io.pFile) == 0);
    assert(SAM_ReadFunc(&io, bytes, sizeof(bytes)) == 3);
    assert(SAM_ReadFunc(&io, bytes, sizeof(bytes)) == AVERROR_EOF);
    assert(SAM_SeekFunc(&io, 1, SEEK_SET) == 1);
    assert(SAM_ReadFunc(&io, bytes, 1) == 1 && bytes[0] == 'b');
    progressive_playback = 1;
    assert(!fseeko(io.pFile, 0, SEEK_END));
    assert(SAM_ReadFunc(&io, bytes, sizeof(bytes)) == 0);
    progressive_playback = 0;
    fclose(io.pFile);
    {
        AVFormatContext *av = avformat_alloc_context();
        AVStream *low, *high;
        AVProgram *a, *b;
        assert(av);
        low = avformat_new_stream(av, NULL);
        high = avformat_new_stream(av, NULL);
        assert(low && high);
        low->codecpar->codec_type = high->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        low->codecpar->codec_id = AV_CODEC_ID_H264;
        high->codecpar->codec_id = AV_CODEC_ID_HEVC;
        high->codecpar->width = 3840;
        high->codecpar->height = 2160;
        a = av_new_program(av, 1);
        b = av_new_program(av, 2);
        assert(a && b);
        av_program_add_stream_index(av, 1, 0);
        av_program_add_stream_index(av, 2, 1);
        av_dict_set(&a->metadata, "variant_bitrate", "100", 0);
        av_dict_set(&b->metadata, "variant_bitrate", "900", 0);
        av_dict_set(&low->metadata, "variant_bitrate", "100", 0);
        av_dict_set(&high->metadata, "variant_bitrate", "900", 0);
        adaptive_quality_set(0, 0);
        assert(select_program(av) == b && select_dash_video(av) == 1);
        adaptive_quality_set(1, 0);
        assert(select_program(av) == a && select_dash_video(av) == 0);
        h264_resolution_limit_set(1920, 1080);
        adaptive_quality_set(2, 0);
        assert(select_dash_video(av) == 1); /* HEVC is not capped. */
        high->codecpar->codec_id = AV_CODEC_ID_H264;
        assert(select_program(av) == a && select_dash_video(av) == 0);
        low->codecpar->width = 3840;
        low->codecpar->height = 2160;
        assert(!select_program(av) && select_dash_video(av) == -1);
        sel_program_id_set(2);
        assert(select_program(av) == b); /* Explicit selection overrides limits. */
        sel_program_id_set(-1);
        h264_resolution_limit_set(0, 0);
        avformat_free_context(av);
    }
    {
        /* DASH audio without a requested track: the best representation of
         * the language of the first one, not the first one. */
        static const struct {
            const char *lang, *bandwidth;
            int channels, software;
        } reps[] = {
            {"en", "128000", 2, 0},  /* 0: first, stereo AAC */
            {"EN", "384000", 6, 0},  /* 1: 5.1 E-AC-3 to the decoder */
            {"de", "640000", 6, 0},  /* 2: other language */
            {"en", "448000", 6, 1},  /* 3: 5.1 decoded here (A_IPCM) */
            {"en", "96000", 2, 0},   /* 4: stereo, lowest bandwidth */
            {"en", "1", 2, 0},       /* 5: pending (an old track) */
        };
        AVFormatContext *av = avformat_alloc_context();
        AVInputFormat dash = {.name = "dash"}, hls = {.name = "hls"}, mp4 = {.name = "mov,mp4,m4a,3gp,3g2,mj2"};
        Track_t tracks[6];
        int i;
        assert(av);
        memset(tracks, 0, sizeof(tracks));
        for (i = 0; i < 6; i++) {
            AVStream *stream = avformat_new_stream(av, NULL);
            assert(stream);
            stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
            av_dict_set(&stream->metadata, "variant_bitrate", reps[i].bandwidth, 0);
            tracks[i].Name = (char *)reps[i].lang;
            tracks[i].Id = i + 1;
            tracks[i].stream = stream;
            tracks[i].channels = reps[i].channels;
            tracks[i].inject_as_pcm = reps[i].software;
        }
        tracks[5].pending = 1;
        tracks[5].channels = 8;
        av->iformat = &dash;
        avContextTab[0] = av;
        adaptive_quality_set(0, 0);
        /* of the tracks for the decoder of the box the one with more
         * channels (5.1 AC-3 over stereo AAC), not the 5.1 one decoded here
         * although it has more bandwidth */
        assert(select_dash_audio(tracks, 6, 0) == 1);
        /* a 5.1 track decoded here (PCM 2.0 on HDMI) loses to a stereo one
         * for the decoder of the box */
        tracks[1].inject_as_pcm = 1;
        assert(select_dash_audio(tracks, 6, 0) == 0);
        tracks[1].inject_as_pcm = 0;
        tracks[1].transcode = 1;
        assert(select_dash_audio(tracks, 6, 0) == 0);
        tracks[1].transcode = 0;
        /* both decoded here: channels again */
        tracks[0].inject_as_pcm = tracks[1].inject_as_pcm = tracks[4].inject_as_pcm = 1;
        assert(select_dash_audio(tracks, 6, 0) == 3);
        tracks[0].inject_as_pcm = tracks[1].inject_as_pcm = tracks[4].inject_as_pcm = 0;
        tracks[3].inject_as_pcm = 0;
        assert(select_dash_audio(tracks, 6, 0) == 3);
        tracks[3].inject_as_pcm = 1;
        tracks[3].transcode = 1;
        assert(select_dash_audio(tracks, 6, 0) == 1);
        tracks[3].transcode = 0;
        /* channels unknown for one of two: bandwidth */
        tracks[3].inject_as_pcm = 0;
        tracks[3].channels = 0;
        assert(select_dash_audio(tracks, 6, 0) == 3);
        tracks[3].inject_as_pcm = 1;
        tracks[3].channels = 6;
        /* -Q 1: fewest channels, lowest bandwidth; -Q 2 as Auto */
        adaptive_quality_set(1, 0);
        assert(select_dash_audio(tracks, 6, 0) == 4);
        adaptive_quality_set(2, 0);
        assert(select_dash_audio(tracks, 6, 0) == 1);
        adaptive_quality_set(0, 0);
        /* disposition first: default, not impaired (as av_find_best_stream) */
        av->streams[0]->disposition = AV_DISPOSITION_DEFAULT;
        assert(select_dash_audio(tracks, 6, 0) == 0);
        av->streams[0]->disposition = 0;
        av->streams[1]->disposition = AV_DISPOSITION_HEARING_IMPAIRED;
        assert(select_dash_audio(tracks, 6, 0) == 0); /* 3 is decoded here */
        tracks[3].inject_as_pcm = 0;
        assert(select_dash_audio(tracks, 6, 0) == 3);
        tracks[3].inject_as_pcm = 1;
        av->streams[1]->disposition = 0;
        /* the language of the first track */
        assert(select_dash_audio(tracks, 6, 2) == 2);
        /* an explicit choice wins: -P, audio_rep_index (-1, &1=) */
        sel_program_id_set(1);
        assert(select_dash_audio(tracks, 6, 0) == 0);
        sel_program_id_set(-1);
        ffmpeg_av_dict_set("audio_rep_index", "0", 0);
        assert(select_dash_audio(tracks, 6, 0) == 0);
        ffmpeg_av_dict_set("audio_rep_index", "-1", 0);
        assert(select_dash_audio(tracks, 6, 0) == 1);
        ffmpeg_av_dict_set("audio_rep_index", NULL, 0);
        /* other inputs keep the first track (HLS has its DEFAULT=YES rule) */
        av->iformat = &hls;
        assert(select_dash_audio(tracks, 6, 0) == 0);
        av->iformat = &mp4;
        assert(select_dash_audio(tracks, 6, 0) == 0);
        av->iformat = &dash;
        assert(select_dash_audio(tracks, 6, -1) == -1);
        tracks[0].AVIdx = 1;
        assert(select_dash_audio(tracks, 6, 0) == 0); /* no second input */
        avContextTab[0] = NULL;
        av->iformat = NULL;
        avformat_free_context(av);
    }
    {
        PlaybackHandler_t playback = {.Command = seek_playback, .isPlaying = 1};
        Manager_t track_manager = {.Command = seek_manager};
        ManagerHandler_t managers = {.audio = &track_manager, .video = &track_manager};
        Context_t context = {.playback = &playback, .manager = &managers};
        assert(!container_ffmpeg_seek(&context, 0, 0));
        assert(g_do_seek_target_seconds && g_zero_seek && g_seek_target_seconds == 22375000);
        assert(!container_ffmpeg_seek(&context, -10, 0));
        assert(!g_zero_seek && g_seek_target_seconds == 12375000);
        assert(!container_ffmpeg_seek(&context, 3, 1));
        assert(!g_zero_seek && g_seek_target_seconds == 3000000);
        g_do_seek_target_seconds = false;
        assert(container_ffmpeg_seek(&context, INT64_MAX, 1) < 0);
        assert(!g_do_seek_target_seconds);
    }
    {
        AVFormatContext av = {.duration = 5668000000, .start_time = 0};
        const char *old = getenv("EP3_LIVE_SYNC");
        char *saved = old ? strdup(old) : NULL;
        avContextTab[0] = &av;
        for (int enabled = 0; enabled < 2; enabled++) {
            setenv("EP3_LIVE_SYNC", enabled ? "1" : "0", 1);
            ls_state = 0;
            ls_on_video(NULL, 0);
            assert(ls_state == 2);
        }
        avContextTab[0] = NULL;
        if (saved)
            setenv("EP3_LIVE_SYNC", saved, 1);
        else
            unsetenv("EP3_LIVE_SYNC");
        free(saved);
    }
    {
        AVFormatContext av = {.duration = AV_NOPTS_VALUE};
        AVStream streams[2] = {{0}, {0}};
        PlaybackHandler_t playback = {.Command = seek_playback, .isPlaying = 1};
        Manager_t audio = {.Command = live_audio_manager};
        ManagerHandler_t managers = {.audio = &audio};
        Context_t context = {.playback = &playback, .manager = &managers};
        int32_t selected = 1;
        avContextTab[0] = &av;
        for (int i = 0; i < 2; i++) {
            live_tracks[i].Id = i;
            live_tracks[i].stream = &streams[i];
        }
        g_do_seek_target_seconds = false;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(!g_do_seek_target_seconds);
        assert(streams[0].discard == AVDISCARD_ALL);
        assert(streams[1].discard == AVDISCARD_DEFAULT);
        /* Static/custom-I/O DASH seeks to the playback position; the seek
         * resets the buffers, no reset of its own. */
        playback.isDash = 1;
        playback.Command = switch_playback;
        av.duration = 60 * AV_TIME_BASE;
        use_custom_io[0] = 1;
        selected = 0;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(switch_seeks == 1 && !dashAudioResetPending);
        assert(streams[0].discard == AVDISCARD_DEFAULT);
        assert(streams[1].discard == AVDISCARD_ALL);
        use_custom_io[0] = 0;
        selected = 1;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(switch_seeks == 2 && !dashAudioResetPending);
        /* a refused seek: the switch at the read position with the reset */
        switch_seek_error = -1;
        selected = 0;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(switch_seeks == 3 && dashAudioResetPending);
        assert(streams[0].discard == AVDISCARD_DEFAULT);
        switch_seek_error = 0;
        dashAudioResetPending = 0;
        /* live DASH: no seek, the reset */
        av.duration = AV_NOPTS_VALUE;
        selected = 1;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(!g_do_seek_target_seconds && dashAudioResetPending);
        dashAudioResetPending = 0;
        av.duration = 0;
        selected = 0;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(!g_do_seek_target_seconds && dashAudioResetPending);
        dashAudioResetPending = 0;
        /* paused: no seek, the position is noted for the continue; a second
         * switch in the same pause keeps it */
        playback.isDash = 0;
        playback.isPaused = 1;
        playback.Command = seek_playback;
        av.duration = 60 * AV_TIME_BASE;
        latestPts = 2013750;
        latest_pts_publish();
        selected = 1;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(!g_do_seek_target_seconds && streams[1].discard == AVDISCARD_DEFAULT);
        assert(playback.seekOnContinue && playback.seekOnContinuePts == 2013750);
        playback.seekOnContinuePts = 90000;
        selected = 0;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(playback.seekOnContinue && playback.seekOnContinuePts == 90000);
        /* not a position the decoder still has from before the last seek, and
         * not on a live stream */
        playback.seekOnContinue = 0;
        latestPts = 0;
        latest_pts_publish();
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(!playback.seekOnContinue);
        latestPts = 2013750;
        latest_pts_publish();
        av.duration = AV_NOPTS_VALUE;
        assert(!container_ffmpeg_switch_audio(&context, &selected));
        assert(!playback.seekOnContinue && !g_do_seek_target_seconds);
        latestPts = 0;
        latest_pts_publish();
        use_custom_io[0] = 0;
        avContextTab[0] = NULL;
    }
    {
        /* Progressive playback: the download appends after the reader caught up. */
        CustomIOCtx_t growing = {0};
        growing.pFile = tmpfile();
        assert(growing.pFile);
        assert(fwrite("abc", 1, 3, growing.pFile) == 3);
        rewind(growing.pFile);
        progressive_playback = 1;
        assert(SAM_ReadFunc(&growing, bytes, sizeof(bytes)) == 3);
        assert(SAM_ReadFunc(&growing, bytes, sizeof(bytes)) == 0);
        assert(pwrite(fileno(growing.pFile), "de", 2, 3) == 2);
        assert(SAM_ReadFunc(&growing, bytes, sizeof(bytes)) == 2 && !memcmp(bytes, "de", 2));
        assert(SAM_ReadFunc(&growing, bytes, sizeof(bytes)) == 0);
        progressive_playback = 0;
        fclose(growing.pFile);
    }
    {
        /* Separate moov atom file: offsets from 6 on are read from it. */
        CustomIOCtx_t split = {.iFileSize = 9, .iMoovAtomOffset = 6};
        split.pFile = tmpfile();
        split.pMoovFile = tmpfile();
        assert(split.pFile && split.pMoovFile);
        assert(fwrite("abcdef", 1, 6, split.pFile) == 6);
        assert(fwrite("xyz", 1, 3, split.pMoovFile) == 3);
        rewind(split.pFile);
        rewind(split.pMoovFile);
        assert(SAM_SeekFunc(&split, 0, AVSEEK_SIZE) == 9);
        assert(SAM_SeekFunc(&split, 2, SEEK_SET) == 2);
        assert(SAM_SeekFunc(&split, 0, SEEK_CUR) == 2);
        assert(SAM_SeekFunc(&split, 3, SEEK_CUR) == 5);
        assert(SAM_ReadFunc(&split, bytes, sizeof(bytes)) == 4 && !memcmp(bytes, "fxyz", 4));
        assert(SAM_SeekFunc(&split, -2, SEEK_CUR) == 7);
        assert(SAM_ReadFunc(&split, bytes, 1) == 1 && bytes[0] == 'y');
        fclose(split.pFile);
        fclose(split.pMoovFile);
    }
    {
        /* MPEG-TS programs have no bandwidth: a probed video beats an unprobed one. */
        AVFormatContext *av = avformat_alloc_context();
        AVStream *unprobed, *probed;
        AVProgram *a, *b;
        assert(av);
        unprobed = avformat_new_stream(av, NULL);
        probed = avformat_new_stream(av, NULL);
        assert(unprobed && probed);
        unprobed->codecpar->codec_type = probed->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        unprobed->codecpar->codec_id = probed->codecpar->codec_id = AV_CODEC_ID_MPEG2VIDEO;
        probed->codecpar->width = 720;
        probed->codecpar->height = 576;
        a = av_new_program(av, 1);
        b = av_new_program(av, 2);
        assert(a && b);
        av_program_add_stream_index(av, 1, 0);
        av_program_add_stream_index(av, 2, 1);
        adaptive_quality_set(0, 0);
        assert(select_program(av) == b);
        adaptive_quality_set(1, 0);
        assert(select_program(av) == b);
        unprobed->codecpar->width = 720;
        unprobed->codecpar->height = 576;
        assert(select_program(av) == a); /* Both probed: the first one, as before. */
        unprobed->codecpar->width = probed->codecpar->width = 0;
        assert(select_program(av) == a); /* Nothing probed: the first one, as before. */
        adaptive_quality_set(0, 0);
        avformat_free_context(av);
    }
    {
        /* The selected track takes its duration from its own stream, not the last one. */
        AVFormatContext *av = avformat_alloc_context();
        Manager_t track_manager = {.Command = seek_manager};
        ManagerHandler_t managers = {.audio = &track_manager};
        Context_t context = {.manager = &managers};
        AVStream *played, *other;
        assert(av);
        played = avformat_new_stream(av, NULL);
        other = avformat_new_stream(av, NULL);
        assert(played && other);
        played->codecpar->codec_type = other->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        played->time_base = other->time_base = (AVRational){1, 1000};
        played->duration = 10000;
        other->duration = 4000;
        seek_track.stream = played;
        avContextTab[0] = av;
        assert(!container_ffmpeg_update_duration(&context));
        assert(seek_track.duration == 10000);
        avContextTab[0] = NULL;
        seek_track.stream = NULL;
        avformat_free_context(av);
    }
    {
        /* WMA, WMA Pro, Vorbis and Opus: the hardware writer only where the
         * driver has a decoder for them; on Vu+ they are decoded in software. */
        static const struct {
            stb_type_t type;
            const char *wma, *wma_pro, *vorbis, *opus;
        } boxes[] = {
            {STB_VUPLUS, "A_IPCM", "A_IPCM", "A_IPCM", "A_IPCM"},
            {STB_DREAMBOX, "A_WMA", "A_WMA/PRO", "A_VORBIS", "A_OPUS"},
            {STB_HISILICON, "A_WMA", "A_WMA/PRO", "A_VORBIS", "A_OPUS"},
            {STB_OTHER, "A_WMA", "A_WMA/PRO", "A_VORBIS", "A_OPUS"},
        };
        int32_t version = 0;
        unsigned i;
        vorbis_software_decode = opus_software_decode = 0;
        for (i = 0; i < sizeof(boxes) / sizeof(boxes[0]); i++) {
            stb_type = boxes[i].type;
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_WMAV2, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), boxes[i].wma));
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_WMAPRO, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), boxes[i].wma_pro));
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_VORBIS, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), boxes[i].vorbis));
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_OPUS, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), boxes[i].opus));
            /* The options for software decoding still apply everywhere. */
            wma_software_decode = 1;
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_WMAV2, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), "A_IPCM"));
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_WMAPRO, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), "A_IPCM"));
            wma_software_decode = 0;
        }
        vorbis_software_decode = opus_software_decode = 1;
        assert(!strcmp(Codec2Encoding(AV_CODEC_ID_VORBIS, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), "A_IPCM"));
        assert(!strcmp(Codec2Encoding(AV_CODEC_ID_OPUS, AVMEDIA_TYPE_AUDIO, NULL, 0, 0, &version), "A_IPCM"));
        stb_type = STB_OTHER;
    }
    {
        /* AAC: channel configurations 11-13 (6.1, 7.1) do not fit into the
         * 3 bits of the ADTS header the AAC writer sends: decoded in
         * software. 0 goes to LATM with its PCE, except on HiSilicon. */
        static const stb_type_t types[] = {STB_OTHER, STB_VUPLUS, STB_HISILICON};
        uint8_t asc[2] = {0x12, 0x60}; /* only its size counts, see the stub */
        int32_t version = 0;
        unsigned i;
        aac_config_set = 1;
        aac_config.object_type = 2;
        aac_config.sampling_index = 4;
        for (i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
            stb_type = types[i];
            aac_config.chan_config = 2;
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_AAC, AVMEDIA_TYPE_AUDIO, asc, 2, 0, &version), "A_AAC"));
            aac_config.chan_config = 7;
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_AAC, AVMEDIA_TYPE_AUDIO, asc, 2, 0, &version), "A_AAC"));
            for (aac_config.chan_config = 11; aac_config.chan_config <= 13; aac_config.chan_config++)
                assert(!strcmp(Codec2Encoding(AV_CODEC_ID_AAC, AVMEDIA_TYPE_AUDIO, asc, 2, 0, &version), "A_IPCM"));
            aac_config.chan_config = 0;
            assert(!strcmp(Codec2Encoding(AV_CODEC_ID_AAC, AVMEDIA_TYPE_AUDIO, asc, 2, 0, &version),
                           types[i] == STB_HISILICON ? "A_AAC" : "A_AAC_LATM"));
        }
        aac_config_set = 0;
        stb_type = STB_OTHER;
    }
    {
        /* A stream FFmpeg may still probe (codec_id NONE, e.g. a private
         * MPEG-TS stream_type) stays open; once a packet of it comes with
         * codec_id NONE the probing found nothing and it is discarded. */
        AVFormatContext *av = avformat_alloc_context();
        AVStream *data, *found, *audio, *gone;
        assert(av);
        data = avformat_new_stream(av, NULL);
        found = avformat_new_stream(av, NULL);
        audio = avformat_new_stream(av, NULL);
        gone = avformat_new_stream(av, NULL);
        assert(data && found && audio && gone);
        data->codecpar->codec_type = AVMEDIA_TYPE_DATA;
        data->codecpar->codec_id = AV_CODEC_ID_NONE;
        found->codecpar->codec_type = AVMEDIA_TYPE_DATA;
        found->codecpar->codec_id = AV_CODEC_ID_TIMED_ID3;
        audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        audio->codecpar->codec_id = AV_CODEC_ID_NONE;
        gone->codecpar->codec_type = AVMEDIA_TYPE_UNKNOWN;
        gone->codecpar->codec_id = AV_CODEC_ID_NONE;
        gone->discard = AVDISCARD_ALL;
        assert(unprobed_stream_ended(data) && data->discard == AVDISCARD_ALL);
        assert(!unprobed_stream_ended(data)); /* once */
        assert(!unprobed_stream_ended(found) && found->discard != AVDISCARD_ALL);
        assert(!unprobed_stream_ended(audio) && audio->discard != AVDISCARD_ALL);
        assert(!unprobed_stream_ended(gone));
        avformat_free_context(av);
    }
    {
        /* Dreambox: AC-3 and E-AC-3 that are not at 48 kHz go to AC3 at
         * 48 kHz, unless EP3_AC3_48K=0; other boxes, 48 kHz, other codecs
         * and AC-3 decoded in software are left as they are. */
        AVFormatContext *av = avformat_alloc_context();
        AVStream *s;
        const int ac3 = audio_transcode_caps() & AUDIO_XCODE_AC3;
        assert(av);
        s = avformat_new_stream(av, NULL);
        assert(s);
        s->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        unsetenv("EP3_AC3_48K");

        stb_type = STB_DREAMBOX;
        s->codecpar->codec_id = AV_CODEC_ID_AC3;
        s->codecpar->sample_rate = 44100;
        assert(AudioTranscoderAc3To48k(s, "A_AC3"));
        assert(AudioTranscoderTarget(s, "A_AC3") == ac3);
        assert(!AudioTranscoderAc3To48k(s, "A_IPCM"));
        assert(!AudioTranscoderTarget(s, "A_IPCM"));
        s->codecpar->codec_id = AV_CODEC_ID_EAC3;
        s->codecpar->sample_rate = 32000;
        assert(AudioTranscoderAc3To48k(s, "A_EAC3"));
        assert(AudioTranscoderTarget(s, "A_EAC3") == ac3);
        s->codecpar->sample_rate = 48000;
        assert(!AudioTranscoderAc3To48k(s, "A_EAC3"));
        assert(!AudioTranscoderTarget(s, "A_EAC3"));
        s->codecpar->sample_rate = 0;
        assert(!AudioTranscoderAc3To48k(s, "A_EAC3"));
        s->codecpar->codec_id = AV_CODEC_ID_AAC;
        s->codecpar->sample_rate = 44100;
        assert(!AudioTranscoderAc3To48k(s, "A_AAC"));
        {
            PlaybackHandler_t playback = {.isDash = 1};
            Context_t context = {.playback = &playback};
            unsetenv("EP3_DASH_HISI_AAC_EAC3");
            stb_type = STB_HISILICON;
            assert(!AudioTranscoderDashAAC(&context, s, "A_AAC"));
            setenv("EP3_DASH_HISI_AAC_EAC3", "1", 1);
            assert(AudioTranscoderDashAAC(&context, s, "A_AAC"));
            assert(!AudioTranscoderDashAAC(&context, s, "A_IPCM"));
            playback.isDash = 0;
            assert(!AudioTranscoderDashAAC(&context, s, "A_AAC"));
            playback.isDash = 1;
            stb_type = STB_OTHER;
            assert(!AudioTranscoderDashAAC(&context, s, "A_AAC"));
            unsetenv("EP3_DASH_HISI_AAC_EAC3");
            stb_type = STB_DREAMBOX;
        }

        s->codecpar->codec_id = AV_CODEC_ID_AC3;
        setenv("EP3_AC3_48K", "0", 1);
        assert(!AudioTranscoderAc3To48k(s, "A_AC3"));
        assert(!AudioTranscoderTarget(s, "A_AC3"));
        setenv("EP3_AC3_48K", "1", 1);
        assert(AudioTranscoderAc3To48k(s, "A_AC3"));
        unsetenv("EP3_AC3_48K");

        stb_type = STB_OTHER;
        assert(!AudioTranscoderAc3To48k(s, "A_AC3"));
        assert(!AudioTranscoderTarget(s, "A_AC3"));
        stb_type = STB_VUPLUS;
        assert(!AudioTranscoderAc3To48k(s, "A_AC3"));
        stb_type = STB_OTHER;
        avformat_free_context(av);
    }
    return 0;
}
