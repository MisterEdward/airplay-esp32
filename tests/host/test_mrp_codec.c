#include "mrp_codec.h"
#include <assert.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

static void check(const uint8_t *p, size_t n, unsigned type) {
  mrp_request_t req;
  for (size_t i = 0; i < n; ++i) {
    const uint8_t *q = p;
    size_t left = i;
    assert(!mrp_next(&q, &left, &req));
  }
  assert(mrp_next(&p, &n, &req) && !n && req.type == type);
}

// Exact protobuf encodings of the four catalog fields on a small fixture.
static bool contains(const uint8_t *p, size_t n, const uint8_t *key, size_t k) {
  for (size_t i = 0; i + k <= n; ++i)
    if (!memcmp(p + i, key, k))
      return true;
  return false;
}

int main(void) {
  static uint8_t buf[80000], art[70000];
  const char *uuid = "01234567-89AB-CDEF-0123-456789ABCDEF";
  mrp_state_t s = {.name = "Bedroom",
                   .model = "Fable1,1",
                   .output = "output",
                   .endpoint = "device",
                   .group = "endpoint",
                   .sender_group = "sender",
                   .title = "Piesă",
                   .store_id = 1634059076,
                   .lyrics_available = true,
                   .artist = "Artist",
                   .album = "Album",
                   .item = "track",
                   .art_id = "cover",
                   .has_art = true,
                   .volume = .25,
                   .duration = 111,
                   .position = 12};
  mrp_request_t r = {.id = "abc"};
  unsigned types[] = {15, 65, 17, 64, 52, 46, 55, 47, 4, 2, 0};
  for (size_t i = 0; i < sizeof(types) / sizeof(*types); ++i) {
    const mrp_request_t *request =
        types[i] == 15 || types[i] == 2 || types[i] == 0 ? &r : NULL;
    size_t n = mrp_encode(buf, sizeof(buf), types[i], uuid, request, &s, true);
    assert(n);
    for (size_t j = 0; j < n; ++j)
      assert(!mrp_encode(buf, j, types[i], uuid, request, &s, true));
    assert(mrp_encode(buf, n, types[i], uuid, request, &s, true) == n);
    check(buf, n, types[i]);
    assert(fwrite(buf, 1, n, stdout) == n);
  }
  mrp_state_t player = s;
  player.model = "AudioAccessory5,1";
  const uint8_t music[] = {0xd0, 1, 1}; // output field 26
  const uint8_t local[] = {0x70, 1};
  const uint8_t accessory[] = {0xa8, 1, 7}; // device field 21
  for (int i = 0; i <= MRP_PROFILE_HOMEPOD; ++i) {
    player.profile = (mrp_profile_t)i;
    bool pod = i == MRP_PROFILE_HOMEPOD;
    size_t size =
        mrp_encode(buf, sizeof(buf), MRP_DEVICE, uuid, &r, &player, true);
    check(buf, size, MRP_DEVICE);
    assert(contains(buf, size, (const uint8_t *)"HomePod mini", 12) == pod);
    assert(contains(buf, size, (const uint8_t *)"sender", 6) == !pod);
    assert(contains(buf, size, accessory, sizeof(accessory)));
    assert(contains(buf, size, (const uint8_t *)"output", 6));
    size = mrp_encode(buf, sizeof(buf), MRP_OUTPUT, uuid, NULL, &player, true);
    check(buf, size, MRP_OUTPUT);
    assert(contains(buf, size, music, sizeof(music)) == (i != MRP_PROFILE_MAC));
    assert(contains(buf, size, local, sizeof(local)) == pod);
  }
  const uint8_t available[] = {0xc0, 0x01, 1};
  const uint8_t store[] = {0xb0, 0x03, 77};
  const uint8_t lyrics_id[] = {0xc0, 0x06, 77};
  const uint8_t subscription[] = {0xb8, 0x03, 77};
  mrp_state_t probe = s;
  for (unsigned flags = 0; flags < 4; ++flags) {
    probe.store_id = flags & 1 ? 77 : 0;
    probe.lyrics_available = (flags & 2) != 0;
    size_t size = mrp_encode(buf, sizeof(buf), MRP_STATE, uuid, NULL, &probe,
                             true);
    assert(size);
    assert(contains(buf, size, store, sizeof(store)) == !!(flags & 1));
    assert(contains(buf, size, available, sizeof(available)) == (flags == 3));
    assert(contains(buf, size, lyrics_id, sizeof(lyrics_id)) == (flags == 3));
    assert(contains(buf, size, subscription, sizeof(subscription)) ==
           (flags == 3));
    size =
        mrp_encode(buf, sizeof(buf), MRP_UPDATE_ITEM, uuid, NULL, &probe, true);
    assert(!!size == (flags == 3));
    if (size) {
      check(buf, size, MRP_UPDATE_ITEM);
      assert(contains(buf, size, lyrics_id, sizeof(lyrics_id)));
      assert(contains(buf, size, (const uint8_t *)"track", 5));
    }
  }
  const uint8_t jpeg[] = {0xff, 0xd8, 0xff, 0xe1, 0, 4,  0, 0, 0xff, 0xff,
                          0xc2, 0,    8,    8,    1, 64, 2, 0, 3};
  const uint8_t png[] = "\211PNG\r\n\032\n\0\0\0\rIHDR\0\0\1\0\0\0\1\200";
  unsigned width, height;
  for (size_t i = 0; i < sizeof(jpeg); ++i)
    assert(!mrp_art_size(jpeg, i, &width, &height));
  for (size_t i = 0; i < sizeof(png) - 1; ++i)
    assert(!mrp_art_size(png, i, &width, &height));
  assert(mrp_art_size(png, sizeof(png), &width, &height));
  assert(width == 256 && height == 384);
  assert(mrp_art_size(jpeg, sizeof(jpeg), &width, &height));
  assert(width == 512 && height == 320);
  memcpy(art, jpeg, sizeof(jpeg));
  art[5] = 0;
  assert(!mrp_art_size(art, sizeof(art), &width, &height));
  art[5] = 4;
  const uint8_t want_cover[] = {25, 8, 32, 170, 2,   20, 33,  0, 0,
                                0,  0, 0,  0,   116, 64, 41,  0, 0,
                                0,  0, 0,  0,   116, 64, 104, 0};
  const uint8_t *input = want_cover;
  size_t remaining = sizeof(want_cover);
  assert(mrp_next(&input, &remaining, &r) && !remaining);
  assert(r.artwork_width == 320 && r.artwork_height == 320);
  s.art = art;
  s.art_len = sizeof(art);
  size_t n = mrp_encode(buf, sizeof(buf), 4, uuid, &r, &s, true);
  assert(n > sizeof(art) && !mrp_encode(buf, n - 1, 4, uuid, &r, &s, true));
  assert(mrp_encode(buf, n, 4, uuid, &r, &s, true) == n);
  check(buf, n, 4);
  assert(fwrite(buf, 1, n, stdout) == n);
  n = mrp_encode(buf, sizeof(buf), MRP_UPDATE_ITEM, uuid, NULL, &s, true);
  assert(n > sizeof(art));
  assert(!mrp_encode(buf, n - 1, MRP_UPDATE_ITEM, uuid, NULL, &s, true));
  assert(mrp_encode(buf, n, MRP_UPDATE_ITEM, uuid, NULL, &s, true) == n);
  assert(fwrite(buf, 1, n, stdout) == n);
  const uint8_t cmd[] = {11, 8, 1, 18, 3, 'a', 'b', 'c', 50, 2, 8, 5};
  check(cmd, sizeof(cmd), 1);
  const uint8_t *p = cmd;
  size_t left = sizeof(cmd);
  assert(mrp_next(&p, &left, &r) && r.command == 5 && !strcmp(r.id, "abc"));
  // SendCommandMessage.options.playbackPosition precedes the command.
  uint8_t seek[] = {17, 8, 1, 50, 13, 18, 9, 73, 0, 0, 0, 0, 0, 0, 0, 0, 8, 45};
  check(seek, sizeof(seek), MRP_COMMAND);
  double positions[] = {0, 71.25, -1, NAN, INFINITY};
  for (size_t i = 0; i < sizeof(positions) / sizeof(*positions); ++i) {
    memcpy(seek + 8, &positions[i], sizeof(double));
    p = seek;
    left = sizeof(seek);
    assert(mrp_next(&p, &left, &r) == (i < 2));
    if (i < 2)
      assert(!left && r.command == MRP_SEEK_TO_POSITION && r.has_seek &&
             r.seek_seconds == positions[i]);
  }
  seek[7] = 77; // fixed32, not a double
  p = seek;
  left = sizeof(seek);
  assert(!mrp_next(&p, &left, &r));
  // Verify the subscriptions independently, including AirPort's 101010.
  uint8_t sub[] = {17, 8,  16, 170, 1, 12, 8, 0,  16,
                   0,  24, 0,  32,  0, 40, 0, 48, 0};
  for (unsigned flags = 0; flags < 64; ++flags) {
    for (unsigned bit = 0; bit < 6; ++bit)
      sub[7 + 2 * bit] = (flags >> bit) & 1;
    p = sub;
    left = sizeof(sub);
    assert(mrp_next(&p, &left, &r) && !left && r.type == MRP_SUBSCRIBE);
    assert(r.now_playing == !!(flags & 1));
    assert(r.volume_updates == !!(flags & 4));
    assert(r.output_updates == !!(flags & 16));
  }
  const uint8_t request[] = {12, 8, 32, 170, 2, 7, 24, 1, 90, 3, 'q', 'i', 'd'};
  p = request;
  left = sizeof(request);
  assert(mrp_next(&p, &left, &r) && !left && r.include_metadata &&
         !strcmp(r.queue_id, "qid"));
  assert(!r.artwork_width && !r.artwork_height && !r.include_lyrics);
  const uint8_t lyrics[] = {7, 8, 32, 170, 2, 2, 48, 1};
  p = lyrics;
  left = sizeof(lyrics);
  assert(mrp_next(&p, &left, &r) && !left && r.include_lyrics &&
         !r.include_metadata);
  // Metadata for two IDs, of which only the second is in the queue.
  uint8_t ids[] = {19, 8, 32, 170, 2, 14, 24, 1, 98, 3, 'o', 'l', 'd',
                   98, 5, 't', 'r', 'a', 'c', 'k'};
  check(ids, sizeof(ids), MRP_QUEUE);
  p = ids;
  left = sizeof(ids);
  assert(mrp_next(&p, &left, &r) && !left && r.by_id);
  assert(mrp_queue_matches(&r, "old") && mrp_queue_matches(&r, s.item));
  assert(!mrp_queue_matches(&r, "trac") && !mrp_queue_matches(&r, "older"));
  const uint8_t title[] = "Piesă";
  n = mrp_encode(buf, sizeof(buf), MRP_STATE, uuid, &r, &s, true);
  assert(n && contains(buf, n, title, sizeof(title) - 1));
  s.item = "next";
  n = mrp_encode(buf, sizeof(buf), MRP_STATE, uuid, &r, &s, true);
  assert(n && n < 512 && !contains(buf, n, title, sizeof(title) - 1));
  assert(contains(buf, n, ids + 6, 14)); // still complete the request
  ids[8] = 96; // field 12 must be length-delimited
  p = ids;
  left = sizeof(ids);
  assert(!mrp_next(&p, &left, &r));
  uint8_t vol[] = {10, 8, 51, 186, 3, 5, 13, 0, 0, 0, 63};
  p = vol;
  left = sizeof(vol);
  assert(mrp_next(&p, &left, &r) && r.volume == .5f);
  vol[10] = 127;
  vol[9] = 200;
  p = vol;
  left = sizeof(vol);
  assert(!mrp_next(&p, &left, &r));
  uint8_t bad[] = {11, 8, 1, 18, 3, 'a', 'b', 'c', 50, 2, 8, 128};
  p = bad;
  left = sizeof(bad);
  assert(!mrp_next(&p, &left, &r));
  memset(bad, 255, sizeof(bad));
  assert(!mrp_next(&p, &left, &r));
}
