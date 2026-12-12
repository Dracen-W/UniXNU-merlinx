// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared ABI between MerlinxAudio kernel service (MT6768 AFE + CS35L41 / MT6358)
// and MerlinxAudio.driver CoreAudio AudioServerPlugIn.
#ifndef MERLINX_AUDIO_ABI_H
#define MERLINX_AUDIO_ABI_H

#include <stdint.h>

#define MERLINX_AUDIO_SERVICE_NAME      "MerlinxAudioService"
#define MERLINX_AUDIO_SHM_MAGIC         0x4D584155U /* "MXAU" */
#define MERLINX_AUDIO_SHM_VERSION       1U

#define MERLINX_AUDIO_SAMPLE_RATE       48000U
#define MERLINX_AUDIO_CHANNELS          2U
#define MERLINX_AUDIO_BYTES_PER_FRAME   4U          /* S16LE stereo */
#define MERLINX_AUDIO_RING_OFFSET       0x1000U     /* Page 1..8 = 32 KB DMA ring */
#define MERLINX_AUDIO_RING_FRAMES       8192U       /* 170.67 ms @ 48 kHz */
#define MERLINX_AUDIO_RING_BYTES        (MERLINX_AUDIO_RING_FRAMES * MERLINX_AUDIO_BYTES_PER_FRAME)
#define MERLINX_AUDIO_SHM_TOTAL_BYTES   0x10000U    /* 64 KB physically contiguous */

/* IOUserClient externalMethod selectors */
enum {
    MERLINX_AUDIO_SEL_START        = 0, /* in: [sample_rate, route_mask] */
    MERLINX_AUDIO_SEL_STOP         = 1, /* in: none */
    MERLINX_AUDIO_SEL_SET_VOLUME   = 2, /* in: [volume_q16 (0..65536), muted (0/1)] */
    MERLINX_AUDIO_SEL_GET_POSITION = 3, /* out: [hw_frame_pos, host_time_ticks, running, hw_flags] */
    MERLINX_AUDIO_SEL_LOG_UNKNOWN  = 4, /* in: [obj, selector, scope, op] */
};

/* Route bitmask */
#define MERLINX_AUDIO_ROUTE_SPEAKER     (1U << 0)   /* I2S3 -> CS35L41 */
#define MERLINX_AUDIO_ROUTE_HEADPHONE   (1U << 1)   /* ADDA -> MT6358 */

/* Hardware status flags */
#define MERLINX_AUDIO_HW_AFE_ACTIVE     (1U << 0)
#define MERLINX_AUDIO_HW_CS35L41_OK     (1U << 1)
#define MERLINX_AUDIO_HW_MT6358_OK      (1U << 2)
#define MERLINX_AUDIO_HW_DISABLED       (1U << 3)

struct MerlinxAudioSharedHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t ring_offset;
    uint32_t ring_frames;
    uint32_t ring_bytes;
    uint32_t running;
    uint32_t volume_q16;       /* 0..65536 (65536 = 0 dB) */
    uint32_t muted;            /* 0 = unmuted, 1 = muted */
    uint32_t route_mask;
    uint32_t hw_flags;
    uint32_t cs35l41_devid;
    uint32_t cs35l41_revid;
    uint32_t afe_dl1_base;
    uint32_t afe_dl1_cur;
    uint64_t hw_frame_pos;     /* Monotonic hardware frames played since Start */
    uint64_t write_frame_pos;  /* Latest sample frame written by plugin */
    uint64_t start_host_time;  /* mach_absolute_time() when Start executed */
    uint64_t last_host_time;   /* mach_absolute_time() of last GetPosition */
};

#endif /* MERLINX_AUDIO_ABI_H */
