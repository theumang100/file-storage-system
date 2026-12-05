/* SPDX-License-Identifier: MIT */
#ifndef FSS_H
#define FSS_H

/*
 * Userspace block storage engine.
 *
 * One open handle is safe for concurrent calls except fss_close, which must
 * be the last use of the handle. Durability is defined at fss_sync and
 * fss_close: write-back data and the superblock are flushed there. The image
 * is not a journaled filesystem.
 *
 * Paths are absolute ("/a/b"). Names are at most FSS_NAME_MAX bytes.
 * Returns 0 on success and a negative errno on failure.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FSS_NAME_MAX 115

#define FSS_MODE_FILE 1u
#define FSS_MODE_DIR  2u

typedef struct fss fss_t;

typedef struct fss_format_opts {
    uint64_t size_bytes;  /* 0: keep the current file or device size */
    uint32_t block_size;  /* 0: 4096. Power of two, 512..65536. */
    uint32_t inode_count; /* 0: choose from the volume size */
    const char *label;    /* optional, truncated to 31 bytes */
} fss_format_opts;

typedef struct fss_open_opts {
    size_t cache_bytes; /* 0: no userspace block cache */
    int writeback;      /* 0: write-through, nonzero: write-back */
    int o_direct;       /* nonzero: request O_DIRECT (may fall back) */
    int read_only;
} fss_open_opts;

typedef struct fss_stat {
    uint32_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint64_t size;
    uint64_t blocks;
    int64_t mtime;
    int64_t ctime;
} fss_stat_t;

typedef struct fss_dirent {
    uint32_t ino;
    uint32_t mode;
    uint64_t size;
    char name[FSS_NAME_MAX + 1];
} fss_dirent;

typedef struct fss_cache_stats {
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
    uint64_t writebacks;
    uint64_t disk_reads;
    uint64_t disk_writes;
    uint64_t resident;
    uint64_t capacity;
    uint64_t dirty;
    int enabled;
    int writeback;
} fss_cache_stats;

typedef struct fss_fsinfo {
    uint32_t block_size;
    uint32_t version;
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t data_blocks;
    uint32_t inode_count;
    uint32_t free_inodes;
    uint32_t root_ino;
    char label[32];
    int o_direct;
    int read_only;
    fss_cache_stats cache;
} fss_fsinfo;

int fss_format(const char *path, const fss_format_opts *opts);
int fss_open(const char *path, const fss_open_opts *opts, fss_t **out);
int fss_sync(fss_t *fs);
int fss_close(fss_t *fs);

int fss_mkdir(fss_t *fs, const char *path);
int fss_rmdir(fss_t *fs, const char *path);
int fss_create(fss_t *fs, const char *path);
int fss_unlink(fss_t *fs, const char *path);
int fss_truncate(fss_t *fs, const char *path, uint64_t size);

int fss_write(fss_t *fs, const char *path, uint64_t offset,
              const void *buf, size_t len, size_t *written);
int fss_read(fss_t *fs, const char *path, uint64_t offset,
             void *buf, size_t len, size_t *nread);

int fss_stat(fss_t *fs, const char *path, fss_stat_t *st);
int fss_list(fss_t *fs, const char *path, fss_dirent **out, size_t *count);
void fss_list_free(fss_dirent *entries);

int fss_info(fss_t *fs, fss_fsinfo *info);
const char *fss_strerror(int err);

#ifdef __cplusplus
}
#endif

#endif /* FSS_H */
