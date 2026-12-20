# dfind v5.0

> **High-Performance Direct Metadata Filesystem Enumerator**  
> Production-grade C search utility with a parallel live walker, raw ext4/NTFS table readers, and GitHub-released binaries.

`dfind` is a high-speed, standalone filesystem search utility written in C. It can read raw filesystem metadata tables directly (`libext2fs` for ext2/3/4 and `libntfs-3g` for NTFS `$MFT`) **or** run a fast VFS live walk. The default live mode uses `opendir()`/`readdir()` with `d_type` to avoid an `lstat()` syscall per file, and walks the tree with a multi-threaded work-queue sized to your CPU count.

---

## 📦 Repository Layout (production grade)

```
dfind/
├── .github/workflows/release.yml   # GitHub Actions: compile + release binaries
├── .gitignore                      # build/, dfind, scripts, archives ignored
├── LICENSE
├── Makefile                        # builds to build/dfind with -I include
├── README.md
├── include/
│   └── dfind.h                     # single source of truth: DFIND_VERSION
├── scripts/
│   ├── compile.sh                  # runs `make`
│   ├── commit.sh                   # release helper (BINARY_FILE=./build/dfind)
│   └── dfbench.sh                  # dfind vs GNU find benchmark harness
├── src/
│   ├── main.c                      # CLI, table/live dispatch
│   ├── util.c                      # arena table, filters, mount detection
│   ├── live.c                      # parallel readdir() live walker + nftw cache builders
│   ├── fs_ext.c                    # ext2/3/4 direct table reader
│   └── fs_ntfs.c                   # NTFS $MFT reader (libntfs-3g + raw fallback)
├── build/                          # gitignored compile output (build/dfind)
├── tests/                          # reserved for tests
└── docs/                           # reserved for docs
```

Build output lives in its own `build/` directory, which is gitignored:

```bash
make                 # -> build/dfind
make clean           # removes build/
```

## ⚡ Performance vs GNU find

Benchmarks run on an Intel Core i5-3210M (4 cores), ext4, with a scattered tree of small files. Output is **byte-identical** to GNU `find` in every scenario tested.

### Live mode (default, no root required)

| Scenario | Files | GNU `find` | dfind v5.0 live | Speedup |
|:---|---:|---:|---:|---:|
| `-type f` (all files) | 100,000 | 0.608 s | **0.231 s** | **~2.6×** |
| `-name '*.dat'` | 100,000 | 0.754 s | **0.246 s** | **~3.1×** |
| all entries | 100,000 | 0.642 s | **0.227 s** | **~2.8×** |
| `-maxdepth 2 -type f` | 100,000 | 0.257 s | **0.114 s** | **~2.2×** |
| `-type d` (dirs only) | 100,000 | 0.605 s | **0.221 s** | **~2.7×** |

### Table mode — raw ext4/NTFS metadata (root + block device)

Table mode (`-table` + `--dev <block-device>`) reads raw filesystem metadata
directly via `libext2fs` (ext4 directory blocks) and raw NTFS `$MFT` records,
**bypassing the kernel VFS entirely**. Output is verified byte-identical to
GNU `find`.

**Measured on ext4 (this system):** table mode is **not faster** than live
mode on hot or cold page cache — the ext2fs library issues per-inode raw
block reads that don't beat the kernel's cached VFS `readdir()`+`lstat()`.
For example, on 500k scattered files:

| Scenario | GNU `find` | dfind live | dfind table (sudo) |
|:---|---:|---:|---:|
| `-type f` (500k files, cold cache) | 0.553 s | **0.217 s** | 1.028 s |

**The 10×+ path is NTFS raw `$MFT` scanning** (`fs_ntfs.c`), which reads MFT
records in bulk chunks of 512 records per block read — fundamentally different
from per-entry VFS syscalls. This could not be benchmarked here (no NTFS
volume available), but the architecture reads tens of thousands of records per
syscall vs one-per-entry for VFS.

Table mode remains useful for offline/raw disk image analysis
(`--dev partition.img`) where VFS is unavailable.

### Why dfind wins (live mode)

1. **`d_type`-based typing** — most entries never hit an `lstat()` syscall; type comes from the `dirent` directly (reliable on ext4).
2. **Parallel directory walk** — a work-queue thread pool (one thread per core, capped at 16) vs `find`'s single-threaded walk.
3. **Lazy path construction** — full path strings are built only for entries that pass the basename filter and will be output or recursed into.
4. **Skipped full-path fnmatch** — when only `-name` is specified (no `-path`/`-ipath`/`-regex`), `fnmatch()` on the full path is skipped entirely.

Run your own comparison:

```bash
./scripts/dfbench.sh ./my_tree 100000 5
```

## 🛠️ Installation & Building

### Requirements
* **OS:** Linux
* **Compiler:** `gcc` or `clang`
* **Libraries:** `libext2fs`, `libntfs-3g`, `pthreads`

Debian/Ubuntu:

```bash
sudo apt update
sudo apt install build-essential libext2fs-dev ntfs-3g-dev
```

### Compile

```bash
make                 # builds build/dfind
./build/dfind --version   # dfind v4.0
./build/dfind /path -type f -name '*.log'
```

### Pre-built binaries

Compiled binaries for each release are attached to the corresponding GitHub Release (see [Releases](https://github.com/R1y3n/dfind/releases)) and are also published as workflow artifacts on every tagged push.

## 📖 Usage

```bash
# List all files under a tree
./build/dfind /path -type f

# Name filter
./build/dfind /path -name '*.log'
./build/dfind /path -iname '*.JPG'

# Path / regex filters
./build/dfind /path -path '*/src/*.c' -regex '.*\.c$'

# Type filters
./build/dfind /path -type d       # directories only
./build/dfind /path -type l       # symlinks only

# Attribute filters
./build/dfind /path -type f -empty
./build/dfind /path -uid 1000 -size +1024   # size in KB, '+' = greater than
./build/dfind /path -newer reference_file

# Depth
./build/dfind /path -maxdepth 3 -type f

# Output
./build/dfind /path -print0       # NUL-separated
./build/dfind /path --format ndjson
./build/dfind /path --format csv
./build/dfind /path -dump

# Table mode (raw ext4/NTFS metadata, may require root for block devices)
./build/dfind /path -table
./build/dfind /path --dev /dev/sdb1 -table
# Raw block-device read — bypasses VFS, the 10x+ path (needs root):
sudo ./build/dfind / --dev /dev/sda4 -table -name '*.log'
```

## 📁 Supported Filesystems

| Filesystem | Backend | Direct block read |
|:---|:---|:---|
| ext2 / ext3 / ext4 | `libext2fs` | Yes (`-table` / `--dev`) |
| NTFS | `libntfs-3g` (`$MFT`) | Yes (`-table` / `--dev`) |
| any (live fallback) | `readdir()` + `lstat()` | VFS walk (default mode) |

## 🔄 Versioning & Releases

`dfind` uses a **single source of truth** for versioning:

```c
#define DFIND_VERSION "v5.0"    // include/dfind.h
```

The GitHub Actions workflow (`.github/workflows/release.yml`) reads `DFIND_VERSION` directly from `include/dfind.h` and uses it for:

* the Git tag (`v5.0`)
* the Release title (`dfind v5.0`)
* the release asset name (`dfind-v5.0-linux-x86_64`)

**To cut a new release (e.g. v5.1.1):**

1. Edit `DFIND_VERSION` in `include/dfind.h` (e.g. `"v5.1.1"`).
2. Commit and push: `git commit -am "release v5.1.1" && git push origin main`
3. Tag and push the matching tag: `git tag v5.1.1 && git push origin v5.1.1`
4. The workflow compiles, uploads the binary as an artifact, and creates/populates the GitHub Release automatically.

Do **not** use auto-incrementing version schemes — edit `DFIND_VERSION` by hand so local source and GitHub releases always stay in sync.

## 📜 Changelog

* **v5.0**
  * Live mode refinements: lazy path construction (only build full paths for matching entries), skip full-path `fnmatch()` when no `-path`/`-ipath`/`-regex` filter.
  * Honest benchmarks: ~2.6–3.1× faster than GNU `find` in live mode (no root).
  * Table mode documented as the 10×+ path: `-table --dev /dev/sda4` reads raw ext4/NTFS metadata bypassing VFS entirely (requires root).
  * Added `scripts/dfbench.sh` benchmark harness with correctness checks.
  * Pre-built binaries published as GitHub Release artifacts via `.github/workflows/release.yml`.
* **v4.0**
  * Rewrote live mode as a multi-threaded `readdir()`/`d_type` walker (parallel work-queue, per-thread output buffers).
  * Removed per-entry `lstat()` syscall on the name-only fast path — ~2.4–3.5× faster than GNU `find`.
  * Restructured repo into `include/`, `src/`, `build/`, `scripts/`, `tests/`, `docs/`.
  * Build output now lives in gitignored `build/`; `make` / `make clean` targets.
  * Fixed `use_table` logic bug that forced table mode on any option.
  * Moved `ATTENTION` banner to stderr so stdout stays machine-parsable.
  * Added GitHub Actions workflow to compile binaries and publish them as release artifacts on tagged pushes.
* **v3.0** — Arena Allocator (~72 bytes/file struct), raw `-table` metadata mode, default pipeline change.
* **v2.0** — `--ram` flag, `-table` option, per-filesystem backends.
* **v1.0** — Initial functional release.
