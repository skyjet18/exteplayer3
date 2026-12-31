/* The time of a TrueHD burst (output/bcm_ao.c): a unit that the stream has
 * early, before a loud passage, does not count as late audio. */
#include <assert.h>
#include <stdio.h>
#include "../output/bcm_ao.c"

int LinuxDvbVideoPts(unsigned long long *pts) { (void)pts; return -1; }

/* 48 kHz: 40 samples per unit. in: its time in the stream, out: when it is
 * heard, in a major sync with a restart header. */
static uint32_t unit(uint8_t *data, uint16_t in, uint16_t out, int major)
{
    const uint32_t len = 400;
    uint32_t at = 32;

    memset(data, 0, len);
    data[1] = len / 2;
    data[2] = in >> 8;
    data[3] = in & 0xFF;
    if (major)
    {
        memcpy(data + 4, "\xF8\x72\x6F\xBA", 4);
        data[20] = 2 << 4;
        data[29] = 1;               /* with an extension of 4 bytes */
        data[30] = 1 << 4;
        at += 4;
        data[at] = 0x80;            /* the first substream has an extra word */
        at += 4 + 2;
        data[at] = 0xF1;
        data[at + 1] = 0xEB;
        data[at + 2] = out >> 8;
        data[at + 3] = out & 0xFF;
    }
    return len;
}

/* from the unit "from" on they come early, in the end by so many samples */
static void check(int early, int from, int with_sync)
{
    uint8_t data[400];
    int64_t expected = 0;
    int i, bursts = 0;

    reset_burst();
    for (i = 0; i < 1200; i++)
    {
        /* half of the distance of two units, until it is reached */
        const int gain = i < from ? 0 : (i - from) * 20;
        const int before = gain < early ? gain : early;
        const uint16_t out = (uint16_t)(65000 + i * 40);
        const int major = i == 0 || (with_sync && i % 8 == 0);

        if (add_unit(data, unit(data, (uint16_t)(out - before), out, major), 90000 + i * UNIT_PTS))
        {
            /* the bursts are 20 ms apart, whatever the units do */
            if (bursts++)
                assert(burst_pts >= expected - UNIT_PTS && burst_pts <= expected + UNIT_PTS);
            else
                expected = burst_pts;
            expected += BURST_MS * 90;
        }
    }
    assert(bursts >= 40);
}

int main(void)
{
    check(0, 0, 1);
    check(3000, 400, 1);            /* 62.5 ms */
    check(3000, 400, 0);
    puts("truehd_time: ok");
    return 0;
}
