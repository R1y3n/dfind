/* index.c - the on-disk index behind --cache.
 *
 * Building: an engine runs once with every filter off and emits every entry
 * (with full metadata) into an index file.  Querying: the file is mapped
 * and scanned linearly; the cheap tests (depth, type, basename) run on the
 * record header before anything else is touched, so even multi-million
 * entry indexes answer in a fraction of a second.
 *
 * File layout:   "DFIDX003"  u32 root_len  u32 reserved  root bytes (padded to 8)
 *                then records (struct index_rec + path + NUL + link + NUL). */

#include "dfind.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#define INDEX_MAGIC "DFIDX003"

/* Must match output.c. */
struct index_rec {
  uint32_t rec_len, depth, mode, uid, gid, path_len, link_len, flags;
  uint64_t ino, size;
  int64_t atime, mtime, ctime;
};

int
df_index_begin (struct df_sink *sink, const char *root)
{
  size_t n = strlen (root);
  size_t padded = (n + 7) & ~(size_t) 7;
  char *hdr = df_calloc (1, 16 + padded);
  memcpy (hdr, INDEX_MAGIC, 8);
  uint32_t root_len = (uint32_t) n;
  memcpy (hdr + 8, &root_len, 4);
  memcpy (hdr + 16, root, n);
  size_t left = 16 + padded;
  const char *p = hdr;
  while (left > 0)
    {
      ssize_t w = write (sink->fd, p, left);
      if (w < 0)
        {
          if (errno == EINTR)
            continue;
          free (hdr);
          return -1;
        }
      p += w;
      left -= (size_t) w;
    }
  free (hdr);
  return 0;
}

/* Maps FILE; returns the base pointer and sets *size, *first (offset of the
 * first record) when the file is a valid index for ROOT (ROOT may be NULL). */
static const char *
map_index (const char *file, const char *root, size_t *size, size_t *first)
{
  int fd = open (file, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return NULL;
  struct stat st;
  if (fstat (fd, &st) != 0 || st.st_size < 16)
    {
      close (fd);
      return NULL;
    }
  void *base = mmap (NULL, (size_t) st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close (fd);
  if (base == MAP_FAILED)
    return NULL;
  const char *p = base;
  uint32_t root_len;
  memcpy (&root_len, p + 8, 4);
  size_t padded = ((size_t) root_len + 7) & ~(size_t) 7;
  int ok = memcmp (p, INDEX_MAGIC, 8) == 0 && 16 + padded <= (size_t) st.st_size;
  if (ok && root)
    ok = strlen (root) == root_len && memcmp (p + 16, root, root_len) == 0;
  if (!ok)
    {
      munmap (base, (size_t) st.st_size);
      return NULL;
    }
  *size = (size_t) st.st_size;
  *first = 16 + padded;
  return base;
}

int
df_index_usable (const char *file, const char *root)
{
  size_t size, first;
  const char *base = map_index (file, root, &size, &first);
  if (!base)
    return 0;
  munmap ((void *) base, size);
  return 1;
}

int
df_index_query (const char *file, const struct df_opts *o, struct df_sink *sink)
{
  size_t size, first;
  const char *base = map_index (file, NULL, &size, &first);
  if (!base)
    {
      df_warn ("'%s' is not a valid dfind index", file);
      return 1;
    }
  madvise ((void *) base, size, MADV_SEQUENTIAL);

  struct df_out out;
  df_out_init (&out, sink);

  size_t off = first;
  while (off + sizeof (struct index_rec) <= size)
    {
      struct index_rec r;
      memcpy (&r, base + off, sizeof r);
      if (r.rec_len < sizeof r || off + r.rec_len > size)
        break;
      const char *path = base + off + sizeof r;
      const char *link = path + r.path_len + 1;
      off += r.rec_len;

      /* Cheapest tests first, all on data already in the header or path. */
      if (!df_depth_out_ok (o, r.depth))
        continue;
      char type = df_type_of_mode (r.mode);
      if (o->type && o->type != type)
        continue;
      size_t blen;
      const char *bname = df_basename (path, r.path_len, &blen);
      if (!df_name_ok (o, bname, blen))
        continue;
      if (o->need_path && !df_path_ok (o, path, r.path_len))
        continue;

      struct df_meta m = { .mode = r.mode, .uid = r.uid, .gid = r.gid, .size = r.size,
                           .atime = r.atime, .mtime = r.mtime, .ctime = r.ctime };
      if (o->need_meta_filter && !df_meta_ok (o, &m))
        continue;
      if (o->empty_only && S_ISDIR (r.mode) && !(r.flags & 1))
        continue;
      if (o->need_link_filter)
        {
          if (!S_ISLNK (r.mode) || !df_link_ok (o, link, r.link_len))
            continue;
        }

      if (sink->fmt == DF_TEXT)
        {
          df_buf_put (&out.buf, path, r.path_len);
          df_buf_putc (&out.buf, sink->eol);
          if (out.buf.len >= (1u << 17))
            df_out_flush (&out);
        }
      else
        {
          struct df_entry e = { .path = path, .path_len = r.path_len, .ino = r.ino, .m = m,
                                .link = r.link_len ? link : NULL, .link_len = r.link_len,
                                .depth = r.depth };
          df_out_entry (&out, &e);
        }
    }

  df_out_free (&out);
  munmap ((void *) base, size);
  return 0;
}
