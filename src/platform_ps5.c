/* PS5 (ps5-payload-sdk) implementation of the platform layer. */
#include "platform.h"
#include "log.h"
#include "util.h"

#include <signal.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/types.h>

#include <ps5/kernel.h>

/* ------------------------------------------------------------------ notifications */
typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

void plat_notify(const char *fmt, ...) {
  notify_request_t req;
  memset(&req, 0, sizeof req);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(req.message, sizeof req.message, fmt, ap);
  va_end(ap);
  sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
  LOGI("notify: %s", req.message);
}

/* ------------------------------------------------------------------ process identity */
/* Same approach as ps5-payload-dev/ftpsrv: walk kern.proc and compare the main thread name. */
static int find_other_pids(const char *name, pid_t *out, int max) {
  int mib[4] = {1, 14, 8, 0}; /* CTL_KERN, KERN_PROC, KERN_PROC_PROC */
  pid_t me = getpid();
  size_t sz = 0;
  int n = 0;
  if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return 0;
  uint8_t *buf = malloc(sz);
  if (!buf) return 0;
  if (sysctl(mib, 4, buf, &sz, NULL, 0)) {
    free(buf);
    return 0;
  }
  for (uint8_t *p = buf; p < buf + sz;) {
    int ki_structsize = *(int *)p;
    if (ki_structsize <= 0) break;
    pid_t ki_pid = *(pid_t *)&p[72];
    const char *ki_tdname = (const char *)&p[447];
    if (ki_pid != me && !strncmp(ki_tdname, name, 16) && n < max) out[n++] = ki_pid;
    p += ki_structsize;
  }
  free(buf);
  return n;
}

int plat_stop_other_instances(void) {
  pid_t pids[8];
  int n = find_other_pids(APP_PROC_NAME, pids, 8);
  for (int i = 0; i < n; i++) {
    LOGI("stopping older copy (pid %d)", (int)pids[i]);
    kill(pids[i], SIGTERM); /* lets it save its queue */
  }
  for (int t = 0; n && t < 50; t++) {
    sleep_ms(100);
    pid_t again[8];
    if (find_other_pids(APP_PROC_NAME, again, 8) == 0) return n;
  }
  for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
  sleep_ms(500);
  return n;
}

/* SYSTEM authid: needed by the installer service for http:// package installs
 * (see ps5upload payload/installer/escalate.c). Changes only this process. */
#define CF_JB_AUTHID 0x4801000000000013ULL

int plat_init(void) {
  syscall(SYS_thr_set_name, -1, APP_PROC_NAME);
  signal(SIGPIPE, SIG_IGN);
  if (kernel_set_ucred_authid(getpid(), CF_JB_AUTHID)) LOGI("warning: could not set authid");
  return 0;
}

const char *plat_name(void) { return "PS5"; }

const char *plat_firmware(void) {
  static char fw[16];
  if (!fw[0]) {
    uint32_t v = kernel_get_fw_version();
    snprintf(fw, sizeof fw, "%x.%02x", (v >> 24) & 0xff, (v >> 16) & 0xff);
  }
  return fw;
}

/* ------------------------------------------------------------------ kstuff probe (read-only) */
#define KEKCALL_CHECK 0xffffffff00000027ULL

/* Identical to the probe ShadowMountPlus uses (src/sm_kstuff.c). Without kstuff this is plain
 * getppid(), which returns a non-zero pid. */
static int kstuff_answers(void) {
  register uint64_t r10 __asm__("r10") = 0;
  register uint64_t r8 __asm__("r8") = 0;
  register uint64_t r9 __asm__("r9") = 0;
  uint64_t result;
  unsigned char is_error;
  __asm__ __volatile__("syscall"
                       : "=a"(result), "=@ccc"(is_error), "+r"(r10), "+r"(r8), "+r"(r9)
                       : "a"(KEKCALL_CHECK), "D"(0ULL), "S"(0ULL), "d"(0ULL)
                       : "rcx", "r11", "memory");
  return !is_error && result == 0;
}

/* Offsets of the PS5 sysentvec, from EchoStretch/kstuff-toggle main.c. kstuff marks the
 * syscall table pointer non-canonical (0xdeb7) while it is active; 0xffff means it is off. */
static intptr_t sysentvec_addr(void) {
  switch (kernel_get_fw_version() & 0xffff0000) {
  case 0x3000000: case 0x3100000: case 0x3200000: case 0x3210000:
    return KERNEL_ADDRESS_DATA_BASE + 0xca0cd8;
  case 0x4000000: case 0x4020000: case 0x4030000: case 0x4500000: case 0x4510000:
    return KERNEL_ADDRESS_DATA_BASE + 0xd11bb8;
  case 0x5000000: case 0x5020000: case 0x5100000: case 0x5500000:
    return KERNEL_ADDRESS_DATA_BASE + 0xe00be8;
  case 0x6000000: case 0x6020000: case 0x6500000:
    return KERNEL_ADDRESS_DATA_BASE + 0xe210a8;
  case 0x7000000: case 0x7010000:
    return KERNEL_ADDRESS_DATA_BASE + 0xe21ab8;
  case 0x7200000: case 0x7400000: case 0x7600000: case 0x7610000:
    return KERNEL_ADDRESS_DATA_BASE + 0xe21b78;
  case 0x8000000: case 0x8200000: case 0x8400000: case 0x8600000:
    return KERNEL_ADDRESS_DATA_BASE + 0xe21ca8;
  case 0x9000000: case 0x9050000: case 0x9200000: case 0x9400000: case 0x9600000:
    return KERNEL_ADDRESS_DATA_BASE + 0xdba648;
  case 0x10000000: case 0x10010000: case 0x10200000: case 0x10400000: case 0x10600000:
    return KERNEL_ADDRESS_DATA_BASE + 0xdba6d8;
  default:
    return 0;
  }
}

int plat_kstuff_state(char *detail, size_t cap) {
  if (kstuff_answers()) {
    if (detail) snprintf(detail, cap, "kstuff is loaded and active.");
    return KSTUFF_ACTIVE;
  }
  intptr_t sv = sysentvec_addr();
  if (sv) {
    uint16_t hi = kernel_getshort(sv + 14); /* read only */
    if (hi == 0xdeb7) {
      if (detail) snprintf(detail, cap, "kstuff hook is set but did not answer the check.");
      return KSTUFF_UNKNOWN;
    }
  }
  if (detail)
    snprintf(detail, cap,
             "kstuff is not active. Either it is not loaded, or it is paused because a game is running "
             "(ShadowMountPlus pauses it during play).");
  return KSTUFF_INACTIVE;
}

/* ------------------------------------------------------------------ package installer */
/* Layout from ps5upload payload/include/sceAppInstUtil.h: Sony reads 8 bytes past icon_url,
 * so the struct carries a zeroed tail. */
typedef struct {
  const char *uri;
  const char *ex_uri;
  const char *playgo_scenario_id;
  const char *content_id;
  const char *content_name;
  const char *icon_url;
  uint64_t unknown_30;
  uint64_t reserved[7];
} MetaInfo;

typedef struct {
  char content_id[0x30];
  int content_type;
  int content_platform;
} SceAppInstallPkgInfo;

typedef struct {
  char languages[30][8];
  char playgo_scenario_ids[64][3];
  char content_ids[64][0x30];
  unsigned char unknown[6480];
} PlayGoInfo;

int sceAppInstUtilInitialize(void);
int sceAppInstUtilInstallByPackage(MetaInfo *, SceAppInstallPkgInfo *, PlayGoInfo *);

static pthread_mutex_t g_inst_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_inst_ready;

int plat_pkg_install(const char *uri, const char *display_name, uint32_t *code, char *err, size_t errcap) {
  static char name_buf[256];
  static MetaInfo meta;
  static SceAppInstallPkgInfo info;
  static PlayGoInfo playgo;
  int rc;

  pthread_mutex_lock(&g_inst_lock);
  if (!g_inst_ready) {
    rc = sceAppInstUtilInitialize();
    if (rc) {
      if (code) *code = (uint32_t)rc;
      snprintf(err, errcap, "sceAppInstUtilInitialize failed: 0x%08x", (unsigned)rc);
      pthread_mutex_unlock(&g_inst_lock);
      return -1;
    }
    g_inst_ready = 1;
  }
  snprintf(name_buf, sizeof name_buf, "%s", display_name ? display_name : "");
  memset(&meta, 0, sizeof meta);
  memset(&info, 0, sizeof info);
  memset(&playgo, 0, sizeof playgo);
  meta.uri = uri;
  meta.ex_uri = "";
  meta.playgo_scenario_id = "";
  meta.content_id = "";
  meta.content_name = name_buf;
  meta.icon_url = "";
  rc = sceAppInstUtilInstallByPackage(&meta, &info, &playgo);
  if (rc && name_buf[0]) {
    /* Some firmwares refuse a custom title; retry with none. */
    name_buf[0] = 0;
    rc = sceAppInstUtilInstallByPackage(&meta, &info, &playgo);
  }
  pthread_mutex_unlock(&g_inst_lock);
  if (code) *code = (uint32_t)rc;
  if (rc) {
    const char *why = "";
    switch ((uint32_t)rc) {
    case 0x80A30002u: why = " (not enough space)"; break;
    case 0x80A30008u: why = " (package broken)"; break;
    case 0x80A30009u: why = " (invalid content type)"; break;
    case 0x80A3000Cu: why = " (the app is running)"; break;
    case 0x80A3000Du: why = " (needs a newer system version)"; break;
    case 0x80A3000Fu: why = " (content ID mismatch)"; break;
    case 0x80A30011u: why = " (app version mismatch)"; break;
    case 0x80A30017u: why = " (install the base game first)"; break;
    case 0x80A30019u: why = " (invalid patch package)"; break;
    default: break;
    }
    snprintf(err, errcap, "The installer refused the package: 0x%08x%s", (unsigned)rc, why);
    return -1;
  }
  return 0;
}

/* ------------------------------------------------------------------ browser */
int sceUserServiceInitialize(void *);
int sceSystemServiceLaunchWebBrowser(const char *uri, void *);

int plat_open_browser(const char *url) {
  static int inited;
  if (!inited) {
    sceUserServiceInitialize(0);
    inited = 1;
  }
  return sceSystemServiceLaunchWebBrowser(url, 0);
}

/* ------------------------------------------------------------------ self-update restart */
#include "pipeline.h"
int plat_restart_with(const char *elf, char *err, size_t errcap) { return send_to_elfldr(elf, err, errcap); }
