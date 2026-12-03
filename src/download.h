#ifndef CF_DOWNLOAD_H
#define CF_DOWNLOAD_H

#include "common.h"

typedef enum {
  DL_OK = 0,
  DL_PAUSED,
  DL_CANCELLED,
  DL_RETRY, /* transient: network error, 5xx, 429, timeout */
  DL_FATAL, /* will not get better by retrying */
} dl_result_t;

typedef struct dl_req {
  const char *url;
  const char *auth;         /* value of an Authorization header, or NULL */
  const char *out_path;     /* final file; data goes to out_path + ".part" first */
  int64_t expected_size;    /* -1 if unknown */
  int speed_limit_kbps;
  int allow_html;           /* the file really is a web page */
  int connections;          /* >1: download in parallel pieces when the server allows ranges */
  int ranges_ok;            /* the probe saw a 206 */

  /* MEGA: AES-128-CTR decryption while writing */
  int mega;
  unsigned char mega_key[16];
  unsigned char mega_nonce[8];

  volatile int *pause_flag;
  volatile int *cancel_flag;
  void (*progress)(void *ctx, int64_t done, int64_t total, double speed);
  void *ctx;

  /* out */
  long http_code;
  int64_t final_size;
  int made_progress;
} dl_req_t;

typedef struct dl_probe {
  long http_code;
  int64_t size;        /* -1 unknown */
  int accept_ranges;
  char filename[CF_NAME_MAX]; /* from Content-Disposition */
  char ctype[128];
  char final_url[CF_URL_MAX];
} dl_probe_t;

int dl_global_init(void);
void dl_global_cleanup(void);
dl_result_t dl_file(dl_req_t *r, char *err, size_t errcap);
/* Ask for byte 0 only; learns size, name and type without downloading the file.
 * Works with S3 presigned GET URLs, which reject HEAD. */
dl_result_t dl_probe(const char *url, const char *auth, dl_probe_t *p, char *err, size_t errcap);

/* Small request into memory (APIs, HTML pages, lists). headers: NULL-terminated list.
 * *out is malloc'd and NUL-terminated. */
typedef struct http_resp {
  long code;
  char *body;
  size_t len;
  char ctype[128];
  char final_url[CF_URL_MAX];
  char location[CF_URL_MAX];
  char content_range[128];
  char filename[CF_NAME_MAX];
} http_resp_t;

int http_fetch(const char *method, const char *url, const char *const *headers, const char *body,
               size_t body_len, size_t max, int follow, http_resp_t *resp, char *err, size_t errcap);
void http_resp_free(http_resp_t *r);

/* Stream bytes [start, end] (end = -1 for open-ended) of url to a socket. Used by the
 * install-from-URL proxy. Returns 0 on success. */
typedef int (*dl_sink_fn)(void *ctx, const void *data, size_t len);
typedef int (*dl_header_fn)(void *ctx, long code, int64_t total, int64_t start, int64_t len, const char *ctype);
int dl_stream(const char *url, const char *auth, int64_t start, int64_t end, const unsigned char *mega_key,
              const unsigned char *mega_nonce, dl_header_fn on_head, dl_sink_fn sink, void *ctx, char *err,
              size_t errcap);

/* Parse a Content-Disposition value into a safe filename. Returns 1 if found. */
int parse_content_disposition(const char *v, char *out, size_t cap);

#endif
