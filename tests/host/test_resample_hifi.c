// SPDX-License-Identifier: GPL-3.0-or-later
#include "resampler.h"
#include <assert.h>

int main(void) {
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
