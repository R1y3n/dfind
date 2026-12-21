# dfind

A very fast `find` for Linux. Two engines, one command line.

| engine | flag | works on | idea |
|---|---|---|---|
| **live** | *(default)* | every filesystem | parallel walker: `openat()` relative to parent fds, 256 KB `getdents64`, compiled name tests |
| **table** | `-table` | ext2/3/4, NTFS (root) | never walks the tree: reads the filesystem's own tables in disk order, in big parallel sequential reads |
| **index** | `--cache FILE` | both | build once, answer later queries from a memory-mapped index in milliseconds |

No libraries are needed (the old `libext2fs` / `libntfs-3g` dependencies are gone):
`make` and a C compiler are enough.

```sh
make            # builds build/dfind
make test       # compares every result with GNU find
sudo dfind /mnt/data -name 'report*.pdf' -table
```

## How `-table` works

**ext2/3/4**: sweep every inode table sequentially (parallel, one group per task) to find directories and their blocks and to evaluate size/time/owner tests; sort all directory blocks by disk position and read them in coalesced runs; parse names straight out of the buffers; join matches with an in-memory directory table; build paths only for matches. Supports extents and block maps, 64bit, flex_bg, meta_bg, htree, metadata_csum, inline_data, any block size. Encrypted directories are skipped.

**NTFS**: the whole volume is listed by reading `$MFT` front to back (parallel chunks, update-sequence fixups checked, fragmented `$MFT` and `$ATTRIBUTE_LIST` handled). Every hard link is reported. Symlinks are recognised both as Interix files (what ntfs-3g writes) and as Windows reparse points.
NTFS on FUSE is detected automatically: the raw scan is used without `-table` when the device is readable (`-live` turns that off).

Hard drives are detected (`/sys/.../rotational`) and read with 2 threads instead of dozens, so the head does not thrash.

## Usage

```
dfind [PATH] [options]

  -table            raw device scan (ext2/3/4, NTFS; needs root)
  -live             never touch the device
  --dev DEVICE      device/image holding the fs; PATH is then a path inside it
  --cache FILE      build an index once, query it afterwards (--refresh rebuilds)
  -j N              threads        --progress   show what the raw engine does
  -q                hide "permission denied" notices

  -name -iname -path -ipath -regex -iregex -lname -ilname
  -type f|d|l|c|b|p|s   -empty   -size [+-]N[ckMGb]   -mtime/-atime/-ctime [+-]N
  -uid -gid -perm [-/]MODE   -newer FILE   -mindepth N -maxdepth N
  -print0   --format text|ndjson|csv   -dump
```

Notes
* Output order is unspecified (many threads). Pipe through `sort` if you need it.
* `-size N` counts KiB (rounded up) unless a suffix is given. `-regex` searches (not anchored).
* Exit status is 1 when something could not be read, like `find`.
* `-table` reads the device through the page cache, so a mounted filesystem is seen with its latest metadata. Run `e2fsck`/mount an unclean unmounted volume first.
* On NTFS the raw scan cannot see ntfs-3g's synthetic permissions (modes are 0755/0644, uid/gid 0) and cannot tell Interix FIFOs/sockets from regular files.
* A full table scan has a fixed cost. For very shallow queries (`-maxdepth 1..3`) the live engine is quicker.

## Layout of the code

```
include/dfind.h   every type and cross-module API, documented
src/util.c        vectors, arenas, byte buffers         src/match.c    name patterns + filters
src/output.c      buffered output, text/ndjson/csv      src/index.c    --cache index
src/walk.c        live engine                           src/device.c   mountinfo, probing, I/O tuning
src/dirtab.c      directory table + path resolver       src/ext4.c     ext engine
src/ntfs.c        NTFS engine                           src/main.c     CLI + engine selection
tests/run.sh      comparison with GNU find (live + 7 ext image variants)
```

## Measured (1 CPU VM, loop-mounted ext4, 1.8 M inodes, cold cache, needle 2,500 directories deep)

| | time | found it |
|---|---|---|
| GNU find | 8.0 s | yes |
| dfind v5 `-table` | 5.4 s | **no** (paths > PATH_MAX were silently dropped) |
| dfind v6 live | 6.1 s | yes |
| **dfind v6 `-table`** | **0.94 s** | yes |

Other cold-cache queries on the same volume: `-type f` 7.5 s (find) vs 2.1 s; `-name '*.json' -size +0` 10.9 s vs 0.87 s. Hot cache `-name '*.log'`: find 2.2 s, v5 `-table` 0.95 s, v6 `-table` 0.41 s. Index query over 1.8 M entries: 0.1 s. More cores and real SSD/NVMe parallelism widen the gap; on a hard disk the sequential layout matters even more.

## License
GPL-3.0, see LICENSE.
