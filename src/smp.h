#ifndef CF_SMP_H
#define CF_SMP_H

#include "common.h"

/* Read-only client for ShadowMountPlus's local HTTP API (docs/api.md in drakmor/ShadowMountPlus).
 * The only call that asks SMP to do anything is smp_rescan(), which queues a library scan. */

typedef struct smp_status {
  int reachable;
  int port;
  char version[32];
  int has_rescan;      /* "rescan" in capabilities */
  int nscan_paths;
  char scan_paths[16][CF_PATH_MAX]; /* custom roots only (SMP never reports its built-in defaults) */
} smp_status_t;

int smp_port(void);
int smp_query(smp_status_t *st);
/* POST /api/v1/scan {}. *deferred_reason gets "game_active", "rest_mode", ... when the scan waits. */
int smp_rescan(char *deferred_reason, size_t cap, char *err, size_t errcap);

#endif
