/* Platform code shared by the PS5 and Linux builds. */
#include "platform.h"
#include "util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

void plat_local_ip(char *out, size_t cap) {
  strlcpy_cf(out, "<PS5-IP>", cap);
  /* A UDP connect() sends no packets; it only selects the outgoing interface. */
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) return;
  struct sockaddr_in dst = {0};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(53);
  inet_pton(AF_INET, "192.0.2.1", &dst.sin_addr); /* TEST-NET, never routed anywhere real */
  if (connect(s, (struct sockaddr *)&dst, sizeof dst) == 0) {
    struct sockaddr_in me;
    socklen_t len = sizeof me;
    if (getsockname(s, (struct sockaddr *)&me, &len) == 0 && me.sin_addr.s_addr != 0)
      inet_ntop(AF_INET, &me.sin_addr, out, (socklen_t)cap);
  }
  close(s);
}
