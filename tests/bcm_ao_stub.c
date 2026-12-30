/* The TrueHD output of output/bcm_ao.c for the host tests: a receiver that has
 * none. */
#include <stddef.h>
#include "bcm_ao.h"

static WriterCaps_t caps = { "bcmao", eAudio, BCM_AO_TRUEHD, 0, -1 };
Writer_t WriterAudioBcmAoTrueHD = { NULL, NULL, NULL, &caps };

int BcmAoAvailable(void) { return 0; }
void BcmAoPrepare(void) { }
void BcmAoRelease(void) { }
int BcmAoRunning(void) { return 0; }
int64_t BcmAoPts(void) { return 0; }
void BcmAoPause(int pause) { (void)pause; }
