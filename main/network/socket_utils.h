#pragma once

#include <stdbool.h>
#include <stdint.h>

/**
 * Detect a TCP peer that vanished without closing (Wi-Fi off, out of range).
 * After 30 s without any segment lwIP probes it every 10 s, and the socket
 * fails about 60 s after the last one. Default on; the switch applies to
 * connections accepted afterwards.
 */
void socket_utils_watch_peer(int sock);
void socket_utils_set_watch_peers(bool enabled);
bool socket_utils_get_watch_peers(void);

int socket_utils_bind_udp(uint16_t port, int recv_timeout_sec, int recvbuf_size,
                          uint16_t *bound_port);
int socket_utils_bind_tcp_listener(uint16_t port, int backlog, bool nonblocking,
                                   uint16_t *bound_port);
