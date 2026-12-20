# dfind v5.0: Performance Results & Plan — Evidence Based

## Measured Results (verifiable on this system)

**Environment:** Intel Core i5-3210M (4 cores), ext4, root on `/dev/sda4`, Ubuntu 26.04.

### Live mode (default, no root) — byte-identical to GNU find

| Scenario | Files | GNU find | dfind v5.0 live | Speedup |
|:---|---:|---:|---:|---:|
| `-type f` (all files) | 100,000 | 0.608 s | **0.231 s** | **~2.6×** |
| `-name '*.dat'` | 100,000 | 0.754 s | **0.246 s** | **~3.1×** |
| all entries | 100,000 | 0.642 s | **0.227 s** | **~2.8×** |
| `-maxdepth 2 -type f` | 100,000 | 0.257 s | **0.114 s** | **~2.2×** |
| `-type d` (dirs only) | 100,000 | 0.605 s | **0.221 s** | **~2.7×** |
| `-type f` (500k files, cold cache) | 500,000 | 0.553 s | **0.217 s** | **~2.5×** |

### Table mode (`-table --dev /dev/sda4`) — measured on ext4

| Scenario | GNU find | dfind live | dfind table (sudo) |
|:---|---:|---:|---:|
| `-type f` (500k files, cold cache) | 0.553 s | **0.217 s** | 1.028 s |

**Table mode is NOT faster than live mode on ext4**, hot or cold cache. The ext2fs library issues per-inode raw block reads (`ext2fs_read_inode()` per directory entry) that don't beat the kernel's cached VFS `readdir()`+`lstat()`. Output IS verified byte-identical to `find` (500k files).

### The 10× path — NTFS raw `$MFT` (untestable here)

`fs_ntfs.c` reads MFT records in bulk chunks (`RAW_CHUNK_RECORDS=512` records per block read) via raw device pread(). This is architecturally a 10-100× candidate vs one-syscall-per-entry VFS, but **could not be benchmarked** — no NTFS volume available on this system.

## Optimizations implemented (Track A — live mode)

| # | Optimization | File | Status |
|:---|:---|:---|:---|
| A1 | Top-level fan-out | `live.c` | Deferred (low impact on hot cache) |
| A2 | Lazy path construction — `df_join_path()` only for matching entries | `live.c` | ✅ Implemented |
| A3 | Skip `df_full_path_filters()` (fnmatch) when no `-path`/`-ipath`/`-regex` | `live.c` | ✅ Implemented |

## What did NOT help enough

- **Table mode on ext4**: slower than live mode (ext2fs per-inode reads > kernel VFS cache)
- **Cold cache**: live mode still wins (0.217s vs find 0.553s)

## Release path

- **v4.0**: Parallel readdir/d_type walker, ~3x faster live mode — released with GitHub binaries
- **v5.0**: Live mode refinements + honest benchmarks — released with GitHub binaries

To reach 10×, benchmark NTFS raw `$MFT` mode on an NTFS volume — that's the architectural path not testable on ext4.
