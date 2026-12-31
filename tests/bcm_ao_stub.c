/* The TrueHD output of output/bcm_ao.c for the host tests: a receiver that has
 * none. */
#include <stddef.h>
#include "bcm_ao.h"

static WriterCaps_t caps = { "bcmao", eAudio, BCM_AO_TRUEHD, 0, -1 };
Writer_t WriterAudioBcmAoTrueHD = { NULL, NULL, NULL, &caps };

int BcmAoAvailable(void) { return 0; }
void BcmAoPrepare(void) { }
/* a test can have it running, and is told when it is given back */
int bcm_ao_stub_running;
void (*bcm_ao_stub_released)(void);
void BcmAoRelease(void)
{
    if (bcm_ao_stub_running && bcm_ao_stub_released)
        bcm_ao_stub_released();
    bcm_ao_stub_running = 0;
}
int BcmAoRunning(void) { return bcm_ao_stub_running; }
int64_t BcmAoPts(void) { return 0; }
void BcmAoPause(int pause) { (void)pause; }
