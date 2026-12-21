#pragma once
#include <stddef.h>
#include <string.h>
// Not SHA-256: enough to tell a changed image from an intact one.
static inline int mbedtls_sha256(const unsigned char *in, size_t n,
                                 unsigned char out[32], int is224) {
  (void)is224;
  memset(out, 0, 32);
  for (size_t i = 0; i < n; i++)
    out[i % 32] = (unsigned char)(out[i % 32] * 31 + in[i] + 1);
  return 0;
}
