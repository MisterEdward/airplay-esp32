// SPDX-License-Identifier: GPL-3.0-or-later
// MDC oracle: run macOS's own APMediaDataControlServer (AirPlayReceiver
// private framework) in-process on loopback and talk to it with a libsodium
// client, to confirm the Media Data Control framing and crypto.
//
// The function offsets are for macOS 27.2.1 (26B131) and change with every
// OS build; re-derive them with lldb (image lookup -n
// APMediaDataControlServerCreate, minus the image base).  Build:
//   clang -O1 -o mdc_oracle mdc_oracle.c -I <libsodium>/src/libsodium/include \
//     -I <libsodium>/src/libsodium/include/sodium -I
//     <build>/src/libsodium/include \ <build>/src/libsodium/.libs/libsodium.a
//     -framework CoreFoundation
//   ./mdc_oracle sync     # or asyn
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define OFF_CREATE   0x48148
#define OFF_SENDRESP 0x4934c
#define OFF_START    0x4873c
#include <dispatch/dispatch.h>
#define OFF_EXPORTED 0x76260 /* _APReceiverAudioSessionCreate */

typedef int (*create_fn)(const void *sa, CFDictionaryRef opts,
                         const void *delegate, void **out);
typedef int (*sendresp_fn)(void *server, CFNumberRef id, uint64_t x,
                           CFDictionaryRef dict, int32_t status);
static sendresp_fn g_send;
static uint8_t KR[32], KW[32];

static void on_request(void *server, CFNumberRef id, uint32_t type, uint64_t x,
                       CFDictionaryRef dict, CFTypeRef ctx) {
  int64_t idv = -1;
  if (id)
    CFNumberGetValue(id, kCFNumberSInt64Type, &idv);
  char t[5] = {(char)(type >> 24), (char)(type >> 16), (char)(type >> 8),
               (char)type, 0};
  printf("DELEGATE request: id=%lld type='%s' (0x%08x) x=0x%016llx\n",
         (long long)idv, t, type, (unsigned long long)x);
  if (dict)
    CFShow(dict);
  if (!id) {
    fflush(stdout);
    return;
  }
  int32_t one = 7;
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &one);
  const void *k[] = {CFSTR("answer")}, *v[] = {n};
  CFDictionaryRef reply =
      CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  int err = g_send(server, id, 0xA1A2A3A4A5A6A7A8ULL, reply, -6705);
  printf("SendResponse -> %d\n", err);
  fflush(stdout);
}
static void on_failure(void *server, int32_t err, CFTypeRef ctx) {
  printf("DELEGATE failure %d\n", err);
  fflush(stdout);
}

static int send_hap(int fd, const uint8_t *msg, size_t len, uint64_t *ctr) {
  while (len) {
    size_t n = len > 1024 ? 1024 : len;
    uint8_t out[2 + 1024 + 16];
    out[0] = n & 0xff;
    out[1] = n >> 8;
    uint8_t nonce[12] = {0};
    for (int i = 0; i < 8; i++)
      nonce[4 + i] = (*ctr >> (8 * i)) & 0xff;
    unsigned long long cl;
    crypto_aead_chacha20poly1305_ietf_encrypt(out + 2, &cl, msg, n, out, 2,
                                              NULL, nonce, KR);
    if (write(fd, out, 2 + cl) != (ssize_t)(2 + cl))
      return -1;
    (*ctr)++;
    msg += n;
    len -= n;
  }
  return 0;
}

static int readn(int fd, uint8_t *b, size_t n) {
  size_t g = 0;
  while (g < n) {
    ssize_t r = read(fd, b + g, n - g);
    if (r <= 0)
      return -1;
    g += r;
  }
  return 0;
}

int main(int argc, char **argv) {
  const char *kind = argc > 1 ? argv[1] : "sync";
  if (sodium_init() < 0)
    return 1;
  memset(KR, 0x11, 32);
  memset(KW, 0x22, 32);
  void *h = dlopen("/System/Library/PrivateFrameworks/"
                   "AirPlayReceiver.framework/AirPlayReceiver",
                   RTLD_NOW);
  void *exp = dlsym(h, "APReceiverAudioSessionCreate");
  Dl_info di;
  dladdr(exp, &di);
  uint8_t *base = (uint8_t *)di.dli_fbase;
  if ((uint8_t *)exp - base != OFF_EXPORTED) {
    printf("unexpected layout %lx\n", (long)((uint8_t *)exp - base));
    return 1;
  }
  create_fn create = (create_fn)(base + OFF_CREATE);
  g_send = (sendresp_fn)(base + OFF_SENDRESP);

  CFDataRef kr = CFDataCreate(NULL, KR, 32), kw = CFDataCreate(NULL, KW, 32);
  const void *k[] = {CFSTR("MDC::EncryptionReadKey"),
                     CFSTR("MDC::EncryptionWriteKey"), CFSTR("MDC::Label")};
  const void *v[] = {kr, kw, CFSTR("oracle")};
  CFDictionaryRef opts =
      CFDictionaryCreate(NULL, k, v, 3, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  struct sockaddr_in sa = {0};
  sa.sin_len = sizeof sa;
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  uint8_t sabuf[28] = {0};
  memcpy(sabuf, &sa, sizeof sa);
  const void *delegate[3] = {CFSTR("ctx"), (void *)on_request,
                             (void *)on_failure};
  void *server = NULL;
  int err = create(sabuf, opts, delegate, &server);
  printf("Create -> %d server=%p\n", err, server);
  if (err)
    return 1;
  struct {
    void *server;
    int64_t err;
  } sctx = {server, 0};
  dispatch_sync_f(*(dispatch_queue_t *)((uint8_t *)server + 0x70), &sctx,
                  (dispatch_function_t)(base + OFF_START));
  printf("start -> %d\n", (int)sctx.err);
  usleep(200000);
  int port = *(int *)((uint8_t *)server + 0x94);
  printf("listening port (server+0x94) = %d\n", port);

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sa.sin_port = htons(port);
  if (connect(fd, (void *)&sa, sizeof sa)) {
    perror("connect");
    return 1;
  }

  // payload: binary plist {"rate": 1.5, "seq": 9}
  double rate = 1.5;
  int32_t nine = 9;
  CFNumberRef r = CFNumberCreate(NULL, kCFNumberDoubleType, &rate);
  CFNumberRef s = CFNumberCreate(NULL, kCFNumberSInt32Type, &nine);
  const void *pk[] = {CFSTR("rate"), CFSTR("seq")}, *pv[] = {r, s};
  CFDictionaryRef pd =
      CFDictionaryCreate(NULL, pk, pv, 2, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  CFDataRef pl = CFPropertyListCreateData(
      NULL, pd, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
  size_t plen = CFDataGetLength(pl);
  uint8_t msg[32 + 512];
  uint32_t total = htonl(32 + plen);
  memcpy(msg, &total, 4);
  memcpy(msg + 4, kind, 4);
  uint64_t x = 0x0102030405060708ULL;
  for (int i = 0; i < 8; i++)
    msg[8 + i] = x >> (56 - 8 * i);
  memcpy(msg + 16, "strt", 4);
  uint64_t id = 42;
  for (int i = 0; i < 8; i++)
    msg[20 + i] = id >> (56 - 8 * i);
  memset(msg + 28, 0, 4);
  memcpy(msg + 32, CFDataGetBytePtr(pl), plen);
  uint64_t ctr = 0;
  send_hap(fd, msg, 32 + plen, &ctr);
  printf("sent %zu-byte '%s' message (%zu on wire)\n", 32 + plen, kind,
         2 + 32 + plen + 16);
  fflush(stdout);

  struct timeval tv = {3, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  uint8_t lb[2];
  uint64_t rctr = 0;
  while (readn(fd, lb, 2) == 0) {
    size_t n = lb[0] | lb[1] << 8;
    uint8_t ct[1024 + 16], pt[1024];
    if (readn(fd, ct, n + 16))
      break;
    uint8_t nonce[12] = {0};
    for (int i = 0; i < 8; i++)
      nonce[4 + i] = (rctr >> (8 * i)) & 0xff;
    unsigned long long ml;
    int bad = crypto_aead_chacha20poly1305_ietf_decrypt(
        pt, &ml, NULL, ct, n + 16, lb, 2, nonce, KW);
    printf("reply block %zu bytes (wire %zu), decrypt with write key: %s\n", n,
           n + 18, bad ? "FAIL" : "ok");
    rctr++;
    if (bad)
      break;
    printf("  header:");
    for (int i = 0; i < 32 && i < (int)ml; i++)
      printf(" %02x", pt[i]);
    printf("\n  kind '%.4s'\n", pt + 4);
    CFDataRef d = CFDataCreate(NULL, pt + 32, ml - 32);
    CFPropertyListRef p = CFPropertyListCreateWithData(NULL, d, 0, NULL, NULL);
    if (p)
      CFShow(p);
  }
  return 0;
}
