/* Minimal threaded HTTP/1.1 server (one request per connection). */
#include "httpd.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <strings.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>

#define MAX_HEADER   16384
#define MAX_BODY     (4 * 1024 * 1024)
#define MAX_CONNS    48

static int g_listen_fd = -1;
static int g_port;
static http_handler_fn g_handler;
static pthread_t g_accept_thread;
static volatile int g_conns;
static pthread_mutex_t g_conn_lock = PTHREAD_MUTEX_INITIALIZER;

const char *http_status_text(int s) {
  switch (s) {
  case 200: return "OK";
  case 204: return "No Content";
  case 206: return "Partial Content";
  case 302: return "Found";
  case 304: return "Not Modified";
  case 400: return "Bad Request";
  case 401: return "Unauthorized";
  case 403: return "Forbidden";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 409: return "Conflict";
  case 413: return "Payload Too Large";
  case 416: return "Range Not Satisfiable";
  case 500: return "Internal Server Error";
  case 502: return "Bad Gateway";
  case 503: return "Service Unavailable";
  default: return "OK";
  }
}

int http_write_all(int fd, const void *buf, size_t len) {
  const char *p = buf;
  while (len) {
    ssize_t n = send(fd, p, len, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

void http_send(http_req_t *r, int status, const char *ctype, const void *body, size_t len, const char *extra) {
  char hdr[1024];
  int n = snprintf(hdr, sizeof hdr,
                   "HTTP/1.1 %d %s\r\n"
                   "Content-Type: %s\r\n"
                   "Content-Length: %zu\r\n"
                   "Cache-Control: no-store\r\n"
                   "Connection: close\r\n"
                   "%s"
                   "\r\n",
                   status, http_status_text(status), ctype ? ctype : "text/plain", len, extra ? extra : "");
  if (http_write_all(r->fd, hdr, (size_t)n) != 0) return;
  if (!r->head_only && body && len) http_write_all(r->fd, body, len);
}

void http_send_json(http_req_t *r, int status, const char *json) {
  http_send(r, status, "application/json; charset=utf-8", json, strlen(json), NULL);
}

void http_send_ok(http_req_t *r) { http_send_json(r, 200, "{\"ok\":true}"); }

static void json_escape(const char *in, char *out, size_t cap) {
  size_t o = 0;
  for (; *in && o + 7 < cap; in++) {
    unsigned char c = (unsigned char)*in;
    if (c == '"' || c == '\\') {
      out[o++] = '\\';
      out[o++] = (char)c;
    } else if (c < 0x20) {
      o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
    } else {
      out[o++] = (char)c;
    }
  }
  out[o] = 0;
}

void http_send_error(http_req_t *r, int status, const char *fmt, ...) {
  char msg[512], esc[1100], body[1200];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  json_escape(msg, esc, sizeof esc);
  snprintf(body, sizeof body, "{\"ok\":false,\"error\":\"%s\"}", esc);
  http_send_json(r, status, body);
}

int http_parse_range(const char *hdr, int64_t size, int64_t *start, int64_t *end) {
  if (!hdr || strncasecmp(hdr, "bytes=", 6) != 0 || size <= 0) return 0;
  const char *p = hdr + 6;
  if (strchr(p, ',')) return 0; /* multi-range not supported */
  char *dash = strchr(p, '-');
  if (!dash) return 0;
  if (p == dash) { /* suffix: -N */
    int64_t n = strtoll(dash + 1, NULL, 10);
    if (n <= 0) return 0;
    if (n > size) n = size;
    *start = size - n;
    *end = size - 1;
    return 1;
  }
  *start = strtoll(p, NULL, 10);
  *end = (dash[1] >= '0' && dash[1] <= '9') ? strtoll(dash + 1, NULL, 10) : size - 1;
  if (*end >= size) *end = size - 1;
  return *start >= 0 && *start <= *end;
}

void http_send_file(http_req_t *r, const char *path, const char *ctype) {
  int fd = open(path, O_RDONLY);
  struct stat st;
  if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    if (fd >= 0) close(fd);
    http_send_error(r, 404, "Not found");
    return;
  }
  int64_t size = (int64_t)st.st_size, start = 0, end = size - 1;
  int partial = 0;
  if (r->range[0]) {
    if (!http_parse_range(r->range, size, &start, &end)) {
      char extra[96];
      snprintf(extra, sizeof extra, "Content-Range: bytes */%lld\r\n", (long long)size);
      http_send(r, 416, "text/plain", NULL, 0, extra);
      close(fd);
      return;
    }
    partial = 1;
  }
  int64_t len = size ? end - start + 1 : 0;
  char hdr[768];
  int n;
  if (partial)
    n = snprintf(hdr, sizeof hdr,
                 "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                 "Content-Range: bytes %lld-%lld/%lld\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                 ctype, (long long)len, (long long)start, (long long)end, (long long)size);
  else
    n = snprintf(hdr, sizeof hdr,
                 "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                 "Accept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                 ctype, (long long)len);
  if (http_write_all(r->fd, hdr, (size_t)n) != 0 || r->head_only) {
    close(fd);
    return;
  }
  size_t cap = 1 << 20;
  char *buf = malloc(cap);
  int64_t off = start;
  while (buf && len > 0 && !g_cf_shutdown) {
    size_t want = len < (int64_t)cap ? (size_t)len : cap;
    ssize_t got = pread(fd, buf, want, off);
    if (got <= 0) break;
    if (http_write_all(r->fd, buf, (size_t)got) != 0) break;
    off += got;
    len -= got;
  }
  free(buf);
  close(fd);
}

int http_query_get(const char *query, const char *key, char *out, size_t cap) {
  size_t kl = strlen(key);
  const char *p = query;
  while (p && *p) {
    const char *amp = strchr(p, '&');
    size_t seg = amp ? (size_t)(amp - p) : strlen(p);
    if (seg > kl && !strncmp(p, key, kl) && p[kl] == '=') {
      char raw[2048];
      size_t vn = seg - kl - 1;
      if (vn >= sizeof raw) vn = sizeof raw - 1;
      memcpy(raw, p + kl + 1, vn);
      raw[vn] = 0;
      url_decode(raw, out, cap);
      return 1;
    }
    p = amp ? amp + 1 : NULL;
  }
  return 0;
}

static void header_value(const char *line, const char *name, char *out, size_t cap) {
  size_t nl = strlen(name);
  if (strncasecmp(line, name, nl) == 0 && line[nl] == ':') {
    const char *v = line + nl + 1;
    while (*v == ' ' || *v == '\t') v++;
    strlcpy_cf(out, v, cap);
  }
}

static int read_request(http_req_t *r, char *buf, size_t cap) {
  size_t used = 0;
  char *hend = NULL;
  while (!hend) {
    if (used + 1 >= cap) return 431;
    ssize_t n = recv(r->fd, buf + used, cap - 1 - used, 0);
    if (n <= 0) return -1;
    used += (size_t)n;
    buf[used] = 0;
    hend = strstr(buf, "\r\n\r\n");
  }
  *hend = 0;
  char *body_start = hend + 4;
  size_t body_have = used - (size_t)(body_start - buf);

  char *save = NULL;
  char *line = strtok_r(buf, "\r\n", &save);
  if (!line) return 400;
  char target[4096];
  if (sscanf(line, "%7s %4095s", r->method, target) != 2) return 400;
  char *q = strchr(target, '?');
  if (q) {
    *q = 0;
    strlcpy_cf(r->query, q + 1, sizeof r->query);
  }
  url_decode(target, r->path, sizeof r->path);
  char clen[32] = "";
  while ((line = strtok_r(NULL, "\r\n", &save))) {
    header_value(line, "Content-Length", clen, sizeof clen);
    header_value(line, "Cookie", r->cookie, sizeof r->cookie);
    header_value(line, "X-PIN", r->x_pin, sizeof r->x_pin);
    header_value(line, "Range", r->range, sizeof r->range);
    header_value(line, "Content-Type", r->ctype, sizeof r->ctype);
  }
  r->content_length = clen[0] ? strtoll(clen, NULL, 10) : 0;
  if (r->content_length < 0) return 400;
  if (r->content_length > MAX_BODY) return 413;
  r->head_only = !strcmp(r->method, "HEAD");
  if (r->content_length > 0) {
    r->body = malloc((size_t)r->content_length + 1);
    if (!r->body) return 500;
    size_t take = body_have < (size_t)r->content_length ? body_have : (size_t)r->content_length;
    memcpy(r->body, body_start, take);
    size_t got = take;
    while (got < (size_t)r->content_length) {
      ssize_t n = recv(r->fd, r->body + got, (size_t)r->content_length - got, 0);
      if (n <= 0) return -1;
      got += (size_t)n;
    }
    r->body[got] = 0;
    r->body_len = got;
  }
  return 0;
}

static void *conn_thread(void *arg) {
  http_req_t *r = arg;
  char *buf = malloc(MAX_HEADER);
  if (buf) {
    int rc = read_request(r, buf, MAX_HEADER);
    if (rc == 0)
      g_handler(r);
    else if (rc > 0)
      http_send_error(r, rc == 431 ? 400 : rc, "Bad request");
  }
  free(buf);
  free(r->body);
  shutdown(r->fd, SHUT_WR);
  close(r->fd);
  free(r);
  pthread_mutex_lock(&g_conn_lock);
  g_conns--;
  pthread_mutex_unlock(&g_conn_lock);
  return NULL;
}

static void *accept_thread(void *arg) {
  CF_UNUSED(arg);
  while (!g_cf_shutdown) {
    struct sockaddr_in peer;
    socklen_t plen = sizeof peer;
    int fd = accept(g_listen_fd, (struct sockaddr *)&peer, &plen);
    if (fd < 0) {
      if (g_cf_shutdown) break;
      if (errno == EINTR || errno == ECONNABORTED) continue;
      sleep_ms(200);
      continue;
    }
    pthread_mutex_lock(&g_conn_lock);
    int busy = g_conns >= MAX_CONNS;
    if (!busy) g_conns++;
    pthread_mutex_unlock(&g_conn_lock);
    if (busy) {
      close(fd);
      continue;
    }
    struct timeval tv = {60, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    http_req_t *r = calloc(1, sizeof *r);
    if (!r) {
      close(fd);
      continue;
    }
    r->fd = fd;
    r->is_loopback = (ntohl(peer.sin_addr.s_addr) >> 24) == 127;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    if (pthread_create(&th, &attr, conn_thread, r) != 0) {
      close(fd);
      free(r);
      pthread_mutex_lock(&g_conn_lock);
      g_conns--;
      pthread_mutex_unlock(&g_conn_lock);
    }
    pthread_attr_destroy(&attr);
  }
  return NULL;
}

int httpd_start(int port, http_handler_fn fn) {
  g_handler = fn;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a = {0};
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  int tries = 0;
  while (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) {
    if (++tries >= 10 || g_cf_shutdown) {
      LOGI("httpd: cannot bind port %d: %s", port, strerror(errno));
      close(fd);
      return -1;
    }
    sleep_ms(1000); /* an older copy may still be releasing the port */
  }
  if (listen(fd, 32) != 0) {
    close(fd);
    return -1;
  }
  g_listen_fd = fd;
  g_port = port;
  if (pthread_create(&g_accept_thread, NULL, accept_thread, NULL) != 0) {
    close(fd);
    g_listen_fd = -1;
    return -1;
  }
  LOGI("httpd: listening on port %d", port);
  return 0;
}

void httpd_stop(void) {
  if (g_listen_fd >= 0) {
    /* Wake accept(): closing a listening socket does not interrupt it on every kernel. */
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s >= 0) {
      struct sockaddr_in a = {0};
      a.sin_family = AF_INET;
      a.sin_port = htons((uint16_t)g_port);
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      connect(s, (struct sockaddr *)&a, sizeof a);
      close(s);
    }
    shutdown(g_listen_fd, SHUT_RDWR);
    close(g_listen_fd);
    g_listen_fd = -1;
    pthread_join(g_accept_thread, NULL);
  }
}
