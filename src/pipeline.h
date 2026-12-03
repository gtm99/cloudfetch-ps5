#ifndef CF_PIPELINE_H
#define CF_PIPELINE_H

#include "queue.h"

/* Run one job from where it stopped: resolve links, check space, download, then
 * extract / install / place the result. Called on a worker thread. */
void pipeline_run(job_t *j);

/* Classification helpers shared with the API. */
int is_pkg_name(const char *name);
int is_image_name(const char *name);
int is_elf_name(const char *name);
/* Send an ELF to the loader on 127.0.0.1:9021. */
int send_to_elfldr(const char *path, char *err, size_t errcap);

#endif
