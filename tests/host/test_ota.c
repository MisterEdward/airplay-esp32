// Failed updates: they must end, and never change the boot partition.
#include "../../main/network/ota.c"
#include <assert.h>
#include <stdio.h>

int fake_no_psram;
static uint8_t image[10000];
static size_t offset, stop_at;
static int quiet_every, reads, begun, aborted, ended, booted;
static const esp_partition_t part = {.size = 3 << 20};

int httpd_req_recv(httpd_req_t *req, char *buf, size_t len) {
  (void)req;
  assert(++reads < 100000); // a dead sender must not hold the server
  if (offset >= stop_at)
    return stop_at < sizeof(image) ? HTTPD_SOCK_ERR_TIMEOUT : 0;
  if (quiet_every && reads % quiet_every)
    return HTTPD_SOCK_ERR_TIMEOUT;
  size_t n = MIN(MIN(len, 700), stop_at - offset);
  memcpy(buf, image + offset, n);
  offset += n;
  return (int)n;
}
const esp_partition_t *esp_ota_get_next_update_partition(const void *from) {
  (void)from;
  return &part;
}
esp_err_t esp_ota_begin(const esp_partition_t *p, size_t n, int *handle) {
  (void)p, (void)n;
  *handle = 1;
  begun++;
  return ESP_OK;
}
esp_err_t esp_ota_write(int handle, const void *data, size_t n) {
  (void)handle, (void)data, (void)n;
  return ESP_OK;
}
esp_err_t esp_ota_end(int handle) {
  (void)handle;
  ended++;
  return ESP_OK;
}
esp_err_t esp_ota_abort(int handle) {
  (void)handle;
  aborted++;
  return ESP_OK;
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p) {
  assert(p == &part);
  booted++;
  return ESP_OK;
}

static esp_err_t update(size_t stop, int quiet, int no_psram) {
  offset = 0;
  stop_at = stop;
  quiet_every = quiet;
  fake_no_psram = no_psram;
  reads = begun = aborted = ended = booted = 0;
  httpd_req_t req = {.content_len = sizeof(image)};
  return ota_start_from_http(&req);
}

int main(void) {
  for (size_t i = 0; i < sizeof(image); i++)
    image[i] = (uint8_t)(i * 7);
  image[0] = ESP_IMAGE_HEADER_MAGIC;
  image[1] = 6;
  ((esp_image_header_t *)image)->hash_appended = 1;
  mbedtls_sha256(image, sizeof(image) - 32, image + sizeof(image) - 32, 0);

  assert(!ota_size_fits(0) && !ota_size_fits(part.size + 1));
  assert(ota_size_fits(sizeof(image)) && ota_size_fits(part.size));

  for (int no_psram = 0; no_psram < 2; no_psram++) {
    assert(update(sizeof(image), 0, no_psram) == ESP_OK && booted == 1);
    // Slow, with up to 11 quiet reads before each piece: still completes.
    assert(update(sizeof(image), 12, no_psram) == ESP_OK && booted == 1);
    // The sender vanishes half way.
    assert(update(5000, 0, no_psram) != ESP_OK && !booted && !ended);
    assert(reads < 30 && begun == aborted && begun == no_psram);
  }
  image[100] ^= 1; // damaged in transit: refused before touching flash
  assert(update(sizeof(image), 0, 0) == ESP_ERR_INVALID_STATE);
  assert(!begun && !booted);
  puts("host ota tests passed");
  return 0;
}
