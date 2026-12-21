// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Only the subset needed to drive the existing AirPlay remote and report
// the web player's state. Field numbers follow pyatv's MRP protobuf schemas.
enum {
  MRP_COMMAND = 1,
  MRP_RESULT = 2,
  MRP_STATE = 4,
  MRP_DEVICE = 15,
  MRP_SUBSCRIBE = 16,
  MRP_AVAILABLE = 17,
  MRP_QUEUE = 32,
  MRP_CONNECTION = 38,
  MRP_CLIENT = 46,
  MRP_PLAYER = 47,
  MRP_SET_VOLUME = 51,
  MRP_VOLUME = 52,
  MRP_UPDATE_CLIENT = 55,
  MRP_UPDATE_ITEM = 56,
  MRP_CAPABILITIES = 64,
  MRP_OUTPUT = 65
};

// SendCommandMessage uses different numbers from the AirPlay event plist.
enum { MRP_SEEK_TO_POSITION = 45 };

typedef struct {
  uint32_t type, command;
  double seek_seconds;
  bool has_seek;
  char id[65], output[65];
  float volume;
  bool now_playing, volume_updates, output_updates;
  char queue_id[65];
  bool include_metadata, include_lyrics, by_id;
  int artwork_width, artwork_height;
  const uint8_t *request;
  size_t request_len;
} mrp_request_t;

// Experimental presentation of the Mac fallback to a remote controller.
typedef enum {
  MRP_PROFILE_MAC = 0,
  MRP_PROFILE_CATALOG = 1,
  MRP_PROFILE_HOMEPOD = 2,
} mrp_profile_t;

typedef struct {
  mrp_profile_t profile;
  const char *name, *model, *group, *output, *title, *artist, *album;
  const char *item, *art_id, *endpoint, *sender_group;
  float volume;
  uint32_t duration;
  double position;
  uint64_t store_id;
  bool lyrics_available;
  bool paused, has_art;
  const uint8_t *art;
  size_t art_len;
} mrp_state_t;

// Receiver-initiated stream for a Mac sender. The SETUP values are
// independent of any phone's DEVICE_INFO or playback subscription.
typedef struct {
  char name[48], build[32], session[64], group[64];
  char speaker[64], model[48];
} mrp_mac_t;

size_t mrp_mac_encode(uint8_t *buf, size_t cap, unsigned type,
                      const mrp_mac_t *mac, const char *device,
                      const char *request, const char *uuid);

// Read the dimensions of the original encoded cover without decoding pixels.
bool mrp_art_size(const uint8_t *art, size_t n, unsigned *width,
                  unsigned *height);

bool mrp_next(const uint8_t **data, size_t *len, mrp_request_t *req);

// Only the current item is available, even for requests with multiple IDs.
bool mrp_queue_matches(const mrp_request_t *req, const char *item);

// Write a single framed response or notification. A queue response carries
// its original request, so the caller owns the input until this returns.
size_t mrp_encode(uint8_t *buf, size_t cap, unsigned type, const char *uuid,
                  const mrp_request_t *req, const mrp_state_t *state, bool ok);
