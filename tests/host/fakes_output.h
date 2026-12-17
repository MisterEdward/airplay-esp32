// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Compile the production I2S loop unchanged. Only the device and RTOS are
// absent. i2s_channel_write is the sample collector in test_output_cut.c.
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "fakes_timeline.h"

#define CONFIG_I2S_GND_IO (-1)
#define CONFIG_I2S_VCC_IO (-1)
#define IRAM_ATTR
#define ESP_LOGD(tag, ...)           ((void)(tag))
#define portENTER_CRITICAL_ISR       portENTER_CRITICAL
#define portEXIT_CRITICAL_ISR        portEXIT_CRITICAL
#define portMAX_DELAY                UINT32_MAX
#define pdPASS                       1
#define vTaskDelete(task)            ((void)(task))
#define xTaskCreatePinnedToCore(...) pdPASS
typedef void *TaskHandle_t;
typedef void *i2s_chan_handle_t;
typedef struct {
  size_t size;
} i2s_event_data_t;
typedef struct {
  int dma_desc_num, dma_frame_num;
  bool auto_clear;
} i2s_chan_config_t;
typedef struct {
  unsigned rate;
} i2s_std_clk_config_t;
typedef struct {
  i2s_std_clk_config_t clk_cfg;
  int slot_cfg;
  struct {
    int mclk, bclk, ws, dout, din;
  } gpio_cfg;
} i2s_std_config_t;
typedef struct {
  void *on_recv, *on_recv_q_ovf;
  bool (*on_sent)(i2s_chan_handle_t, i2s_event_data_t *, void *);
  void *on_send_q_ovf;
} i2s_event_callbacks_t;
#define I2S_CHANNEL_DEFAULT_CONFIG(...)                  {0}
#define I2S_STD_CLK_DEFAULT_CONFIG(rate)                 {rate}
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(...)         0
#define I2S_GPIO_UNUSED                                  (-1)
#define CONFIG_I2S_SCK_IO                                0
#define CONFIG_I2S_BCK_IO                                0
#define CONFIG_I2S_WS_IO                                 0
#define CONFIG_I2S_DO_IO                                 0
#define i2s_channel_reconfig_std_clock(tx, cfg)          ((void)(cfg))
#define i2s_channel_disable(tx)                          ((void)(tx))
#define i2s_channel_enable(tx)                           ((void)(tx))
#define ESP_RETURN_ON_ERROR(expr, ...)                   ((void)(expr))
#define i2s_new_channel(cfg, ...)                        ((void)(cfg))
#define i2s_channel_init_std_mode(tx, cfg)               ((void)(cfg))
#define i2s_channel_register_event_callback(tx, cb, arg) ((void)(cb))
#define dac_on_i2s_started()                             ((void)0)
#define led_audio_feed(p, n)                             ((void)0)
#define settings_get_channel_mode(mode)                  (-1)
#define settings_set_channel_mode(mode)                  ((void)(mode))
static esp_err_t i2s_channel_write(i2s_chan_handle_t handle, const void *data,
                                   size_t bytes, size_t *written,
                                   TickType_t wait);
