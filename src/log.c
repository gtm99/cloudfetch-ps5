#include "log.h"

#include <stdarg.h>
#include <time.h>
#include <sys/stat.h>

#define LOG_RING_LINES 300
#define LOG_LINE_MAX   512
#define LOG_FILE_MAX   (2 * 1024 * 1024)

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_ring[LOG_RING_LINES][LOG_LINE_MAX];
static int g_ring_head;  /* next slot to write */
static int g_ring_count;
static char g_log_path[CF_PATH_MAX];

void log_init(const char *path) {
  pthread_mutex_lock(&g_log_lock);
  snprintf(g_log_path, sizeof g_log_path, "%s", path ? path : "");
  pthread_mutex_unlock(&g_log_lock);
}

static void rotate_if_needed(void) {
  struct stat st;
  if (!g_log_path[0] || stat(g_log_path, &st) != 0) return;
  if (st.st_size < LOG_FILE_MAX) return;
  char old[CF_PATH_MAX + 8];
  snprintf(old, sizeof old, "%s.1", g_log_path);
  rename(g_log_path, old);
}

void log_msg(const char *fmt, ...) {
  char line[LOG_LINE_MAX];
  char msg[LOG_LINE_MAX - 32];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);

  time_t now = time(NULL);
  struct tm tmv;
  localtime_r(&now, &tmv);
  snprintf(line, sizeof line, "%02d:%02d:%02d %s", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msg);
  size_t n = strlen(line);
  while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;

  pthread_mutex_lock(&g_log_lock);
  printf("[" APP_ID "] %s\n", line);
  fflush(stdout);
  memcpy(g_ring[g_ring_head], line, n + 1);
  g_ring_head = (g_ring_head + 1) % LOG_RING_LINES;
  if (g_ring_count < LOG_RING_LINES) g_ring_count++;
  if (g_log_path[0]) {
    rotate_if_needed();
    FILE *f = fopen(g_log_path, "a");
    if (f) {
      fprintf(f, "%s\n", line);
      fclose(f);
    }
  }
  pthread_mutex_unlock(&g_log_lock);
}

size_t log_tail(char *buf, size_t cap) {
  size_t used = 0;
  if (!cap) return 0;
  buf[0] = 0;
  pthread_mutex_lock(&g_log_lock);
  int start = (g_ring_head - g_ring_count + LOG_RING_LINES) % LOG_RING_LINES;
  for (int i = 0; i < g_ring_count; i++) {
    const char *l = g_ring[(start + i) % LOG_RING_LINES];
    size_t ln = strlen(l);
    if (used + ln + 2 > cap) break;
    memcpy(buf + used, l, ln);
    used += ln;
    buf[used++] = '\n';
    buf[used] = 0;
  }
  pthread_mutex_unlock(&g_log_lock);
  return used;
}
