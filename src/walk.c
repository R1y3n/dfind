/* walk.c - "live" mode: a parallel directory walker for any filesystem.
 *
 * Why it is fast
 *   * Directories are opened with openat() relative to their parent's file
 *     descriptor.  The kernel never re-resolves the long path, so deep trees
 *     cost the same per directory as shallow ones, and paths longer than
 *     PATH_MAX work.
 *   * Entries are read with getdents64 into a 256 KB buffer (glibc's
 *     readdir() uses 32 KB), so large directories need far fewer syscalls.
 *   * The entry type comes from the directory entry itself; nothing is
 *     stat()ed unless a filter or the output format needs metadata.
 *   * Name tests are compiled (see match.c): most globs never call fnmatch.
 *   * Many threads (more than CPUs) keep storage busy on cold caches.  Each
 *     thread dives depth-first into one subdirectory and shares the others
 *     through a LIFO pool, which also keeps the number of open fds small.
 *
 * Reference counting
 *   A struct node is an open directory.  It stays open while its scanner or
 *   any queued child job still needs it (children open themselves relative
 *   to it).  The last holder closes it.
 */

#include "dfind.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define DENTS_BUF (256 * 1024)
#define KID_BATCH 64 /* children are handed to the pool in batches this big */

struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

/* An open directory. */
struct node {
  int fd;
  atomic_int refs;
  size_t path_len;
  char path[]; /* NUL terminated */
};

enum job_flags {
  /* After scanning, print the directory itself (it passed every filter but
   * emptiness, or an index needs to know whether it is empty). */
  JOB_EMIT_SELF = 1
};

struct job {
  struct node *parent; /* NULL for the root job (name is then a path) */
  char *name;          /* malloc'd */
  long depth;
  unsigned flags;
};

struct pool {
  pthread_mutex_t lock;
  pthread_cond_t wake;
  struct df_vec stack; /* of struct job, used as a LIFO */
  int busy;            /* threads currently running a job chain */
  int waiting;         /* threads blocked in pool_take()        */
  int done;
  atomic_int errors;
  const struct df_opts *o;
  struct df_sink *sink;
};

struct worker {
  struct pool *pool;
  const struct df_opts *o;
  struct df_out out;
  char *dents;
  struct df_vec kids; /* children found in the directory being scanned */
  struct df_buf path; /* scratch: full path of the current entry       */
  struct df_buf link; /* scratch: symlink target                       */
};

/* ---------------------------------------------------------------------- */
/* Nodes                                                                  */
/* ---------------------------------------------------------------------- */

static struct node *
node_new (int fd, const struct node *parent, const char *name)
{
  size_t nlen = strlen (name);
  size_t plen = parent ? parent->path_len : 0;
  int slash = parent && (plen == 0 || parent->path[plen - 1] != '/');
  struct node *n = df_malloc (sizeof *n + plen + (size_t) slash + nlen + 1);
  n->fd = fd;
  atomic_init (&n->refs, 1);
  char *p = n->path;
  if (parent)
    {
      memcpy (p, parent->path, plen);
      p += plen;
      if (slash)
        *p++ = '/';
    }
  memcpy (p, name, nlen + 1);
  n->path_len = (size_t) (p - n->path) + nlen;
  return n;
}

static void
node_release (struct node *n)
{
  if (n && atomic_fetch_sub (&n->refs, 1) == 1)
    {
      close (n->fd);
      free (n);
    }
}

/* ---------------------------------------------------------------------- */
/* Job pool                                                               */
/* ---------------------------------------------------------------------- */

static void
pool_push (struct pool *p, const struct job *jobs, size_t n)
{
  pthread_mutex_lock (&p->lock);
  df_vec_append (&p->stack, jobs, n);
  int wake = p->waiting < (int) n ? p->waiting : (int) n;
  while (wake-- > 0)
    pthread_cond_signal (&p->wake);
  pthread_mutex_unlock (&p->lock);
}

/* Blocks until a job is available (returns 1) or the walk is over (0). */
static int
pool_take (struct pool *p, struct job *out)
{
  pthread_mutex_lock (&p->lock);
  for (;;)
    {
      if (p->stack.len > 0)
        {
          *out = DF_VEC_AT (&p->stack, struct job, --p->stack.len);
          p->busy++;
          pthread_mutex_unlock (&p->lock);
          return 1;
        }
      if (p->busy == 0 || p->done)
        {
          p->done = 1;
          pthread_cond_broadcast (&p->wake);
          pthread_mutex_unlock (&p->lock);
          return 0;
        }
      p->waiting++;
      pthread_cond_wait (&p->wake, &p->lock);
      p->waiting--;
    }
}

static void
pool_idle (struct pool *p)
{
  pthread_mutex_lock (&p->lock);
  p->busy--;
  if (p->busy == 0 && p->stack.len == 0)
    {
      p->done = 1;
      pthread_cond_broadcast (&p->wake);
    }
  pthread_mutex_unlock (&p->lock);
}

/* ---------------------------------------------------------------------- */
/* Errors                                                                 */
/* ---------------------------------------------------------------------- */

static void
report_error (struct pool *p, const char *dir, const char *name, int err)
{
  if (err == ENOENT || err == ENOTDIR)
    return; /* the entry vanished while we walked: not an error */
  atomic_fetch_add (&p->errors, 1);
  if (!p->o->quiet)
    {
      const char *sep = (name && dir[0] && dir[strlen (dir) - 1] != '/') ? "/" : "";
      fprintf (stderr, "dfind: '%s%s%s': %s\n", dir, sep, name ? name : "", strerror (err));
    }
}

/* ---------------------------------------------------------------------- */
/* Entry handling                                                         */
/* ---------------------------------------------------------------------- */

static char
dtype_to_char (unsigned char t)
{
  switch (t)
    {
    case DT_REG: return 'f';
    case DT_DIR: return 'd';
    case DT_LNK: return 'l';
    case DT_CHR: return 'c';
    case DT_BLK: return 'b';
    case DT_FIFO: return 'p';
    case DT_SOCK: return 's';
    default: return 0; /* DT_UNKNOWN: caller must stat */
    }
}

static void
meta_from_stat (struct df_meta *m, const struct stat *st)
{
  m->mode = st->st_mode;
  m->uid = st->st_uid;
  m->gid = st->st_gid;
  m->size = (uint64_t) st->st_size;
  m->atime = st->st_atime;
  m->mtime = st->st_mtime;
  m->ctime = st->st_ctime;
}

static void
build_path (struct worker *w, const struct node *dir, const char *name, size_t nlen)
{
  struct df_buf *b = &w->path;
  b->len = 0;
  df_buf_put (b, dir->path, dir->path_len);
  if (dir->path_len == 0 || dir->path[dir->path_len - 1] != '/')
    df_buf_putc (b, '/');
  df_buf_put (b, name, nlen);
  b->data[b->len] = '\0';
}

/* Reads a symlink's target into w->link; returns its length (0 on error). */
static size_t
read_link_target (struct worker *w, int dirfd, const char *name)
{
  struct df_buf *b = &w->link;
  b->len = 0;
  df_buf_grow (b, PATH_MAX);
  ssize_t n = readlinkat (dirfd, name, b->data, b->cap - 1);
  if (n < 0)
    return 0;
  b->len = (size_t) n;
  b->data[n] = '\0';
  return (size_t) n;
}

static void
push_kid (struct worker *w, struct node *dir, const char *name, long depth, unsigned flags)
{
  struct job *j = df_vec_push (&w->kids);
  atomic_fetch_add (&dir->refs, 1);
  j->parent = dir;
  j->name = df_strdup (name);
  j->depth = depth;
  j->flags = flags;
}

static void
flush_kids (struct worker *w)
{
  if (w->kids.len == 0)
    return;
  pool_push (w->pool, w->kids.data, w->kids.len);
  w->kids.len = 0;
}

/* Does an entry need to be looked at again after its directory has been read? */
static int
defers_dir (const struct df_opts *o)
{
  return o->empty_only || o->fmt == DF_INDEX;
}

static void
handle_entry (struct worker *w, struct node *dir, long depth, const struct linux_dirent64 *de)
{
  const struct df_opts *o = w->o;
  long cdepth = depth + 1;
  int out_ok = df_depth_out_ok (o, cdepth);
  int rec_ok = df_depth_rec_ok (o, cdepth);
  if (!out_ok && !rec_ok)
    return;

  const char *name = de->d_name;
  size_t nlen = strlen (name);
  char type = dtype_to_char (de->d_type);
  struct stat st;
  int have_stat = 0;

  if (type == 0)
    {
      /* Filesystem without d_type: only a stat tells us what this is. */
      if (fstatat (dir->fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return;
      have_stat = 1;
      type = df_type_of_mode (st.st_mode);
    }
  int is_dir = type == 'd';

  /* ---- decide whether the entry itself is part of the output ---- */
  int emit = out_ok;
  int defer = 0;
  int built = 0;
  struct df_meta meta;
  size_t link_len = 0;

  if (emit && o->type && o->type != type)
    emit = 0;
  if (emit && !df_name_ok (o, name, nlen))
    emit = 0;
  if (emit && o->need_path)
    {
      build_path (w, dir, name, nlen);
      built = 1;
      if (!df_path_ok (o, w->path.data, w->path.len))
        emit = 0;
    }
  if (emit && (o->need_meta_filter || o->need_link_filter || o->need_meta_out))
    {
      if (!have_stat)
        {
          if (fstatat (dir->fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            emit = 0;
          have_stat = 1;
        }
      if (emit)
        {
          meta_from_stat (&meta, &st);
          if (o->need_meta_filter && !df_meta_ok (o, &meta))
            emit = 0;
        }
    }
  if (emit && (o->need_link_filter || (o->need_meta_out && type == 'l')))
    {
      link_len = type == 'l' ? read_link_target (w, dir->fd, name) : 0;
      if (o->need_link_filter && (type != 'l' || !df_link_ok (o, w->link.data, link_len)))
        emit = 0;
    }
  if (emit && is_dir && defers_dir (o))
    {
      defer = 1; /* emptiness is only known after the directory is read */
      emit = 0;
    }

  /* ---- descend ---- */
  if (is_dir && (rec_ok || defer))
    push_kid (w, dir, name, cdepth, defer ? JOB_EMIT_SELF : 0);
  if (w->kids.len >= KID_BATCH)
    flush_kids (w);

  /* ---- print ---- */
  if (!emit)
    return;
  if (o->fmt == DF_TEXT)
    {
      df_out_path (&w->out, dir->path, dir->path_len, name, nlen);
      return;
    }
  if (!built)
    build_path (w, dir, name, nlen);
  struct df_entry e = { .path = w->path.data, .path_len = w->path.len, .ino = de->d_ino, .m = meta,
                        .link = link_len ? w->link.data : NULL, .link_len = link_len,
                        .depth = cdepth };
  df_out_entry (&w->out, &e);
}

/* Prints a directory that was held back until we knew whether it is empty. */
static void
emit_self (struct worker *w, const struct node *dir, long depth, int empty)
{
  const struct df_opts *o = w->o;
  if (o->empty_only && !empty)
    return;

  struct df_entry e = { .path = dir->path, .path_len = dir->path_len, .depth = depth,
                        .dir_empty = empty };
  if (o->fmt != DF_TEXT)
    {
      struct stat st;
      if (fstat (dir->fd, &st) != 0)
        return;
      meta_from_stat (&e.m, &st);
      e.ino = st.st_ino;
    }
  df_out_entry (&w->out, &e);
}

static void
scan_dir (struct worker *w, struct node *dir, long depth, unsigned flags)
{
  const struct df_opts *o = w->o;
  int any_entry = 0;
  /* A directory that is only opened to learn whether it is empty needs just
   * its first entry when nothing below it can be printed. */
  int first_is_enough = (flags & JOB_EMIT_SELF) && !df_depth_out_ok (o, depth + 1)
                        && !df_depth_rec_ok (o, depth + 1);

  for (;;)
    {
      long n = syscall (SYS_getdents64, dir->fd, w->dents, DENTS_BUF);
      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          report_error (w->pool, dir->path, NULL, errno);
          break;
        }
      if (n == 0)
        break;

      for (long off = 0; off < n;)
        {
          const struct linux_dirent64 *de = (const struct linux_dirent64 *) (w->dents + off);
          off += de->d_reclen;
          const char *nm = de->d_name;
          if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')))
            continue;
          if (de->d_ino == 0)
            continue;
          any_entry = 1;
          if (first_is_enough)
            goto finished;
          handle_entry (w, dir, depth, de);
        }
    }
finished:
  if (flags & JOB_EMIT_SELF)
    emit_self (w, dir, depth, !any_entry);
}

/* ---------------------------------------------------------------------- */
/* Workers                                                                */
/* ---------------------------------------------------------------------- */

/* Runs one job.  Returns 1 and fills *next when it kept a child to process
 * on the same thread without going through the pool. */
static int
run_job (struct worker *w, const struct job *job, struct job *next)
{
  struct node *parent = job->parent;
  int fd = openat (parent ? parent->fd : AT_FDCWD, job->name,
                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    {
      report_error (w->pool, parent ? parent->path : "", job->name, errno);
      node_release (parent);
      free (job->name);
      return 0;
    }
  struct node *dir = node_new (fd, parent, job->name);
  node_release (parent);
  free (job->name);

  scan_dir (w, dir, job->depth, job->flags);

  int more = 0;
  if (w->kids.len > 0)
    {
      *next = DF_VEC_AT (&w->kids, struct job, --w->kids.len);
      more = 1;
      flush_kids (w);
    }
  node_release (dir);
  return more;
}

static void *
worker_main (void *arg)
{
  struct worker *w = arg;
  struct job job;
  while (pool_take (w->pool, &job))
    {
      while (run_job (w, &job, &job))
        ;
      pool_idle (w->pool);
    }
  df_out_flush (&w->out);
  return NULL;
}

static void
worker_init (struct worker *w, struct pool *p)
{
  memset (w, 0, sizeof *w);
  w->pool = p;
  w->o = p->o;
  df_out_init (&w->out, p->sink);
  w->dents = df_malloc (DENTS_BUF);
  df_vec_init (&w->kids, sizeof (struct job));
  df_buf_grow (&w->path, 4096);
}

static void
worker_free (struct worker *w)
{
  df_out_free (&w->out);
  free (w->dents);
  df_vec_free (&w->kids);
  df_buf_free (&w->path);
  df_buf_free (&w->link);
}

/* ---------------------------------------------------------------------- */
/* Entry point                                                            */
/* ---------------------------------------------------------------------- */

static int
default_threads (void)
{
  /* Directory reads block on storage; oversubscribe the CPUs. */
  int n = df_ncpu () * 4;
  return n < 4 ? 4 : n > 64 ? 64 : n;
}

/* Applies every filter to the search root itself (depth 0). */
static int
root_passes (const struct df_opts *o, const struct stat *st, struct df_meta *meta)
{
  meta_from_stat (meta, st);
  if (!df_depth_out_ok (o, 0))
    return 0;
  if (o->type && o->type != df_type_of_mode (st->st_mode))
    return 0;
  size_t blen;
  const char *base = df_basename (o->target, strlen (o->target), &blen);
  if (!df_name_ok (o, base, blen))
    return 0;
  if (o->need_path && !df_path_ok (o, o->target, strlen (o->target)))
    return 0;
  if (o->need_meta_filter && !df_meta_ok (o, meta))
    return 0;
  return 1;
}

int
df_walk_run (const struct df_opts *o, struct df_sink *sink)
{
  struct stat st;
  if (lstat (o->target, &st) != 0)
    {
      df_warn ("cannot stat '%s': %s", o->target, strerror (errno));
      return 1;
    }

  /* Many open directories at once: lift the fd limit as far as allowed. */
  struct rlimit rl;
  if (getrlimit (RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max)
    {
      rl.rlim_cur = rl.rlim_max;
      setrlimit (RLIMIT_NOFILE, &rl);
    }

  struct pool pool;
  memset (&pool, 0, sizeof pool);
  pthread_mutex_init (&pool.lock, NULL);
  pthread_cond_init (&pool.wake, NULL);
  df_vec_init (&pool.stack, sizeof (struct job));
  atomic_init (&pool.errors, 0);
  pool.o = o;
  pool.sink = sink;

  struct worker main_worker;
  worker_init (&main_worker, &pool);

  struct df_meta meta;
  int root_ok = root_passes (o, &st, &meta);
  size_t tlen = strlen (o->target);

  if (!S_ISDIR (st.st_mode))
    {
      char link[PATH_MAX];
      ssize_t link_len = 0;
      if (S_ISLNK (st.st_mode) && (o->need_link_filter || o->need_meta_out))
        {
          link_len = readlink (o->target, link, sizeof link - 1);
          if (link_len < 0)
            link_len = 0;
          link[link_len] = '\0';
        }
      if (o->need_link_filter && (!S_ISLNK (st.st_mode) || !df_link_ok (o, link, (size_t) link_len)))
        root_ok = 0;
      if (root_ok)
        {
          struct df_entry e = { .path = o->target, .path_len = tlen, .ino = st.st_ino, .m = meta,
                                .link = link_len ? link : NULL, .link_len = (size_t) link_len };
          df_out_entry (&main_worker.out, &e);
        }
      worker_free (&main_worker);
      return 0;
    }

  unsigned root_flags = 0;
  if (root_ok && !o->need_link_filter)
    {
      if (defers_dir (o))
        root_flags = JOB_EMIT_SELF;
      else
        {
          struct df_entry e = { .path = o->target, .path_len = tlen, .ino = st.st_ino, .m = meta };
          df_out_entry (&main_worker.out, &e);
        }
    }

  if (df_depth_rec_ok (o, 0) || root_flags)
    {
      struct job root = { .parent = NULL, .name = df_strdup (o->target), .depth = 0,
                          .flags = root_flags };
      pool_push (&pool, &root, 1);

      int nthreads = o->threads > 0 ? o->threads : default_threads ();
      pthread_t *tids = df_calloc ((size_t) nthreads, sizeof *tids);
      struct worker *workers = df_calloc ((size_t) nthreads, sizeof *workers);
      int started = 0;
      for (int i = 1; i < nthreads; i++)
        {
          worker_init (&workers[i], &pool);
          if (pthread_create (&tids[i], NULL, worker_main, &workers[i]) != 0)
            {
              worker_free (&workers[i]);
              break;
            }
          started = i;
        }
      worker_main (&main_worker);
      for (int i = 1; i <= started; i++)
        {
          pthread_join (tids[i], NULL);
          worker_free (&workers[i]);
        }
      free (tids);
      free (workers);
    }

  worker_free (&main_worker);
  df_vec_free (&pool.stack);
  return atomic_load (&pool.errors) ? 1 : 0;
}
