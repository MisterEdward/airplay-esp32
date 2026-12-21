// SPDX-License-Identifier: GPL-3.0-or-later
#include "mrp_codec.h"
#include <math.h>
#include <string.h>

typedef struct {
  const uint8_t *p;
  size_t n;
} view_t;

static bool read_int(view_t *v, uint64_t *value) {
  *value = 0;
  for (int i = 0; i <= 63 && v->n; i += 7) {
    uint8_t b = *v->p++;
    --v->n;
    if (i == 63 && b > 1)
      return false;
    *value |= (uint64_t)(b & 127) << i;
    if (!(b & 128))
      return true;
  }
  return false;
}

static bool take(view_t *v, uint64_t n, view_t *out) {
  if (n > v->n)
    return false;
  *out = (view_t){v->p, (size_t)n};
  v->p += n;
  v->n -= n;
  return true;
}

typedef struct {
  uint32_t number, wire;
  uint64_t value;
  view_t data;
} field_t;

static bool field(view_t *v, field_t *f) {
  uint64_t tag, n;
  if (!read_int(v, &tag) || tag < 8 || tag > UINT32_MAX)
    return false;
  *f = (field_t){.number = tag >> 3, .wire = tag & 7};
  switch (f->wire) {
  case 0:
    return read_int(v, &f->value);
  case 1:
    return take(v, 8, &f->data);
  case 2:
    return read_int(v, &n) && take(v, n, &f->data);
  case 5:
    return take(v, 4, &f->data);
  default:
    return false;
  }
}

static bool copy_id(char *dest, const field_t *f) {
  if (f->wire != 2 || f->data.n > 64 || memchr(f->data.p, 0, f->data.n))
    return false;
  memcpy(dest, f->data.p, f->data.n);
  dest[f->data.n] = 0;
  return true;
}

bool mrp_next(const uint8_t **data, size_t *len, mrp_request_t *req) {
  view_t input = {*data, *len}, msg, body = {0};
  uint64_t size;
  if (!read_int(&input, &size) || !take(&input, size, &msg))
    return false;
  *req = (mrp_request_t){0};
  field_t f;
  unsigned ext = 0;
  while (msg.n) {
    if (!field(&msg, &f))
      return false;
    switch (f.number) {
    case 1:
      if (f.wire || f.value > UINT32_MAX || req->type)
        return false;
      req->type = f.value;
      break;
    case 2:
      if (!copy_id(req->id, &f))
        return false;
      break;
    case 6:
    case 20:
    case 21:
    case 37:
    case 55:
      if (f.wire != 2 || ext)
        return false;
      ext = f.number;
      body = f.data;
      break;
    }
  }
  if ((req->type == MRP_COMMAND && ext != 6) ||
      (req->type == MRP_SET_VOLUME && ext != 55) ||
      (req->type == MRP_DEVICE && ext != 20) ||
      (req->type == MRP_SUBSCRIBE && ext != 21) ||
      (req->type == MRP_QUEUE && (ext != 37 || body.n > 4096)))
    return false;
  if (req->type == MRP_QUEUE) {
    req->request = body.p;
    req->request_len = body.n;
  }
  bool has_value = false;
  view_t options = {0};
  while (body.n) {
    if (!field(&body, &f))
      return false;
    if (req->type == MRP_SUBSCRIBE && !f.wire) {
      // On an AirPlay relay the first flag subscribes to the player.
      // An iPhone sends the full initial state for 100000, but none for
      // 010000 despite the "nowPlayingUpdates" label in older schemas.
      if (f.number == 1)
        req->now_playing = f.value != 0;
      if (f.number == 3)
        req->volume_updates = f.value != 0;
      if (f.number == 5)
        req->output_updates = f.value != 0;
    } else if (req->type == MRP_QUEUE && f.number == 3 && !f.wire) {
      req->include_metadata = f.value != 0;
    } else if (req->type == MRP_QUEUE && f.number == 6 && !f.wire) {
      req->include_lyrics = f.value != 0;
    } else if (req->type == MRP_QUEUE && (f.number == 4 || f.number == 5)) {
      if (f.wire != 1)
        return false;
      double size;
      memcpy(&size, f.data.p, sizeof(size));
      if (!isfinite(size) || size < -1 || size > 65535)
        return false;
      if (f.number == 4)
        req->artwork_width = (int)size;
      else
        req->artwork_height = (int)size;
    } else if (req->type == MRP_QUEUE && f.number == 11) {
      if (!copy_id(req->queue_id, &f))
        return false;
    } else if (req->type == MRP_QUEUE && f.number == 12) {
      if (f.wire != 2)
        return false;
      req->by_id = true;
    } else if (req->type == MRP_COMMAND && f.number == 2) {
      if (f.wire != 2 || options.p)
        return false;
      options = f.data;
    } else if (req->type == MRP_COMMAND && f.number == 1) {
      if (has_value || f.wire || f.value > UINT32_MAX)
        return false;
      req->command = f.value;
      has_value = true;
    } else if (req->type == MRP_SET_VOLUME && f.number == 1) {
      if (has_value || f.wire != 5)
        return false;
      memcpy(&req->volume, f.data.p, 4);
      if (!isfinite(req->volume) || req->volume < 0 || req->volume > 1)
        return false;
      has_value = true;
    } else if (req->type == MRP_SET_VOLUME && f.number == 2 &&
               !copy_id(req->output, &f))
      return false;
  }
  if ((req->type == MRP_COMMAND || req->type == MRP_SET_VOLUME) && !has_value)
    return false;
  // Options may precede the command. A missing position must not
  // accidentally seek to zero. Report it as an unsupported request.
  if (req->command == MRP_SEEK_TO_POSITION) {
    while (options.n) {
      if (!field(&options, &f))
        return false;
      if (f.number != 9)
        continue;
      if (f.wire != 1 || req->has_seek)
        return false;
      memcpy(&req->seek_seconds, f.data.p, sizeof(double));
      if (!isfinite(req->seek_seconds) || req->seek_seconds < 0)
        return false;
      req->has_seek = true;
    }
  }
  *data = input.p;
  *len = input.n;
  return true;
}

typedef struct {
  uint8_t *p;
  size_t cap, n;
  bool failed;
} writer_t;

static void put(writer_t *w, const void *p, size_t n) {
  if (w->failed || n > w->cap - w->n || (n && !p)) {
    w->failed = true;
    return;
  }
  if (n)
    memcpy(w->p + w->n, p, n);
  w->n += n;
}

static void varint(writer_t *w, uint64_t v) {
  do {
    uint8_t b = (v & 127) | (v >= 128 ? 128 : 0);
    put(w, &b, 1);
    v >>= 7;
  } while (v);
}
static void number(writer_t *w, unsigned key, uint64_t v) {
  varint(w, key * 8);
  varint(w, v);
}
static void bytes(writer_t *w, unsigned key, const void *p, size_t n) {
  varint(w, key * 8 + 2);
  varint(w, n);
  put(w, p, n);
}
static void text(writer_t *w, unsigned key, const char *s) {
  if (s && *s)
    bytes(w, key, s, strlen(s));
}
static void real32(writer_t *w, unsigned key, float v) {
  varint(w, key * 8 + 5);
  put(w, &v, 4);
}
static void real64(writer_t *w, unsigned key, double v) {
  varint(w, key * 8 + 1);
  put(w, &v, 8);
}

// Reserve one length byte and expand only for larger messages. Firmware
// targets and the host tests both use little-endian IEEE floats.
static size_t begin(writer_t *w, unsigned key) {
  if (key)
    varint(w, key * 8 + 2);
  size_t pos = w->n;
  varint(w, 0);
  return pos;
}
static void end(writer_t *w, size_t pos) {
  if (w->failed)
    return;
  size_t n = w->n - pos - 1, extra = 0;
  for (size_t i = n; i >= 128; i >>= 7)
    ++extra;
  if (extra > w->cap - w->n) {
    w->failed = true;
    return;
  }
  if (extra)
    memmove(w->p + pos + 1 + extra, w->p + pos + 1, n);
  w->n = pos;
  varint(w, n);
  w->n += n;
}

// Shairport Sync development 321d017, mrp/mrp_relay.c (Mike Brady).
// Re-encode the Mac variant of its receiver hello with our bounded writer.
// This describes the source to itself. Do not copy these capabilities to
// the limited local player we expose to a controller.
size_t mrp_mac_encode(uint8_t *buf, size_t cap, unsigned type,
                      const mrp_mac_t *mac, const char *device,
                      const char *request, const char *uuid) {
  writer_t out = {.p = buf, .cap = cap}, *w = &out;
  size_t frame = begin(w, 0);
  number(w, 1, type);
  if (type != MRP_CONNECTION)
    text(w, 2, request);
  if (type == MRP_DEVICE) {
    size_t d = begin(w, 20);
    text(w, 1, device);
    text(w, 2, mac->name);
    text(w, 3, "Mac");
    text(w, 4, mac->build);
    text(w, 5, "com.apple.mediaremoted");
    number(w, 7, 1);
    number(w, 8, 139);
    number(w, 9, 1);
    text(w, 12, "com.apple.Music");
    number(w, 13, 1);
    number(w, 14, 1);
    number(w, 17, 3);
    number(w, 21, 9);
    number(w, 22, 0);
    number(w, 24, 1);
    text(w, 26, mac->group);
    size_t speaker = begin(w, 28);
    text(w, 2, mac->speaker);
    text(w, 3, mac->model);
    number(w, 21, UINT64_MAX);
    text(w, 26, mac->group);
    text(w, 39, mac->model);
    text(w, 42, mac->group);
    end(w, speaker);
    number(w, 29, 1);
    number(w, 30, 0);
    text(w, 31, "com.apple.podcasts");
    text(w, 32, mac->session);
    number(w, 37, 0);
    number(w, 38, 1);
    number(w, 40, 0);
    text(w, 42, mac->group);
    text(w, 43, "com.apple.iBooksX");
    number(w, 45, 1);
    number(w, 46, 1);
    number(w, 47, 2);
    number(w, 49, 1);
    number(w, 51, 0);
    number(w, 55, 1);
    number(w, 58, 1);
    end(w, d);
  } else if (type == MRP_CONNECTION) {
    size_t m = begin(w, 42);
    number(w, 1, 2);
    end(w, m);
  } else if (type == MRP_SUBSCRIBE) {
    size_t m = begin(w, 21);
    for (unsigned i = 1; i <= 6; ++i)
      number(w, i, i & 1);
    end(w, m);
  } else {
    return 0;
  }
  text(w, 85, uuid);
  end(w, frame);
  return w->failed ? 0 : w->n;
}

static void client(writer_t *w, unsigned key, bool details) {
  size_t c = begin(w, key);
  // A single logical player. Use the same client key in every path.
  number(w, 1, 1);
  text(w, 2, "com.apple.Music");
  if (details)
    text(w, 7, "Music");
  end(w, c);
}
static void path(writer_t *w, unsigned key, bool resolved) {
  size_t p = begin(w, key);
  size_t o = begin(w, 1);
  text(w, 2, "Local");
  number(w, 3, 1280262988); // LOCL
  if (resolved)
    number(w, 5, 1); // locally hosted on this endpoint
  end(w, o);
  client(w, 2, resolved);
  size_t player = begin(w, 3);
  text(w, 1, "Music");
  text(w, 2, "Music");
  number(w, 6, 0);
  end(w, player);
  end(w, p);
}

static void device(writer_t *w, const mrp_state_t *s) {
  size_t d = begin(w, 20);
  // The endpoint, the AirPlay group and the physical output have
  // separate identities in a native DEVICE_INFO.
  text(w, 1, s->endpoint);
  text(w, 2, s->name);
  bool pod = s->profile == MRP_PROFILE_HOMEPOD;
  text(w, 3, pod ? "HomePod mini" : "Mac");
  text(w, 5, "com.apple.mediaremoted");
  number(w, 7, 1);
  number(w, 8, MRP_OUTPUT);
  text(w, 12, "com.apple.Music");
  if (pod)
    text(w, 19, s->output);
  number(w, 21, pod ? 7 : 9); // Accessory or Mac
  number(w, 22, 1);
  number(w, 24, !pod); // proxy group player
  text(w, 26, s->group);
  // Only the Mac profile has a separate grouped receiver.
  if (!pod) {
    size_t rx = begin(w, 28);
    text(w, 2, s->name);
    text(w, 3, s->model);
    text(w, 19, s->output);
    number(w, 21, 7);
    text(w, 26, s->group);
    text(w, 39, s->model);
    text(w, 42, s->group);
    end(w, rx);
  }
  number(w, 29, 1);
  if (!pod)
    text(w, 32, s->sender_group);
  number(w, 38, 1);
  if (pod)
    text(w, 39, s->model);
  text(w, 42, s->group);
  number(w, 45, 1);
  number(w, 46, 1);
  number(w, 47, pod ? 0 : 2);
  text(w, 50, s->name);
  end(w, d);
}

// A cluster-aware controller matches the output by psi, not by the
// identifier of the sender. Keep its group consistent with DEVICE_INFO
// and the volume messages. Only advertise the single physical output.
static void output(writer_t *w, const mrp_state_t *s) {
  size_t msg = begin(w, 69);
  size_t d = begin(w, 3);
  text(w, 1, s->name);
  text(w, 2, s->output);
  text(w, 3, s->group);
  text(w, 4, s->model);
  number(w, 7, 1); // remotely controllable
  bool pod = s->profile == MRP_PROFILE_HOMEPOD;
  number(w, 8, pod); // group leader
  number(w, 9, 1);
  number(w, 10, 1); // AirPlay
  number(w, 11, !strcmp(s->model, "AudioAccessory5,1") ? 12 : 1);
  number(w, 14, pod); // local to the player
  number(w, 19, 1);
  number(w, 20, 1); // can relay the control channel
  // Diagnostic flag only. There is no catalog login or queue editing.
  if (s->profile != MRP_PROFILE_MAC)
    number(w, 26, 1); // canAccessAppleMusic
  if (pod)
    number(w, 28, 1); // groupContainsGroupLeader
  number(w, 29, 1);   // buffered AirPlay
  text(w, 43, s->output);
  if (pod)
    number(w, 50, 7); // hostDeviceClass = Accessory
  text(w, 51, s->group);
  number(w, 56, 1); // pickable
  number(w, 57, 1);
  end(w, d);
  end(w, msg);
}

static unsigned be16(const uint8_t *p) {
  return ((unsigned)p[0] << 8) | p[1];
}

bool mrp_art_size(const uint8_t *art, size_t n, unsigned *width,
                  unsigned *height) {
  if (!art || !width || !height || n < 2)
    return false;
  // PNG starts with a fixed IHDR. Fable only handles small album covers.
  if (n >= 24 && !memcmp(art, "\211PNG\r\n\032\n\0\0\0\rIHDR", 16)) {
    if (be16(art + 16) || be16(art + 20))
      return false;
    *width = be16(art + 18);
    *height = be16(art + 22);
    return *width && *height;
  }
  if (be16(art) != 0xffd8)
    return false;
  // Skip APP/EXIF and tables, stopping before compressed JPEG scan data.
  size_t i = 2;
  while (i < n && art[i] == 0xff) {
    while (i < n && art[i] == 0xff)
      ++i;
    if (n - i < 3)
      return false;
    unsigned marker = art[i++];
    size_t len = be16(art + i);
    if (len < 2 || len > n - i || marker == 0xda || marker == 0xd9)
      return false;
    if (marker >= 0xc0 && marker <= 0xc3) {
      if (len < 8)
        return false;
      *height = be16(art + i + 3);
      *width = be16(art + i + 5);
      return *width && *height;
    }
    i += len;
  }
  return false;
}

static void content_item(writer_t *w, unsigned key, const mrp_state_t *s,
                         bool include_meta) {
  size_t item = begin(w, key);
  text(w, 1, s->item);
  size_t meta = begin(w, 2);
  // An artwork-only completion has an empty metadata submessage. Another
  // artworkAvailable notification here can start a new fetch on the client.
  if (include_meta) {
    text(w, 1, s->title);
    number(w, 4, 1);
    text(w, 6, s->album);
    text(w, 7, s->artist);
    text(w, 8, s->artist);
    real64(w, 14, s->duration);
    number(w, 19, s->has_art);
    if (s->store_id && s->lyrics_available)
      number(w, 24, 1);
    real64(w, 35, s->position);
    real32(w, 39, s->paused ? 0 : 1);
    if (s->store_id) {
      number(w, 54, s->store_id);
      if (s->lyrics_available)
        number(w, 55, s->store_id);
    }
    real32(w, 59, 1);
    number(w, 64, 1);
    number(w, 65, 1);
    if (s->has_art)
      text(w, 80, s->art_id);
    // MediaRemote's lyricsAdamID is a separate int64 in newer clients.
    // Test a verified catalog track, never a library persistent ID.
    if (s->store_id && s->lyrics_available)
      number(w, 104, s->store_id);
  }
  end(w, meta);
  if (s->art_len)
    bytes(w, 3, s->art, s->art_len);
  text(w, 11, s->item);
  unsigned width, height;
  if (mrp_art_size(s->art, s->art_len, &width, &height)) {
    number(w, 13, width);
    number(w, 14, height);
  }
  end(w, item);
}

bool mrp_queue_matches(const mrp_request_t *req, const char *item) {
  if (!req->by_id)
    return true;
  if (!item || !*item)
    return false;
  // Reuse the validated request body instead of allocating an ID list.
  size_t len = strlen(item);
  view_t body = {req->request, req->request_len};
  while (body.n) {
    field_t f;
    if (!field(&body, &f))
      return false;
    if (f.number == 12 && f.wire == 2 && f.data.n == len &&
        !memcmp(f.data.p, item, len))
      return true;
  }
  return false;
}

static void state(writer_t *w, const mrp_state_t *s, const mrp_request_t *req) {
  size_t m = begin(w, 9);
  if (!req) {
    size_t commands = begin(w, 2);
    for (unsigned i = 1; i <= 6; ++i) {
      size_t cmd = begin(w, 1);
      number(w, 1, i);
      number(w, 2, 1);
      end(w, cmd);
    }
    if (s->duration) {
      size_t seek = begin(w, 1);
      number(w, 1, MRP_SEEK_TO_POSITION);
      number(w, 2, 1);
      number(w, 16, 1); // canScrub
      end(w, seek);
    }
    end(w, commands);
  }
  size_t queue = begin(w, 3);
  number(w, 1, 0);
  // Complete stale requests with an empty queue, never the next song.
  if (!req || mrp_queue_matches(req, s->item))
    content_item(w, 2, s, !req || req->include_metadata);
  if (req) {
    text(w, 4, req->queue_id[0] ? req->queue_id : req->id);
    path(w, 5, true);
  }
  text(w, 7, "Fable");
  end(w, queue);
  // Artwork replies complete a queue request, not a new player update.
  if (!req) {
    text(w, 5, "Music");
    number(w, 6, s->paused ? 2 : 1);
  }
  size_t caps = begin(w, 8);
  if (!req) {
    number(w, 1, 1); // requestByRange
    number(w, 2, 1); // requestByIdentifiers
  }
  end(w, caps);
  path(w, 9, false);
  if (req) {
    // iOS sets returnContentItemAssetsInUserCompletion on the completed
    // request even when the controller omitted it or sent false. Preserve
    // the other fields, including the controller's original player path.
    size_t completion = begin(w, 10);
    view_t body = {req->request, req->request_len};
    while (body.n) {
      const uint8_t *start = body.p;
      field_t f;
      if (!field(&body, &f)) {
        w->failed = true;
        return;
      }
      if (f.number != 13)
        put(w, start, body.p - start);
    }
    number(w, 13, 1);
    end(w, completion);
  }
  end(w, m);
}

size_t mrp_encode(uint8_t *buf, size_t cap, unsigned type, const char *uuid,
                  const mrp_request_t *req, const mrp_state_t *s, bool ok) {
  writer_t out = {.p = buf, .cap = cap}, *w = &out;
  size_t frame = begin(w, 0);
  number(w, 1, type);
  if (req)
    text(w, 2, req->id);
  if (!ok)
    number(w, 4, 6);
  size_t m;
  switch (type) {
  case MRP_DEVICE:
    device(w, s);
    break;
  case MRP_STATE:
    state(w, s, req);
    break;
  case MRP_UPDATE_ITEM:
    // The catalog probe updates an existing item without another JPEG.
    if (!s->art_len && !(s->store_id && s->lyrics_available))
      return 0;
    m = begin(w, 60);
    content_item(w, 1, s, true);
    path(w, 2, false);
    end(w, m);
    break;
  case MRP_OUTPUT:
    output(w, s);
    break;
  case MRP_CLIENT:
  case MRP_UPDATE_CLIENT:
    m = begin(w, type == MRP_CLIENT ? 50 : 59);
    client(w, 1, type == MRP_UPDATE_CLIENT);
    end(w, m);
    break;
  case MRP_PLAYER:
    m = begin(w, 51);
    path(w, 1, false);
    end(w, m);
    break;
  case MRP_RESULT:
    m = begin(w, 7);
    number(w, 1, ok ? 0 : 10);
    number(w, 2, ok ? 0 : 2);
    if (req)
      text(w, 4, req->id);
    path(w, 5, false);
    end(w, m);
    break;
  case MRP_AVAILABLE:
  case MRP_CAPABILITIES: {
    m = begin(w, type == MRP_AVAILABLE ? 22 : 68);
    size_t c = type == MRP_AVAILABLE ? 0 : begin(w, 1);
    number(w, 1, 1);
    number(w, 2, 2);
    if (c) {
      end(w, c);
      text(w, 3, s->group);
      text(w, 4, s->output);
    }
    end(w, m);
    break;
  }
  case MRP_VOLUME:
    m = begin(w, 56);
    real32(w, 1, s->volume);
    text(w, 2, s->group);
    text(w, 3, s->output);
    end(w, m);
    break;
  case 0:
    break;
  default:
    return 0;
  }
  text(w, 85, uuid);
  end(w, frame);
  return w->failed ? 0 : w->n;
}
