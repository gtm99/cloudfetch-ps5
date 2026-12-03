#ifndef CF_STORAGE_H
#define CF_STORAGE_H

#include "common.h"

/* Prefix for console paths. "" on the PS5; on Linux $CF_ROOT_PREFIX lets tests fake /data and /mnt. */
const char *storage_prefix(void);
/* out = prefix + console path */
void storage_path(char *out, size_t cap, const char *console_path);
/* JSON array of destination folders for the UI. Caller frees. */
char *storage_destinations_json(void);
/* 1 if path is on the console's internal storage (/data, /user). */
int storage_is_internal(const char *path);
/* 1 if path is inside a folder ShadowMountPlus scans by default (or one of its custom roots). */
int storage_is_smp_scanned(const char *path);
int storage_smp_root(const char *path, char *out, size_t cap);

#endif
