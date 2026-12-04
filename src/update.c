#include "update.h"
#include "config.h"
#include "download.h"
#include "extract.h"
#include "log.h"
#include "pipeline.h"
#include "platform.h"
#include "queue.h"
#include "storage.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#if MBEDTLS_VERSION_MAJOR < 3
#define mbedtls_sha256_starts mbedtls_sha256_starts_ret
#define mbedtls_sha256_update mbedtls_sha256_update_ret
#define mbedtls_sha256_finish mbedtls_sha256_finish_ret
#endif

#define APP_TITLE "PPSA99595"

typedef enum { US_IDLE, US_CHECKING, US_UPTODATE, US_AVAILABLE, US_UPDATING, US_RESTARTING, US_ERROR } ustate_t;
static const char *k_state_names[] = {"idle", "checking", "up_to_date", "available", "updating", "restarting", "error"};

typedef struct {
  char name[128];
  char url[CF_URL_MAX];
  int64_t size;
  char sha256[65];
} asset_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static ustate_t g_state = US_IDLE;
static char g_latest[32];
static char g_notes[2048];
static char g_error[256];
static char g_step[128];
static int64_t g_last_check;
static asset_t g_elf, g_app;
static int g_want_check, g_want_apply;

int version_compare(const char *a, const char *b) {
  while (*a && !isdigit((unsigned char)*a)) a++;
  while (*b && !isdigit((unsigned char)*b)) b++;
  for (int i = 0; i < 4; i++) {
    long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
    if (x != y) return x > y ? 1 : -1;
    if (*a == '.') a++;
    if (*b == '.') b++;
    if (!*a && !*b) break;
  }
  return 0;
}

static void set_state(ustate_t s, const char *step) {
  pthread_mutex_lock(&g_mu);
  g_state = s;
  strlcpy_cf(g_step, step ? step : "", sizeof g_step);
  pthread_mutex_unlock(&g_mu);
}

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  pthread_mutex_lock(&g_mu);
  vsnprintf(g_error, sizeof g_error, fmt, ap);
  g_state = US_ERROR;
  pthread_mutex_unlock(&g_mu);
  va_end(ap);
  LOGI("update: %s", g_error);
}

static const char *api_url(char *buf, size_t cap) {
#if !CF_IS_PS5
  const char *t = getenv("CF_TEST_UPDATE_API");
  if (t) return t;
#endif
  snprintf(buf, cap, "https://api.github.com/repos/%s/releases/latest", UPDATE_REPO);
  return buf;
}

/* Ask GitHub for the latest release. 0 = ok (fills globals), -1 = error. */
static int do_check(void) {
  set_state(US_CHECKING, "Checking GitHub for a new version");
  char ub[256], err[256];
  const char *hdrs[] = {"Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28", NULL};
  http_resp_t r;
  if (http_fetch("GET", api_url(ub, sizeof ub), hdrs, NULL, 0, 512 * 1024, 1, &r, err, sizeof err) != 0) {
    set_error("Update check failed: %s", err);
    return -1;
  }
  if (r.code != 200) {
    long code = r.code;
    http_resp_free(&r);
    set_error(code == 404 ? "No release found on GitHub (or the repository is private)"
                          : "Update check failed: GitHub answered HTTP %ld",
              code);
    return -1;
  }
  cJSON *o = cJSON_Parse(r.body);
  http_resp_free(&r);
  cJSON *tag = cJSON_GetObjectItemCaseSensitive(o, "tag_name");
  if (!cJSON_IsString(tag)) {
    cJSON_Delete(o);
    set_error("Update check failed: unexpected reply from GitHub");
    return -1;
  }
  asset_t elf, app;
  memset(&elf, 0, sizeof elf);
  memset(&app, 0, sizeof app);
  cJSON *assets = cJSON_GetObjectItemCaseSensitive(o, "assets"), *a;
  cJSON_ArrayForEach(a, assets) {
    cJSON *nm = cJSON_GetObjectItemCaseSensitive(a, "name");
    cJSON *u = cJSON_GetObjectItemCaseSensitive(a, "browser_download_url");
    cJSON *sz = cJSON_GetObjectItemCaseSensitive(a, "size");
    cJSON *dg = cJSON_GetObjectItemCaseSensitive(a, "digest");
    if (!cJSON_IsString(nm) || !cJSON_IsString(u)) continue;
    asset_t *t = !strcmp(nm->valuestring, "cloudfetch.elf") ? &elf : !strcmp(nm->valuestring, APP_TITLE ".zip") ? &app : NULL;
    if (!t) continue;
    strlcpy_cf(t->name, nm->valuestring, sizeof t->name);
    strlcpy_cf(t->url, u->valuestring, sizeof t->url);
    t->size = cJSON_IsNumber(sz) ? (int64_t)sz->valuedouble : -1;
    if (cJSON_IsString(dg) && !strncmp(dg->valuestring, "sha256:", 7)) strlcpy_cf(t->sha256, dg->valuestring + 7, sizeof t->sha256);
  }
  cJSON *body = cJSON_GetObjectItemCaseSensitive(o, "body");
  pthread_mutex_lock(&g_mu);
  strlcpy_cf(g_latest, tag->valuestring, sizeof g_latest);
  strlcpy_cf(g_notes, cJSON_IsString(body) ? body->valuestring : "", sizeof g_notes);
  g_elf = elf;
  g_app = app;
  g_last_check = (int64_t)time(NULL);
  g_error[0] = 0;
  int newer = version_compare(g_latest, APP_VERSION) > 0;
  g_state = newer && elf.url[0] ? US_AVAILABLE : US_UPTODATE;
  g_step[0] = 0;
  pthread_mutex_unlock(&g_mu);
  LOGI("update: latest release %s, running %s%s", tag->valuestring, APP_VERSION, newer ? " -> update available" : "");
  cJSON_Delete(o);
  if (newer && !elf.url[0]) {
    set_error("Release %s has no cloudfetch.elf", g_latest);
    return -1;
  }
  return 0;
}

static int sha256_file(const char *path, char hex[65]) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts(&c, 0);
  unsigned char buf[65536], out[32];
  ssize_t n;
  while ((n = read(fd, buf, sizeof buf)) > 0) mbedtls_sha256_update(&c, buf, (size_t)n);
  close(fd);
  mbedtls_sha256_finish(&c, out);
  mbedtls_sha256_free(&c);
  for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", out[i]);
  return 0;
}

static int fetch_asset(const asset_t *a, const char *out, char *err, size_t errcap) {
  unlink(out);
  for (int attempt = 0; attempt < 3; attempt++) {
    dl_req_t r;
    memset(&r, 0, sizeof r);
    r.url = a->url;
    r.out_path = out;
    r.expected_size = a->size;
    r.connections = 1;
    dl_result_t dr = dl_file(&r, err, errcap);
    if (dr == DL_OK) break;
    if (dr != DL_RETRY || attempt == 2) return -1;
    sleep_ms(2000);
  }
  if (a->sha256[0]) {
    char hex[65];
    if (sha256_file(out, hex) != 0 || strcasecmp(hex, a->sha256) != 0) {
      snprintf(err, errcap, "%s failed its checksum", a->name);
      unlink(out);
      return -1;
    }
  }
  return 0;
}

/* Move every file under src into dst (same names), creating folders as needed. */
static int merge_tree(const char *src, const char *dst) {
  if (mkdir_p(dst, 0777) != 0) return -1;
  DIR *d = opendir(src);
  if (!d) return -1;
  struct dirent *e;
  int rc = 0;
  char s[CF_PATH_MAX], t[CF_PATH_MAX], tmp[CF_PATH_MAX + 8];
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    path_join(s, sizeof s, src, e->d_name);
    path_join(t, sizeof t, dst, e->d_name);
    if (is_dir(s)) {
      if (merge_tree(s, t) != 0) rc = -1;
      continue;
    }
    /* copy next to the target, then rename over it: never a half-written eboot.bin */
    snprintf(tmp, sizeof tmp, "%s.cfnew", t);
    if (copy_file(s, tmp) != 0 || rename(tmp, t) != 0) {
      unlink(tmp);
      rc = -1;
    } else {
      chmod(t, 0777);
    }
  }
  closedir(d);
  return rc;
}

static void do_apply(void) {
  pthread_mutex_lock(&g_mu);
  asset_t elf = g_elf, app = g_app;
  char latest[32];
  strlcpy_cf(latest, g_latest, sizeof latest);
  pthread_mutex_unlock(&g_mu);
  if (!elf.url[0]) {
    if (do_check() != 0) return;
    pthread_mutex_lock(&g_mu);
    elf = g_elf;
    app = g_app;
    strlcpy_cf(latest, g_latest, sizeof latest);
    pthread_mutex_unlock(&g_mu);
    if (version_compare(latest, APP_VERSION) <= 0) return;
  }
  char dir[CF_PATH_MAX], elf_path[CF_PATH_MAX], err[512] = "";
  path_join(dir, sizeof dir, cf_data_dir(), "update");
  rm_rf(dir);
  mkdir_p(dir, 0777);
  path_join(elf_path, sizeof elf_path, dir, "cloudfetch.elf");
  set_state(US_UPDATING, "Downloading cloudfetch.elf");
  plat_notify(APP_NAME ": updating to %s", latest);
  if (fetch_asset(&elf, elf_path, err, sizeof err) != 0) {
    set_error("Update failed: %s", err);
    return;
  }
  unsigned char magic[4] = {0};
  int fd = open(elf_path, O_RDONLY);
  if (fd < 0 || read(fd, magic, 4) != 4 || memcmp(magic, "\x7f" "ELF", 4) != 0) {
    if (fd >= 0) close(fd);
    set_error("Update failed: the downloaded cloudfetch.elf is not an ELF file");
    return;
  }
  close(fd);

  /* The home-screen app, if it is installed */
  char app_dir[CF_PATH_MAX];
  storage_path(app_dir, sizeof app_dir, "/data/homebrew/" APP_TITLE);
  if (app.url[0] && is_dir(app_dir)) {
    char zip[CF_PATH_MAX], tmp[CF_PATH_MAX], inner[CF_PATH_MAX];
    path_join(zip, sizeof zip, dir, APP_TITLE ".zip");
    path_join(tmp, sizeof tmp, dir, "app");
    set_state(US_UPDATING, "Updating the home-screen app");
    if (fetch_asset(&app, zip, err, sizeof err) == 0) {
      char *vols[1] = {zip};
      extract_opts_t o = {vols, 1, 0, tmp, "", 0777, NULL, NULL, NULL};
      int64_t bytes = 0;
      int nfiles = 0;
      path_join(inner, sizeof inner, tmp, APP_TITLE);
      if (extract_run(&o, err, sizeof err, &bytes, &nfiles) == 0 && is_dir(inner) && merge_tree(inner, app_dir) == 0)
        LOGI("update: home-screen app updated (%d files)", nfiles);
      else
        LOGI("update: home-screen app not updated: %s", err[0] ? err : "copy failed");
    } else {
      LOGI("update: home-screen app not updated: %s", err);
    }
  }

  /* Keep copies where the payload is started from */
  char keep[CF_PATH_MAX], onion[CF_PATH_MAX], tmpc[CF_PATH_MAX + 8];
  path_join(keep, sizeof keep, cf_data_dir(), "cloudfetch.elf");
  snprintf(tmpc, sizeof tmpc, "%s.cfnew", keep);
  if (copy_file(elf_path, tmpc) == 0) rename(tmpc, keep);
  storage_path(onion, sizeof onion, "/data/OnionHEN/payloads/cloudfetch.elf");
  if (is_regular(onion)) {
    snprintf(tmpc, sizeof tmpc, "%s.cfnew", onion);
    if (copy_file(elf_path, tmpc) == 0 && rename(tmpc, onion) == 0) {
      chmod(onion, 0777);
      LOGI("update: replaced %s", onion);
    }
  }

  /* Start the new version; it stops this one and picks up the queue. */
  set_state(US_RESTARTING, "Starting the new version");
  queue_save();
  LOGI("update: starting %s", latest);
  if (plat_restart_with(elf_path, err, sizeof err) != 0) {
    set_error("Downloaded %s but could not start it: %s. It starts next time you load CloudFetch.", latest, err);
    return;
  }
#if CF_IS_PS5
  /* The new copy stops this one within a few seconds. If it doesn't, say so. */
  for (int i = 0; i < 300 && !g_cf_shutdown; i++) sleep_ms(100);
  if (!g_cf_shutdown)
    set_error("%s was sent to elfldr but did not take over. Load %s/cloudfetch.elf yourself.", latest, cf_data_dir());
#endif
}

static void *update_thread(void *arg) {
  CF_UNUSED(arg);
  int first_delay = 90;
#if !CF_IS_PS5
  if (getenv("CF_TEST_UPDATE_DELAY")) first_delay = atoi(getenv("CF_TEST_UPDATE_DELAY"));
#endif
  int64_t next_auto = now_ms() + (int64_t)first_delay * 1000;
  while (!g_cf_shutdown) {
    pthread_mutex_lock(&g_mu);
    int check = g_want_check, apply = g_want_apply;
    g_want_check = g_want_apply = 0;
    pthread_mutex_unlock(&g_mu);
    if (apply) {
      do_apply();
    } else if (check) {
      do_check();
    } else if (g_cfg.auto_update && now_ms() >= next_auto) {
      if (do_check() == 0 && g_state == US_AVAILABLE) {
        if (queue_active_count() == 0) {
          do_apply();
          next_auto = now_ms() + 6LL * 3600 * 1000;
        } else {
          LOGI("update: %s is ready; waiting until downloads finish", g_latest);
          next_auto = now_ms() + 10LL * 60 * 1000;
        }
      } else {
        /* no release yet / GitHub unreachable: try again soon; otherwise every 6 hours */
        next_auto = now_ms() + (g_state == US_ERROR ? 10LL * 60 : 6LL * 3600) * 1000;
      }
    }
    pthread_mutex_lock(&g_mu);
    if (!g_want_check && !g_want_apply) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec += 1;
      pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
    pthread_mutex_unlock(&g_mu);
  }
  return NULL;
}

void update_start(void) {
  pthread_t th;
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  pthread_create(&th, &at, update_thread, NULL);
  pthread_attr_destroy(&at);
}

static int request(int *flag) {
  pthread_mutex_lock(&g_mu);
  int busy = g_state == US_CHECKING || g_state == US_UPDATING || g_state == US_RESTARTING;
  if (!busy) {
    *flag = 1;
    pthread_cond_signal(&g_cv);
  }
  pthread_mutex_unlock(&g_mu);
  return busy ? -1 : 0;
}

int update_request_check(void) { return request(&g_want_check); }
int update_request_apply(void) { return request(&g_want_apply); }

char *update_status_json(void) {
  cJSON *o = cJSON_CreateObject();
  pthread_mutex_lock(&g_mu);
  cJSON_AddStringToObject(o, "current", APP_VERSION);
  cJSON_AddStringToObject(o, "latest", g_latest);
  cJSON_AddStringToObject(o, "state", k_state_names[g_state]);
  cJSON_AddBoolToObject(o, "available", g_latest[0] && version_compare(g_latest, APP_VERSION) > 0);
  cJSON_AddStringToObject(o, "step", g_step);
  cJSON_AddStringToObject(o, "error", g_error);
  cJSON_AddStringToObject(o, "notes", g_notes);
  cJSON_AddNumberToObject(o, "last_check", (double)g_last_check);
  cJSON_AddStringToObject(o, "repo", UPDATE_REPO);
  cJSON_AddBoolToObject(o, "auto", g_cfg.auto_update);
  pthread_mutex_unlock(&g_mu);
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return s;
}
