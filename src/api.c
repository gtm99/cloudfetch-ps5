/* HTTP routes: static UI, JSON API, PIN sessions. */
#include "api.h"
#include "config.h"
#include "download.h"
#include "extract.h"
#include "httpd.h"
#include "log.h"
#include "pipeline.h"
#include "platform.h"
#include "update.h"
#include "queue.h"
#include "serve.h"
#include "smp.h"
#include "storage.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

#include <ctype.h>
#include <strings.h>

/* Generated from web/ by tools/bin2c.py */
extern const unsigned char asset_index_html[];
extern const size_t asset_index_html_len;
extern const unsigned char asset_app_js[];
extern const size_t asset_app_js_len;
extern const unsigned char asset_send_html[];
extern const size_t asset_send_html_len;
extern const unsigned char asset_style_css[];
extern const size_t asset_style_css_len;

/* ---------------------------------------------------------------- sessions */
#define MAX_SESSIONS 32
static char g_sessions[MAX_SESSIONS][33];
static int g_next_session;
static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;

static int cookie_value(const char *cookies, const char *name, char *out, size_t cap) {
  size_t nl = strlen(name);
  const char *p = cookies;
  while (p && *p) {
    while (*p == ' ' || *p == ';') p++;
    if (!strncmp(p, name, nl) && p[nl] == '=') {
      p += nl + 1;
      size_t n = strcspn(p, ";");
      if (n >= cap) n = cap - 1;
      memcpy(out, p, n);
      out[n] = 0;
      return 1;
    }
    p = strchr(p, ';');
  }
  return 0;
}

static int authorized(http_req_t *r) {
  if (!g_cfg.pin[0]) return 1;
  if (r->x_pin[0] && !strcmp(r->x_pin, g_cfg.pin)) return 1;
  char tok[64];
  if (!cookie_value(r->cookie, "cfsess", tok, sizeof tok) || strlen(tok) != 32) return 0;
  int ok = 0;
  pthread_mutex_lock(&g_sess_lock);
  for (int i = 0; i < MAX_SESSIONS; i++)
    if (g_sessions[i][0] && !strcmp(g_sessions[i], tok)) ok = 1;
  pthread_mutex_unlock(&g_sess_lock);
  return ok;
}

static void new_session(char *out) {
  random_hex(out, 16);
  pthread_mutex_lock(&g_sess_lock);
  strlcpy_cf(g_sessions[g_next_session], out, 33);
  g_next_session = (g_next_session + 1) % MAX_SESSIONS;
  pthread_mutex_unlock(&g_sess_lock);
}

static void clear_sessions(void) {
  pthread_mutex_lock(&g_sess_lock);
  memset(g_sessions, 0, sizeof g_sessions);
  pthread_mutex_unlock(&g_sess_lock);
}

/* ---------------------------------------------------------------- helpers */
static void send_cjson(http_req_t *r, cJSON *o) {
  char *s = cJSON_PrintUnformatted(o);
  http_send_json(r, 200, s ? s : "{}");
  free(s);
  cJSON_Delete(o);
}

static int jbool(cJSON *o, const char *k, int def) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
  if (cJSON_IsNumber(v)) return v->valueint != 0;
  return def;
}

static const char *jstr(cJSON *o, const char *k) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

typedef struct add_opts {
  char dest[CF_PATH_MAX];
  int extract, delete_archive, install, stream_install, smp_rescan, as_one;
  elf_action_t elf_action;
  char password[128];
  char auth[512];
} add_opts_t;

static void read_add_opts(cJSON *o, add_opts_t *a, const add_opts_t *def) {
  if (def)
    *a = *def;
  else {
    memset(a, 0, sizeof *a);
    a->extract = 1;
    a->smp_rescan = 1;
    a->install = 1;
    strlcpy_cf(a->dest, "auto", sizeof a->dest);
  }
  if (cJSON_GetObjectItemCaseSensitive(o, "dest") && jstr(o, "dest")[0]) strlcpy_cf(a->dest, jstr(o, "dest"), sizeof a->dest);
  a->extract = jbool(o, "extract", a->extract);
  a->delete_archive = jbool(o, "delete_archive", a->delete_archive);
  a->install = jbool(o, "install", a->install);
  a->stream_install = jbool(o, "stream_install", a->stream_install);
  a->smp_rescan = jbool(o, "smp_rescan", a->smp_rescan);
  a->as_one = jbool(o, "as_one_archive", a->as_one);
  cJSON *ea = cJSON_GetObjectItemCaseSensitive(o, "elf_action");
  if (cJSON_IsNumber(ea) && ea->valueint >= 0 && ea->valueint <= 2) a->elf_action = (elf_action_t)ea->valueint;
  if (cJSON_IsString(ea)) {
    if (!strcmp(ea->valuestring, "payloads")) a->elf_action = ELF_PAYLOADS;
    else if (!strcmp(ea->valuestring, "send")) a->elf_action = ELF_SEND;
    else a->elf_action = ELF_KEEP;
  }
  if (cJSON_GetObjectItemCaseSensitive(o, "password")) strlcpy_cf(a->password, jstr(o, "password"), sizeof a->password);
  if (cJSON_GetObjectItemCaseSensitive(o, "auth")) strlcpy_cf(a->auth, jstr(o, "auth"), sizeof a->auth);
}

static int dest_ok(const char *dest, char *err, size_t cap) {
  if (!strcmp(dest, "auto")) return 1;
  if (dest[0] != '/') {
    snprintf(err, cap, "The destination must be an absolute path");
    return 0;
  }
  if (strstr(dest, "/../") || str_endswith_ci(dest, "/..")) {
    snprintf(err, cap, "The destination may not contain ..");
    return 0;
  }
#if CF_IS_PS5
  if (!str_startswith(dest, "/data/") && !str_startswith(dest, "/mnt/") && !str_startswith(dest, "/user/")) {
    snprintf(err, cap, "Pick a folder under /data, /mnt or /user");
    return 0;
  }
#endif
  return 1;
}

static int valid_link(const char *s) {
  return str_startswith(s, "http://") || str_startswith(s, "https://") || str_startswith(s, "webdav://") ||
         str_startswith(s, "webdavs://") || str_startswith(s, "dav://") || str_startswith(s, "davs://");
}

static job_t *new_job(const add_opts_t *a, int nfiles) {
  job_t *j = calloc(1, sizeof *j);
  if (!j) return NULL;
  j->files = calloc((size_t)nfiles, sizeof *j->files);
  if (!j->files) {
    free(j);
    return NULL;
  }
  j->nfiles = nfiles;
  strlcpy_cf(j->dest, a->dest, sizeof j->dest);
  j->extract = a->extract;
  j->delete_archive = a->delete_archive;
  j->install = a->install;
  j->stream_install = a->stream_install;
  j->smp_rescan = a->smp_rescan;
  j->elf_action = a->elf_action;
  strlcpy_cf(j->password, a->password, sizeof j->password);
  for (int i = 0; i < nfiles; i++) {
    j->files[i].size = -1;
    strlcpy_cf(j->files[i].auth, a->auth, sizeof j->files[i].auth);
  }
  return j;
}

static void name_from_url(const char *url, char *out, size_t cap) {
  url_filename(url, out, cap);
  if (!out[0] || !strcmp(out, "download.bin")) {
    char host[128];
    url_host(url, host, sizeof host);
    snprintf(out, cap, "%s link", host);
  }
}

/* Add jobs for a list of links. Split-archive parts whose file names show it are grouped. */
static int add_links(char **links, int n, const add_opts_t *a, cJSON *ids, char *err, size_t cap) {
  int added = 0;
  if (a->as_one && n > 1) {
    job_t *j = new_job(a, n);
    if (!j) return -1;
    j->mode = JM_ARCHIVE_SET;
    for (int i = 0; i < n; i++) strlcpy_cf(j->files[i].url, links[i], sizeof j->files[i].url);
    name_from_url(links[0], j->name, sizeof j->name);
    int id = queue_add(j);
    if (id > 0) {
      cJSON_AddItemToArray(ids, cJSON_CreateNumber(id));
      added++;
    }
    return added;
  }
  int *used = calloc((size_t)n, sizeof(int));
  for (int i = 0; i < n; i++) {
    if (used[i]) continue;
    char name[CF_NAME_MAX];
    url_filename(links[i], name, sizeof name);
    archive_info_t ai;
    archive_classify(name, &ai);
    int group[CF_MAX_FILES], ng = 0;
    group[ng++] = i;
    if (ai.is_volume) {
      for (int k = i + 1; k < n && ng < CF_MAX_FILES; k++) {
        if (used[k]) continue;
        char n2[CF_NAME_MAX];
        url_filename(links[k], n2, sizeof n2);
        archive_info_t a2;
        archive_classify(n2, &a2);
        if (a2.kind == ai.kind && !strcmp(a2.base, ai.base) && (a2.is_volume || a2.kind == AK_ZIP || a2.kind == AK_RAR))
          group[ng++] = k;
      }
    }
    job_t *j = new_job(a, ng);
    if (!j) break;
    j->mode = ng > 1 ? JM_ARCHIVE_SET : JM_FILES;
    for (int g = 0; g < ng; g++) {
      used[group[g]] = 1;
      strlcpy_cf(j->files[g].url, links[group[g]], sizeof j->files[g].url);
    }
    name_from_url(links[i], j->name, sizeof j->name);
    int id = queue_add(j);
    if (id > 0) {
      cJSON_AddItemToArray(ids, cJSON_CreateNumber(id));
      added++;
    }
  }
  free(used);
  if (!added) snprintf(err, cap, "No jobs added");
  return added;
}

static int split_links(char *text, char ***out) {
  int n = 0, cap = 16;
  char **v = malloc(sizeof(char *) * (size_t)cap);
  char *save = NULL;
  for (char *tok = strtok_r(text, " \t\r\n,", &save); tok; tok = strtok_r(NULL, " \t\r\n,", &save)) {
    if (tok[0] == '#') {
      /* comment: skip rest of the line is not possible with strtok on spaces; ignore token */
      continue;
    }
    if (!valid_link(tok)) continue;
    if (n == cap) {
      cap *= 2;
      v = realloc(v, sizeof(char *) * (size_t)cap);
    }
    v[n++] = tok;
  }
  *out = v;
  return n;
}

/* Strip "# ..." comments line by line before splitting. */
static void strip_comments(char *text) {
  char *p = text;
  while (*p) {
    char *eol = strchr(p, '\n');
    char *t = p;
    while (*t == ' ' || *t == '\t') t++;
    if (*t == '#') {
      char *end = eol ? eol : p + strlen(p);
      memset(p, ' ', (size_t)(end - p));
    }
    if (!eol) break;
    p = eol + 1;
  }
}

/* ---------------------------------------------------------------- list import */
static int add_list_item(cJSON *it, const add_opts_t *def, cJSON *ids, char *err, size_t cap) {
  if (cJSON_IsString(it)) {
    char *l[1] = {it->valuestring};
    if (!valid_link(it->valuestring)) return 0;
    return add_links(l, 1, def, ids, err, cap);
  }
  if (!cJSON_IsObject(it)) return 0;
  add_opts_t a;
  read_add_opts(it, &a, def);
  char e2[256];
  if (!dest_ok(a.dest, e2, sizeof e2)) {
    snprintf(err, cap, "%s", e2);
    return 0;
  }
  cJSON *parts = cJSON_GetObjectItemCaseSensitive(it, "parts");
  cJSON *files = cJSON_GetObjectItemCaseSensitive(it, "files");
  const char *name = jstr(it, "name");
  if (cJSON_IsArray(files)) {
    /* A folder given as a file list: {"folder":"PPSA12345","files":[{"url":..,"path":"sce_sys/param.json"}]} */
    int n = cJSON_GetArraySize(files);
    if (n <= 0 || n > CF_MAX_FILES) return 0;
    job_t *j = new_job(&a, n);
    if (!j) return 0;
    const char *folder = jstr(it, "folder");
    int k = 0;
    cJSON *f;
    cJSON_ArrayForEach(f, files) {
      const char *u = jstr(f, "url"), *p = jstr(f, "path");
      if (!valid_link(u) || !relpath_is_safe(p)) continue;
      strlcpy_cf(j->files[k].url, u, sizeof j->files[k].url);
      if (folder[0])
        snprintf(j->files[k].relpath, sizeof j->files[k].relpath, "%s/%s", folder, p);
      else
        strlcpy_cf(j->files[k].relpath, p, sizeof j->files[k].relpath);
      cJSON *sz = cJSON_GetObjectItemCaseSensitive(f, "size");
      j->files[k].size = cJSON_IsNumber(sz) ? (int64_t)sz->valuedouble : -1;
      k++;
    }
    j->nfiles = k;
    if (!k) {
      free(j->files);
      free(j);
      return 0;
    }
    strlcpy_cf(j->name, name[0] ? name : folder[0] ? folder : "folder", sizeof j->name);
    if (folder[0] && strcmp(j->dest, "auto") != 0) path_join(j->result_path, sizeof j->result_path, j->dest, folder);
    if (!strcmp(j->dest, "auto")) strlcpy_cf(j->dest, g_cfg.default_dest, sizeof j->dest);
    if (folder[0]) path_join(j->result_path, sizeof j->result_path, j->dest, folder);
    int id = queue_add(j);
    if (id > 0) cJSON_AddItemToArray(ids, cJSON_CreateNumber(id));
    return id > 0;
  }
  char *links[CF_MAX_FILES];
  int n = 0;
  if (cJSON_IsArray(parts)) {
    cJSON *p;
    cJSON_ArrayForEach(p, parts) {
      if (cJSON_IsString(p) && valid_link(p->valuestring) && n < CF_MAX_FILES) links[n++] = p->valuestring;
    }
    a.as_one = n > 1;
  } else if (valid_link(jstr(it, "url"))) {
    links[n++] = (char *)jstr(it, "url");
  }
  if (!n) return 0;
  int before = cJSON_GetArraySize(ids);
  int added = add_links(links, n, &a, ids, err, cap);
  if (added > 0 && name[0]) {
    /* Apply the list's display name to the new job(s). */
    queue_lock();
    for (int i = before; i < cJSON_GetArraySize(ids); i++) {
      job_t *j = queue_find(cJSON_GetArrayItem(ids, i)->valueint);
      if (j) strlcpy_cf(j->name, name, sizeof j->name);
    }
    queue_unlock();
  }
  return added;
}

static void handle_list(http_req_t *r, cJSON *body) {
  const char *url = jstr(body, "url");
  if (!valid_link(url)) {
    http_send_error(r, 400, "Enter the http(s) address of a .txt or .json list");
    return;
  }
  add_opts_t def;
  read_add_opts(body, &def, NULL);
  char err[512] = "";
  if (!dest_ok(def.dest, err, sizeof err)) {
    http_send_error(r, 400, "%s", err);
    return;
  }
  http_resp_t resp;
  if (http_fetch("GET", url, NULL, NULL, 0, 4 * 1024 * 1024, 1, &resp, err, sizeof err) != 0) {
    http_send_error(r, 502, "Could not load the list: %s", err);
    return;
  }
  if (resp.code >= 400) {
    http_send_error(r, 502, "Could not load the list: HTTP %ld", resp.code);
    http_resp_free(&resp);
    return;
  }
  cJSON *ids = cJSON_CreateArray();
  int added = 0;
  char *t = resp.body;
  while (*t && isspace((unsigned char)*t)) t++;
  if (*t == '[' || *t == '{') {
    cJSON *doc = cJSON_Parse(t);
    if (!doc) {
      http_resp_free(&resp);
      cJSON_Delete(ids);
      http_send_error(r, 400, "The list looks like JSON but does not parse");
      return;
    }
    cJSON *items = cJSON_IsArray(doc) ? doc : cJSON_GetObjectItemCaseSensitive(doc, "items");
    if (!items && cJSON_IsObject(doc)) items = doc; /* a single item */
    if (cJSON_IsArray(items)) {
      cJSON *it;
      cJSON_ArrayForEach(it, items) added += add_list_item(it, &def, ids, err, sizeof err);
    } else {
      added += add_list_item(items, &def, ids, err, sizeof err);
    }
    cJSON_Delete(doc);
  } else {
    strip_comments(resp.body);
    char **links = NULL;
    int n = split_links(resp.body, &links);
    if (n > 0) added = add_links(links, n, &def, ids, err, sizeof err);
    free(links);
  }
  http_resp_free(&resp);
  if (!added) {
    cJSON_Delete(ids);
    http_send_error(r, 400, "No usable links in the list%s%s", err[0] ? ": " : "", err);
    return;
  }
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "ids", ids);
  send_cjson(r, o);
}

static void handle_add(http_req_t *r, cJSON *body) {
  add_opts_t a;
  read_add_opts(body, &a, NULL);
  char err[512] = "";
  if (!dest_ok(a.dest, err, sizeof err)) {
    http_send_error(r, 400, "%s", err);
    return;
  }
  cJSON *lv = cJSON_GetObjectItemCaseSensitive(body, "links");
  /* Phone shortcuts send whatever was shared: {"url": ...} or {"text": "Look at this https://..."} */
  if (!lv) lv = cJSON_GetObjectItemCaseSensitive(body, "url");
  if (!lv) lv = cJSON_GetObjectItemCaseSensitive(body, "text");
  char *text = NULL;
  if (cJSON_IsString(lv)) {
    text = strdup(lv->valuestring);
  } else if (cJSON_IsArray(lv)) {
    size_t tot = 1;
    cJSON *x;
    cJSON_ArrayForEach(x, lv) if (cJSON_IsString(x)) tot += strlen(x->valuestring) + 1;
    text = calloc(1, tot);
    cJSON_ArrayForEach(x, lv) if (cJSON_IsString(x)) {
      strcat(text, x->valuestring);
      strcat(text, "\n");
    }
  }
  if (!text) {
    http_send_error(r, 400, "Paste at least one link");
    return;
  }
  strip_comments(text);
  char **links = NULL;
  int n = split_links(text, &links);
  if (n <= 0) {
    free(links);
    free(text);
    http_send_error(r, 400, "No valid links found (they must start with http://, https://, webdav:// or davs://)");
    return;
  }
  if (n > CF_MAX_FILES) n = CF_MAX_FILES;
  if (a.stream_install && (n > 1 || a.as_one)) {
    a.stream_install = 0;
  }
  cJSON *ids = cJSON_CreateArray();
  int added = add_links(links, n, &a, ids, err, sizeof err);
  free(links);
  free(text);
  if (added <= 0) {
    cJSON_Delete(ids);
    http_send_error(r, 500, "%s", err[0] ? err : "Could not add");
    return;
  }
  if (!r->is_loopback && g_cfg.notify_done) plat_notify(APP_NAME ": %d download%s added from your phone or PC", added, added > 1 ? "s" : "");
  cJSON *o = cJSON_CreateObject();
  cJSON_AddBoolToObject(o, "ok", 1);
  cJSON_AddItemToObject(o, "ids", ids);
  send_cjson(r, o);
}

static void handle_status(http_req_t *r) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "app", APP_NAME);
  cJSON_AddStringToObject(o, "version", APP_VERSION);
  cJSON_AddStringToObject(o, "platform", plat_name());
  cJSON_AddStringToObject(o, "firmware", plat_firmware());
  cJSON_AddNumberToObject(o, "port", g_cfg.port);
  char ip[64];
  plat_local_ip(ip, sizeof ip);
  cJSON_AddStringToObject(o, "ip", ip);
  char detail[256];
  int ks = plat_kstuff_state(detail, sizeof detail);
  cJSON *k = cJSON_AddObjectToObject(o, "kstuff");
  cJSON_AddStringToObject(k, "state", ks == KSTUFF_ACTIVE ? "active" : ks == KSTUFF_INACTIVE ? "inactive" : "unknown");
  cJSON_AddStringToObject(k, "detail", detail);
  smp_status_t st;
  smp_query(&st);
  cJSON *s = cJSON_AddObjectToObject(o, "smp");
  cJSON_AddBoolToObject(s, "reachable", st.reachable);
  cJSON_AddStringToObject(s, "version", st.version);
  cJSON_AddNumberToObject(s, "port", st.port);
  cJSON_AddBoolToObject(s, "has_rescan", st.has_rescan);
  cJSON_AddNumberToObject(o, "active", queue_active_count());
  cJSON_AddBoolToObject(o, "pin_set", g_cfg.pin[0] != 0);
  send_cjson(r, o);
}

static void serve_asset(http_req_t *r, const unsigned char *data, size_t len, const char *ctype) {
  http_send(r, 200, ctype, data, len, NULL);
}

void api_handle(http_req_t *r) {
  if (serve_handle(r)) return;

  if (!strcmp(r->method, "OPTIONS")) {
    http_send(r, 204, "text/plain", NULL, 0, NULL);
    return;
  }
  /* Static UI */
  if (!strcmp(r->method, "GET") || r->head_only) {
    if (!strcmp(r->path, "/") || !strcmp(r->path, "/index.html")) {
      serve_asset(r, asset_index_html, asset_index_html_len, "text/html; charset=utf-8");
      return;
    }
    if (!strcmp(r->path, "/send") || !strcmp(r->path, "/send.html")) {
      serve_asset(r, asset_send_html, asset_send_html_len, "text/html; charset=utf-8");
      return;
    }
    if (!strcmp(r->path, "/app.js")) {
      serve_asset(r, asset_app_js, asset_app_js_len, "application/javascript; charset=utf-8");
      return;
    }
    if (!strcmp(r->path, "/style.css")) {
      serve_asset(r, asset_style_css, asset_style_css_len, "text/css; charset=utf-8");
      return;
    }
    if (!strcmp(r->path, "/favicon.ico")) {
      http_send(r, 204, "image/x-icon", NULL, 0, NULL);
      return;
    }
  }
  if (!str_startswith(r->path, "/api/")) {
    http_send_error(r, 404, "Not found");
    return;
  }

  cJSON *body = NULL;
  if (r->body_len) {
    body = cJSON_Parse(r->body);
    if (!body) {
      http_send_error(r, 400, "Body must be JSON");
      return;
    }
  } else {
    body = cJSON_CreateObject();
  }

  if (!strcmp(r->path, "/api/login")) {
    if (!g_cfg.pin[0] || !strcmp(jstr(body, "pin"), g_cfg.pin)) {
      char tok[40], hdr[128];
      new_session(tok);
      snprintf(hdr, sizeof hdr, "Set-Cookie: cfsess=%s; Path=/; HttpOnly; SameSite=Strict\r\n", tok);
      http_send(r, 200, "application/json", "{\"ok\":true}", 11, hdr);
    } else {
      sleep_ms(800); /* slow down guessing */
      http_send_error(r, 401, "Wrong PIN");
    }
    cJSON_Delete(body);
    return;
  }
  if (!strcmp(r->path, "/api/open-browser")) {
    /* For the home-screen app: only from the console itself, and it only opens our own page. */
    if (!r->is_loopback || strcmp(r->method, "POST") != 0) {
      http_send_error(r, 403, "Only the console itself can ask for this");
    } else {
      char url[64];
      snprintf(url, sizeof url, "http://127.0.0.1:%d/", g_cfg.port);
      int rc = plat_open_browser(url);
      LOGI("browser requested by the home-screen app: %d", rc);
      if (rc == 0) http_send_ok(r);
      else http_send_error(r, 500, "The browser did not start (0x%08x)", (unsigned)rc);
    }
    cJSON_Delete(body);
    return;
  }
  if (!strcmp(r->path, "/api/ping")) {
    char out[256], ip[64];
    plat_local_ip(ip, sizeof ip);
    snprintf(out, sizeof out,
             "{\"ok\":true,\"app\":\"cloudfetch\",\"version\":\"%s\",\"ip\":\"%s\",\"port\":%d,"
             "\"pin_required\":%s,\"authed\":%s}",
             APP_VERSION, ip, g_cfg.port, g_cfg.pin[0] ? "true" : "false", authorized(r) ? "true" : "false");
    http_send_json(r, 200, out);
    cJSON_Delete(body);
    return;
  }
  if (!authorized(r)) {
    http_send_error(r, 401, "PIN required");
    cJSON_Delete(body);
    return;
  }

  int is_post = !strcmp(r->method, "POST");
  if (!strcmp(r->path, "/api/status")) {
    handle_status(r);
  } else if (!strcmp(r->path, "/api/jobs") && !is_post) {
    char *s = queue_to_json();
    http_send_json(r, 200, s ? s : "[]");
    free(s);
  } else if (!strcmp(r->path, "/api/jobs") && is_post) {
    handle_add(r, body);
  } else if (!strcmp(r->path, "/api/list") && is_post) {
    handle_list(r, body);
  } else if (!strcmp(r->path, "/api/jobs/clear") && is_post) {
    int n = queue_clear_finished();
    char out[64];
    snprintf(out, sizeof out, "{\"ok\":true,\"removed\":%d}", n);
    http_send_json(r, 200, out);
  } else if (str_startswith(r->path, "/api/jobs/") && is_post) {
    int id = atoi(r->path + 10);
    const char *slash = strchr(r->path + 10, '/');
    char err[256];
    if (id <= 0 || !slash) {
      http_send_error(r, 404, "Unknown job route");
    } else if (queue_action(id, slash + 1, err, sizeof err) == 0) {
      http_send_ok(r);
    } else {
      http_send_error(r, 409, "%s", err);
    }
  } else if (!strcmp(r->path, "/api/destinations")) {
    char *s = storage_destinations_json();
    http_send_json(r, 200, s ? s : "[]");
    free(s);
  } else if (!strcmp(r->path, "/api/settings") && !is_post) {
    char *s = config_to_json(0);
    http_send_json(r, 200, s ? s : "{}");
    free(s);
  } else if (!strcmp(r->path, "/api/settings") && is_post) {
    char err[256];
    int old_port = g_cfg.port;
    char old_pin[32];
    strlcpy_cf(old_pin, g_cfg.pin, sizeof old_pin);
    if (config_update_from_json(r->body ? r->body : "{}", err, sizeof err) != 0) {
      http_send_error(r, 400, "%s", err);
    } else {
      if (strcmp(old_pin, g_cfg.pin) != 0) clear_sessions();
      char out[128];
      snprintf(out, sizeof out, "{\"ok\":true,\"restart_needed\":%s}", old_port != g_cfg.port ? "true" : "false");
      http_send_json(r, 200, out);
      worker_kick();
    }
  } else if (!strcmp(r->path, "/api/log")) {
    size_t cap = 96 * 1024;
    char *buf = malloc(cap);
    size_t n = buf ? log_tail(buf, cap) : 0;
    http_send(r, 200, "text/plain; charset=utf-8", buf, n, NULL);
    free(buf);
  } else if (!strcmp(r->path, "/api/smp/rescan") && is_post) {
    char reason[64], err[256];
    if (smp_rescan(reason, sizeof reason, err, sizeof err) == 0) {
      char out[160];
      snprintf(out, sizeof out, "{\"ok\":true,\"deferred\":\"%s\"}", reason);
      http_send_json(r, 200, out);
    } else {
      http_send_error(r, 502, "%s", err);
    }
  } else if (!strcmp(r->path, "/api/update") && !is_post) {
    char *s = update_status_json();
    http_send_json(r, 200, s ? s : "{}");
    free(s);
  } else if (!strcmp(r->path, "/api/update/check") && is_post) {
    if (update_request_check() == 0) http_send_ok(r);
    else http_send_error(r, 409, "An update check or update is already running");
  } else if (!strcmp(r->path, "/api/update/apply") && is_post) {
    if (update_request_apply() == 0) http_send_ok(r);
    else http_send_error(r, 409, "An update check or update is already running");
  } else if (!strcmp(r->path, "/api/shutdown") && is_post) {
    http_send_ok(r);
    LOGI("shutdown requested from the web UI");
    g_cf_shutdown = 1;
  } else {
    http_send_error(r, 404, "Unknown API route");
  }
  cJSON_Delete(body);
}
