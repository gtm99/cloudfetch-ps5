/* HTTP(S) transfers with libcurl: resumable file downloads, probes, small requests, streaming. */
#include "download.h"
#include "config.h"
#include "log.h"
#include "mega.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include <curl/curl.h>

extern const unsigned char cf_cabundle[];
extern const size_t cf_cabundle_len;

#define WRITE_BUF (2 * 1024 * 1024)

int dl_global_init(void) {
  CURLcode c = curl_global_init(CURL_GLOBAL_DEFAULT);
  if (c != CURLE_OK) {
    LOGI("curl_global_init failed: %s", curl_easy_strerror(c));
    return -1;
  }
  curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
  LOGI("libcurl %s, %s", v->version, v->ssl_version ? v->ssl_version : "no TLS");
  return 0;
}

void dl_global_cleanup(void) { curl_global_cleanup(); }

static void common_opts(CURL *c, const char *url) {
  struct curl_blob blob;
  blob.data = (void *)cf_cabundle;
  blob.len = cf_cabundle_len;
  blob.flags = CURL_BLOB_NOCOPY;
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
#if !CF_IS_PS5
  if (getenv("CF_TEST_CA_FILE")) curl_easy_setopt(c, CURLOPT_CAINFO, getenv("CF_TEST_CA_FILE")); /* behind a TLS proxy */
#endif
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_MAXREDIRS, 20L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, g_cfg.user_agent[0] ? g_cfg.user_agent : APP_NAME);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "identity");
  curl_easy_setopt(c, CURLOPT_COOKIEFILE, ""); /* in-memory cookies (Google Drive needs them) */
#ifdef CURLOPT_PROTOCOLS_STR
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#endif
}

static void split_userinfo(const char *url, char *clean, size_t cap, char *userpwd, size_t ucap) {
  /* curl handles user:pass@ in URLs itself; keep the URL as-is but expose for logging decisions. */
  CF_UNUSED(userpwd);
  CF_UNUSED(ucap);
  strlcpy_cf(clean, url, cap);
}

int parse_content_disposition(const char *v, char *out, size_t cap) {
  const char *p = strcasestr(v, "filename*=");
  char tmp[1024];
  if (p) {
    p += 10;
    const char *q = strstr(p, "''");
    if (q) p = q + 2;
    size_t n = strcspn(p, ";\r\n");
    if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, p, n);
    tmp[n] = 0;
    if (tmp[0] == '"') {
      memmove(tmp, tmp + 1, strlen(tmp));
      char *e = strchr(tmp, '"');
      if (e) *e = 0;
    }
    url_decode(tmp, out, cap);
  } else if ((p = strcasestr(v, "filename="))) {
    p += 9;
    while (*p == ' ') p++;
    size_t n;
    if (*p == '"') {
      p++;
      n = strcspn(p, "\"");
    } else {
      n = strcspn(p, ";\r\n");
    }
    if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, p, n);
    tmp[n] = 0;
    strlcpy_cf(out, tmp, cap);
  } else {
    return 0;
  }
  str_trim(out);
  /* Keep only the last path component. */
  const char *slash = strrchr(out, '/');
  if (slash) memmove(out, slash + 1, strlen(slash + 1) + 1);
  slash = strrchr(out, '\\');
  if (slash) memmove(out, slash + 1, strlen(slash + 1) + 1);
  sanitize_filename(out);
  return out[0] != 0;
}

static int header_is(const char *line, size_t len, const char *name, const char **val, size_t *vlen) {
  size_t nl = strlen(name);
  if (len <= nl || strncasecmp(line, name, nl) != 0 || line[nl] != ':') return 0;
  const char *v = line + nl + 1;
  const char *e = line + len;
  while (v < e && (*v == ' ' || *v == '\t')) v++;
  while (e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) e--;
  *val = v;
  *vlen = (size_t)(e - v);
  return 1;
}

static void copy_hdr(char *dst, size_t cap, const char *v, size_t n) {
  if (n >= cap) n = cap - 1;
  memcpy(dst, v, n);
  dst[n] = 0;
}

/* Content-Range: bytes a-b/total */
static int64_t content_range_total(const char *v) {
  const char *slash = strchr(v, '/');
  if (!slash || slash[1] == '*') return -1;
  return strtoll(slash + 1, NULL, 10);
}

/* ================================================================ file download */
typedef struct {
  dl_req_t *r;
  int fd;
  int64_t base;      /* bytes already in the .part when this transfer started */
  int64_t written;   /* bytes written in this transfer */
  char *buf;
  size_t buf_used;
  long code;         /* status of the final response */
  int checked;       /* first body byte seen */
  int restart;       /* server ignored Range: start over */
  int64_t total;     /* full size from Content-Range / Content-Length */
  int64_t content_length;
  char ctype[128];
  int html;
  int io_error;
  int io_errno;
  mega_ctr_t ctr;
  int have_ctr;
  int64_t last_tick;
  int64_t last_bytes;
  double speed;
} xfer_t;

static int flush_buf(xfer_t *x) {
  size_t off = 0;
  while (off < x->buf_used) {
    ssize_t w = write(x->fd, x->buf + off, x->buf_used - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      x->io_error = 1;
      x->io_errno = errno;
      return -1;
    }
    off += (size_t)w;
  }
  x->buf_used = 0;
  return 0;
}

static size_t file_header_cb(char *line, size_t sz, size_t n, void *ud) {
  xfer_t *x = ud;
  size_t len = sz * n;
  const char *v;
  size_t vl;
  if (len > 5 && !strncmp(line, "HTTP/", 5)) {
    /* A new response (redirects produce several): reset per-response fields. */
    const char *sp = memchr(line, ' ', len);
    x->code = sp ? strtol(sp + 1, NULL, 10) : 0;
    x->total = -1;
    x->content_length = -1;
    x->ctype[0] = 0;
  } else if (header_is(line, len, "Content-Range", &v, &vl)) {
    char tmp[128];
    copy_hdr(tmp, sizeof tmp, v, vl);
    x->total = content_range_total(tmp);
  } else if (header_is(line, len, "Content-Length", &v, &vl)) {
    x->content_length = strtoll(v, NULL, 10);
  } else if (header_is(line, len, "Content-Type", &v, &vl)) {
    copy_hdr(x->ctype, sizeof x->ctype, v, vl);
  }
  return len;
}

static size_t file_write_cb(char *data, size_t sz, size_t n, void *ud) {
  xfer_t *x = ud;
  size_t len = sz * n;
  if (!x->checked) {
    x->checked = 1;
    if (x->code == 200 && x->base > 0) {
      /* Range ignored: the body is the whole file again. */
      x->restart = 1;
      if (ftruncate(x->fd, 0) != 0 || lseek(x->fd, 0, SEEK_SET) != 0) {
        x->io_error = 1;
        x->io_errno = errno;
        return 0;
      }
      x->base = 0;
      if (x->content_length >= 0) x->total = x->content_length;
    } else if (x->code == 200 && x->content_length >= 0) {
      x->total = x->content_length;
    } else if (x->code == 206 && x->total < 0 && x->content_length >= 0) {
      x->total = x->base + x->content_length;
    }
    if (x->code >= 200 && x->code < 300 && strncasecmp(x->ctype, "text/html", 9) == 0 && !x->r->allow_html) {
      /* Cloud services answer with HTML for login pages, quota errors, virus-scan warnings. */
      x->html = 1;
      return 0;
    }
    if (x->code >= 300) return len; /* error body: discard */
  }
  if (x->code >= 300) return len;
  if (x->have_ctr) mega_ctr_apply(&x->ctr, (uint64_t)(x->base + x->written), (unsigned char *)data, len);
  size_t off = 0;
  while (off < len) {
    size_t take = WRITE_BUF - x->buf_used;
    if (take > len - off) take = len - off;
    memcpy(x->buf + x->buf_used, data + off, take);
    x->buf_used += take;
    off += take;
    if (x->buf_used == WRITE_BUF && flush_buf(x) != 0) return 0;
  }
  x->written += (int64_t)len;
  x->r->made_progress = 1;
  return len;
}

static int file_progress_cb(void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
  CF_UNUSED(dltotal);
  CF_UNUSED(dlnow);
  CF_UNUSED(ultotal);
  CF_UNUSED(ulnow);
  xfer_t *x = ud;
  if ((x->r->cancel_flag && *x->r->cancel_flag) || (x->r->pause_flag && *x->r->pause_flag) || g_cf_shutdown)
    return 1;
  int64_t t = now_ms();
  if (t - x->last_tick >= 500) {
    int64_t delta = x->written - x->last_bytes;
    double inst = (double)delta * 1000.0 / (double)(t - x->last_tick);
    x->speed = x->speed <= 0 ? inst : x->speed * 0.7 + inst * 0.3;
    x->last_tick = t;
    x->last_bytes = x->written;
    if (x->r->progress) {
      int64_t total = x->total >= 0 ? x->total : x->r->expected_size;
      x->r->progress(x->r->ctx, x->base + x->written, total, x->speed);
    }
  }
  return 0;
}

/* ================================================================ parallel pieces
 * The file is split into ranges fetched over several connections and written in place with
 * pwrite. Progress per piece is kept in <out>.part.seg so a pause or restart resumes every piece.
 * When a connection finishes early it takes over the second half of the biggest piece left. */
#define SEG_MIN_FILE (32LL * 1024 * 1024) /* smaller files: one connection is fine */
#define SEG_MIN_SPLIT (8LL * 1024 * 1024) /* don't split a piece below this */
#define SEG_MAX 64
#define SEG_MAX_ERRORS 6

typedef struct {
  int64_t start, end; /* inclusive */
  int64_t done;
  CURL *c;
  int errors;
  int hit_end;  /* writer reached `end` after a split: stop this transfer */
  int bad;      /* answered 200 / HTML / wrong range */
  long code;
  char ctype[64];
  int64_t cr_start;
  int checked;
  struct mseg_ctx *m;
} seg_t;

typedef struct mseg_ctx {
  dl_req_t *r;
  int fd;
  int64_t total;
  seg_t seg[SEG_MAX];
  int nseg;
  mega_ctr_t ctr;
  int have_ctr;
  int io_error, io_errno;
} mseg_t;

static int64_t seg_len(const seg_t *s) { return s->end - s->start + 1; }

static size_t seg_header_cb(char *line, size_t sz, size_t n, void *ud) {
  seg_t *s = ud;
  size_t len = sz * n;
  const char *v;
  size_t vl;
  if (len > 5 && !strncmp(line, "HTTP/", 5)) {
    const char *sp = memchr(line, ' ', len);
    s->code = sp ? strtol(sp + 1, NULL, 10) : 0;
    s->ctype[0] = 0;
    s->cr_start = -1;
  } else if (header_is(line, len, "Content-Type", &v, &vl)) {
    copy_hdr(s->ctype, sizeof s->ctype, v, vl);
  } else if (header_is(line, len, "Content-Range", &v, &vl)) {
    char tmp[128];
    copy_hdr(tmp, sizeof tmp, v, vl);
    const char *b = strstr(tmp, "bytes ");
    s->cr_start = b ? strtoll(b + 6, NULL, 10) : -1;
  }
  return len;
}

static size_t seg_write_cb(char *data, size_t sz, size_t n, void *ud) {
  seg_t *s = ud;
  mseg_t *m = s->m;
  size_t len = sz * n;
  if (!s->checked) {
    s->checked = 1;
    if (s->code != 206 || s->cr_start != s->start + s->done ||
        (strncasecmp(s->ctype, "text/html", 9) == 0 && !m->r->allow_html)) {
      s->bad = 1;
      return 0;
    }
  }
  int64_t left = seg_len(s) - s->done;
  size_t take = (int64_t)len > left ? (size_t)left : len;
  if (take) {
    int64_t off = s->start + s->done;
    if (m->have_ctr) mega_ctr_apply(&m->ctr, (uint64_t)off, (unsigned char *)data, take);
    size_t w = 0;
    while (w < take) {
      ssize_t k = pwrite(m->fd, data + w, take - w, (off_t)(off + (int64_t)w));
      if (k < 0) {
        if (errno == EINTR) continue;
        m->io_error = 1;
        m->io_errno = errno;
        return 0;
      }
      w += (size_t)k;
    }
    s->done += (int64_t)take;
    m->r->made_progress = 1;
  }
  if (s->done >= seg_len(s)) {
    if (take < len) {
      s->hit_end = 1; /* this piece was split: the rest belongs to another connection */
      return 0;
    }
  }
  return len;
}

static void seg_state_path(const dl_req_t *r, char *out, size_t cap) { snprintf(out, cap, "%s.part.seg", r->out_path); }

static void seg_save(mseg_t *m) {
  char path[CF_PATH_MAX + 16], *buf;
  seg_state_path(m->r, path, sizeof path);
  size_t cap = 64 + (size_t)m->nseg * 72;
  buf = malloc(cap);
  if (!buf) return;
  size_t off = (size_t)snprintf(buf, cap, "CFSEG1 %lld %d\n", (long long)m->total, m->nseg);
  for (int i = 0; i < m->nseg; i++)
    off += (size_t)snprintf(buf + off, cap - off, "%lld %lld %lld\n", (long long)m->seg[i].start,
                            (long long)m->seg[i].end, (long long)m->seg[i].done);
  write_file_atomic(path, buf, off);
  free(buf);
}

static int seg_load(mseg_t *m) {
  char path[CF_PATH_MAX + 16];
  seg_state_path(m->r, path, sizeof path);
  char *t = read_text_file(path, 64 * 1024, NULL);
  if (!t) return -1;
  long long total = 0;
  int n = 0, pos = 0;
  int ok = sscanf(t, "CFSEG1 %lld %d\n%n", &total, &n, &pos) == 2 && total == m->total && n > 0 && n <= SEG_MAX;
  const char *p = t + pos;
  int64_t covered = 0;
  for (int i = 0; ok && i < n; i++) {
    long long a, b, d;
    int used = 0;
    if (sscanf(p, "%lld %lld %lld\n%n", &a, &b, &d, &used) != 3 || a < 0 || b < a || b >= total || d < 0 ||
        d > b - a + 1) {
      ok = 0;
      break;
    }
    p += used;
    m->seg[i].start = a;
    m->seg[i].end = b;
    m->seg[i].done = d;
    covered += b - a + 1;
  }
  free(t);
  if (!ok || covered != m->total) return -1;
  m->nseg = n;
  if (m->have_ctr)
    for (int i = 0; i < n; i++) m->seg[i].done -= m->seg[i].done % 16; /* CTR stays block-aligned */
  return 0;
}

static void seg_plan(mseg_t *m, int conns) {
  int64_t piece = m->total / conns;
  m->nseg = conns;
  for (int i = 0; i < conns; i++) {
    m->seg[i].start = (int64_t)i * piece;
    m->seg[i].end = i == conns - 1 ? m->total - 1 : (int64_t)(i + 1) * piece - 1;
    m->seg[i].done = 0;
  }
}

/* Give an idle connection a piece: an unfinished one nobody works on, or half of the biggest. */
static int seg_pick(mseg_t *m) {
  for (int i = 0; i < m->nseg; i++)
    if (!m->seg[i].c && m->seg[i].done < seg_len(&m->seg[i]) && m->seg[i].errors < SEG_MAX_ERRORS) return i;
  if (m->nseg >= SEG_MAX) return -1;
  int best = -1;
  int64_t best_left = 0;
  for (int i = 0; i < m->nseg; i++) {
    int64_t left = seg_len(&m->seg[i]) - m->seg[i].done;
    if (m->seg[i].c && left > best_left) {
      best_left = left;
      best = i;
    }
  }
  if (best < 0 || best_left < 2 * SEG_MIN_SPLIT) return -1;
  seg_t *b = &m->seg[best];
  int64_t split = b->start + b->done + best_left / 2;
  split -= split % 16;
  seg_t *nw = &m->seg[m->nseg];
  memset(nw, 0, sizeof *nw);
  nw->start = split;
  nw->end = b->end;
  b->end = split - 1; /* the running transfer stops itself at the new end */
  return m->nseg++;
}

static CURL *seg_easy(mseg_t *m, seg_t *s, const char *authh_hdr, struct curl_slist *hdrs, int conns) {
  CF_UNUSED(authh_hdr);
  CURL *c = curl_easy_init();
  if (!c) return NULL;
  common_opts(c, m->r->url);
  if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  char range[64];
  snprintf(range, sizeof range, "%lld-%lld", (long long)(s->start + s->done), (long long)s->end);
  curl_easy_setopt(c, CURLOPT_RANGE, range); /* copied by curl */
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, seg_header_cb);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, s);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, seg_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, s);
  curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 256L * 1024L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
  curl_easy_setopt(c, CURLOPT_PRIVATE, s);
  if (m->r->speed_limit_kbps > 0)
    curl_easy_setopt(c, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)m->r->speed_limit_kbps * 1024 / conns);
  s->checked = 0;
  s->bad = 0;
  s->hit_end = 0;
  s->code = 0;
  s->m = m;
  s->c = c;
  return c;
}

/* Returns DL_OK etc., or -1 when the server turned out not to support ranges (caller falls back). */
static int dl_file_multi(dl_req_t *r, const char *part, char *err, size_t errcap) {
  int conns = r->connections > 8 ? 8 : r->connections;
  mseg_t *m = calloc(1, sizeof *m);
  if (!m) {
    snprintf(err, errcap, "Out of memory");
    return DL_RETRY;
  }
  m->r = r;
  m->total = r->expected_size;
  if (r->mega) {
    if (mega_ctr_init(&m->ctr, r->mega_key, r->mega_nonce) != 0) {
      free(m);
      snprintf(err, errcap, "AES init failed");
      return DL_FATAL;
    }
    m->have_ctr = 1;
  }
  int resumed = seg_load(m) == 0 && path_exists(part);
  if (!resumed) seg_plan(m, conns);
  m->fd = open(part, O_RDWR | O_CREAT | (resumed ? 0 : O_TRUNC), 0666);
  if (m->fd < 0) {
    snprintf(err, errcap, "Cannot create %s: %s", part, strerror(errno));
    if (m->have_ctr) mega_ctr_free(&m->ctr);
    free(m);
    return DL_FATAL;
  }
  seg_save(m);
  LOGI("download in %d pieces over up to %d connections%s: %s", m->nseg, conns, resumed ? " (resumed)" : "",
       r->out_path);

  struct curl_slist *hdrs = NULL;
  char authh[600];
  if (r->auth && r->auth[0]) {
    snprintf(authh, sizeof authh, "Authorization: %s", r->auth);
    hdrs = curl_slist_append(hdrs, authh);
  }
  CURLM *multi = curl_multi_init();
  int active = 0, result = DL_OK, no_ranges = 0;
  char last_err[256] = "";
  int64_t last_tick = now_ms(), last_save = last_tick, last_bytes = -1;
  double speed = 0;

  for (;;) {
    /* fill idle connections */
    while (active < conns && !m->io_error && !no_ranges) {
      int i = seg_pick(m);
      if (i < 0) break;
      CURL *c = seg_easy(m, &m->seg[i], NULL, hdrs, conns);
      if (!c) break;
      curl_multi_add_handle(multi, c);
      active++;
    }
    int64_t done = 0, total_left = 0;
    for (int i = 0; i < m->nseg; i++) {
      done += m->seg[i].done;
      total_left += seg_len(&m->seg[i]) - m->seg[i].done;
    }
    if (!active) {
      if (total_left == 0) break;
      if (no_ranges) {
        result = -1;
        break;
      }
      snprintf(err, errcap, "%s", last_err[0] ? last_err : "Some pieces could not be downloaded");
      result = DL_RETRY;
      break;
    }
    if ((r->cancel_flag && *r->cancel_flag)) {
      result = DL_CANCELLED;
      break;
    }
    if ((r->pause_flag && *r->pause_flag) || g_cf_shutdown) {
      result = DL_PAUSED;
      break;
    }
    if (m->io_error) {
      snprintf(err, errcap, "Write failed: %s", strerror(m->io_errno));
      result = m->io_errno == ENOSPC ? DL_FATAL : DL_RETRY;
      break;
    }
    int running = 0;
    curl_multi_perform(multi, &running);
    CURLMsg *msg;
    int left;
    while ((msg = curl_multi_info_read(multi, &left))) {
      if (msg->msg != CURLMSG_DONE) continue;
      CURL *c = msg->easy_handle;
      seg_t *s = NULL;
      curl_easy_getinfo(c, CURLINFO_PRIVATE, (char **)&s);
      CURLcode cc = msg->data.result;
      curl_multi_remove_handle(multi, c);
      curl_easy_cleanup(c);
      s->c = NULL;
      active--;
      if (s->done >= seg_len(s)) continue; /* finished (or stopped at a split point) */
      if (s->bad) {
        if (s->code == 200 || (s->code == 206 && s->cr_start >= 0)) {
          no_ranges = 1; /* the server ignores ranges after all */
          LOGI("server answered a range with HTTP %ld; falling back to one connection", s->code);
          break;
        } else {
          s->errors = SEG_MAX_ERRORS;
          snprintf(last_err, sizeof last_err, "The server sent a web page instead of the file");
        }
        continue;
      }
      s->errors++;
      if (s->code >= 400)
        snprintf(last_err, sizeof last_err, "HTTP %ld from server", s->code);
      else
        snprintf(last_err, sizeof last_err, "%s", curl_easy_strerror(cc));
      LOGI("piece %lld-%lld: %s (try %d)", (long long)s->start, (long long)s->end, last_err, s->errors);
      if (s->code == 403 || s->code == 404 || s->code == 410) s->errors = SEG_MAX_ERRORS; /* link expired */
    }
    if (no_ranges) {
      result = -1;
      break;
    }
    curl_multi_poll(multi, NULL, 0, 200, NULL);

    int64_t t = now_ms();
    if (t - last_tick >= 500) {
      if (last_bytes >= 0) {
        double inst = (double)(done - last_bytes) * 1000.0 / (double)(t - last_tick);
        speed = speed <= 0 ? inst : speed * 0.7 + inst * 0.3;
      }
      last_bytes = done;
      last_tick = t;
      if (r->progress) r->progress(r->ctx, done, m->total, speed);
    }
    if (t - last_save >= 2000) {
      seg_save(m);
      last_save = t;
    }
  }
  /* stop whatever is still running */
  for (int i = 0; i < m->nseg; i++) {
    if (m->seg[i].c) {
      curl_multi_remove_handle(multi, m->seg[i].c);
      curl_easy_cleanup(m->seg[i].c);
      m->seg[i].c = NULL;
    }
  }
  curl_multi_cleanup(multi);
  curl_slist_free_all(hdrs);
  fsync(m->fd);
  close(m->fd);
  int64_t done = 0;
  for (int i = 0; i < m->nseg; i++) done += m->seg[i].done;
  if (r->progress) r->progress(r->ctx, done, m->total, 0);
  char sp[CF_PATH_MAX + 16];
  seg_state_path(r, sp, sizeof sp);
  if (result == DL_OK) {
    unlink(sp);
    if (rename(part, r->out_path) != 0) {
      snprintf(err, errcap, "Cannot rename %s: %s", part, strerror(errno));
      result = DL_FATAL;
    } else {
      r->final_size = m->total;
    }
  } else if (result == -1) {
    unlink(sp);
    unlink(part);
  } else {
    seg_save(m);
  }
  if (m->have_ctr) mega_ctr_free(&m->ctr);
  free(m);
  return result;
}

dl_result_t dl_file(dl_req_t *r, char *err, size_t errcap) {
  char part[CF_PATH_MAX + 8];
  snprintf(part, sizeof part, "%s.part", r->out_path);
  r->http_code = 0;
  r->made_progress = 0;

  /* A finished file from an earlier run counts as done. */
  if (r->expected_size >= 0 && file_size(r->out_path) == r->expected_size && !path_exists(part)) {
    r->final_size = r->expected_size;
    return DL_OK;
  }

  /* Parallel pieces: when asked for and the server allows ranges, or to resume an earlier one. */
  {
    char sp[CF_PATH_MAX + 16];
    seg_state_path(r, sp, sizeof sp);
    int have_state = path_exists(sp);
    int64_t have_part = path_exists(part) ? file_size(part) : 0;
    int fresh_ok = r->connections > 1 && r->ranges_ok && r->expected_size >= SEG_MIN_FILE && have_part <= 0;
    if (r->expected_size > 0 && (have_state || fresh_ok)) {
      int rc = dl_file_multi(r, part, err, errcap);
      if (rc != -1) return (dl_result_t)rc;
      /* fall through: one connection from the start */
    } else if (have_state) {
      unlink(sp);
    }
  }

  int fd = open(part, O_RDWR | O_CREAT, 0666);
  if (fd < 0) {
    snprintf(err, errcap, "Cannot create %s: %s", part, strerror(errno));
    return DL_FATAL;
  }
  struct stat st;
  fstat(fd, &st);
  int64_t have = (int64_t)st.st_size;
  if (r->mega && have % 16) have -= have % 16; /* keep the CTR stream block-aligned */
  if (r->expected_size >= 0 && have > r->expected_size) have = 0;
  if (ftruncate(fd, have) != 0 || lseek(fd, have, SEEK_SET) < 0) {
    snprintf(err, errcap, "Cannot prepare %s: %s", part, strerror(errno));
    close(fd);
    return DL_FATAL;
  }

  if (r->expected_size >= 0 && have == r->expected_size && have > 0) {
    close(fd);
    if (rename(part, r->out_path) != 0) {
      snprintf(err, errcap, "Cannot rename %s: %s", part, strerror(errno));
      return DL_FATAL;
    }
    r->final_size = have;
    return DL_OK;
  }

  xfer_t x;
  memset(&x, 0, sizeof x);
  x.r = r;
  x.fd = fd;
  x.base = have;
  x.total = -1;
  x.content_length = -1;
  x.last_tick = now_ms();
  x.buf = malloc(WRITE_BUF);
  if (!x.buf) {
    close(fd);
    snprintf(err, errcap, "Out of memory");
    return DL_RETRY;
  }
  if (r->mega) {
    if (mega_ctr_init(&x.ctr, r->mega_key, r->mega_nonce) != 0) {
      free(x.buf);
      close(fd);
      snprintf(err, errcap, "AES init failed");
      return DL_FATAL;
    }
    x.have_ctr = 1;
  }

  CURL *c = curl_easy_init();
  char clean[CF_URL_MAX];
  split_userinfo(r->url, clean, sizeof clean, NULL, 0);
  common_opts(c, clean);
  struct curl_slist *hdrs = NULL;
  char authh[600];
  if (r->auth && r->auth[0]) {
    snprintf(authh, sizeof authh, "Authorization: %s", r->auth);
    hdrs = curl_slist_append(hdrs, authh);
  }
  if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  /* CURLOPT_RANGE (not RESUME_FROM): curl then accepts a 200 reply, and file_write_cb restarts the file. */
  char range[48];
  if (have > 0) {
    snprintf(range, sizeof range, "%lld-", (long long)have);
    curl_easy_setopt(c, CURLOPT_RANGE, range);
  }
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, file_header_cb);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &x);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, file_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &x);
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, file_progress_cb);
  curl_easy_setopt(c, CURLOPT_XFERINFODATA, &x);
  curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 512L * 1024L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
  if (r->speed_limit_kbps > 0)
    curl_easy_setopt(c, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)r->speed_limit_kbps * 1024);

  CURLcode cc = curl_easy_perform(c);
  if (!x.io_error) flush_buf(&x);
  fsync(fd);
  close(fd);
  free(x.buf);
  if (x.have_ctr) mega_ctr_free(&x.ctr);
  long code = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(c);
  curl_slist_free_all(hdrs);
  r->http_code = code;

  int64_t on_disk = x.base + x.written;
  int64_t total = x.total >= 0 ? x.total : r->expected_size;
  if (r->progress) r->progress(r->ctx, on_disk, total, 0);

  if (x.io_error) {
    snprintf(err, errcap, "Write failed: %s", strerror(x.io_errno));
    return x.io_errno == ENOSPC ? DL_FATAL : DL_RETRY;
  }
  if (r->cancel_flag && *r->cancel_flag) return DL_CANCELLED;
  if ((r->pause_flag && *r->pause_flag) || g_cf_shutdown) return DL_PAUSED;
  if (x.html) {
    snprintf(err, errcap,
             "The server sent a web page instead of the file. The link may need a login, the file may be over its "
             "download quota, or the share has expired.");
    return DL_FATAL;
  }
  if (code == 416 && have > 0) {
    /* Asked for bytes past the end: the .part may already be complete. */
    if (r->expected_size < 0 || have == r->expected_size) {
      if (rename(part, r->out_path) == 0) {
        r->final_size = have;
        return DL_OK;
      }
    }
    unlink(part);
    snprintf(err, errcap, "Resume position was rejected; starting over");
    return DL_RETRY;
  }
  if (code >= 400) {
    snprintf(err, errcap, "HTTP %ld from server", code);
    if (code == 408 || code == 425 || code == 429 || code >= 500) return DL_RETRY;
    return DL_FATAL;
  }
  if (cc != CURLE_OK) {
    snprintf(err, errcap, "%s", curl_easy_strerror(cc));
    if (cc == CURLE_PEER_FAILED_VERIFICATION || cc == CURLE_SSL_CACERT_BADFILE || cc == CURLE_UNSUPPORTED_PROTOCOL ||
        cc == CURLE_URL_MALFORMAT)
      return DL_FATAL;
    return DL_RETRY;
  }
  if (total >= 0 && on_disk != total) {
    snprintf(err, errcap, "Transfer ended early (%lld of %lld bytes)", (long long)on_disk, (long long)total);
    return DL_RETRY;
  }
  if (r->expected_size >= 0 && on_disk != r->expected_size) {
    snprintf(err, errcap, "Size mismatch: got %lld bytes, expected %lld", (long long)on_disk,
             (long long)r->expected_size);
    return DL_RETRY;
  }
  if (rename(part, r->out_path) != 0) {
    snprintf(err, errcap, "Cannot rename %s: %s", part, strerror(errno));
    return DL_FATAL;
  }
  r->final_size = on_disk;
  return DL_OK;
}

/* ================================================================ probe */
typedef struct {
  dl_probe_t *p;
  int64_t cl;
  size_t body;
} probe_t;

static size_t probe_header_cb(char *line, size_t sz, size_t n, void *ud) {
  probe_t *x = ud;
  size_t len = sz * n;
  const char *v;
  size_t vl;
  char tmp[1024];
  if (len > 5 && !strncmp(line, "HTTP/", 5)) {
    const char *sp = memchr(line, ' ', len);
    x->p->http_code = sp ? strtol(sp + 1, NULL, 10) : 0;
    x->p->size = -1;
    x->p->accept_ranges = 0;
    x->cl = -1;
  } else if (header_is(line, len, "Content-Range", &v, &vl)) {
    copy_hdr(tmp, sizeof tmp, v, vl);
    x->p->size = content_range_total(tmp);
    x->p->accept_ranges = 1;
  } else if (header_is(line, len, "Content-Length", &v, &vl)) {
    x->cl = strtoll(v, NULL, 10);
  } else if (header_is(line, len, "Accept-Ranges", &v, &vl)) {
    if (vl >= 5 && !strncasecmp(v, "bytes", 5)) x->p->accept_ranges = 1;
  } else if (header_is(line, len, "Content-Type", &v, &vl)) {
    copy_hdr(x->p->ctype, sizeof x->p->ctype, v, vl);
  } else if (header_is(line, len, "Content-Disposition", &v, &vl)) {
    copy_hdr(tmp, sizeof tmp, v, vl);
    parse_content_disposition(tmp, x->p->filename, sizeof x->p->filename);
  }
  return len;
}

static size_t probe_write_cb(char *d, size_t sz, size_t n, void *ud) {
  CF_UNUSED(d);
  probe_t *x = ud;
  x->body += sz * n;
  if (x->p->http_code == 200 && x->p->size < 0 && x->cl >= 0) x->p->size = x->cl;
  /* Server ignored Range and is sending the whole file: stop now. */
  return x->body > 65536 ? 0 : sz * n;
}

dl_result_t dl_probe(const char *url, const char *auth, dl_probe_t *p, char *err, size_t errcap) {
  memset(p, 0, sizeof *p);
  p->size = -1;
  probe_t x = {p, -1, 0};
  CURL *c = curl_easy_init();
  common_opts(c, url);
  struct curl_slist *hdrs = NULL;
  char authh[600];
  if (auth && auth[0]) {
    snprintf(authh, sizeof authh, "Authorization: %s", auth);
    hdrs = curl_slist_append(hdrs, authh);
  }
  hdrs = curl_slist_append(hdrs, "Range: bytes=0-0");
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, probe_header_cb);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &x);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, probe_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &x);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
  CURLcode cc = curl_easy_perform(c);
  char *eff = NULL;
  curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
  if (eff) strlcpy_cf(p->final_url, eff, sizeof p->final_url);
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &p->http_code);
  if (p->http_code == 200 && p->size < 0 && x.cl >= 0) p->size = x.cl;
  curl_easy_cleanup(c);
  curl_slist_free_all(hdrs);
  if (cc != CURLE_OK && cc != CURLE_WRITE_ERROR) {
    snprintf(err, errcap, "%s", curl_easy_strerror(cc));
    return DL_RETRY;
  }
  if (p->http_code >= 400) {
    snprintf(err, errcap, "HTTP %ld", p->http_code);
    return (p->http_code == 429 || p->http_code >= 500) ? DL_RETRY : DL_FATAL;
  }
  return DL_OK;
}

/* ================================================================ small requests */
typedef struct {
  http_resp_t *r;
  size_t max;
  size_t cap;
  int overflow;
} mem_t;

static size_t mem_write_cb(char *d, size_t sz, size_t n, void *ud) {
  mem_t *m = ud;
  size_t len = sz * n;
  if (m->r->len + len > m->max) {
    m->overflow = 1;
    return 0;
  }
  if (m->r->len + len + 1 > m->cap) {
    size_t nc = m->cap ? m->cap * 2 : 16384;
    while (nc < m->r->len + len + 1) nc *= 2;
    char *nb = realloc(m->r->body, nc);
    if (!nb) return 0;
    m->r->body = nb;
    m->cap = nc;
  }
  memcpy(m->r->body + m->r->len, d, len);
  m->r->len += len;
  m->r->body[m->r->len] = 0;
  return len;
}

static size_t mem_header_cb(char *line, size_t sz, size_t n, void *ud) {
  mem_t *m = ud;
  size_t len = sz * n;
  const char *v;
  size_t vl;
  char tmp[1024];
  if (header_is(line, len, "Content-Type", &v, &vl)) copy_hdr(m->r->ctype, sizeof m->r->ctype, v, vl);
  else if (header_is(line, len, "Location", &v, &vl)) copy_hdr(m->r->location, sizeof m->r->location, v, vl);
  else if (header_is(line, len, "Content-Range", &v, &vl))
    copy_hdr(m->r->content_range, sizeof m->r->content_range, v, vl);
  else if (header_is(line, len, "Content-Disposition", &v, &vl)) {
    copy_hdr(tmp, sizeof tmp, v, vl);
    parse_content_disposition(tmp, m->r->filename, sizeof m->r->filename);
  }
  return len;
}

int http_fetch(const char *method, const char *url, const char *const *headers, const char *body, size_t body_len,
               size_t max, int follow, http_resp_t *resp, char *err, size_t errcap) {
  memset(resp, 0, sizeof *resp);
  mem_t m = {resp, max, 0, 0};
  CURL *c = curl_easy_init();
  if (!c) {
    snprintf(err, errcap, "curl init failed");
    return -1;
  }
  common_opts(c, url);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, follow ? 1L : 0L);
  struct curl_slist *hdrs = NULL;
  for (int i = 0; headers && headers[i]; i++) hdrs = curl_slist_append(hdrs, headers[i]);
  if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  if (method && strcmp(method, "GET") != 0) curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
  if (body) {
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_len);
  }
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, mem_header_cb);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &m);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
  CURLcode cc = curl_easy_perform(c);
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &resp->code);
  char *eff = NULL;
  curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
  if (eff) strlcpy_cf(resp->final_url, eff, sizeof resp->final_url);
  curl_easy_cleanup(c);
  curl_slist_free_all(hdrs);
  if (!resp->body) {
    resp->body = calloc(1, 1);
    resp->len = 0;
  }
  if (cc != CURLE_OK && !(cc == CURLE_WRITE_ERROR && m.overflow)) {
    snprintf(err, errcap, "%s", curl_easy_strerror(cc));
    return -1;
  }
  return 0;
}

void http_resp_free(http_resp_t *r) {
  free(r->body);
  r->body = NULL;
}

/* ================================================================ streaming proxy */
typedef struct {
  dl_header_fn on_head;
  dl_sink_fn sink;
  void *ctx;
  long code;
  int64_t total, cl, start;
  char ctype[128];
  int head_sent;
  int sink_failed;
  mega_ctr_t ctr;
  int have_ctr;
  int64_t pos;
} stream_t;

static size_t stream_header_cb(char *line, size_t sz, size_t n, void *ud) {
  stream_t *s = ud;
  size_t len = sz * n;
  const char *v;
  size_t vl;
  char tmp[256];
  if (len > 5 && !strncmp(line, "HTTP/", 5)) {
    const char *sp = memchr(line, ' ', len);
    s->code = sp ? strtol(sp + 1, NULL, 10) : 0;
    s->total = s->cl = -1;
  } else if (header_is(line, len, "Content-Range", &v, &vl)) {
    copy_hdr(tmp, sizeof tmp, v, vl);
    s->total = content_range_total(tmp);
  } else if (header_is(line, len, "Content-Length", &v, &vl)) {
    s->cl = strtoll(v, NULL, 10);
  } else if (header_is(line, len, "Content-Type", &v, &vl)) {
    copy_hdr(s->ctype, sizeof s->ctype, v, vl);
  }
  return len;
}

static size_t stream_write_cb(char *d, size_t sz, size_t n, void *ud) {
  stream_t *s = ud;
  size_t len = sz * n;
  if (!s->head_sent) {
    s->head_sent = 1;
    if (s->code >= 300) return 0;
    int64_t total = s->total >= 0 ? s->total : (s->code == 200 ? s->cl : -1);
    if (s->code == 200) s->start = 0;
    if (s->on_head && s->on_head(s->ctx, s->code, total, s->start, s->cl, s->ctype) != 0) {
      s->sink_failed = 1;
      return 0;
    }
    s->pos = s->start;
  }
  if (s->have_ctr) mega_ctr_apply(&s->ctr, (uint64_t)s->pos, (unsigned char *)d, len);
  s->pos += (int64_t)len;
  if (s->sink(s->ctx, d, len) != 0) {
    s->sink_failed = 1;
    return 0;
  }
  return len;
}

int dl_stream(const char *url, const char *auth, int64_t start, int64_t end, const unsigned char *mega_key,
              const unsigned char *mega_nonce, dl_header_fn on_head, dl_sink_fn sink, void *ctx, char *err,
              size_t errcap) {
  stream_t s;
  memset(&s, 0, sizeof s);
  s.on_head = on_head;
  s.sink = sink;
  s.ctx = ctx;
  s.start = start;
  s.total = s.cl = -1;
  if (mega_key) {
    if (mega_ctr_init(&s.ctr, mega_key, mega_nonce) != 0) return -1;
    s.have_ctr = 1;
  }
  CURL *c = curl_easy_init();
  common_opts(c, url);
  struct curl_slist *hdrs = NULL;
  char authh[600], range[96];
  if (auth && auth[0]) {
    snprintf(authh, sizeof authh, "Authorization: %s", auth);
    hdrs = curl_slist_append(hdrs, authh);
  }
  if (start > 0 || end >= 0) {
    if (end >= 0)
      snprintf(range, sizeof range, "Range: bytes=%lld-%lld", (long long)start, (long long)end);
    else
      snprintf(range, sizeof range, "Range: bytes=%lld-", (long long)start);
    hdrs = curl_slist_append(hdrs, range);
  }
  if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, stream_header_cb);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &s);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, stream_write_cb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 120L);
  CURLcode cc = curl_easy_perform(c);
  long code = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(c);
  curl_slist_free_all(hdrs);
  if (s.have_ctr) mega_ctr_free(&s.ctr);
  if (!s.head_sent && on_head) {
    /* Empty body or error before any data. */
    if (code < 300) on_head(ctx, code, s.total >= 0 ? s.total : s.cl, start, 0, s.ctype);
  }
  if (code >= 300) {
    snprintf(err, errcap, "Upstream HTTP %ld", code);
    return (int)code;
  }
  if (cc != CURLE_OK && !s.sink_failed) {
    snprintf(err, errcap, "%s", curl_easy_strerror(cc));
    return -1;
  }
  return s.sink_failed ? -2 : 0;
}
