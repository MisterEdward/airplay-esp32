#include "mrp_codec.h"
#include <assert.h>
#include <stdio.h>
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

int main(void) {
  static uint8_t buf[80000], art[70000];
  const char *uuid = "01234567-89AB-CDEF-0123-456789ABCDEF";
  mrp_state_t s = {.name = "Bedroom",
                   .model = "Fable1,1",
                   .output = "output",
                   .endpoint = "device",
                   .group = "endpoint",
                   .title = "Piesă",
                   .artist = "Artist",
                   .album = "Album",
                   .item = "track",
                   .has_art = true,
                   .volume = .25,
                   .duration = 111,
                   .position = 12};
  mrp_request_t r = {.id = "abc"};
  unsigned types[] = {15, 17, 64, 52, 46, 47, 4, 2, 0};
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
  s.art = art;
  s.art_len = sizeof(art);
  size_t n = mrp_encode(buf, sizeof(buf), 4, uuid, &r, &s, true);
  assert(n > sizeof(art) && !mrp_encode(buf, n - 1, 4, uuid, &r, &s, true));
  assert(mrp_encode(buf, n, 4, uuid, &r, &s, true) == n);
  check(buf, n, 4);
  assert(fwrite(buf, 1, n, stdout) == n);
  const uint8_t cmd[] = {11, 8, 1, 18, 3, 'a', 'b', 'c', 50, 2, 8, 5};
  check(cmd, sizeof(cmd), 1);
  const uint8_t *p = cmd;
  size_t left = sizeof(cmd);
  assert(mrp_next(&p, &left, &r) && r.command == 5 && !strcmp(r.id, "abc"));
  const uint8_t sub[] = {9, 8, 16, 170, 1, 4, 16, 1, 24, 0};
  p = sub;
  left = sizeof(sub);
  assert(mrp_next(&p, &left, &r) && !left && r.now_playing &&
         !r.volume_updates);
  const uint8_t request[] = {10, 8, 32, 170, 2, 5, 90, 3, 'q', 'i', 'd'};
  p = request;
  left = sizeof(request);
  assert(mrp_next(&p, &left, &r) && !left && !strcmp(r.queue_id, "qid"));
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
