#ifndef CF_CONFIG_H
#define CF_CONFIG_H

#include "common.h"

typedef struct cf_config {
  int port;                 /* web UI port */
  char pin[32];             /* empty = no PIN */
  int max_parallel;         /* concurrent jobs */
  int connections;          /* parallel pieces per file (1 = off) */
  int max_retries;          /* per file, reset after progress */
  int speed_limit_kbps;     /* 0 = unlimited */
  int notify_done;          /* PS5 toast when a job finishes */
  int notify_errors;        /* PS5 toast when a job fails */
  int smp_rescan;           /* ask ShadowMountPlus to rescan after placing a game */
  int smp_port;             /* ShadowMountPlus API port (read from its config if present) */
  int chmod_internal;       /* chmod 777 results on internal storage */
  int open_browser;         /* open the PS5 browser on start */
  int extract_ratio_pct;    /* unknown extracted size = archive size * pct / 100 */
  int keep_partial_on_cancel;
  char default_dest[CF_PATH_MAX];
  char default_image_dest[CF_PATH_MAX];
  char user_agent[128];
  int auto_update;          /* check GitHub releases daily and update when idle */
} cf_config_t;

extern cf_config_t g_cfg;

void config_defaults(cf_config_t *c);
int config_load(void);
int config_save(void);
/* JSON (without the PIN) for the UI. Caller frees. */
char *config_to_json(int include_secret);
/* Apply fields present in a JSON object. Returns 0 on success. */
int config_update_from_json(const char *json, char *err, size_t errcap);
/* Ports that must never be used for the web UI. */
int config_port_reserved(int port, const char **owner);

#endif
