// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_FABLE_HIFI) && defined(__XTENSA__)
#define FABLE_PIE 1
// PIE handles the stereo shuffles. The S3 FPU is scalar, so the actual
// coefficients and accumulators stay in float, never reduced to Q15.
extern bool fable_pie_ready;
static inline void split_four(const float *src, float *left, float *right) {
  __asm__ volatile("ee.vld.128.ip q0, %0, 16\n"
                   "ee.vld.128.ip q1, %0, 16\n"
                   "ee.vunzip.32 q0, q1\n"
                   "ee.vst.128.ip q0, %1, 16\n"
                   "ee.vst.128.ip q1, %2, 16\n"
                   : "+&a"(src), "+&a"(left), "+&a"(right)::"memory");
}
static inline void join_four(const float *left, const float *right, float *dst) {
  __asm__ volatile("ee.vld.128.ip q0, %0, 16\n"
                   "ee.vld.128.ip q1, %1, 16\n"
                   "ee.vzip.32 q0, q1\n"
                   "ee.vst.128.ip q0, %2, 16\n"
                   "ee.vst.128.ip q1, %2, 16\n"
                   : "+&a"(left), "+&a"(right), "+&a"(dst)::"memory");
}
static inline bool stereo_lanes_test(void) {
  _Alignas(16) float src[8] = {1, 2, 3, 4, 5, 6, 7, 8}, l[4] = {0}, r[4] = {0};
  split_four(src, l, r);
  for (int i = 0; i < 4; i++)
    if (l[i] != src[2 * i] || r[i] != src[2 * i + 1])
      return false;
  _Alignas(16) float dst[8] = {0};
  join_four(l, r, dst);
  for (int i = 0; i < 8; i++)
    if (dst[i] != src[i])
      return false;
  return true;
}
#endif
