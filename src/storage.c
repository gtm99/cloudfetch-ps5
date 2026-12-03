#include "storage.h"
#include "config.h"
#include "smp.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

const char *storage_prefix(void) {
#if CF_IS_PS5
  return "";
#else
  const char *p = getenv("CF_ROOT_PREFIX");
  return p ? p : "";
#endif
}

void storage_path(char *out, size_t cap, const char *console_path) {
  snprintf(out, cap, "%s%s", storage_prefix(), console_path);
}

static const char *strip_prefix(const char *path) {
  const char *pre = storage_prefix();
  size_t n = strlen(pre);
  return (n && !strncmp(path, pre, n)) ? path + n : path;
}

int storage_is_internal(const char *path) {
  const char *p = strip_prefix(path);
  return str_startswith(p, "/data/") || !strcmp(p, "/data") || str_startswith(p, "/user/");
}

static int under(const char *path, const char *root) {
  size_t n = strlen(root);
  return !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

int storage_is_smp_scanned(const char *path) {
  const char *p = strip_prefix(path);
  if (under(p, "/data/homebrew") || under(p, "/data/etaHEN/games")) return 1;
  for (int i = 0; i < 8; i++) {
    char r[32];
    snprintf(r, sizeof r, "/mnt/usb%d", i);
    if (under(p, r)) return 1;
  }
  if (under(p, "/mnt/ext0") || under(p, "/mnt/ext1")) return 1;
  return 0;
}

/* The ShadowMountPlus scan folder that `path` sits in (deepest match), with the storage prefix.
 * SMP's default scan_depth=1 only looks at <scan folder>/<game>/, so things must sit right below it. */
int storage_smp_root(const char *path, char *out, size_t cap) {
  const char *p = strip_prefix(path);
  char best[CF_PATH_MAX] = "";
  const char *subs[] = {"", "/homebrew", "/etaHEN/games"};
  char r[64];
  if (under(p, "/data/homebrew")) strlcpy_cf(best, "/data/homebrew", sizeof best);
  if (under(p, "/data/etaHEN/games")) strlcpy_cf(best, "/data/etaHEN/games", sizeof best);
  for (int i = 0; i < 10; i++) {
    for (size_t k = 0; k < 3; k++) {
      if (i < 8) snprintf(r, sizeof r, "/mnt/usb%d%s", i, subs[k]);
      else snprintf(r, sizeof r, "/mnt/ext%d%s", i - 8, subs[k]);
      if (under(p, r) && strlen(r) > strlen(best)) strlcpy_cf(best, r, sizeof best);
    }
  }
  if (!best[0]) return -1;
  storage_path(out, cap, best);
  return 0;
}

static int root_connected(const char *console_root) {
  char p[CF_PATH_MAX];
  storage_path(p, sizeof p, console_root);
  if (!is_dir(p)) return 0;
  if (storage_prefix()[0]) return 1; /* fake tree on Linux */
  if (!strcmp(console_root, "/data")) return 1;
  return is_mountpoint(p);
}

static void add_dest(cJSON *arr, const char *path, const char *label, const char *kind, int smp, int images_ok) {
  cJSON *o = cJSON_CreateObject();
  int64_t fr = -1, tot = -1;
  fs_space(path, &fr, &tot);
  cJSON_AddStringToObject(o, "path", path);
  cJSON_AddStringToObject(o, "label", label);
  cJSON_AddStringToObject(o, "kind", kind);
  cJSON_AddBoolToObject(o, "exists", is_dir(path));
  cJSON_AddBoolToObject(o, "smp", smp);
  cJSON_AddBoolToObject(o, "images_ok", images_ok);
  cJSON_AddNumberToObject(o, "free", (double)fr);
  cJSON_AddNumberToObject(o, "total", (double)tot);
  cJSON_AddItemToArray(arr, o);
}

char *storage_destinations_json(void) {
  cJSON *arr = cJSON_CreateArray();
  char p[CF_PATH_MAX], label[160];

  /* External first: images belong there. */
  for (int i = 0; i < 8; i++) {
    char root[32];
    snprintf(root, sizeof root, "/mnt/usb%d", i);
    if (!root_connected(root)) continue;
    storage_path(p, sizeof p, root);
    snprintf(label, sizeof label, "USB %d (/mnt/usb%d)", i, i);
    add_dest(arr, p, label, "usb", 1, 1);
    snprintf(label, sizeof label, "USB %d homebrew", i);
    storage_path(p, sizeof p, root);
    strcat(p, "/homebrew");
    add_dest(arr, p, label, "usb", 1, 1);
    snprintf(label, sizeof label, "USB %d etaHEN/games", i);
    storage_path(p, sizeof p, root);
    strcat(p, "/etaHEN/games");
    add_dest(arr, p, label, "usb", 1, 1);
  }
  for (int i = 0; i < 2; i++) {
    char root[32];
    snprintf(root, sizeof root, "/mnt/ext%d", i);
    if (!root_connected(root)) continue;
    storage_path(p, sizeof p, root);
    snprintf(label, sizeof label, "Extended storage %d (/mnt/ext%d)", i, i);
    add_dest(arr, p, label, "ext", 1, 1);
    snprintf(label, sizeof label, "Extended %d homebrew", i);
    storage_path(p, sizeof p, root);
    strcat(p, "/homebrew");
    add_dest(arr, p, label, "ext", 1, 1);
    snprintf(label, sizeof label, "Extended %d etaHEN/games", i);
    storage_path(p, sizeof p, root);
    strcat(p, "/etaHEN/games");
    add_dest(arr, p, label, "ext", 1, 1);
  }
  if (root_connected("/data")) {
    storage_path(p, sizeof p, "/data/homebrew");
    add_dest(arr, p, "Internal /data/homebrew", "internal", 1, 0);
    storage_path(p, sizeof p, "/data/etaHEN/games");
    add_dest(arr, p, "Internal /data/etaHEN/games", "internal", 1, 0);
    storage_path(p, sizeof p, "/data/OnionHEN/payloads");
    add_dest(arr, p, "OnionHEN payloads (.elf)", "payloads", 0, 0);
    storage_path(p, sizeof p, "/data/" APP_ID "/downloads");
    add_dest(arr, p, "Internal downloads folder", "internal", 0, 0);
  }
#if !CF_IS_PS5
  if (!storage_prefix()[0]) {
    path_join(p, sizeof p, cf_data_dir(), "downloads");
    add_dest(arr, p, "Local downloads (Linux test build)", "internal", 0, 1);
  }
#endif
  /* Custom roots configured in ShadowMountPlus (read-only query). */
  smp_status_t st;
  if (smp_query(&st) == 0) {
    for (int i = 0; i < st.nscan_paths; i++) {
      snprintf(label, sizeof label, "ShadowMountPlus scan root %s", st.scan_paths[i]);
      add_dest(arr, st.scan_paths[i], label, storage_is_internal(st.scan_paths[i]) ? "internal" : "usb", 1,
               !storage_is_internal(st.scan_paths[i]));
    }
  }
  char *s = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  return s;
}
