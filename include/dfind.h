/*
 * dfind - the fastest way to enumerate a filesystem.
 *
 * Shared types and the API between modules.  Module map:
 *
 *   util.c      memory helpers, growable vectors, arenas, byte buffers
 *   match.c     compiled name patterns and the filter predicates
 *   output.c    thread-safe buffered output (text / ndjson / csv / index)
 *   index.c     on-disk index ("--cache"): write and query
 *   walk.c      "live" mode: parallel directory walker (any filesystem)
 *   device.c    mount lookup, device/image probing, I/O tuning
 *   dirtab.c    directory table + path resolver shared by raw engines
 *   ext4.c      "-table" engine for ext2/3/4 (raw, sequential)
 *   ntfs.c      "-table" engine for NTFS ($MFT, raw, sequential)
 *   main.c      command line parsing and dispatch
 */
#ifndef DFIND_H
#define DFIND_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <limits.h>
#include <pthread.h>
#include <regex.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#define DFIND_VERSION "v6.0"

/* Returned by a raw engine that cannot handle this filesystem: the caller
 * should fall back to the live walker. */
#define DF_UNSUPPORTED (-2)

/* ====================================================================== */
/* util.c                                                                 */
/* ====================================================================== */

void df_die (const char *fmt, ...) __attribute__ ((noreturn, format (printf, 1, 2)));
void df_warn (const char *fmt, ...) __attribute__ ((format (printf, 1, 2)));
void *df_malloc (size_t n);
void *df_realloc (void *p, size_t n);
void *df_calloc (size_t n, size_t sz);
char *df_strdup (const char *s);

/* Number of online CPUs (at least 1). */
int df_ncpu (void);

/* Runs FN on N threads (the caller is thread 0).  Thread i receives
 * (char *) ARGS + i * STRIDE.  Returns when all have finished. */
void df_parallel (int n, void *(*fn) (void *), void *args, size_t stride);

/* Growable array of fixed-size elements. */
struct df_vec {
  void *data;
  size_t len;
  size_t cap;
  size_t elem;
};
void df_vec_init (struct df_vec *v, size_t elem_size);
void *df_vec_push (struct df_vec *v);       /* uninitialised new element  */
void df_vec_append (struct df_vec *v, const void *items, size_t n);
void df_vec_free (struct df_vec *v);
#define DF_VEC_AT(v, type, i) (((type *) (v)->data)[i])

/* Bump allocator; memory is never moved, so pointers stay valid. */
struct df_arena {
  char **blocks;     /* every block ever allocated (for freeing) */
  size_t nblocks;
  size_t cap_blocks;
  char *cur;         /* active block                             */
  size_t used;       /* bytes used in the active block           */
};
void *df_arena_alloc (struct df_arena *a, size_t n);
char *df_arena_copy (struct df_arena *a, const char *s, size_t n); /* adds NUL */
void df_arena_free (struct df_arena *a);

/* Growable byte buffer. */
struct df_buf {
  char *data;
  size_t len;
  size_t cap;
};
void df_buf_grow (struct df_buf *b, size_t extra);
void df_buf_free (struct df_buf *b);

static inline void
df_buf_put (struct df_buf *b, const void *p, size_t n)
{
  if (b->cap - b->len < n + 1)
    df_buf_grow (b, n + 1);
  memcpy (b->data + b->len, p, n);
  b->len += n;
}

static inline void
df_buf_putc (struct df_buf *b, char c)
{
  if (b->cap - b->len < 2)
    df_buf_grow (b, 2);
  b->data[b->len++] = c;
}

void df_buf_put_u64 (struct df_buf *b, uint64_t v);
void df_buf_put_i64 (struct df_buf *b, int64_t v);

/* ====================================================================== */
/* match.c                                                                */
/* ====================================================================== */

/* A glob compiled to the cheapest equivalent test.  Patterns such as
 * "*.log", "report*", "*cache*" and "exact" never reach fnmatch(). */
enum df_pat_kind {
  DF_PAT_NONE,     /* filter not set: always matches */
  DF_PAT_ANY,      /* "*"                            */
  DF_PAT_LITERAL,  /* "name"                         */
  DF_PAT_PREFIX,   /* "name*"                        */
  DF_PAT_SUFFIX,   /* "*name"                        */
  DF_PAT_CONTAINS, /* "*name*"                       */
  DF_PAT_GLOB      /* anything else: fnmatch()       */
};

struct df_pattern {
  enum df_pat_kind kind;
  int icase;
  char *text; /* literal part (lower-cased when icase) */
  size_t len;
  char *glob; /* original pattern, for DF_PAT_GLOB     */
};

void df_pattern_compile (struct df_pattern *p, const char *src, int icase);
int df_pattern_match (const struct df_pattern *p, const char *s, size_t n);

enum df_cmp { DF_CMP_EQ, DF_CMP_GT, DF_CMP_LT };
struct df_numarg {
  int set;
  enum df_cmp cmp;
  long long val;
};

enum df_perm_kind { DF_PERM_NONE, DF_PERM_EXACT, DF_PERM_ALL, DF_PERM_ANY };
enum df_format { DF_TEXT, DF_NDJSON, DF_CSV, DF_INDEX };

/* Everything the user asked for, plus values derived from it. */
struct df_opts {
  const char *target;

  /* ---- filters ---- */
  struct df_pattern name, iname;   /* -name / -iname  (basename)  */
  struct df_pattern path, ipath;   /* -path / -ipath  (full path) */
  struct df_pattern lname, ilname; /* -lname / -ilname (symlink target) */
  regex_t regex;
  int regex_set;
  char type; /* 0 or one of f d l c b p s */
  int empty_only;
  struct df_numarg mtime, atime, ctime, size, uid, gid;
  long long size_unit; /* bytes per -size unit, default 1024 */
  enum df_perm_kind perm_kind;
  mode_t perm_mode;
  int newer_set;
  time_t newer_than;
  long mindepth, maxdepth; /* -1 = unlimited */
  time_t now;

  /* ---- derived by df_opts_finish() ---- */
  int need_path;        /* some filter looks at the full path          */
  int need_meta_filter; /* some filter needs size/times/owner/mode     */
  int need_link_filter; /* -lname / -ilname                            */
  int need_meta_out;    /* output format prints metadata               */

  /* ---- output ---- */
  enum df_format fmt;
  int print0;
  int dump;

  /* ---- engine selection ---- */
  int use_table;
  int force_live;
  const char *dev;
  const char *cache_path;
  int refresh;
  int progress;
  int verbose;
  int quiet;
  int threads; /* 0 = automatic */
};

void df_opts_init (struct df_opts *o);
void df_opts_finish (struct df_opts *o);
void df_parse_numarg (struct df_numarg *out, const char *s, long long *unit_out);
int df_parse_perm (const char *s, enum df_perm_kind *kind, mode_t *mode);

/* Metadata common to every backend. */
struct df_meta {
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;
  uint64_t size;
  int64_t atime;
  int64_t mtime;
  int64_t ctime;
};

char df_type_of_mode (mode_t m);
int df_depth_out_ok (const struct df_opts *o, long depth);
int df_depth_rec_ok (const struct df_opts *o, long child_depth);
int df_name_ok (const struct df_opts *o, const char *name, size_t n);
int df_path_ok (const struct df_opts *o, const char *path, size_t n);
int df_link_ok (const struct df_opts *o, const char *target, size_t n);
const char *df_basename (const char *path, size_t len, size_t *out_len);

/* Evaluates -mtime/-atime/-ctime/-size/-uid/-gid/-perm/-newer/-empty (the
 * file part).  Directories always pass -empty here; the caller decides
 * directory emptiness because only the walker/engine knows it. */
int df_meta_ok (const struct df_opts *o, const struct df_meta *m);

/* ====================================================================== */
/* output.c                                                               */
/* ====================================================================== */

struct df_sink {
  int fd;
  enum df_format fmt;
  char eol;
  pthread_mutex_t lock;
};

struct df_entry {
  const char *path;
  size_t path_len;
  uint64_t ino;
  struct df_meta m;
  const char *link; /* symlink target or NULL */
  size_t link_len;
  long depth;      /* depth below the search root (index files) */
  int dir_empty;   /* directories only (index files)            */
};

/* One per thread: lines are collected locally and written in big blocks. */
struct df_out {
  struct df_sink *sink;
  struct df_buf buf;
};

void df_sink_init (struct df_sink *s, int fd, enum df_format fmt, int print0);
void df_out_init (struct df_out *o, struct df_sink *s);
void df_out_free (struct df_out *o);
void df_out_flush (struct df_out *o);

/* Fast path for plain text: writes "dir/name" + terminator. */
void df_out_path (struct df_out *o, const char *dir, size_t dir_len,
                  const char *name, size_t name_len);
/* Writes one entry in the sink's format. */
void df_out_entry (struct df_out *o, const struct df_entry *e);

/* ====================================================================== */
/* index.c  (--cache)                                                     */
/* ====================================================================== */

int df_index_begin (struct df_sink *sink, const char *root);
int df_index_query (const char *file, const struct df_opts *o, struct df_sink *sink);
/* Returns 1 when FILE is a valid index built for ROOT. */
int df_index_usable (const char *file, const char *root);

/* ====================================================================== */
/* device.c                                                               */
/* ====================================================================== */

enum df_fs { DF_FS_OTHER, DF_FS_EXT, DF_FS_NTFS };

struct df_dev {
  char path[PATH_MAX]; /* block device or image */
  char rel[PATH_MAX];  /* directory inside the filesystem ("" = root) */
  enum df_fs fs;
  int rotational;
  int probe_errno; /* errno from opening the device (0 = readable) */
};

/* Finds the device backing TARGET through /proc/self/mountinfo. */
int df_dev_for_target (const char *target, struct df_dev *out);
/* Uses an explicit device/image (--dev); TARGET is a path inside it. */
int df_dev_from_image (const char *image, const char *target, struct df_dev *out);
/* Worker threads that keep this device busy without thrashing it. */
int df_io_threads (const struct df_dev *dev, int requested);

/* ====================================================================== */
/* dirtab.c : directory table + path resolver (shared by raw engines)     */
/* ====================================================================== */

struct df_dirrec {
  uint64_t ino;
  uint64_t parent;
  const char *name; /* not NUL terminated */
  uint32_t name_len;
  uint16_t seq;        /* NTFS record sequence (0 = unchecked) */
  uint16_t parent_seq; /* sequence the child recorded for parent */
};

struct df_dirtab {
  const struct df_dirrec **slots;
  size_t mask;
  struct df_vec *sources; /* per-thread vectors of struct df_dirrec */
  size_t nsources;
};

void df_dirtab_build (struct df_dirtab *t, struct df_vec *sources, size_t nsources);
void df_dirtab_free (struct df_dirtab *t);
const struct df_dirrec *df_dirtab_get (const struct df_dirtab *t, uint64_t ino);
/* Linear scan: used once per path component to locate the search root. */
const struct df_dirrec *df_dirtab_find_child (const struct df_dirtab *t, uint64_t parent,
                                              const char *name, size_t n);

/* Turns directory numbers into paths below the search root.  One per thread. */
struct df_resolver {
  const struct df_dirtab *tab;
  uint64_t root_ino;
  const char *display_root;
  size_t display_len;
  const struct df_dirrec **stack;
  size_t stack_cap;
  struct df_buf path;   /* path of last resolved directory */
  uint64_t last_dir;
  long last_depth;
  int last_valid;
};
void df_resolver_init (struct df_resolver *r, const struct df_dirtab *t, uint64_t root_ino,
                       const char *display_root);
void df_resolver_free (struct df_resolver *r);
/* Returns the depth of DIR below the root (0 = the root itself) and leaves
 * its path in r->path; -1 when DIR is outside the root or orphaned. */
long df_resolve_dir (struct df_resolver *r, uint64_t dir_ino);

/* A name found while scanning raw metadata, awaiting path resolution. */
struct df_cand {
  uint64_t ino;
  uint64_t parent;
  const char *name; /* NUL terminated, lives in the producer's arena */
  uint32_t name_len;
  char type;
  const struct df_meta *meta; /* NULL: ask the engine (ops->meta) */
  const char *link;           /* symlink target when the engine knows it */
};

/* Engine-specific questions asked while emitting candidates. */
struct df_final_ops {
  void *ctx;
  int (*dir_empty) (void *ctx, uint64_t ino);
  /* fills M (and LINK when it is a symlink and fmt needs it); returns 0 on success */
  int (*meta) (void *ctx, const struct df_cand *c, struct df_meta *m, char *link, size_t link_cap);
};

/* Emits every candidate (multi-threaded) that survives depth/path filters. */
void df_emit_candidates (const struct df_opts *o, struct df_sink *sink, const struct df_dirtab *tab,
                         uint64_t root_ino, const char *display_root,
                         struct df_vec *cand_vecs, size_t nvecs, const struct df_final_ops *ops,
                         int nthreads);

/* ====================================================================== */
/* Engines                                                                */
/* ====================================================================== */

int df_walk_run (const struct df_opts *o, struct df_sink *sink);
int df_ext4_run (const struct df_opts *o, const struct df_dev *dev, struct df_sink *sink);
int df_ntfs_run (const struct df_opts *o, const struct df_dev *dev, struct df_sink *sink);

#endif /* DFIND_H */
