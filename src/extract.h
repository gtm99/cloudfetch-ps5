#ifndef CF_EXTRACT_H
#define CF_EXTRACT_H

#include "common.h"

typedef enum { AK_NONE = 0, AK_ZIP, AK_7Z, AK_RAR, AK_TAR } archive_kind_t;

typedef struct archive_info {
  archive_kind_t kind;
  int is_volume;       /* part of a multi-volume set */
  int is_first;        /* the file that should trigger extraction */
  int spanned_zip;     /* .z01 ... .zip set */
  char base[CF_NAME_MAX]; /* name without archive/part extensions */
} archive_info_t;

/* Classify a file name (no I/O). */
void archive_classify(const char *name, archive_info_t *ai);

/* Collect every volume of the set that `first_path` starts, in read order.
 * Returns count, or -1 with err set (e.g. a missing part). *out is malloc'd. */
int archive_collect_volumes(const char *first_path, char ***out, char *err, size_t errcap);
void archive_free_volumes(char **v, int n);

typedef struct extract_opts {
  char **volumes;
  int nvol;
  int spanned_zip;
  const char *dest_dir;
  const char *password;
  int mode;             /* file mode for created files, e.g. 0777 */
  volatile int *cancel;
  void (*progress)(void *ctx, double pct, int64_t bytes_out);
  void *ctx;
} extract_opts_t;

/* Stream-extract. Never holds a whole file in memory. Returns 0 on success, 1 if cancelled, -1 on error. */
int extract_run(const extract_opts_t *o, char *err, size_t errcap, int64_t *bytes_out, int *files_out);

/* Sum of uncompressed sizes from a remote or local zip's central directory, -1 if unknown.
 * `read_at` reads len bytes at offset into buf (returns bytes read). */
typedef int64_t (*read_at_fn)(void *ctx, int64_t off, void *buf, size_t len);
int64_t zip_uncompressed_total(read_at_fn read_at, void *ctx, int64_t file_size);

#endif
