/* output.c - thread-safe buffered output.
 *
 * Each worker thread owns a df_out and formats lines into a private buffer.
 * When the buffer is large it is written to the sink with a single write(2)
 * under a lock, so lines from different threads never interleave and the
 * output cost is a few syscalls per megabyte, not per line. */

#include "dfind.h"

#include <errno.h>
#include <unistd.h>

#define FLUSH_THRESHOLD (1u << 17)

void
df_sink_init (struct df_sink *s, int fd, enum df_format fmt, int print0)
{
  s->fd = fd;
  s->fmt = fmt;
  s->eol = print0 ? '\0' : '\n';
  pthread_mutex_init (&s->lock, NULL);
}

void
df_out_init (struct df_out *o, struct df_sink *s)
{
  o->sink = s;
  memset (&o->buf, 0, sizeof o->buf);
  df_buf_grow (&o->buf, FLUSH_THRESHOLD + 8192);
}

void
df_out_free (struct df_out *o)
{
  df_out_flush (o);
  df_buf_free (&o->buf);
}

static void
write_all (int fd, const char *p, size_t n)
{
  while (n > 0)
    {
      ssize_t w = write (fd, p, n);
      if (w < 0)
        {
          if (errno == EINTR)
            continue;
          /* EPIPE normally arrives as SIGPIPE; anything else is fatal. */
          _exit (errno == EPIPE ? 0 : 1);
        }
      p += w;
      n -= (size_t) w;
    }
}

void
df_out_flush (struct df_out *o)
{
  if (o->buf.len == 0)
    return;
  pthread_mutex_lock (&o->sink->lock);
  write_all (o->sink->fd, o->buf.data, o->buf.len);
  pthread_mutex_unlock (&o->sink->lock);
  o->buf.len = 0;
}

static inline void
maybe_flush (struct df_out *o)
{
  if (o->buf.len >= FLUSH_THRESHOLD)
    df_out_flush (o);
}

void
df_out_path (struct df_out *o, const char *dir, size_t dir_len, const char *name, size_t name_len)
{
  struct df_buf *b = &o->buf;
  df_buf_put (b, dir, dir_len);
  if (dir_len == 0 || dir[dir_len - 1] != '/')
    df_buf_putc (b, '/');
  df_buf_put (b, name, name_len);
  df_buf_putc (b, o->sink->eol);
  maybe_flush (o);
}

/* ---------------------------------------------------------------------- */
/* Formatted entries                                                      */
/* ---------------------------------------------------------------------- */

static void
put_octal4 (struct df_buf *b, uint32_t mode)
{
  mode &= 07777;
  char t[4] = { (char) ('0' + ((mode >> 9) & 7)), (char) ('0' + ((mode >> 6) & 7)),
                (char) ('0' + ((mode >> 3) & 7)), (char) ('0' + (mode & 7)) };
  df_buf_put (b, t, 4);
}

static void
put_json_string (struct df_buf *b, const char *s, size_t n)
{
  static const char hex[] = "0123456789abcdef";
  df_buf_putc (b, '"');
  for (size_t i = 0; i < n; i++)
    {
      unsigned char c = (unsigned char) s[i];
      if (c == '"' || c == '\\')
        {
          df_buf_putc (b, '\\');
          df_buf_putc (b, (char) c);
        }
      else if (c < 0x20)
        {
          df_buf_put (b, "\\u00", 4);
          df_buf_putc (b, hex[c >> 4]);
          df_buf_putc (b, hex[c & 15]);
        }
      else
        df_buf_putc (b, (char) c);
    }
  df_buf_putc (b, '"');
}

static void
put_csv_field (struct df_buf *b, const char *s, size_t n)
{
  int quote = 0;
  for (size_t i = 0; i < n; i++)
    if (s[i] == ',' || s[i] == '"' || s[i] == '\n')
      quote = 1;
  if (!quote)
    {
      df_buf_put (b, s, n);
      return;
    }
  df_buf_putc (b, '"');
  for (size_t i = 0; i < n; i++)
    {
      if (s[i] == '"')
        df_buf_putc (b, '"');
      df_buf_putc (b, s[i]);
    }
  df_buf_putc (b, '"');
}

/* Fixed header of one index record; the path and link text follow it. */
struct index_rec {
  uint32_t rec_len; /* header + path + NUL + link + NUL, padded to 8 */
  uint32_t depth;
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;
  uint32_t path_len;
  uint32_t link_len;
  uint32_t flags; /* bit 0: empty directory */
  uint64_t ino;
  uint64_t size;
  int64_t atime;
  int64_t mtime;
  int64_t ctime;
};
_Static_assert (sizeof (struct index_rec) == 72, "index record layout");

static void
put_index_record (struct df_buf *b, const struct df_entry *e)
{
  size_t link_len = e->link ? e->link_len : 0;
  size_t total = sizeof (struct index_rec) + e->path_len + 1 + link_len + 1;
  size_t padded = (total + 7) & ~(size_t) 7;
  struct index_rec r = {
    .rec_len = (uint32_t) padded,
    .depth = (uint32_t) e->depth,
    .mode = e->m.mode,
    .uid = e->m.uid,
    .gid = e->m.gid,
    .path_len = (uint32_t) e->path_len,
    .link_len = (uint32_t) link_len,
    .flags = e->dir_empty ? 1u : 0u,
    .ino = e->ino,
    .size = e->m.size,
    .atime = e->m.atime,
    .mtime = e->m.mtime,
    .ctime = e->m.ctime,
  };
  df_buf_grow (b, padded);
  char *p = b->data + b->len;
  memcpy (p, &r, sizeof r);
  p += sizeof r;
  memcpy (p, e->path, e->path_len);
  p += e->path_len;
  *p++ = '\0';
  if (link_len)
    memcpy (p, e->link, link_len);
  p += link_len;
  *p++ = '\0';
  memset (p, 0, padded - total);
  b->len += padded;
}

void
df_out_entry (struct df_out *o, const struct df_entry *e)
{
  struct df_buf *b = &o->buf;
  switch (o->sink->fmt)
    {
    case DF_NDJSON:
      df_buf_put (b, "{\"path\":", 8);
      put_json_string (b, e->path, e->path_len);
      df_buf_put (b, ",\"ino\":", 7);
      df_buf_put_u64 (b, e->ino);
      df_buf_put (b, ",\"mode\":\"", 9);
      put_octal4 (b, e->m.mode);
      df_buf_put (b, "\",\"size\":", 9);
      df_buf_put_u64 (b, e->m.size);
      df_buf_put (b, ",\"atime\":", 9);
      df_buf_put_i64 (b, e->m.atime);
      df_buf_put (b, ",\"mtime\":", 9);
      df_buf_put_i64 (b, e->m.mtime);
      df_buf_put (b, ",\"ctime\":", 9);
      df_buf_put_i64 (b, e->m.ctime);
      df_buf_put (b, ",\"uid\":", 7);
      df_buf_put_u64 (b, e->m.uid);
      df_buf_put (b, ",\"gid\":", 7);
      df_buf_put_u64 (b, e->m.gid);
      if (e->link && e->link_len)
        {
          df_buf_put (b, ",\"symlink_target\":", 18);
          put_json_string (b, e->link, e->link_len);
        }
      df_buf_put (b, "}\n", 2);
      break;

    case DF_CSV:
      put_csv_field (b, e->path, e->path_len);
      df_buf_putc (b, ',');
      df_buf_put_u64 (b, e->ino);
      df_buf_putc (b, ',');
      put_octal4 (b, e->m.mode);
      df_buf_putc (b, ',');
      df_buf_put_u64 (b, e->m.size);
      df_buf_putc (b, ',');
      df_buf_put_i64 (b, e->m.atime);
      df_buf_putc (b, ',');
      df_buf_put_i64 (b, e->m.mtime);
      df_buf_putc (b, ',');
      df_buf_put_i64 (b, e->m.ctime);
      df_buf_putc (b, ',');
      df_buf_put_u64 (b, e->m.uid);
      df_buf_putc (b, ',');
      df_buf_put_u64 (b, e->m.gid);
      df_buf_putc (b, ',');
      if (e->link)
        put_csv_field (b, e->link, e->link_len);
      df_buf_putc (b, '\n');
      break;

    case DF_INDEX:
      put_index_record (b, e);
      break;

    case DF_TEXT:
    default:
      df_buf_put (b, e->path, e->path_len);
      df_buf_putc (b, o->sink->eol);
      break;
    }
  maybe_flush (o);
}
