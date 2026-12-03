#ifndef CF_PLATFORM_H
#define CF_PLATFORM_H

#include "common.h"

enum {
  KSTUFF_UNKNOWN = -1,
  KSTUFF_NOT_LOADED = 0,
  KSTUFF_ACTIVE = 1,
  KSTUFF_INACTIVE = 2, /* not loaded, or paused (ShadowMountPlus pauses it while a game runs) */
};

/* Name the process, ignore SIGPIPE, raise privileges where needed. */
int plat_init(void);
/* Stop any older copy of this payload. Returns number of copies stopped. */
int plat_stop_other_instances(void);
void plat_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Read-only probe; never changes kstuff state. */
int plat_kstuff_state(char *detail, size_t cap);
/* Ask the system installer to install a package from a URI (http://... or a local path).
 * Returns 0 when the installer accepted the request; *code receives the SCE result. */
int plat_pkg_install(const char *uri, const char *display_name, uint32_t *code, char *err, size_t errcap);
int plat_open_browser(const char *url);
/* Start another copy of this payload from `elf` (it replaces this process). 0 = sent. */
int plat_restart_with(const char *elf, char *err, size_t errcap);
const char *plat_firmware(void);
const char *plat_name(void);
/* Best-effort IPv4 address of this machine for the start-up toast. */
void plat_local_ip(char *out, size_t cap);

#endif
