#include "bplist_dump.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define DUMP_MAX_DEPTH  10
#define DUMP_MAX_VISITS 600
#define DUMP_STR_SHOWN  48
#define DUMP_KEY_MAX    64

typedef struct {
  const uint8_t *p;
  size_t len;
  size_t body_end; /* offset table start */
  uint8_t osz;
  uint8_t rsz;
  uint64_t nobj;
  uint64_t otab;
  char *out;
  size_t cap;
  size_t pos;
  int visits;
  bool full;
} dump_ctx_t;

static uint64_t be(const uint8_t *d, size_t n) {
  uint64_t v = 0;
  for (size_t i = 0; i < n; i++) {
    v = (v << 8) | d[i];
  }
  return v;
}

static void emit(dump_ctx_t *c, const char *fmt, ...) {
  if (c->full || c->cap == 0) {
    return;
  }
  size_t room = c->cap - c->pos;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(c->out + c->pos, room, fmt, ap);
  va_end(ap);
  if (n < 0) {
    n = 0;
  }
  if ((size_t)n >= room) {
    /* Replace the clipped tail with a marker. */
    c->full = true;
    const char *mark = "...\n";
    size_t m = strlen(mark);
    if (c->cap > m) {
      memcpy(c->out + c->cap - m - 1, mark, m + 1);
      c->pos = c->cap - 1;
    } else {
      c->out[c->cap - 1] = '\0';
      c->pos = c->cap - 1;
    }
    return;
  }
  c->pos += (size_t)n;
}

static void indent(dump_ctx_t *c, int depth, const char *key) {
  emit(c, "%*s", depth * 2, "");
  if (key) {
    emit(c, "%s: ", key);
  } else {
    emit(c, "- ");
  }
}

static bool obj_offset(const dump_ctx_t *c, uint64_t idx, size_t *off) {
  if (idx >= c->nobj) {
    return false;
  }
  uint64_t at = c->otab + idx * c->osz;
  if (at + c->osz > c->len - 32) {
    return false;
  }
  uint64_t o = be(c->p + at, c->osz);
  if (o < 8 || o >= c->body_end) {
    return false;
  }
  *off = (size_t)o;
  return true;
}

/* Element count of the object at off; *data is where its payload starts. */
static bool obj_count(const dump_ctx_t *c, size_t off, uint64_t *count,
                      size_t *data) {
  uint8_t marker = c->p[off];
  uint64_t n = marker & 0x0F;
  size_t pos = off + 1;
  if (n == 0x0F) {
    if (pos >= c->body_end) {
      return false;
    }
    uint8_t lm = c->p[pos++];
    if ((lm & 0xF0) != 0x10 || (lm & 0x0F) > 3) {
      return false;
    }
    size_t lb = (size_t)1 << (lm & 0x0F);
    if (pos + lb > c->body_end) {
      return false;
    }
    n = be(c->p + pos, lb);
    pos += lb;
  }
  *count = n;
  *data = pos;
  return true;
}

static bool ref_at(const dump_ctx_t *c, size_t pos, uint64_t i, uint64_t *ref) {
  uint64_t at = pos + i * c->rsz;
  if (at + c->rsz > c->body_end) {
    return false;
  }
  *ref = be(c->p + at, c->rsz);
  return true;
}

static bool sensitive(const char *key) {
  /* Exact names: the sender's device name and its PTP clock identity. */
  static const char *exact[] = {"name", "ID", "ClockID"};
  for (size_t e = 0; e < sizeof(exact) / sizeof(exact[0]); e++) {
    if (strcmp(key, exact[e]) == 0) {
      return true;
    }
  }
  static const char *words[] = {"seed",       "token",  "uuid",    "deviceid",
                                "macaddress", "secret", "password"};
  char low[DUMP_KEY_MAX];
  size_t i = 0;
  for (; key[i] && i + 1 < sizeof(low); i++) {
    low[i] = (char)tolower((unsigned char)key[i]);
  }
  low[i] = '\0';
  for (size_t w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
    if (strstr(low, words[w])) {
      return true;
    }
  }
  return false;
}

/* Copy an ASCII-string object into buf for use as a dict key. */
static bool read_key(const dump_ctx_t *c, uint64_t idx, char *buf, size_t cap) {
  size_t off = 0;
  uint64_t n = 0;
  size_t data = 0;
  if (!obj_offset(c, idx, &off) || (c->p[off] & 0xF0) != 0x50 ||
      !obj_count(c, off, &n, &data) || n > c->body_end - data) {
    return false;
  }
  size_t k = n < cap - 1 ? (size_t)n : cap - 1;
  for (size_t i = 0; i < k; i++) {
    uint8_t ch = c->p[data + i];
    buf[i] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '.';
  }
  buf[k] = '\0';
  return true;
}

static bool dump_obj(dump_ctx_t *c, uint64_t idx, int depth, const char *key,
                     bool redact) {
  if (c->full) {
    return true;
  }
  indent(c, depth, key);
  if (depth > DUMP_MAX_DEPTH || ++c->visits > DUMP_MAX_VISITS) {
    emit(c, "(limit)\n");
    return true;
  }
  size_t off = 0;
  if (!obj_offset(c, idx, &off)) {
    emit(c, "! bad object %llu\n", (unsigned long long)idx);
    return false;
  }
  uint8_t marker = c->p[off];
  uint8_t type = marker >> 4;
  uint64_t n = 0;
  size_t data = 0;

  switch (type) {
  case 0x0:
    emit(c, marker == 0x08 ? "false\n" : marker == 0x09 ? "true\n" : "null\n");
    return true;
  case 0x1: {
    size_t nb = (size_t)1 << (marker & 0x0F);
    if (nb > 16 || off + 1 + nb > c->body_end) {
      emit(c, "! bad int\n");
      return false;
    }
    /* 16-byte ints keep their low 8 bytes. */
    const uint8_t *v = c->p + off + 1 + (nb > 8 ? nb - 8 : 0);
    uint64_t u = be(v, nb > 8 ? 8 : nb);
    if (redact) {
      emit(c, "int <redacted>\n");
    } else if (nb >= 8) {
      emit(c, "int %lld\n", (long long)u);
    } else {
      emit(c, "int %llu\n", (unsigned long long)u);
    }
    return true;
  }
  case 0x2:
  case 0x3: {
    size_t nb = (size_t)1 << (marker & 0x0F);
    if ((nb != 4 && nb != 8) || off + 1 + nb > c->body_end) {
      emit(c, "! bad real\n");
      return false;
    }
    double d = 0;
    if (nb == 8) {
      uint64_t u = be(c->p + off + 1, 8);
      memcpy(&d, &u, sizeof(d));
    } else {
      uint32_t u = (uint32_t)be(c->p + off + 1, 4);
      float f = 0;
      memcpy(&f, &u, sizeof(f));
      d = f;
    }
    emit(c, "%s %.9g\n", type == 0x2 ? "real" : "date", d);
    return true;
  }
  case 0x4:
    if (!obj_count(c, off, &n, &data) || data + n > c->body_end) {
      emit(c, "! bad data\n");
      return false;
    }
    emit(c, "data(%llu)\n", (unsigned long long)n);
    return true;
  case 0x5:
  case 0x6: {
    size_t unit = type == 0x5 ? 1 : 2;
    if (!obj_count(c, off, &n, &data) || data + n * unit > c->body_end) {
      emit(c, "! bad string\n");
      return false;
    }
    if (redact) {
      emit(c, "str(%llu) <redacted>\n", (unsigned long long)n);
      return true;
    }
    char s[DUMP_STR_SHOWN + 1];
    size_t k = n < DUMP_STR_SHOWN ? (size_t)n : DUMP_STR_SHOWN;
    for (size_t i = 0; i < k; i++) {
      uint32_t ch =
          unit == 1 ? c->p[data + i] : (uint32_t)be(c->p + data + i * 2, 2);
      s[i] = (ch >= 0x20 && ch < 0x7F && ch != '"') ? (char)ch : '?';
    }
    s[k] = '\0';
    emit(c, "\"%s\"%s\n", s, n > k ? "..." : "");
    return true;
  }
  case 0x8:
    emit(c, "uid\n");
    return true;
  case 0xA:
  case 0xC:
    if (!obj_count(c, off, &n, &data)) {
      emit(c, "! bad array\n");
      return false;
    }
    emit(c, "array[%llu]\n", (unsigned long long)n);
    for (uint64_t i = 0; i < n && !c->full; i++) {
      uint64_t ref = 0;
      if (!ref_at(c, data, i, &ref)) {
        indent(c, depth + 1, NULL);
        emit(c, "! bad ref\n");
        return false;
      }
      if (!dump_obj(c, ref, depth + 1, NULL, redact)) {
        return false;
      }
    }
    return true;
  case 0xD:
    if (!obj_count(c, off, &n, &data)) {
      emit(c, "! bad dict\n");
      return false;
    }
    emit(c, "dict{%llu}\n", (unsigned long long)n);
    for (uint64_t i = 0; i < n && !c->full; i++) {
      uint64_t kref = 0;
      uint64_t vref = 0;
      char kbuf[DUMP_KEY_MAX];
      if (!ref_at(c, data, i, &kref) || !ref_at(c, data, n + i, &vref) ||
          !read_key(c, kref, kbuf, sizeof(kbuf))) {
        indent(c, depth + 1, NULL);
        emit(c, "! bad entry\n");
        return false;
      }
      if (!dump_obj(c, vref, depth + 1, kbuf, redact || sensitive(kbuf))) {
        return false;
      }
    }
    return true;
  default:
    emit(c, "? type 0x%x\n", type);
    return true;
  }
}

size_t bplist_dump_sanitized(const uint8_t *plist, size_t len, char *out,
                             size_t cap) {
  if (!out || cap == 0) {
    return 0;
  }
  out[0] = '\0';
  dump_ctx_t c = {.p = plist, .len = len, .out = out, .cap = cap};
  if (!plist || len < 8 + 32 || memcmp(plist, "bplist00", 8) != 0) {
    emit(&c, "! not a bplist\n");
    return c.pos;
  }
  const uint8_t *t = plist + len - 32;
  c.osz = t[6];
  c.rsz = t[7];
  c.nobj = be(t + 8, 8);
  uint64_t top = be(t + 16, 8);
  c.otab = be(t + 24, 8);
  if (c.osz == 0 || c.osz > 8 || c.rsz == 0 || c.rsz > 8 || c.otab < 8 ||
      c.otab >= len - 32 || c.nobj > (len - 32 - c.otab) / c.osz) {
    emit(&c, "! bad trailer\n");
    return c.pos;
  }
  c.body_end = (size_t)c.otab;
  dump_obj(&c, top, 0, NULL, false);
  return c.pos;
}

/* ---- streamConnections lookup ------------------------------------------ */

static bool init_ctx(dump_ctx_t *c, const uint8_t *plist, size_t len,
                     uint64_t *top) {
  memset(c, 0, sizeof(*c));
  c->p = plist;
  c->len = len;
  if (!plist || len < 8 + 32 || memcmp(plist, "bplist00", 8) != 0) {
    return false;
  }
  const uint8_t *t = plist + len - 32;
  c->osz = t[6];
  c->rsz = t[7];
  c->nobj = be(t + 8, 8);
  *top = be(t + 16, 8);
  c->otab = be(t + 24, 8);
  if (c->osz == 0 || c->osz > 8 || c->rsz == 0 || c->rsz > 8 || c->otab < 8 ||
      c->otab >= len - 32 || c->nobj > (len - 32 - c->otab) / c->osz) {
    return false;
  }
  c->body_end = (size_t)c->otab;
  return true;
}

/* Value ref for key in the dict object idx. */
static bool dict_lookup(const dump_ctx_t *c, uint64_t idx, const char *key,
                        uint64_t *value) {
  size_t off = 0;
  uint64_t n = 0;
  size_t data = 0;
  if (!obj_offset(c, idx, &off) || (c->p[off] & 0xF0) != 0xD0 ||
      !obj_count(c, off, &n, &data) ||
      n > (c->body_end - data) / (2 * c->rsz)) {
    return false;
  }
  for (uint64_t i = 0; i < n; i++) {
    uint64_t kref = 0;
    char kbuf[DUMP_KEY_MAX];
    if (!ref_at(c, data, i, &kref) || !read_key(c, kref, kbuf, sizeof(kbuf))) {
      return false;
    }
    if (strcmp(kbuf, key) == 0) {
      return ref_at(c, data, n + i, value);
    }
  }
  return false;
}

bool bplist_stream_connections(const uint8_t *plist, size_t len,
                               size_t stream_index, uint32_t *mask,
                               bool *dynamic_id) {
  dump_ctx_t c;
  uint64_t top = 0;
  uint64_t streams = 0;
  uint64_t stream = 0;
  uint64_t conns = 0;
  size_t off = 0;
  uint64_t n = 0;
  size_t data = 0;
  *mask = 0;
  *dynamic_id = false;
  if (!init_ctx(&c, plist, len, &top) ||
      !dict_lookup(&c, top, "streams", &streams) ||
      !obj_offset(&c, streams, &off) || (c.p[off] & 0xF0) != 0xA0 ||
      !obj_count(&c, off, &n, &data) || stream_index >= n ||
      !ref_at(&c, data, stream_index, &stream)) {
    return false;
  }
  uint64_t flag = 0;
  if (dict_lookup(&c, stream, "supportsDynamicStreamID", &flag) &&
      obj_offset(&c, flag, &off) && c.p[off] == 0x09) {
    *dynamic_id = true;
  }
  if (!dict_lookup(&c, stream, "streamConnections", &conns) ||
      !obj_offset(&c, conns, &off) || (c.p[off] & 0xF0) != 0xD0 ||
      !obj_count(&c, off, &n, &data)) {
    return false;
  }
  static const struct {
    const char *name;
    uint32_t bit;
  } types[] = {
      {"streamConnectionTypeRTP", BPLIST_CONN_RTP},
      {"streamConnectionTypeRTCP", BPLIST_CONN_RTCP},
      {"streamConnectionTypeAPAP", BPLIST_CONN_APAP},
      {"streamConnectionTypeAPAT", BPLIST_CONN_APAT},
      {"streamConnectionTypeMediaDataControl", BPLIST_CONN_MDC},
  };
  for (uint64_t i = 0; i < n; i++) {
    uint64_t kref = 0;
    char kbuf[DUMP_KEY_MAX];
    if (!ref_at(&c, data, i, &kref) ||
        !read_key(&c, kref, kbuf, sizeof(kbuf))) {
      return false;
    }
    uint32_t bit = BPLIST_CONN_OTHER;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
      if (strcmp(kbuf, types[t].name) == 0) {
        bit = types[t].bit;
      }
    }
    *mask |= bit;
  }
  return true;
}

bool bplist_stream_apap_key(const uint8_t *plist, size_t len) {
  dump_ctx_t c;
  uint64_t top, ref, n, key;
  size_t off, data;
  return init_ctx(&c, plist, len, &top) &&
         dict_lookup(&c, top, "streams", &ref) && obj_offset(&c, ref, &off) &&
         (c.p[off] & 0xF0) == 0xA0 && obj_count(&c, off, &n, &data) && n == 1 &&
         ref_at(&c, data, 0, &ref) && dict_lookup(&c, ref, "shk", &key) &&
         obj_offset(&c, key, &off) && (c.p[off] & 0xF0) == 0x40 &&
         obj_count(&c, off, &n, &data) && n == 32 && data + n <= c.body_end &&
         dict_lookup(&c, ref, "streamConnections", &ref) &&
         dict_lookup(&c, ref, "streamConnectionTypeAPAP", &ref) &&
         dict_lookup(&c, ref, "streamConnectionKeyUseStreamEncryptionKey",
                     &ref) &&
         obj_offset(&c, ref, &off) && c.p[off] == 0x09;
}

bool bplist_stream_mdc_seed(const uint8_t *plist, size_t len,
                            size_t stream_index, uint64_t *seed) {
  dump_ctx_t c;
  uint64_t top = 0;
  uint64_t ref = 0;
  size_t off = 0;
  uint64_t n = 0;
  size_t data = 0;
  if (!init_ctx(&c, plist, len, &top) ||
      !dict_lookup(&c, top, "streams", &ref) || !obj_offset(&c, ref, &off) ||
      (c.p[off] & 0xF0) != 0xA0 || !obj_count(&c, off, &n, &data) ||
      stream_index >= n || !ref_at(&c, data, stream_index, &ref) ||
      !dict_lookup(&c, ref, "streamConnections", &ref) ||
      !dict_lookup(&c, ref, "streamConnectionTypeMediaDataControl", &ref) ||
      !dict_lookup(&c, ref, "streamConnectionKeyEncryptionSeed", &ref) ||
      !obj_offset(&c, ref, &off) || (c.p[off] & 0xF0) != 0x10) {
    return false;
  }
  size_t nb = (size_t)1 << (c.p[off] & 0x0F);
  if (nb > 16 || off + 1 + nb > c.body_end) {
    return false;
  }
  /* 16-byte ints carry the unsigned value in their low 8 bytes. */
  *seed = be(c.p + off + 1 + (nb > 8 ? nb - 8 : 0), nb > 8 ? 8 : nb);
  return true;
}

bool bplist_home_configuration(const uint8_t *plist, size_t len,
                               bplist_home_t *out) {
  dump_ctx_t c;
  uint64_t top, dict, n;
  size_t off, refs;
  if (!init_ctx(&c, plist, len, &top) ||
      !dict_lookup(&c, top, "ConfigurationDictionary", &dict) ||
      !obj_offset(&c, dict, &off) || (plist[off] & 0xf0) != 0xd0 ||
      !obj_count(&c, off, &n, &refs) || n > (c.body_end - refs) / (2 * c.rsz))
    return false;
  bplist_home_t fields = {.enabled = -1, .level = -1, .password_set = -1};
  for (uint64_t i = 0; i < n; i++) {
    uint64_t k, v;
    char key[DUMP_KEY_MAX];
    if (!ref_at(&c, refs, i, &k) || !read_key(&c, k, key, sizeof(key)) ||
        !ref_at(&c, refs, n + i, &v) || !obj_offset(&c, v, &off))
      return false;
    uint8_t marker = plist[off];
    if (!strcmp(key, "Enable_HK_Access_Control")) {
      if (fields.enabled != -1 || (marker != 8 && marker != 9))
        return false;
      fields.enabled = marker == 9;
    } else if (!strcmp(key, "Access_Control_Level")) {
      if (fields.level != -1 || marker < 0x10 || marker > 0x13)
        return false;
      size_t bytes = 1u << (marker & 15);
      if (bytes > c.body_end - off - 1)
        return false;
      uint64_t level = be(plist + off + 1, bytes);
      if (level > 2)
        return false;
      fields.level = (int)level;
    } else if (!strcmp(key, "Password")) {
      uint64_t count;
      size_t pos;
      uint8_t type = marker & 0xf0;
      if (fields.password_set != -1 || (type != 0x50 && type != 0x60) ||
          !obj_count(&c, off, &count, &pos) ||
          count > (c.body_end - pos) / (type == 0x60 ? 2 : 1))
        return false;
      fields.password_set = count != 0;
    }
  }
  *out = fields;
  return true;
}
