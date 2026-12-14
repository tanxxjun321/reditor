/* AUHAL ring regression test. Includes the implementation to invoke the real
 * CoreAudio render callback with a synthetic buffer, without opening a device. */
#include "../gplfree/au_output.c"
#include <stdlib.h>
#include <string.h>

static int render(float *out, UInt32 frames) {
    memset(out, 0x7f, (size_t) frames * AU_CH * sizeof(float));
    AudioBufferList list = { 1, {{ AU_CH, frames * AU_CH * sizeof(float), out }} };
    return (int) render_cb(NULL, NULL, NULL, 0, frames, &list);
}

int main(void) {
    float *input = (float *) malloc((size_t) RING_FRAMES * AU_CH * sizeof(float));
    float out[64 * AU_CH];
    if (!input) return 2;
    for (unsigned i = 0; i < RING_FRAMES; i++) {
        input[i * AU_CH] = (float) i;
        input[i * AU_CH + 1] = -(float) i;
    }

    au_output_write(input, AU_PREFILL_FRAMES - 1);
    render(out, 16);
    for (unsigned i = 0; i < 16 * AU_CH; i++) {
        if (out[i] != 0.0f) {
            fprintf(stderr, "FAIL: ring played before its prefill target\n");
            return 1;
        }
    }

    au_output_write(input + (AU_PREFILL_FRAMES - 1) * AU_CH, 1);
    render(out, 16);
    if (out[0] != 0.0f || out[2] != 1.0f || out[4] != 2.0f) {
        fprintf(stderr, "FAIL: ring did not start from the first buffered sample\n");
        return 1;
    }

    au_output_reset();
    au_output_write(input, RING_FRAMES - 1);
    au_output_write(input, 100);

    unsigned long long underruns, underrun_frames, overruns, dropped, resets;
    unsigned buffered;
    au_output_get_stats(&underruns, &underrun_frames, &overruns,
                        &dropped, &resets, &buffered);
    unsigned expected_dropped = (RING_FRAMES - 1) + 100 - AU_PREFILL_FRAMES;
    if (overruns != 1 || dropped != expected_dropped || buffered != AU_PREFILL_FRAMES) {
        fprintf(stderr, "FAIL: overflow did not restore the target buffer level "
                        "(buffered=%u, dropped=%llu, expected=%u)\n",
                buffered, dropped, expected_dropped);
        return 1;
    }

    render(out, 16);
    if (out[0] != (float) expected_dropped || out[2] != (float) (expected_dropped + 1)) {
        fprintf(stderr, "FAIL: overflow resumed from the wrong audio position\n");
        return 1;
    }

    au_output_reset();
    au_output_get_stats(NULL, NULL, NULL, NULL, NULL, &buffered);
    if (buffered != 0) {
        fprintf(stderr, "FAIL: reset left stale audio buffered\n");
        return 1;
    }

    free(input);
    return 0;
}
