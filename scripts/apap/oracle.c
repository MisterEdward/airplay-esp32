// SPDX-License-Identifier: GPL-3.0-or-later
// macOS only: seal a known APAP record with the system AirPlaySupport and
// compare against libsodium.  Usage: oracle 1 (in-packet nonce) or 0.
// Build: see docs/APAP.md.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sodium.h>
typedef OSStatus (*cc_t)(CFAllocatorRef, CFDataRef, Boolean, void **);
typedef OSStatus (*enc_t)(CFAllocatorRef, CMBlockBufferRef, void *,
                          CMBlockBufferRef *);
static void hex(const char *n, const uint8_t *p, size_t l) {
  printf("%-10s", n);
  for (size_t i = 0; i < l; i++)
    printf("%02x", p[i]);
  printf("\n");
}
int main(int argc, char **argv) {
  void *h = dlopen("/System/Library/PrivateFrameworks/AirPlaySupport.framework/"
                   "AirPlaySupport",
                   RTLD_NOW);
  cc_t cc = (cc_t)dlsym(h, "APSCryptorChaCha20Poly1305Create");
  enc_t enc = (enc_t)dlsym(h, "APSEncryptedAPAPBBufCreateWithAPAPBBuf");
  uint8_t key[32];
  for (int i = 0; i < 32; i++)
    key[i] = (uint8_t)(0xa0 + i);
  uint8_t rec[15 + 1 + 40];
  uint64_t v = 218763539;
  uint32_t ts = 44100, seq = 0x408f22;
  for (int i = 0; i < 8; i++)
    rec[i] = (uint8_t)(v >> (56 - 8 * i));
  for (int i = 0; i < 4; i++)
    rec[8 + i] = (uint8_t)(ts >> (24 - 8 * i));
  rec[12] = seq >> 16;
  rec[13] = seq >> 8;
  rec[14] = seq;
  rec[15] = 0;
  for (int i = 0; i < 40; i++)
    rec[16 + i] = (uint8_t)('A' + i % 26);
  size_t len = sizeof rec;
  int boolarg = argc > 1 ? atoi(argv[1]) : 0;
  CFDataRef kd = CFDataCreate(NULL, key, 32);
  void *cr = NULL;
  OSStatus e = cc(NULL, kd, (Boolean)boolarg, &cr);
  printf("create(bool=%d)=%d\n", boolarg, (int)e);
  if (e)
    return 1;
  CMBlockBufferRef bb = NULL;
  CMBlockBufferCreateWithMemoryBlock(NULL, NULL, len, NULL, NULL, 0, len,
                                     kCMBlockBufferAssureMemoryNowFlag, &bb);
  CMBlockBufferReplaceDataBytes(rec, bb, 0, len);
  for (int round = 0; round < 3; round++) {
    CMBlockBufferRef out = NULL;
    e = enc(NULL, bb, cr, &out);
    if (e) {
      printf("enc err %d\n", (int)e);
      return 1;
    }
    size_t ol = CMBlockBufferGetDataLength(out);
    uint8_t ob[256];
    CMBlockBufferCopyDataBytes(out, 0, ol, ob);
    printf("round %d full ", round);
    for (size_t i = 0; i < ol; i++)
      printf("%02x", ob[i]);
    printf("\nround %d out %zu trailer ", round, ol);
    for (size_t i = len + 16; i < ol; i++)
      printf("%02x", ob[i]);
    printf("\n");
    if (sodium_init() < 0)
      return 1;
    uint8_t nonce[12] = {0};
    if (ol >= len + 24)
      memcpy(nonce + 4, ob + len + 16, 8);
    uint8_t pt[64];
    int bad = crypto_aead_chacha20poly1305_ietf_decrypt_detached(
        pt, NULL, ob + 15, len - 15, ob + len, rec, 12, nonce, key);
    printf("  decrypt with nonce=00000000||trailer, ad=hdr[0..12]: %s, "
           "plaintext match %d\n",
           bad ? "FAIL" : "ok", !bad && memcmp(pt, rec + 15, len - 15) == 0);
  }
  return 0;
}
