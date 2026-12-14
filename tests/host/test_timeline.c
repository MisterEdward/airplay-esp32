// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

// Exercise the production ring, replacing only the ESP and RTOS interfaces.
typedef void *SemaphoreHandle_t;
typedef int portMUX_TYPE;
typedef int esp_err_t;
typedef uint32_t TickType_t;
#define ESP_OK                       0
#define ESP_ERR_INVALID_ARG          1
#define ESP_ERR_NO_MEM               2
#define ESP_LOGW(tag, ...)           ((void)(tag))
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock)     ((void)(lock))
#define portEXIT_CRITICAL(lock)      ((void)(lock))
#define pdMS_TO_TICKS(t)             (t)
#define pdTRUE                       1
#define vTaskDelay(t)                ((void)(t))
#define vSemaphoreDelete(sem)        ((void)(sem))
#define xSemaphoreCreateBinary()     ((void *)1)
#define xSemaphoreGive(sem)          ((void)(sem))
#define xSemaphoreTake(sem, ticks)   ((void)(sem), (void)(ticks), 1)
#include "audio_timeline.c"

static audio_timeline_t ring;
enum {
  limit = 60 * 44100,
  epoch = 12,
  stale_rtp = 28870993,
  anchor_rtp = 444073413,
  fresh_rtp = 444086637
};
static bool push(uint32_t rtp) {
  audio_timeline_reservation_t slot;
  int16_t *pcm;
  return audio_timeline_reserve(&ring, epoch, rtp, &slot, &pcm) &&
         !slot.duplicate && audio_timeline_commit(&ring, &slot);
}

static void fill(uint32_t first) {
  audio_timeline_clear(&ring);
  for (unsigned i = 0; i < 192; i++)
    assert(push(first + i * 1024));
  assert(audio_timeline_free_slots(&ring) == 0);
}

static void resume(uint32_t old, uint32_t anchor, uint32_t next) {
  // The decoder was asleep with a frame in hand when SETRATEANCHORTIME
  // released the full timeline. Replay the order from the 13 Dec journal.
  fill(old);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, anchor, limit) == 192);
  assert(!push(old + 192 * 1024));
  assert(!push(old + 193 * 1024));
  assert(audio_timeline_count(&ring) == 0);
  assert(!audio_timeline_phase_blocked(&ring, epoch, next));
  for (int i = 0; i < 9; i++)
    assert(push(next + i * 1024));
  uint32_t start = 0;
  assert(
      audio_timeline_find_contiguous_from(&ring, epoch, next, 7938, 0, &start));
  assert(start == next);
}

int main(void) {
  assert(audio_timeline_init(&ring, 192, 1024) == ESP_OK);
  resume(stale_rtp, anchor_rtp, fresh_rtp);
  resume(fresh_rtp, stale_rtp - 13224, stale_rtp);

  // The copy into PSRAM spans the trim. Recheck on publication.
  audio_timeline_clear(&ring);
  audio_timeline_reservation_t slot;
  int16_t *pcm;
  assert(audio_timeline_reserve(&ring, epoch, stale_rtp, &slot, &pcm));
  assert(audio_timeline_trim_for_anchor(&ring, epoch, anchor_rtp, limit) == 0);
  assert(!audio_timeline_commit(&ring, &slot));
  assert(audio_timeline_free_slots(&ring) == 192);
  assert(push(fresh_rtp));

  // Preserve the frame straddling a wrapped anchor and a valid iPhone fill
  // far beyond 10 seconds. An old guard must not constrain a later track.
  audio_timeline_clear(&ring);
  assert(push(UINT32_MAX - 1023U));
  assert(push(0));
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 1, limit) == 1);
  assert(audio_timeline_count(&ring) == 1);
  assert(push(1024));
  assert(push(1024U * 4097 + 1024U));
  audio_timeline_clear(&ring);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, UINT32_MAX - 200U,
                                        limit) == 0);
  assert(!push(UINT32_MAX - 1224U));
  assert(push(UINT32_MAX - 1223U));
  fill(500000);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 120, limit) == 0);
  assert(audio_timeline_count(&ring) == 192);
  audio_timeline_clear(&ring);
  assert(push(stale_rtp));

  // The second blocked run had an entire stale track queued behind
  // the first. Both must be rejected before the new position can enter.
  fill(619321230);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 908167334, limit) == 192);
  for (unsigned i = 192; i < 355; i++)
    assert(!push(619321230 + i * 1024));
  for (unsigned i = 0; i < 350; i++)
    assert(!push(3412495463U + i * 1024));
  assert(push(908180558));

  // Positive wrapped delta in the 14 Dec run. The old 79 blocks
  // appeared far ahead of the anchor and survived a one-sided trim.
  audio_timeline_clear(&ring);
  for (unsigned i = 0; i < 79; i++)
    assert(push(281020604 + i * 1024));
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 2552516675U, limit) ==
         79);
  assert(push(2552516675U + 13224));

  // A long wait must not lock out late data beyond the original window.
  audio_timeline_clear(&ring);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 100, limit) == 0);
  audio_timeline_set_playback_floor(&ring, epoch, limit * 2);
  assert(push(limit * 2 + 10));

  // Legacy behavior for a live A/B comparison (trim without a gate).
  fill(stale_rtp);
  assert(audio_timeline_trim_before(&ring, epoch, anchor_rtp) == 192);
  assert(push(stale_rtp + 192 * 1024));
  assert(audio_timeline_phase_blocked(&ring, epoch, fresh_rtp));
  audio_timeline_deinit(&ring);
  puts("Timeline anchor tests passed");
  return 0;
}
