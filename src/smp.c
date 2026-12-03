#include "smp.h"
#include "storage.h"
#include "config.h"
#include "download.h"
#include "log.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

#include <ctype.h>

#define SMP_CONFIG "/data/shadowmount/config.ini"

/* Port from [api] port= in SMP's config.ini (read only), else our setting (default 10101). */
int smp_port(void) {
  int port = g_cfg.smp_port > 0 ? g_cfg.smp_port : 10101;
  char cfgpath[CF_PATH_MAX];
  storage_path(cfgpath, sizeof cfgpath, SMP_CONFIG);
  char *ini = read_text_file(cfgpath, 256 * 1024, NULL);
  if (!ini) return port;
  int in_api = 0;
  char *save = NULL;
  for (char *line = strtok_r(ini, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    str_trim(line);
    if (line[0] == '[') {
      in_api = !strncmp(line, "[api]", 5);
      continue;
    }
    /* Legacy flat key */
    if (!strncmp(line, "api_port", 8)) {
      char *eq = strchr(line, '=');
      if (eq && atoi(eq + 1) > 0) port = atoi(eq + 1);
    }
    if (in_api && !strncmp(line, "port", 4)) {
      char *eq = strchr(line, '=');
      if (eq && atoi(eq + 1) > 0) port = atoi(eq + 1);
    }
  }
  free(ini);
  return port;
}

static int smp_post(const char *route, const char *body, cJSON **out, char *err, size_t errcap) {
  char url[128];
  snprintf(url, sizeof url, "http://127.0.0.1:%d%s", smp_port(), route);
  const char *hdrs[] = {"Content-Type: application/json", NULL};
  http_resp_t r;
  if (http_fetch("POST", url, hdrs, body, strlen(body), 1024 * 1024, 0, &r, err, errcap) != 0) return -1;
  cJSON *o = cJSON_Parse(r.body);
  long code = r.code;
  http_resp_free(&r);
  if (!o) {
    snprintf(err, errcap, "ShadowMountPlus returned HTTP %ld without JSON", code);
    return -1;
  }
  cJSON *st = cJSON_GetObjectItemCaseSensitive(o, "status");
  if (code >= 400 || !cJSON_IsNumber(st) || st->valueint != 0) {
    cJSON *e = cJSON_GetObjectItemCaseSensitive(o, "error");
    snprintf(err, errcap, "ShadowMountPlus: %s (HTTP %ld)", cJSON_IsString(e) ? e->valuestring : "error", code);
    cJSON_Delete(o);
    return -1;
  }
  *out = o;
  return 0;
}

int smp_query(smp_status_t *st) {
  memset(st, 0, sizeof *st);
  st->port = smp_port();
  char err[256];
  cJSON *o = NULL;
  if (smp_post("/api/v1/version", "{}", &o, err, sizeof err) != 0) return -1;
  st->reachable = 1;
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "shadowmount_version");
  if (cJSON_IsString(v)) strlcpy_cf(st->version, v->valuestring, sizeof st->version);
  cJSON *caps = cJSON_GetObjectItemCaseSensitive(o, "capabilities");
  cJSON *c;
  cJSON_ArrayForEach(c, caps) {
    if (cJSON_IsString(c) && !strcmp(c->valuestring, "rescan")) st->has_rescan = 1;
  }
  cJSON_Delete(o);
  if (smp_post("/api/v1/settings", "{}", &o, err, sizeof err) == 0) {
    cJSON *paths = cJSON_GetObjectItemCaseSensitive(o, "scan_paths");
    cJSON_ArrayForEach(c, paths) {
      if (cJSON_IsString(c) && st->nscan_paths < 16)
        strlcpy_cf(st->scan_paths[st->nscan_paths++], c->valuestring, CF_PATH_MAX);
    }
    cJSON_Delete(o);
  }
  return 0;
}

int smp_rescan(char *deferred_reason, size_t cap, char *err, size_t errcap) {
  if (deferred_reason && cap) deferred_reason[0] = 0;
  smp_status_t st;
  if (smp_query(&st) != 0) {
    snprintf(err, errcap, "ShadowMountPlus API is not reachable on 127.0.0.1:%d", st.port);
    return -1;
  }
  if (!st.has_rescan) {
    snprintf(err, errcap, "This ShadowMountPlus version has no rescan call; it will find the game on its next scan");
    return -1;
  }
  cJSON *o = NULL;
  if (smp_post("/api/v1/scan", "{\"reset_attempts\":false}", &o, err, errcap) != 0) return -1;
  cJSON *d = cJSON_GetObjectItemCaseSensitive(o, "scan_deferred_reason");
  if (deferred_reason && cJSON_IsString(d)) strlcpy_cf(deferred_reason, d->valuestring, cap);
  cJSON_Delete(o);
  return 0;
}
