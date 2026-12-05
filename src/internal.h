/* SPDX-License-Identifier: MIT */
#ifndef FSS_INTERNAL_H
#define FSS_INTERNAL_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "fss.h"

#include <endian.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#define FSS_MAGIC           0x31535346u /* 'FSS1' little-endian */
#define FSS_VERSION         1u
#define FSS_HANDLE_MAGIC    0x48535346u /* 'FSSH' */
#define FSS_BLOCK_DEFAULT   4096u
#define FSS_INODE_BYTES     128u
#define FSS_DIRENT_BYTES    128u
#define FSS_SUPER_BYTES     256u
#define FSS_NDIRECT         10
#define FSS_ROOT_INO        1u
#define FSS_CACHE_SHARDS    16
#define FSS_LABEL_MAX       31

struct fss_dev {
    int fd;
    char *path;
    uint32_t block_size;
    size_t align;
    int o_direct;
    int is_blk;
    int read_only;
    uint64_t size_bytes;
};

struct fss_super {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t flags;
    uint64_t total_blocks;
    uint64_t bitmap_start;
    uint32_t bitmap_blocks;
    uint32_t inode_count;
    uint64_t inode_start;
    uint32_t inode_blocks;
    uint32_t root_ino;
    uint64_t data_start;
    uint64_t data_blocks;
    uint64_t free_blocks;
    uint32_t free_inodes;
    char label[32];
    uint32_t checksum;
};

struct fss_inode_disk {
    uint16_t mode;
    uint16_t nlink;
    uint32_t generation;
    uint64_t size;
    int64_t mtime;
    int64_t ctime;
    uint32_t direct[FSS_NDIRECT];
    uint32_t indirect;
    uint32_t double_indirect;
};

struct fss_inode_mem {
    struct fss_inode_disk disk;
    pthread_rwlock_t lock;
};

struct cache_entry {
    uint64_t block;
    uint8_t *data;
    struct cache_entry *hnext;
    struct cache_entry *lru_prev;
    struct cache_entry *lru_next;
    int dirty;
    int resident;
};

struct cache_shard {
    pthread_mutex_t lock;
    struct cache_entry *entries;
    struct cache_entry **buckets;
    size_t nbuckets;
    struct cache_entry *mru;
    struct cache_entry *lru;
    struct cache_entry *freelist;
    size_t resident;
    size_t capacity;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
    uint64_t writebacks;
    uint64_t disk_reads;
    uint64_t disk_writes;
    uint64_t dirty;
    uint8_t *arena;
    int lock_ready;
};

struct fss_cache {
    struct cache_shard shards[FSS_CACHE_SHARDS];
    int nshards;
    struct fss_dev *dev;
    uint32_t block_size;
    int enabled;
    int writeback;
    atomic_uint_fast64_t bypass_reads;
    atomic_uint_fast64_t bypass_writes;
};

struct fss {
    uint32_t magic;
    struct fss_dev *dev;
    struct fss_cache *cache;
    struct fss_super sb;
    struct fss_inode_mem *inodes;
    pthread_mutex_t alloc_mu;
    pthread_rwlock_t sync_lock;
    uint32_t *freelist;
    uint32_t freelist_top;
    uint64_t alloc_cursor;
    int read_only;
    int sync_ready;
    int alloc_ready;
    uint32_t locks_ready;
    uint8_t *zero;
};

uint32_t fss_crc32(const void *data, size_t len);

int fss_dev_open(const char *path, int want_direct, int read_only, int create,
                 struct fss_dev **out);
void fss_dev_close(struct fss_dev *dev);
int fss_dev_set_block_size(struct fss_dev *dev, uint32_t block_size);
int fss_dev_set_size(struct fss_dev *dev, uint64_t size);
int fss_dev_disable_direct(struct fss_dev *dev);
int fss_dev_sync(struct fss_dev *dev);
int fss_dev_read_bytes(struct fss_dev *dev, uint64_t offset, void *buf, size_t len);
int fss_dev_read_blocks(struct fss_dev *dev, uint64_t block, uint32_t count, void *buf);
int fss_dev_write_blocks(struct fss_dev *dev, uint64_t block, uint32_t count, const void *buf);

int fss_cache_create(struct fss_dev *dev, size_t cache_bytes, int writeback,
                     struct fss_cache **out);
int fss_cache_flush(struct fss_cache *cache);
void fss_cache_destroy(struct fss_cache *cache);
int fss_cache_read(struct fss_cache *cache, uint64_t block, void *dst);
int fss_cache_write_full(struct fss_cache *cache, uint64_t block, const void *src);
int fss_cache_read_at(struct fss_cache *cache, uint64_t block, uint32_t off,
                      void *dst, uint32_t len);
int fss_cache_write_at(struct fss_cache *cache, uint64_t block, uint32_t off,
                       const void *src, uint32_t len);
void fss_cache_discard(struct fss_cache *cache, uint64_t block);
void fss_cache_get_stats(struct fss_cache *cache, fss_cache_stats *st);
void fss_cache_account_read(struct fss_cache *cache, uint64_t blocks);
void fss_cache_account_write(struct fss_cache *cache, uint64_t blocks);
int fss_cache_is_enabled(const struct fss_cache *cache);

static inline uint32_t rd_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return le32toh(v);
}

static inline uint64_t rd_u64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return le64toh(v);
}

static inline void wr_u32(uint8_t *p, uint32_t v)
{
    v = htole32(v);
    memcpy(p, &v, 4);
}

static inline void wr_u64(uint8_t *p, uint64_t v)
{
    v = htole64(v);
    memcpy(p, &v, 8);
}

static inline int64_t rd_i64(const uint8_t *p)
{
    return (int64_t)rd_u64(p);
}

static inline void wr_i64(uint8_t *p, int64_t v)
{
    wr_u64(p, (uint64_t)v);
}

#endif /* FSS_INTERNAL_H */
