#pragma once
#include <stddef.h>
#define HTTPD_SOCK_ERR_TIMEOUT -3
typedef struct {
  size_t content_len;
} httpd_req_t;
int httpd_req_recv(httpd_req_t *req, char *buf, size_t len);
