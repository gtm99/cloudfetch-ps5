#ifndef CF_LOG_H
#define CF_LOG_H

#include "common.h"

void log_init(const char *path);
void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Copy the most recent log lines (newest last) into buf as plain text. */
size_t log_tail(char *buf, size_t cap);

#define LOGI(...) log_msg(__VA_ARGS__)

#endif
