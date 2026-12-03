/* CloudFetch entry point. */
#include "api.h"
#include "config.h"
#include "download.h"
#include "httpd.h"
#include "log.h"
#include "platform.h"
#include "queue.h"
#include "serve.h"
#include "update.h"
#include "util.h"

#include <signal.h>
#include <unistd.h>

volatile int g_cf_shutdown;
static char g_data_dir[CF_PATH_MAX];

const char *cf_data_dir(void) { return g_data_dir; }

static void on_signal(int sig) {
  CF_UNUSED(sig);
  g_cf_shutdown = 1;
}

static void usage(const char *argv0) {
  printf("usage: %s [-p PORT] [-d DATA_DIR]\n", argv0);
  printf("  -p PORT      web UI port (default %d, or the port saved in config.json)\n", CF_DEFAULT_PORT);
  printf("  -d DATA_DIR  where config.json and queue.json live (Linux build only)\n");
}

int main(int argc, char **argv) {
  int port_override = 0;
  int c;
#if CF_IS_PS5
  snprintf(g_data_dir, sizeof g_data_dir, "/data/%s", APP_ID);
#else
  const char *env = getenv("CF_DATA_DIR");
  snprintf(g_data_dir, sizeof g_data_dir, "%s", env && *env ? env : "./cfdata");
#endif
  while ((c = getopt(argc, argv, "p:d:h")) != -1) {
    switch (c) {
    case 'p':
      port_override = atoi(optarg);
      break;
    case 'd':
      snprintf(g_data_dir, sizeof g_data_dir, "%s", optarg);
      break;
    default:
      usage(argv[0]);
      return 1;
    }
  }

  plat_init();
  mkdir_p(g_data_dir, 0777);
  char logp[CF_PATH_MAX];
  path_join(logp, sizeof logp, g_data_dir, APP_ID ".log");
  log_init(logp);
  LOGI("%s %s starting on %s (firmware %s)", APP_NAME, APP_VERSION, plat_name(), plat_firmware());

  if (plat_stop_other_instances() > 0) sleep_ms(500);

  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);

  config_load();
  if (port_override > 0) {
    const char *owner = NULL;
    if (config_port_reserved(port_override, &owner))
      LOGI("port %d belongs to %s; keeping %d", port_override, owner, g_cfg.port);
    else
      g_cfg.port = port_override;
  }
  if (!path_exists(g_data_dir) || access(g_data_dir, W_OK) != 0) LOGI("warning: %s is not writable", g_data_dir);
  config_save();

  if (dl_global_init() != 0) {
    plat_notify(APP_NAME ": network library failed to start");
    return 1;
  }
  queue_init();
  serve_set_port(g_cfg.port);
  if (httpd_start(g_cfg.port, api_handle) != 0) {
    plat_notify(APP_NAME ": port %d is busy. Change \"port\" in %s/config.json.", g_cfg.port, g_data_dir);
    queue_shutdown();
    dl_global_cleanup();
    return 1;
  }
  worker_start(g_cfg.max_parallel);
  update_start();

  char ip[64];
  plat_local_ip(ip, sizeof ip);
  plat_notify(APP_NAME " %s\nOpen http://%s:%d", APP_VERSION, ip, g_cfg.port);
  if (g_cfg.open_browser) {
    char url[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/", g_cfg.port);
    plat_open_browser(url);
  }

  while (!g_cf_shutdown) sleep_ms(200);

  LOGI("shutting down");
  worker_stop();
  queue_shutdown();
  httpd_stop();
  dl_global_cleanup();
  plat_notify(APP_NAME " stopped");
  return 0;
}
