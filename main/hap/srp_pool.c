// Precomputed SRP server keys for transient pair-setup.
//
// A transient M1 needs a fresh salt, secret b, verifier v = g^x and public
// key B = k*v + g^b: two modexps (~150 ms on the S3) that depend on nothing
// the sender sends.  A low-priority task computes them ahead of time, so M1
// only copies them.  The keys are single-use: srp_pool_take() hands them to
// one session and clears the slot.

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sodium.h"

#include "spiram_worker.h"
#include "srp.h"

static const char *TAG = "srp_pool";

// The refill waits this long after a take: the M3 that follows an M1 by one
// round trip must get the accelerator to itself.
#define SRP_POOL_REFILL_DELAY_MS 1000
#define SRP_POOL_STACK           4096
#define SRP_POOL_PRIO            1

// Fable sees an idle probe, the audio sender and its own MediaRemote
// controller pair in under a second. Each needs a fresh set. Other boards
// keep the single slot and the same RAM budget as before.
#ifdef CONFIG_FABLE_HIFI
#define SRP_POOL_DEPTH 3
#else
#define SRP_POOL_DEPTH 1
#endif

static const char *const POOL_USER = "Pair-Setup";
static const char *const POOL_PASS = "3939";

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
// A single producer, multiple RTSP tasks. Only the producer uses s_work.
static srp_session_t *s_spare; // SRP_POOL_DEPTH sets, PSRAM
static size_t s_head, s_count;
static unsigned s_generation;
static srp_session_t s_work;

// Pair-verify keys. They take 11 to 17 ms, spent before a sender's first
// answer.
typedef struct {
  uint8_t public_key[crypto_box_PUBLICKEYBYTES];
  uint8_t secret_key[crypto_box_SECRETKEYBYTES];
} box_keys_t;
static box_keys_t s_box[SRP_POOL_DEPTH];
static size_t s_box_count;

// Before the SRP sets, which take ten times as long.
static bool refill_box(void) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
  bool full = s_box_count == SRP_POOL_DEPTH;
  xSemaphoreGive(s_lock);
  if (full)
    return false;
  box_keys_t fresh;
  crypto_box_keypair(fresh.public_key, fresh.secret_key);
  xSemaphoreTake(s_lock, portMAX_DELAY);
  s_box[s_box_count++] = fresh; // only this task adds
  xSemaphoreGive(s_lock);
  sodium_memzero(&fresh, sizeof(fresh));
  return true;
}

void srp_pool_take_box(uint8_t public_key[32], uint8_t secret_key[32]) {
  bool took = false;
  if (s_task) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_box_count) {
      box_keys_t *keys = &s_box[--s_box_count];
      memcpy(public_key, keys->public_key, sizeof(keys->public_key));
      memcpy(secret_key, keys->secret_key, sizeof(keys->secret_key));
      sodium_memzero(keys, sizeof(*keys));
      took = true;
    }
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
  }
  if (!took)
    crypto_box_keypair(public_key, secret_key);
}

static bool refill_one(void) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
  bool full = s_count == SRP_POOL_DEPTH;
  unsigned generation = s_generation;
  xSemaphoreGive(s_lock);
  if (full)
    return false;

  // Never hold the lock over a calculation. A take can only make more
  // room, but a flush invalidates even the set still being prepared.
  int64_t t0 = esp_timer_get_time();
  if (srp_start(&s_work, POOL_USER, POOL_PASS) != ESP_OK) {
    sodium_memzero(&s_work, sizeof(s_work));
    ESP_LOGW(TAG, "precompute failed; M1 will compute inline");
    return false;
  }
  int64_t took = esp_timer_get_time() - t0;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  bool valid = generation == s_generation;
  if (valid) {
    s_spare[(s_head + s_count) % SRP_POOL_DEPTH] = s_work;
    ++s_count;
  }
  size_t count = s_count;
  xSemaphoreGive(s_lock);
  sodium_memzero(&s_work, sizeof(s_work));

  if (valid)
    ESP_LOGI(TAG, "spare keys ready: %u/%d total=%lld us", (unsigned)count,
             SRP_POOL_DEPTH, (long long)took);
  return valid && count < SRP_POOL_DEPTH;
}

static void pool_task(void *arg) {
  (void)arg;
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  for (;;) {
    bool more = refill_box() || refill_one();
    if (!ulTaskNotifyTake(pdTRUE, more ? 0 : portMAX_DELAY))
      continue;
    // Start the delay again on each take so a burst of pairings gets
    // uninterrupted access to the accelerator for the following M3s.
    while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SRP_POOL_REFILL_DELAY_MS))) {
    }
  }
}

void srp_pool_start(void) {
  if (s_task) {
    return;
  }
  if (!s_spare) {
    s_spare = heap_caps_calloc_prefer(SRP_POOL_DEPTH, sizeof(*s_spare), 2,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  if (!s_spare) {
    ESP_LOGW(TAG, "no memory; M1 will compute inline");
    return;
  }
  s_lock = xSemaphoreCreateMutex();
  if (!s_lock) {
    ESP_LOGW(TAG, "no mutex; M1 will compute inline");
    return;
  }
  if (!spiram_task_create(pool_task, "srp_pool", SRP_POOL_STACK, NULL,
                          SRP_POOL_PRIO, &s_task)) {
    s_task = NULL;
    ESP_LOGW(TAG, "no task; M1 will compute inline");
    return;
  }
  xTaskNotifyGive(s_task);
}

void srp_pool_flush(void) {
  if (!s_task) {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  sodium_memzero(s_spare, SRP_POOL_DEPTH * sizeof(*s_spare));
  s_head = s_count = 0;
  ++s_generation;
  xSemaphoreGive(s_lock);
  xTaskNotifyGive(s_task);
}

bool srp_pool_take(srp_session_t *session, const char *username,
                   const char *password) {
  if (!s_task || !session || !username || !password ||
      strcmp(username, POOL_USER) != 0 || strcmp(password, POOL_PASS) != 0) {
    return false;
  }
  bool took = false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_count) {
    *session = s_spare[s_head];
    sodium_memzero(&s_spare[s_head], sizeof(s_spare[s_head]));
    s_head = (s_head + 1) % SRP_POOL_DEPTH;
    --s_count;
    took = true;
  }
  xSemaphoreGive(s_lock);
  xTaskNotifyGive(s_task);
  return took;
}
