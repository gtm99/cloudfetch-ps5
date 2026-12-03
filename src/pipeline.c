/* Job pipeline: resolve -> space check -> download -> post-process. */
#include "pipeline.h"
#include "config.h"
#include "download.h"
#include "extract.h"
#include "log.h"
#include "platform.h"
#include "resolve.h"
#include "serve.h"
#include "smp.h"
#include "storage.h"
#include "util.h"

#include <dirent.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>

#define SPACE_MARGIN (64LL * 1024 * 1024)

int is_pkg_name(const char *n) { return str_endswith_ci(n, ".pkg"); }
int is_image_name(const char *n) {
  return str_endswith_ci(n, ".ffpkg") || str_endswith_ci(n, ".exfat") || str_endswith_ci(n, ".ffpfs") ||
         str_endswith_ci(n, ".ffpfsc");
}
int is_elf_name(const char *n) { return str_endswith_ci(n, ".elf") || str_endswith_ci(n, ".bin.elf"); }

static void set_state(job_t *j, job_state_t s) {
  queue_lock();
  j->state = s;
  if (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED) j->finished = (int64_t)time(NULL);
  queue_unlock();
  queue_mark_dirty();
}

static void add_note(job_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add_note(job_t *j, const char *fmt, ...) {
  char msg[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  LOGI("job %d: %s", j->id, msg);
  queue_lock();
  size_t used = strlen(j->note);
  if (used && used + 3 < sizeof j->note) {
    strcat(j->note, " | ");
    used += 3;
  }
  strlcpy_cf(j->note + used, msg, sizeof j->note - used);
  queue_unlock();
  queue_mark_dirty();
}

static void fail(job_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(job_t *j, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  queue_lock();
  vsnprintf(j->error, sizeof j->error, fmt, ap);
  queue_unlock();
  va_end(ap);
  LOGI("job %d failed: %s", j->id, j->error);
  set_state(j, JS_FAILED);
  if (g_cfg.notify_errors) plat_notify(APP_NAME ": failed\n%s\n%s", j->name, j->error);
}

static int stop_requested(job_t *j) { return j->cancel_req || j->pause_req || g_cf_shutdown; }

/* Wait with backoff; returns 1 if the user paused/cancelled meanwhile. */
static int backoff(job_t *j, int attempt) {
  int secs = 1 << (attempt < 6 ? attempt : 6);
  if (secs > 60) secs = 60;
  for (int i = 0; i < secs * 10; i++) {
    if (stop_requested(j)) return 1;
    sleep_ms(100);
  }
  return 0;
}

static int handle_stop(job_t *j) {
  if (j->cancel_req) {
    set_state(j, JS_CANCELLED);
    return 1;
  }
  if (j->pause_req || g_cf_shutdown) {
    set_state(j, JS_PAUSED);
    return 1;
  }
  return 0;
}

static void file_path_of(const job_t *j, const job_file_t *f, char *out, size_t cap) {
  path_join(out, cap, j->dest, f->relpath);
}

/* ---------------------------------------------------------------- progress */
typedef struct {
  job_t *j;
  int idx;
} prog_ctx_t;

static void recompute_totals(job_t *j) {
  int64_t done = 0, total = 0;
  int unknown = 0;
  for (int i = 0; i < j->nfiles; i++) {
    done += j->files[i].complete ? (j->files[i].size > 0 ? j->files[i].size : j->files[i].done) : j->files[i].done;
    if (j->files[i].size < 0)
      unknown = 1;
    else
      total += j->files[i].size;
  }
  j->bytes_done = done;
  j->bytes_total = unknown ? -1 : total;
}

static void on_progress(void *ctx, int64_t done, int64_t total, double speed) {
  prog_ctx_t *p = ctx;
  job_t *j = p->j;
  job_file_t *f = &j->files[p->idx];
  f->done = done;
  if (total >= 0 && f->size < 0) f->size = total;
  recompute_totals(j);
  j->speed = speed;
  if (speed > 1 && j->bytes_total > 0)
    j->eta_s = (int64_t)((double)(j->bytes_total - j->bytes_done) / speed);
  else
    j->eta_s = -1;
}

/* ---------------------------------------------------------------- resolve */
/* Returns 0 ok, -1 fatal (job failed), 1 stopped. */
static int resolve_file(job_t *j, int idx, resolved_t *res) {
  for (int attempt = 0;; attempt++) {
    char err[512] = "";
    job_file_t *f = &j->files[idx];
    int rc = resolve_link(f->url, f->auth[0] ? f->auth : NULL, res, err, sizeof err);
    if (rc == 0) return 0;
    resolved_free(res);
    if (rc == -1 || attempt >= g_cfg.max_retries) {
      fail(j, "%s", err);
      return -1;
    }
    j->retries = attempt + 1;
    snprintf(j->error, sizeof j->error, "Retrying: %s", err);
    if (backoff(j, attempt)) return handle_stop(j) ? 1 : 1;
  }
}

/* Replace file idx with the entries of a WebDAV folder. */
static int expand_folder(job_t *j, int idx, resolved_t *res) {
  int n = res->nentries;
  if (j->nfiles - 1 + n > CF_MAX_FILES) {
    fail(j, "The folder has too many files (%d, limit %d)", n, CF_MAX_FILES);
    return -1;
  }
  job_file_t *nf = calloc((size_t)(j->nfiles - 1 + n), sizeof *nf);
  if (!nf) {
    fail(j, "Out of memory");
    return -1;
  }
  int o = 0;
  for (int i = 0; i < idx; i++) nf[o++] = j->files[i];
  char folder[CF_NAME_MAX];
  strlcpy_cf(folder, res->name, sizeof folder);
  sanitize_filename(folder);
  for (int k = 0; k < n; k++) {
    job_file_t *f = &nf[o++];
    strlcpy_cf(f->url, res->entries[k].url, sizeof f->url);
    snprintf(f->relpath, sizeof f->relpath, "%s/%s", folder, res->entries[k].relpath);
    strlcpy_cf(f->auth, res->auth, sizeof f->auth);
    f->size = res->entries[k].size;
  }
  for (int i = idx + 1; i < j->nfiles; i++) nf[o++] = j->files[i];
  queue_lock();
  free(j->files);
  j->files = nf;
  j->nfiles = o;
  if (!j->result_path[0]) path_join(j->result_path, sizeof j->result_path, j->dest, folder);
  queue_unlock();
  queue_mark_dirty();
  return 0;
}

/* ---------------------------------------------------------------- space check */
typedef struct {
  const char *url;
  const char *auth;
} remote_ctx_t;

static int64_t remote_read_at(void *ctx, int64_t off, void *buf, size_t len) {
  remote_ctx_t *rc = ctx;
  char range[96], authh[600];
  snprintf(range, sizeof range, "Range: bytes=%lld-%lld", (long long)off, (long long)(off + (int64_t)len - 1));
  const char *hdrs[3] = {range, NULL, NULL};
  if (rc->auth && rc->auth[0]) {
    snprintf(authh, sizeof authh, "Authorization: %s", rc->auth);
    hdrs[1] = authh;
  }
  http_resp_t r;
  char err[128];
  if (http_fetch("GET", rc->url, hdrs, NULL, 0, len + 16, 1, &r, err, sizeof err) != 0 || r.code != 206) {
    http_resp_free(&r);
    return -1;
  }
  int64_t got = (int64_t)(r.len < len ? r.len : len);
  memcpy(buf, r.body, (size_t)got);
  http_resp_free(&r);
  return got;
}

static int64_t local_read_at(void *ctx, int64_t off, void *buf, size_t len) {
  int fd = *(int *)ctx;
  return (int64_t)pread(fd, buf, len, off);
}

static int job_wants_extract(const job_t *j) {
  if (!j->extract) return 0;
  for (int i = 0; i < j->nfiles; i++) {
    archive_info_t ai;
    archive_classify(path_basename(j->files[i].relpath), &ai);
    if (ai.kind != AK_NONE) return 1;
  }
  return 0;
}

static int check_space(job_t *j, resolved_t *res0) {
  int64_t need_dl = 0;
  int unknown = 0;
  for (int i = 0; i < j->nfiles; i++) {
    job_file_t *f = &j->files[i];
    if (f->complete) continue;
    if (f->size < 0) {
      unknown = 1;
      continue;
    }
    need_dl += f->size - f->done;
  }
  int64_t need_x = 0;
  const char *how = "";
  if (job_wants_extract(j)) {
    int64_t arch_total = 0;
    for (int i = 0; i < j->nfiles; i++) arch_total += j->files[i].size > 0 ? j->files[i].size : 0;
    need_x = -1;
    /* Single zip on a server with Range: read its central directory for the exact size. */
    if (j->nfiles == 1 && res0 && !res0->mega && res0->accept_ranges && res0->size > 0 &&
        str_endswith_ci(j->files[0].relpath, ".zip") && !j->files[0].complete) {
      remote_ctx_t rc = {res0->url, res0->auth};
      need_x = zip_uncompressed_total(remote_read_at, &rc, res0->size);
      if (need_x >= 0) how = " (exact, from the zip directory)";
    }
    if (need_x < 0) {
      need_x = arch_total * g_cfg.extract_ratio_pct / 100;
      how = " (estimated)";
    }
  }
  int64_t free_b = 0, total_b = 0;
  if (fs_space(j->dest, &free_b, &total_b) != 0) return 0;
  int64_t need = need_dl + need_x + SPACE_MARGIN;
  char a[32], b[32], c[32];
  human_size(need_dl, a, sizeof a);
  human_size(need_x, b, sizeof b);
  human_size(free_b, c, sizeof c);
  if (unknown) add_note(j, "Size unknown for some files; free space could not be fully checked (%s free)", c);
  if (need > free_b) {
    fail(j, "Not enough space on %s: download needs %s, extraction %s%s, but only %s is free.", j->dest, a, b, how, c);
    return -1;
  }
  LOGI("job %d: space ok: need %s + %s%s, free %s", j->id, a, b, how, c);
  return 0;
}

/* ---------------------------------------------------------------- post-processing */
static int find_param(const char *dir, char *found, size_t cap) {
  char p[CF_PATH_MAX];
  path_join(p, sizeof p, dir, "sce_sys/param.json");
  if (is_regular(p)) {
    strlcpy_cf(found, dir, cap);
    return 2;
  }
  path_join(p, sizeof p, dir, "sce_sys/param.sfo");
  if (is_regular(p)) {
    strlcpy_cf(found, dir, cap);
    return 1;
  }
  return 0;
}

/* Look for game folders at `root` or one level below. Returns how many were found. */
static int check_game_folders(job_t *j, const char *root) {
  char found[CF_PATH_MAX];
  int n = 0, k = find_param(root, found, sizeof found);
  if (k) {
    if (k == 1) add_note(j, "PS4 game folder (param.sfo): %s", path_basename(root));
    return 1;
  }
  DIR *d = opendir(root);
  if (!d) return 0;
  struct dirent *e;
  char child[CF_PATH_MAX];
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    path_join(child, sizeof child, root, e->d_name);
    if (is_dir(child) && find_param(child, found, sizeof found)) n++;
  }
  closedir(d);
  return n;
}

/* If dir holds exactly one folder and nothing else, move that folder up next to dir. */
static void flatten_single_folder(char *dir, size_t cap) {
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *e;
  int count = 0;
  char only[CF_NAME_MAX] = "";
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    count++;
    strlcpy_cf(only, e->d_name, sizeof only);
  }
  closedir(d);
  char inner[CF_PATH_MAX], parent[CF_PATH_MAX], target[CF_PATH_MAX];
  if (count != 1) return;
  path_join(inner, sizeof inner, dir, only);
  if (!is_dir(inner)) return;
  path_dirname(dir, parent, sizeof parent);
  path_join(target, sizeof target, parent, only);
  if (!strcmp(target, dir)) {
    /* dir/X/X -> move X/X to a temp name, remove X, rename back */
    char tmp[CF_PATH_MAX + 16];
    snprintf(tmp, sizeof tmp, "%s.cftmp", dir);
    if (rename(inner, tmp) == 0 && rmdir(dir) == 0 && rename(tmp, dir) == 0) return;
    return;
  }
  if (path_exists(target)) return; /* don't merge into an existing folder */
  if (rename(inner, target) == 0 && rmdir(dir) == 0) strlcpy_cf(dir, target, cap);
}

typedef struct {
  job_t *j;
} xprog_t;

static void on_extract_progress(void *ctx, double pct, int64_t bytes_out) {
  CF_UNUSED(bytes_out);
  xprog_t *x = ctx;
  x->j->extract_pct = pct;
}

static int extract_path(job_t *j, const char *first, char *out_dir, size_t cap) {
  char err[512] = "";
  char **vols = NULL;
  int nv = archive_collect_volumes(first, &vols, err, sizeof err);
  if (nv <= 0) {
    fail(j, "%s", err[0] ? err : "No archive volumes found");
    return -1;
  }
  archive_info_t ai;
  archive_classify(path_basename(first), &ai);
  int spanned = 0;
  for (int i = 0; i < nv; i++) {
    archive_info_t v;
    archive_classify(path_basename(vols[i]), &v);
    if (v.spanned_zip) spanned = 1;
  }
  char parent[CF_PATH_MAX];
  path_dirname(first, parent, sizeof parent);
  path_join(out_dir, cap, parent, ai.base[0] ? ai.base : "extracted");
  set_state(j, JS_EXTRACTING);
  j->extract_pct = 0;
  LOGI("job %d: extracting %d volume(s) of %s into %s", j->id, nv, path_basename(first), out_dir);
  xprog_t xp = {j};
  extract_opts_t o = {vols, nv, spanned, out_dir, j->password, 0777, &j->cancel_req, on_extract_progress, &xp};
  int64_t bytes = 0;
  int nfiles = 0;
  int rc = extract_run(&o, err, sizeof err, &bytes, &nfiles);
  if (rc == 1) {
    archive_free_volumes(vols, nv);
    return 1;
  }
  if (rc != 0) {
    archive_free_volumes(vols, nv);
    fail(j, "Extraction failed: %s", err);
    return -1;
  }
  char hs[32];
  human_size(bytes, hs, sizeof hs);
  add_note(j, "Extracted %d files (%s)", nfiles, hs);
  flatten_single_folder(out_dir, cap);
  if (j->delete_archive) {
    for (int i = 0; i < nv; i++)
      if (unlink(vols[i]) == 0) LOGI("job %d: deleted %s", j->id, vols[i]);
  }
  archive_free_volumes(vols, nv);
  return 0;
}

static int do_extract(job_t *j, int idx, char *out_dir, size_t cap) {
  char first[CF_PATH_MAX];
  file_path_of(j, &j->files[idx], first, sizeof first);
  return extract_path(j, first, out_dir, cap);
}

int send_to_elfldr(const char *path, char *err, size_t errcap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    snprintf(err, errcap, "Cannot open %s", path);
    return -1;
  }
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {0};
  a.sin_family = AF_INET;
  a.sin_port = htons(9021);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
    snprintf(err, errcap, "elfldr is not listening on 127.0.0.1:9021");
    if (s >= 0) close(s);
    close(fd);
    return -1;
  }
  char buf[65536];
  ssize_t n;
  int rc = 0;
  while ((n = read(fd, buf, sizeof buf)) > 0)
    if (http_write_all(s, buf, (size_t)n) != 0) {
      rc = -1;
      snprintf(err, errcap, "Sending to elfldr failed");
      break;
    }
  close(fd);
  close(s);
  return rc;
}

static int install_pkg(job_t *j, const char *uri, const char *name) {
  char detail[256];
  int ks = plat_kstuff_state(detail, sizeof detail);
  if (ks == KSTUFF_INACTIVE) {
    char reason[64] = "", err[128];
    /* SMP tells us when a game is running, which is when it pauses kstuff. */
    if (g_cfg.smp_rescan && smp_rescan(reason, sizeof reason, err, sizeof err) == 0 && !strcmp(reason, "game_active"))
      fail(j,
           "Not installed: kstuff is paused because a game is running (ShadowMountPlus pauses it during play). "
           "Close the game, then press Retry. The file is kept.");
    else
      fail(j, "Not installed: %s Fake packages need kstuff. Load or resume kstuff, then press Retry.", detail);
    return -1;
  }
  set_state(j, JS_INSTALLING);
  uint32_t code = 0;
  char err[256];
  if (plat_pkg_install(uri, name, &code, err, sizeof err) != 0) {
    fail(j, "%s", err);
    return -1;
  }
  if (ks == KSTUFF_UNKNOWN) add_note(j, "kstuff state could not be confirmed");
  add_note(j, "Sent to the PS5 installer. Progress shows under Downloads; keep this app running until it finishes.");
  return 0;
}

static void maybe_rescan(job_t *j, const char *path) {
  if (!j->smp_rescan || !g_cfg.smp_rescan) return;
  if (!storage_is_smp_scanned(path)) {
    add_note(j, "Not in a ShadowMountPlus scan folder; add it to manual.lst or move it to be mounted automatically");
    return;
  }
  char reason[64], err[256];
  if (smp_rescan(reason, sizeof reason, err, sizeof err) == 0)
    add_note(j, reason[0] ? "ShadowMountPlus rescan queued (waiting: %s)" : "ShadowMountPlus rescan queued%s",
             reason);
  else
    add_note(j, "%s", err);
}

static void fix_perms(job_t *j, const char *path) {
  if (g_cfg.chmod_internal && storage_is_internal(path)) {
    chmod_recursive(path, 0777);
    LOGI("job %d: chmod 777 %s", j->id, path);
  }
}

/* ---------------------------------------------------------------- scan of extracted files
 * Archives often wrap the game in extra folders ("Game Name/PPSA12345/...") or carry a .pkg, an
 * image or another archive. ShadowMountPlus only looks one level below a scan folder, so anything
 * nested deeper is moved up to the scan folder, packages are installed, and inner archives are
 * extracted (one level). */
#define SCAN_MAX 64
#define SCAN_DEPTH 6

typedef struct {
  char (*games)[CF_PATH_MAX];
  char (*pkgs)[CF_PATH_MAX];
  char (*images)[CF_PATH_MAX];
  char (*archives)[CF_PATH_MAX];
  int ng, np, ni, na;
} scan_found_t;

static void scan_walk(const char *dir, int depth, scan_found_t *f) {
  char tmp[CF_PATH_MAX];
  if (find_param(dir, tmp, sizeof tmp)) {
    if (f->ng < SCAN_MAX) strlcpy_cf(f->games[f->ng++], dir, CF_PATH_MAX);
    return; /* everything inside a game folder belongs to the game */
  }
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *e;
  char child[CF_PATH_MAX];
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.' || !strcmp(e->d_name, "__MACOSX")) continue;
    path_join(child, sizeof child, dir, e->d_name);
    if (is_dir(child)) {
      if (depth < SCAN_DEPTH) scan_walk(child, depth + 1, f);
      continue;
    }
    if (!is_regular(child)) continue;
    archive_info_t ai;
    archive_classify(e->d_name, &ai);
    if (is_pkg_name(e->d_name)) {
      if (f->np < SCAN_MAX) strlcpy_cf(f->pkgs[f->np++], child, CF_PATH_MAX);
    } else if (is_image_name(e->d_name)) {
      if (f->ni < SCAN_MAX) strlcpy_cf(f->images[f->ni++], child, CF_PATH_MAX);
    } else if (ai.kind != AK_NONE && ai.is_first && !ai.spanned_zip) {
      if (f->na < SCAN_MAX) strlcpy_cf(f->archives[f->na++], child, CF_PATH_MAX);
    }
  }
  closedir(d);
}

static int scan_alloc(scan_found_t *f) {
  memset(f, 0, sizeof *f);
  f->games = calloc(SCAN_MAX, CF_PATH_MAX);
  f->pkgs = calloc(SCAN_MAX, CF_PATH_MAX);
  f->images = calloc(SCAN_MAX, CF_PATH_MAX);
  f->archives = calloc(SCAN_MAX, CF_PATH_MAX);
  return (f->games && f->pkgs && f->images && f->archives) ? 0 : -1;
}

static void scan_free(scan_found_t *f) {
  free(f->games);
  free(f->pkgs);
  free(f->images);
  free(f->archives);
}

static int cmp_path(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* Remove folders under `dir` (and dir itself) that hold nothing but empty folders. */
static int prune_empty(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return 0;
  struct dirent *e;
  char child[CF_PATH_MAX];
  int left = 0;
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    path_join(child, sizeof child, dir, e->d_name);
    if (is_dir(child) && prune_empty(child)) continue;
    left++;
  }
  closedir(d);
  return left == 0 && rmdir(dir) == 0;
}

/* Move `src` (a game folder or an image) to <root>/<name> unless it already sits there. */
static int move_to_root(job_t *j, const char *src, const char *root, char *final, size_t cap) {
  char parent[CF_PATH_MAX], target[CF_PATH_MAX];
  strlcpy_cf(final, src, cap);
  path_dirname(src, parent, sizeof parent);
  if (!strcmp(parent, root)) return 0;
  path_join(target, sizeof target, root, path_basename(src));
  if (path_exists(target)) {
    add_note(j, "%s already exists in %s, so the new copy was left in %s", path_basename(src), root, parent);
    return -1;
  }
  if (rename(src, target) != 0 && (is_dir(src) || move_file(src, target) != 0)) {
    add_note(j, "Could not move %s to %s: %s", path_basename(src), root, strerror(errno));
    return -1;
  }
  LOGI("job %d: moved %s -> %s", j->id, src, target);
  strlcpy_cf(final, target, cap);
  return 1;
}

/* Returns 0, -1 if the job failed (fail() was called), or 1 if cancelled. */
static int scan_extracted(job_t *j, const char *out) {
  scan_found_t f;
  if (scan_alloc(&f) != 0) {
    scan_free(&f);
    return 0;
  }
  scan_walk(out, 0, &f);

  /* Archives inside the archive: extract them where they are (one level only). */
  if (f.na && j->extract) {
    qsort(f.archives, (size_t)f.na, CF_PATH_MAX, cmp_path);
    for (int i = 0; i < f.na; i++) {
      char inner[CF_PATH_MAX];
      add_note(j, "Found %s inside; extracting it too", path_basename(f.archives[i]));
      int rc = extract_path(j, f.archives[i], inner, sizeof inner);
      if (rc) {
        scan_free(&f);
        return rc;
      }
    }
    int keep_na = f.na;
    f.ng = f.np = f.ni = f.na = 0;
    scan_walk(out, 0, &f);
    f.na = 0; /* no second level */
    if (j->delete_archive) {
      /* extract_path already deleted the inner volumes */
    } else if (keep_na) {
      add_note(j, "The inner archive%s kept; turn on \"delete archive\" to remove %s", keep_na > 1 ? "s were" : " was",
               keep_na > 1 ? "them" : "it");
    }
  } else if (f.na) {
    add_note(j, "Found %d archive%s inside; extraction is off", f.na, f.na > 1 ? "s" : "");
  }

  /* Nested games and images go up to the folder the user picked (the job's destination). */
  char root[CF_PATH_MAX];
  strlcpy_cf(root, j->dest, sizeof root);
  size_t rl = strlen(root);
  while (rl > 1 && root[rl - 1] == '/') root[--rl] = 0;
  int have_root = is_dir(root) && strncmp(out, root, rl) == 0 && out[rl] == '/';
  int moved = 0;
  char final[CF_PATH_MAX];

  /* Game folders */
  qsort(f.games, (size_t)f.ng, CF_PATH_MAX, cmp_path);
  for (int i = 0; i < f.ng; i++) {
    strlcpy_cf(final, f.games[i], sizeof final);
    if (have_root && move_to_root(j, f.games[i], root, final, sizeof final) == 1) {
      add_note(j, "Moved game folder %s up to %s so ShadowMountPlus finds it", path_basename(final), root);
      moved++;
    }
    fix_perms(j, final);
    strlcpy_cf(f.games[i], final, CF_PATH_MAX);
  }
  if (f.ng == 1 || (f.ng > 1 && moved && have_root)) {
    queue_lock();
    strlcpy_cf(j->result_path, f.ng == 1 ? f.games[0] : root, sizeof j->result_path);
    queue_unlock();
  }
  if (f.ng)
    add_note(j, f.ng == 1 ? "Game folder OK (sce_sys/param.json found)" : "%d game folders found (sce_sys/param.json)",
             f.ng);

  /* Disk images */
  qsort(f.images, (size_t)f.ni, CF_PATH_MAX, cmp_path);
  for (int i = 0; i < f.ni; i++) {
    strlcpy_cf(final, f.images[i], sizeof final);
    if (have_root && move_to_root(j, f.images[i], root, final, sizeof final) == 1) moved++;
    fix_perms(j, final);
    add_note(j, "Disk image %s is in %s", path_basename(final), have_root ? root : "the extracted folder");
    if (storage_is_internal(final))
      add_note(j, "%s is on internal storage. ShadowMountPlus warns that mounting images there can corrupt data; "
                  "an external drive is safer.", path_basename(final));
    if (f.ni == 1 && !f.ng) {
      queue_lock();
      strlcpy_cf(j->result_path, final, sizeof j->result_path);
      queue_unlock();
    }
  }
  if (moved) prune_empty(out);

  if (f.ng || f.ni) {
    char smp_root[CF_PATH_MAX];
    if (have_root && storage_smp_root(root, smp_root, sizeof smp_root) == 0 && strcmp(smp_root, root) != 0)
      add_note(j, "ShadowMountPlus only looks one folder deep by default (%s/<game>). If the game does not show up, "
                  "pick %s itself as the destination, or set scan_depth=2 in its config.ini.", smp_root, smp_root);
    maybe_rescan(j, f.ng ? f.games[0] : root);
  } else if (!f.np) {
    add_note(j, "No game found in the extracted files (no sce_sys/param.json, .pkg or disk image)");
  }

  /* Packages: base game first, then updates and DLC (sorted by name, which puts them together). */
  if (f.np && !j->install) {
    add_note(j, "Found %d .pkg file%s; install is off for this download", f.np, f.np > 1 ? "s" : "");
  } else if (f.np) {
    qsort(f.pkgs, (size_t)f.np, CF_PATH_MAX, cmp_path);
    for (int i = 0; i < f.np; i++) {
      char url[CF_URL_MAX];
      add_note(j, "Installing %s from the extracted files", path_basename(f.pkgs[i]));
      serve_register_file(f.pkgs[i], url, sizeof url);
      if (install_pkg(j, url, path_basename(f.pkgs[i])) != 0) {
        scan_free(&f);
        return -1;
      }
    }
  }
  scan_free(&f);
  return 0;
}

static int post_process(job_t *j) {
  int did_extract = 0;
  /* 1) archives */
  if (j->extract) {
    for (int i = 0; i < j->nfiles; i++) {
      job_file_t *f = &j->files[i];
      archive_info_t ai;
      archive_classify(path_basename(f->relpath), &ai);
      if (ai.kind == AK_NONE) continue;
      int trigger = ai.is_first;
      if (ai.spanned_zip) trigger = 0; /* the .zip of a .z01 set triggers */
      if (!trigger) continue;
      char p[CF_PATH_MAX];
      file_path_of(j, f, p, sizeof p);
      if (!is_regular(p)) continue; /* already extracted and deleted */
      char out[CF_PATH_MAX];
      int rc = do_extract(j, i, out, sizeof out);
      if (rc) return rc;
      did_extract++;
      queue_lock();
      strlcpy_cf(j->result_path, out, sizeof j->result_path);
      queue_unlock();
      fix_perms(j, out);
      rc = scan_extracted(j, out);
      if (rc) return rc;
      if (g_cfg.notify_done) plat_notify(APP_NAME ": extracted\n%s", path_basename(out));
    }
  }

  /* 2) plain files */
  int images = 0;
  for (int i = 0; i < j->nfiles; i++) {
    job_file_t *f = &j->files[i];
    char p[CF_PATH_MAX];
    file_path_of(j, f, p, sizeof p);
    const char *name = path_basename(f->relpath);
    if (!is_regular(p)) continue;
    if (is_pkg_name(name) && j->install) {
      char url[CF_URL_MAX];
      serve_register_file(p, url, sizeof url);
      if (install_pkg(j, url, name) != 0) return -1;
      if (!j->result_path[0]) strlcpy_cf(j->result_path, p, sizeof j->result_path);
    } else if (is_image_name(name)) {
      images++;
      fix_perms(j, p);
      if (storage_is_internal(p))
        add_note(j, "%s is on internal storage. ShadowMountPlus warns that mounting images there can corrupt data; "
                    "an external drive is safer.", name);
      if (!j->result_path[0]) strlcpy_cf(j->result_path, p, sizeof j->result_path);
    } else if (is_elf_name(name) && j->elf_action != ELF_KEEP) {
      char err[256];
      if (j->elf_action == ELF_SEND) {
        if (send_to_elfldr(p, err, sizeof err) != 0) {
          fail(j, "%s", err);
          return -1;
        }
        add_note(j, "Sent %s to elfldr (port 9021)", name);
      } else {
        char dir[CF_PATH_MAX], target[CF_PATH_MAX];
        storage_path(dir, sizeof dir, "/data/OnionHEN/payloads");
        mkdir_p(dir, 0777);
        path_join(target, sizeof target, dir, name);
        if (strcmp(target, p) != 0 && move_file(p, target) != 0) {
          fail(j, "Could not move %s to %s: %s", name, dir, strerror(errno));
          return -1;
        }
        chmod(target, 0777);
        strlcpy_cf(j->result_path, target, sizeof j->result_path);
        add_note(j, "Saved to %s. Enable auto-start for it in the OnionHEN Toolbox if you want.", dir);
      }
    } else if (!j->result_path[0] && j->nfiles == 1) {
      strlcpy_cf(j->result_path, p, sizeof j->result_path);
      fix_perms(j, p);
    }
  }
  if (images) maybe_rescan(j, j->result_path);

  /* 3) folder downloads (WebDAV) */
  if (!did_extract && j->nfiles > 1 && j->result_path[0] && is_dir(j->result_path)) {
    fix_perms(j, j->result_path);
    if (check_game_folders(j, j->result_path)) {
      add_note(j, "Game folder OK (sce_sys/param.json found)");
      maybe_rescan(j, j->result_path);
    } else {
      add_note(j, "No sce_sys/param.json found in the downloaded folder");
    }
  }
  return 0;
}

/* ---------------------------------------------------------------- main entry */
/* "auto" destination: disk images go to external storage (ShadowMountPlus warns about images on
 * internal storage); everything else goes to the default folder. */
static void choose_auto_dest(job_t *j, const char *name) {
  char dest[CF_PATH_MAX];
  archive_info_t ai;
  archive_classify(name, &ai);
  int image = is_image_name(name);
  strlcpy_cf(dest, image ? g_cfg.default_image_dest : g_cfg.default_dest, sizeof dest);
  if (image) {
    /* The configured image folder may be on a drive that is not plugged in. */
    char root[CF_PATH_MAX];
    strlcpy_cf(root, dest, sizeof root);
    const char *mnt = strstr(root, "/mnt/");
    int connected = 1;
    if (mnt) {
      char *slash = strchr(mnt + 5, '/');
      if (slash) *slash = 0;
      connected = is_dir(root);
    }
    if (!connected) {
      int found = 0;
      for (int i = 0; i < 8 && !found; i++) {
        char p[64];
        snprintf(p, sizeof p, "/mnt/usb%d", i);
        storage_path(root, sizeof root, p);
        if (is_dir(root) && (storage_prefix()[0] || is_mountpoint(root))) {
          path_join(dest, sizeof dest, root, "homebrew");
          found = 1;
        }
      }
      for (int i = 0; i < 2 && !found; i++) {
        char p[64];
        snprintf(p, sizeof p, "/mnt/ext%d", i);
        storage_path(root, sizeof root, p);
        if (is_dir(root) && (storage_prefix()[0] || is_mountpoint(root))) {
          path_join(dest, sizeof dest, root, "homebrew");
          found = 1;
        }
      }
      if (!found) {
        strlcpy_cf(dest, g_cfg.default_dest, sizeof dest);
        add_note(j, "No external drive found; saving the image to %s", dest);
      }
    }
  }
  queue_lock();
  strlcpy_cf(j->dest, dest, sizeof j->dest);
  queue_unlock();
  LOGI("job %d: auto destination %s", j->id, dest);
}

static void ensure_unique_relpath(job_t *j, job_file_t *f) {
  /* If a different file already exists with this name, add " (2)" etc. */
  char p[CF_PATH_MAX], part[CF_PATH_MAX + 8];
  file_path_of(j, f, p, sizeof p);
  snprintf(part, sizeof part, "%s.part", p);
  if (!path_exists(p) || path_exists(part)) return;
  if (f->size >= 0 && file_size(p) == f->size) return; /* same file, treat as already there */
  char base[CF_PATH_MAX], ext[64] = "";
  strlcpy_cf(base, f->relpath, sizeof base);
  char *dot = strrchr(base, '.');
  char *slash = strrchr(base, '/');
  if (dot && (!slash || dot > slash)) {
    strlcpy_cf(ext, dot, sizeof ext);
    *dot = 0;
  }
  for (int i = 2; i < 100; i++) {
    char cand[CF_PATH_MAX];
    snprintf(cand, sizeof cand, "%s (%d)%s", base, i, ext);
    char cp[CF_PATH_MAX];
    path_join(cp, sizeof cp, j->dest, cand);
    if (!path_exists(cp)) {
      strlcpy_cf(f->relpath, cand, sizeof f->relpath);
      return;
    }
  }
}

void pipeline_run(job_t *j) {
  LOGI("job %d: start (%s)", j->id, j->name);
  queue_lock();
  j->error[0] = 0;
  j->speed = 0;
  j->eta_s = -1;
  queue_unlock();
  set_state(j, JS_RESOLVING);

  if (strcmp(j->dest, "auto") != 0 && mkdir_p(j->dest, 0777) != 0) {
    fail(j, "Cannot create %s: %s", j->dest, strerror(errno));
    return;
  }

  /* Files marked complete must still be on disk (unless an extraction consumed them). */
  int any_pending = 0;
  for (int i = 0; i < j->nfiles; i++) {
    job_file_t *f = &j->files[i];
    char p[CF_PATH_MAX];
    if (f->complete && f->relpath[0]) {
      file_path_of(j, f, p, sizeof p);
      if (!is_regular(p) && !(j->extract && j->delete_archive)) f->complete = 0;
    }
    if (!f->complete) any_pending = 1;
  }

  /* ---- stream install: hand the URL straight to the installer */
  if (j->stream_install && j->nfiles == 1 && any_pending) {
    resolved_t res;
    int rc = resolve_file(j, 0, &res);
    if (rc) return;
    if (!is_pkg_name(res.name)) {
      resolved_free(&res);
      fail(j, "Install from URL only works for .pkg files (this link is %s)", res.name);
      return;
    }
    queue_lock();
    strlcpy_cf(j->files[0].relpath, res.name, sizeof j->files[0].relpath);
    j->files[0].size = res.size;
    strlcpy_cf(j->name, res.name, sizeof j->name);
    queue_unlock();
    char url[CF_URL_MAX];
    serve_register_proxy(&res, url, sizeof url);
    resolved_free(&res);
    if (install_pkg(j, url, j->name) != 0) return;
    set_state(j, JS_DONE);
    if (g_cfg.notify_done) plat_notify(APP_NAME ": install started\n%s", j->name);
    return;
  }

  /* ---- resolve everything first, so the space check sees real sizes */
  resolved_t first_res;
  memset(&first_res, 0, sizeof first_res);
  int have_first = 0;
  for (int i = 0; i < j->nfiles; i++) {
    job_file_t *f = &j->files[i];
    if (f->complete || (f->relpath[0] && f->size >= 0)) continue;
    resolved_t res;
    int rc = resolve_file(j, i, &res);
    if (rc) {
      if (have_first) resolved_free(&first_res);
      return;
    }
    if (res.is_folder) {
      rc = expand_folder(j, i, &res);
      resolved_free(&res);
      if (rc) return;
      i--; /* the first expanded entry now sits at index i */
      continue;
    }
    if (!strcmp(j->dest, "auto")) {
      choose_auto_dest(j, res.name);
      if (mkdir_p(j->dest, 0777) != 0) {
        resolved_free(&res);
        fail(j, "Cannot create %s: %s", j->dest, strerror(errno));
        return;
      }
    }
    queue_lock();
    if (!f->relpath[0]) strlcpy_cf(f->relpath, res.name, sizeof f->relpath);
    f->size = res.size;
    if (j->nfiles == 1 || (j->mode == JM_ARCHIVE_SET && i == 0) || !j->name[0] || !strncmp(j->name, "http", 4))
      strlcpy_cf(j->name, res.name, sizeof j->name);
    queue_unlock();
    ensure_unique_relpath(j, f);
    if (!have_first && i == 0) {
      first_res = res;
      have_first = 1;
    } else {
      resolved_free(&res);
    }
    if (stop_requested(j)) {
      if (have_first) resolved_free(&first_res);
      handle_stop(j);
      return;
    }
  }
  recompute_totals(j);
  queue_mark_dirty();

  if (any_pending && check_space(j, have_first ? &first_res : NULL) != 0) {
    if (have_first) resolved_free(&first_res);
    return;
  }
  if (have_first) resolved_free(&first_res);

  /* ---- download */
  set_state(j, JS_DOWNLOADING);
  for (int i = 0; i < j->nfiles; i++) {
    job_file_t *f = &j->files[i];
    if (f->complete) continue;
    j->cur = i;
    char out[CF_PATH_MAX], parent[CF_PATH_MAX];
    file_path_of(j, f, out, sizeof out);
    path_dirname(out, parent, sizeof parent);
    if (mkdir_p(parent, 0777) != 0) {
      fail(j, "Cannot create %s: %s", parent, strerror(errno));
      return;
    }
    for (int attempt = 0;; attempt++) {
      /* Fresh direct URL each attempt: Drive/MEGA/S3 links can expire. */
      resolved_t res;
      int rc = resolve_file(j, i, &res);
      if (rc) return;
      if (f->size < 0 && res.size >= 0) f->size = res.size;
      prog_ctx_t pc = {j, i};
      dl_req_t r;
      memset(&r, 0, sizeof r);
      r.url = res.url;
      r.auth = res.auth[0] ? res.auth : NULL;
      r.out_path = out;
      r.expected_size = f->size;
      r.speed_limit_kbps = g_cfg.speed_limit_kbps;
      r.connections = g_cfg.connections;
      r.ranges_ok = res.accept_ranges;
      r.allow_html = str_endswith_ci(f->relpath, ".html") || str_endswith_ci(f->relpath, ".htm");
      r.mega = res.mega;
      memcpy(r.mega_key, res.key, 16);
      memcpy(r.mega_nonce, res.nonce, 8);
      r.pause_flag = &j->pause_req;
      r.cancel_flag = &j->cancel_req;
      r.progress = on_progress;
      r.ctx = &pc;
      char err[512] = "";
      dl_result_t dr = dl_file(&r, err, sizeof err);
      resolved_free(&res);
      if (dr == DL_OK) {
        queue_lock();
        f->complete = 1;
        f->done = r.final_size;
        if (f->size < 0) f->size = r.final_size;
        j->error[0] = 0;
        j->retries = 0;
        recompute_totals(j);
        queue_unlock();
        queue_mark_dirty();
        break;
      }
      if (dr == DL_PAUSED || dr == DL_CANCELLED) {
        handle_stop(j);
        return;
      }
      if (dr == DL_FATAL) {
        fail(j, "%s", err);
        return;
      }
      if (r.made_progress) attempt = 0;
      if (attempt >= g_cfg.max_retries) {
        fail(j, "Gave up after %d retries: %s", attempt, err);
        return;
      }
      j->retries = attempt + 1;
      snprintf(j->error, sizeof j->error, "Retry %d: %s", attempt + 1, err);
      LOGI("job %d: %s", j->id, j->error);
      if (backoff(j, attempt)) {
        handle_stop(j);
        return;
      }
    }
  }
  j->speed = 0;
  j->eta_s = 0;
  queue_save();

  /* ---- post-process */
  int rc = post_process(j);
  if (rc == 1) {
    handle_stop(j);
    return;
  }
  if (rc != 0) return; /* already failed */
  if (j->state == JS_FAILED) return;
  queue_lock();
  j->error[0] = 0;
  queue_unlock();
  set_state(j, JS_DONE);
  LOGI("job %d: done", j->id);
  if (g_cfg.notify_done) plat_notify(APP_NAME ": done\n%s", j->name);
}
