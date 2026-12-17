/* Host tests for the MDC message codec (docs/MDC.md). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "bplist_dump.h"
#include "mdc_codec.h"

int main(void) {
  /* The header the macOS oracle accepted: 102-byte sync 'strt', param
   * 0x0102030405060708, request id 42. */
  uint8_t msg[32] = {0, 0, 0, 102, 's', 'y', 'n', 'c', 1,   2, 3,
                     4, 5, 6, 7,   8,   's', 't', 'r', 't', 0, 0,
                     0, 0, 0, 0,   0,   42,  0,   0,   0,   0};
  mdc_header_t h;
  assert(mdc_parse_header(msg, sizeof(msg), 4096, &h));
  assert(h.total_len == 102 && h.kind == MDC_KIND_SYNC);
  assert(h.param == 0x0102030405060708ULL);
  assert(h.command == MDC_FOURCC('s', 't', 'r', 't'));
  assert(h.request_id == 42 && h.status == 0);
  assert(!mdc_parse_header(msg, 31, 4096, &h));
  assert(!mdc_parse_header(msg, sizeof(msg), 64, &h)); /* too long */
  msg[3] = 31;
  assert(!mdc_parse_header(msg, sizeof(msg), 4096, &h)); /* too short */

  /* The reply macOS sent: 87 bytes, rply, param a1..a8, id 42,
   * status -6705 (0xffffe5cf). Here with an empty dictionary. */
  uint8_t out[128];
  size_t n =
      mdc_build_reply(out, sizeof(out), 0xA1A2A3A4A5A6A7A8ULL, 42, -6705,
                      mdc_empty_dict_plist, sizeof(mdc_empty_dict_plist));
  assert(n == 74);
  static const uint8_t want[32] = {
      0,    0,    0,    74,   'r',  'p', 'l',  'y',  0xa1, 0xa2, 0xa3,
      0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0,   0,    0,    0,    0,    0,
      0,    0,    0,    0,    0,    42,  0xff, 0xff, 0xe5, 0xcf};
  assert(memcmp(out, want, 32) == 0);
  assert(mdc_parse_header(out, n, 4096, &h) && h.kind == MDC_KIND_RPLY &&
         h.status == -6705);
  assert(mdc_build_reply(out, 73, 0, 0, 0, mdc_empty_dict_plist, 42) == 0);

  /* The empty dictionary is a valid plist. */
  char dump[64];
  bplist_dump_sanitized(mdc_empty_dict_plist, sizeof(mdc_empty_dict_plist),
                        dump, sizeof(dump));
  assert(strcmp(dump, "- dict{0}\n") == 0);

  char salt[48];
  assert(mdc_salt(0, salt, sizeof(salt)) == 16 &&
         strcmp(salt, "DataStream-Salt0") == 0);
  assert(mdc_salt(18446744073709551615ULL, salt, sizeof(salt)) == 35 &&
         strcmp(salt, "DataStream-Salt18446744073709551615") == 0);
  assert(mdc_salt(1, salt, 16) == 0);

  char cc[5];
  mdc_fourcc_str(MDC_FOURCC('f', 's', 'h', 'b'), cc);
  assert(strcmp(cc, "fshb") == 0);
  mdc_fourcc_str(0, cc);
  assert(strcmp(cc, "....") == 0);

  uint8_t nonce[12];
  mdc_nonce(0x0102030405060708ULL, nonce);
  static const uint8_t wn[12] = {0, 0, 0, 0, 8, 7, 6, 5, 4, 3, 2, 1};
  assert(memcmp(nonce, wn, 12) == 0);

  printf("MDC codec passed\n");
  return 0;
}
