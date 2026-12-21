/* match.c - compiled name patterns and the filter predicates.
 *
 * Every backend funnels its candidates through these functions, so the
 * semantics of -name/-type/-size/... are defined exactly once. */

#include "dfind.h"

#include <fnmatch.h>

/* ---------------------------------------------------------------------- */
/* Patterns                                                               */
/* ---------------------------------------------------------------------- */

static inline unsigned char
ascii_lower (unsigned char c)
{
  return (c >= 'A' && c <= 'Z') ? (unsigned char) (c + 32) : c;
}

/* Does S[0..n) equal TEXT[0..n)?  TEXT is already lower-case when icase. */
static int
bytes_equal (const char *s, const char *text, size_t n, int icase)
{
  if (!icase)
    return memcmp (s, text, n) == 0;
  for (size_t i = 0; i < n; i++)
    if (ascii_lower ((unsigned char) s[i]) != (unsigned char) text[i])
      return 0;
  return 1;
}

static int
contains_icase (const char *s, size_t n, const char *text, size_t m)
{
  if (m == 0)
    return 1;
  if (n < m)
    return 0;
  for (size_t i = 0; i + m <= n; i++)
    if (bytes_equal (s + i, text, m, 1))
      return 1;
  return 0;
}

void
df_pattern_compile (struct df_pattern *p, const char *src, int icase)
{
  memset (p, 0, sizeof *p);
  if (!src)
    {
      p->kind = DF_PAT_NONE;
      return;
    }

  p->icase = icase;
  p->glob = df_strdup (src);
  p->kind = DF_PAT_GLOB;

  /* Bracket expressions and escapes need the real fnmatch(). */
  if (strpbrk (src, "?[\\"))
    return;

  size_t begin = 0;
  size_t end = strlen (src);
  int lead = 0;
  int trail = 0;
  while (begin < end && src[begin] == '*')
    {
      lead = 1;
      begin++;
    }
  while (end > begin && src[end - 1] == '*')
    {
      trail = 1;
      end--;
    }
  if (memchr (src + begin, '*', end - begin))
    return; /* interior '*': general glob */

  if (begin == end && (lead || trail))
    {
      p->kind = DF_PAT_ANY;
      return;
    }

  p->len = end - begin;
  p->text = df_malloc (p->len + 1);
  for (size_t i = 0; i < p->len; i++)
    p->text[i] = (char) (icase ? ascii_lower ((unsigned char) src[begin + i]) : src[begin + i]);
  p->text[p->len] = '\0';

  if (lead && trail)
    p->kind = DF_PAT_CONTAINS;
  else if (lead)
    p->kind = DF_PAT_SUFFIX;
  else if (trail)
    p->kind = DF_PAT_PREFIX;
  else
    p->kind = DF_PAT_LITERAL;
}

int
df_pattern_match (const struct df_pattern *p, const char *s, size_t n)
{
  switch (p->kind)
    {
    case DF_PAT_NONE:
    case DF_PAT_ANY:
      return 1;
    case DF_PAT_LITERAL:
      return n == p->len && bytes_equal (s, p->text, n, p->icase);
    case DF_PAT_PREFIX:
      return n >= p->len && bytes_equal (s, p->text, p->len, p->icase);
    case DF_PAT_SUFFIX:
      return n >= p->len && bytes_equal (s + n - p->len, p->text, p->len, p->icase);
    case DF_PAT_CONTAINS:
      if (p->icase)
        return contains_icase (s, n, p->text, p->len);
      return memmem (s, n, p->text, p->len) != NULL;
    case DF_PAT_GLOB:
      {
        /* fnmatch() needs a NUL-terminated string; names are short. */
        char stack[1024];
        char *tmp = n < sizeof stack ? stack : df_malloc (n + 1);
        memcpy (tmp, s, n);
        tmp[n] = '\0';
        int rc = fnmatch (p->glob, tmp, p->icase ? FNM_CASEFOLD : 0);
        if (tmp != stack)
          free (tmp);
        return rc == 0;
      }
    }
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Options                                                                */
/* ---------------------------------------------------------------------- */

void
df_opts_init (struct df_opts *o)
{
  memset (o, 0, sizeof *o);
  o->maxdepth = -1;
  o->mindepth = -1;
  o->size_unit = 1024;
  o->fmt = DF_TEXT;
  o->now = time (NULL);
}

/* Call after the command line is parsed: derives the cheap "what do we need"
 * flags that let the engines skip work. */
void
df_opts_finish (struct df_opts *o)
{
  o->need_path = o->path.kind != DF_PAT_NONE || o->ipath.kind != DF_PAT_NONE || o->regex_set;
  o->need_link_filter = o->lname.kind != DF_PAT_NONE || o->ilname.kind != DF_PAT_NONE;
  o->need_meta_filter = o->mtime.set || o->atime.set || o->ctime.set || o->size.set || o->uid.set
                        || o->gid.set || o->perm_kind != DF_PERM_NONE || o->newer_set
                        || o->empty_only;
  o->need_meta_out = o->fmt != DF_TEXT;
}

void
df_parse_numarg (struct df_numarg *out, const char *s, long long *unit_out)
{
  out->set = 1;
  out->cmp = DF_CMP_EQ;
  if (*s == '+')
    {
      out->cmp = DF_CMP_GT;
      s++;
    }
  else if (*s == '-')
    {
      out->cmp = DF_CMP_LT;
      s++;
    }
  char *end;
  out->val = strtoll (s, &end, 10);

  /* Optional size suffix (only -size passes unit_out). */
  if (unit_out && *end)
    {
      switch (*end)
        {
        case 'c': *unit_out = 1; break;
        case 'b': *unit_out = 512; break;
        case 'k': *unit_out = 1024; break;
        case 'M': *unit_out = 1024LL * 1024; break;
        case 'G': *unit_out = 1024LL * 1024 * 1024; break;
        default: break;
        }
    }
}

int
df_parse_perm (const char *s, enum df_perm_kind *kind, mode_t *mode)
{
  *kind = DF_PERM_EXACT;
  if (*s == '-')
    {
      *kind = DF_PERM_ALL;
      s++;
    }
  else if (*s == '/')
    {
      *kind = DF_PERM_ANY;
      s++;
    }
  char *end;
  long v = strtol (s, &end, 8);
  if (*end != '\0' || end == s)
    return -1;
  *mode = (mode_t) v;
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Predicates                                                             */
/* ---------------------------------------------------------------------- */

char
df_type_of_mode (mode_t m)
{
  switch (m & S_IFMT)
    {
    case S_IFREG: return 'f';
    case S_IFDIR: return 'd';
    case S_IFLNK: return 'l';
    case S_IFCHR: return 'c';
    case S_IFBLK: return 'b';
    case S_IFIFO: return 'p';
    case S_IFSOCK: return 's';
    default: return 0;
    }
}

int
df_depth_out_ok (const struct df_opts *o, long depth)
{
  if (o->mindepth >= 0 && depth < o->mindepth)
    return 0;
  if (o->maxdepth >= 0 && depth > o->maxdepth)
    return 0;
  return 1;
}

/* May we look inside a directory whose entries live at CHILD_DEPTH? */
int
df_depth_rec_ok (const struct df_opts *o, long child_depth)
{
  return o->maxdepth < 0 || child_depth < o->maxdepth;
}

int
df_name_ok (const struct df_opts *o, const char *name, size_t n)
{
  return df_pattern_match (&o->name, name, n) && df_pattern_match (&o->iname, name, n);
}

int
df_path_ok (const struct df_opts *o, const char *path, size_t n)
{
  if (!df_pattern_match (&o->path, path, n) || !df_pattern_match (&o->ipath, path, n))
    return 0;
  if (o->regex_set)
    {
      /* regexec() needs a terminated string; callers pass terminated paths
       * from their own buffers, so make sure of it. */
      return regexec (&o->regex, path, 0, NULL, 0) == 0;
    }
  return 1;
}

int
df_link_ok (const struct df_opts *o, const char *target, size_t n)
{
  return df_pattern_match (&o->lname, target, n) && df_pattern_match (&o->ilname, target, n);
}

const char *
df_basename (const char *path, size_t len, size_t *out_len)
{
  while (len > 1 && path[len - 1] == '/')
    len--;
  const char *slash = len ? memrchr (path, '/', len) : NULL;
  const char *base = slash ? slash + 1 : path;
  if (slash && len == 1)
    base = path + 1;
  *out_len = (size_t) (path + len - base);
  return base;
}

static int
num_ok (const struct df_numarg *n, long long actual)
{
  if (!n->set)
    return 1;
  switch (n->cmp)
    {
    case DF_CMP_GT: return actual > n->val;
    case DF_CMP_LT: return actual < n->val;
    default: return actual == n->val;
    }
}

int
df_meta_ok (const struct df_opts *o, const struct df_meta *m)
{
  if (o->empty_only)
    {
      if (S_ISREG (m->mode))
        {
          if (m->size != 0)
            return 0;
        }
      else if (!S_ISDIR (m->mode))
        return 0;
    }
  if (o->mtime.set && !num_ok (&o->mtime, (long long) (o->now - m->mtime) / 86400))
    return 0;
  if (o->atime.set && !num_ok (&o->atime, (long long) (o->now - m->atime) / 86400))
    return 0;
  if (o->ctime.set && !num_ok (&o->ctime, (long long) (o->now - m->ctime) / 86400))
    return 0;
  if (!num_ok (&o->uid, m->uid) || !num_ok (&o->gid, m->gid))
    return 0;
  if (o->size.set)
    {
      long long units = (long long) ((m->size + (uint64_t) o->size_unit - 1) / (uint64_t) o->size_unit);
      if (!num_ok (&o->size, units))
        return 0;
    }
  if (o->newer_set && m->mtime <= o->newer_than)
    return 0;
  if (o->perm_kind != DF_PERM_NONE)
    {
      mode_t bits = m->mode & 07777;
      switch (o->perm_kind)
        {
        case DF_PERM_EXACT:
          if (bits != o->perm_mode)
            return 0;
          break;
        case DF_PERM_ALL:
          if ((bits & o->perm_mode) != o->perm_mode)
            return 0;
          break;
        case DF_PERM_ANY:
          if (o->perm_mode && !(bits & o->perm_mode))
            return 0;
          break;
        default:
          break;
        }
    }
  return 1;
}
