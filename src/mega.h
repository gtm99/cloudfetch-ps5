#ifndef CF_MEGA_H
#define CF_MEGA_H

#include "common.h"

typedef struct mega_ctr {
  void *aes; /* mbedtls_aes_context */
  unsigned char nonce[8];
} mega_ctr_t;

int mega_ctr_init(mega_ctr_t *c, const unsigned char key[16], const unsigned char nonce[8]);
/* XOR the keystream for absolute file offset `offset` into buf. */
void mega_ctr_apply(mega_ctr_t *c, uint64_t offset, unsigned char *buf, size_t len);
void mega_ctr_free(mega_ctr_t *c);

int mega_is_link(const char *url);
/* Resolve a public MEGA file link into a temporary download URL plus the AES key and nonce. */
int mega_resolve(const char *link, char *dl_url, size_t urlcap, int64_t *size, char *name, size_t namecap,
                 unsigned char key[16], unsigned char nonce[8], char *err, size_t errcap);

#endif
