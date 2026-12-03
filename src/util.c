#include "util.h"

#include <ctype.h>
#include <strings.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
  }
}

int mkdir_p(const char *path, int mode) {
  char tmp[CF_PATH_MAX];
  size_t len = strlcpy_cf(tmp, path, sizeof tmp);
  if (!len) return -1;
  if (tmp[len - 1] == '/') tmp[len - 1] = 0;
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = 0;
      if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
      *p = '/';
    }
  }
  if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
  return is_dir(tmp) ? 0 : -1;
}

int path_exists(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0;
}

int is_dir(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int is_regular(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int64_t file_size(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return -1;
  return (int64_t)st.st_size;
}

void path_join(char *out, size_t cap, const char *a, const char *b) {
  size_t la = strlen(a);
  while (*b == '/') b++;
  if (la && a[la - 1] == '/')
    snprintf(out, cap, "%s%s", a, b);
  else
    snprintf(out, cap, "%s/%s", a, b);
}

const char *path_basename(const char *p) {
  const char *s = strrchr(p, '/');
  return s ? s + 1 : p;
}

void path_dirname(const char *p, char *out, size_t cap) {
  strlcpy_cf(out, p, cap);
  char *s = strrchr(out, '/');
  if (s == out)
    out[1] = 0;
  else if (s)
    *s = 0;
  else
    strlcpy_cf(out, ".", cap);
}

void sanitize_filename(char *name) {
  for (char *p = name; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
        c == '>' || c == '|')
      *p = '_';
  }
  str_trim(name);
  if (!strcmp(name, ".") || !strcmp(name, "..") || !name[0]) strcpy(name, "download.bin");
}

int relpath_is_safe(const char *rel) {
  if (!rel || !*rel || rel[0] == '/') return 0;
  const char *p = rel;
  while (*p) {
    const char *e = strchr(p, '/');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    if (n == 0 && e) return 0;
    if (n == 2 && p[0] == '.' && p[1] == '.') return 0;
    if (!e) break;
    p = e + 1;
  }
  return strstr(rel, "\\") == NULL;
}

int str_endswith_ci(const char *s, const char *suffix) {
  size_t a = strlen(s), b = strlen(suffix);
  if (b > a) return 0;
  return strcasecmp(s + a - b, suffix) == 0;
}

int str_startswith(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }

char *str_trim(char *s) {
  size_t n = strlen(s);
  while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
  size_t i = 0;
  while (s[i] && isspace((unsigned char)s[i])) i++;
  if (i) memmove(s, s + i, n - i + 1);
  return s;
}

void str_lower(char *s) {
  for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

size_t strlcpy_cf(char *dst, const char *src, size_t cap) {
  size_t n = strlen(src);
  if (cap) {
    size_t c = n >= cap ? cap - 1 : n;
    memcpy(dst, src, c);
    dst[c] = 0;
  }
  return n;
}

static void nearest_existing(const char *path, char *out, size_t cap) {
  strlcpy_cf(out, path, cap);
  while (!is_dir(out)) {
    char *s = strrchr(out, '/');
    if (!s || s == out) {
      strlcpy_cf(out, "/", cap);
      return;
    }
    *s = 0;
  }
}

int fs_space(const char *path, int64_t *free_bytes, int64_t *total_bytes) {
  char p[CF_PATH_MAX];
  nearest_existing(path, p, sizeof p);
  struct statvfs sv;
  if (statvfs(p, &sv) != 0) return -1;
  if (free_bytes) *free_bytes = (int64_t)sv.f_bavail * (int64_t)sv.f_frsize;
  if (total_bytes) *total_bytes = (int64_t)sv.f_blocks * (int64_t)sv.f_frsize;
  return 0;
}

int fs_id(const char *path, uint64_t *id) {
  char p[CF_PATH_MAX];
  nearest_existing(path, p, sizeof p);
  struct stat st;
  if (stat(p, &st) != 0) return -1;
  *id = (uint64_t)st.st_dev;
  return 0;
}

int is_mountpoint(const char *path) {
  struct stat a, b;
  char parent[CF_PATH_MAX];
  if (stat(path, &a) != 0 || !S_ISDIR(a.st_mode)) return 0;
  path_dirname(path, parent, sizeof parent);
  if (stat(parent, &b) != 0) return 0;
  return a.st_dev != b.st_dev;
}

int is_writable_dir(const char *path) { return is_dir(path) && access(path, W_OK) == 0; }

int chmod_recursive(const char *path, int mode) {
  struct stat st;
  if (lstat(path, &st) != 0) return -1;
  if (S_ISLNK(st.st_mode)) return 0;
  chmod(path, mode);
  if (!S_ISDIR(st.st_mode)) return 0;
  DIR *d = opendir(path);
  if (!d) return -1;
  struct dirent *e;
  char child[CF_PATH_MAX];
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    path_join(child, sizeof child, path, e->d_name);
    chmod_recursive(child, mode);
  }
  closedir(d);
  return 0;
}

int rm_rf(const char *path) {
  struct stat st;
  if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
  if (!S_ISDIR(st.st_mode)) return unlink(path);
  DIR *d = opendir(path);
  if (!d) return -1;
  struct dirent *e;
  char child[CF_PATH_MAX];
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    path_join(child, sizeof child, path, e->d_name);
    rm_rf(child);
  }
  closedir(d);
  return rmdir(path);
}

int copy_file(const char *src, const char *dst) {
  int in = open(src, O_RDONLY);
  if (in < 0) return -1;
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0777);
  if (out < 0) {
    close(in);
    return -1;
  }
  size_t cap = 1 << 20;
  char *buf = malloc(cap);
  int rc = buf ? 0 : -1;
  while (!rc) {
    ssize_t n = read(in, buf, cap);
    if (n < 0) {
      if (errno == EINTR) continue;
      rc = -1;
      break;
    }
    if (n == 0) break;
    for (ssize_t off = 0; off < n;) {
      ssize_t w = write(out, buf + off, (size_t)(n - off));
      if (w < 0) {
        if (errno == EINTR) continue;
        rc = -1;
        break;
      }
      off += w;
    }
  }
  free(buf);
  close(in);
  if (close(out) != 0) rc = -1;
  if (rc) unlink(dst);
  return rc;
}

int move_file(const char *src, const char *dst) {
  if (rename(src, dst) == 0) return 0;
  if (errno != EXDEV) return -1;
  if (copy_file(src, dst) != 0) return -1;
  return unlink(src);
}

void human_size(int64_t b, char *out, size_t cap) {
  const char *u[] = {"B", "KB", "MB", "GB", "TB"};
  double v = (double)b;
  int i = 0;
  while (v >= 1024.0 && i < 4) {
    v /= 1024.0;
    i++;
  }
  snprintf(out, cap, i ? "%.2f %s" : "%.0f %s", v, u[i]);
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  c = tolower(c);
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

int url_decode(const char *in, char *out, size_t cap) {
  size_t o = 0;
  for (size_t i = 0; in[i] && o + 1 < cap; i++) {
    if (in[i] == '%' && hexval(in[i + 1]) >= 0 && hexval(in[i + 2]) >= 0) {
      out[o++] = (char)(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
      i += 2;
    } else if (in[i] == '+') {
      out[o++] = ' ';
    } else {
      out[o++] = in[i];
    }
  }
  out[o] = 0;
  return (int)o;
}

int url_encode(const char *in, char *out, size_t cap) {
  static const char hex[] = "0123456789ABCDEF";
  size_t o = 0;
  for (; *in; in++) {
    unsigned char c = (unsigned char)*in;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      if (o + 1 >= cap) break;
      out[o++] = (char)c;
    } else {
      if (o + 3 >= cap) break;
      out[o++] = '%';
      out[o++] = hex[c >> 4];
      out[o++] = hex[c & 15];
    }
  }
  out[o] = 0;
  return (int)o;
}

void url_host(const char *url, char *out, size_t cap) {
  const char *p = strstr(url, "://");
  p = p ? p + 3 : url;
  const char *at = NULL;
  const char *e = p;
  while (*e && *e != '/' && *e != '?' && *e != '#') {
    if (*e == '@') at = e;
    e++;
  }
  if (at) p = at + 1;
  size_t n = (size_t)(e - p);
  if (n >= cap) n = cap - 1;
  memcpy(out, p, n);
  out[n] = 0;
  char *colon = strrchr(out, ':');
  if (colon && !strchr(out, ']')) *colon = 0;
  str_lower(out);
}

void url_filename(const char *url, char *out, size_t cap) {
  char tmp[CF_URL_MAX];
  strlcpy_cf(tmp, url, sizeof tmp);
  char *q = strpbrk(tmp, "?#");
  if (q) *q = 0;
  size_t n = strlen(tmp);
  while (n && tmp[n - 1] == '/') tmp[--n] = 0;
  const char *slash = strrchr(tmp, '/');
  const char *base = slash ? slash + 1 : tmp;
  if (strstr(tmp, "://") && slash && slash[-1] == '/') base = ""; /* only host */
  url_decode(base, out, cap);
  sanitize_filename(out);
}

int url_query_get(const char *url, const char *key, char *out, size_t cap) {
  const char *q = strchr(url, '?');
  if (!q) return 0;
  size_t kl = strlen(key);
  const char *p = q + 1;
  while (*p && *p != '#') {
    const char *amp = p;
    while (*amp && *amp != '&' && *amp != '#') amp++;
    if (!strncmp(p, key, kl) && p[kl] == '=') {
      size_t n = (size_t)(amp - (p + kl + 1));
      if (n >= cap) n = cap - 1;
      memcpy(out, p + kl + 1, n);
      out[n] = 0;
      return 1;
    }
    if (!strncmp(p, key, kl) && (p + kl == amp)) {
      if (cap) out[0] = 0;
      return 1;
    }
    p = *amp == '&' ? amp + 1 : amp;
  }
  return 0;
}

void url_query_set(const char *url, const char *key, const char *val, char *out, size_t cap) {
  char base[CF_URL_MAX], frag[CF_URL_MAX] = "", rebuilt[CF_URL_MAX] = "";
  strlcpy_cf(base, url, sizeof base);
  char *h = strchr(base, '#');
  if (h) {
    strlcpy_cf(frag, h, sizeof frag);
    *h = 0;
  }
  char *q = strchr(base, '?');
  size_t kl = strlen(key);
  int found = 0;
  if (q) {
    *q = 0;
    char *p = q + 1;
    while (p && *p) {
      char *amp = strchr(p, '&');
      if (amp) *amp = 0;
      size_t used = strlen(rebuilt);
      const char *sep = used ? "&" : "";
      if (!strncmp(p, key, kl) && (p[kl] == '=' || p[kl] == 0)) {
        snprintf(rebuilt + used, sizeof rebuilt - used, "%s%s=%s", sep, key, val);
        found = 1;
      } else {
        snprintf(rebuilt + used, sizeof rebuilt - used, "%s%s", sep, p);
      }
      p = amp ? amp + 1 : NULL;
    }
  }
  if (!found) {
    size_t used = strlen(rebuilt);
    snprintf(rebuilt + used, sizeof rebuilt - used, "%s%s=%s", used ? "&" : "", key, val);
  }
  snprintf(out, cap, "%s?%s%s", base, rebuilt, frag);
}

int b64_encode(const unsigned char *in, size_t n, char *out, size_t cap, int urlsafe) {
  const char *tbl = urlsafe ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                            : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = (uint32_t)in[i] << 16;
    if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
    if (i + 2 < n) v |= in[i + 2];
    char c[4] = {tbl[(v >> 18) & 63], tbl[(v >> 12) & 63], tbl[(v >> 6) & 63], tbl[v & 63]};
    int emit = (i + 2 < n) ? 4 : (i + 1 < n) ? 3 : 2;
    for (int k = 0; k < 4; k++) {
      if (o + 1 >= cap) return -1;
      if (k < emit)
        out[o++] = c[k];
      else if (!urlsafe)
        out[o++] = '=';
    }
  }
  out[o] = 0;
  return (int)o;
}

static int b64v(int c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;
  if (c == '/' || c == '_') return 63;
  return -1;
}

int b64_decode(const char *in, unsigned char *out, size_t cap) {
  uint32_t acc = 0;
  int bits = 0;
  size_t o = 0;
  for (; *in; in++) {
    int v = b64v((unsigned char)*in);
    if (v < 0) {
      if (*in == '=') break;
      continue;
    }
    acc = (acc << 6) | (uint32_t)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (o >= cap) return -1;
      out[o++] = (unsigned char)((acc >> bits) & 0xff);
    }
  }
  return (int)o;
}

void random_hex(char *out, size_t nbytes) {
  static const char hex[] = "0123456789abcdef";
  unsigned char b[64];
  if (nbytes > sizeof b) nbytes = sizeof b;
  int fd = open("/dev/urandom", O_RDONLY);
  ssize_t got = fd >= 0 ? read(fd, b, nbytes) : -1;
  if (fd >= 0) close(fd);
  if (got != (ssize_t)nbytes) {
    /* Fallback: not cryptographic, but tokens are only used on a LAN. */
    uint64_t x = (uint64_t)now_ms() ^ ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)out;
    for (size_t i = 0; i < nbytes; i++) {
      x ^= x << 13;
      x ^= x >> 7;
      x ^= x << 17;
      b[i] = (unsigned char)x;
    }
  }
  for (size_t i = 0; i < nbytes; i++) {
    out[i * 2] = hex[b[i] >> 4];
    out[i * 2 + 1] = hex[b[i] & 15];
  }
  out[nbytes * 2] = 0;
}

char *read_text_file(const char *path, size_t max, size_t *len_out) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  char *buf = malloc(max + 1);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  size_t n = fread(buf, 1, max, f);
  fclose(f);
  buf[n] = 0;
  if (len_out) *len_out = n;
  return buf;
}

int write_file_atomic(const char *path, const char *data, size_t len) {
  char tmp[CF_PATH_MAX + 8];
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      close(fd);
      unlink(tmp);
      return -1;
    }
    off += (size_t)w;
  }
  fsync(fd);
  close(fd);
  return rename(tmp, path);
}
