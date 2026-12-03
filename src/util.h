#ifndef CF_UTIL_H
#define CF_UTIL_H

#include "common.h"
#include <sys/types.h>

int64_t now_ms(void);
void sleep_ms(int ms);

int mkdir_p(const char *path, int mode);
int path_exists(const char *path);
int is_dir(const char *path);
int is_regular(const char *path);
int64_t file_size(const char *path);
void path_join(char *out, size_t cap, const char *a, const char *b);
const char *path_basename(const char *p);
void path_dirname(const char *p, char *out, size_t cap);
/* Remove anything that could escape a folder or upset a filesystem. */
void sanitize_filename(char *name);
/* Reject relative paths with "..", absolute paths, or empty components. */
int relpath_is_safe(const char *rel);

int str_endswith_ci(const char *s, const char *suffix);
int str_startswith(const char *s, const char *prefix);
char *str_trim(char *s);
void str_lower(char *s);
size_t strlcpy_cf(char *dst, const char *src, size_t cap);

/* Free / total bytes of the filesystem that holds path (or its nearest existing parent). */
int fs_space(const char *path, int64_t *free_bytes, int64_t *total_bytes);
/* Identifies the filesystem holding path, for "same filesystem" checks. */
int fs_id(const char *path, uint64_t *id);
/* 1 if path is the root of a mounted filesystem. */
int is_mountpoint(const char *path);
int is_writable_dir(const char *path);
int chmod_recursive(const char *path, int mode);
int rm_rf(const char *path);
int copy_file(const char *src, const char *dst);
/* rename(), falling back to copy+unlink across filesystems. */
int move_file(const char *src, const char *dst);

void human_size(int64_t bytes, char *out, size_t cap);

/* URL helpers */
int url_decode(const char *in, char *out, size_t cap);
int url_encode(const char *in, char *out, size_t cap);
/* Pull the last path component of a URL (decoded, query stripped). */
void url_filename(const char *url, char *out, size_t cap);
/* Find a query parameter value (raw, not decoded). Returns 1 if found. */
int url_query_get(const char *url, const char *key, char *out, size_t cap);
/* Replace or add a query parameter. */
void url_query_set(const char *url, const char *key, const char *val, char *out, size_t cap);
void url_host(const char *url, char *out, size_t cap);

int b64_encode(const unsigned char *in, size_t n, char *out, size_t cap, int urlsafe);
int b64_decode(const char *in, unsigned char *out, size_t cap); /* accepts both alphabets, no padding needed */

void random_hex(char *out, size_t nbytes);

/* Read a whole small file into a malloc'd, NUL-terminated buffer. */
char *read_text_file(const char *path, size_t max, size_t *len_out);
/* Write atomically: write tmp, fsync, rename. */
int write_file_atomic(const char *path, const char *data, size_t len);

#endif
