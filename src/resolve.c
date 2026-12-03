/* Cloud link handlers. Each one turns a share link into a direct download URL. */
#include "resolve.h"
#include "download.h"
#include "log.h"
#include "mega.h"
#include "util.h"

#include <ctype.h>
#include <strings.h>

#define MAX_DAV_ENTRIES 4096

/* Test hooks (Linux build only): point a service at a local mock server. */
static const char *test_base(const char *env, const char *def) {
#if CF_IS_PS5
  (void)env;
  return def;
#else
  const char *v = getenv(env);
  return v && *v ? v : def;
#endif
}
#define MAX_DAV_DEPTH 10

static int host_is(const char *host, const char *domain) {
  size_t h = strlen(host), d = strlen(domain);
  if (h == d) return !strcmp(host, domain);
  return h > d && !strcmp(host + h - d, domain) && host[h - d - 1] == '.';
}

static int is_presigned_s3(const char *url) {
  return strstr(url, "X-Amz-Signature=") || strstr(url, "x-amz-signature=") ||
         (strstr(url, "Signature=") && strstr(url, "Expires=") && strstr(url, "AWSAccessKeyId="));
}

static int nextcloud_share(const char *url, char *token, size_t cap) {
  const char *p = strstr(url, "/index.php/s/");
  if (p)
    p += 13;
  else if ((p = strstr(url, "/s/")))
    p += 3;
  else
    return 0;
  size_t n = 0;
  while (isalnum((unsigned char)p[n])) n++;
  if (n < 10 || n >= cap) return 0;
  const char *rest = p + n;
  if (*rest && *rest != '/' && *rest != '?' && *rest != '#') return 0;
  if (*rest == '/' && rest[1] && strncmp(rest, "/download", 9) != 0) return 0;
  memcpy(token, p, n);
  token[n] = 0;
  return 1;
}

const char *resolve_service_name(const char *link) {
  char host[256], tok[64];
  url_host(link, host, sizeof host);
  if (mega_is_link(link)) return "mega";
  if (host_is(host, "drive.google.com") || host_is(host, "drive.usercontent.google.com") ||
      host_is(host, "docs.google.com"))
    return "gdrive";
  if (host_is(host, "dropbox.com") || host_is(host, "dropboxusercontent.com")) return "dropbox";
  if (host_is(host, "1drv.ms") || host_is(host, "onedrive.live.com") || host_is(host, "sharepoint.com") ||
      host_is(host, "onedrive.com"))
    return "onedrive";
  if (str_startswith(link, "webdav://") || str_startswith(link, "webdavs://") || str_startswith(link, "dav://") ||
      str_startswith(link, "davs://"))
    return "webdav";
  if (nextcloud_share(link, tok, sizeof tok)) return "nextcloud";
  if (is_presigned_s3(link)) return "s3";
  return "http";
}

void resolved_free(resolved_t *r) {
  free(r->entries);
  r->entries = NULL;
  r->nentries = 0;
}

/* Probe the final URL and fill name/size/type. */
static int probe_into(resolved_t *out, char *err, size_t errcap) {
  dl_probe_t p;
  dl_result_t rc = dl_probe(out->url, out->auth, &p, err, errcap);
  if (rc != DL_OK) return rc == DL_RETRY ? -2 : -1;
  out->size = p.size;
  out->accept_ranges = p.accept_ranges;
  strlcpy_cf(out->ctype, p.ctype, sizeof out->ctype);
  if (p.filename[0]) strlcpy_cf(out->name, p.filename, sizeof out->name);
  if (!out->name[0]) url_filename(p.final_url[0] ? p.final_url : out->url, out->name, sizeof out->name);
  return 0;
}

static int is_html(const resolved_t *r) {
  return !strncasecmp(r->ctype, "text/html", 9) && !str_endswith_ci(r->name, ".html") &&
         !str_endswith_ci(r->name, ".htm");
}

/* ---------------------------------------------------------------- Google Drive */
static int gdrive_id(const char *url, char *id, size_t cap) {
  const char *p = strstr(url, "/file/d/");
  if (!p) p = strstr(url, "/document/d/");
  if (p) {
    p = strstr(p, "/d/") + 3;
    size_t n = strcspn(p, "/?#&");
    if (!n || n >= cap) return 0;
    memcpy(id, p, n);
    id[n] = 0;
    return 1;
  }
  return url_query_get(url, "id", id, cap) && id[0];
}

/* Find attribute value in a tag: name="value" */
static int attr_value(const char *tag, const char *tag_end, const char *name, char *out, size_t cap) {
  char pat[64];
  snprintf(pat, sizeof pat, "%s=\"", name);
  const char *p = tag;
  while ((p = strstr(p, pat)) && p < tag_end) {
    if (p > tag && !isspace((unsigned char)p[-1])) {
      p++;
      continue;
    }
    p += strlen(pat);
    const char *e = strchr(p, '"');
    if (!e || e > tag_end) return 0;
    size_t n = (size_t)(e - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
    /* minimal entity decoding */
    char *a;
    while ((a = strstr(out, "&amp;"))) memmove(a + 1, a + 5, strlen(a + 5) + 1);
    return 1;
  }
  return 0;
}

static int gdrive_confirm_url(const char *html, char *out, size_t cap) {
  const char *form = strstr(html, "id=\"download-form\"");
  if (!form) form = strstr(html, "<form");
  if (!form) return 0;
  const char *fstart = form;
  while (fstart > html && strncmp(fstart, "<form", 5) != 0) fstart--;
  const char *fend = strstr(form, "</form>");
  if (!fend) fend = html + strlen(html);
  const char *tag_end = strchr(fstart, '>');
  char action[1024];
  if (!tag_end || !attr_value(fstart, tag_end, "action", action, sizeof action)) return 0;
  char url[CF_URL_MAX];
  strlcpy_cf(url, action, sizeof url);
  const char *p = tag_end;
  while ((p = strstr(p, "<input")) && p < fend) {
    const char *te = strchr(p, '>');
    if (!te) break;
    char name[128], val[1024], enc[2048];
    if (attr_value(p, te, "name", name, sizeof name) && attr_value(p, te, "value", val, sizeof val)) {
      url_encode(val, enc, sizeof enc);
      char tmp[CF_URL_MAX];
      url_query_set(url, name, enc, tmp, sizeof tmp);
      strlcpy_cf(url, tmp, sizeof url);
    }
    p = te;
  }
  strlcpy_cf(out, url, cap);
  return 1;
}

static int resolve_gdrive(const char *link, resolved_t *out, char *err, size_t errcap) {
  if (strstr(link, "/folders/") || strstr(link, "/drive/u/") || strstr(link, "folderview")) {
    snprintf(err, errcap,
             "Google Drive folder links are not supported (Drive needs an API key to list folders). "
             "Share each file, or zip the folder.");
    return -1;
  }
  char id[256];
  if (!gdrive_id(link, id, sizeof id)) {
    snprintf(err, errcap, "Could not find the file ID in this Google Drive link");
    return -1;
  }
  snprintf(out->url, sizeof out->url, "%s/download?id=%s&export=download&confirm=t",
           test_base("CF_TEST_GDRIVE_BASE", "https://drive.usercontent.google.com"), id);
  int rc = probe_into(out, err, errcap);
  if (rc) return rc;
  if (!is_html(out)) return 0;

  /* Large files: Drive shows a "can't scan for viruses" page with a form to continue. */
  http_resp_t resp;
  if (http_fetch("GET", out->url, NULL, NULL, 0, 2 * 1024 * 1024, 1, &resp, err, errcap) != 0) return -2;
  int ok = 0;
  if (strstr(resp.body, "Quota exceeded") || strstr(resp.body, "Too many users have viewed or downloaded")) {
    snprintf(err, errcap, "Google Drive says the download quota for this file is exceeded. Try again in 24 hours.");
  } else if (strstr(resp.final_url, "accounts.google.com") || strstr(resp.body, "ServiceLogin")) {
    snprintf(err, errcap, "This Google Drive file is not shared publicly (set it to 'Anyone with the link').");
  } else if (gdrive_confirm_url(resp.body, out->url, sizeof out->url)) {
    ok = 1;
  } else {
    snprintf(err, errcap, "Google Drive returned a page this app does not understand (file deleted or private?)");
  }
  http_resp_free(&resp);
  if (!ok) return -1;
  out->name[0] = 0;
  rc = probe_into(out, err, errcap);
  if (rc) return rc;
  if (is_html(out)) {
    snprintf(err, errcap, "Google Drive still returned a web page after confirming. The file may be private.");
    return -1;
  }
  return 0;
}

/* ---------------------------------------------------------------- Dropbox */
static int resolve_dropbox(const char *link, resolved_t *out, char *err, size_t errcap) {
  url_query_set(link, "dl", "1", out->url, sizeof out->url);
  /* raw=1 can conflict with dl=1 */
  char tmp[CF_URL_MAX];
  if (url_query_get(out->url, "raw", tmp, sizeof tmp)) {
    char *p = strstr(out->url, "raw=");
    if (p) {
      char *e = strchr(p, '&');
      if (e)
        memmove(p, e + 1, strlen(e + 1) + 1);
      else
        p[-1] = 0;
    }
  }
  int rc = probe_into(out, err, errcap);
  if (rc) return rc;
  if (is_html(out)) {
    snprintf(err, errcap, "Dropbox returned a web page. Check that the link is shared and not expired.");
    return -1;
  }
  return 0;
}

/* ---------------------------------------------------------------- OneDrive / SharePoint */
static int resolve_onedrive(const char *link, resolved_t *out, char *err, size_t errcap) {
  char host[256];
  url_host(link, host, sizeof host);
  if (host_is(host, "sharepoint.com")) {
    url_query_set(link, "download", "1", out->url, sizeof out->url);
    int rc = probe_into(out, err, errcap);
    if (rc) return rc;
    if (!is_html(out)) return 0;
    snprintf(err, errcap, "SharePoint returned a web page. The link may require signing in.");
    return -1;
  }
  /* 1) Shares API: https://api.onedrive.com/v1.0/shares/u!<base64url(link)>/root/content */
  char b64[CF_URL_MAX];
  b64_encode((const unsigned char *)link, strlen(link), b64, sizeof b64, 1);
  snprintf(out->url, sizeof out->url, "%s/v1.0/shares/u!%s/root/content",
           test_base("CF_TEST_ONEDRIVE_BASE", "https://api.onedrive.com"), b64);
  char err1[256] = "";
  int rc = probe_into(out, err1, sizeof err1);
  if (rc == 0 && !is_html(out)) return 0;

  /* 2) Follow the short link and switch the viewer URL to its download form. */
  http_resp_t resp;
  if (http_fetch("GET", link, NULL, NULL, 0, 1024 * 1024, 1, &resp, err, errcap) == 0) {
    char cand[CF_URL_MAX];
    strlcpy_cf(cand, resp.final_url[0] ? resp.final_url : link, sizeof cand);
    char *redir = strstr(cand, "/redir?");
    if (redir) {
      char rebuilt[CF_URL_MAX];
      *redir = 0;
      snprintf(rebuilt, sizeof rebuilt, "%s/download?%s", cand, redir + 7);
      strlcpy_cf(cand, rebuilt, sizeof cand);
    }
    /* Look for a pre-authenticated URL in the page. */
    const char *d = resp.body ? strstr(resp.body, "\"@content.downloadUrl\":\"") : NULL;
    if (!d && resp.body) d = strstr(resp.body, "\"downloadUrl\":\"");
    if (d) {
      d = strchr(d + 2, ':') + 2;
      size_t n = strcspn(d, "\"");
      if (n < sizeof cand) {
        memcpy(cand, d, n);
        cand[n] = 0;
        char *u;
        while ((u = strstr(cand, "\\u0026"))) {
          *u = '&';
          memmove(u + 1, u + 6, strlen(u + 6) + 1);
        }
      }
    } else {
      char tmp[CF_URL_MAX];
      url_query_set(cand, "download", "1", tmp, sizeof tmp);
      strlcpy_cf(cand, tmp, sizeof cand);
    }
    http_resp_free(&resp);
    strlcpy_cf(out->url, cand, sizeof out->url);
    out->name[0] = 0;
    rc = probe_into(out, err, errcap);
    if (rc == 0 && !is_html(out)) return 0;
  }
  snprintf(err, errcap,
           "OneDrive did not give a direct download (%s). Open the link in a browser, start the download, and paste "
           "the final download URL instead.",
           err1[0] ? err1 : "web page returned");
  return -1;
}

/* ---------------------------------------------------------------- WebDAV */
static const char *find_ci(const char *hay, const char *end, const char *needle) {
  size_t n = strlen(needle);
  for (const char *p = hay; p + n <= end; p++)
    if (!strncasecmp(p, needle, n)) return p;
  return NULL;
}

/* Text of the first element whose local name is `local` inside [s,e). */
static int dav_elem(const char *s, const char *e, const char *local, char *out, size_t cap) {
  char pat[64];
  snprintf(pat, sizeof pat, "%s>", local);
  const char *p = s;
  while ((p = find_ci(p, e, pat))) {
    const char *lt = p;
    while (lt > s && *lt != '<') lt--;
    if (*lt == '<' && lt[1] != '/') {
      const char *colon = memchr(lt, ':', (size_t)(p - lt));
      const char *nm = colon ? colon + 1 : lt + 1;
      if (nm == p) {
        const char *v = p + strlen(pat);
        const char *ve = strstr(v, "</");
        if (!ve || ve > e) return 0;
        size_t n = (size_t)(ve - v);
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
        return 1;
      }
    }
    p += strlen(pat);
  }
  return 0;
}

static void origin_of(const char *url, char *out, size_t cap) {
  const char *p = strstr(url, "://");
  p = p ? p + 3 : url;
  const char *slash = strchr(p, '/');
  size_t n = slash ? (size_t)(slash - url) : strlen(url);
  if (n >= cap) n = cap - 1;
  memcpy(out, url, n);
  out[n] = 0;
}

static const char *url_path(const char *url) {
  const char *p = strstr(url, "://");
  p = p ? p + 3 : url;
  const char *slash = strchr(p, '/');
  return slash ? slash : "/";
}

static int dav_list(resolved_t *out, const char *dir_url, const char *base_path, int depth, char *err,
                    size_t errcap) {
  if (depth > MAX_DAV_DEPTH) return 0;
  const char *body =
      "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:prop><d:resourcetype/><d:getcontentlength/>"
      "</d:prop></d:propfind>";
  char authh[600];
  const char *hdrs[4] = {"Depth: 1", "Content-Type: application/xml", NULL, NULL};
  if (out->auth[0]) {
    snprintf(authh, sizeof authh, "Authorization: %s", out->auth);
    hdrs[2] = authh;
  }
  http_resp_t resp;
  if (http_fetch("PROPFIND", dir_url, hdrs, body, strlen(body), 8 * 1024 * 1024, 1, &resp, err, errcap) != 0)
    return -2;
  if (resp.code != 207) {
    snprintf(err, errcap, "WebDAV listing failed: HTTP %ld%s", resp.code,
             resp.code == 401 ? " (wrong user name or password)" : "");
    http_resp_free(&resp);
    return -1;
  }
  char origin[512];
  origin_of(dir_url, origin, sizeof origin);
  const char *self_path = url_path(dir_url);
  char self_dec[CF_PATH_MAX];
  url_decode(self_path, self_dec, sizeof self_dec);

  const char *p = resp.body, *end = resp.body + resp.len;
  int rc = 0;
  while (p < end && !rc) {
    const char *rs = find_ci(p, end, "response>");
    if (!rs) break;
    const char *re = find_ci(rs + 9, end, "response>");
    if (!re) re = end;
    char href[CF_PATH_MAX], href_dec[CF_PATH_MAX], len[32] = "";
    if (dav_elem(rs, re, "href", href, sizeof href)) {
      if (str_startswith(href, "http://") || str_startswith(href, "https://")) {
        char tmp[CF_PATH_MAX];
        strlcpy_cf(tmp, url_path(href), sizeof tmp);
        strlcpy_cf(href, tmp, sizeof href);
      }
      url_decode(href, href_dec, sizeof href_dec);
      int is_coll = find_ci(rs, re, "collection") != NULL;
      dav_elem(rs, re, "getcontentlength", len, sizeof len);
      char a[CF_PATH_MAX], b[CF_PATH_MAX];
      strlcpy_cf(a, href_dec, sizeof a);
      strlcpy_cf(b, self_dec, sizeof b);
      size_t la = strlen(a), lb = strlen(b);
      while (la && a[la - 1] == '/') a[--la] = 0;
      while (lb && b[lb - 1] == '/') b[--lb] = 0;
      if (strcmp(a, b) != 0) {
        char child_url[CF_URL_MAX];
        snprintf(child_url, sizeof child_url, "%s%s", origin, href);
        if (is_coll) {
          size_t cl = strlen(child_url);
          if (cl && child_url[cl - 1] != '/' && cl + 1 < sizeof child_url) strcat(child_url, "/");
          rc = dav_list(out, child_url, base_path, depth + 1, err, errcap);
        } else if (str_startswith(href_dec, base_path)) {
          if (out->nentries >= MAX_DAV_ENTRIES) {
            snprintf(err, errcap, "Folder has more than %d files", MAX_DAV_ENTRIES);
            rc = -1;
            break;
          }
          resolved_entry_t *ne = realloc(out->entries, sizeof *ne * (size_t)(out->nentries + 1));
          if (!ne) {
            rc = -1;
            break;
          }
          out->entries = ne;
          resolved_entry_t *en = &out->entries[out->nentries++];
          strlcpy_cf(en->url, child_url, sizeof en->url);
          strlcpy_cf(en->relpath, href_dec + strlen(base_path), sizeof en->relpath);
          en->size = len[0] ? strtoll(len, NULL, 10) : -1;
          if (!relpath_is_safe(en->relpath)) out->nentries--;
        }
      }
    }
    p = re + 9;
  }
  http_resp_free(&resp);
  return rc;
}

static int resolve_webdav(const char *link, resolved_t *out, char *err, size_t errcap) {
  char url[CF_URL_MAX];
  if (str_startswith(link, "webdavs://") || str_startswith(link, "davs://"))
    snprintf(url, sizeof url, "https://%s", strstr(link, "://") + 3);
  else
    snprintf(url, sizeof url, "http://%s", strstr(link, "://") + 3);
  /* Move user:pass@ into a Basic auth header so it never shows up in URLs we log. */
  char *hs = strstr(url, "://") + 3;
  char *slash = strchr(hs, '/');
  char *at = strchr(hs, '@');
  if (at && (!slash || at < slash)) {
    char userinfo[512], dec[512];
    size_t n = (size_t)(at - hs);
    if (n >= sizeof userinfo) n = sizeof userinfo - 1;
    memcpy(userinfo, hs, n);
    userinfo[n] = 0;
    url_decode(userinfo, dec, sizeof dec);
    char b64[800];
    b64_encode((unsigned char *)dec, strlen(dec), b64, sizeof b64, 0);
    snprintf(out->auth, sizeof out->auth, "Basic %s", b64);
    memmove(hs, at + 1, strlen(at + 1) + 1);
  }
  strlcpy_cf(out->url, url, sizeof out->url);
  size_t ul = strlen(url);
  if (ul && url[ul - 1] == '/') {
    char base[CF_PATH_MAX];
    url_decode(url_path(url), base, sizeof base);
    int rc = dav_list(out, url, base, 0, err, errcap);
    if (rc) return rc;
    if (!out->nentries) {
      snprintf(err, errcap, "The WebDAV folder is empty");
      return -1;
    }
    out->is_folder = 1;
    char tmp[CF_URL_MAX];
    strlcpy_cf(tmp, url, sizeof tmp);
    tmp[ul - 1] = 0;
    url_filename(tmp, out->name, sizeof out->name);
    out->size = 0;
    for (int i = 0; i < out->nentries; i++) {
      if (out->entries[i].size < 0) {
        out->size = -1;
        break;
      }
      out->size += out->entries[i].size;
    }
    return 0;
  }
  return probe_into(out, err, errcap);
}

/* ---------------------------------------------------------------- Nextcloud / ownCloud public share */
static int resolve_nextcloud(const char *link, resolved_t *out, char *err, size_t errcap) {
  char base[CF_URL_MAX];
  strlcpy_cf(base, link, sizeof base);
  char *q = strpbrk(base, "?#");
  if (q) *q = 0;
  size_t n = strlen(base);
  while (n && base[n - 1] == '/') base[--n] = 0;
  if (!str_endswith_ci(base, "/download"))
    snprintf(out->url, sizeof out->url, "%s/download", base);
  else
    strlcpy_cf(out->url, base, sizeof out->url);
  int rc = probe_into(out, err, errcap);
  if (rc) return rc;
  if (is_html(out)) {
    snprintf(err, errcap,
             "Nextcloud returned a web page. Password-protected shares are not supported; use a davs:// link with "
             "the share token as user name instead.");
    return -1;
  }
  return 0;
}

/* ---------------------------------------------------------------- entry point */
int resolve_link(const char *link, const char *auth, resolved_t *out, char *err, size_t errcap) {
  memset(out, 0, sizeof *out);
  out->size = -1;
  if (auth) strlcpy_cf(out->auth, auth, sizeof out->auth);
  const char *svc = resolve_service_name(link);
  strlcpy_cf(out->service, svc, sizeof out->service);
  int rc;
  if (!strcmp(svc, "mega")) {
    rc = mega_resolve(link, out->url, sizeof out->url, &out->size, out->name, sizeof out->name, out->key, out->nonce,
                      err, errcap);
    out->mega = 1;
    out->accept_ranges = 1;
    if (!rc && !out->name[0]) strlcpy_cf(out->name, "mega-download.bin", sizeof out->name);
  } else if (!strcmp(svc, "gdrive")) {
    rc = resolve_gdrive(link, out, err, errcap);
  } else if (!strcmp(svc, "dropbox")) {
    rc = resolve_dropbox(link, out, err, errcap);
  } else if (!strcmp(svc, "onedrive")) {
    rc = resolve_onedrive(link, out, err, errcap);
  } else if (!strcmp(svc, "webdav")) {
    rc = resolve_webdav(link, out, err, errcap);
  } else if (!strcmp(svc, "nextcloud")) {
    rc = resolve_nextcloud(link, out, err, errcap);
  } else {
    if (!str_startswith(link, "http://") && !str_startswith(link, "https://")) {
      snprintf(err, errcap, "Unsupported link (use http://, https://, webdav:// or davs://)");
      return -1;
    }
    strlcpy_cf(out->url, link, sizeof out->url);
    rc = probe_into(out, err, errcap);
    if (!rc && is_html(out)) {
      snprintf(err, errcap, "The link returned a web page, not a file.");
      rc = -1;
    }
  }
  if (!rc && !out->name[0]) strlcpy_cf(out->name, "download.bin", sizeof out->name);
  return rc;
}
