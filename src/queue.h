#ifndef CF_QUEUE_H
#define CF_QUEUE_H

#include "common.h"

#define CF_MAX_FILES 512

typedef enum {
  JS_QUEUED = 0,
  JS_RESOLVING,
  JS_DOWNLOADING,
  JS_PAUSED,
  JS_EXTRACTING,
  JS_INSTALLING,
  JS_DONE,
  JS_FAILED,
  JS_CANCELLED,
} job_state_t;

typedef enum {
  JM_FILES = 0,   /* one or more independent files (or a folder listing) */
  JM_ARCHIVE_SET, /* the files are parts of one split archive */
} job_mode_t;

typedef enum {
  ELF_KEEP = 0, /* just save it where the user chose */
  ELF_PAYLOADS, /* move to /data/OnionHEN/payloads */
  ELF_SEND,     /* send to 127.0.0.1:9021 */
} elf_action_t;

typedef struct job_file {
  char url[CF_URL_MAX];        /* what the user gave (or what a folder listing produced) */
  char relpath[CF_PATH_MAX];   /* path below the job's destination; empty until known */
  char auth[512];              /* optional "Authorization: ..." header value */
  int64_t size;                /* -1 unknown */
  int64_t done;                /* bytes on disk */
  int complete;
} job_file_t;

typedef struct job {
  int id;
  char name[CF_NAME_MAX];
  char dest[CF_PATH_MAX];
  job_mode_t mode;
  job_file_t *files;
  int nfiles;
  int cur;

  /* options */
  int extract;
  int delete_archive;
  int install;        /* .pkg -> system installer; images/folders -> already in a scan folder */
  int stream_install; /* .pkg: hand the URL to the installer without saving the file */
  int smp_rescan;
  char password[128];
  elf_action_t elf_action;

  /* state */
  job_state_t state;
  char error[512];
  char note[512];     /* non-fatal warnings shown in the UI */
  int64_t bytes_done, bytes_total;
  double speed;       /* bytes/s, smoothed */
  int64_t eta_s;
  int retries;
  double extract_pct;
  char result_path[CF_PATH_MAX];
  int64_t created;    /* unix time */
  int64_t finished;

  volatile int pause_req;
  volatile int cancel_req;
  volatile int remove_req;
  int worker_active;
  int delete_files_on_remove;
} job_t;

int queue_init(void);
void queue_shutdown(void);
/* Takes ownership of j->files. Returns the job id. */
int queue_add(job_t *j);
int queue_action(int id, const char *action, char *err, size_t errcap);
int queue_clear_finished(void);
/* JSON array of jobs for the UI. Caller frees. */
char *queue_to_json(void);
void queue_save(void);
void queue_mark_dirty(void);
/* Lock helpers so workers can update fields consistently. */
void queue_lock(void);
void queue_unlock(void);
/* Finds a job by id (caller holds queue_lock). */
job_t *queue_find(int id);
const char *job_state_name(job_state_t s);
int queue_active_count(void);

/* Worker hooks implemented in worker.c */
void worker_start(int nthreads);
void worker_stop(void);
void worker_kick(void);

#endif
