/* Linux / POSIX implementation of the platform layer, for testing on a PC. */
#include "platform.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <unistd.h>

void plat_notify(const char *fmt, ...) {
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  LOGI("notify: %s", msg);
}

static void pidfile_path(char *out, size_t cap) { path_join(out, cap, cf_data_dir(), "cloudfetch.pid"); }

int plat_stop_other_instances(void) {
  char path[CF_PATH_MAX];
  pidfile_path(path, sizeof path);
  int stopped = 0;
  char *txt = read_text_file(path, 64, NULL);
  if (txt) {
    pid_t pid = (pid_t)atoi(txt);
    free(txt);
    if (pid > 1 && pid != getpid() && kill(pid, 0) == 0) {
      LOGI("stopping older copy (pid %d)", (int)pid);
      kill(pid, SIGTERM);
      for (int i = 0; i < 50 && kill(pid, 0) == 0; i++) sleep_ms(100);
      if (kill(pid, 0) == 0) kill(pid, SIGKILL);
      stopped = 1;
    }
  }
  char buf[32];
  snprintf(buf, sizeof buf, "%d\n", (int)getpid());
  write_file_atomic(path, buf, strlen(buf));
  return stopped;
}

int plat_init(void) {
  signal(SIGPIPE, SIG_IGN);
  return 0;
}

const char *plat_name(void) { return "Linux"; }
const char *plat_firmware(void) { return "n/a"; }

int plat_kstuff_state(char *detail, size_t cap) {
  /* Lets the Linux build exercise the warning paths: CF_FAKE_KSTUFF=active|inactive */
  const char *f = getenv("CF_FAKE_KSTUFF");
  if (f && !strcmp(f, "active")) {
    if (detail) snprintf(detail, cap, "kstuff is loaded and active (simulated).");
    return KSTUFF_ACTIVE;
  }
  if (f && !strcmp(f, "inactive")) {
    if (detail) snprintf(detail, cap, "kstuff is not active (simulated).");
    return KSTUFF_INACTIVE;
  }
  if (detail) snprintf(detail, cap, "Not a PS5.");
  return KSTUFF_UNKNOWN;
}

int plat_pkg_install(const char *uri, const char *display_name, uint32_t *code, char *err, size_t errcap) {
  /* CF_FAKE_INSTALL=ok pretends the installer accepted the package. */
  const char *f = getenv("CF_FAKE_INSTALL");
  LOGI("[posix] would install %s (%s)", uri, display_name ? display_name : "");
  if (f && !strcmp(f, "ok")) {
    if (code) *code = 0;
    return 0;
  }
  if (code) *code = 0x80020002u;
  snprintf(err, errcap, "Package install is only available on the PS5.");
  return -1;
}

int plat_open_browser(const char *url) {
  LOGI("[posix] open %s in a browser", url);
  return 0;
}

int plat_restart_with(const char *elf, char *err, size_t errcap) {
  CF_UNUSED(err);
  CF_UNUSED(errcap);
  LOGI("[posix] would restart with %s", elf);
  return 0;
}
