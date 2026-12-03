#ifndef CF_RESOLVE_H
#define CF_RESOLVE_H

#include "common.h"

typedef struct resolved_entry {
  char url[CF_URL_MAX];
  char relpath[CF_PATH_MAX];
  int64_t size;
} resolved_entry_t;

typedef struct resolved {
  char service[32];          /* "http", "gdrive", "dropbox", "onedrive", "webdav", "nextcloud", "s3", "mega" */
  char url[CF_URL_MAX];      /* direct URL to fetch */
  char auth[512];            /* Authorization header value, if any */
  char name[CF_NAME_MAX];    /* best filename */
  char ctype[128];
  int64_t size;              /* -1 unknown */
  int accept_ranges;
  int mega;
  unsigned char key[16];
  unsigned char nonce[8];
  /* WebDAV folder */
  int is_folder;
  resolved_entry_t *entries;
  int nentries;
} resolved_t;

/* Turn a share link into something downloadable, and learn its name and size.
 * auth: optional Authorization header value supplied by the user. */
int resolve_link(const char *link, const char *auth, resolved_t *out, char *err, size_t errcap);
void resolved_free(resolved_t *r);
/* Which handler a link would use (no network). */
const char *resolve_service_name(const char *link);

#endif
