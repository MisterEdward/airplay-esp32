#include "bplist_stream_reply.h"

#include <string.h>

/* Tiny object-table writer: at most 32 objects, 1-byte refs, 2-byte
 * offsets.  Objects are appended in order; containers reference earlier or
 * later objects by index. */
#define W_MAX_OBJ 32

typedef struct {
  uint8_t *out;
  size_t cap;
  size_t pos;
  size_t off[W_MAX_OBJ];
  int n;
  bool fail;
} w_t;

static int w_begin(w_t *w) {
  if (w->n >= W_MAX_OBJ || w->pos > 0xFFFF) {
    w->fail = true;
    return 0;
  }
  w->off[w->n] = w->pos;
  return w->n++;
}

static void w_byte(w_t *w, uint8_t b) {
  if (w->pos >= w->cap) {
    w->fail = true;
    return;
  }
  w->out[w->pos++] = b;
}

static int w_str(w_t *w, const char *s) {
  int id = w_begin(w);
  size_t n = strlen(s);
  if (n < 15) {
    w_byte(w, (uint8_t)(0x50 | n));
  } else {
    w_byte(w, 0x5F);
    w_byte(w, 0x10);
    w_byte(w, (uint8_t)n); /* keys here are < 256 bytes */
  }
  for (size_t i = 0; i < n; i++) {
    w_byte(w, (uint8_t)s[i]);
  }
  return id;
}

static int w_int(w_t *w, int64_t v) {
  int id = w_begin(w);
  if (v >= 0 && v <= 0xFF) {
    w_byte(w, 0x10);
    w_byte(w, (uint8_t)v);
  } else if (v >= 0 && v <= 0xFFFF) {
    w_byte(w, 0x11);
    w_byte(w, (uint8_t)(v >> 8));
    w_byte(w, (uint8_t)v);
  } else if (v >= 0 && v <= 0xFFFFFFFFLL) {
    w_byte(w, 0x12);
    for (int s = 24; s >= 0; s -= 8) {
      w_byte(w, (uint8_t)(v >> s));
    }
  } else {
    w_byte(w, 0x13); /* 8-byte ints are signed in bplist */
    for (int s = 56; s >= 0; s -= 8) {
      w_byte(w, (uint8_t)((uint64_t)v >> s));
    }
  }
  return id;
}

/* Dict with n key/value refs; keys and values must already exist. */
static int w_dict(w_t *w, int n, const int *keys, const int *vals) {
  int id = w_begin(w);
  w_byte(w, (uint8_t)(0xD0 | n)); /* n < 15 here */
  for (int i = 0; i < n; i++) {
    w_byte(w, (uint8_t)keys[i]);
  }
  for (int i = 0; i < n; i++) {
    w_byte(w, (uint8_t)vals[i]);
  }
  return id;
}

/* {streamConnectionKeyPort: port} */
static int w_port_dict(w_t *w, int port_key, uint16_t port) {
  int v = w_int(w, port);
  return w_dict(w, 1, &port_key, &v);
}

static size_t w_finish(w_t *writer, int top);

size_t bplist_build_int_dict(uint8_t *out, size_t cap, const char *const *keys,
                             const int64_t *values, size_t count) {
  if (!out || !keys || !values || count > 14)
    return 0;
  w_t w = {.out = out, .cap = cap};
  for (const char *m = "bplist00"; *m; m++)
    w_byte(&w, (uint8_t)*m);
  int k[14], v[14];
  for (size_t i = 0; i < count; ++i) {
    if (!keys[i] || strlen(keys[i]) > 255)
      return 0;
    k[i] = w_str(&w, keys[i]);
    v[i] = w_int(&w, values[i]);
  }
  int top = w_dict(&w, (int)count, k, v);
  return w_finish(&w, top);
}

size_t bplist_build_stream_reply_v2(uint8_t *out, size_t cap,
                                    const bplist_stream_reply_t *r) {
  w_t w = {.out = out, .cap = cap};
  if (!out || !r || (!!r->rtp_port == !!r->apap_port) ||
      (r->apap_port && (!r->mdc_port || r->rtcp_port || r->type != 103))) {
    return 0;
  }
  for (const char *m = "bplist00"; *m; m++) {
    w_byte(&w, (uint8_t)*m);
  }
  int k_port = w_str(&w, "streamConnectionKeyPort");

  int ck[3];
  int cv[3];
  int nc = 0;
  ck[nc] = w_str(&w, r->apap_port ? "streamConnectionTypeAPAP"
                                  : "streamConnectionTypeRTP");
  cv[nc++] = w_port_dict(&w, k_port, r->apap_port ? r->apap_port : r->rtp_port);
  if (r->rtcp_port) {
    ck[nc] = w_str(&w, "streamConnectionTypeRTCP");
    cv[nc++] = w_port_dict(&w, k_port, r->rtcp_port);
  }
  if (r->mdc_port) {
    ck[nc] = w_str(&w, "streamConnectionTypeMediaDataControl");
    cv[nc++] = w_port_dict(&w, k_port, r->mdc_port);
  }
  int conns = w_dict(&w, nc, ck, cv);

  int sk[4];
  int sv[4];
  int ns = 0;
  sk[ns] = w_str(&w, "type");
  sv[ns++] = w_int(&w, r->type);
  if (r->has_stream_id) {
    sk[ns] = w_str(&w, "streamID");
    sv[ns++] = w_int(&w, r->stream_id);
  }
  if (r->has_buffer_size) {
    sk[ns] = w_str(&w, "audioBufferSize");
    sv[ns++] = w_int(&w, r->audio_buffer_size);
  }
  sk[ns] = w_str(&w, "streamConnections");
  sv[ns++] = conns;
  int stream = w_dict(&w, ns, sk, sv);

  int arr = w_begin(&w);
  w_byte(&w, 0xA1);
  w_byte(&w, (uint8_t)stream);
  int k_streams = w_str(&w, "streams");
  int top = w_dict(&w, 1, &k_streams, &arr);

  return w_finish(&w, top);
}

static size_t w_finish(w_t *writer, int top) {
  w_t w = *writer;
  if (w.fail) {
    return 0;
  }
  size_t table = w.pos;
  for (int i = 0; i < w.n; i++) {
    w_byte(&w, (uint8_t)(w.off[i] >> 8));
    w_byte(&w, (uint8_t)w.off[i]);
  }
  /* Trailer: 6 unused, offset size 2, ref size 1, counts, top, table. */
  for (int i = 0; i < 6; i++) {
    w_byte(&w, 0);
  }
  w_byte(&w, 2);
  w_byte(&w, 1);
  uint64_t fields[3] = {(uint64_t)w.n, (uint64_t)top, (uint64_t)table};
  for (int f = 0; f < 3; f++) {
    for (int s = 56; s >= 0; s -= 8) {
      w_byte(&w, (uint8_t)(fields[f] >> s));
    }
  }
  return w.fail ? 0 : w.pos;
}
