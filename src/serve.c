#include "serve.h"
#include "download.h"
#include "log.h"
#include "util.h"

#include <strings.h>
#include <time.h>

#define MAX_SERVE 64

typedef struct {
  char token[40];
  int is_proxy;
  char path[CF_PATH_MAX];
  char url[CF_URL_MAX];
  char auth[512];
  int mega;
  unsigned char key[16], nonce[8];
  int64_t size;
  char name[CF_NAME_MAX];
  int64_t created;
} serve_t;

static serve_t g_serve[MAX_SERVE];
static int g_nserve;
static pthread_mutex_t g_slock = PTHREAD_MUTEX_INITIALIZER;
static int g_port;

void serve_set_port(int port) { g_port = port; }

static serve_t *slot(void) {
  if (g_nserve < MAX_SERVE) return &g_serve[g_nserve++];
  /* Reuse the oldest entry. */
  int oldest = 0;
  for (int i = 1; i < MAX_SERVE; i++)
    if (g_serve[i].created < g_serve[oldest].created) oldest = i;
  return &g_serve[oldest];
}

static void make_url(const serve_t *s, char *out, size_t cap) {
  char enc[CF_NAME_MAX * 3];
  url_encode(s->name, enc, sizeof enc);
  snprintf(out, cap, "http://127.0.0.1:%d/%s/%s/%s", g_port, s->is_proxy ? "proxy" : "srv", s->token, enc);
}

int serve_register_file(const char *path, char *url_out, size_t cap) {
  pthread_mutex_lock(&g_slock);
  serve_t *s = slot();
  memset(s, 0, sizeof *s);
  random_hex(s->token, 16);
  strlcpy_cf(s->path, path, sizeof s->path);
  strlcpy_cf(s->name, path_basename(path), sizeof s->name);
  s->size = file_size(path);
  s->created = (int64_t)time(NULL);
  make_url(s, url_out, cap);
  pthread_mutex_unlock(&g_slock);
  return 0;
}

int serve_register_proxy(const resolved_t *r, char *url_out, size_t cap) {
  pthread_mutex_lock(&g_slock);
  serve_t *s = slot();
  memset(s, 0, sizeof *s);
  random_hex(s->token, 16);
  s->is_proxy = 1;
  strlcpy_cf(s->url, r->url, sizeof s->url);
  strlcpy_cf(s->auth, r->auth, sizeof s->auth);
  s->mega = r->mega;
  memcpy(s->key, r->key, 16);
  memcpy(s->nonce, r->nonce, 8);
  s->size = r->size;
  strlcpy_cf(s->name, r->name, sizeof s->name);
  s->created = (int64_t)time(NULL);
  make_url(s, url_out, cap);
  pthread_mutex_unlock(&g_slock);
  return 0;
}

void serve_forget(const char *url) {
  pthread_mutex_lock(&g_slock);
  for (int i = 0; i < g_nserve; i++)
    if (strstr(url, g_serve[i].token)) g_serve[i].token[0] = 0;
  pthread_mutex_unlock(&g_slock);
}

typedef struct {
  http_req_t *req;
  int64_t size;
} proxy_ctx_t;

static int proxy_head(void *ctx, long code, int64_t total, int64_t start, int64_t len, const char *ctype) {
  CF_UNUSED(ctype);
  proxy_ctx_t *p = ctx;
  if (total < 0) total = p->size;
  char hdr[512];
  int n;
  if (code == 206 && total >= 0) {
    n = snprintf(hdr, sizeof hdr,
                 "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                 "Content-Length: %lld\r\nContent-Range: bytes %lld-%lld/%lld\r\nAccept-Ranges: bytes\r\n"
                 "Connection: close\r\n\r\n",
                 (long long)len, (long long)start, (long long)(start + len - 1), (long long)total);
  } else {
    n = snprintf(hdr, sizeof hdr,
                 "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n%s%lld\r\n"
                 "Accept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                 "Content-Length: ", (long long)(len >= 0 ? len : total));
  }
  return http_write_all(p->req->fd, hdr, (size_t)n);
}

static int proxy_sink(void *ctx, const void *d, size_t len) {
  proxy_ctx_t *p = ctx;
  return http_write_all(p->req->fd, d, len);
}

int serve_handle(http_req_t *r) {
  int is_srv = str_startswith(r->path, "/srv/"), is_proxy = str_startswith(r->path, "/proxy/");
  if (!is_srv && !is_proxy) return 0;
  if (!r->is_loopback) {
    http_send_error(r, 403, "Only the console itself may use this address");
    return 1;
  }
  const char *tok = r->path + (is_srv ? 5 : 7);
  char token[40];
  size_t tl = strcspn(tok, "/");
  if (tl == 0 || tl >= sizeof token) {
    http_send_error(r, 404, "Not found");
    return 1;
  }
  memcpy(token, tok, tl);
  token[tl] = 0;
  serve_t copy;
  int found = 0;
  pthread_mutex_lock(&g_slock);
  for (int i = 0; i < g_nserve; i++)
    if (g_serve[i].token[0] && !strcmp(g_serve[i].token, token) && g_serve[i].is_proxy == is_proxy) {
      copy = g_serve[i];
      found = 1;
      break;
    }
  pthread_mutex_unlock(&g_slock);
  if (!found) {
    http_send_error(r, 404, "Not found");
    return 1;
  }
  LOGI("installer fetch %s %s range=%s", r->method, copy.name, r->range[0] ? r->range : "-");
  if (!copy.is_proxy) {
    http_send_file(r, copy.path, "application/octet-stream");
    return 1;
  }
  int64_t start = 0, end = -1;
  if (r->range[0] && copy.size > 0 && !http_parse_range(r->range, copy.size, &start, &end)) {
    char extra[96];
    snprintf(extra, sizeof extra, "Content-Range: bytes */%lld\r\n", (long long)copy.size);
    http_send(r, 416, "text/plain", NULL, 0, extra);
    return 1;
  }
  if (r->head_only) {
    char hdr[256];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %lld\r\n"
                     "Accept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                     (long long)copy.size);
    http_write_all(r->fd, hdr, (size_t)n);
    return 1;
  }
  proxy_ctx_t ctx = {r, copy.size};
  char err[256];
  int rc = dl_stream(copy.url, copy.auth, start, r->range[0] ? end : -1, copy.mega ? copy.key : NULL,
                     copy.mega ? copy.nonce : NULL, proxy_head, proxy_sink, &ctx, err, sizeof err);
  if (rc > 0) http_send_error(r, 502, "%s", err);
  else if (rc == -1) LOGI("proxy %s: %s", copy.name, err);
  return 1;
}
