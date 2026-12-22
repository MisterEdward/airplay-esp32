// SPDX-License-Identifier: GPL-3.0-or-later
#include "net_loss.h"

#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"

#define NET_LOSS_LIMIT_US 120000000LL

static netif_input_fn s_input; // the real one, once wrapped
static uint32_t s_one_in, s_random, s_dropped;
static int64_t s_until_us;

// Ethernet, IPv4, not a fragment, TCP with a payload.
static bool is_tcp_data(const struct pbuf *p) {
  const uint8_t *b = p->payload;
  if (p->len < 54 || b[12] != 0x08 || b[13] != 0x00 || (b[14] >> 4) != 4 ||
      b[23] != 6) {
    return false;
  }
  const unsigned ip = (b[14] & 0x0f) * 4U;
  const unsigned total = ((unsigned)b[16] << 8) | b[17];
  if (p->len < 14 + ip + 20) {
    return false;
  }
  return total > ip + (b[14 + ip + 12] >> 4) * 4U;
}

// Runs in the Wi-Fi task.
static err_t lossy_input(struct pbuf *p, struct netif *netif) {
  const uint32_t one_in = __atomic_load_n(&s_one_in, __ATOMIC_ACQUIRE);
  if (one_in && is_tcp_data(p)) {
    if (esp_timer_get_time() > s_until_us) {
      __atomic_store_n(&s_one_in, 0, __ATOMIC_RELEASE);
    } else {
      s_random = s_random * 1664525U + 1013904223U;
      if ((s_random >> 8) % one_in == 0) {
        __atomic_add_fetch(&s_dropped, 1, __ATOMIC_RELAXED);
        pbuf_free(p);
        return ERR_OK;
      }
    }
  }
  return s_input(p, netif);
}

bool net_loss_set(uint32_t one_in) {
  __atomic_store_n(&s_one_in, 0, __ATOMIC_RELEASE);
  if (!one_in) {
    return true;
  }
  esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  struct netif *netif = sta ? esp_netif_get_netif_impl(sta) : NULL;
  if (!netif || !netif->input) {
    return false;
  }
  if (netif->input != lossy_input) {
    s_input = netif->input;
    netif->input = lossy_input;
  }
  s_random = 1;
  __atomic_store_n(&s_dropped, 0, __ATOMIC_RELAXED);
  s_until_us = esp_timer_get_time() + NET_LOSS_LIMIT_US;
  __atomic_store_n(&s_one_in, one_in, __ATOMIC_RELEASE);
  return true;
}

uint32_t net_loss_dropped(void) {
  return __atomic_load_n(&s_dropped, __ATOMIC_RELAXED);
}
