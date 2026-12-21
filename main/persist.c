#include "persist.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PERSIST_POLL_MS 2000
#define PERSIST_STACK   4096
#define PERSIST_CHECKS  4

static const char *TAG = "persist";
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static void (*s_checks[PERSIST_CHECKS])(void);
static bool s_started;

static void persist_task(void *arg) {
  (void)arg;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(PERSIST_POLL_MS));
    for (int i = 0; i < PERSIST_CHECKS; i++) {
      portENTER_CRITICAL(&s_mux);
      void (*check)(void) = s_checks[i];
      portEXIT_CRITICAL(&s_mux);
      if (check)
        check();
    }
  }
}

bool persist_register(void (*check)(void)) {
  bool stored = false;
  portENTER_CRITICAL(&s_mux);
  for (int i = 0; i < PERSIST_CHECKS && !stored; i++) {
    if (!s_checks[i])
      s_checks[i] = check;
    stored = s_checks[i] == check;
  }
  bool start = stored && !s_started;
  if (start)
    s_started = true;
  portEXIT_CRITICAL(&s_mux);
  if (start && xTaskCreate(persist_task, "persist", PERSIST_STACK, NULL, 1,
                           NULL) != pdPASS) {
    portENTER_CRITICAL(&s_mux);
    s_started = false; // the next registration tries again
    portEXIT_CRITICAL(&s_mux);
    stored = false;
  }
  if (!stored)
    ESP_LOGE(TAG, "Changes will not be saved");
  return stored;
}
