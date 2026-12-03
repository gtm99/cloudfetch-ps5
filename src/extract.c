/* Streaming archive extraction with libarchive (zip/zip64, 7z, rar, rar5, tar).
 * Data goes from libarchive's block reader straight to disk; no whole-file buffers. */
#include "extract.h"
#include "log.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include <archive.h>
#include <archive_entry.h>

/* ---------------------------------------------------------------- naming */
static int all_digits(const char *s, size_t n) {
  if (!n) return 0;
  for (size_t i = 0; i < n; i++)
    if (!isdigit((unsigned char)s[i])) return 0;
  return 1;
}

static archive_kind_t kind_of_ext(const char *ext) {
  if (!strcasecmp(ext, "zip")) return AK_ZIP;
  if (!strcasecmp(ext, "7z")) return AK_7Z;
  if (!strcasecmp(ext, "rar")) return AK_RAR;
  if (!strcasecmp(ext, "tar") || !strcasecmp(ext, "tgz") || !strcasecmp(ext, "txz")) return AK_TAR;
  return AK_NONE;
}

void archive_classify(const char *name, archive_info_t *ai) {
  memset(ai, 0, sizeof *ai);
  char n[CF_NAME_MAX];
  strlcpy_cf(n, name, sizeof n);
  char *dot = strrchr(n, '.');
  if (!dot) return;
  char *ext = dot + 1;
  size_t el = strlen(ext);

  /* name.zip.001 / name.7z.001 / name.rar.001 */
  if (el >= 3 && all_digits(ext, el)) {
    *dot = 0;
    char *d2 = strrchr(n, '.');
    if (d2 && kind_of_ext(d2 + 1) != AK_NONE) {
      ai->kind = kind_of_ext(d2 + 1);
      ai->is_volume = 1;
      ai->is_first = atoi(ext) == 1;
      *d2 = 0;
      strlcpy_cf(ai->base, n, sizeof ai->base);
    }
    return;
  }
  /* name.z01 (spanned zip part; the .zip is the last volume) */
  if (el == 3 && (ext[0] == 'z' || ext[0] == 'Z') && all_digits(ext + 1, 2)) {
    ai->kind = AK_ZIP;
    ai->is_volume = 1;
    ai->spanned_zip = 1;
    ai->is_first = 0;
    *dot = 0;
    strlcpy_cf(ai->base, n, sizeof ai->base);
    return;
  }
  /* name.r00 (old-style rar volume) */
  if (el == 3 && (ext[0] == 'r' || ext[0] == 'R') && all_digits(ext + 1, 2)) {
    ai->kind = AK_RAR;
    ai->is_volume = 1;
    ai->is_first = 0;
    *dot = 0;
    strlcpy_cf(ai->base, n, sizeof ai->base);
    return;
  }
  /* .tar.gz / .tar.xz / .tar.zst */
  if (!strcasecmp(ext, "gz") || !strcasecmp(ext, "xz") || !strcasecmp(ext, "zst") || !strcasecmp(ext, "bz2")) {
    *dot = 0;
    char *d2 = strrchr(n, '.');
    if (d2 && !strcasecmp(d2 + 1, "tar")) {
      ai->kind = AK_TAR;
      ai->is_first = 1;
      *d2 = 0;
      strlcpy_cf(ai->base, n, sizeof ai->base);
    }
    return;
  }
  archive_kind_t k = kind_of_ext(ext);
  if (k == AK_NONE) return;
  ai->kind = k;
  ai->is_first = 1;
  *dot = 0;
  /* name.part1.rar / name.part01.rar */
  if (k == AK_RAR) {
    char *d2 = strrchr(n, '.');
    if (d2 && !strncasecmp(d2 + 1, "part", 4) && all_digits(d2 + 5, strlen(d2 + 5))) {
      ai->is_volume = 1;
      ai->is_first = atoi(d2 + 5) == 1;
      *d2 = 0;
    }
  }
  strlcpy_cf(ai->base, n, sizeof ai->base);
}

static int add_vol(char ***v, int *n, const char *p) {
  char **nv = realloc(*v, sizeof(char *) * (size_t)(*n + 1));
  if (!nv) return -1;
  *v = nv;
  nv[*n] = strdup(p);
  if (!nv[*n]) return -1;
  (*n)++;
  return 0;
}

void archive_free_volumes(char **v, int n) {
  for (int i = 0; i < n; i++) free(v[i]);
  free(v);
}

/* Find an existing file named exactly `name` in dir, ignoring case. */
static int find_ci(const char *dir, const char *name, char *out, size_t cap) {
  char p[CF_PATH_MAX];
  path_join(p, sizeof p, dir, name);
  if (is_regular(p)) {
    strlcpy_cf(out, p, cap);
    return 1;
  }
  DIR *d = opendir(dir);
  if (!d) return 0;
  struct dirent *e;
  int found = 0;
  while ((e = readdir(d))) {
    if (!strcasecmp(e->d_name, name)) {
      path_join(out, cap, dir, e->d_name);
      found = is_regular(out);
      if (found) break;
    }
  }
  closedir(d);
  return found;
}

int archive_collect_volumes(const char *first_path, char ***out, char *err, size_t errcap) {
  char dir[CF_PATH_MAX], name[CF_NAME_MAX], cand[CF_PATH_MAX], fname[CF_NAME_MAX + 16];
  path_dirname(first_path, dir, sizeof dir);
  strlcpy_cf(name, path_basename(first_path), sizeof name);
  archive_info_t ai;
  archive_classify(name, &ai);
  char **v = NULL;
  int n = 0;
  *out = NULL;

  if (!ai.is_volume) {
    /* A plain .zip may still be the last volume of a .z01 set. */
    if (ai.kind == AK_ZIP) {
      snprintf(fname, sizeof fname, "%s.z01", ai.base);
      if (find_ci(dir, fname, cand, sizeof cand)) {
        for (int i = 1; i < 1000; i++) {
          snprintf(fname, sizeof fname, "%s.z%02d", ai.base, i);
          if (!find_ci(dir, fname, cand, sizeof cand)) break;
          add_vol(&v, &n, cand);
        }
        add_vol(&v, &n, first_path);
        *out = v;
        return n;
      }
    }
    /* Old-style rar: name.rar, name.r00, name.r01 ... */
    if (ai.kind == AK_RAR) {
      add_vol(&v, &n, first_path);
      for (int i = 0; i < 1000; i++) {
        snprintf(fname, sizeof fname, "%s.r%02d", ai.base, i);
        if (!find_ci(dir, fname, cand, sizeof cand)) break;
        add_vol(&v, &n, cand);
      }
      *out = v;
      return n;
    }
    add_vol(&v, &n, first_path);
    *out = v;
    return n;
  }

  const char *dot = strrchr(name, '.');
  if (ai.spanned_zip || (ai.kind == AK_RAR && dot && (dot[1] == 'r' || dot[1] == 'R') && isdigit((unsigned char)dot[2]))) {
    /* Caller passed a middle volume; find the real first one. */
    snprintf(fname, sizeof fname, "%s.%s", ai.base, ai.spanned_zip ? "zip" : "rar");
    if (!find_ci(dir, fname, cand, sizeof cand)) {
      snprintf(err, errcap, "Missing %s (the last part of the split archive)", fname);
      return -1;
    }
    return archive_collect_volumes(cand, out, err, errcap);
  }

  /* Numbered: base.ext.001.. or base.partN.rar */
  int is_part_rar = ai.kind == AK_RAR && strcasestr(name, ".part") && str_endswith_ci(name, ".rar");
  int width = 0;
  if (is_part_rar) {
    const char *pp = strcasestr(name, ".part") + 5;
    width = (int)strspn(pp, "0123456789");
  } else {
    width = (int)strlen(dot + 1);
  }
  const char *ext = ai.kind == AK_ZIP ? "zip" : ai.kind == AK_7Z ? "7z" : ai.kind == AK_RAR ? "rar" : "tar";
  for (int i = 1; i < 10000; i++) {
    if (is_part_rar)
      snprintf(fname, sizeof fname, "%s.part%0*d.rar", ai.base, width, i);
    else
      snprintf(fname, sizeof fname, "%s.%s.%0*d", ai.base, ext, width, i);
    if (!find_ci(dir, fname, cand, sizeof cand)) {
      if (i == 1) {
        snprintf(err, errcap, "Missing first part %s", fname);
        archive_free_volumes(v, n);
        return -1;
      }
      break;
    }
    add_vol(&v, &n, cand);
  }
  *out = v;
  return n;
}

/* ---------------------------------------------------------------- extraction */
static int clean_entry_path(const char *in, char *out, size_t cap) {
  char tmp[CF_PATH_MAX];
  strlcpy_cf(tmp, in, sizeof tmp);
  for (char *p = tmp; *p; p++)
    if (*p == '\\') *p = '/';
  char *s = tmp;
  while (*s == '/' || (s[0] == '.' && s[1] == '/')) s += (*s == '/') ? 1 : 2;
  /* drive letters (C:/...) from Windows-made archives */
  if (isalpha((unsigned char)s[0]) && s[1] == ':') s += 2;
  while (*s == '/') s++;
  size_t n = strlen(s);
  while (n && s[n - 1] == '/') s[--n] = 0;
  if (!n) return 0;
  /* collapse "a//b" and "a/./b" */
  char outb[CF_PATH_MAX];
  size_t o = 0;
  char *save = NULL;
  for (char *tok = strtok_r(s, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
    if (!strcmp(tok, ".")) continue;
    if (!strcmp(tok, "..")) return 0;
    size_t tl = strlen(tok);
    if (o + tl + 2 >= sizeof outb) return 0;
    if (o) outb[o++] = '/';
    memcpy(outb + o, tok, tl);
    o += tl;
  }
  outb[o] = 0;
  if (!o) return 0;
  strlcpy_cf(out, outb, cap);
  return 1;
}

static void friendly_error(struct archive *a, const char *path, int have_password, char *err, size_t errcap) {
  const char *m = archive_error_string(a);
  if (!m) m = "unknown error";
  if (strcasestr(m, "passphrase") && strcasestr(m, "required"))
    snprintf(err, errcap, "This archive is password protected. Add the password and retry.");
  else if (strcasestr(m, "incorrect passphrase") || (have_password && strcasestr(m, "decryption")))
    snprintf(err, errcap, "Wrong archive password.");
  else if (strcasestr(m, "encrypt") && strcasestr(m, "not supported"))
    snprintf(err, errcap,
             "This archive uses encryption that libarchive cannot read (encrypted 7z and RAR are not supported). "
             "Re-pack it as zip with AES or without a password. (%s)",
             m);
  else
    snprintf(err, errcap, "%s%s%s", m, path ? " in " : "", path ? path : "");
}

int extract_run(const extract_opts_t *o, char *err, size_t errcap, int64_t *bytes_out, int *files_out) {
  int64_t total_in = 0;
  for (int i = 0; i < o->nvol; i++) {
    int64_t s = file_size(o->volumes[i]);
    if (s > 0) total_in += s;
  }
  if (mkdir_p(o->dest_dir, 0777) != 0) {
    snprintf(err, errcap, "Cannot create %s: %s", o->dest_dir, strerror(errno));
    return -1;
  }

  struct archive *a = archive_read_new();
  archive_read_support_filter_all(a);
  if (o->spanned_zip) {
    /* The concatenated .z01.. stream has per-disk offsets; read local headers in order. */
    archive_read_support_format_zip_streamable(a);
  } else {
    archive_read_support_format_zip_seekable(a);
    archive_read_support_format_7zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_format_tar(a);
  }
  if (o->password && o->password[0]) archive_read_add_passphrase(a, o->password);

  const char **names = calloc((size_t)o->nvol + 1, sizeof(char *));
  for (int i = 0; i < o->nvol; i++) names[i] = o->volumes[i];
  int r = archive_read_open_filenames(a, names, 1024 * 1024);
  if (r != ARCHIVE_OK) {
    friendly_error(a, NULL, o->password && o->password[0], err, errcap);
    archive_read_free(a);
    free(names);
    return -1;
  }

  size_t bufcap = 0;
  int64_t out_bytes = 0;
  int nfiles = 0, rc = 0, skipped_links = 0;
  int64_t last_report = 0;
  struct archive_entry *e;
  char rel[CF_PATH_MAX], full[CF_PATH_MAX];
  CF_UNUSED(bufcap);

  for (;;) {
    if ((o->cancel && *o->cancel) || g_cf_shutdown) {
      rc = 1;
      break;
    }
    r = archive_read_next_header(a, &e);
    if (r == ARCHIVE_EOF) break;
    if (r == ARCHIVE_WARN) LOGI("extract: warning: %s", archive_error_string(a));
    if (r < ARCHIVE_WARN) {
      friendly_error(a, NULL, o->password && o->password[0], err, errcap);
      rc = -1;
      break;
    }
    const char *ename = archive_entry_pathname_utf8(e);
    if (!ename) ename = archive_entry_pathname(e);
    if (!ename || !clean_entry_path(ename, rel, sizeof rel)) {
      LOGI("extract: skipping unsafe path %s", ename ? ename : "(null)");
      archive_read_data_skip(a);
      continue;
    }
    path_join(full, sizeof full, o->dest_dir, rel);
    mode_t type = archive_entry_filetype(e);
    if (type == AE_IFDIR) {
      if (mkdir_p(full, 0777) != 0) {
        snprintf(err, errcap, "Cannot create folder %s: %s", rel, strerror(errno));
        rc = -1;
        break;
      }
      if (o->mode) chmod(full, (mode_t)o->mode);
      continue;
    }
    if (type != AE_IFREG) {
      if (type == AE_IFLNK) skipped_links++;
      archive_read_data_skip(a);
      continue;
    }
    char parent[CF_PATH_MAX];
    path_dirname(full, parent, sizeof parent);
    if (mkdir_p(parent, 0777) != 0) {
      snprintf(err, errcap, "Cannot create folder for %s: %s", rel, strerror(errno));
      rc = -1;
      break;
    }
    if (archive_entry_is_encrypted(e) && !(o->password && o->password[0])) {
      snprintf(err, errcap, "This archive is password protected. Add the password and retry.");
      rc = -1;
      break;
    }
    int fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, o->mode ? (mode_t)o->mode : 0666);
    if (fd < 0) {
      snprintf(err, errcap, "Cannot create %s: %s", rel, strerror(errno));
      rc = -1;
      break;
    }
    const void *buf;
    size_t len;
    la_int64_t off;
    int64_t pos = 0;
    for (;;) {
      r = archive_read_data_block(a, &buf, &len, &off);
      if (r == ARCHIVE_EOF) break;
      if (r < ARCHIVE_WARN) {
        friendly_error(a, rel, o->password && o->password[0], err, errcap);
        rc = -1;
        break;
      }
      if (off != pos) {
        if (lseek(fd, off, SEEK_SET) < 0) {
          snprintf(err, errcap, "Seek failed in %s: %s", rel, strerror(errno));
          rc = -1;
          break;
        }
        pos = off;
      }
      const char *p = buf;
      size_t left = len;
      while (left) {
        ssize_t w = write(fd, p, left);
        if (w < 0) {
          if (errno == EINTR) continue;
          snprintf(err, errcap, "%s while writing %s", errno == ENOSPC ? "Disk full" : strerror(errno), rel);
          rc = -1;
          break;
        }
        p += w;
        left -= (size_t)w;
      }
      if (rc) break;
      pos += (int64_t)len;
      out_bytes += (int64_t)len;
      if ((o->cancel && *o->cancel) || g_cf_shutdown) {
        rc = 1;
        break;
      }
      int64_t t = now_ms();
      if (o->progress && t - last_report > 500) {
        last_report = t;
        double pct = total_in > 0 ? (double)archive_filter_bytes(a, -1) * 100.0 / (double)total_in : 0;
        if (pct > 99.9) pct = 99.9;
        o->progress(o->ctx, pct, out_bytes);
      }
    }
    /* Sparse tails: make sure the file has its full size. */
    if (!rc && archive_entry_size_is_set(e) && pos < archive_entry_size(e)) {
      if (ftruncate(fd, archive_entry_size(e)) != 0) LOGI("extract: ftruncate %s failed", rel);
    }
    if (close(fd) != 0 && !rc) {
      snprintf(err, errcap, "Closing %s failed: %s", rel, strerror(errno));
      rc = -1;
    }
    if (rc) {
      unlink(full);
      break;
    }
    if (o->mode) chmod(full, (mode_t)o->mode);
    nfiles++;
  }
  archive_read_free(a);
  free(names);
  if (skipped_links) LOGI("extract: skipped %d symbolic link(s)", skipped_links);
  if (o->progress && rc == 0) o->progress(o->ctx, 100.0, out_bytes);
  if (bytes_out) *bytes_out = out_bytes;
  if (files_out) *files_out = nfiles;
  if (rc == 0 && nfiles == 0) {
    snprintf(err, errcap, "The archive contained no files");
    return -1;
  }
  return rc;
}

/* ---------------------------------------------------------------- zip size precheck */
static uint32_t rd32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint64_t rd64(const unsigned char *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

int64_t zip_uncompressed_total(read_at_fn read_at, void *ctx, int64_t fsize) {
  if (fsize < 22) return -1;
  size_t tail = fsize < 65536 + 22 ? (size_t)fsize : 65536 + 22;
  unsigned char *buf = malloc(tail);
  if (!buf) return -1;
  if (read_at(ctx, fsize - (int64_t)tail, buf, tail) != (int64_t)tail) {
    free(buf);
    return -1;
  }
  int64_t eocd = -1;
  for (int64_t i = (int64_t)tail - 22; i >= 0; i--)
    if (rd32(buf + i) == 0x06054b50) {
      eocd = i;
      break;
    }
  if (eocd < 0) {
    free(buf);
    return -1;
  }
  uint64_t cd_size = rd32(buf + eocd + 12), cd_off = rd32(buf + eocd + 16), entries = rd16(buf + eocd + 10);
  if (rd16(buf + eocd + 4) != 0 && rd16(buf + eocd + 4) != 0xffff) {
    free(buf); /* multi-disk: offsets are per disk */
    return -1;
  }
  if (cd_off == 0xffffffffu || cd_size == 0xffffffffu || entries == 0xffff) {
    /* zip64 end of central directory locator sits right before the EOCD */
    if (eocd < 20 || rd32(buf + eocd - 20) != 0x07064b50) {
      free(buf);
      return -1;
    }
    uint64_t z64off = rd64(buf + eocd - 20 + 8);
    unsigned char z[56];
    if (read_at(ctx, (int64_t)z64off, z, sizeof z) != (int64_t)sizeof z || rd32(z) != 0x06064b50) {
      free(buf);
      return -1;
    }
    entries = rd64(z + 32);
    cd_size = rd64(z + 40);
    cd_off = rd64(z + 48);
  }
  free(buf);
  if (cd_size == 0 || cd_size > 256u * 1024 * 1024 || (int64_t)(cd_off + cd_size) > fsize) return -1;
  unsigned char *cd = malloc((size_t)cd_size);
  if (!cd) return -1;
  if (read_at(ctx, (int64_t)cd_off, cd, (size_t)cd_size) != (int64_t)cd_size) {
    free(cd);
    return -1;
  }
  int64_t total = 0;
  size_t p = 0;
  for (uint64_t i = 0; i < entries && p + 46 <= cd_size; i++) {
    if (rd32(cd + p) != 0x02014b50) break;
    uint64_t usize = rd32(cd + p + 24);
    uint16_t nlen = rd16(cd + p + 28), xlen = rd16(cd + p + 30), clen = rd16(cd + p + 32);
    if (usize == 0xffffffffu) {
      size_t x = p + 46 + nlen, xe = x + xlen;
      while (x + 4 <= xe && xe <= cd_size) {
        uint16_t id = rd16(cd + x), sz = rd16(cd + x + 2);
        if (id == 0x0001 && sz >= 8) {
          usize = rd64(cd + x + 4);
          break;
        }
        x += 4u + sz;
      }
    }
    total += (int64_t)usize;
    p += 46u + nlen + xlen + clen;
  }
  free(cd);
  return total;
}
