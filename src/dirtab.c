/* dirtab.c - directory table, path resolver and candidate emitter.
 *
 * The raw engines read the filesystem's tables in disk order, which is the
 * fast way, but disk order knows nothing about paths: a name is found as
 * "entry NAME inside directory number N" long before the chain of parent
 * directories has been seen.  So the engines produce two things:
 *
 *   directory records   one per directory: number -> (parent, name)
 *   candidates          every entry that passed the cheap filters
 *
 * and this module joins them.  Directories are a small fraction of all
 * entries, so the table fits easily in memory, and only the candidates that
 * survive the filters ever have a path built for them. */

#include "dfind.h"

#include <stdatomic.h>

/* ---------------------------------------------------------------------- */
/* Directory table (open addressing hash: directory number -> record)     */
/* ---------------------------------------------------------------------- */

static inline size_t
slot_of (uint64_t ino, size_t mask)
{
  return (size_t) ((ino * 0x9E3779B97F4A7C15ull) >> 32) & mask;
}

void
df_dirtab_build (struct df_dirtab *t, struct df_vec *sources, size_t nsources)
{
  size_t total = 0;
  for (size_t i = 0; i < nsources; i++)
    total += sources[i].len;

  size_t cap = 64;
  while (cap < total * 2)
    cap *= 2;
  t->slots = df_calloc (cap, sizeof *t->slots);
  t->mask = cap - 1;
  t->sources = sources;
  t->nsources = nsources;

  for (size_t i = 0; i < nsources; i++)
    {
      const struct df_dirrec *recs = sources[i].data;
      for (size_t k = 0; k < sources[i].len; k++)
        {
          size_t h = slot_of (recs[k].ino, t->mask);
          while (t->slots[h] && t->slots[h]->ino != recs[k].ino)
            h = (h + 1) & t->mask;
          if (!t->slots[h]) /* the first record for a number wins */
            t->slots[h] = &recs[k];
        }
    }
}

void
df_dirtab_free (struct df_dirtab *t)
{
  free (t->slots);
  memset (t, 0, sizeof *t);
}

const struct df_dirrec *
df_dirtab_get (const struct df_dirtab *t, uint64_t ino)
{
  size_t h = slot_of (ino, t->mask);
  while (t->slots[h])
    {
      if (t->slots[h]->ino == ino)
        return t->slots[h];
      h = (h + 1) & t->mask;
    }
  return NULL;
}

const struct df_dirrec *
df_dirtab_find_child (const struct df_dirtab *t, uint64_t parent, const char *name, size_t n)
{
  for (size_t i = 0; i < t->nsources; i++)
    {
      const struct df_dirrec *recs = t->sources[i].data;
      for (size_t k = 0; k < t->sources[i].len; k++)
        if (recs[k].parent == parent && recs[k].name_len == n && memcmp (recs[k].name, name, n) == 0)
          return &recs[k];
    }
  return NULL;
}

/* ---------------------------------------------------------------------- */
/* Resolver                                                               */
/* ---------------------------------------------------------------------- */

void
df_resolver_init (struct df_resolver *r, const struct df_dirtab *t, uint64_t root_ino,
                  const char *display_root)
{
  memset (r, 0, sizeof *r);
  r->tab = t;
  r->root_ino = root_ino;
  r->display_root = display_root;
  r->display_len = strlen (display_root);
  r->stack_cap = 256;
  r->stack = df_malloc (r->stack_cap * sizeof *r->stack);
  df_buf_grow (&r->path, 4096);
}

void
df_resolver_free (struct df_resolver *r)
{
  free (r->stack);
  df_buf_free (&r->path);
}

long
df_resolve_dir (struct df_resolver *r, uint64_t dir)
{
  /* Entries of one directory usually arrive together: reuse the last path. */
  if (r->last_valid && r->last_dir == dir)
    return r->last_depth;

  size_t depth = 0;
  uint64_t cur = dir;
  uint16_t expect_seq = 0;
  long result = -1;

  while (cur != r->root_ino)
    {
      const struct df_dirrec *rec = df_dirtab_get (r->tab, cur);
      if (!rec)
        goto done; /* not below the search root, or an orphan */
      if (expect_seq && rec->seq && expect_seq != rec->seq)
        goto done; /* the parent reference is stale */
      if (depth >= r->tab->mask) /* longer than the table: a cycle */
        goto done;
      if (depth == r->stack_cap)
        {
          r->stack_cap *= 2;
          r->stack = df_realloc (r->stack, r->stack_cap * sizeof *r->stack);
        }
      r->stack[depth++] = rec;
      cur = rec->parent;
      expect_seq = rec->parent_seq;
    }

  /* Build "<display_root>/<a>/<b>/..." */
  r->path.len = 0;
  df_buf_put (&r->path, r->display_root, r->display_len);
  for (size_t i = depth; i-- > 0;)
    {
      if (r->path.len == 0 || r->path.data[r->path.len - 1] != '/')
        df_buf_putc (&r->path, '/');
      df_buf_put (&r->path, r->stack[i]->name, r->stack[i]->name_len);
    }
  r->path.data[r->path.len] = '\0';
  result = (long) depth;

done:
  r->last_dir = dir;
  r->last_depth = result;
  r->last_valid = 1;
  return result;
}

/* ---------------------------------------------------------------------- */
/* Candidate emission                                                     */
/* ---------------------------------------------------------------------- */

#define EMIT_CHUNK 8192

struct emit_task {
  const struct df_cand *first;
  size_t count;
};

struct emit_ctx {
  const struct df_opts *o;
  struct df_sink *sink;
  const struct df_dirtab *tab;
  uint64_t root_ino;
  const char *display_root;
  const struct df_final_ops *ops;
  struct emit_task *tasks;
  size_t ntasks;
  atomic_size_t next;
};

static void
emit_one (struct emit_ctx *x, struct df_resolver *r, struct df_out *out, struct df_buf *full,
          const struct df_cand *c)
{
  const struct df_opts *o = x->o;
  if (c->ino == x->root_ino)
    return; /* the root itself is reported by the engine */

  long dir_depth = df_resolve_dir (r, c->parent);
  if (dir_depth < 0)
    return;
  long depth = dir_depth + 1;
  if (!df_depth_out_ok (o, depth))
    return;

  int is_dir = c->type == 'd';
  int empty = 0;
  if (is_dir && (o->empty_only || o->fmt == DF_INDEX))
    {
      empty = x->ops->dir_empty (x->ops->ctx, c->ino);
      if (o->empty_only && !empty)
        return;
    }

  if (o->need_path)
    {
      full->len = 0;
      df_buf_put (full, r->path.data, r->path.len);
      if (r->path.len == 0 || r->path.data[r->path.len - 1] != '/')
        df_buf_putc (full, '/');
      df_buf_put (full, c->name, c->name_len);
      full->data[full->len] = '\0';
      if (!df_path_ok (o, full->data, full->len))
        return;
    }

  if (o->fmt == DF_TEXT)
    {
      df_out_path (out, r->path.data, r->path.len, c->name, c->name_len);
      return;
    }

  /* Formatted output: assemble the whole entry. */
  if (!o->need_path)
    {
      full->len = 0;
      df_buf_put (full, r->path.data, r->path.len);
      if (r->path.len == 0 || r->path.data[r->path.len - 1] != '/')
        df_buf_putc (full, '/');
      df_buf_put (full, c->name, c->name_len);
      full->data[full->len] = '\0';
    }
  struct df_entry e = { .path = full->data, .path_len = full->len, .ino = c->ino,
                        .depth = depth, .dir_empty = empty };
  char link[PATH_MAX];
  link[0] = '\0';
  if (c->meta)
    e.m = *c->meta;
  else if (x->ops->meta (x->ops->ctx, c, &e.m, link, sizeof link) != 0)
    return;
  if (c->link)
    {
      e.link = c->link;
      e.link_len = strlen (c->link);
    }
  else if (link[0])
    {
      e.link = link;
      e.link_len = strlen (link);
    }
  df_out_entry (out, &e);
}

static void *
emit_worker (void *arg)
{
  struct emit_ctx *x = arg;
  struct df_resolver r;
  struct df_out out;
  struct df_buf full = { 0 };
  df_resolver_init (&r, x->tab, x->root_ino, x->display_root);
  df_out_init (&out, x->sink);

  for (;;)
    {
      size_t i = atomic_fetch_add (&x->next, 1);
      if (i >= x->ntasks)
        break;
      for (size_t k = 0; k < x->tasks[i].count; k++)
        emit_one (x, &r, &out, &full, &x->tasks[i].first[k]);
    }

  df_out_free (&out);
  df_buf_free (&full);
  df_resolver_free (&r);
  return NULL;
}

void
df_emit_candidates (const struct df_opts *o, struct df_sink *sink, const struct df_dirtab *tab,
                    uint64_t root_ino, const char *display_root, struct df_vec *cand_vecs,
                    size_t nvecs, const struct df_final_ops *ops, int nthreads)
{
  /* Split every producer's candidates into chunks so threads share the load. */
  size_t ntasks = 0;
  for (size_t i = 0; i < nvecs; i++)
    ntasks += (cand_vecs[i].len + EMIT_CHUNK - 1) / EMIT_CHUNK;

  struct emit_ctx x = { .o = o, .sink = sink, .tab = tab, .root_ino = root_ino,
                        .display_root = display_root, .ops = ops };
  x.tasks = df_malloc ((ntasks ? ntasks : 1) * sizeof *x.tasks);
  size_t t = 0;
  for (size_t i = 0; i < nvecs; i++)
    for (size_t from = 0; from < cand_vecs[i].len; from += EMIT_CHUNK)
      {
        size_t n = cand_vecs[i].len - from;
        x.tasks[t].first = (const struct df_cand *) cand_vecs[i].data + from;
        x.tasks[t].count = n < EMIT_CHUNK ? n : EMIT_CHUNK;
        t++;
      }
  x.ntasks = ntasks;
  atomic_init (&x.next, 0);

  if ((size_t) nthreads > ntasks)
    nthreads = (int) ntasks;
  if (nthreads <= 1)
    {
      emit_worker (&x);
    }
  else
    {
      pthread_t *tids = df_calloc ((size_t) nthreads, sizeof *tids);
      int started = 0;
      for (int i = 1; i < nthreads; i++)
        {
          if (pthread_create (&tids[i], NULL, emit_worker, &x) != 0)
            break;
          started = i;
        }
      emit_worker (&x);
      for (int i = 1; i <= started; i++)
        pthread_join (tids[i], NULL);
      free (tids);
    }
  free (x.tasks);
}
