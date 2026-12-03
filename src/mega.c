/* MEGA public file links (experimental). Folder links are not supported.
 * Link format: https://mega.nz/file/<handle>#<key>  (legacy: https://mega.nz/#!<handle>!<key>) */
#include "mega.h"
#include "download.h"
#include "log.h"
#include "util.h"
#include "../third_party/cjson/cJSON.h"

#include <mbedtls/aes.h>

int mega_ctr_init(mega_ctr_t *c, const unsigned char key[16], const unsigned char nonce[8]) {
  mbedtls_aes_context *a = calloc(1, sizeof *a);
  if (!a) return -1;
  mbedtls_aes_init(a);
  if (mbedtls_aes_setkey_enc(a, key, 128) != 0) {
    mbedtls_aes_free(a);
    free(a);
    return -1;
  }
  c->aes = a;
  memcpy(c->nonce, nonce, 8);
  return 0;
}

void mega_ctr_apply(mega_ctr_t *c, uint64_t offset, unsigned char *buf, size_t len) {
  unsigned char ctr[16], ks[16];
  uint64_t block = offset / 16;
  size_t skip = (size_t)(offset % 16);
  size_t i = 0;
  while (i < len) {
    memcpy(ctr, c->nonce, 8);
    for (int b = 0; b < 8; b++) ctr[8 + b] = (unsigned char)(block >> (56 - 8 * b));
    mbedtls_aes_crypt_ecb((mbedtls_aes_context *)c->aes, MBEDTLS_AES_ENCRYPT, ctr, ks);
    for (size_t k = skip; k < 16 && i < len; k++) buf[i++] ^= ks[k];
    skip = 0;
    block++;
  }
}

void mega_ctr_free(mega_ctr_t *c) {
  if (c->aes) {
    mbedtls_aes_free((mbedtls_aes_context *)c->aes);
    free(c->aes);
    c->aes = NULL;
  }
}

int mega_is_link(const char *url) {
  char host[256];
  url_host(url, host, sizeof host);
  return !strcmp(host, "mega.nz") || !strcmp(host, "mega.co.nz") || !strcmp(host, "www.mega.nz");
}

static int parse_link(const char *url, char *handle, size_t hcap, char *keyb64, size_t kcap) {
  const char *p;
  if ((p = strstr(url, "/file/"))) {
    p += 6;
    const char *hash = strchr(p, '#');
    if (!hash) return -1;
    size_t n = (size_t)(hash - p);
    if (n >= hcap) return -1;
    memcpy(handle, p, n);
    handle[n] = 0;
    strlcpy_cf(keyb64, hash + 1, kcap);
  } else if ((p = strstr(url, "#!"))) {
    p += 2;
    const char *bang = strchr(p, '!');
    if (!bang) return -1;
    size_t n = (size_t)(bang - p);
    if (n >= hcap) return -1;
    memcpy(handle, p, n);
    handle[n] = 0;
    strlcpy_cf(keyb64, bang + 1, kcap);
  } else {
    return -1;
  }
  /* Strip anything after the key (e.g. "/file/..." sub-links). */
  char *slash = strpbrk(keyb64, "/?&");
  if (slash) *slash = 0;
  return 0;
}

static const char *mega_err(int code) {
  switch (code) {
  case -2: return "invalid request";
  case -3: return "MEGA is busy, try again later";
  case -4: return "rate limited by MEGA";
  case -9: return "file not found (deleted or wrong link)";
  case -11: return "access denied";
  case -16: return "the file or its owner is blocked";
  case -17: return "MEGA transfer quota exceeded, try again later";
  case -18: return "MEGA is temporarily unavailable";
  default: return "MEGA API error";
  }
}

int mega_resolve(const char *link, char *dl_url, size_t urlcap, int64_t *size, char *name, size_t namecap,
                 unsigned char key[16], unsigned char nonce[8], char *err, size_t errcap) {
  if (strstr(link, "/folder/") || strstr(link, "#F!")) {
    snprintf(err, errcap, "MEGA folder links are not supported. Share each file, or put a zip in the folder.");
    return -1;
  }
  char handle[64], kb64[128];
  if (parse_link(link, handle, sizeof handle, kb64, sizeof kb64) != 0) {
    snprintf(err, errcap, "Not a MEGA file link with a key (expected https://mega.nz/file/HANDLE#KEY)");
    return -1;
  }
  unsigned char raw[32];
  if (b64_decode(kb64, raw, sizeof raw) != 32) {
    snprintf(err, errcap, "The MEGA link key is incomplete");
    return -1;
  }
  for (int i = 0; i < 16; i++) key[i] = raw[i] ^ raw[i + 16];
  memcpy(nonce, raw + 16, 8);

  char body[256];
  snprintf(body, sizeof body, "[{\"a\":\"g\",\"g\":1,\"ssl\":2,\"p\":\"%s\"}]", handle);
  static int seq = 1;
  char api[128];
#if CF_IS_PS5
  const char *base = "https://g.api.mega.co.nz";
#else
  const char *base = getenv("CF_TEST_MEGA_API") ? getenv("CF_TEST_MEGA_API") : "https://g.api.mega.co.nz";
#endif
  snprintf(api, sizeof api, "%s/cs?id=%d", base, __sync_fetch_and_add(&seq, 1));
  const char *hdrs[] = {"Content-Type: application/json", NULL};
  http_resp_t resp;
  if (http_fetch("POST", api, hdrs, body, strlen(body), 64 * 1024, 1, &resp, err, errcap) != 0) return -1;
  cJSON *arr = cJSON_Parse(resp.body ? resp.body : "");
  http_resp_free(&resp);
  if (!arr) {
    snprintf(err, errcap, "Unexpected MEGA API reply");
    return -1;
  }
  int rc = -1;
  cJSON *first = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, 0) : arr;
  if (cJSON_IsNumber(first)) {
    snprintf(err, errcap, "MEGA: %s (%d)", mega_err(first->valueint), first->valueint);
  } else if (cJSON_IsObject(first)) {
    cJSON *g = cJSON_GetObjectItemCaseSensitive(first, "g");
    cJSON *s = cJSON_GetObjectItemCaseSensitive(first, "s");
    cJSON *at = cJSON_GetObjectItemCaseSensitive(first, "at");
    if (cJSON_IsString(g) && cJSON_IsNumber(s)) {
      strlcpy_cf(dl_url, g->valuestring, urlcap);
      *size = (int64_t)s->valuedouble;
      name[0] = 0;
      if (cJSON_IsString(at)) {
        /* Attributes: AES-128-CBC, zero IV, plaintext "MEGA{...json...}" */
        unsigned char enc[1024], dec[1024];
        int n = b64_decode(at->valuestring, enc, sizeof enc);
        if (n > 0 && n % 16 == 0) {
          mbedtls_aes_context a;
          unsigned char iv[16] = {0};
          mbedtls_aes_init(&a);
          mbedtls_aes_setkey_dec(&a, key, 128);
          if (mbedtls_aes_crypt_cbc(&a, MBEDTLS_AES_DECRYPT, (size_t)n, iv, enc, dec) == 0) {
            dec[n - 1] = 0;
            if (!memcmp(dec, "MEGA{", 5)) {
              char *end = strrchr((char *)dec, '}');
              if (end) end[1] = 0;
              cJSON *attrs = cJSON_Parse((char *)dec + 4);
              cJSON *nm = cJSON_GetObjectItemCaseSensitive(attrs, "n");
              if (cJSON_IsString(nm)) {
                strlcpy_cf(name, nm->valuestring, namecap);
                sanitize_filename(name);
              }
              cJSON_Delete(attrs);
            }
          }
          mbedtls_aes_free(&a);
        }
      }
      rc = 0;
    } else {
      snprintf(err, errcap, "MEGA did not return a download URL (the file may be over quota)");
    }
  } else {
    snprintf(err, errcap, "Unexpected MEGA API reply");
  }
  cJSON_Delete(arr);
  return rc;
}
