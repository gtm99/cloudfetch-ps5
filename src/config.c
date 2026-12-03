#include "config.h"
#include "log.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

#include <ctype.h>

cf_config_t g_cfg;
static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;

/* Ports used by the payloads this app runs next to (checked in their sources, Dec 2026). */
static const struct {
  int lo, hi;
  const char *owner;
} k_reserved[] = {
    {21, 21, "FTP"},
    {1337, 1337, "etaHEN / OnionHEN FTP plugin"},
    {2121, 2121, "ftpsrv"},
    {2159, 2159, "gdbsrv"},
    {2323, 2323, "shsrv"},
    {3232, 3232, "klogsrv"},
    {8000, 8000, "etaHEN Discord RPC"},
    {8080, 8080, "websrv"},
    {8084, 8084, "Payload Manager"},
    {9020, 9020, "OnionHEN loader / exploit elfldr"},
    {9021, 9021, "elfldr"},
    {9028, 9028, "etaHEN command server"},
    {9048, 9048, "OnionHEN control"},
    {9081, 9081, "etaHEN klog"},
    {9088, 9088, "OnionHEN logger"},
    {9090, 9090, "etaHEN Direct PKG installer"},
    {9115, 9115, "ps5upload installer"},
    {9120, 9120, "ps5upload helper"},
    {9180, 9181, "ps5upload Minion"},
    {9295, 9304, "Remote Play"},
    {10101, 10101, "ShadowMountPlus"},
    {12800, 12800, "DPI v2 WebUI"},
};

int config_port_reserved(int port, const char **owner) {
  for (size_t i = 0; i < CF_ARRAY_LEN(k_reserved); i++) {
    if (port >= k_reserved[i].lo && port <= k_reserved[i].hi) {
      if (owner) *owner = k_reserved[i].owner;
      return 1;
    }
  }
  return 0;
}

void config_defaults(cf_config_t *c) {
  memset(c, 0, sizeof *c);
  c->port = CF_DEFAULT_PORT;
  c->max_parallel = 2;
  c->connections = 4;
  c->auto_update = 1;
  c->max_retries = 10;
  c->notify_done = 1;
  c->notify_errors = 1;
  c->smp_rescan = 1;
  c->smp_port = 10101;
  c->chmod_internal = 1;
  c->open_browser = 0;
  c->extract_ratio_pct = 110;
  c->keep_partial_on_cancel = 0;
#if CF_IS_PS5
  snprintf(c->default_dest, sizeof c->default_dest, "/data/homebrew");
  snprintf(c->default_image_dest, sizeof c->default_image_dest, "/mnt/usb0/homebrew");
#else
  snprintf(c->default_dest, sizeof c->default_dest, "%s/downloads", cf_data_dir());
  snprintf(c->default_image_dest, sizeof c->default_image_dest, "%s/downloads", cf_data_dir());
#endif
  snprintf(c->user_agent, sizeof c->user_agent, APP_NAME "/" APP_VERSION);
}

static void cfg_path(char *out, size_t cap) { path_join(out, cap, cf_data_dir(), "config.json"); }

static void get_int(cJSON *o, const char *k, int *dst, int lo, int hi) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (cJSON_IsNumber(v)) {
    int x = v->valueint;
    if (x >= lo && x <= hi) *dst = x;
  } else if (cJSON_IsBool(v)) {
    *dst = cJSON_IsTrue(v) ? 1 : 0;
  }
}

static void get_str(cJSON *o, const char *k, char *dst, size_t cap) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (cJSON_IsString(v) && v->valuestring) strlcpy_cf(dst, v->valuestring, cap);
}

static int apply_json(cf_config_t *c, cJSON *o, char *err, size_t errcap) {
  cf_config_t n = *c;
  get_int(o, "port", &n.port, 1, 65535);
  get_int(o, "max_parallel", &n.max_parallel, 1, 4);
  get_int(o, "connections", &n.connections, 1, 8);
  get_int(o, "auto_update", &n.auto_update, 0, 1);
  get_int(o, "max_retries", &n.max_retries, 0, 100);
  get_int(o, "speed_limit_kbps", &n.speed_limit_kbps, 0, 10000000);
  get_int(o, "notify_done", &n.notify_done, 0, 1);
  get_int(o, "notify_errors", &n.notify_errors, 0, 1);
  get_int(o, "smp_rescan", &n.smp_rescan, 0, 1);
  get_int(o, "smp_port", &n.smp_port, 1, 65535);
  get_int(o, "chmod_internal", &n.chmod_internal, 0, 1);
  get_int(o, "open_browser", &n.open_browser, 0, 1);
  get_int(o, "extract_ratio_pct", &n.extract_ratio_pct, 0, 1000);
  get_int(o, "keep_partial_on_cancel", &n.keep_partial_on_cancel, 0, 1);
  get_str(o, "pin", n.pin, sizeof n.pin);
  get_str(o, "default_dest", n.default_dest, sizeof n.default_dest);
  get_str(o, "default_image_dest", n.default_image_dest, sizeof n.default_image_dest);
  get_str(o, "user_agent", n.user_agent, sizeof n.user_agent);
  str_trim(n.pin);
  for (char *p = n.pin; *p; p++) {
    if (!isdigit((unsigned char)*p)) {
      if (err) snprintf(err, errcap, "The PIN may only contain digits.");
      return -1;
    }
  }
  const char *owner = NULL;
  if (config_port_reserved(n.port, &owner)) {
    if (err) snprintf(err, errcap, "Port %d is used by %s. Pick another port.", n.port, owner);
    return -1;
  }
  *c = n;
  return 0;
}

int config_load(void) {
  char path[CF_PATH_MAX];
  cfg_path(path, sizeof path);
  pthread_mutex_lock(&g_cfg_lock);
  config_defaults(&g_cfg);
  char *txt = read_text_file(path, 64 * 1024, NULL);
  if (txt) {
    cJSON *o = cJSON_Parse(txt);
    if (o) {
      char err[160];
      if (apply_json(&g_cfg, o, err, sizeof err) != 0) LOGI("config: %s (keeping defaults for that field)", err);
      cJSON_Delete(o);
    } else {
      LOGI("config: %s is not valid JSON, using defaults", path);
    }
    free(txt);
  }
  pthread_mutex_unlock(&g_cfg_lock);
  return 0;
}

char *config_to_json(int include_secret) {
  pthread_mutex_lock(&g_cfg_lock);
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "port", g_cfg.port);
  if (include_secret) cJSON_AddStringToObject(o, "pin", g_cfg.pin);
  cJSON_AddBoolToObject(o, "pin_set", g_cfg.pin[0] != 0);
  cJSON_AddNumberToObject(o, "max_parallel", g_cfg.max_parallel);
  cJSON_AddNumberToObject(o, "connections", g_cfg.connections);
  cJSON_AddBoolToObject(o, "auto_update", g_cfg.auto_update);
  cJSON_AddNumberToObject(o, "max_retries", g_cfg.max_retries);
  cJSON_AddNumberToObject(o, "speed_limit_kbps", g_cfg.speed_limit_kbps);
  cJSON_AddBoolToObject(o, "notify_done", g_cfg.notify_done);
  cJSON_AddBoolToObject(o, "notify_errors", g_cfg.notify_errors);
  cJSON_AddBoolToObject(o, "smp_rescan", g_cfg.smp_rescan);
  cJSON_AddNumberToObject(o, "smp_port", g_cfg.smp_port);
  cJSON_AddBoolToObject(o, "chmod_internal", g_cfg.chmod_internal);
  cJSON_AddBoolToObject(o, "open_browser", g_cfg.open_browser);
  cJSON_AddNumberToObject(o, "extract_ratio_pct", g_cfg.extract_ratio_pct);
  cJSON_AddBoolToObject(o, "keep_partial_on_cancel", g_cfg.keep_partial_on_cancel);
  cJSON_AddStringToObject(o, "default_dest", g_cfg.default_dest);
  cJSON_AddStringToObject(o, "default_image_dest", g_cfg.default_image_dest);
  cJSON_AddStringToObject(o, "user_agent", g_cfg.user_agent);
  pthread_mutex_unlock(&g_cfg_lock);
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  return s;
}

int config_save(void) {
  char path[CF_PATH_MAX];
  cfg_path(path, sizeof path);
  char *s = config_to_json(1);
  if (!s) return -1;
  int rc = write_file_atomic(path, s, strlen(s));
  free(s);
  return rc;
}

int config_update_from_json(const char *json, char *err, size_t errcap) {
  cJSON *o = cJSON_Parse(json);
  if (!o) {
    snprintf(err, errcap, "Invalid JSON");
    return -1;
  }
  pthread_mutex_lock(&g_cfg_lock);
  int rc = apply_json(&g_cfg, o, err, errcap);
  pthread_mutex_unlock(&g_cfg_lock);
  cJSON_Delete(o);
  if (rc == 0) config_save();
  return rc;
}
