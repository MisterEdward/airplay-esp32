// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Test knob: drop about 1 in `one_in` incoming TCP data segments on Wi-Fi, to
// compare loss recovery on a good link. 0 = off. Ends by itself after 2 min.
// The same segments are picked after each call. false without Wi-Fi.
bool net_loss_set(uint32_t one_in);
// Segments dropped since the last net_loss_set().
uint32_t net_loss_dropped(void);
