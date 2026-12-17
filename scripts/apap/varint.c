// SPDX-License-Identifier: GPL-3.0-or-later
// macOS only: print APAP varint vectors from the system AirPlaySupport.
// Build: cc -o varint varint.c

#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
typedef int (*wcb)(const void *, size_t, void *);
typedef int (*enc_t)(uint64_t, wcb, void *);
typedef int (*dec_t)(int (*)(void *, size_t, void *), void *, uint64_t *);
static uint8_t buf[32];
static size_t n;
static int w(const void *p, size_t l, void *c) {
  memcpy(buf + n, p, l);
  n += l;
  return 0;
}
static size_t rp;
static int r(void *p, size_t l, void *c) {
  memcpy(p, buf + rp, l);
  rp += l;
  return 0;
}
int main(void) {
  void *h = dlopen("/System/Library/PrivateFrameworks/AirPlaySupport.framework/"
                   "AirPlaySupport",
                   RTLD_NOW);
  enc_t e = (enc_t)dlsym(h, "APSAPAPEncodeUIntV");
  dec_t d = (dec_t)dlsym(h, "APSAPAPDecodeUIntV");
  uint64_t v[] = {0,
                  1,
                  127,
                  128,
                  255,
                  300,
                  16383,
                  16384,
                  2097151,
                  2097152,
                  4294967296ULL,
                  0x7fffffffffffffffULL,
                  0xffffffffffffffffULL};
  for (unsigned i = 0; i < sizeof v / sizeof *v; i++) {
    n = 0;
    int s = e(v[i], w, NULL);
    rp = 0;
    uint64_t back = 0;
    int s2 = d(r, NULL, &back);
    printf("{0x%llxULL, %zu, \"", (unsigned long long)v[i], n);
    for (size_t j = 0; j < n; j++)
      printf("\\x%02x", buf[j]);
    printf("\"}, // enc=%d dec=%d back_ok=%d\n", s, s2, back == v[i]);
  }
}
