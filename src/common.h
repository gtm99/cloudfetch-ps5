/* CloudFetch - download your own backups from cloud storage to a jailbroken PS5.
 * Shared definitions. */
#ifndef CF_COMMON_H
#define CF_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define APP_NAME        "CloudFetch"
#define APP_ID          "cloudfetch"
#define APP_PROC_NAME   "cloudfetch.elf"
#ifndef APP_VERSION
#define APP_VERSION     "0.5.0"
#endif

#define CF_DEFAULT_PORT 9595

#define CF_PATH_MAX     1024
#define CF_URL_MAX      4096
#define CF_NAME_MAX     256

#ifdef __PROSPERO__
#define CF_IS_PS5 1
#else
#define CF_IS_PS5 0
#endif

/* Directory that holds config.json, queue.json and the log.
 * PS5: /data/cloudfetch. Linux: $CF_DATA_DIR or ./cfdata */
const char *cf_data_dir(void);

/* Set from the shutdown button or a signal. */
extern volatile int g_cf_shutdown;

#define CF_UNUSED(x) (void)(x)
#define CF_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#endif
