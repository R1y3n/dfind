/* ntfs.c - the "-table" engine for NTFS.
 *
 * NTFS keeps every file as a record in the $MFT, one contiguous-ish table
 * that also contains each file's name and its parent directory.  So the
 * whole volume can be listed by reading that one table front to back:
 * no directory walking, no FUSE round trips, no per-file seeks.
 *
 *   pass 1  the $MFT is cut into chunks; threads read and parse them in
 *           parallel.  Directories feed the directory table, every name
 *           that passes the filters becomes a candidate.
 *   pass 2  candidates are joined with the directory table (dirtab.c).
 *
 * Needs read access to the device (root).  A volume that was not cleanly
 * unmounted or is hibernated may show slightly stale metadata. */

#include "dfind.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <unistd.h>

#define ROOT_MFT 5
#define FIRST_USER_MFT 16 /* records below this are NTFS metafiles */

#define ATTR_STANDARD_INFORMATION 0x10
#define ATTR_ATTRIBUTE_LIST 0x20
#define ATTR_FILE_NAME 0x30
#define ATTR_DATA 0x80
#define ATTR_REPARSE_POINT 0xC0
#define ATTR_END 0xFFFFFFFFu

#define RECORD_IN_USE 0x0001
#define RECORD_IS_DIR 0x0002

#define NAME_DOS 2 /* the 8.3 alias: skipped */
#define REPARSE_SYMLINK 0xA000000Cu
#define REPARSE_MOUNT_POINT 0xA0000003u

#define MAX_NAMES 64 /* hard links per record that we report */
#define CHUNK_BYTES (4u << 20)
#define FIXUP_STRIDE 512

static inline uint16_t
le16 (const uint8_t *p)
{
  return (uint16_t) (p[0] | (p[1] << 8));
}
static inline uint32_t
le32 (const uint8_t *p)
{
  return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}
static inline uint64_t
le64 (const uint8_t *p)
{
  return le32 (p) | ((uint64_t) le32 (p + 4) << 32);
}

struct mft_extent {
  uint64_t offset; /* byte offset inside the $MFT data stream */
  uint64_t disk;   /* byte offset on the device               */
  uint64_t len;
};

struct ntfs_vol {
  int fd;
  const struct df_opts *o;
  int nthreads;
  unsigned cluster_size, record_size;
  uint64_t mft_size, total_records;
  struct mft_extent *ext;
  size_t next_ext, cap_ext;
  uint8_t *has_children; /* per record: some entry names it as parent */
  atomic_size_t next_chunk;
  size_t nchunks;
  size_t records_per_chunk;
};

struct ntfs_thread {
  struct ntfs_vol *v;
  uint8_t *buf;
  struct df_vec dirs;
  struct df_vec cands;
  struct df_arena names;
};

/* ---------------------------------------------------------------------- */
/* $MFT access                                                            */
/* ---------------------------------------------------------------------- */

static int
pread_full (int fd, void *buf, size_t n, uint64_t off)
{
  char *p = buf;
  while (n > 0)
    {
      ssize_t r = pread (fd, p, n, (off_t) off);
      if (r < 0 && errno == EINTR)
        continue;
      if (r <= 0)
        return -1;
      p += r;
      n -= (size_t) r;
      off += (uint64_t) r;
    }
  return 0;
}

/* Reads LEN bytes at OFFSET of the $MFT data stream (may span extents). */
static int
mft_read (const struct ntfs_vol *v, uint64_t offset, uint8_t *buf, size_t len)
{
  while (len > 0)
    {
      const struct mft_extent *e = NULL;
      for (size_t i = 0; i < v->next_ext; i++)
        if (offset >= v->ext[i].offset && offset < v->ext[i].offset + v->ext[i].len)
          {
            e = &v->ext[i];
            break;
          }
      if (!e)
        return -1;
      uint64_t within = offset - e->offset;
      size_t n = len < e->len - within ? len : (size_t) (e->len - within);
      if (pread_full (v->fd, buf, n, e->disk + within) != 0)
        return -1;
      buf += n;
      offset += n;
      len -= n;
    }
  return 0;
}

/* Undoes the update-sequence protection: the last two bytes of every
 * 512-byte block hold a check value, the real bytes are in the array. */
static int
apply_fixup (uint8_t *rec, unsigned record_size)
{
  unsigned usa_off = le16 (rec + 4);
  unsigned usa_cnt = le16 (rec + 6);
  if (usa_cnt < 2 || usa_off + usa_cnt * 2 > record_size
      || (usa_cnt - 1) * FIXUP_STRIDE > record_size)
    return -1;
  uint16_t usn = le16 (rec + usa_off);
  for (unsigned i = 1; i < usa_cnt; i++)
    {
      size_t pos = (size_t) i * FIXUP_STRIDE - 2;
      if (le16 (rec + pos) != usn)
        return -1; /* torn write: ignore this record */
      rec[pos] = rec[usa_off + 2 * i];
      rec[pos + 1] = rec[usa_off + 2 * i + 1];
    }
  return 0;
}

/* Decodes the mapping pairs of a non-resident attribute into extents. */
static int
add_runs (struct ntfs_vol *v, const uint8_t *attr, uint32_t attr_len, uint64_t start_vcn)
{
  unsigned off = le16 (attr + 32);
  if (off >= attr_len)
    return -1;
  const uint8_t *p = attr + off;
  const uint8_t *end = attr + attr_len;
  uint64_t vcn = start_vcn;
  int64_t lcn = 0;

  while (p < end && *p)
    {
      unsigned len_bytes = *p & 0xF;
      unsigned off_bytes = *p >> 4;
      p++;
      if (len_bytes == 0 || len_bytes > 8 || off_bytes > 8 || p + len_bytes + off_bytes > end)
        return -1;
      uint64_t len = 0;
      for (unsigned i = 0; i < len_bytes; i++)
        len |= (uint64_t) p[i] << (8 * i);
      p += len_bytes;
      if (off_bytes == 0)
        return -1; /* sparse run inside the MFT: not valid */
      int64_t delta = 0;
      for (unsigned i = 0; i < off_bytes; i++)
        delta |= (int64_t) ((uint64_t) p[i] << (8 * i));
      if (p[off_bytes - 1] & 0x80)
        delta |= (int64_t) (~0ull << (8 * off_bytes)); /* sign extend */
      p += off_bytes;
      lcn += delta;
      if (lcn < 0)
        return -1;

      if (v->next_ext == v->cap_ext)
        {
          v->cap_ext = v->cap_ext ? v->cap_ext * 2 : 16;
          v->ext = df_realloc (v->ext, v->cap_ext * sizeof *v->ext);
        }
      struct mft_extent *e = &v->ext[v->next_ext++];
      e->offset = vcn * v->cluster_size;
      e->disk = (uint64_t) lcn * v->cluster_size;
      e->len = len * v->cluster_size;
      vcn += len;
    }
  return 0;
}

/* Loads the geometry and the run list of the $MFT itself. */
static int
ntfs_open (struct ntfs_vol *v, const struct df_dev *dev)
{
  v->fd = open (dev->path, O_RDONLY | O_CLOEXEC);
  if (v->fd < 0)
    {
      df_warn ("cannot open %s: %s%s", dev->path, strerror (errno),
               errno == EACCES ? " (raw table mode needs root)" : "");
      return DF_UNSUPPORTED;
    }
  uint8_t boot[512];
  if (pread_full (v->fd, boot, sizeof boot, 0) != 0 || memcmp (boot + 3, "NTFS    ", 8) != 0)
    return DF_UNSUPPORTED;

  unsigned sector = le16 (boot + 11);
  unsigned spc = boot[13];
  if (spc > 0x80)
    spc = 1u << (256 - spc);
  if (sector == 0 || spc == 0)
    return DF_UNSUPPORTED;
  v->cluster_size = sector * spc;
  uint64_t mft_lcn = le64 (boot + 0x30);
  int8_t cpr = (int8_t) boot[0x40];
  v->record_size = cpr > 0 ? (unsigned) cpr * v->cluster_size : 1u << (-cpr);
  if (v->record_size < 512 || v->record_size > 65536)
    return DF_UNSUPPORTED;

  uint8_t *rec = df_malloc (v->record_size);
  if (pread_full (v->fd, rec, v->record_size, mft_lcn * v->cluster_size) != 0
      || memcmp (rec, "FILE", 4) != 0 || apply_fixup (rec, v->record_size) != 0)
    {
      free (rec);
      return DF_UNSUPPORTED;
    }

  int rc = DF_UNSUPPORTED;
  const uint8_t *attr_list = NULL;
  uint32_t attr_list_len = 0;
  for (uint32_t off = le16 (rec + 20); off + 8 <= v->record_size;)
    {
      uint32_t type = le32 (rec + off);
      uint32_t len = le32 (rec + off + 4);
      if (type == ATTR_END || len < 8 || off + len > v->record_size)
        break;
      const uint8_t *a = rec + off;
      if (type == ATTR_DATA && a[8] && a[9] == 0 && le64 (a + 16) == 0)
        {
          v->mft_size = le64 (a + 48);
          if (add_runs (v, a, len, 0) == 0 && v->next_ext > 0)
            rc = 0;
        }
      else if (type == ATTR_ATTRIBUTE_LIST && !a[8])
        {
          attr_list = rec + off + le16 (a + 20);
          attr_list_len = le32 (a + 16);
        }
      off += len;
    }

  /* A badly fragmented $MFT keeps the rest of its run list in extension
   * records named by the attribute list. */
  if (rc == 0 && attr_list && attr_list + attr_list_len <= rec + v->record_size)
    {
      uint8_t *ext_rec = df_malloc (v->record_size);
      for (uint32_t off = 0; off + 26 <= attr_list_len;)
        {
          const uint8_t *en = attr_list + off;
          unsigned rl = le16 (en + 4);
          if (rl < 26)
            break;
          uint64_t vcn = le64 (en + 8);
          uint64_t ref = le64 (en + 16) & 0xFFFFFFFFFFFFull;
          if (le32 (en) == ATTR_DATA && en[6] == 0 && vcn > 0 && ref != 0)
            {
              if (mft_read (v, ref * v->record_size, ext_rec, v->record_size) != 0
                  || memcmp (ext_rec, "FILE", 4) != 0 || apply_fixup (ext_rec, v->record_size) != 0)
                {
                  rc = DF_UNSUPPORTED;
                  break;
                }
              for (uint32_t ao = le16 (ext_rec + 20); ao + 8 <= v->record_size;)
                {
                  uint32_t t = le32 (ext_rec + ao);
                  uint32_t l = le32 (ext_rec + ao + 4);
                  if (t == ATTR_END || l < 8 || ao + l > v->record_size)
                    break;
                  const uint8_t *a = ext_rec + ao;
                  if (t == ATTR_DATA && a[8] && a[9] == 0 && le64 (a + 16) == vcn)
                    {
                      if (add_runs (v, a, l, vcn) != 0)
                        rc = DF_UNSUPPORTED;
                    }
                  ao += l;
                }
            }
          off += rl;
        }
      free (ext_rec);
    }
  free (rec);

  v->total_records = v->mft_size / v->record_size;
  return rc;
}

/* ---------------------------------------------------------------------- */
/* Record parsing                                                         */
/* ---------------------------------------------------------------------- */

static int64_t
ntfs_time (uint64_t t)
{
  const uint64_t epoch_diff = 116444736000000000ull; /* 1601 -> 1970, in 100 ns */
  if (t < epoch_diff)
    return 0;
  return (int64_t) ((t - epoch_diff) / 10000000ull);
}

/* UTF-16LE -> UTF-8.  Unpaired surrogates become U+FFFD. */
static size_t
utf16_to_utf8 (const uint8_t *s, unsigned chars, char *out)
{
  size_t o = 0;
  for (unsigned i = 0; i < chars; i++)
    {
      uint32_t c = le16 (s + 2 * i);
      if (c >= 0xD800 && c <= 0xDBFF && i + 1 < chars && le16 (s + 2 * i + 2) >= 0xDC00
          && le16 (s + 2 * i + 2) <= 0xDFFF)
        {
          c = 0x10000 + ((c - 0xD800) << 10) + (le16 (s + 2 * i + 2) - 0xDC00);
          i++;
        }
      else if (c >= 0xD800 && c <= 0xDFFF)
        c = 0xFFFD;

      if (c < 0x80)
        out[o++] = (char) c;
      else if (c < 0x800)
        {
          out[o++] = (char) (0xC0 | (c >> 6));
          out[o++] = (char) (0x80 | (c & 0x3F));
        }
      else if (c < 0x10000)
        {
          out[o++] = (char) (0xE0 | (c >> 12));
          out[o++] = (char) (0x80 | ((c >> 6) & 0x3F));
          out[o++] = (char) (0x80 | (c & 0x3F));
        }
      else
        {
          out[o++] = (char) (0xF0 | (c >> 18));
          out[o++] = (char) (0x80 | ((c >> 12) & 0x3F));
          out[o++] = (char) (0x80 | ((c >> 6) & 0x3F));
          out[o++] = (char) (0x80 | (c & 0x3F));
        }
    }
  return o;
}

/* Windows symlink / junction: the target is in the reparse data.  The "print
 * name" is the human readable form; fall back to the substitute name. */
static size_t
decode_reparse_target (const uint8_t *val, uint32_t vlen, uint32_t tag, char *out)
{
  unsigned hdr = tag == REPARSE_SYMLINK ? 20 : 16;
  if (vlen < hdr)
    return 0;
  unsigned sub_off = le16 (val + 8), sub_len = le16 (val + 10);
  unsigned prt_off = le16 (val + 12), prt_len = le16 (val + 14);
  unsigned off = prt_off, len = prt_len;
  if (len == 0)
    {
      off = sub_off;
      len = sub_len;
    }
  if (hdr + (uint64_t) off + len > vlen || len > 2 * 340)
    return 0;
  const uint8_t *s = val + hdr + off;
  unsigned chars = len / 2;
  if (prt_len == 0 && chars >= 4 && le16 (s) == '\\' && le16 (s + 2) == '?' && le16 (s + 4) == '?'
      && le16 (s + 6) == '\\')
    {
      s += 8;
      chars -= 4; /* strip the NT namespace prefix \??\ */
    }
  size_t n = utf16_to_utf8 (s, chars, out);
  out[n] = '\0';
  return n;
}

/* What we need from one MFT record. */
struct rec_info {
  uint16_t seq;
  int is_dir;
  int is_link;
  struct df_meta meta;
  int nnames;
  struct {
    const uint8_t *value; /* $FILE_NAME value */
  } names[MAX_NAMES];
  int have_data;
  uint64_t fn_size;
  int has_link;      /* is_link and the target was decoded */
  char link[1024];   /* symlink target (UTF-8)             */
};

static void
parse_record (const struct ntfs_vol *v, const uint8_t *rec, struct rec_info *r)
{
  memset (r, 0, sizeof *r);
  uint16_t flags = le16 (rec + 22);
  r->seq = le16 (rec + 16);
  r->is_dir = (flags & RECORD_IS_DIR) != 0;
  int have_std = 0;
  uint32_t reparse_tag = 0;
  int intx_link = 0;
  uint64_t fn_mt = 0, fn_ct = 0, fn_at = 0;

  for (uint32_t off = le16 (rec + 20); off + 8 <= v->record_size;)
    {
      uint32_t type = le32 (rec + off);
      uint32_t len = le32 (rec + off + 4);
      if (type == ATTR_END || len < 8 || off + len > v->record_size)
        break;
      const uint8_t *a = rec + off;
      int non_res = a[8];
      unsigned name_len = a[9];

      if (!non_res)
        {
          uint32_t vlen = le32 (a + 16);
          uint32_t voff = le16 (a + 20);
          const uint8_t *val = a + voff;
          int fits = voff + (uint64_t) vlen <= len;

          if (type == ATTR_STANDARD_INFORMATION && fits && vlen >= 32 && name_len == 0)
            {
              r->meta.mtime = ntfs_time (le64 (val + 8));
              r->meta.ctime = ntfs_time (le64 (val + 16));
              r->meta.atime = ntfs_time (le64 (val + 24));
              have_std = 1;
            }
          else if (type == ATTR_FILE_NAME && fits && vlen >= 66 && name_len == 0)
            {
              unsigned fn_len = val[64];
              unsigned ns = val[65];
              if (ns != NAME_DOS && vlen >= 66 + fn_len * 2u && r->nnames < MAX_NAMES)
                {
                  r->names[r->nnames++].value = val;
                  r->fn_size = le64 (val + 48);
                  fn_mt = le64 (val + 16);
                  fn_ct = le64 (val + 24);
                  fn_at = le64 (val + 32);
                }
            }
          else if (type == ATTR_DATA && name_len == 0 && !r->have_data)
            {
              r->meta.size = vlen;
              r->have_data = 1;
              /* ntfs-3g (and Interix) store a symlink as a file whose data
               * is "IntxLNK\1" followed by the UTF-16 target. */
              if (fits && vlen >= 10 && memcmp (val, "IntxLNK\1", 8) == 0 && vlen - 8 <= 2 * 340)
                {
                  size_t n = utf16_to_utf8 (val + 8, (vlen - 8) / 2, r->link);
                  r->link[n] = '\0';
                  r->has_link = 1;
                  r->meta.size = n;
                  intx_link = 1;
                }
            }
          else if (type == ATTR_REPARSE_POINT && fits && vlen >= 8)
            {
              reparse_tag = le32 (val);
              if (reparse_tag == REPARSE_SYMLINK || reparse_tag == REPARSE_MOUNT_POINT)
                {
                  size_t n = decode_reparse_target (val, vlen, reparse_tag, r->link);
                  r->has_link = n > 0;
                }
            }
        }
      else if (type == ATTR_DATA && name_len == 0 && !r->have_data && le64 (a + 16) == 0)
        {
          r->meta.size = le64 (a + 48);
          r->have_data = 1;
        }
      off += len;
    }

  if (!have_std)
    {
      r->meta.mtime = ntfs_time (fn_mt);
      r->meta.ctime = ntfs_time (fn_ct);
      r->meta.atime = ntfs_time (fn_at);
    }
  r->is_link = intx_link || reparse_tag == REPARSE_SYMLINK || reparse_tag == REPARSE_MOUNT_POINT;
  if (r->is_link)
    {
      r->meta.mode = S_IFLNK | 0777;
      r->is_dir = 0;
    }
  else if (r->is_dir)
    r->meta.mode = S_IFDIR | 0755;
  else
    r->meta.mode = S_IFREG | 0644;
  if (r->is_dir)
    r->meta.size = 0;
  else if (r->is_link && r->has_link)
    r->meta.size = strlen (r->link);
  else if (!r->have_data)
    r->meta.size = r->fn_size;
}

static void
handle_record (struct ntfs_thread *t, uint8_t *rec, uint64_t mft_no)
{
  struct ntfs_vol *v = t->v;
  const struct df_opts *o = v->o;

  if (memcmp (rec, "FILE", 4) != 0)
    return;
  uint16_t flags = le16 (rec + 22);
  if (!(flags & RECORD_IN_USE) || le64 (rec + 32) != 0)
    return; /* free, or an extension record of another file */
  if (mft_no < FIRST_USER_MFT)
    return; /* metafiles ($MFT, $Bitmap, the root, ...) are not listed */
  if (apply_fixup (rec, v->record_size) != 0)
    return;

  struct rec_info r;
  parse_record (v, rec, &r);
  if (r.nnames == 0)
    return;

  char type = df_type_of_mode (r.meta.mode);
  int want_type = !o->type || o->type == type;
  int meta_ok = 1;
  if (want_type && o->need_meta_filter)
    meta_ok = df_meta_ok (o, &r.meta);
  int link_ok = !o->need_link_filter || (r.is_link && r.has_link && df_link_ok (o, r.link, strlen (r.link)));
  int candidate_ok = want_type && meta_ok && link_ok;
  const char *link_copy = NULL;
  const struct df_meta *meta_ptr = NULL;

  char name[1024];
  for (int i = 0; i < r.nnames; i++)
    {
      const uint8_t *val = r.names[i].value;
      uint64_t pref = le64 (val);
      uint64_t parent = pref & 0xFFFFFFFFFFFFull;
      uint16_t parent_seq = (uint16_t) (pref >> 48);
      unsigned fn_len = val[64];
      size_t nlen = utf16_to_utf8 (val + 66, fn_len, name);

      if (parent < v->total_records)
        v->has_children[parent] = 1;

      int cand = candidate_ok && df_name_ok (o, name, nlen);
      if (!r.is_dir && !cand)
        continue;

      const char *copy = df_arena_copy (&t->names, name, nlen);
      if (r.is_dir)
        {
          struct df_dirrec *d = df_vec_push (&t->dirs);
          d->ino = mft_no;
          d->parent = parent;
          d->name = copy;
          d->name_len = (uint32_t) nlen;
          d->seq = r.seq;
          d->parent_seq = parent_seq;
        }
      if (cand)
        {
          if (o->need_meta_out && !meta_ptr)
            {
              struct df_meta *m = df_arena_alloc (&t->names, sizeof *m);
              *m = r.meta;
              meta_ptr = m;
            }
          if (r.is_link && r.has_link && !link_copy && o->need_meta_out)
            link_copy = df_arena_copy (&t->names, r.link, strlen (r.link));
          struct df_cand *c = df_vec_push (&t->cands);
          c->link = link_copy;
          c->ino = mft_no;
          c->parent = parent;
          c->name = copy;
          c->name_len = (uint32_t) nlen;
          c->type = type;
          c->meta = meta_ptr;
        }
    }
}

static void *
pass1_worker (void *arg)
{
  struct ntfs_thread *t = arg;
  struct ntfs_vol *v = t->v;
  for (;;)
    {
      size_t chunk = atomic_fetch_add (&v->next_chunk, 1);
      if (chunk >= v->nchunks)
        break;
      uint64_t first = (uint64_t) chunk * v->records_per_chunk;
      uint64_t count = v->total_records - first;
      if (count > v->records_per_chunk)
        count = v->records_per_chunk;
      if (mft_read (v, first * v->record_size, t->buf, (size_t) (count * v->record_size)) != 0)
        {
          df_warn ("read error in $MFT near record %llu", (unsigned long long) first);
          continue;
        }
      for (uint64_t i = 0; i < count; i++)
        handle_record (t, t->buf + i * v->record_size, first + i);
    }
  return NULL;
}

/* ---------------------------------------------------------------------- */
/* Pass 2 callbacks                                                       */
/* ---------------------------------------------------------------------- */

static int
final_dir_empty (void *ctx, uint64_t ino)
{
  const struct ntfs_vol *v = ctx;
  return ino >= v->total_records || !v->has_children[ino];
}

static int
final_meta (void *ctx, const struct df_cand *c, struct df_meta *m, char *link, size_t cap)
{
  (void) ctx, (void) c, (void) m, (void) link, (void) cap;
  return -1; /* every candidate carries its metadata */
}

/* The search root: needs its own record for times. */
static void
emit_root (struct ntfs_vol *v, struct df_sink *sink, const char *display_root, uint64_t root_ino)
{
  const struct df_opts *o = v->o;
  if (!df_depth_out_ok (o, 0) || (o->type && o->type != 'd') || o->need_link_filter)
    return;
  size_t blen;
  const char *base = df_basename (display_root, strlen (display_root), &blen);
  if (!df_name_ok (o, base, blen))
    return;
  if (o->need_path && !df_path_ok (o, display_root, strlen (display_root)))
    return;

  struct df_entry e = { .path = display_root, .path_len = strlen (display_root), .ino = root_ino };
  e.m.mode = S_IFDIR | 0755;
  uint8_t *rec = df_malloc (v->record_size);
  if (mft_read (v, root_ino * v->record_size, rec, v->record_size) == 0 && memcmp (rec, "FILE", 4) == 0
      && apply_fixup (rec, v->record_size) == 0)
    {
      struct rec_info r;
      parse_record (v, rec, &r);
      e.m = r.meta;
      e.m.mode = S_IFDIR | 0755;
    }
  free (rec);
  e.dir_empty = final_dir_empty (v, root_ino);

  if (o->need_meta_filter && !df_meta_ok (o, &e.m))
    return;
  if (o->empty_only && !e.dir_empty)
    return;
  struct df_out out;
  df_out_init (&out, sink);
  df_out_entry (&out, &e);
  df_out_free (&out);
}

/* ---------------------------------------------------------------------- */
/* Entry point                                                            */
/* ---------------------------------------------------------------------- */

int
df_ntfs_run (const struct df_opts *o, const struct df_dev *dev, struct df_sink *sink)
{
  struct ntfs_vol v;
  memset (&v, 0, sizeof v);
  v.o = o;
  int rc = ntfs_open (&v, dev);
  if (rc != 0)
    {
      if (rc == DF_UNSUPPORTED)
        df_warn ("%s: cannot read the NTFS $MFT", dev->path);
      return rc;
    }

  v.nthreads = df_io_threads (dev, o->threads);
  v.has_children = df_calloc (v.total_records + 1, 1);
  v.records_per_chunk = CHUNK_BYTES / v.record_size;
  v.nchunks = (size_t) ((v.total_records + v.records_per_chunk - 1) / v.records_per_chunk);

  struct ntfs_thread *th = df_calloc ((size_t) v.nthreads, sizeof *th);
  for (int i = 0; i < v.nthreads; i++)
    {
      th[i].v = &v;
      th[i].buf = df_malloc ((size_t) v.records_per_chunk * v.record_size);
      df_vec_init (&th[i].dirs, sizeof (struct df_dirrec));
      df_vec_init (&th[i].cands, sizeof (struct df_cand));
    }

  if (o->progress)
    fprintf (stderr, "dfind: ntfs: reading %llu MFT records with %d threads\n",
             (unsigned long long) v.total_records, v.nthreads);
  atomic_init (&v.next_chunk, 0);
  df_parallel (v.nthreads, pass1_worker, th, sizeof *th);
  for (int i = 0; i < v.nthreads; i++)
    free (th[i].buf);

  struct df_vec *dir_vecs = df_calloc ((size_t) v.nthreads, sizeof *dir_vecs);
  struct df_vec *cand_vecs = df_calloc ((size_t) v.nthreads, sizeof *cand_vecs);
  for (int i = 0; i < v.nthreads; i++)
    {
      dir_vecs[i] = th[i].dirs;
      cand_vecs[i] = th[i].cands;
    }
  struct df_dirtab tab;
  df_dirtab_build (&tab, dir_vecs, (size_t) v.nthreads);

  uint64_t root_ino = ROOT_MFT;
  char *rel = df_strdup (dev->rel);
  for (char *save = NULL, *comp = strtok_r (rel, "/", &save); comp; comp = strtok_r (NULL, "/", &save))
    {
      const struct df_dirrec *d = df_dirtab_find_child (&tab, root_ino, comp, strlen (comp));
      if (!d)
        {
          df_warn ("'%s' not found in the NTFS volume on %s", dev->rel, dev->path);
          free (rel);
          return 1;
        }
      root_ino = d->ino;
    }
  free (rel);

  emit_root (&v, sink, o->target, root_ino);
  struct df_final_ops ops = { .ctx = &v, .dir_empty = final_dir_empty, .meta = final_meta };
  df_emit_candidates (o, sink, &tab, root_ino, o->target, cand_vecs, (size_t) v.nthreads, &ops,
                      v.nthreads);
  return 0;
}
