# File Storage System

A userspace block storage engine for Linux. It stores a namespace of named files and directories in a single image file or on a raw block device, serves concurrent readers and writers, and keeps a sharded LRU cache in front of the device.

The image is not mounted as a kernel filesystem. Programs talk to it through `libfss` or the `fss` command. Durability is defined at `fss_sync` and `fss_close`: there is no journal, so a crash between those points can lose recent writes or leak blocks.

## Layout

```
block 0                  superblock (checksummed, not cached)
bitmap blocks            one bit per block, least-significant bit first
inode table              128-byte inodes, inode 0 reserved, inode 1 is /
data blocks              file bytes, directory entries, indirect blocks
```

Each inode has 10 direct pointers, one single-indirect block, and one double-indirect block. With 4 KiB blocks that addresses a bit over 4 GiB. A directory is a file of fixed 128-byte entries (name, inode, generation). Holes read as zeros and are not allocated.

Block I/O uses `pread` and `pwrite` into 4 KiB-aligned buffers. `--direct` asks for `O_DIRECT` and falls back if the kernel rejects it. When the cache is off, full-block runs that are physically contiguous are issued as one I/O. A write-back flush sorts dirty blocks and writes consecutive runs together.

## Cache

The cache is off when opened with `cache_bytes == 0`. Otherwise it is split into up to 16 shards, each with its own lock, hash table, and LRU list. A full-block overwrite does not read the old block first. Write-through pushes a block to the device before the call returns. Write-back marks it dirty and writes it on eviction, `fss_sync`, or close. `fss_info` reports hits, misses, evictions, and device block counts.

## Concurrency

One process may share a single open handle across threads. `flock` keeps a second opener out (exclusive for read-write, shared for read-only).

Lock order is fixed:

1. `sync_lock` — shared by every call, exclusive in `fss_sync`
2. inode `pthread_rwlock` — parent before child when both are held
3. allocator mutex — bitmap and the inode freelist
4. cache shard mutex

Reads take the inode lock shared, so readers of different files (and readers of the same file) run together. Writers of different files do not share an inode lock. Allocation is serialized. An inode generation stored in the directory entry makes a lookup fail if that inode number was freed and reused.

## Build

```sh
make            # debug binaries in build/debug
make release    # -O2 binaries in build/release
make profile    # -O2 -pg -no-pie binaries in build/profile
make test       # unit tests and the threaded stress test
make test-asan  # same tests with AddressSanitizer
make test-tsan  # same tests with ThreadSanitizer
```

The Makefile uses GCC. `make CC=clang` overrides it, but the sanitizer targets expect GCC's runtimes. Debug, ASan, and TSan runs of the unit and stress tests passed in the environment below.

Binaries:

| Path | What it is |
| --- | --- |
| `build/release/fss` | CLI |
| `build/release/fss-bench` | threaded benchmark |
| `build/release/example` | short library example |

## CLI

```sh
fss format -s 64M [-b 4096] [-l label] [-f] image.fss
fss --cache-mb 32 [--writeback] [--direct] [--no-cache] info image.fss
fss mkdir image.fss /docs
fss put image.fss ./notes.txt /docs/notes.txt
fss get image.fss /docs/notes.txt ./out.txt
fss ls image.fss /docs
fss stat image.fss /docs/notes.txt
fss cat image.fss /docs/notes.txt
fss rm image.fss /docs/notes.txt
fss rmdir image.fss /docs
```

Paths inside the image are absolute (`/docs/notes.txt`). `format` will not overwrite an existing file unless `-f` is passed. Global options before the subcommand select the cache and `O_DIRECT`. The default CLI cache is 16 MiB, write-through.

`examples/basic.c` is a complete library program: format, mkdir, create, write, read.

## Benchmark

`scripts/bench.sh` builds the release binary and runs `fss-bench --compare --direct`. The workload is a 64 MiB image, 4 threads, 4 files of 4 MiB (16 MiB total), and 64 KiB calls. Cached runs use a 32 MiB cache, so the working set fits. `O_DIRECT` is on, which keeps the kernel page cache out of the measurement. `mb_s` is MiB/s with a 1024-based divisor. Latency is per `fss_read` / `fss_write` call.

Two consecutive runs on this machine:

- Linux 6.12.115+ x86_64
- gcc 13.3.0
- 4 vCPUs, Intel Xeon, 2400 MHz (`/proc/cpuinfo` model name: `Intel(R) Xeon(R) Processor`)
- 16387320 kB MemTotal
- image file on ext4 (`/dev/vdc`)

| Run | Operation | Config | MiB/s | Avg latency | Hits | Misses |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | write | cache off | 44.44 | 5548.57 µs | 0 | 0 |
| 1 | write | write-through | 108.88 | 2233.25 µs | 21820 | 4100 |
| 1 | write | write-back, calls only | 1240.47 | 185.42 µs | 21820 | 4100 |
| 1 | sync | write-back flush | 215.68 | 0.0742 s total | 0 | 0 |
| 1 | read, cold open | cache off | 190.12 | 1177.69 µs | 0 | 0 |
| 1 | read, second pass | cache off | 203.30 | 1167.98 µs | 0 | 0 |
| 1 | read, cold open | write-through | 398.29 | 546.46 µs | 5203 | 4101 |
| 1 | read, second pass | write-through | 3911.03 | 42.54 µs | 9304 | 0 |
| 2 | write | cache off | 40.09 | 6126.12 µs | 0 | 0 |
| 2 | write | write-through | 175.31 | 1402.21 µs | 21820 | 4100 |
| 2 | write | write-back, calls only | 1590.57 | 151.82 µs | 21820 | 4100 |
| 2 | sync | write-back flush | 218.72 | 0.0732 s total | 0 | 0 |
| 2 | read, cold open | cache off | 222.12 | 1101.57 µs | 0 | 0 |
| 2 | read, second pass | cache off | 224.99 | 1092.91 µs | 0 | 0 |
| 2 | read, cold open | write-through | 492.16 | 490.31 µs | 5203 | 4101 |
| 2 | read, second pass | write-through | 6168.58 | 32.65 µs | 9304 | 0 |

Write-back calls return after updating the cache. The sync row is the later flush of those 16 MiB; the data is not durable until that flush (or close) finishes. With `O_DIRECT` and the cache off, the second read pass stays near the first, which is the expected shape when the kernel page cache is bypassed. The cached second pass is a full hit (9304 hits, 0 misses) and is the large difference. The cached "cold" pass is not a pure miss: indirect-pointer blocks and directory blocks are reused while the file data is faulted in (about 5203 hits and 4101 misses).

## Profiling

```sh
bash scripts/profile.sh
```

That builds `build/profile/fss-bench` with `-pg -no-pie`, runs a single-threaded write and two read passes over 16 MiB, and writes `reports/gprof.txt`. gprof samples the process that was started with `-pg`; this script uses one thread so the profile is not split across threads.

On the run recorded here, gprof reported 0.06 seconds of sampled time. `read_ptrs` (decoding an indirect block) was 66.67% of that and `verify_files` was 33.33%. The sample is short, so the split is coarse, but it points at indirect-block decoding: each logical block re-reads its pointer block from the cache.

## Loop device

```sh
bash scripts/loop-demo.sh
```

Without root this formats a normal image, writes a file, and reads it back. As root it also attaches the image with `losetup` and reads the same file through the loop device, which is the block-device path (`BLKGETSIZE64` plus `O_DIRECT` when requested).

## Tests

`tests/test_unit.c` covers round-trips, holes, truncate, a 5 MiB file that uses indirect blocks, space returned on unlink, cache hits, write-back eviction, `O_DIRECT` when the host allows it, `ENOSPC`, and a bad superblock checksum. `tests/test_stress.c` runs four threads creating and deleting files, plus readers and writers on disjoint regions of one shared file, then reopens the image to check the write-back flush.

GitHub Actions (`.github/workflows/ci.yml`) runs `make test`, `make test-asan`, `make test-tsan`, and `scripts/smoke.sh` on Ubuntu.

## License

MIT. See [LICENSE](LICENSE).
