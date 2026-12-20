// SPDX-License-Identifier: GPL-3.0-or-later
#include "mrp_artwork.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_enc.h"
#include "mrp_codec.h"
#include <stdlib.h>

// Mac Music sends 512 px covers even for the small Control Center card.
// Bound both work and scratch space to this one input and output geometry.
enum { SIDE = 320, RGB_BYTES = SIDE * SIDE * 3 };

static bool decode(uint8_t *jpeg, size_t len, uint8_t *rgb) {
  jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
  config.scale = (jpeg_resolution_t){SIDE, SIDE};
  jpeg_dec_handle_t decoder = NULL;
  if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK)
    return false;

  jpeg_dec_io_t io = {.inbuf = jpeg, .inbuf_len = len, .outbuf = rgb};
  // The source dimensions were checked in the JPEG SOF. The decoder
  // reports output geometry with scaling on. Validate the output buffer
  // size before allowing it to write into the controller's scratch space.
  jpeg_dec_header_info_t header = {0};
  int needed = 0;
  jpeg_error_t err = jpeg_dec_parse_header(decoder, &io, &header);
  if (err == JPEG_ERR_OK)
    err = jpeg_dec_get_outbuf_len(decoder, &needed);
  bool ok = err == JPEG_ERR_OK && needed == RGB_BYTES;
  if (ok) {
    err = jpeg_dec_process(decoder, &io);
    ok = err == JPEG_ERR_OK && io.out_size == RGB_BYTES;
  }
  ESP_LOGD("mrp_relay", "JPEG %ux%u need=%d decoded=%d status=%d", header.width,
           header.height, needed, io.out_size, err);
  jpeg_dec_close(decoder);
  return ok;
}

size_t mrp_artwork_preview(uint8_t *jpeg, size_t len, uint8_t *out,
                           size_t cap) {
  unsigned w, h;
  if (!mrp_art_size(jpeg, len, &w, &h) || jpeg[0] != 0xff || w != 512 ||
      h != 512)
    return 0;
  uint8_t *rgb = heap_caps_aligned_alloc(16, RGB_BYTES,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!rgb)
    return 0;
  int size = 0;
  if (decode(jpeg, len, rgb)) {
    jpeg_enc_config_t config = DEFAULT_JPEG_ENC_CONFIG();
    config.src_type = JPEG_PIXEL_FORMAT_RGB888;
    config.width = config.height = SIDE;
    config.quality = 76;
    jpeg_enc_handle_t encoder = NULL;
    if (jpeg_enc_open(&config, &encoder) == JPEG_ERR_OK) {
      jpeg_error_t err =
          jpeg_enc_process(encoder, rgb, RGB_BYTES, out, cap, &size);
      if (err != JPEG_ERR_OK) {
        ESP_LOGD("mrp_relay", "JPEG encode status=%d", err);
        size = 0;
      }
      jpeg_enc_close(encoder);
    }
  }
  free(rgb);
  return size > 0 && (size_t)size <= cap && mrp_art_size(out, size, &w, &h) &&
                 w == SIDE && h == SIDE
             ? (size_t)size
             : 0;
}
