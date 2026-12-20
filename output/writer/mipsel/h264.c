/*
 * linuxdvb output/writer handling.
 *
 * konfetti 2010 based on linuxdvb.c code from libeplayer2
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */

/* ***************************** */
/* Includes                      */
/* ***************************** */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <linux/dvb/video.h>
#include <linux/dvb/audio.h>
#include <memory.h>
#include <asm/types.h>
#include <pthread.h>
#include <errno.h>
#include <assert.h>
#include <stdint.h>
#include <poll.h>

#include "stm_ioctls.h"
#include "bcm_ioctls.h"

#include "debug.h"
#include "common.h"
#include "output.h"
#include "debug.h"
#include "misc.h"
#include "pes.h"
#include "writer.h"
#include "avcc.h"

/* ***************************** */
/* Macros/Constants              */
/* ***************************** */
#define IOVEC_SIZE 1024

/* ***************************** */
/* Types                         */
/* ***************************** */

/* ***************************** */
/* Variables                     */
/* ***************************** */
static unsigned char           Head[] = {0, 0, 0, 1};
static int                     initialHeader = 1;
static unsigned int            NalLengthBytes = 1;
static unsigned char           *CodecData     = NULL; 
static unsigned int            CodecDataLen   = 0;
static int                     avc3 = 0;
static int                     sps_pps_in_stream = 0;
static uint8_t                 *last_private_data;
static unsigned int            last_private_size;
static int                     resetPending = 0;
/* ***************************** */
/* Prototypes                    */
/* ***************************** */

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

/* The SPS and PPS of a sample as UpdateExtraData() puts them in an avcC. */
typedef struct
{
    uint32_t numSps;
    uint32_t numPps;
    uint32_t spsBytes;    /* in the avcC: a 16 bit length and the data each */
    uint32_t ppsBytes;
    uint32_t firstSpsLen;
} AvccSetSizes_t;

/* Walks the NAL units of a sample with "nalsize" byte lengths and collects
 * its SPS and PPS. With sps and pps NULL it only counts them; else they are
 * written there as avcC entries, a 16 bit length and the data each. Returns
 * -1 for NAL lengths beyond the sample and for sets an avcC cannot hold: 31
 * SPS (5 bit count), 255 PPS (8 bit count), 65535 bytes (16 bit length). */
static int32_t AvccCollectSets(const uint8_t *pData, uint32_t dataSize, int32_t nalsize,
                               AvccSetSizes_t *sizes, uint8_t *sps, uint8_t *pps)
{
    const uint8_t *d = pData;

    memset(sizes, 0, sizeof(*sizes));
    while (d + nalsize < pData + dataSize)
    {
        /* the NAL length has 1 to 4 bytes, as told by the avcC */
        uint32_t nalLen = 0;
        int32_t k;
        for (k = 0; k < nalsize; k++)
        {
            nalLen = (nalLen << 8) | d[k];
        }
        if (nalLen > (uint32_t)(pData + dataSize - d - nalsize))
        {
            h264_err("NAL length %u beyond the packet\n", nalLen);
            return -1;
        }

        /* an empty NAL has no type, the byte belongs to the next length */
        uint8_t nalType = nalLen ? d[nalsize] & 0x1f : 0;
        if (nalType == 7 || nalType == 8)
        {
            int isSps = nalType == 7;
            uint32_t *num = isSps ? &sizes->numSps : &sizes->numPps;
            uint32_t *bytes = isSps ? &sizes->spsBytes : &sizes->ppsBytes;
            uint8_t *out = isSps ? sps : pps;

            if (*num == (isSps ? 31u : 255u) || nalLen > 0xffff)
            {
                h264_err("%s %u of %u bytes does not fit an avcC\n", isSps ? "SPS" : "PPS", *num + 1, nalLen);
                return -1;
            }
            if (out)
            {
                out += *bytes;
                out[0] = (uint8_t)(nalLen >> 8);
                out[1] = (uint8_t)nalLen;
                memcpy(out + 2, d + nalsize, nalLen);
            }
            if (isSps && !*num)
            {
                sizes->firstSpsLen = nalLen;
            }
            *bytes += 2 + nalLen;
            *num += 1;
            h264_printf(10, "%s len[%u]...\n", isSps ? "SPS" : "PPS", nalLen);
        }
        d += nalsize + nalLen;
    }
    return 0;
}

/* Builds an avcC from the SPS and PPS of a sample, for streams whose avcC
 * has no usable sets. The new avcC is sized from the sets, they are not
 * limited to a fixed buffer.
 * Please see: https://bugzilla.mozilla.org/show_bug.cgi?id=1105771 */
static int32_t UpdateExtraData(uint8_t **ppExtraData, uint32_t *pExtraDataSize, uint8_t *pData, uint32_t dataSize)
{
    uint8_t *aExtraData = *ppExtraData;
    AvccSetSizes_t sizes;
    int32_t nalsize;
    uint32_t size;

    if (*pExtraDataSize < 5 || aExtraData[0] != 1 || !pData)
    {
        // Not AVCC or nothing to update with.
        return -1;
    }
    nalsize = (aExtraData[4] & 3) + 1;

    /* profile and level are taken from the first SPS */
    if (AvccCollectSets(pData, dataSize, nalsize, &sizes, NULL, NULL) ||
        !sizes.numSps || sizes.firstSpsLen < 4)
    {
        return -1;
    }

    size = 7 + sizes.spsBytes + sizes.ppsBytes;
    aExtraData = malloc(size);
    if (!aExtraData)
    {
        h264_err("allocating codec data failed\n");
        return -1;
    }
    /* the same sample again: the same sets, now written in place */
    AvccCollectSets(pData, dataSize, nalsize, &sizes, aExtraData + 6, aExtraData + 7 + sizes.spsBytes);

    aExtraData[0] = 0x1;                       // version
    aExtraData[1] = aExtraData[6 + 3];         // profile, behind the length and NAL header of the first SPS
    aExtraData[2] = aExtraData[6 + 4];         // profile compat
    aExtraData[3] = aExtraData[6 + 5];         // level
    aExtraData[4] = 0xfc | (nalsize - 1);      // nal size - 1
    aExtraData[5] = 0xe0 | sizes.numSps;
    aExtraData[6 + sizes.spsBytes] = (uint8_t)sizes.numPps;

    h264_printf(10, "aExtraData len[%u]...\n", size);
    *ppExtraData = aExtraData;
    *pExtraDataSize = size;
    return 0;
}

/* The level limit of 4.1 was written for MIPS Broadcom decoders and gave
 * artefacts at 1080p50/60 on ARM boxes: only MIPS builds apply it.
 * EP3_H264_LEVEL41=1 forces it on, =0 off, on any CPU. A build can set its
 * own default with -DH264_LEVEL41_DEFAULT=0|1. */
#ifndef H264_LEVEL41_DEFAULT
#if defined(__mips__) || defined(__mips)
#define H264_LEVEL41_DEFAULT 1
#else
#define H264_LEVEL41_DEFAULT 0
#endif
#endif

static int LimitSpsLevelWanted(void)
{
    static int wanted = -1;
    if (wanted < 0)
    {
        const char *env = getenv("EP3_H264_LEVEL41");
        if (env && env[0])
        {
            wanted = env[0] != '0';
        }
        else
        {
            wanted = H264_LEVEL41_DEFAULT;
        }
    }
    return wanted;
}

/* Streams marked level 5.2 or 6.x even at 720p get no picture from the
 * decoder of an ARM Broadcom box (Vu+ Uno 4K SE: 5.2 and 6.0 stay black,
 * the same clip as 5.1 plays). Levels above 5.1 are written as 5.1 on any
 * CPU: 5.2 has the same frame buffer size (MaxDpbMbs) as 5.1, only more
 * throughput, and 6.x is beyond every receiver decoder. */
#define SPS_LEVEL_DECODER_MAX 51

/* The level to write instead of "level", or -1 when it stays. */
static int SpsLevelLimit(uint8_t level)
{
    if (level > 0x29 && LimitSpsLevelWanted())
    {
        return 0x29;
    }
    if (level > SPS_LEVEL_DECODER_MAX)
    {
        return SPS_LEVEL_DECODER_MAX;
    }
    return -1;
}

/* Log the level of a SPS from avcC and limit it where wanted, see
 * SpsLevelLimit(). */
static void LimitSpsLevel(unsigned char *sps, unsigned int len)
{
    static const uint8_t profile_num[] = { 66, 77, 88, 100 };
    static const char *const profile_str[] = { "baseline", "main", "extended", "high" };
    unsigned int i;

    if (len <= 3 || (sps[0] & 0x1f) != 7)
    {
        return;
    }
    for (i = 0; i < 4; ++i)
    {
        if (sps[1] == profile_num[i])
        {
            uint8_t level_org = sps[3];
            int level = SpsLevelLimit(level_org);
            if (level >= 0)
            {
                h264_printf(10, "H264 %s profile@%d.%d patched down to %d.%d!", profile_str[i],
                            level_org / 10, level_org % 10, level / 10, level % 10);
                sps[3] = (unsigned char)level;
            }
            else
            {
                h264_printf(10, "H264 %s profile@%d.%d", profile_str[i], level_org / 10 , level_org % 10);
            }
            return;
        }
    }
}

/* High profile streams of some live encoders set constraint_set4_flag and
 * constraint_set5_flag (constraint byte 0x0C, "Constrained High"). The
 * Broadcom decoders show no picture with them, the same stream with the two
 * flags cleared plays. The flags only tell that the stream keeps limits it
 * keeps anyway (frame_mbs_only, no B slices), so clearing them does not
 * change the decoding. EP3_H264_CONSTRAINED_HIGH=0 keeps them; a build can
 * set its own default with -DH264_CONSTRAINED_HIGH_DEFAULT=0|1. */
#ifndef H264_CONSTRAINED_HIGH_DEFAULT
#define H264_CONSTRAINED_HIGH_DEFAULT 1
#endif

#define SPS_CONSTRAINT_SET45 0x0c

/* room for the patched constraint and level bytes of the parameter sets in
 * a packet, two for each of up to 32 SPS */
#define CONSTRAINT_BYTES_MAX (2 * 32)

static int ConstrainedHighLogged;

static int ClearConstrainedHighWanted(void)
{
    static int wanted = -1;
    if (wanted < 0)
    {
        const char *env = getenv("EP3_H264_CONSTRAINED_HIGH");
        if (env && env[0])
        {
            wanted = env[0] != '0';
        }
        else
        {
            wanted = H264_CONSTRAINED_HIGH_DEFAULT;
        }
    }
    return wanted;
}

/* The constraint byte to write for the SPS NAL unit "sps" (NAL header
 * first) of "len" bytes, or -1 when it stays as it is. Only the High
 * profiles (100 High, 110 High 10, 122 High 4:2:2, 244 High 4:4:4
 * Predictive) lose constraint_set4/5; constraint_set3 (the intra profiles)
 * and the MVC and other profiles are left alone.
 * NAL header and profile_idc are not 0, so no emulation prevention byte can
 * stand at the constraint byte or the level byte: both are the RBSP bytes.
 * With level_idc not 0 behind it, a cleared constraint byte cannot form a
 * 00 00 that would need one either. */
static int SpsConstraintByte(const uint8_t *sps, unsigned int len)
{
    if (len < 4 || (sps[0] & 0x1f) != 7 || !(sps[2] & SPS_CONSTRAINT_SET45) || !sps[3])
    {
        return -1;
    }
    switch (sps[1])
    {
    case 100:
    case 110:
    case 122:
    case 244:
        break;
    default:
        return -1;
    }
    if (!ClearConstrainedHighWanted())
    {
        return -1;
    }
    if (!ConstrainedHighLogged)
    {
        ConstrainedHighLogged = 1;
        h264_printf(10, "H264 profile %d: constraint_set4/5 cleared (0x%02x -> 0x%02x)\n",
                    sps[1], sps[2], sps[2] & ~SPS_CONSTRAINT_SET45);
    }
    return sps[2] & ~SPS_CONSTRAINT_SET45;
}

/* The level byte to write for the SPS NAL unit "sps" of "len" bytes, or -1
 * when it stays as it is: the limit of SpsLevelLimit() for the SPS of the
 * stream (in-band, Annex B), without its log line for every SPS. */
static int SpsLevelByte(const uint8_t *sps, unsigned int len)
{
    if (len < 4 || (sps[0] & 0x1f) != 7)
    {
        return -1;
    }
    switch (sps[1])
    {
    case 66:
    case 77:
    case 88:
    case 100:
        return SpsLevelLimit(sps[3]);
    default:
        return -1;
    }
}

/* Patched constraint and level bytes of the parameter sets inside a packet.
 * The packet is not changed (its data can be shared with other references):
 * the iovec takes the two bytes from here instead. */
typedef struct
{
    uint8_t      byte[CONSTRAINT_BYTES_MAX];
    unsigned int count;
} ConstraintBytes_t;

/* The constraint byte and the level byte to write for a SPS, see
 * SpsConstraintByte() and SpsLevelByte(), into the next two bytes of
 * "bytes": 0 when both stay as they are or there is no room. Both are
 * RBSP bytes (see SpsConstraintByte()), and a limited level is not 0. */
static int SpsPatch(const uint8_t *sps, unsigned int len, ConstraintBytes_t *bytes)
{
    int constraint;
    int level;
    if (bytes->count + 2 > CONSTRAINT_BYTES_MAX)
    {
        return 0;
    }
    constraint = SpsConstraintByte(sps, len);
    level = SpsLevelByte(sps, len);
    if (constraint < 0 && level < 0)
    {
        return 0;
    }
    bytes->byte[bytes->count] = constraint >= 0 ? (uint8_t)constraint : sps[2];
    bytes->byte[bytes->count + 1] = level >= 0 ? (uint8_t)level : sps[3];
    return 1;
}

/* Adds the NAL unit "nal" of "len" bytes to the iovec, a SPS whose
 * constraint or level byte is patched in three parts when "room" has them. */
static int AddNal(struct iovec *iov, int ic, int room, uint8_t *nal, uint32_t len, ConstraintBytes_t *bytes)
{
    if (room >= 3 && SpsPatch(nal, len, bytes))
    {
        iov[ic].iov_base = nal;
        iov[ic++].iov_len = 2;
        iov[ic].iov_base = &bytes->byte[bytes->count];
        iov[ic++].iov_len = 2;
        bytes->count += 2;
        iov[ic].iov_base = nal + 4;
        iov[ic++].iov_len = len - 4;
        return ic;
    }
    iov[ic].iov_base = nal;
    iov[ic++].iov_len = len;
    return ic;
}

/* Adds the Annex B data "buf" to the iovec. Each SPS in front of the first
 * slice whose constraint or level byte is patched splits it around these
 * two bytes; at most "room" entries are used. */
static int AddAnnexB(struct iovec *iov, int ic, int room, uint8_t *buf, uint32_t len, ConstraintBytes_t *bytes)
{
    uint32_t start = 0;
    uint32_t i;

    for (i = 0; room >= 3 && len >= 4 && i < len - 3; i++)
    {
        if (buf[i] || buf[i + 1] || buf[i + 2] != 1)
        {
            continue;
        }
        uint32_t nal = i + 3;
        uint8_t type = buf[nal] & 0x1f;
        if (type >= 1 && type <= 5)
        {
            /* slice data: the parameter sets are in front of it */
            break;
        }
        if (SpsPatch(buf + nal, len - nal, bytes))
        {
            iov[ic].iov_base = buf + start;
            iov[ic++].iov_len = nal + 2 - start;
            iov[ic].iov_base = &bytes->byte[bytes->count];
            iov[ic++].iov_len = 2;
            bytes->count += 2;
            room -= 2;
            start = nal + 4;
            i = start - 1;
        }
    }
    if (start < len)
    {
        iov[ic].iov_base = buf + start;
        iov[ic++].iov_len = len - start;
    }
    return ic;
}

static int32_t PreparCodecData(unsigned char *data, unsigned int cd_len, unsigned int *NalLength)
{
    unsigned char *tmp;
    AnnexBSets_t sets = {0};
    unsigned int num_sps = 0;
    unsigned int num_pps = 0;
    unsigned int i;
    int length_size;

    h264_printf(10, "H264 check codec data..!\n");
    if (!data)
    {
        *NalLength = 0;
        return -100;
    }
    h264_printf(10, "H264 have codec data..!\n");
    if (cd_len <= 7)
    {
        h264_printf(10, "codec_data too short(1)");
        return -1;
    }
    if (data[0] != 1)
    {
        h264_printf(10, "wrong avcC version %d!", data[0]);
        return -100;
    }

    /* Pass on all SPS and all PPS from avcC, not only the first ones.
     * Some live streams use a second PPS (e.g. weighted bi-prediction
     * for B slices) and never repeat it in-band. Each set goes once and
     * without trailing zeros: replay clips have SPS and PPS twice in
     * the avcC, one PPS with a zero byte at its end, and the decoders
     * of the boxes showed no picture with them. The buffer is sized from
     * the avcC: a PPS with a slice group map alone can take some KB, and
     * a fixed buffer dropped all codec data then. */
    sets.size = AvccAnnexBSize(cd_len);
    tmp = sets.size ? malloc(sets.size) : NULL;
    if (!tmp)
    {
        h264_err("allocating codec data failed\n");
        return -1;
    }
    sets.buf = tmp;
    length_size = AvccToAnnexB(data, cd_len, &sets, &num_sps, &num_pps);
    if (!length_size)
    {
        h264_printf(10, "codec_data without usable SPS/PPS (%u SPS, %u PPS)", num_sps, num_pps);
        free(tmp);
        return -2;
    }
    for (i = 0; i < sets.count; i++)
    {
        if ((tmp[sets.at[i]] & 0x1f) == 7)
        {
            /* tmp is a copy, the avcC of the stream stays as it is */
            int byte = SpsConstraintByte(tmp + sets.at[i], sets.length[i]);
            if (byte >= 0)
            {
                tmp[sets.at[i] + 2] = (uint8_t)byte;
            }
            LimitSpsLevel(tmp + sets.at[i], sets.length[i]);
        }
    }

    CodecData = tmp;
    CodecDataLen = sets.len;
    *NalLength = length_size;
    h264_printf(10, "H264 codec data: %u SPS, %u PPS, %u bytes", num_sps, num_pps, sets.len);
    return 0;
}

/* reset() is called from the command thread while the demuxer thread can be
 * inside writeData(), blocked in the write with CodecData in its iovec. The
 * state and the buffers therefore belong to writeData() alone: reset() only
 * leaves a request and the next writeData() starts over. */
static int reset()
{
    __atomic_store_n(&resetPending, 1, __ATOMIC_RELEASE);
    return 0;
}

static int writeData(void* _call)
{
    WriterAVCallData_t* call = (WriterAVCallData_t*) _call;

    unsigned char           PesHeader[PES_MAX_HEADER_SIZE];
    unsigned long long int  VideoPts;
    unsigned int            TimeDelta;
    unsigned int            TimeScale;
    int                     len = 0;
    int ic = 0;
    struct iovec iov[IOVEC_SIZE];
    ConstraintBytes_t constraintBytes;
    constraintBytes.count = 0;
    h264_printf(20, "\n");

    if (call == NULL)
    {
        h264_err("call data is NULL...\n");
        return 0;
    }

    TimeDelta = call->FrameRate;
    TimeScale = call->FrameScale;
    VideoPts  = call->Pts;
    
    h264_printf(20, "VideoPts %llu - %u %u\n", call->Pts, TimeDelta, TimeScale);

    if ((call->data == NULL) || (call->len == 0))
    {
        h264_err("NULL Data. ignoring...\n");
        return 0;
    }

    if (call->fd < 0)
    {
        h264_err("file pointer < 0. ignoring ...\n");
        return 0;
    }

    if (__atomic_exchange_n(&resetPending, 0, __ATOMIC_ACQ_REL))
    {
        /* CodecData is rebuilt below, last_private_data stays valid */
        initialHeader = 1;
        avc3 = 0;
        sps_pps_in_stream = 0;
        ConstrainedHighLogged = 0;
    }

    if (call->private_data && call->private_size &&
        (last_private_size != call->private_size ||
         memcmp(last_private_data, call->private_data, call->private_size)))
    {
        uint8_t *copy = malloc(call->private_size);
        if (!copy)
        {
            h264_err("allocating codec data failed\n");
            return -1;
        }
        memcpy(copy, call->private_data, call->private_size);
        free(last_private_data);
        last_private_data = copy;
        last_private_size = call->private_size;
        initialHeader = 1;
        avc3 = 0;
        sps_pps_in_stream = 0;
    }

    /* AnnexA */
    if( !avc3 && ((NULL != call->private_data && 1 < call->private_size && 0 == call->private_data[0]) ||
        (call->len > 3) && ((call->data[0] == 0x00 && call->data[1] == 0x00 && call->data[2] == 0x00 && call->data[3] == 0x01) ||
        (call->data[0] == 0xff && call->data[1] == 0xff && call->data[2] == 0xff && call->data[3] == 0xff))))
    {
        uint32_t i = 0;
        uint8_t InsertPrivData = !sps_pps_in_stream;
        uint32_t PacketLength = 0;
        uint32_t FakeStartCode = (call->Version << 8) | PES_VERSION_FAKE_START_CODE;
        iov[ic++].iov_base = PesHeader;
        
        while (InsertPrivData && i < 36 && (call->len - i) > 5)
        {
            if ( (call->data[i] == 0x00 && call->data[i+1] == 0x00 && call->data[i+2] == 0x00 && call->data[i+3] == 0x01 && (call->data[i+4] == 0x67 || call->data[i+4] == 0x68)) )
            {
                InsertPrivData = 0;
                sps_pps_in_stream = 1;
            }
            i += 1;
        }
        
        if (InsertPrivData && call->private_data && call->private_size > 0 && initialHeader)
        {
            initialHeader = 0;
            ic = AddAnnexB(iov, ic, (IOVEC_SIZE - 1) / 2, call->private_data, call->private_size, &constraintBytes);
            PacketLength     += call->private_size;
        }

        ic = AddAnnexB(iov, ic, IOVEC_SIZE - ic, call->data, call->len, &constraintBytes);
        PacketLength     += call->len;
        
#ifdef HAVE_DREAMNEXTGEN
        /* The AML DVB-API video device takes raw Annex-B ES, without PES. */
        iov[0].iov_len = 0;
#else
        iov[0].iov_len = InsertPesHeaderWithDts(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, call->Dts, FakeStartCode);
#endif
        
        return call->WriteV(call->fd, iov, ic);
    }
    else if (!call->private_data || call->private_size < 7 || 1 != call->private_data[0])
    {
        h264_err("No valid private data available! [%d]\n", (int)call->private_size);
        return 0;
    }

    uint32_t PacketLength = 0;
    
    ic = 0;
    iov[ic++].iov_base = PesHeader;
    
    if (!avc3 && initialHeader)
    {
        if (CodecData)
        {
            free(CodecData);
            CodecData = NULL;
        }
        
        uint8_t  *private_data = call->private_data;
        uint32_t  private_size = call->private_size;
    
        if ( PreparCodecData(private_data, private_size, &NalLengthBytes))
        {
            UpdateExtraData(&private_data, &private_size, call->data, call->len);
            PreparCodecData(private_data, private_size, &NalLengthBytes);
        }
        
        if (private_data != call->private_data)
        {
            /* the packet had no parameter sets: look again in the next one */
            if (CodecData != NULL)
            {
                avc3 = 1;
            }
            free(private_data);
            private_data = NULL;
        }
        
        /* stream has its own SPS/PPS: do not prepend avcC ones, they can differ
         * (re-cut TV recordings) and break the picture */
        if (!sps_pps_in_stream && NalLengthBytes >= 1 && NalLengthBytes <= 4)
        {
            uint32_t p = 0;
            while (p + NalLengthBytes < (uint32_t)call->len)
            {
                uint32_t nl = 0, k;
                for (k = 0; k < NalLengthBytes; k++) nl = (nl << 8) | call->data[p + k];
                /* an empty NAL has no type, the byte belongs to the next length */
                if (nl == 0) { p += NalLengthBytes; continue; }
                uint8_t t = call->data[p + NalLengthBytes] & 0x1f;
                if (t == 7 || t == 8) { sps_pps_in_stream = 1; break; }
                /* corrupt NAL length */
                if (nl > (uint32_t)call->len - p - NalLengthBytes) break;
                p += NalLengthBytes + nl;
            }
        }

        if (CodecData != NULL && !sps_pps_in_stream)
        {
            iov[ic].iov_base  = CodecData;
            iov[ic++].iov_len = CodecDataLen;
            PacketLength     += CodecDataLen;
            initialHeader = 0;
        }
    }

    if (CodecData != NULL)
    {
        uint32_t pos = 0;
        do
        {
            if (ic + 2 > IOVEC_SIZE)
            {
                h264_err(">> Drop data due to ic overflow\n");
                return -1;
            }
            
            uint32_t pack_len = 0;
            uint32_t i = 0;
            if (call->len - pos < NalLengthBytes)
            {
                h264_err("packet too short for a NAL length [%u]\n", call->len);
                break;
            }
            for (i = 0; i < NalLengthBytes; i++, pos++)
            {
                pack_len <<= 8;
                pack_len += call->data[pos];
            }
            
            if ( pack_len > call->len - pos )
            {
                pack_len = call->len - pos;
            }

            /* parameter sets of the stream without trailing zeros, see
             * PreparCodecData() */
            uint32_t nal_len = pack_len;
            if (pack_len && ((call->data[pos] & 0x1f) == 7 || (call->data[pos] & 0x1f) == 8))
            {
                nal_len = NalTrim(call->data + pos, pack_len);
            }
            /* an empty NAL would be a start code without a NAL unit */
            if (!nal_len)
            {
                pos += pack_len;
                continue;
            }
            
            iov[ic].iov_base  = Head;
            iov[ic++].iov_len = sizeof(Head);
            PacketLength += sizeof(Head);
            
            ic = AddNal(iov, ic, IOVEC_SIZE - ic, call->data + pos, nal_len, &constraintBytes);
            PacketLength     += nal_len;
    
            pos += pack_len;
            
        } while ((pos + NalLengthBytes) < call->len);
        
        h264_printf (10, "<<<< PacketLength [%u]\n", PacketLength);
#ifdef HAVE_DREAMNEXTGEN
        /* The AML DVB-API video device takes raw Annex-B ES, without PES. */
        iov[0].iov_len = 0;
#else
        iov[0].iov_len = InsertPesHeaderWithDts(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, call->Dts, 0);
#endif
        
        len = call->WriteV(call->fd, iov, ic);
        PacketLength += iov[0].iov_len;
        if (PacketLength != len)
        {
            h264_err("<<<< not all data have been written [%d/%u]\n", len, PacketLength);
        }
    }

    h264_printf (10, "< len %d\n", len);
    return len;
}

static int writeReverseData(void* _call)
{
    return 0;
}
/* ***************************** */
/* Writer  Definition            */
/* ***************************** */

static WriterCaps_t caps = {
    "h264",
    eVideo,
    "V_MPEG4/ISO/AVC",
    VIDEO_ENCODING_H264,
    STREAMTYPE_MPEG4_H264,
    CT_H264
};

struct Writer_s WriterVideoH264 = {
    &reset,
    &writeData,
    &writeReverseData,
    &caps
};
