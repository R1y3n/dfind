/* util.c - memory helpers, growable vectors, arenas and byte buffers. */

#include "dfind.h"

#include <stdarg.h>
#include <unistd.h>

/* ---------------------------------------------------------------------- */
/* Errors and allocation                                                  */
/* ---------------------------------------------------------------------- */

void
df_die (const char *fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  fputs ("dfind: ", stderr);
  vfprintf (stderr, fmt, ap);
  fputc ('\n', stderr);
  va_end (ap);
  _exit (1);
}

void
df_warn (const char *fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  fputs ("dfind: ", stderr);
  vfprintf (stderr, fmt, ap);
  fputc ('\n', stderr);
  va_end (ap);
}

void *
df_malloc (size_t n)
{
  void *p = malloc (n ? n : 1);
  if (!p)
    df_die ("out of memory");
  return p;
}

void *
df_realloc (void *p, size_t n)
{
  p = realloc (p, n ? n : 1);
  if (!p)
    df_die ("out of memory");
  return p;
}

void *
df_calloc (size_t n, size_t sz)
{
  void *p = calloc (n ? n : 1, sz ? sz : 1);
  if (!p)
    df_die ("out of memory");
  return p;
}

char *
df_strdup (const char *s)
{
  size_t n = strlen (s) + 1;
  return memcpy (df_malloc (n), s, n);
}

int
df_ncpu (void)
{
  long n = sysconf (_SC_NPROCESSORS_ONLN);
  return n < 1 ? 1 : (int) n;
}

void
df_parallel (int n, void *(*fn) (void *), void *args, size_t stride)
{
  pthread_t *tids = df_calloc ((size_t) n, sizeof *tids);
  int started = 0;
  for (int i = 1; i < n; i++)
    {
      if (pthread_create (&tids[i], NULL, fn, (char *) args + (size_t) i * stride) != 0)
        df_die ("cannot create thread");
      started = i;
    }
  fn (args);
  for (int i = 1; i <= started; i++)
    pthread_join (tids[i], NULL);
  free (tids);
}

/* ---------------------------------------------------------------------- */
/* Vector                                                                 */
/* ---------------------------------------------------------------------- */

void
df_vec_init (struct df_vec *v, size_t elem_size)
{
  v->data = NULL;
  v->len = 0;
  v->cap = 0;
  v->elem = elem_size;
}

static void
vec_reserve (struct df_vec *v, size_t want)
{
  if (want <= v->cap)
    return;
  size_t cap = v->cap ? v->cap : 64;
  while (cap < want)
    cap *= 2;
  v->data = df_realloc (v->data, cap * v->elem);
  v->cap = cap;
}

void *
df_vec_push (struct df_vec *v)
{
  vec_reserve (v, v->len + 1);
  return (char *) v->data + (v->len++) * v->elem;
}

void
df_vec_append (struct df_vec *v, const void *items, size_t n)
{
  vec_reserve (v, v->len + n);
  memcpy ((char *) v->data + v->len * v->elem, items, n * v->elem);
  v->len += n;
}

void
df_vec_free (struct df_vec *v)
{
  free (v->data);
  v->data = NULL;
  v->len = v->cap = 0;
}

/* ---------------------------------------------------------------------- */
/* Arena                                                                  */
/* ---------------------------------------------------------------------- */

#define ARENA_BLOCK (1u << 20)

static char *
arena_new_block (struct df_arena *a, size_t size)
{
  if (a->nblocks == a->cap_blocks)
    {
      a->cap_blocks = a->cap_blocks ? a->cap_blocks * 2 : 16;
      a->blocks = df_realloc (a->blocks, a->cap_blocks * sizeof *a->blocks);
    }
  char *p = df_malloc (size);
  a->blocks[a->nblocks++] = p;
  return p;
}

void *
df_arena_alloc (struct df_arena *a, size_t n)
{
  n = (n + 7) & ~(size_t) 7; /* keep every allocation 8-byte aligned */

  /* Oversized requests get a block of their own; the active block is
   * left alone so it keeps filling up. */
  if (n > ARENA_BLOCK / 4)
    return arena_new_block (a, n);

  if (!a->cur || a->used + n > ARENA_BLOCK)
    {
      a->cur = arena_new_block (a, ARENA_BLOCK);
      a->used = 0;
    }
  char *p = a->cur + a->used;
  a->used += n;
  return p;
}

char *
df_arena_copy (struct df_arena *a, const char *s, size_t n)
{
  char *p = df_arena_alloc (a, n + 1);
  memcpy (p, s, n);
  p[n] = '\0';
  return p;
}

void
df_arena_free (struct df_arena *a)
{
  for (size_t i = 0; i < a->nblocks; i++)
    free (a->blocks[i]);
  free (a->blocks);
  memset (a, 0, sizeof *a);
}

/* ---------------------------------------------------------------------- */
/* Byte buffer                                                            */
/* ---------------------------------------------------------------------- */

void
df_buf_grow (struct df_buf *b, size_t extra)
{
  size_t need = b->len + extra;
  if (need <= b->cap)
    return;
  size_t cap = b->cap ? b->cap : 4096;
  while (cap < need)
    cap *= 2;
  b->data = df_realloc (b->data, cap);
  b->cap = cap;
}

void
df_buf_free (struct df_buf *b)
{
  free (b->data);
  b->data = NULL;
  b->len = b->cap = 0;
}

void
df_buf_put_u64 (struct df_buf *b, uint64_t v)
{
  char tmp[24];
  size_t i = sizeof tmp;
  do
    {
      tmp[--i] = (char) ('0' + v % 10);
      v /= 10;
    }
  while (v);
  df_buf_put (b, tmp + i, sizeof tmp - i);
}

void
df_buf_put_i64 (struct df_buf *b, int64_t v)
{
  if (v < 0)
    {
      df_buf_putc (b, '-');
      df_buf_put_u64 (b, (uint64_t) 0 - (uint64_t) v);
    }
  else
    df_buf_put_u64 (b, (uint64_t) v);
}
