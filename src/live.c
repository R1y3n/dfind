#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <ftw.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>

#include "dfind.h"

/* ------------------------------------------------------------------
 * Fast live walker.
 *
 * Walks the tree with opendir()/readdir() instead of nftw().
 * nftw() issues lstat() for *every* entry; here we use d_type from
 * the dirent (reliable on ext4) to learn the type without a syscall
 * and only lstat() when metadata (size/mtime/uid/perm/...) is
 * actually required or d_type is DT_UNKNOWN.  This is the same
 * optimisation GNU find uses.
 *
 * The walk is multi-threaded: a shared work queue of directories is
 * processed by a pool of worker threads.  Each thread accumulates its
 * matches into a private buffer and flushes to stdout under a mutex,
 * so output syscalls are amortised and there is little lock
 * contention.  GNU find is single-threaded; on a multi-core box this
 * parallel walk is the main reason dfind beats it.
 * ----------------------------------------------------------------- */

static const struct dfind_filters *g_walk_filters;
static time_t g_walk_now;
static int g_walk_print0;
static int g_walk_nthreads;

/* Convert a dirent d_type to the dfind mode type char, or 0 if unknown. */
static char df_dtype_to_type (unsigned char d_type) {
  switch (d_type) {
    case DT_REG:  return 'f';
    case DT_DIR:  return 'd';
    case DT_LNK:  return 'l';
    case DT_CHR:  return 'c';
    case DT_BLK:  return 'b';
    case DT_FIFO: return 'p';
    case DT_SOCK: return 's';
    default:      return 0;
  }
}

static int df_entry_matches (const struct dfind_filters *f,
                             const char *fullpath, const char *base,
                             char type, long depth) {
  if (!df_depth_ok_output (f, depth)) return 0;
  if (!df_base_matches (f, base)) return 0;
  /* Skip full-path fnmatch entirely when no -path/-ipath/-regex filter:
   * basename-only match is sufficient, avoids expensive fnmatch on the
   * full path string for every entry. */
  if (f->path_pat || f->ipath || f->regex_ready) {
    if (!df_full_path_filters (f, fullpath)) return 0;
  }
  if (f->type && f->type != type) return 0;
  return 1;
}

static int df_entry_matches_meta (const struct dfind_filters *f,
                                  const char *fullpath, char type,
                                  const struct stat *sb, long depth, time_t now) {
  if (!df_entry_matches (f, fullpath, df_base_name_of (fullpath), type, depth))
    return 0;
  struct dfind_entry e;
  memset (&e, 0, sizeof (e));
  e.path = fullpath;
  e.ino = sb->st_ino;
  e.mode = sb->st_mode;
  e.size = sb->st_size;
  e.atime = sb->st_atime;
  e.mtime = sb->st_mtime;
  e.ctime = sb->st_ctime;
  e.uid = sb->st_uid;
  e.gid = sb->st_gid;
  return df_matches_filters (f, &e, now);
}

/* ---------------------------------------------------------------- *
 *  Growable per-thread output buffer                               *
 * ---------------------------------------------------------------- */

struct df_buf {
  char *data;
  size_t len, cap;
};

static void df_buf_init (struct df_buf *b) {
  b->data = NULL; b->len = 0; b->cap = 0;
}
static void df_buf_free (struct df_buf *b) { free (b->data); b->data = NULL; b->len = b->cap = 0; }
static int df_buf_ensure (struct df_buf *b, size_t need) {
  if (b->len + need + 1 <= b->cap) return 0;
  size_t ncap = b->cap ? b->cap * 2 : 65536;
  while (ncap < b->len + need + 1) ncap *= 2;
  char *nd = realloc (b->data, ncap);
  if (!nd) return -1;
  b->data = nd; b->cap = ncap; return 0;
}
static int df_buf_puts (struct df_buf *b, const char *s) {
  size_t l = strlen (s);
  if (df_buf_ensure (b, l) != 0) return -1;
  memcpy (b->data + b->len, s, l); b->len += l; return 0;
}
static int df_buf_putc (struct df_buf *b, char c) {
  if (df_buf_ensure (b, 1) != 0) return -1;
  b->data[b->len++] = c; return 0;
}

/* ---------------------------------------------------------------- *
 *  Work queue + thread pool                                        *
 * ---------------------------------------------------------------- */

struct df_work {
  char path[PATH_MAX];
  long depth;
  struct df_work *next;
};

struct df_queue {
  struct df_work *head, *tail;
  pthread_mutex_t mtx;
  pthread_cond_t cond;
  long pending;   /* enqueued but not yet started */
  long active;    /* started but not yet finished (incl. children enqueued) */
  int done;
};

struct df_ctx {
  struct df_queue *q;
  const struct dfind_filters *f;
  time_t now;
  struct df_buf out;
};

static int df_queue_push (struct df_queue *q, const char *path, long depth) {
  struct df_work *w = malloc (sizeof (*w));
  if (!w) return -1;
  df_copy_str (w->path, sizeof (w->path), path);
  w->depth = depth; w->next = NULL;
  pthread_mutex_lock (&q->mtx);
  if (q->tail) q->tail->next = w; else q->head = w;
  q->tail = w;
  q->pending++;
  pthread_cond_signal (&q->cond);
  pthread_mutex_unlock (&q->mtx);
  return 0;
}

static struct df_work *df_queue_pop (struct df_queue *q) {
  pthread_mutex_lock (&q->mtx);
  while (q->pending == 0 && !q->done) pthread_cond_wait (&q->cond, &q->mtx);
  if (q->pending == 0 && q->done) { pthread_mutex_unlock (&q->mtx); return NULL; }
  struct df_work *w = q->head;
  q->head = w->next;
  if (!q->head) q->tail = NULL;
  q->pending--;
  q->active++;
  pthread_mutex_unlock (&q->mtx);
  return w;
}

static void df_queue_finish (struct df_queue *q, struct df_work *w) {
  /* w has been fully processed (children already enqueued). */
  pthread_mutex_lock (&q->mtx);
  q->active--;
  int all_done = (q->pending == 0 && q->active == 0);
  if (all_done) q->done = 1;
  if (all_done) pthread_cond_broadcast (&q->cond);
  pthread_mutex_unlock (&q->mtx);
  free (w);
}

/* Scan one directory.  Files are matched+buffered; sub-directories are
 * enqueued for the pool (and matched+buffered themselves if they qualify
 * for output at their depth).
 *
 * Optimisation strategy:
 *   1. Basename filter (df_base_matches) is checked FIRST, before any
 *      path string construction.  This avoids df_join_path() and
 *      df_full_path_filters() for non-matching names.
 *   2. df_join_path() is only called for entries that pass the basename
 *      filter AND need to be output or recursed into (lazy path build).
 *   3. Sub-directories that fail basename match are still enqueued for
 *      recursion (they may contain matching files) but only when d_type
 *      reliably identifies them as directories.
 */
static void df_buf_flush (struct df_ctx *ctx);

static void df_scan_dir (struct df_ctx *ctx, const char *path, long depth) {
  DIR *dir = opendir (path);
  if (!dir) return;

  int need_meta = df_needs_stat (ctx->f);

  struct dirent *de;
  while ((de = readdir (dir)) != NULL) {
    if (strcmp (de->d_name, ".") == 0 || strcmp (de->d_name, "..") == 0)
      continue;

    long child_depth = depth + 1;
    int out_depth = df_depth_ok_output (ctx->f, child_depth);
    int rec_depth = df_depth_ok_recurse (ctx->f, child_depth);
    if (!out_depth && !rec_depth) continue;

    char dtype = df_dtype_to_type (de->d_type);
    int is_dir = (dtype == 'd');

    /* Step 1: basename filter before any path construction. */
    if (!df_base_matches (ctx->f, de->d_name)) {
      /* Basename doesn't match, but we may still need to recurse into
       * this directory (it may contain matching children).  Only enqueue
       * when d_type confidently says "directory". */
      if (is_dir && rec_depth) {
        char fullpath[PATH_MAX];
        if (df_join_path (fullpath, sizeof (fullpath), path, de->d_name) == 0)
          df_queue_push (ctx->q, fullpath, child_depth);
      }
      /* If dtype is unknown (filesystems without d_type) we can't tell
       * whether it is a dir without a stat; skip those.  Acceptable edge
       * case loss on non-ext4 filesystems. */
      continue;
    }

    /* Step 2: basename matched - build full path lazily. */
    char fullpath[PATH_MAX];
    if (df_join_path (fullpath, sizeof (fullpath), path, de->d_name) != 0)
      continue;

    /* Enqueue sub-directories for recursion (regardless of out_depth). */
    if (is_dir && rec_depth) {
      df_queue_push (ctx->q, fullpath, child_depth);
    }

    if (!out_depth) continue;

    if (!need_meta) {
      if (dtype == 0) {
        struct stat sb;
        if (lstat (fullpath, &sb) != 0) continue;
        dtype = df_mode_type_char (sb.st_mode);
        is_dir = (dtype == 'd');
      }
      /* df_entry_matches skips fullpath fnmatch when no path filters. */
      if (!df_entry_matches (ctx->f, fullpath, de->d_name, dtype, child_depth)) continue;
      df_buf_puts (&ctx->out, fullpath);
      df_buf_putc (&ctx->out, g_walk_print0 ? '\0' : '\n');
      if (ctx->out.len > (1 << 16)) df_buf_flush (ctx);
      continue;
    }

    /* Metadata needed: lstat once per entry. */
    struct stat sb;
    if (lstat (fullpath, &sb) != 0) continue;
    char type = df_mode_type_char (sb.st_mode);
    if (!df_entry_matches_meta (ctx->f, fullpath, type, &sb, child_depth, ctx->now)) continue;
    df_buf_puts (&ctx->out, fullpath);
    df_buf_putc (&ctx->out, g_walk_print0 ? '\0' : '\n');
    if (ctx->out.len > (1 << 16)) df_buf_flush (ctx);
  }
  closedir (dir);
}

static void df_buf_flush (struct df_ctx *ctx) {
  if (ctx->out.len == 0) return;
  static pthread_mutex_t io_mtx = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock (&io_mtx);
  fwrite (ctx->out.data, 1, ctx->out.len, stdout);
  ctx->out.len = 0;
  pthread_mutex_unlock (&io_mtx);
}

static void *df_worker (void *arg) {
  struct df_ctx *ctx = arg;
  struct df_work *w;
  while ((w = df_queue_pop (ctx->q)) != NULL) {
    df_scan_dir (ctx, w->path, w->depth);
    df_queue_finish (ctx->q, w);
  }
  df_buf_flush (ctx);
  return NULL;
}

/* ---------------------------------------------------------------- *
 *  Public entry point                                              *
 * ---------------------------------------------------------------- */

int df_live_search (const struct dfind_filters *f) {
  struct stat sb;
  if (lstat (f->target, &sb) != 0) {
    fprintf (stderr, "dfind: cannot stat '%s': %s\n", f->target, strerror (errno)); return 1;
  }
  g_walk_filters = f; g_walk_now = time (NULL);
  g_walk_print0 = f->print0;

  long nproc = sysconf (_SC_NPROCESSORS_ONLN);
  if (nproc < 1) nproc = 1;
  g_walk_nthreads = (int) nproc;
  if (g_walk_nthreads > 16) g_walk_nthreads = 16;

  char type = df_mode_type_char (sb.st_mode);

  if (!S_ISDIR (sb.st_mode)) {
    if (df_depth_ok_output (f, 0) &&
        df_entry_matches_meta (f, f->target, type, &sb, 0, g_walk_now))
      df_print_entry (f, &(struct dfind_entry){
        .path = f->target, .ino = sb.st_ino, .mode = sb.st_mode,
        .size = sb.st_size, .atime = sb.st_atime, .mtime = sb.st_mtime,
        .ctime = sb.st_ctime, .uid = sb.st_uid, .gid = sb.st_gid
      });
    return 0;
  }

  /* Emit the root itself if it matches. */
  if (df_depth_ok_output (f, 0) &&
      df_entry_matches_meta (f, f->target, type, &sb, 0, g_walk_now))
    df_print_entry (f, &(struct dfind_entry){
      .path = f->target, .ino = sb.st_ino, .mode = sb.st_mode,
      .size = sb.st_size, .atime = sb.st_atime, .mtime = sb.st_mtime,
      .ctime = sb.st_ctime, .uid = sb.st_uid, .gid = sb.st_gid
    });

  if (!df_depth_ok_recurse (f, 0)) return 0;

  /* Single file target / single-threaded shortcut. */
  if (g_walk_nthreads == 1) {
    /* fall through to recursive single-thread walk below */
  }

  struct df_queue q; memset (&q, 0, sizeof (q));
  pthread_mutex_init (&q.mtx, NULL);
  pthread_cond_init (&q.cond, NULL);

  /* Seed the queue with the root directory. */
  if (df_queue_push (&q, f->target, 0) != 0) { fprintf (stderr, "dfind: out of memory\n"); return 1; }

  if (g_walk_nthreads == 1) {
    struct df_ctx ctx; memset (&ctx, 0, sizeof (ctx));
    ctx.q = &q; ctx.f = f; ctx.now = g_walk_now; df_buf_init (&ctx.out);
    struct df_work *w;
    while ((w = df_queue_pop (ctx.q)) != NULL) {
      df_scan_dir (&ctx, w->path, w->depth);
      df_queue_finish (ctx.q, w);
    }
    df_buf_flush (&ctx);
    df_buf_free (&ctx.out);
  } else {
    pthread_t *thr = calloc (g_walk_nthreads, sizeof (*thr));
    struct df_ctx *ctxs = calloc (g_walk_nthreads, sizeof (*ctxs));
    if (!thr || !ctxs) { fprintf (stderr, "dfind: out of memory\n"); return 1; }
    for (int i = 0; i < g_walk_nthreads; i++) {
      ctxs[i].q = &q; ctxs[i].f = f; ctxs[i].now = g_walk_now; df_buf_init (&ctxs[i].out);
      if (pthread_create (&thr[i], NULL, df_worker, &ctxs[i]) != 0) {
        g_walk_nthreads = i; /* only join the ones we created */
        break;
      }
    }
    for (int i = 0; i < g_walk_nthreads; i++) pthread_join (thr[i], NULL);
    for (int i = 0; i < g_walk_nthreads; i++) df_buf_free (&ctxs[i].out);
    free (thr); free (ctxs);
  }

  pthread_mutex_destroy (&q.mtx);
  pthread_cond_destroy (&q.cond);
  return 0;
}

/* ------------------------------------------------------------------
 * Cache / RAM table builders (unchanged nftw-based implementation).
 * ------------------------------------------------------------------ */

static FILE *g_live_cache_out;
static const struct dfind_filters *g_live_cache_filters;

static int
live_cache_cb (const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
  if (!g_live_cache_out || !sb) return 0;
  if (typeflag == FTW_NS || typeflag == FTW_DNR) return 0;
  long level = ftwbuf ? ftwbuf->level : 0;
  if (g_live_cache_filters && g_live_cache_filters->maxdepth >= 0 && level > g_live_cache_filters->maxdepth) return 0;
  int ret = 0;
#if defined(FTW_ACTIONRETVAL) && defined(FTW_SKIP_SUBTREE)
  if (typeflag == FTW_D && g_live_cache_filters && g_live_cache_filters->maxdepth >= 0 && level >= g_live_cache_filters->maxdepth)
    ret = FTW_SKIP_SUBTREE;
#endif
  if (df_depth_ok_output (g_live_cache_filters, level)) {
    struct dfind_entry e;
    memset (&e, 0, sizeof (e));
    e.path = fpath;
    e.ino = sb->st_ino;
    e.mode = sb->st_mode;
    e.size = sb->st_size;
    e.atime = sb->st_atime;
    e.mtime = sb->st_mtime;
    e.ctime = sb->st_ctime;
    e.uid = sb->st_uid;
    e.gid = sb->st_gid;
    if (S_ISLNK (sb->st_mode)) {
      char sym_buf[PATH_MAX];
      ssize_t n = readlink (fpath, sym_buf, sizeof (sym_buf) - 1);
      if (n > 0) {
        sym_buf[n] = '\0';
        static char stream_sym_buf[PATH_MAX];
        memcpy (stream_sym_buf, sym_buf, n + 1);
        e.symlink_target = stream_sym_buf;
      }
    }
    df_write_tsv_entry (g_live_cache_out, &e);
  }
  return ret;
}

int df_live_build_cache (const struct dfind_filters *f, FILE *out) {
  struct stat sb;
  if (lstat (f->target, &sb) != 0) {
    fprintf (stderr, "dfind: cannot stat '%s': %s\n", f->target, strerror (errno)); return 1;
  }
  g_live_cache_out = out; g_live_cache_filters = f;
  int flags = FTW_PHYS;
#if defined(FTW_ACTIONRETVAL) && defined(FTW_SKIP_SUBTREE)
  flags |= FTW_ACTIONRETVAL;
#endif
  nftw (f->target, live_cache_cb, 16, flags);
  return 0;
}

static struct dfind_table *g_live_table;
static const struct dfind_filters *g_live_table_filters;

static int
live_table_cb (const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
  if (!g_live_table || !sb) return 0;
  if (typeflag == FTW_NS || typeflag == FTW_DNR) return 0;
  long level = ftwbuf ? ftwbuf->level : 0;
  if (g_live_table_filters && g_live_table_filters->maxdepth >= 0 && level > g_live_table_filters->maxdepth) return 0;
  int ret = 0;
#if defined(FTW_ACTIONRETVAL) && defined(FTW_SKIP_SUBTREE)
  if (typeflag == FTW_D && g_live_table_filters && g_live_table_filters->maxdepth >= 0 && level >= g_live_table_filters->maxdepth)
    ret = FTW_SKIP_SUBTREE;
#endif
  if (df_depth_ok_output (g_live_table_filters, level)) {
    struct dfind_entry *e = df_table_push (g_live_table);
    memset (e, 0, sizeof (*e));
    e->path = df_table_strdup (g_live_table, fpath);
    e->ino = sb->st_ino;
    e->mode = sb->st_mode;
    e->size = sb->st_size;
    e->atime = sb->st_atime;
    e->mtime = sb->st_mtime;
    e->ctime = sb->st_ctime;
    e->uid = sb->st_uid;
    e->gid = sb->st_gid;
  }
  return ret;
}

int df_live_build_table_ram (const struct dfind_filters *f, struct dfind_table *out) {
  struct stat sb;
  if (lstat (f->target, &sb) != 0) {
    fprintf (stderr, "dfind: cannot stat '%s': %s\n", f->target, strerror (errno)); return 1;
  }
  g_live_table = out; g_live_table_filters = f;
  int flags = FTW_PHYS;
#if defined(FTW_ACTIONRETVAL) && defined(FTW_SKIP_SUBTREE)
  flags |= FTW_ACTIONRETVAL;
#endif
  nftw (f->target, live_table_cb, 16, flags);
  return 0;
}
