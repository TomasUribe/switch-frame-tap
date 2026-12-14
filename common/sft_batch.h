/* Optional SFTR v2 USB payload. Keep video at offset zero so a receiver
 * can feed libavcodec without moving it. Audio begins on a 4-byte boundary.
 * Wire order: H.264 | 0..3 zero bytes | 48 kHz stereo s16le | video length LE32.
 * Do not set the old video flag until the audio and trailer are removed. */
#ifndef SFT_BATCH_H
#define SFT_BATCH_H
#include <stddef.h>
#include <stdint.h>

#define SFT_FLAG_AV 512u
#define SFT_AV_MAX_PCM 32768u

/* Reader-local state, reset on connection. A request can land during the
 * previous session's last, blocked transfer. If that session then revokes
 * the capability, re-advertise it once on the new stream. Legacy consoles
 * must not get an endless succession of expensive keyframe requests. */
typedef struct {
    unsigned separate;
    uint64_t retry_after_ms;
    int retried;
} sft_av_probe;

static inline int sft_av_retry(sft_av_probe *probe, int combined, int has_pcm, uint64_t now_ms)
{
    if (combined) {
        probe->separate = 0;
        probe->retried = 0;
    } else if (has_pcm && !probe->retried) {
        /* A large keyframe can legitimately carry its audio separately.
         * Silent frames carry no information about the negotiation. */
        if (probe->separate < 12) ++probe->separate;
        if (probe->separate == 12 && now_ms >= probe->retry_after_ms) {
            probe->retried = 1;
            probe->retry_after_ms = now_ms + 5000;
            return 1;
        }
    }
    return 0;
}

static inline size_t sft_av_offset(size_t video)
{
    /* Call only after validating video against the stage / receiver limit. */
    return (video + 3u) & ~(size_t)3u;
}

/* Keep the original audio packet if even a full block would not fit.
 * Decide this before consuming samples from the ring. */
static inline int sft_av_room(size_t capacity, size_t video)
{
    return video && capacity >= SFT_AV_MAX_PCM + 4u &&
           video <= capacity - (SFT_AV_MAX_PCM + 4u) &&
           sft_av_offset(video) <= capacity - (SFT_AV_MAX_PCM + 4u);
}

static inline size_t sft_av_finish(uint8_t *p, size_t capacity, size_t video, size_t pcm)
{
    if (!pcm || pcm > SFT_AV_MAX_PCM || (pcm & 3) || video > UINT32_MAX ||
        !sft_av_room(capacity, video)) return 0;
    const size_t offset = sft_av_offset(video);
    for (size_t i = video; i < offset; ++i) p[i] = 0;
    for (unsigned i = 0; i < 4; ++i) p[offset + pcm + i] = (uint8_t)(video >> (8 * i));
    return offset + pcm + 4;
}

static inline int sft_av_split(const uint8_t *p, size_t n, uint32_t *video, size_t *pcm)
{
    if (n < 12 || n > UINT32_MAX || (n & 3)) return 0;
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= (uint32_t)p[n - 4 + i] << (i * 8);
    if (!v || v > n - 8) return 0;
    const size_t offset = sft_av_offset(v);
    const size_t audio = n - 4 - offset;
    if (!audio || audio > SFT_AV_MAX_PCM) return 0;
    for (size_t i = v; i < offset; ++i) if (p[i]) return 0;
    *video = v;
    *pcm = audio;
    return 1;
}
#endif
