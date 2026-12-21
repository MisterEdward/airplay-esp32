// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <inttypes.h>
#include <string.h>

#include "plist.h"

// Binary plist object types (high nibble of marker byte)
#define BPLIST_NULL    0x00
#define BPLIST_BOOL    0x00
#define BPLIST_INT     0x10
#define BPLIST_REAL    0x20
#define BPLIST_DATE    0x30
#define BPLIST_DATA    0x40
#define BPLIST_STRING  0x50
#define BPLIST_UNICODE 0x60
#define BPLIST_UID     0x80
#define BPLIST_ARRAY   0xA0
#define BPLIST_SET     0xC0
#define BPLIST_DICT    0xD0

static uint64_t read_be_int(const uint8_t *data, size_t bytes) {
  uint64_t val = 0;
  for (size_t i = 0; i < bytes; i++) {
    val = (val << 8) | data[i];
  }
  return val;
}

static bool bplist_parse_trailer(const uint8_t *plist, size_t plist_len,
                                 uint8_t *offset_size, uint8_t *ref_size,
                                 uint64_t *num_objects, uint64_t *top_object,
                                 uint64_t *offset_table_offset) {
  if (plist_len < 32) {
    return false;
  }

  const uint8_t *trailer = plist + plist_len - 32;

  *offset_size = trailer[6];
  *ref_size = trailer[7];
  *num_objects = read_be_int(trailer + 8, 8);
  *top_object = read_be_int(trailer + 16, 8);
  *offset_table_offset = read_be_int(trailer + 24, 8);

  return (*offset_size > 0 && *offset_size <= 8 && *ref_size > 0 &&
          *ref_size <= 8 && *offset_table_offset < plist_len);
}

// A plist whose trailer has been checked. Every plist here comes from the
// network, some before pairing, so nothing in it is trusted: objects are only
// reached through bplist_doc_object(), and `len` ends at the offset table.
typedef struct {
  const uint8_t *plist;
  size_t len;
  uint8_t offset_size;
  uint8_t ref_size;
  uint64_t num_objects;
  uint64_t offset_table;
  uint64_t top; // offset of the top object
} bplist_doc_t;

// References of an array, or the keys and then the values of a dictionary.
typedef struct {
  const uint8_t *refs;
  size_t count;
} bplist_items_t;

// Offset of object `idx`, refusing indices outside the offset table.
static bool bplist_doc_object(const bplist_doc_t *doc, uint64_t idx,
                              uint64_t *offset) {
  if (idx >= doc->num_objects) {
    return false;
  }
  *offset = read_be_int(doc->plist + doc->offset_table +
                            (size_t)idx * doc->offset_size,
                        doc->offset_size);
  return *offset >= 8 && *offset < doc->len;
}

static bool bplist_open(const uint8_t *plist, size_t plist_len,
                        bplist_doc_t *doc) {
  uint64_t top = 0;
  if (!plist || plist_len < 40 || memcmp(plist, "bplist00", 8) != 0 ||
      !bplist_parse_trailer(plist, plist_len, &doc->offset_size, &doc->ref_size,
                            &doc->num_objects, &top, &doc->offset_table) ||
      doc->offset_table > plist_len - 32 ||
      doc->num_objects >
          (plist_len - 32 - doc->offset_table) / doc->offset_size) {
    return false;
  }
  doc->plist = plist;
  doc->len = (size_t)doc->offset_table;
  return bplist_doc_object(doc, top, &doc->top);
}

// Type, element count and position of the contents of a string, data, array
// or dictionary. The count is not yet checked against the length.
static bool bplist_read_header(const uint8_t *plist, size_t plist_len,
                               uint64_t offset, uint8_t *type, uint64_t *count,
                               size_t *contents) {
  if (offset >= plist_len) {
    return false;
  }
  size_t pos = (size_t)offset;
  const uint8_t marker = plist[pos++];
  *type = marker & 0xF0;
  *count = marker & 0x0F;
  if (*count == 0x0F) {
    if (pos >= plist_len || (plist[pos] & 0xF0) != BPLIST_INT) {
      return false;
    }
    const size_t len_bytes = (size_t)1 << (plist[pos++] & 0x0F);
    if (len_bytes > 8 || len_bytes > plist_len - pos) {
      return false;
    }
    *count = read_be_int(plist + pos, len_bytes);
    pos += len_bytes;
  }
  *contents = pos;
  return true;
}

// Bounds of a data object inside the plist.
static bool bplist_data_span(const uint8_t *plist, size_t plist_len,
                             uint64_t offset, size_t *pos, size_t *len) {
  uint8_t type;
  uint64_t count;
  if (!bplist_read_header(plist, plist_len, offset, &type, &count, pos) ||
      type != BPLIST_DATA || count > plist_len - *pos) {
    return false;
  }
  *len = (size_t)count;
  return true;
}

// Bounds of a string. `len` is in characters, two bytes each when wide.
static bool bplist_string_span(const uint8_t *plist, size_t plist_len,
                               uint64_t offset, size_t *pos, size_t *len,
                               bool *wide) {
  uint8_t type;
  uint64_t count;
  if (!bplist_read_header(plist, plist_len, offset, &type, &count, pos) ||
      (type != BPLIST_STRING && type != BPLIST_UNICODE)) {
    return false;
  }
  *wide = type == BPLIST_UNICODE;
  if (count > (plist_len - *pos) / (*wide ? 2 : 1)) {
    return false;
  }
  *len = (size_t)count;
  return true;
}

static bool bplist_read_string(const uint8_t *plist, size_t plist_len,
                               uint64_t offset, char *out,
                               size_t out_capacity) {
  size_t pos;
  size_t len;
  bool wide;
  if (!bplist_string_span(plist, plist_len, offset, &pos, &len, &wide) ||
      len >= out_capacity) {
    return false;
  }
  if (!wide) {
    memcpy(out, plist + pos, len);
  } else {
    for (size_t i = 0; i < len; i++) {
      uint16_t code =
          (uint16_t)(plist[pos + i * 2] << 8) | plist[pos + i * 2 + 1];
      if (code > 0x7F) {
        return false;
      }
      out[i] = (char)code;
    }
  }
  out[len] = '\0';
  return true;
}

static bool bplist_read_data(const uint8_t *plist, size_t plist_len,
                             uint64_t offset, uint8_t *out, size_t out_capacity,
                             size_t *out_len) {
  size_t pos;
  size_t len;
  if (!bplist_data_span(plist, plist_len, offset, &pos, &len) ||
      len > out_capacity) {
    return false;
  }
  memcpy(out, plist + pos, len);
  *out_len = len;
  return true;
}

static bool bplist_read_int(const uint8_t *plist, size_t plist_len,
                            uint64_t offset, int64_t *out) {
  if (offset >= plist_len) {
    return false;
  }

  uint8_t marker = plist[offset];
  uint8_t type = marker & 0xF0;

  if (type == BPLIST_INT) {
    size_t len = 1 << (marker & 0x0F);
    if (offset + 1 + len > plist_len) {
      return false;
    }
    *out = (int64_t)read_be_int(plist + offset + 1, len);
    return true;
  }

  return false;
}

static bool bplist_read_real(const uint8_t *plist, size_t plist_len,
                             uint64_t offset, double *out) {
  if (offset >= plist_len) {
    return false;
  }

  uint8_t marker = plist[offset];
  uint8_t type = marker & 0xF0;

  if (type == BPLIST_REAL) {
    size_t len = 1 << (marker & 0x0F);
    if (offset + 1 + len > plist_len) {
      return false;
    }

    if (len == 4) {
      uint32_t bits = (uint32_t)read_be_int(plist + offset + 1, 4);
      float f;
      memcpy(&f, &bits, sizeof(f));
      *out = (double)f;
      return true;
    } else if (len == 8) {
      uint64_t bits = read_be_int(plist + offset + 1, 8);
      memcpy(out, &bits, sizeof(*out));
      return true;
    }
  }

  return false;
}

// The references of a container of `type`, all inside the plist.
static bool bplist_doc_items(const bplist_doc_t *doc, uint64_t offset,
                             uint8_t type, bplist_items_t *items) {
  uint8_t found;
  uint64_t count;
  size_t pos;
  if (!bplist_read_header(doc->plist, doc->len, offset, &found, &count, &pos) ||
      found != type) {
    return false;
  }
  const size_t entry = (type == BPLIST_DICT ? 2U : 1U) * doc->ref_size;
  if (count > (doc->len - pos) / entry) {
    return false;
  }
  items->refs = doc->plist + pos;
  items->count = (size_t)count;
  return true;
}

// Offset of reference `i`. In a dictionary, value i is reference count + i.
static bool bplist_doc_item(const bplist_doc_t *doc,
                            const bplist_items_t *items, size_t i,
                            uint64_t *offset) {
  return bplist_doc_object(
      doc, read_be_int(items->refs + i * doc->ref_size, doc->ref_size), offset);
}

static bool bplist_doc_key(const bplist_doc_t *doc, const bplist_items_t *items,
                           size_t i, char *key, size_t capacity) {
  uint64_t offset;
  return bplist_doc_item(doc, items, i, &offset) &&
         bplist_read_string(doc->plist, doc->len, offset, key, capacity);
}

static bool bplist_doc_lookup(const bplist_doc_t *doc, uint64_t dict_offset,
                              const char *key, uint64_t *value_offset) {
  bplist_items_t items;
  if (!bplist_doc_items(doc, dict_offset, BPLIST_DICT, &items)) {
    return false;
  }
  for (size_t i = 0; i < items.count; i++) {
    char found[64];
    if (bplist_doc_key(doc, &items, i, found, sizeof(found)) &&
        strcmp(found, key) == 0) {
      return bplist_doc_item(doc, &items, items.count + i, value_offset);
    }
  }
  return false;
}

// Find `key` in the dictionary stored under top-level `dict_key`, or in the
// top-level dictionary itself when dict_key is NULL.
static bool bplist_find_nested(const uint8_t *plist, size_t plist_len,
                               const char *dict_key, const char *key,
                               bplist_doc_t *doc, uint64_t *value_offset) {
  if (!bplist_open(plist, plist_len, doc)) {
    return false;
  }
  uint64_t dict = doc->top;
  if (dict_key && !bplist_doc_lookup(doc, dict, dict_key, &dict)) {
    return false;
  }
  return bplist_doc_lookup(doc, dict, key, value_offset);
}

// `budget` bounds the containers visited: they may refer to each other, and
// depth alone would still allow an exponential walk.
static bool bplist_find_data_recursive(const bplist_doc_t *doc, uint64_t offset,
                                       const char *key, uint8_t *out_data,
                                       size_t out_capacity, size_t *out_len,
                                       int depth, unsigned *budget) {
  const uint8_t type = doc->plist[offset] & 0xF0;
  if (type != BPLIST_DICT && type != BPLIST_ARRAY && type != BPLIST_SET) {
    return false;
  }
  bplist_items_t items;
  if (depth > 10 || *budget == 0 ||
      !bplist_doc_items(doc, offset, type, &items)) {
    return false;
  }
  --*budget;

  size_t first = 0;
  if (type == BPLIST_DICT) {
    uint64_t value;
    if (bplist_doc_lookup(doc, offset, key, &value)) {
      return bplist_read_data(doc->plist, doc->len, value, out_data,
                              out_capacity, out_len);
    }
    first = items.count;
  }
  for (size_t i = 0; i < items.count; i++) {
    uint64_t child;
    if (bplist_doc_item(doc, &items, first + i, &child) &&
        bplist_find_data_recursive(doc, child, key, out_data, out_capacity,
                                   out_len, depth + 1, budget)) {
      return true;
    }
  }
  return false;
}

bool bplist_find_data(const uint8_t *plist, size_t plist_len, const char *key,
                      uint8_t *out_data, size_t out_capacity, size_t *out_len) {
  bplist_doc_t doc;
  uint64_t offset;
  return bplist_find_nested(plist, plist_len, NULL, key, &doc, &offset) &&
         bplist_read_data(plist, doc.len, offset, out_data, out_capacity,
                          out_len);
}

bool bplist_find_data_deep(const uint8_t *plist, size_t plist_len,
                           const char *key, uint8_t *out_data,
                           size_t out_capacity, size_t *out_len) {
  bplist_doc_t doc;
  unsigned budget = 256; // a SETUP body holds a few dozen containers
  return bplist_open(plist, plist_len, &doc) &&
         bplist_find_data_recursive(&doc, doc.top, key, out_data, out_capacity,
                                    out_len, 0, &budget);
}

bool bplist_find_int(const uint8_t *plist, size_t plist_len, const char *key,
                     int64_t *out_value) {
  return bplist_find_nested_int(plist, plist_len, NULL, key, out_value);
}

bool bplist_find_real(const uint8_t *plist, size_t plist_len, const char *key,
                      double *out_value) {
  bplist_doc_t doc;
  uint64_t offset;
  if (!bplist_find_nested(plist, plist_len, NULL, key, &doc, &offset)) {
    return false;
  }
  if (bplist_read_real(plist, doc.len, offset, out_value)) {
    return true;
  }
  int64_t int_val = 0;
  if (bplist_read_int(plist, doc.len, offset, &int_val)) {
    *out_value = (double)int_val;
    return true;
  }
  return false;
}

bool bplist_find_string(const uint8_t *plist, size_t plist_len, const char *key,
                        char *out_str, size_t out_capacity) {
  return bplist_find_nested_string(plist, plist_len, NULL, key, out_str,
                                   out_capacity);
}

static bool bplist_open_streams(const uint8_t *plist, size_t plist_len,
                                bplist_doc_t *doc, bplist_items_t *streams) {
  uint64_t offset;
  return bplist_find_nested(plist, plist_len, NULL, "streams", doc, &offset) &&
         bplist_doc_items(doc, offset, BPLIST_ARRAY, streams);
}

// The dictionary of stream `index`.
static bool bplist_open_stream(const uint8_t *plist, size_t plist_len,
                               size_t index, bplist_doc_t *doc,
                               bplist_items_t *stream) {
  bplist_items_t streams;
  uint64_t offset;
  return bplist_open_streams(plist, plist_len, doc, &streams) &&
         index < streams.count &&
         bplist_doc_item(doc, &streams, index, &offset) &&
         bplist_doc_items(doc, offset, BPLIST_DICT, stream);
}

bool bplist_get_streams_count(const uint8_t *plist, size_t plist_len,
                              size_t *count) {
  if (!count) {
    return false;
  }
  *count = 0;
  bplist_doc_t doc;
  bplist_items_t streams;
  if (!bplist_open_streams(plist, plist_len, &doc, &streams)) {
    return false;
  }
  *count = streams.count;
  return true;
}

bool bplist_get_stream_info(const uint8_t *plist, size_t plist_len,
                            size_t index, int64_t *type, size_t *ekey_len,
                            size_t *eiv_len, size_t *shk_len) {
  if (!type) {
    return false;
  }
  *type = -1;
  if (ekey_len) {
    *ekey_len = 0;
  }
  if (eiv_len) {
    *eiv_len = 0;
  }
  if (shk_len) {
    *shk_len = 0;
  }

  bplist_doc_t doc;
  bplist_items_t stream;
  if (!bplist_open_stream(plist, plist_len, index, &doc, &stream)) {
    return false;
  }
  for (size_t i = 0; i < stream.count; i++) {
    char key[32];
    uint64_t value;
    if (!bplist_doc_key(&doc, &stream, i, key, sizeof(key)) ||
        !bplist_doc_item(&doc, &stream, stream.count + i, &value)) {
      continue;
    }
    size_t *len = strcmp(key, "ekey") == 0  ? ekey_len
                  : strcmp(key, "eiv") == 0 ? eiv_len
                  : strcmp(key, "shk") == 0 ? shk_len
                                            : NULL;
    size_t pos;
    size_t found;
    if (strcmp(key, "type") == 0) {
      bplist_read_int(plist, doc.len, value, type);
    } else if (len && bplist_data_span(plist, doc.len, value, &pos, &found)) {
      *len = found;
    }
  }
  return *type != -1;
}

bool bplist_get_stream_kv_info(const uint8_t *plist, size_t plist_len,
                               size_t index, bplist_kv_info_t *out,
                               size_t out_capacity, size_t *out_count) {
  if (!out || out_capacity == 0 || !out_count) {
    return false;
  }
  *out_count = 0;

  bplist_doc_t doc;
  bplist_items_t stream;
  if (!bplist_open_stream(plist, plist_len, index, &doc, &stream)) {
    return false;
  }
  for (size_t i = 0; i < stream.count && *out_count < out_capacity; i++) {
    char key[64];
    uint64_t value;
    if (!bplist_doc_key(&doc, &stream, i, key, sizeof(key)) ||
        !bplist_doc_item(&doc, &stream, stream.count + i, &value)) {
      continue;
    }
    bplist_kv_info_t *info = &out[(*out_count)++];
    memset(info, 0, sizeof(*info));
    strlcpy(info->key, key, sizeof(info->key));

    size_t pos;
    bool wide;
    switch (plist[value] & 0xF0) {
    case BPLIST_INT:
      info->value_type = BPLIST_VALUE_INT;
      bplist_read_int(plist, doc.len, value, &info->int_value);
      break;
    case BPLIST_DATA:
      info->value_type = BPLIST_VALUE_DATA;
      bplist_data_span(plist, doc.len, value, &pos, &info->value_len);
      break;
    case BPLIST_STRING:
    case BPLIST_UNICODE:
      info->value_type = BPLIST_VALUE_STRING;
      bplist_string_span(plist, doc.len, value, &pos, &info->value_len, &wide);
      break;
    case BPLIST_UID:
      info->value_type = BPLIST_VALUE_UID;
      break;
    case BPLIST_ARRAY:
      info->value_type = BPLIST_VALUE_ARRAY;
      break;
    case BPLIST_DICT:
      info->value_type = BPLIST_VALUE_DICT;
      break;
    default:
      break;
    }
  }
  return *out_count > 0;
}

bool bplist_find_stream_crypto(const uint8_t *plist, size_t plist_len,
                               int64_t stream_type, uint8_t *ekey,
                               size_t ekey_capacity, size_t *ekey_len,
                               uint8_t *eiv, size_t eiv_capacity,
                               size_t *eiv_len, uint8_t *shk,
                               size_t shk_capacity, size_t *shk_len) {
  bool found = false;

  if (ekey_len) {
    *ekey_len = 0;
  }
  if (eiv_len) {
    *eiv_len = 0;
  }
  if (shk_len) {
    *shk_len = 0;
  }

  size_t stream_count = 0;
  if (!bplist_get_streams_count(plist, plist_len, &stream_count)) {
    return false;
  }

  for (size_t i = 0; i < stream_count; i++) {
    int64_t type = -1;
    size_t local_ekey_len = 0;
    size_t local_eiv_len = 0;
    size_t local_shk_len = 0;

    if (!bplist_get_stream_info(plist, plist_len, i, &type, &local_ekey_len,
                                &local_eiv_len, &local_shk_len)) {
      continue;
    }

    if (type != stream_type) {
      continue;
    }

    uint8_t temp_buf[512];
    size_t temp_len = 0;

    if (ekey && local_ekey_len > 0 && ekey_len) {
      if (bplist_find_data(plist, plist_len, "ekey", temp_buf, sizeof(temp_buf),
                           &temp_len)) {
        size_t copy_len = temp_len < ekey_capacity ? temp_len : ekey_capacity;
        memcpy(ekey, temp_buf, copy_len);
        *ekey_len = copy_len;
        found = true;
      }
    }

    if (eiv && local_eiv_len > 0 && eiv_len) {
      if (bplist_find_data(plist, plist_len, "eiv", temp_buf, sizeof(temp_buf),
                           &temp_len)) {
        size_t copy_len = temp_len < eiv_capacity ? temp_len : eiv_capacity;
        memcpy(eiv, temp_buf, copy_len);
        *eiv_len = copy_len;
        found = true;
      }
    }

    if (shk && local_shk_len > 0 && shk_len) {
      if (bplist_find_data(plist, plist_len, "shk", temp_buf, sizeof(temp_buf),
                           &temp_len)) {
        size_t copy_len = temp_len < shk_capacity ? temp_len : shk_capacity;
        memcpy(shk, temp_buf, copy_len);
        *shk_len = copy_len;
        found = true;
      }
    }

    break;
  }

  return found;
}

// ========================================
// Lookups inside a nested dictionary
// ========================================

bool bplist_find_nested_bool(const uint8_t *plist, size_t plist_len,
                             const char *dict_key, const char *key,
                             bool *out_value) {
  bplist_doc_t doc;
  uint64_t offset = 0;
  if (!bplist_find_nested(plist, plist_len, dict_key, key, &doc, &offset)) {
    return false;
  }
  const uint8_t marker = plist[offset];
  if (marker == 0x08 || marker == 0x09) {
    *out_value = marker == 0x09;
    return true;
  }
  // Some senders encode flags as integers.
  int64_t value = 0;
  if (bplist_read_int(plist, doc.len, offset, &value)) {
    *out_value = value != 0;
    return true;
  }
  return false;
}

bool bplist_find_nested_int(const uint8_t *plist, size_t plist_len,
                            const char *dict_key, const char *key,
                            int64_t *out_value) {
  bplist_doc_t doc;
  uint64_t offset = 0;
  return bplist_find_nested(plist, plist_len, dict_key, key, &doc, &offset) &&
         bplist_read_int(plist, doc.len, offset, out_value);
}

bool bplist_find_nested_string(const uint8_t *plist, size_t plist_len,
                               const char *dict_key, const char *key,
                               char *out_str, size_t out_capacity) {
  bplist_doc_t doc;
  uint64_t offset = 0;
  return bplist_find_nested(plist, plist_len, dict_key, key, &doc, &offset) &&
         bplist_read_string(plist, doc.len, offset, out_str, out_capacity);
}

bool bplist_find_nested_data_ref(const uint8_t *plist, size_t plist_len,
                                 const char *dict_key, const char *key,
                                 const uint8_t **out, size_t *out_len) {
  bplist_doc_t doc;
  uint64_t offset = 0;
  size_t pos;
  if (!bplist_find_nested(plist, plist_len, dict_key, key, &doc, &offset) ||
      !bplist_data_span(plist, doc.len, offset, &pos, out_len)) {
    return false;
  }
  *out = plist + pos;
  return true;
}

size_t bplist_for_each_string(const uint8_t *plist, size_t plist_len,
                              void (*fn)(const char *str, void *ctx),
                              void *ctx) {
  bplist_doc_t doc;
  if (!fn || !bplist_open(plist, plist_len, &doc)) {
    return 0;
  }
  size_t calls = 0;
  for (uint64_t i = 0; i < doc.num_objects; i++) {
    uint64_t offset = 0;
    char str[64];
    if (!bplist_doc_object(&doc, i, &offset)) {
      break;
    }
    const uint8_t type = plist[offset] & 0xF0;
    if ((type == BPLIST_STRING || type == BPLIST_UNICODE) &&
        bplist_read_string(plist, doc.len, offset, str, sizeof(str))) {
      fn(str, ctx);
      calls++;
    }
  }
  return calls;
}
