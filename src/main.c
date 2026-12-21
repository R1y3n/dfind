/* main.c - command line parsing and engine selection. */

#include "dfind.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/vfs.h>
#include <unistd.h>

#define FUSE_SUPER_MAGIC_ 0x65735546
#define NTFS_SB_MAGIC_ 0x5346544e

static void
usage (FILE *to)
{
  fputs (
    "dfind " DFIND_VERSION " - fast filesystem search\n"
    "\n"
    "Usage: dfind [PATH] [options]\n"
    "\n"
    "Engine:\n"
    "  (default)           parallel live walk; works on every filesystem.\n"
    "                      NTFS volumes are scanned through their $MFT automatically\n"
    "                      when the device is readable (root).\n"
    "  -table              scan ext2/3/4 or NTFS metadata directly from the device\n"
    "                      (root).  Sequential and parallel; fastest on big or cold trees.\n"
    "  -live               never use the raw device, always walk\n"
    "  --dev DEVICE        device or image holding the filesystem; PATH is then a\n"
    "                      path inside it\n"
    "  --cache FILE        build an index once, answer later queries from it instantly\n"
    "  --refresh           rebuild the --cache index\n"
    "  -j N                worker threads (default: automatic)\n"
    "  --progress          report what the raw engines are doing\n"
    "  -q                  do not report unreadable directories\n"
    "\n"
    "Tests (all must match):\n"
    "  -name GLOB  -iname GLOB      basename\n"
    "  -path GLOB  -ipath GLOB      whole path\n"
    "  -regex RE   -iregex RE       whole path, POSIX extended (searches, not anchored)\n"
    "  -lname GLOB -ilname GLOB     symlink target\n"
    "  -type f|d|l|c|b|p|s\n"
    "  -empty\n"
    "  -size [+-]N[ckMGb]           default unit KiB, rounded up\n"
    "  -mtime/-atime/-ctime [+-]N   days\n"
    "  -uid/-gid [+-]N   -perm [-/]MODE   -newer FILE\n"
    "  -mindepth N  -maxdepth N\n"
    "\n"
    "Output:\n"
    "  -print0   --format text|ndjson|csv   -dump (list everything, ignore tests)\n"
    "\n"
    "Output order is unspecified (many threads); pipe through sort if needed.\n",
    to);
}

static const char *
need_arg (int *i, int argc, char **argv)
{
  if (*i + 1 >= argc)
    df_die ("%s needs an argument", argv[*i]);
  return argv[++*i];
}

static void
set_regex (struct df_opts *o, const char *pat, int icase)
{
  if (o->regex_set)
    df_die ("only one of -regex / -iregex may be given");
  if (regcomp (&o->regex, pat, REG_EXTENDED | REG_NOSUB | (icase ? REG_ICASE : 0)) != 0)
    df_die ("invalid regular expression '%s'", pat);
  o->regex_set = 1;
}

/* Clears every test: used for --cache builds and -dump. */
static void
clear_filters (struct df_opts *o)
{
  memset (&o->name, 0, sizeof o->name);
  memset (&o->iname, 0, sizeof o->iname);
  memset (&o->path, 0, sizeof o->path);
  memset (&o->ipath, 0, sizeof o->ipath);
  memset (&o->lname, 0, sizeof o->lname);
  memset (&o->ilname, 0, sizeof o->ilname);
  o->regex_set = 0;
  o->type = 0;
  o->empty_only = 0;
  memset (&o->mtime, 0, sizeof o->mtime);
  memset (&o->atime, 0, sizeof o->atime);
  memset (&o->ctime, 0, sizeof o->ctime);
  memset (&o->size, 0, sizeof o->size);
  memset (&o->uid, 0, sizeof o->uid);
  memset (&o->gid, 0, sizeof o->gid);
  o->perm_kind = DF_PERM_NONE;
  o->newer_set = 0;
}

/* ---------------------------------------------------------------------- */
/* Engine selection                                                       */
/* ---------------------------------------------------------------------- */

/* Is the search root on NTFS (kernel driver or FUSE)?  Those are the
 * filesystems where a live walk is slowest and the raw scan pays off most. */
static int
looks_like_ntfs (const char *target)
{
  struct statfs sf;
  return statfs (target, &sf) == 0
         && ((unsigned long) sf.f_type == FUSE_SUPER_MAGIC_ || (unsigned long) sf.f_type == NTFS_SB_MAGIC_
             || (unsigned long) sf.f_type == 0x7366746e /* ntfs3 */);
}

static int
run_engine (const struct df_opts *o, struct df_sink *sink)
{
  struct stat st;
  if (lstat (o->target, &st) != 0 || !S_ISDIR (st.st_mode) || o->force_live)
    return df_walk_run (o, sink);

  int explicit_table = o->use_table || o->dev;
  int auto_table = !explicit_table && looks_like_ntfs (o->target);
  if (!explicit_table && !auto_table)
    return df_walk_run (o, sink);

  struct df_dev dev;
  int have_dev = o->dev ? df_dev_from_image (o->dev, o->target, &dev) == 0
                        : df_dev_for_target (o->target, &dev) == 0;
  if (!have_dev)
    {
      if (explicit_table)
        df_warn ("cannot find the device behind '%s'; walking instead", o->target);
      return df_walk_run (o, sink);
    }
  /* The automatic path only applies to NTFS and stays quiet when it cannot. */
  if (auto_table && dev.fs != DF_FS_NTFS)
    return df_walk_run (o, sink);
  if (auto_table && dev.probe_errno)
    {
      if (o->verbose)
        df_warn ("NTFS raw scan unavailable (%s); using the slow FUSE walk",
                 strerror (dev.probe_errno));
      return df_walk_run (o, sink);
    }

  int rc = DF_UNSUPPORTED;
  if (dev.fs == DF_FS_EXT)
    rc = df_ext4_run (o, &dev, sink);
  else if (dev.fs == DF_FS_NTFS)
    rc = df_ntfs_run (o, &dev, sink);
  else
    {
      if (dev.probe_errno)
        df_warn ("cannot read %s: %s%s", dev.path, strerror (dev.probe_errno),
                 dev.probe_errno == EACCES ? " (raw table mode needs root)" : "");
      else
        df_warn ("%s: no raw reader for this filesystem", dev.path);
    }

  if (rc == DF_UNSUPPORTED)
    {
      if (o->dev)
        {
          df_warn ("cannot use %s directly", o->dev);
          return 1;
        }
      df_warn ("falling back to the live walk");
      return df_walk_run (o, sink);
    }
  return rc;
}

/* Builds the --cache index with every filter off and full metadata. */
static int
build_index (const struct df_opts *user, const char *file)
{
  struct df_opts o = *user;
  clear_filters (&o);
  o.mindepth = o.maxdepth = -1;
  o.fmt = DF_INDEX;
  o.print0 = 0;
  o.dump = 0;
  df_opts_finish (&o);

  char tmp[PATH_MAX];
  snprintf (tmp, sizeof tmp, "%s.tmp.%d", file, (int) getpid ());
  int fd = open (tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0)
    {
      df_warn ("cannot create '%s': %s", tmp, strerror (errno));
      return 1;
    }
  struct df_sink sink;
  df_sink_init (&sink, fd, DF_INDEX, 0);
  int rc = df_index_begin (&sink, o.target);
  if (rc == 0)
    rc = run_engine (&o, &sink);
  close (fd);
  if (rc != 0 || rename (tmp, file) != 0)
    {
      unlink (tmp);
      return rc ? rc : 1;
    }
  return 0;
}

/* ---------------------------------------------------------------------- */
/* main                                                                   */
/* ---------------------------------------------------------------------- */

int
main (int argc, char **argv)
{
  struct df_opts o;
  df_opts_init (&o);

  const char *name = NULL, *iname = NULL, *path = NULL, *ipath = NULL, *lname = NULL, *ilname = NULL;
  int first = 1;

  if (argc >= 2 && (!strcmp (argv[1], "--help") || !strcmp (argv[1], "-h")))
    {
      usage (stdout);
      return 0;
    }
  if (argc >= 2 && !strcmp (argv[1], "--version"))
    {
      printf ("dfind %s\n", DFIND_VERSION);
      return 0;
    }
  o.target = ".";
  if (argc >= 2 && argv[1][0] != '-')
    {
      o.target = argv[1];
      first = 2;
    }

  for (int i = first; i < argc; i++)
    {
      const char *a = argv[i];
      if (!strcmp (a, "-table"))
        o.use_table = 1;
      else if (!strcmp (a, "-live"))
        o.force_live = 1;
      else if (!strcmp (a, "--dev"))
        o.dev = need_arg (&i, argc, argv);
      else if (!strcmp (a, "--cache"))
        o.cache_path = need_arg (&i, argc, argv);
      else if (!strcmp (a, "--refresh"))
        o.refresh = 1;
      else if (!strcmp (a, "--ram") || !strcmp (a, "-print"))
        ; /* accepted for compatibility; nothing to do */
      else if (!strcmp (a, "--progress"))
        o.progress = 1;
      else if (!strcmp (a, "--verbose"))
        o.verbose = 1;
      else if (!strcmp (a, "-q") || !strcmp (a, "--quiet"))
        o.quiet = 1;
      else if (!strcmp (a, "-j") || !strcmp (a, "--threads"))
        o.threads = atoi (need_arg (&i, argc, argv));
      else if (!strcmp (a, "-name"))
        name = need_arg (&i, argc, argv);
      else if (!strcmp (a, "-iname"))
        iname = need_arg (&i, argc, argv);
      else if (!strcmp (a, "-path") || !strcmp (a, "-wholename"))
        path = need_arg (&i, argc, argv);
      else if (!strcmp (a, "-ipath"))
        ipath = need_arg (&i, argc, argv);
      else if (!strcmp (a, "-lname"))
        lname = need_arg (&i, argc, argv);
      else if (!strcmp (a, "-ilname"))
        ilname = need_arg (&i, argc, argv);
      else if (!strcmp (a, "-regex"))
        set_regex (&o, need_arg (&i, argc, argv), 0);
      else if (!strcmp (a, "-iregex"))
        set_regex (&o, need_arg (&i, argc, argv), 1);
      else if (!strcmp (a, "-type"))
        {
          const char *v = need_arg (&i, argc, argv);
          if (!v[0] || v[1] || !strchr ("fdlcbps", v[0]))
            df_die ("-type expects one of f d l c b p s");
          o.type = v[0];
        }
      else if (!strcmp (a, "-empty"))
        o.empty_only = 1;
      else if (!strcmp (a, "-perm"))
        {
          if (df_parse_perm (need_arg (&i, argc, argv), &o.perm_kind, &o.perm_mode) != 0)
            df_die ("bad -perm argument");
        }
      else if (!strcmp (a, "-uid"))
        df_parse_numarg (&o.uid, need_arg (&i, argc, argv), NULL);
      else if (!strcmp (a, "-gid"))
        df_parse_numarg (&o.gid, need_arg (&i, argc, argv), NULL);
      else if (!strcmp (a, "-size"))
        df_parse_numarg (&o.size, need_arg (&i, argc, argv), &o.size_unit);
      else if (!strcmp (a, "-mtime"))
        df_parse_numarg (&o.mtime, need_arg (&i, argc, argv), NULL);
      else if (!strcmp (a, "-atime"))
        df_parse_numarg (&o.atime, need_arg (&i, argc, argv), NULL);
      else if (!strcmp (a, "-ctime"))
        df_parse_numarg (&o.ctime, need_arg (&i, argc, argv), NULL);
      else if (!strcmp (a, "-newer"))
        {
          const char *ref = need_arg (&i, argc, argv);
          struct stat sb;
          if (stat (ref, &sb) != 0)
            df_die ("-newer: cannot stat '%s'", ref);
          o.newer_set = 1;
          o.newer_than = sb.st_mtime;
        }
      else if (!strcmp (a, "-maxdepth"))
        o.maxdepth = atol (need_arg (&i, argc, argv));
      else if (!strcmp (a, "-mindepth"))
        o.mindepth = atol (need_arg (&i, argc, argv));
      else if (!strcmp (a, "-print0"))
        o.print0 = 1;
      else if (!strcmp (a, "-dump"))
        o.dump = 1;
      else if (!strcmp (a, "--format"))
        {
          const char *v = need_arg (&i, argc, argv);
          if (!strcmp (v, "text"))
            o.fmt = DF_TEXT;
          else if (!strcmp (v, "ndjson"))
            o.fmt = DF_NDJSON;
          else if (!strcmp (v, "csv"))
            o.fmt = DF_CSV;
          else
            df_die ("unknown --format '%s'", v);
        }
      else
        {
          fprintf (stderr, "dfind: unrecognized argument '%s'\n\n", a);
          usage (stderr);
          return 2;
        }
    }

  df_pattern_compile (&o.name, name, 0);
  df_pattern_compile (&o.iname, iname, 1);
  df_pattern_compile (&o.path, path, 0);
  df_pattern_compile (&o.ipath, ipath, 1);
  df_pattern_compile (&o.lname, lname, 0);
  df_pattern_compile (&o.ilname, ilname, 1);
  if (o.dump)
    clear_filters (&o);
  df_opts_finish (&o);

  if (o.cache_path)
    {
      int rc = 0;
      if (o.refresh || !df_index_usable (o.cache_path, o.target))
        rc = build_index (&o, o.cache_path);
      if (rc != 0)
        return rc;
      struct df_sink sink;
      df_sink_init (&sink, 1, o.fmt, o.print0);
      return df_index_query (o.cache_path, &o, &sink);
    }

  struct df_sink sink;
  df_sink_init (&sink, 1, o.fmt, o.print0);
  return run_engine (&o, &sink);
}
