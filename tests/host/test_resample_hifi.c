// SPDX-License-Identifier: GPL-3.0-or-later
#include "resampler.h"
#include <assert.h>

#ifdef FABLE_TEST_PHASE
int phase_calls;
#endif

// Exercise many ring wraps and short output windows against the original
// planar implementation. Compare the signal as a stream across calls.
static void compare_planar(void) {
  int flags = SUBSAMPLE_INTERPOLATE | INCLUDE_LOWPASS | BLACKMAN_HARRIS;
  Resample *a = resampleFixedRatioInit(2, 28, 160, 44100, 48000, 0, flags);
  Resample *b = resampleFixedRatioInit(2, 28, 160, 44100, 48000, 0, flags);
  assert(a && b);
  float stereo[706], left[353], right[353], out[800], l[400], r[400];
  for (int j = 0; j < 200; j++) {
    for (int i = 0; i < 353; i++) {
      stereo[2 * i] = left[i] = sinf((j * 353 + i) * .19f);
      stereo[2 * i + 1] = right[i] = cosf((j * 353 + i) * .77f);
    }
    const float *in[] = {left, right};
    float *ref[] = {l, r};
    // Limit the scalar reference at exact integer boundaries where double
    // rounding can otherwise emit a frame from the next block.
    int count = ((j + 1) * 353 * 160 + 146) / 147 - (j * 353 * 160 + 146) / 147;
    ResampleResult x = resampleProcess(b, in, 353, ref, count, 0);
    int used = 0, done = 0;
    while (used < 353) {
      ResampleResult y = resampleProcessInterleaved(
          a, stereo + used * 2, 353 - used, out + done * 2, 37, 0);
      assert(y.input_used || y.output_generated);
      used += y.input_used;
      done += y.output_generated;
    }
    done +=
        resampleProcessInterleaved(a, stereo, 0, out + done * 2, 400 - done, 0)
            .output_generated;
    assert(x.output_generated == done && x.input_used == used);
    for (int i = 0; i < done; i++) {
      assert(fabsf(out[2 * i] - l[i]) < 2.e-6f);
      assert(fabsf(out[2 * i + 1] - r[i]) < 2.e-6f);
    }
  }
  resampleFree(a);
  resampleFree(b);
}

int main(void) {
  compare_planar();
#ifdef FABLE_TEST_PHASE
  assert(phase_calls >= 2000);
#endif
  for (int cycle = 0; cycle < 6; cycle++) {
    Resample *r = resampleFixedRatioInit(2, 28, 160, 44100, 48000, 0,
                                         SUBSAMPLE_INTERPOLATE |
                                             INCLUDE_LOWPASS | BLACKMAN_HARRIS);
    assert(r);
    float input[2050], out[2304];
    int total = 0, produced = 0;
    for (int k = 0; k < 50; k++) {
      int n = (int[]){352, 353, 1025, 1, 7}[k % 5];
      for (int i = 0; i < n; i++) {
        input[2 * i] = .25f * sinf(.15f * (total + i));
        input[2 * i + 1] = 0;
      }
      ResampleResult result =
          resampleProcessInterleaved(r, input, n, out, 1152, 48000. / 44100);
      assert(result.input_used == n);
      total += n;
      produced += result.output_generated;
      for (int i = 0; i < result.output_generated; i++) {
        assert(isfinite(out[2 * i]) && fabsf(out[2 * i]) < .3f);
        assert(out[2 * i + 1] == 0);
      }
    }
    assert(abs(produced - (int)(total * 48000. / 44100)) < 20);
    resampleReset(r);
    resampleFree(r);
  }
  puts("Resampler length, channel isolation and repeated allocation passed");
}
