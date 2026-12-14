#include "../sft_batch.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    enum { CAP = 0x220000 };
    static uint8_t stage[CAP];
    const size_t sizes[] = {1, 2, 3, 4, 5, 511, 512, 513, 65535, 262145, CAP - SFT_AV_MAX_PCM - 4};
    const size_t samples[] = {4, 3200, 6400, SFT_AV_MAX_PCM};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        const size_t v = sizes[i], offset = sft_av_offset(v);
        assert(sft_av_room(CAP, v));
        assert(!sft_av_room(offset + SFT_AV_MAX_PCM + 3, v));
        for (size_t j = 0; j < sizeof(samples) / sizeof(*samples); ++j) {
            const size_t a = samples[j];
            memset(stage, 0xdd, offset);
            memset(stage + offset, 0x44, a);
            const size_t total = sft_av_finish(stage, CAP, v, a);
            assert(total == offset + a + 4 && total <= CAP);
            uint32_t video = 0;
            size_t pcm = 0;
            assert(sft_av_split(stage, total, &video, &pcm));
            assert(video == v && pcm == a && stage[v - 1] == 0xdd);
            assert(stage[offset] == 0x44 && stage[offset + a - 1] == 0x44);
            assert(!sft_av_split(stage, total - 1, &video, &pcm));
            if (offset > v) {
                stage[v] = 1;
                assert(!sft_av_split(stage, total, &video, &pcm));
                stage[v] = 0;
            }
            memset(stage + total - 4, 0xff, 4);
            assert(!sft_av_split(stage, total, &video, &pcm));
        }
    }
    assert(!sft_av_room(CAP, SIZE_MAX) && !sft_av_room(3, 1));
    assert(!sft_av_finish(stage, CAP, 2, 7) && !sft_av_finish(stage, CAP, 2, 0));
    assert(!sft_av_finish(stage, CAP, 0, 4) && !sft_av_finish(stage, CAP, 1, SFT_AV_MAX_PCM + 4));
    uint32_t v = 0;
    size_t a = 0;
    memset(stage, 0, CAP);
    assert(!sft_av_split(stage, 0, &v, &a) && !sft_av_split(stage, 12, &v, &a));
    stage[CAP - 4] = 1;
    assert(!sft_av_split(stage, CAP, &v, &a));
    sft_av_probe probe = {0};
    for (int i = 0; i < 1000; ++i) assert(!sft_av_retry(&probe, 0, 0, 0));
    for (int i = 0; i < 11; ++i) assert(!sft_av_retry(&probe, 0, 1, 0));
    assert(sft_av_retry(&probe, 0, 1, 0));
    for (int i = 0; i < 10000; ++i) assert(!sft_av_retry(&probe, 0, 1, 6000));
    probe = (sft_av_probe){0};
    for (int i = 0; i < 3; ++i) assert(!sft_av_retry(&probe, 1, 1, 100));
    for (int i = 0; i < 11; ++i) assert(!sft_av_retry(&probe, 0, 1, 600));
    assert(sft_av_retry(&probe, 0, 1, 700));
    assert(!sft_av_retry(&probe, 1, 1, 800));
    for (int i = 0; i < 200; ++i) assert(!sft_av_retry(&probe, 0, 1, 5699));
    assert(sft_av_retry(&probe, 0, 1, 5700));
    puts("combined video and PCM framing and bounded retries OK");
}
