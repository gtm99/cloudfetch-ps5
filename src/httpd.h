#ifndef CF_HTTPD_H
#define CF_HTTPD_H

#include "common.h"

typedef struct http_req {
  int fd;
  int is_loopback;
  char method[8];
  char path[2048];  /* without query string */
  char query[2048];
  char cookie[512];
  char x_pin[64];
  char range[128];
  char ctype[128];
  int64_t content_length;
  char *body;
  size_t body_len;
  int head_only;
} http_req_t;

typedef void (*http_handler_fn)(http_req_t *req);

int httpd_start(int port, http_handler_fn fn);
void httpd_stop(void);

int http_write_all(int fd, const void *buf, size_t len);
void http_send(http_req_t *r, int status, const char *ctype, const void *body, size_t len, const char *extra_headers);
void http_send_json(http_req_t *r, int status, const char *json);
void http_send_ok(http_req_t *r);
void http_send_error(http_req_t *r, int status, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* Serve a local file with Range support (used by the PS5 installer on 127.0.0.1). */
void http_send_file(http_req_t *r, const char *path, const char *ctype);
/* Parse "bytes=a-b". Returns 1 if a valid single range was found. */
int http_parse_range(const char *hdr, int64_t size, int64_t *start, int64_t *end);
const char *http_status_text(int status);
int http_query_get(const char *query, const char *key, char *out, size_t cap);

#endif
