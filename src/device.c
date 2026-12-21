/* device.c - finding and probing the block device behind a path.
 *
 * The raw engines read the device directly, so we must know (a) which
 * device holds the search root, (b) where the root is inside that
 * filesystem, (c) what kind of filesystem it is (decided from on-disk magic,
 * never from the mount type string), and (d) whether the disk is rotational
 * so that we do not thrash a hard drive with parallel seeks. */

#include "dfind.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* ---------------------------------------------------------------------- */
/* Filesystem probing                                                     */
/* ---------------------------------------------------------------------- */

static enum df_fs
probe_magic (const char *path, int *err)
{
  *err = 0;
  int fd = open (path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    {
      *err = errno;
      return DF_FS_OTHER;
    }
  unsigned char b[2048];
  ssize_t n = pread (fd, b, sizeof b, 0);
  close (fd);
  if (n < 0)
    {
      *err = errno;
      return DF_FS_OTHER;
    }
  if (n >= 1024 + 58 && b[1024 + 56] == 0x53 && b[1024 + 57] == 0xEF)
    return DF_FS_EXT;
  if (n >= 11 && memcmp (b + 3, "NTFS    ", 8) == 0)
    return DF_FS_NTFS;
  return DF_FS_OTHER;
}

static int
read_int_file (const char *path, int *value)
{
  FILE *f = fopen (path, "r");
  if (!f)
    return -1;
  int ok = fscanf (f, "%d", value) == 1;
  fclose (f);
  return ok ? 0 : -1;
}

static int
is_rotational (const char *dev)
{
  struct stat st;
  if (stat (dev, &st) != 0 || !S_ISBLK (st.st_mode))
    return 0; /* image files behave like fast storage */
  char p[PATH_MAX];
  int v;
  snprintf (p, sizeof p, "/sys/dev/block/%u:%u/queue/rotational", major (st.st_rdev),
            minor (st.st_rdev));
  if (read_int_file (p, &v) == 0)
    return v;
  /* A partition keeps the queue attributes in its parent disk. */
  snprintf (p, sizeof p, "/sys/dev/block/%u:%u/../queue/rotational", major (st.st_rdev),
            minor (st.st_rdev));
  return read_int_file (p, &v) == 0 ? v : 0;
}

int
df_io_threads (const struct df_dev *dev, int requested)
{
  if (requested > 0)
    return requested;
  if (dev->rotational)
    return 2; /* one reader streams, one parses */
  int n = df_ncpu () * 2;
  return n < 4 ? 4 : n > 32 ? 32 : n;
}

/* ---------------------------------------------------------------------- */
/* Paths                                                                  */
/* ---------------------------------------------------------------------- */

/* Joins A and B (both may be empty) into OUT, then removes leading, doubled
 * and trailing slashes and "." components: the result is a clean relative
 * path ("" = the filesystem root). */
static void
make_relative (char *out, size_t cap, const char *a, const char *b)
{
  char tmp[2 * PATH_MAX + 2];
  snprintf (tmp, sizeof tmp, "%s/%s", a, b);
  size_t o = 0;
  const char *p = tmp;
  while (*p)
    {
      while (*p == '/')
        p++;
      const char *s = p;
      while (*p && *p != '/')
        p++;
      size_t n = (size_t) (p - s);
      if (n == 0 || (n == 1 && s[0] == '.'))
        continue;
      if (o + n + 2 > cap)
        break;
      if (o)
        out[o++] = '/';
      memcpy (out + o, s, n);
      o += n;
    }
  out[o] = '\0';
}

/* Decodes the \040-style octal escapes of /proc/self/mountinfo. */
static void
unescape_mount (char *s)
{
  char *w = s;
  for (const char *r = s; *r; r++)
    {
      if (r[0] == '\\' && r[1] >= '0' && r[1] <= '3' && r[2] >= '0' && r[2] <= '7' && r[3] >= '0'
          && r[3] <= '7')
        {
          *w++ = (char) (((r[1] - '0') << 6) | ((r[2] - '0') << 3) | (r[3] - '0'));
          r += 3;
        }
      else
        *w++ = *r;
    }
  *w = '\0';
}

struct mount_entry {
  char root[PATH_MAX];
  char mountpoint[PATH_MAX];
  char source[PATH_MAX];
  unsigned maj, min;
};

static int
find_mount (const char *resolved, struct mount_entry *best)
{
  FILE *fp = fopen ("/proc/self/mountinfo", "r");
  if (!fp)
    return -1;
  char *line = NULL;
  size_t cap = 0;
  size_t best_len = 0;
  int found = 0;

  while (getline (&line, &cap, fp) != -1)
    {
      /* id parent maj:min root mountpoint opts [optional...] - fstype source superopts */
      char *tok[32];
      int n = 0;
      char *save = NULL;
      for (char *t = strtok_r (line, " \n", &save); t && n < 32; t = strtok_r (NULL, " \n", &save))
        tok[n++] = t;
      int dash = -1;
      for (int i = 6; i < n; i++)
        if (strcmp (tok[i], "-") == 0)
          {
            dash = i;
            break;
          }
      if (dash < 0 || dash + 2 >= n)
        continue;

      char mp[PATH_MAX];
      snprintf (mp, sizeof mp, "%s", tok[4]);
      unescape_mount (mp);
      size_t mlen = strlen (mp);
      int match = strcmp (mp, "/") == 0
                  || (strncmp (resolved, mp, mlen) == 0
                      && (resolved[mlen] == '\0' || resolved[mlen] == '/'));
      if (!match || mlen < best_len)
        continue;

      best_len = mlen;
      found = 1;
      snprintf (best->mountpoint, sizeof best->mountpoint, "%s", mp);
      snprintf (best->root, sizeof best->root, "%s", tok[3]);
      unescape_mount (best->root);
      snprintf (best->source, sizeof best->source, "%s", tok[dash + 2]);
      unescape_mount (best->source);
      best->maj = best->min = 0;
      sscanf (tok[2], "%u:%u", &best->maj, &best->min);
    }
  free (line);
  fclose (fp);
  return found ? 0 : -1;
}

/* ---------------------------------------------------------------------- */
/* Public                                                                 */
/* ---------------------------------------------------------------------- */

int
df_dev_for_target (const char *target, struct df_dev *out)
{
  memset (out, 0, sizeof *out);
  char resolved[PATH_MAX];
  if (!realpath (target, resolved))
    return -1;

  struct mount_entry me;
  if (find_mount (resolved, &me) != 0)
    return -1;

  /* "/dev/root" and friends do not exist as nodes: use major:minor. */
  struct stat st;
  if (me.source[0] == '/' && stat (me.source, &st) == 0)
    snprintf (out->path, sizeof out->path, "%s", me.source);
  else
    snprintf (out->path, sizeof out->path, "/dev/block/%u:%u", me.maj, me.min);

  /* Path inside the filesystem = mount's own root + position under the mountpoint. */
  const char *below = resolved + (strcmp (me.mountpoint, "/") == 0 ? 0 : strlen (me.mountpoint));
  make_relative (out->rel, sizeof out->rel, me.root, below);

  out->fs = probe_magic (out->path, &out->probe_errno);
  out->rotational = is_rotational (out->path);
  return 0;
}

int
df_dev_from_image (const char *image, const char *target, struct df_dev *out)
{
  memset (out, 0, sizeof *out);
  snprintf (out->path, sizeof out->path, "%s", image);
  make_relative (out->rel, sizeof out->rel, "", target);
  out->fs = probe_magic (out->path, &out->probe_errno);
  out->rotational = is_rotational (out->path);
  return 0;
}
