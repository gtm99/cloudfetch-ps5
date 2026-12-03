/* Job list, persistence (queue.json) and user actions. */
#include "queue.h"
#include "config.h"
#include "log.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

#include <time.h>
#include <unistd.h>

#define MAX_JOBS 256

static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static job_t *g_jobs[MAX_JOBS];
static int g_njobs;
static int g_next_id = 1;
static volatile int g_dirty;
static pthread_t g_saver;
static volatile int g_saver_run;

void queue_lock(void) { pthread_mutex_lock(&g_qlock); }
void queue_unlock(void) { pthread_mutex_unlock(&g_qlock); }
void queue_mark_dirty(void) { g_dirty = 1; }

const char *job_state_name(job_state_t s) {
  static const char *n[] = {"queued", "resolving", "downloading", "paused", "extracting",
                            "installing", "done", "failed", "cancelled"};
  return (unsigned)s < CF_ARRAY_LEN(n) ? n[s] : "unknown";
}

static job_state_t state_from_name(const char *s) {
  for (int i = 0; i <= JS_CANCELLED; i++)
    if (!strcmp(job_state_name((job_state_t)i), s)) return (job_state_t)i;
  return JS_QUEUED;
}

job_t *queue_find(int id) {
  for (int i = 0; i < g_njobs; i++)
    if (g_jobs[i]->id == id) return g_jobs[i];
  return NULL;
}

static void job_free(job_t *j) {
  if (!j) return;
  free(j->files);
  free(j);
}

/* ---------------------------------------------------------------- JSON */
static cJSON *job_to_cjson(const job_t *j, int full) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "id", j->id);
  cJSON_AddStringToObject(o, "name", j->name);
  cJSON_AddStringToObject(o, "dest", j->dest);
  cJSON_AddStringToObject(o, "mode", j->mode == JM_ARCHIVE_SET ? "archive_set" : "files");
  cJSON_AddStringToObject(o, "state", job_state_name(j->state));
  cJSON_AddStringToObject(o, "error", j->error);
  cJSON_AddStringToObject(o, "note", j->note);
  cJSON_AddBoolToObject(o, "extract", j->extract);
  cJSON_AddBoolToObject(o, "delete_archive", j->delete_archive);
  cJSON_AddBoolToObject(o, "install", j->install);
  cJSON_AddBoolToObject(o, "stream_install", j->stream_install);
  cJSON_AddBoolToObject(o, "smp_rescan", j->smp_rescan);
  cJSON_AddNumberToObject(o, "elf_action", j->elf_action);
  cJSON_AddNumberToObject(o, "bytes_done", (double)j->bytes_done);
  cJSON_AddNumberToObject(o, "bytes_total", (double)j->bytes_total);
  cJSON_AddNumberToObject(o, "created", (double)j->created);
  cJSON_AddNumberToObject(o, "finished", (double)j->finished);
  cJSON_AddStringToObject(o, "result_path", j->result_path);
  cJSON_AddNumberToObject(o, "nfiles", j->nfiles);
  cJSON_AddNumberToObject(o, "cur", j->cur);
  if (full) {
    /* Persisted only: never sent to the browser. */
    cJSON_AddStringToObject(o, "password", j->password);
  } else {
    cJSON_AddNumberToObject(o, "speed", j->speed);
    cJSON_AddNumberToObject(o, "eta", (double)j->eta_s);
    cJSON_AddNumberToObject(o, "retries", j->retries);
    cJSON_AddNumberToObject(o, "extract_pct", j->extract_pct);
    cJSON_AddBoolToObject(o, "has_password", j->password[0] != 0);
  }
  cJSON *files = cJSON_AddArrayToObject(o, "files");
  int limit = full ? j->nfiles : (j->nfiles < 50 ? j->nfiles : 50);
  for (int i = 0; i < limit; i++) {
    const job_file_t *f = &j->files[i];
    cJSON *fo = cJSON_CreateObject();
    if (full) {
      cJSON_AddStringToObject(fo, "url", f->url);
      cJSON_AddStringToObject(fo, "auth", f->auth);
    } else {
      /* Hide query strings (they often carry tokens). */
      char shown[512];
      strlcpy_cf(shown, f->url, sizeof shown);
      char *q = strpbrk(shown, "?#");
      if (q) strcpy(q, "?...");
      char *at = strchr(shown, '@');
      char *scheme = strstr(shown, "://");
      if (at && scheme && at > scheme) memmove(scheme + 3, at + 1, strlen(at + 1) + 1);
      cJSON_AddStringToObject(fo, "url", shown);
    }
    cJSON_AddStringToObject(fo, "relpath", f->relpath);
    cJSON_AddNumberToObject(fo, "size", (double)f->size);
    cJSON_AddNumberToObject(fo, "done", (double)f->done);
    cJSON_AddBoolToObject(fo, "complete", f->complete);
    cJSON_AddItemToArray(files, fo);
  }
  return o;
}

static const char *jstr(cJSON *o, const char *k) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}
static double jnum(cJSON *o, const char *k, double def) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (cJSON_IsNumber(v)) return v->valuedouble;
  if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
  return def;
}

static job_t *job_from_cjson(cJSON *o) {
  cJSON *files = cJSON_GetObjectItemCaseSensitive(o, "files");
  int n = cJSON_GetArraySize(files);
  if (n <= 0 || n > CF_MAX_FILES) return NULL;
  job_t *j = calloc(1, sizeof *j);
  if (!j) return NULL;
  j->files = calloc((size_t)n, sizeof *j->files);
  if (!j->files) {
    free(j);
    return NULL;
  }
  j->nfiles = n;
  j->id = (int)jnum(o, "id", 0);
  strlcpy_cf(j->name, jstr(o, "name"), sizeof j->name);
  strlcpy_cf(j->dest, jstr(o, "dest"), sizeof j->dest);
  j->mode = !strcmp(jstr(o, "mode"), "archive_set") ? JM_ARCHIVE_SET : JM_FILES;
  j->state = state_from_name(jstr(o, "state"));
  strlcpy_cf(j->error, jstr(o, "error"), sizeof j->error);
  strlcpy_cf(j->note, jstr(o, "note"), sizeof j->note);
  strlcpy_cf(j->password, jstr(o, "password"), sizeof j->password);
  strlcpy_cf(j->result_path, jstr(o, "result_path"), sizeof j->result_path);
  j->extract = (int)jnum(o, "extract", 1);
  j->delete_archive = (int)jnum(o, "delete_archive", 0);
  j->install = (int)jnum(o, "install", 0);
  j->stream_install = (int)jnum(o, "stream_install", 0);
  j->smp_rescan = (int)jnum(o, "smp_rescan", 1);
  j->elf_action = (elf_action_t)(int)jnum(o, "elf_action", 0);
  j->bytes_done = (int64_t)jnum(o, "bytes_done", 0);
  j->bytes_total = (int64_t)jnum(o, "bytes_total", 0);
  j->created = (int64_t)jnum(o, "created", 0);
  j->finished = (int64_t)jnum(o, "finished", 0);
  j->cur = (int)jnum(o, "cur", 0);
  for (int i = 0; i < n; i++) {
    cJSON *fo = cJSON_GetArrayItem(files, i);
    job_file_t *f = &j->files[i];
    strlcpy_cf(f->url, jstr(fo, "url"), sizeof f->url);
    strlcpy_cf(f->relpath, jstr(fo, "relpath"), sizeof f->relpath);
    strlcpy_cf(f->auth, jstr(fo, "auth"), sizeof f->auth);
    f->size = (int64_t)jnum(fo, "size", -1);
    f->done = (int64_t)jnum(fo, "done", 0);
    f->complete = (int)jnum(fo, "complete", 0);
  }
  /* Anything that was running when the payload stopped goes back to the queue. */
  if (j->state == JS_RESOLVING || j->state == JS_DOWNLOADING || j->state == JS_EXTRACTING ||
      j->state == JS_INSTALLING)
    j->state = JS_QUEUED;
  return j;
}

static void queue_path(char *out, size_t cap) { path_join(out, cap, cf_data_dir(), "queue.json"); }

void queue_save(void) {
  queue_lock();
  cJSON *arr = cJSON_CreateArray();
  for (int i = 0; i < g_njobs; i++)
    if (!g_jobs[i]->remove_req) cJSON_AddItemToArray(arr, job_to_cjson(g_jobs[i], 1));
  g_dirty = 0;
  queue_unlock();
  char *s = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  if (!s) return;
  char path[CF_PATH_MAX];
  queue_path(path, sizeof path);
  if (write_file_atomic(path, s, strlen(s)) != 0) LOGI("queue: could not write %s", path);
  free(s);
}

static void *saver_thread(void *arg) {
  CF_UNUSED(arg);
  while (g_saver_run) {
    for (int i = 0; i < 30 && g_saver_run; i++) sleep_ms(100);
    if (g_dirty) queue_save();
  }
  return NULL;
}

int queue_init(void) {
  char path[CF_PATH_MAX];
  queue_path(path, sizeof path);
  char *txt = read_text_file(path, 16 * 1024 * 1024, NULL);
  if (txt) {
    cJSON *arr = cJSON_Parse(txt);
    free(txt);
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n && g_njobs < MAX_JOBS; i++) {
      job_t *j = job_from_cjson(cJSON_GetArrayItem(arr, i));
      if (!j) continue;
      if (j->id <= 0) j->id = g_next_id;
      if (j->id >= g_next_id) g_next_id = j->id + 1;
      g_jobs[g_njobs++] = j;
    }
    cJSON_Delete(arr);
    LOGI("queue: restored %d job(s)", g_njobs);
  }
  g_saver_run = 1;
  pthread_create(&g_saver, NULL, saver_thread, NULL);
  return 0;
}

void queue_shutdown(void) {
  g_saver_run = 0;
  pthread_join(g_saver, NULL);
  queue_save();
}

int queue_add(job_t *j) {
  queue_lock();
  if (g_njobs >= MAX_JOBS) {
    /* Drop the oldest finished job to make room. */
    for (int i = 0; i < g_njobs; i++) {
      job_t *o = g_jobs[i];
      if (!o->worker_active && (o->state == JS_DONE || o->state == JS_CANCELLED)) {
        job_free(o);
        memmove(&g_jobs[i], &g_jobs[i + 1], sizeof(job_t *) * (size_t)(g_njobs - i - 1));
        g_njobs--;
        break;
      }
    }
  }
  if (g_njobs >= MAX_JOBS) {
    queue_unlock();
    job_free(j);
    return -1;
  }
  j->id = g_next_id++;
  j->created = (int64_t)time(NULL);
  j->state = JS_QUEUED;
  g_jobs[g_njobs++] = j;
  int id = j->id;
  g_dirty = 1;
  queue_unlock();
  queue_save();
  worker_kick();
  return id;
}

static void remove_partials(job_t *j) {
  for (int i = 0; i < j->nfiles; i++) {
    job_file_t *f = &j->files[i];
    if (!f->relpath[0] || f->complete) continue;
    char p[CF_PATH_MAX], part[CF_PATH_MAX + 8];
    path_join(p, sizeof p, j->dest, f->relpath);
    snprintf(part, sizeof part, "%s.part", p);
    unlink(part);
    f->done = 0;
  }
}

static void remove_at(int idx) {
  job_free(g_jobs[idx]);
  memmove(&g_jobs[idx], &g_jobs[idx + 1], sizeof(job_t *) * (size_t)(g_njobs - idx - 1));
  g_njobs--;
}

int queue_action(int id, const char *action, char *err, size_t errcap) {
  queue_lock();
  job_t *j = queue_find(id);
  if (!j) {
    queue_unlock();
    snprintf(err, errcap, "No such job");
    return -1;
  }
  int rc = 0;
  if (!strcmp(action, "pause")) {
    if (j->state == JS_QUEUED || j->state == JS_RESOLVING || j->state == JS_DOWNLOADING) {
      j->pause_req = 1;
      if (!j->worker_active) j->state = JS_PAUSED;
    } else {
      rc = -1;
      snprintf(err, errcap, "Only queued or downloading jobs can be paused");
    }
  } else if (!strcmp(action, "resume") || !strcmp(action, "retry")) {
    if (j->worker_active) {
      rc = -1;
      snprintf(err, errcap, "The job is still running");
    } else if (j->state == JS_PAUSED || j->state == JS_FAILED || j->state == JS_CANCELLED) {
      j->pause_req = j->cancel_req = 0;
      j->retries = 0;
      j->error[0] = 0;
      j->state = JS_QUEUED;
    } else {
      rc = -1;
      snprintf(err, errcap, "Nothing to resume");
    }
  } else if (!strcmp(action, "cancel")) {
    if (j->worker_active) {
      j->cancel_req = 1;
    } else if (j->state != JS_DONE) {
      j->state = JS_CANCELLED;
      if (!g_cfg.keep_partial_on_cancel) remove_partials(j);
    }
  } else if (!strcmp(action, "remove") || !strcmp(action, "remove_files")) {
    if (j->worker_active) {
      j->cancel_req = 1;
      j->remove_req = 1;
    } else {
      if (j->state != JS_DONE) remove_partials(j);
      for (int i = 0; i < g_njobs; i++)
        if (g_jobs[i] == j) {
          remove_at(i);
          break;
        }
    }
  } else {
    rc = -1;
    snprintf(err, errcap, "Unknown action");
  }
  g_dirty = 1;
  queue_unlock();
  worker_kick();
  return rc;
}

int queue_clear_finished(void) {
  int n = 0;
  queue_lock();
  for (int i = g_njobs - 1; i >= 0; i--) {
    job_t *j = g_jobs[i];
    if (!j->worker_active && (j->state == JS_DONE || j->state == JS_CANCELLED)) {
      remove_at(i);
      n++;
    }
  }
  g_dirty = 1;
  queue_unlock();
  return n;
}

char *queue_to_json(void) {
  queue_lock();
  cJSON *arr = cJSON_CreateArray();
  for (int i = 0; i < g_njobs; i++)
    if (!g_jobs[i]->remove_req) cJSON_AddItemToArray(arr, job_to_cjson(g_jobs[i], 0));
  queue_unlock();
  char *s = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  return s;
}

int queue_active_count(void) {
  int n = 0;
  queue_lock();
  for (int i = 0; i < g_njobs; i++) n += g_jobs[i]->worker_active;
  queue_unlock();
  return n;
}

/* ---------------------------------------------------------------- worker pool */
#include "pipeline.h"

static pthread_t g_workers[8];
static int g_nworkers;
static pthread_cond_t g_kick = PTHREAD_COND_INITIALIZER;
static volatile int g_workers_run;

void worker_kick(void) {
  queue_lock();
  pthread_cond_broadcast(&g_kick);
  queue_unlock();
}

static job_t *claim_next(void) {
  int active = 0;
  for (int i = 0; i < g_njobs; i++) active += g_jobs[i]->worker_active;
  if (active >= g_cfg.max_parallel) return NULL;
  for (int i = 0; i < g_njobs; i++) {
    job_t *j = g_jobs[i];
    if (j->state == JS_QUEUED && !j->worker_active && !j->remove_req) {
      j->worker_active = 1;
      j->pause_req = j->cancel_req = 0;
      return j;
    }
  }
  return NULL;
}

static void *worker_thread(void *arg) {
  CF_UNUSED(arg);
  queue_lock();
  while (g_workers_run) {
    job_t *j = claim_next();
    if (!j) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec += 2;
      pthread_cond_timedwait(&g_kick, &g_qlock, &ts);
      continue;
    }
    queue_unlock();
    pipeline_run(j);
    queue_lock();
    j->worker_active = 0;
    if (j->remove_req) {
      if (j->state != JS_DONE) remove_partials(j);
      for (int i = 0; i < g_njobs; i++)
        if (g_jobs[i] == j) {
          remove_at(i);
          break;
        }
    }
    g_dirty = 1;
    pthread_cond_broadcast(&g_kick);
  }
  queue_unlock();
  return NULL;
}

void worker_start(int n) {
  if (n < 1) n = 1;
  if (n > 4) n = 4;
  g_workers_run = 1;
  /* Start the maximum; claim_next() enforces the configured limit, so it can change live. */
  for (g_nworkers = 0; g_nworkers < 4; g_nworkers++) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    pthread_create(&g_workers[g_nworkers], &attr, worker_thread, NULL);
    pthread_attr_destroy(&attr);
  }
}

void worker_stop(void) {
  /* Ask running jobs to stop at the next chunk; they keep their .part files. */
  queue_lock();
  for (int i = 0; i < g_njobs; i++)
    if (g_jobs[i]->worker_active) g_jobs[i]->pause_req = 2; /* 2 = shutdown, requeue on start */
  g_workers_run = 0;
  pthread_cond_broadcast(&g_kick);
  queue_unlock();
  for (int i = 0; i < g_nworkers; i++) pthread_join(g_workers[i], NULL);
  queue_lock();
  for (int i = 0; i < g_njobs; i++)
    if (g_jobs[i]->state == JS_PAUSED && g_jobs[i]->pause_req == 2) g_jobs[i]->state = JS_QUEUED;
  queue_unlock();
}
