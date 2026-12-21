/* ext4.c - the "-table" engine for ext2/ext3/ext4.
 *
 * Nothing here walks the directory tree.  The filesystem is read in the
 * order it lies on disk, in big sequential reads, by several threads:
 *
 *   pass 1  every group's inode table is swept.  Directory inodes yield the
 *           list of blocks that hold their entries; per-inode filters
 *           (size, times, owner, ...) are evaluated on the spot.
 *   pass 2  all directory blocks are sorted by position and read in
 *           coalesced runs.  Each entry is parsed straight from the read
 *           buffer; entries that pass the cheap filters become candidates,
 *           directories also feed the directory table.
 *   pass 3  candidates are joined with the directory table (dirtab.c) and
 *           printed.  Paths are only ever built for real matches.
 *
 * The device is read through the page cache, so a mounted filesystem is seen
 * with its latest metadata.  Supported: extents and block maps, 32/64-bit,
 * flex_bg, meta_bg, htree, metadata_csum, inline_data, any block size.
 * Encrypted directories are skipped (their names are ciphertext). */

#include "dfind.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <unistd.h>

/* ---------------------------------------------------------------------- */
/* On-disk format                                                         */
/* ---------------------------------------------------------------------- */

#define SB_OFFSET 1024
#define SB_MAGIC 0xEF53
#define ROOT_INO 2

/* feature flags */
#define COMPAT_SPARSE_SUPER2 0x0200
#define INCOMPAT_COMPRESSION 0x0001
#define INCOMPAT_JOURNAL_DEV 0x0008
#define INCOMPAT_META_BG 0x0010
#define INCOMPAT_64BIT 0x0080
#define RO_COMPAT_SPARSE_SUPER 0x0001
#define RO_COMPAT_GDT_CSUM 0x0010
#define RO_COMPAT_METADATA_CSUM 0x0400

/* group descriptor flags */
#define BG_INODE_UNINIT 0x0001

/* inode flags */
#define INODE_ENCRYPT_FL 0x00000800
#define INODE_EXTENTS_FL 0x00080000
#define INODE_INLINE_DATA_FL 0x10000000

#define EXTENT_MAGIC 0xF30A
#define XATTR_MAGIC 0xEA020000u
#define NONEMPTY_FLAG 0x80 /* stored in itype[] of a directory with entries */

/* ---------------------------------------------------------------------- */
/* Little-endian field access                                             */
/* ---------------------------------------------------------------------- */

static inline uint16_t
le16 (const uint8_t *p)
{
  return (uint16_t) (p[0] | (p[1] << 8));
}

static inline uint32_t
le32 (const uint8_t *p)
{
  return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

/* ---------------------------------------------------------------------- */
/* State                                                                  */
/* ---------------------------------------------------------------------- */

struct ext_group {
  uint64_t inode_table; /* block number */
  uint32_t unused;      /* inodes at the end of the table never used */
  uint16_t flags;
};

struct ext_extent {
  uint64_t block; /* first physical block */
  uint32_t len;   /* in blocks            */
  uint32_t dir;   /* owning directory     */
};

struct ext_fs {
  int fd;
  const struct df_opts *o;
  int nthreads;

  uint32_t block_size, inode_size, inodes_per_group, blocks_per_group;
  uint32_t first_data_block, inodes_count, groups_count;
  uint64_t blocks_count;
  uint32_t compat, incompat, ro_compat;
  unsigned desc_size;
  int have_group_csum; /* itable_unused / INODE_UNINIT are trustworthy */
  struct ext_group *groups;

  /* per-inode tables, indexed by inode number */
  uint8_t *itype;         /* type char (| NONEMPTY_FLAG for directories) */
  uint8_t *bits;          /* 1 bit: inode passed every per-inode filter  */
  struct df_meta *store;  /* full metadata, only when output needs it    */
  int need_bits;

  atomic_uint next_group;
  atomic_size_t next_run;
  struct ext_extent *sorted;
  struct ext_run *runs;
  size_t nruns;
};

struct ext_run {
  size_t first, last; /* extents [first, last) */
  uint64_t start;     /* byte range read */
  uint64_t end;
};

/* One per thread; vectors are merged after each pass. */
struct ext_thread {
  struct ext_fs *fs;
  uint8_t *buf;
  struct df_vec extents; /* struct ext_extent */
  struct df_vec dirs;    /* struct df_dirrec  */
  struct df_vec cands;   /* struct df_cand    */
  struct df_vec inline_dirs; /* struct ext_inline_blob, parsed after pass 1 */
  struct df_arena names;
};

/* Entries stored inside a directory inode.  Their children's inodes may not
 * have been scanned yet, so parsing waits until pass 1 is complete. */
struct ext_inline_blob {
  uint32_t dir;
  const uint8_t *data;
  size_t len;
};

#define CHUNK_BYTES (4u << 20)  /* inode table read size       */
#define RUN_MAX (8u << 20)      /* directory block read size   */
#define RUN_GAP (128u << 10)    /* gaps this small are read through */

/* ---------------------------------------------------------------------- */
/* Small helpers                                                          */
/* ---------------------------------------------------------------------- */

static int
pread_full (int fd, void *buf, size_t n, uint64_t off)
{
  char *p = buf;
  while (n > 0)
    {
      ssize_t r = pread (fd, p, n, (off_t) off);
      if (r < 0 && errno == EINTR)
        continue;
      if (r <= 0)
        return -1;
      p += r;
      n -= (size_t) r;
      off += (uint64_t) r;
    }
  return 0;
}

static char
dirent_type_char (unsigned ft)
{
  switch (ft)
    {
    case 1: return 'f';
    case 2: return 'd';
    case 3: return 'c';
    case 4: return 'b';
    case 5: return 'p';
    case 6: return 's';
    case 7: return 'l';
    default: return 0;
    }
}

static inline int
bit_get (const uint8_t *bits, uint32_t i)
{
  return (bits[i >> 3] >> (i & 7)) & 1;
}

static inline void
bit_set (uint8_t *bits, uint32_t i)
{
  bits[i >> 3] |= (uint8_t) (1u << (i & 7));
}

/* ---------------------------------------------------------------------- */
/* Opening the filesystem                                                 */
/* ---------------------------------------------------------------------- */

static int
power_of (uint32_t n, uint32_t p)
{
  while (n % p == 0)
    n /= p;
  return n == 1;
}

static int
group_has_super (const struct ext_fs *fs, uint32_t g)
{
  if (g == 0)
    return 1;
  if (!(fs->ro_compat & RO_COMPAT_SPARSE_SUPER))
    return 1;
  if (g == 1)
    return 1;
  return (g & 1) && (power_of (g, 3) || power_of (g, 5) || power_of (g, 7));
}

/* Where is descriptor block K of the group descriptor table? */
static uint64_t
descriptor_block (const struct ext_fs *fs, const uint8_t *sb, uint32_t k)
{
  uint32_t first_meta_bg = le32 (sb + 0x104);
  if (!(fs->incompat & INCOMPAT_META_BG) || k < first_meta_bg)
    return (uint64_t) fs->first_data_block + k + 1;
  uint32_t per_block = fs->block_size / fs->desc_size;
  uint32_t g = k * per_block;
  return (uint64_t) fs->first_data_block + (uint64_t) g * fs->blocks_per_group
         + (group_has_super (fs, g) ? 1 : 0);
}

static int
ext_open (struct ext_fs *fs, const struct df_dev *dev)
{
  fs->fd = open (dev->path, O_RDONLY | O_CLOEXEC);
  if (fs->fd < 0)
    {
      df_warn ("cannot open %s: %s%s", dev->path, strerror (errno),
               errno == EACCES ? " (raw table mode needs root)" : "");
      return DF_UNSUPPORTED;
    }

  uint8_t sb[1024];
  if (pread_full (fs->fd, sb, sizeof sb, SB_OFFSET) != 0 || le16 (sb + 56) != SB_MAGIC)
    {
      df_warn ("%s: no ext2/3/4 superblock", dev->path);
      return DF_UNSUPPORTED;
    }

  uint32_t log_bs = le32 (sb + 24);
  if (log_bs > 6)
    return DF_UNSUPPORTED;
  fs->block_size = 1024u << log_bs;
  fs->inodes_count = le32 (sb + 0);
  fs->first_data_block = le32 (sb + 20);
  fs->blocks_per_group = le32 (sb + 32);
  fs->inodes_per_group = le32 (sb + 40);
  uint32_t rev = le32 (sb + 76);
  fs->inode_size = rev >= 1 ? le16 (sb + 88) : 128;
  fs->compat = le32 (sb + 92);
  fs->incompat = le32 (sb + 96);
  fs->ro_compat = le32 (sb + 100);
  fs->blocks_count = le32 (sb + 4);
  fs->desc_size = 32;
  if (fs->incompat & INCOMPAT_64BIT)
    {
      fs->desc_size = le16 (sb + 254);
      fs->blocks_count |= (uint64_t) le32 (sb + 0x150) << 32;
    }

  if ((fs->incompat & (INCOMPAT_COMPRESSION | INCOMPAT_JOURNAL_DEV))
      || ((fs->compat & COMPAT_SPARSE_SUPER2) && (fs->incompat & INCOMPAT_META_BG)))
    {
      df_warn ("%s: unsupported ext feature set", dev->path);
      return DF_UNSUPPORTED;
    }
  if (fs->blocks_per_group == 0 || fs->inodes_per_group == 0 || fs->inodes_per_group % 8 != 0
      || fs->inode_size < 128 || fs->inode_size > fs->block_size
      || (fs->inode_size & (fs->inode_size - 1)) || fs->desc_size < 32
      || fs->desc_size > fs->block_size || (fs->desc_size & (fs->desc_size - 1)))
    {
      df_warn ("%s: corrupt superblock", dev->path);
      return DF_UNSUPPORTED;
    }

  fs->groups_count = (uint32_t) ((fs->blocks_count - fs->first_data_block + fs->blocks_per_group - 1)
                                 / fs->blocks_per_group);
  if ((uint64_t) fs->groups_count * fs->inodes_per_group < fs->inodes_count)
    {
      df_warn ("%s: inconsistent group geometry", dev->path);
      return DF_UNSUPPORTED;
    }
  fs->have_group_csum = (fs->ro_compat & (RO_COMPAT_GDT_CSUM | RO_COMPAT_METADATA_CSUM)) != 0;

  /* Group descriptors. */
  fs->groups = df_calloc (fs->groups_count, sizeof *fs->groups);
  uint32_t per_block = fs->block_size / fs->desc_size;
  uint32_t desc_blocks = (fs->groups_count + per_block - 1) / per_block;
  uint8_t *blk = df_malloc (fs->block_size);
  for (uint32_t k = 0; k < desc_blocks; k++)
    {
      uint64_t loc = descriptor_block (fs, sb, k);
      if (pread_full (fs->fd, blk, fs->block_size, loc * fs->block_size) != 0)
        {
          df_warn ("%s: cannot read group descriptors", dev->path);
          free (blk);
          return DF_UNSUPPORTED;
        }
      for (uint32_t i = 0; i < per_block && k * per_block + i < fs->groups_count; i++)
        {
          const uint8_t *d = blk + (size_t) i * fs->desc_size;
          struct ext_group *g = &fs->groups[k * per_block + i];
          g->inode_table = le32 (d + 8);
          g->flags = le16 (d + 18);
          g->unused = le16 (d + 0x1C);
          if (fs->desc_size >= 64)
            {
              g->inode_table |= (uint64_t) le32 (d + 0x28) << 32;
              g->unused |= (uint32_t) le16 (d + 0x32) << 16;
            }
        }
    }
  free (blk);
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Inode decoding                                                         */
/* ---------------------------------------------------------------------- */

/* Seconds from a 32-bit field plus the 2 epoch bits in its "extra" word. */
static int64_t
inode_time (const struct ext_fs *fs, const uint8_t *raw, size_t lo, size_t extra)
{
  int64_t sec = (int32_t) le32 (raw + lo);
  if (fs->inode_size > 128)
    {
      size_t extra_isize = le16 (raw + 128);
      if (extra + 4 <= 128 + extra_isize && extra + 4 <= fs->inode_size)
        sec += (int64_t) (le32 (raw + extra) & 3) << 32;
    }
  return sec;
}

static void
inode_meta (const struct ext_fs *fs, const uint8_t *raw, struct df_meta *m)
{
  m->mode = le16 (raw);
  m->uid = le16 (raw + 2) | ((uint32_t) le16 (raw + 120) << 16);
  m->gid = le16 (raw + 24) | ((uint32_t) le16 (raw + 122) << 16);
  m->size = le32 (raw + 4) | ((uint64_t) le32 (raw + 108) << 32);
  m->atime = inode_time (fs, raw, 8, 140);
  m->ctime = inode_time (fs, raw, 12, 132);
  m->mtime = inode_time (fs, raw, 16, 136);
}

static int
read_inode (const struct ext_fs *fs, uint32_t ino, uint8_t *raw)
{
  if (ino == 0 || ino > fs->inodes_count)
    return -1;
  uint32_t g = (ino - 1) / fs->inodes_per_group;
  uint32_t idx = (ino - 1) % fs->inodes_per_group;
  uint64_t off = fs->groups[g].inode_table * fs->block_size + (uint64_t) idx * fs->inode_size;
  return pread_full (fs->fd, raw, fs->inode_size, off);
}

/* ---------------------------------------------------------------------- */
/* Block maps: which blocks hold a file's data                            */
/* ---------------------------------------------------------------------- */

static void
add_extent (const struct ext_fs *fs, struct df_vec *out, uint64_t block, uint64_t len, uint32_t dir)
{
  if (len == 0 || block == 0 || block >= fs->blocks_count)
    return;
  if (block + len > fs->blocks_count)
    len = fs->blocks_count - block;
  /* Coalesce with the previous extent of the same directory. */
  if (out->len > 0)
    {
      struct ext_extent *last = &DF_VEC_AT (out, struct ext_extent, out->len - 1);
      if (last->dir == dir && last->block + last->len == block && (uint64_t) last->len + len < UINT32_MAX)
        {
          last->len += (uint32_t) len;
          return;
        }
    }
  struct ext_extent *e = df_vec_push (out);
  e->block = block;
  e->len = (uint32_t) len;
  e->dir = dir;
}

static void
map_extent_node (const struct ext_fs *fs, const uint8_t *node, size_t size, uint32_t dir,
                 struct df_vec *out, int levels_left)
{
  if (size < 12 || le16 (node) != EXTENT_MAGIC)
    return;
  unsigned entries = le16 (node + 2);
  unsigned depth = le16 (node + 6);
  if (entries > (size - 12) / 12)
    entries = (unsigned) ((size - 12) / 12);

  for (unsigned i = 0; i < entries; i++)
    {
      const uint8_t *e = node + 12 + (size_t) i * 12;
      if (depth == 0)
        {
          uint32_t len = le16 (e + 4);
          if (len > 32768)
            len -= 32768; /* uninitialised extent */
          uint64_t start = le32 (e + 8) | ((uint64_t) le16 (e + 6) << 32);
          add_extent (fs, out, start, len, dir);
        }
      else if (levels_left > 0)
        {
          uint64_t leaf = le32 (e + 4) | ((uint64_t) le16 (e + 8) << 32);
          uint8_t *blk = df_malloc (fs->block_size);
          if (pread_full (fs->fd, blk, fs->block_size, leaf * fs->block_size) == 0)
            map_extent_node (fs, blk, fs->block_size, dir, out, levels_left - 1);
          free (blk);
        }
    }
}

/* Classic ext2/3 block map: 12 direct pointers + single/double/triple indirect. */
static void
map_indirect (const struct ext_fs *fs, uint32_t block, int level, uint32_t dir, struct df_vec *out)
{
  if (block == 0 || block >= fs->blocks_count)
    return;
  uint8_t *blk = df_malloc (fs->block_size);
  if (pread_full (fs->fd, blk, fs->block_size, (uint64_t) block * fs->block_size) == 0)
    {
      uint32_t n = fs->block_size / 4;
      for (uint32_t i = 0; i < n; i++)
        {
          uint32_t b = le32 (blk + (size_t) i * 4);
          if (b == 0)
            continue;
          if (level == 1)
            add_extent (fs, out, b, 1, dir);
          else
            map_indirect (fs, b, level - 1, dir, out);
        }
    }
  free (blk);
}

static void
map_blocks (const struct ext_fs *fs, const uint8_t *raw, uint32_t dir, struct df_vec *out)
{
  uint32_t flags = le32 (raw + 32);
  const uint8_t *iblock = raw + 40;
  if (flags & INODE_EXTENTS_FL)
    {
      map_extent_node (fs, iblock, 60, dir, out, 5);
      return;
    }
  for (int i = 0; i < 12; i++)
    add_extent (fs, out, le32 (iblock + 4 * i), 1, dir);
  map_indirect (fs, le32 (iblock + 48), 1, dir, out);
  map_indirect (fs, le32 (iblock + 52), 2, dir, out);
  map_indirect (fs, le32 (iblock + 56), 3, dir, out);
}

/* Reads a symlink's target into OUT (NUL terminated); returns its length. */
static size_t
read_symlink (const struct ext_fs *fs, uint32_t ino, const uint8_t *raw, char *out, size_t cap)
{
  uint64_t size = le32 (raw + 4) | ((uint64_t) le32 (raw + 108) << 32);
  uint32_t flags = le32 (raw + 32);
  size_t n = size < cap - 1 ? (size_t) size : cap - 1;

  uint32_t acl_sectors = le32 (raw + 104) ? fs->block_size / 512 : 0;
  int fast = size < 60 && !(flags & INODE_INLINE_DATA_FL) && le32 (raw + 28) == acl_sectors;
  if (fast)
    {
      memcpy (out, raw + 40, n);
      out[n] = '\0';
      return n;
    }

  size_t got = 0;
  out[0] = '\0';
  if (flags & INODE_INLINE_DATA_FL)
    return 0; /* symlinks longer than the inode that are inline: not supported */
  struct df_vec ex;
  df_vec_init (&ex, sizeof (struct ext_extent));
  map_blocks (fs, raw, ino, &ex);
  if (ex.len > 0)
    {
      uint8_t *blk = df_malloc (fs->block_size);
      uint64_t first = DF_VEC_AT (&ex, struct ext_extent, 0).block;
      if (pread_full (fs->fd, blk, fs->block_size, first * fs->block_size) == 0)
        {
          got = n < fs->block_size ? n : fs->block_size;
          memcpy (out, blk, got);
          out[got] = '\0';
        }
      free (blk);
    }
  df_vec_free (&ex);
  return got;
}

/* ---------------------------------------------------------------------- */
/* Directory entries                                                      */
/* ---------------------------------------------------------------------- */

static void
visit_entry (struct ext_thread *t, uint32_t dir, uint32_t ino, const char *name, unsigned nlen,
             unsigned file_type)
{
  const struct ext_fs *fs = t->fs;
  const struct df_opts *o = fs->o;
  if (ino > fs->inodes_count)
    return;

  char type = dirent_type_char (file_type);
  if (!type)
    type = (char) (fs->itype[ino] & ~NONEMPTY_FLAG); /* no d_type: ask the inode */
  if (!type)
    return; /* points at a free inode */

  int is_dir = type == 'd';
  int want = (!o->type || o->type == type) && df_name_ok (o, name, nlen)
             && (!fs->need_bits || bit_get (fs->bits, ino));
  if (!is_dir && !want)
    return;

  const char *copy = df_arena_copy (&t->names, name, nlen);
  if (is_dir)
    {
      struct df_dirrec *d = df_vec_push (&t->dirs);
      d->ino = ino;
      d->parent = dir;
      d->name = copy;
      d->name_len = nlen;
      d->seq = d->parent_seq = 0;
    }
  if (want)
    {
      struct df_cand *c = df_vec_push (&t->cands);
      c->ino = ino;
      c->parent = dir;
      c->name = copy;
      c->name_len = nlen;
      c->type = type;
      c->meta = NULL;
      c->link = NULL;
    }
}

/* Decodes a rec_len field (blocks of 64 KiB and more use an escape). */
static inline size_t
decode_rec_len (unsigned raw, size_t block_size)
{
  if (block_size < 65536)
    return raw;
  if (raw == 0 || raw == 65535)
    return 65536;
  return (raw & 65532u) | ((raw & 3u) << 16);
}

static void
parse_dirents (struct ext_thread *t, uint32_t dir, const uint8_t *p, size_t len)
{
  const struct ext_fs *fs = t->fs;
  size_t off = 0;
  int saw_entry = 0;

  while (off + 8 <= len)
    {
      uint32_t ino = le32 (p + off);
      size_t rec_len = decode_rec_len (le16 (p + off + 4), fs->block_size);
      unsigned nlen = p[off + 6];
      unsigned ftype = p[off + 7];
      if (rec_len < 8 || (rec_len & 3) || off + rec_len > len)
        break; /* corrupt block: stop, do not guess */

      if (ino != 0 && nlen != 0 && 8 + nlen <= rec_len)
        {
          const char *name = (const char *) p + off + 8;
          int dot = nlen == 1 && name[0] == '.';
          int dotdot = nlen == 2 && name[0] == '.' && name[1] == '.';
          if (!dot && !dotdot)
            {
              saw_entry = 1;
              visit_entry (t, dir, ino, name, nlen, ftype);
            }
        }
      off += rec_len;
    }

  if (saw_entry && dir <= fs->inodes_count)
    __atomic_fetch_or (&fs->itype[dir], NONEMPTY_FLAG, __ATOMIC_RELAXED);
}

/* inline_data: entries live in i_block (after a 4 byte parent number) and,
 * if they do not fit, in the "system.data" extended attribute.  The raw bytes
 * are copied and parsed once pass 1 has classified every inode. */
static void
defer_inline_blob (struct ext_thread *t, uint32_t dir, const uint8_t *p, size_t len)
{
  struct ext_inline_blob *b = df_vec_push (&t->inline_dirs);
  uint8_t *copy = df_arena_alloc (&t->names, len);
  memcpy (copy, p, len);
  b->dir = dir;
  b->data = copy;
  b->len = len;
}

static void
collect_inline_dir (struct ext_thread *t, uint32_t dir, const uint8_t *raw)
{
  const struct ext_fs *fs = t->fs;
  defer_inline_blob (t, dir, raw + 40 + 4, 60 - 4);

  if (fs->inode_size <= 128)
    return;
  size_t xoff = 128 + le16 (raw + 128);
  if (xoff + 4 > fs->inode_size || le32 (raw + xoff) != XATTR_MAGIC)
    return;
  const uint8_t *first = raw + xoff + 4;
  const uint8_t *end = raw + fs->inode_size;
  for (const uint8_t *e = first; e + 16 <= end && le32 (e) != 0;)
    {
      unsigned name_len = e[0];
      unsigned name_index = e[1];
      unsigned value_offs = le16 (e + 2);
      unsigned value_size = le32 (e + 8);
      const char *name = (const char *) e + 16;
      if (e + 16 + name_len > end)
        break;
      if (name_index == 7 && name_len == 4 && memcmp (name, "data", 4) == 0)
        {
          if (first + value_offs + value_size <= end && value_size > 0)
            defer_inline_blob (t, dir, first + value_offs, value_size);
          break;
        }
      e += (16 + name_len + 3) & ~3u;
    }
}

/* ---------------------------------------------------------------------- */
/* Pass 1: inode tables                                                   */
/* ---------------------------------------------------------------------- */

static void
visit_inode (struct ext_thread *t, uint32_t ino, const uint8_t *raw)
{
  struct ext_fs *fs = t->fs;
  const struct df_opts *o = fs->o;

  uint16_t mode = le16 (raw);
  uint16_t links = le16 (raw + 26);
  if (mode == 0 || links == 0)
    return; /* free inode */
  char type = df_type_of_mode (mode);
  if (!type)
    return;
  if (type == 'd' && le32 (raw + 20) != 0)
    return; /* directory with a deletion time: gone */

  fs->itype[ino] = (uint8_t) type;

  if (fs->need_bits || fs->store)
    {
      struct df_meta m;
      inode_meta (fs, raw, &m);
      if (fs->store)
        fs->store[ino] = m;
      if (fs->need_bits)
        {
          int ok = !o->need_meta_filter || df_meta_ok (o, &m);
          if (ok && o->need_link_filter)
            {
              char target[PATH_MAX];
              size_t n = type == 'l' ? read_symlink (fs, ino, raw, target, sizeof target) : 0;
              ok = type == 'l' && df_link_ok (o, target, n);
            }
          if (ok)
            bit_set (fs->bits, ino);
        }
    }

  if (type != 'd')
    return;
  uint32_t flags = le32 (raw + 32);
  if (flags & INODE_ENCRYPT_FL)
    return;
  if (flags & INODE_INLINE_DATA_FL)
    collect_inline_dir (t, ino, raw);
  else
    map_blocks (fs, raw, ino, &t->extents);
}

static void
scan_group (struct ext_thread *t, uint32_t g)
{
  struct ext_fs *fs = t->fs;
  const struct ext_group *grp = &fs->groups[g];
  if (fs->have_group_csum && (grp->flags & BG_INODE_UNINIT))
    return;

  uint32_t used = fs->inodes_per_group;
  if (fs->have_group_csum && grp->unused <= used)
    used -= grp->unused; /* the tail of the table was never touched */
  if (used == 0)
    return;
  if (grp->inode_table == 0 || grp->inode_table >= fs->blocks_count)
    return;

  uint32_t per_chunk = CHUNK_BYTES / fs->inode_size;
  uint64_t base = grp->inode_table * fs->block_size;
  uint32_t first_ino = g * fs->inodes_per_group + 1;

  for (uint32_t done = 0; done < used; done += per_chunk)
    {
      uint32_t n = used - done < per_chunk ? used - done : per_chunk;
      if (pread_full (fs->fd, t->buf, (size_t) n * fs->inode_size,
                      base + (uint64_t) done * fs->inode_size) != 0)
        {
          df_warn ("read error in inode table of group %u", g);
          return;
        }
      for (uint32_t i = 0; i < n; i++)
        {
          uint32_t ino = first_ino + done + i;
          if (ino > fs->inodes_count)
            return;
          visit_inode (t, ino, t->buf + (size_t) i * fs->inode_size);
        }
    }
}

static void *
pass1_worker (void *arg)
{
  struct ext_thread *t = arg;
  for (;;)
    {
      uint32_t g = atomic_fetch_add (&t->fs->next_group, 1);
      if (g >= t->fs->groups_count)
        break;
      scan_group (t, g);
    }
  return NULL;
}

/* ---------------------------------------------------------------------- */
/* Pass 2: directory blocks                                               */
/* ---------------------------------------------------------------------- */

static int
extent_cmp (const void *a, const void *b)
{
  const struct ext_extent *x = a, *y = b;
  return (x->block > y->block) - (x->block < y->block);
}

/* Sorts all extents by position and groups them into large reads. */
static void
plan_runs (struct ext_fs *fs, struct df_vec *all)
{
  qsort (all->data, all->len, sizeof (struct ext_extent), extent_cmp);

  /* Split giant extents so a single read stays below RUN_MAX. */
  uint32_t max_blocks = RUN_MAX / fs->block_size;
  struct df_vec split;
  df_vec_init (&split, sizeof (struct ext_extent));
  const struct ext_extent *src = all->data;
  for (size_t i = 0; i < all->len; i++)
    {
      struct ext_extent e = src[i];
      while (e.len > max_blocks)
        {
          struct ext_extent piece = { e.block, max_blocks, e.dir };
          df_vec_append (&split, &piece, 1);
          e.block += max_blocks;
          e.len -= max_blocks;
        }
      df_vec_append (&split, &e, 1);
    }
  df_vec_free (all);

  fs->sorted = split.data;
  struct df_vec runs;
  df_vec_init (&runs, sizeof (struct ext_run));
  for (size_t i = 0; i < split.len;)
    {
      struct ext_run *r = df_vec_push (&runs);
      r->first = i;
      r->start = fs->sorted[i].block * fs->block_size;
      r->end = r->start + (uint64_t) fs->sorted[i].len * fs->block_size;
      i++;
      while (i < split.len)
        {
          uint64_t s = fs->sorted[i].block * fs->block_size;
          uint64_t e = s + (uint64_t) fs->sorted[i].len * fs->block_size;
          if (s > r->end + RUN_GAP || (e > r->end ? e : r->end) - r->start > RUN_MAX)
            break;
          if (e > r->end)
            r->end = e;
          i++;
        }
      r->last = i;
    }
  fs->runs = runs.data;
  fs->nruns = runs.len;
}

static void *
pass2_worker (void *arg)
{
  struct ext_thread *t = arg;
  struct ext_fs *fs = t->fs;
  for (;;)
    {
      size_t i = atomic_fetch_add (&fs->next_run, 1);
      if (i >= fs->nruns)
        break;
      const struct ext_run *r = &fs->runs[i];
      if (pread_full (fs->fd, t->buf, (size_t) (r->end - r->start), r->start) != 0)
        {
          df_warn ("read error in directory blocks at byte %llu", (unsigned long long) r->start);
          continue;
        }
      for (size_t k = r->first; k < r->last; k++)
        {
          const struct ext_extent *e = &fs->sorted[k];
          const uint8_t *p = t->buf + (e->block * fs->block_size - r->start);
          for (uint32_t b = 0; b < e->len; b++)
            parse_dirents (t, e->dir, p + (size_t) b * fs->block_size, fs->block_size);
        }
    }
  return NULL;
}

/* ---------------------------------------------------------------------- */
/* Pass 3 callbacks                                                       */
/* ---------------------------------------------------------------------- */

static int
final_dir_empty (void *ctx, uint64_t ino)
{
  const struct ext_fs *fs = ctx;
  return !(fs->itype[ino] & NONEMPTY_FLAG);
}

static int
final_meta (void *ctx, const struct df_cand *c, struct df_meta *m, char *link, size_t cap)
{
  const struct ext_fs *fs = ctx;
  *m = fs->store[c->ino];
  link[0] = '\0';
  if (c->type == 'l')
    {
      uint8_t *raw = df_malloc (fs->inode_size);
      if (read_inode (fs, (uint32_t) c->ino, raw) == 0)
        read_symlink (fs, (uint32_t) c->ino, raw, link, cap);
      free (raw);
    }
  return 0;
}

/* Reports the search root itself when it passes the filters. */
static void
emit_root (struct ext_fs *fs, struct df_sink *sink, const char *display_root, uint32_t root_ino)
{
  const struct df_opts *o = fs->o;
  if (!df_depth_out_ok (o, 0) || (o->type && o->type != 'd') || o->need_link_filter)
    return;
  size_t blen;
  const char *base = df_basename (display_root, strlen (display_root), &blen);
  if (!df_name_ok (o, base, blen))
    return;
  if (o->need_path && !df_path_ok (o, display_root, strlen (display_root)))
    return;

  uint8_t *raw = df_malloc (fs->inode_size);
  struct df_entry e = { .path = display_root, .path_len = strlen (display_root), .ino = root_ino };
  if (read_inode (fs, root_ino, raw) == 0)
    inode_meta (fs, raw, &e.m);
  free (raw);
  e.m.mode = S_IFDIR | (e.m.mode & 07777);
  e.dir_empty = final_dir_empty (fs, root_ino);

  if (o->need_meta_filter && !df_meta_ok (o, &e.m))
    return;
  if (o->empty_only && !e.dir_empty)
    return;

  struct df_out out;
  df_out_init (&out, sink);
  df_out_entry (&out, &e);
  df_out_free (&out);
}

/* ---------------------------------------------------------------------- */
/* Entry point                                                            */
/* ---------------------------------------------------------------------- */

static void
progress (const struct df_opts *o, const char *what)
{
  if (o->progress)
    fprintf (stderr, "dfind: ext: %s\n", what);
}

int
df_ext4_run (const struct df_opts *o, const struct df_dev *dev, struct df_sink *sink)
{
  struct ext_fs fs;
  memset (&fs, 0, sizeof fs);
  fs.o = o;
  int rc = ext_open (&fs, dev);
  if (rc != 0)
    return rc;

  fs.nthreads = df_io_threads (dev, o->threads);
  fs.itype = df_calloc ((size_t) fs.inodes_count + 1, 1);
  fs.need_bits = o->need_meta_filter || o->need_link_filter;
  if (fs.need_bits)
    fs.bits = df_calloc ((size_t) fs.inodes_count / 8 + 2, 1);
  if (o->need_meta_out)
    fs.store = df_calloc ((size_t) fs.inodes_count + 1, sizeof *fs.store);

  struct ext_thread *th = df_calloc ((size_t) fs.nthreads, sizeof *th);
  size_t buf_size = RUN_MAX > CHUNK_BYTES ? RUN_MAX : CHUNK_BYTES;
  for (int i = 0; i < fs.nthreads; i++)
    {
      th[i].fs = &fs;
      th[i].buf = df_malloc (buf_size + fs.block_size);
      df_vec_init (&th[i].extents, sizeof (struct ext_extent));
      df_vec_init (&th[i].dirs, sizeof (struct df_dirrec));
      df_vec_init (&th[i].cands, sizeof (struct df_cand));
      df_vec_init (&th[i].inline_dirs, sizeof (struct ext_inline_blob));
    }

  /* ---- pass 1 ---- */
  progress (o, "pass 1/3: inode tables");
  atomic_init (&fs.next_group, 0);
  df_parallel (fs.nthreads, pass1_worker, th, sizeof *th);

  /* Inline directories (rare): every inode is classified now. */
  for (int i = 0; i < fs.nthreads; i++)
    {
      const struct ext_inline_blob *b = th[i].inline_dirs.data;
      for (size_t k = 0; k < th[i].inline_dirs.len; k++)
        parse_dirents (&th[i], b[k].dir, b[k].data, b[k].len);
      df_vec_free (&th[i].inline_dirs);
    }

  /* ---- pass 2 ---- */
  struct df_vec all;
  df_vec_init (&all, sizeof (struct ext_extent));
  for (int i = 0; i < fs.nthreads; i++)
    {
      df_vec_append (&all, th[i].extents.data, th[i].extents.len);
      df_vec_free (&th[i].extents);
    }
  plan_runs (&fs, &all);
  if (o->progress)
    fprintf (stderr, "dfind: ext: pass 2/3: %zu directory block runs\n", fs.nruns);
  atomic_init (&fs.next_run, 0);
  df_parallel (fs.nthreads, pass2_worker, th, sizeof *th);
  for (int i = 0; i < fs.nthreads; i++)
    free (th[i].buf);

  /* ---- pass 3 ---- */
  progress (o, "pass 3/3: resolving paths");
  struct df_vec *dir_vecs = df_calloc ((size_t) fs.nthreads, sizeof *dir_vecs);
  struct df_vec *cand_vecs = df_calloc ((size_t) fs.nthreads, sizeof *cand_vecs);
  for (int i = 0; i < fs.nthreads; i++)
    {
      dir_vecs[i] = th[i].dirs;
      cand_vecs[i] = th[i].cands;
    }
  struct df_dirtab tab;
  df_dirtab_build (&tab, dir_vecs, (size_t) fs.nthreads);

  /* Locate the search root inside the directory table. */
  uint32_t root_ino = ROOT_INO;
  char *rel = df_strdup (dev->rel);
  for (char *save = NULL, *comp = strtok_r (rel, "/", &save); comp; comp = strtok_r (NULL, "/", &save))
    {
      const struct df_dirrec *d = df_dirtab_find_child (&tab, root_ino, comp, strlen (comp));
      if (!d)
        {
          df_warn ("'%s' not found in the filesystem on %s", dev->rel, dev->path);
          rc = 1;
          goto out;
        }
      root_ino = (uint32_t) d->ino;
    }
  free (rel);
  rel = NULL;

  emit_root (&fs, sink, o->target, root_ino);
  struct df_final_ops ops = { .ctx = &fs, .dir_empty = final_dir_empty, .meta = final_meta };
  df_emit_candidates (o, sink, &tab, root_ino, o->target, cand_vecs, (size_t) fs.nthreads, &ops,
                      fs.nthreads);
out:
  free (rel);
  return rc;
}
