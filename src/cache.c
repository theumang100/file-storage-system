/* SPDX-License-Identifier: MIT */
#include "internal.h"

#include <stdlib.h>

static size_t next_pow2(size_t n)
{
    size_t p = 1;
    if (n == 0)
        return 1;
    while (p < n) {
        if (p > (SIZE_MAX / 2))
            return p;
        p <<= 1;
    }
    return p;
}

static size_t bucket_index(const struct cache_shard *shard, uint64_t block)
{
    uint64_t x = block * 11400714819323198485ull;
    return (size_t)x & (shard->nbuckets - 1);
}

static int shard_for(const struct fss_cache *cache, uint64_t block)
{
    uint64_t x = block * 11400714819323198485ull;
    return (int)(x % (uint64_t)cache->nshards);
}

static void *alloc_aligned(size_t align, size_t bytes)
{
    void *p = NULL;
    if (align < sizeof(void *))
        align = sizeof(void *);
    if (posix_memalign(&p, align, bytes) != 0)
        return NULL;
    return p;
}

static void lru_remove(struct cache_shard *shard, struct cache_entry *e)
{
    if (e->lru_prev)
        e->lru_prev->lru_next = e->lru_next;
    else
        shard->mru = e->lru_next;
    if (e->lru_next)
        e->lru_next->lru_prev = e->lru_prev;
    else
        shard->lru = e->lru_prev;
    e->lru_prev = NULL;
    e->lru_next = NULL;
}

static void lru_push_mru(struct cache_shard *shard, struct cache_entry *e)
{
    e->lru_prev = NULL;
    e->lru_next = shard->mru;
    if (shard->mru)
        shard->mru->lru_prev = e;
    shard->mru = e;
    if (!shard->lru)
        shard->lru = e;
}

static void hash_insert(struct cache_shard *shard, struct cache_entry *e)
{
    size_t b = bucket_index(shard, e->block);
    e->hnext = shard->buckets[b];
    shard->buckets[b] = e;
}

static void hash_remove(struct cache_shard *shard, struct cache_entry *e)
{
    size_t b = bucket_index(shard, e->block);
    struct cache_entry **pp = &shard->buckets[b];

    while (*pp) {
        if (*pp == e) {
            *pp = e->hnext;
            e->hnext = NULL;
            return;
        }
        pp = &(*pp)->hnext;
    }
}

static struct cache_entry *hash_find(struct cache_shard *shard, uint64_t block)
{
    size_t b = bucket_index(shard, block);
    struct cache_entry *e;

    for (e = shard->buckets[b]; e; e = e->hnext) {
        if (e->resident && e->block == block)
            return e;
    }
    return NULL;
}

static void freelist_push(struct cache_shard *shard, struct cache_entry *e)
{
    e->resident = 0;
    e->dirty = 0;
    e->block = 0;
    e->hnext = NULL;
    e->lru_prev = NULL;
    e->lru_next = shard->freelist;
    shard->freelist = e;
}

static int evict_one(struct fss_cache *cache, struct cache_shard *shard)
{
    struct cache_entry *e = shard->lru;
    int rc;

    if (!e)
        return -ENOMEM;
    if (e->dirty) {
        rc = fss_dev_write_blocks(cache->dev, e->block, 1, e->data);
        if (rc)
            return rc;
        shard->dirty--;
        shard->writebacks++;
        shard->disk_writes++;
        e->dirty = 0;
    }
    hash_remove(shard, e);
    lru_remove(shard, e);
    if (shard->resident)
        shard->resident--;
    shard->evictions++;
    freelist_push(shard, e);
    return 0;
}

static int publish_locked(struct fss_cache *cache, struct cache_shard *shard,
                          struct cache_entry *e)
{
    int rc;

    if (!cache->writeback) {
        rc = fss_dev_write_blocks(cache->dev, e->block, 1, e->data);
        if (rc) {
            if (!e->dirty) {
                e->dirty = 1;
                shard->dirty++;
            }
            return rc;
        }
        if (e->dirty) {
            e->dirty = 0;
            shard->dirty--;
        }
        shard->disk_writes++;
        return 0;
    }
    if (!e->dirty) {
        e->dirty = 1;
        shard->dirty++;
    }
    return 0;
}

static int get_entry(struct fss_cache *cache, struct cache_shard *shard,
                     uint64_t block, int need_read, struct cache_entry **out)
{
    struct cache_entry *e;
    int rc;

    e = hash_find(shard, block);
    if (e) {
        shard->hits++;
        lru_remove(shard, e);
        lru_push_mru(shard, e);
        *out = e;
        return 0;
    }

    shard->misses++;
    if (!shard->freelist) {
        rc = evict_one(cache, shard);
        if (rc)
            return rc;
    }
    e = shard->freelist;
    if (!e)
        return -ENOMEM;
    shard->freelist = e->lru_next;
    e->lru_next = NULL;

    if (need_read) {
        rc = fss_dev_read_blocks(cache->dev, block, 1, e->data);
        if (rc) {
            freelist_push(shard, e);
            return rc;
        }
        shard->disk_reads++;
    }

    e->block = block;
    e->dirty = 0;
    e->resident = 1;
    hash_insert(shard, e);
    lru_push_mru(shard, e);
    shard->resident++;
    *out = e;
    return 0;
}

static int init_shard(struct fss_cache *cache, struct cache_shard *shard, size_t cap)
{
    size_t buckets;
    size_t i;
    int rc;

    memset(shard, 0, sizeof(*shard));
    rc = pthread_mutex_init(&shard->lock, NULL);
    if (rc)
        return -rc;
    shard->lock_ready = 1;
    shard->capacity = cap;
    if (cap == 0)
        return 0;

    buckets = next_pow2(cap * 2);
    if (buckets < 16)
        buckets = 16;
    shard->nbuckets = buckets;
    shard->buckets = calloc(buckets, sizeof(*shard->buckets));
    shard->entries = calloc(cap, sizeof(*shard->entries));
    shard->arena = alloc_aligned(cache->dev->align,
                                 cap * (size_t)cache->block_size);
    if (!shard->buckets || !shard->entries || !shard->arena)
        return -ENOMEM;

    for (i = 0; i < cap; i++) {
        shard->entries[i].data =
            shard->arena + i * (size_t)cache->block_size;
        freelist_push(shard, &shard->entries[i]);
    }
    return 0;
}

static void destroy_shard(struct cache_shard *shard)
{
    free(shard->buckets);
    free(shard->entries);
    free(shard->arena);
    shard->buckets = NULL;
    shard->entries = NULL;
    shard->arena = NULL;
    if (shard->lock_ready)
        pthread_mutex_destroy(&shard->lock);
    shard->lock_ready = 0;
}

int fss_cache_create(struct fss_dev *dev, size_t cache_bytes, int writeback,
                     struct fss_cache **out)
{
    struct fss_cache *cache;
    size_t total;
    size_t base;
    size_t rem;
    int nshards;
    int i;
    int rc;

    if (!dev || !out)
        return -EINVAL;
    cache = calloc(1, sizeof(*cache));
    if (!cache)
        return -ENOMEM;
    cache->dev = dev;
    cache->block_size = dev->block_size ? dev->block_size : FSS_BLOCK_DEFAULT;
    cache->writeback = writeback ? 1 : 0;
    atomic_init(&cache->bypass_reads, 0);
    atomic_init(&cache->bypass_writes, 0);

    if (dev->read_only)
        cache->writeback = 0;
    total = cache_bytes / cache->block_size;
    if (total == 0) {
        cache->enabled = 0;
        cache->writeback = 0;
        cache->nshards = 0;
        *out = cache;
        return 0;
    }

    nshards = FSS_CACHE_SHARDS;
    if (total < (size_t)nshards)
        nshards = (int)total;
    cache->nshards = nshards;
    cache->enabled = 1;
    base = total / (size_t)nshards;
    rem = total % (size_t)nshards;

    for (i = 0; i < nshards; i++) {
        size_t cap = base + ((size_t)i < rem ? 1 : 0);
        rc = init_shard(cache, &cache->shards[i], cap);
        if (rc) {
            fss_cache_destroy(cache);
            return rc;
        }
    }
    *out = cache;
    return 0;
}

struct dirty_ref {
    uint64_t block;
    struct cache_entry *entry;
};

static int cmp_dirty(const void *a, const void *b)
{
    const struct dirty_ref *x = a;
    const struct dirty_ref *y = b;
    if (x->block < y->block)
        return -1;
    if (x->block > y->block)
        return 1;
    return 0;
}

static int flush_shard(struct fss_cache *cache, struct cache_shard *shard)
{
    struct dirty_ref *items = NULL;
    size_t n = 0;
    size_t i;
    int rc = 0;

    if (shard->capacity == 0)
        return 0;
    items = calloc(shard->capacity, sizeof(*items));
    if (!items)
        return -ENOMEM;

    pthread_mutex_lock(&shard->lock);
    for (i = 0; i < shard->capacity; i++) {
        struct cache_entry *e = &shard->entries[i];
        if (e->resident && e->dirty) {
            items[n].block = e->block;
            items[n].entry = e;
            n++;
        }
    }
    if (n > 1)
        qsort(items, n, sizeof(*items), cmp_dirty);

    i = 0;
    while (i < n && rc == 0) {
        uint32_t run = 1;
        while (i + run < n && run < 256 &&
               items[i + run].block == items[i].block + run)
            run++;
        if (run == 1) {
            rc = fss_dev_write_blocks(cache->dev, items[i].block, 1,
                                      items[i].entry->data);
        } else {
            size_t bytes = (size_t)run * cache->block_size;
            uint8_t *buf = alloc_aligned(cache->dev->align, bytes);
            uint32_t k;
            if (!buf) {
                rc = -ENOMEM;
                break;
            }
            for (k = 0; k < run; k++) {
                memcpy(buf + (size_t)k * cache->block_size,
                       items[i + k].entry->data, cache->block_size);
            }
            rc = fss_dev_write_blocks(cache->dev, items[i].block, run, buf);
            free(buf);
        }
        if (rc == 0) {
            uint32_t k;
            for (k = 0; k < run; k++) {
                struct cache_entry *e = items[i + k].entry;
                if (e->dirty) {
                    e->dirty = 0;
                    if (shard->dirty)
                        shard->dirty--;
                }
                shard->writebacks++;
                shard->disk_writes++;
            }
        }
        i += run;
    }
    pthread_mutex_unlock(&shard->lock);
    free(items);
    return rc;
}

int fss_cache_flush(struct fss_cache *cache)
{
    int i;
    int rc = 0;

    if (!cache || !cache->enabled)
        return 0;
    for (i = 0; i < cache->nshards; i++) {
        int one = flush_shard(cache, &cache->shards[i]);
        if (rc == 0)
            rc = one;
    }
    return rc;
}

void fss_cache_destroy(struct fss_cache *cache)
{
    int i;

    if (!cache)
        return;
    for (i = 0; i < cache->nshards; i++)
        destroy_shard(&cache->shards[i]);
    free(cache);
}

static int is_aligned(const void *p, size_t align)
{
    return ((uintptr_t)p % align) == 0;
}

static int read_bypass(struct fss_cache *cache, uint64_t block, void *dst)
{
    int rc;

    if (!is_aligned(dst, cache->dev->align)) {
        uint8_t *blk = alloc_aligned(cache->dev->align, cache->block_size);
        if (!blk)
            return -ENOMEM;
        rc = fss_dev_read_blocks(cache->dev, block, 1, blk);
        if (rc == 0)
            memcpy(dst, blk, cache->block_size);
        free(blk);
    } else {
        rc = fss_dev_read_blocks(cache->dev, block, 1, dst);
    }
    if (rc == 0)
        atomic_fetch_add(&cache->bypass_reads, 1);
    return rc;
}

static int write_bypass(struct fss_cache *cache, uint64_t block, const void *src)
{
    int rc;

    if (!is_aligned(src, cache->dev->align)) {
        uint8_t *blk = alloc_aligned(cache->dev->align, cache->block_size);
        if (!blk)
            return -ENOMEM;
        memcpy(blk, src, cache->block_size);
        rc = fss_dev_write_blocks(cache->dev, block, 1, blk);
        free(blk);
    } else {
        rc = fss_dev_write_blocks(cache->dev, block, 1, src);
    }
    if (rc == 0)
        atomic_fetch_add(&cache->bypass_writes, 1);
    return rc;
}

int fss_cache_read(struct fss_cache *cache, uint64_t block, void *dst)
{
    struct cache_shard *shard;
    struct cache_entry *e = NULL;
    int rc;

    if (!cache || !dst)
        return -EINVAL;
    if (!cache->enabled)
        return read_bypass(cache, block, dst);

    shard = &cache->shards[shard_for(cache, block)];
    pthread_mutex_lock(&shard->lock);
    rc = get_entry(cache, shard, block, 1, &e);
    if (rc == 0)
        memcpy(dst, e->data, cache->block_size);
    pthread_mutex_unlock(&shard->lock);
    return rc;
}

int fss_cache_write_full(struct fss_cache *cache, uint64_t block, const void *src)
{
    struct cache_shard *shard;
    struct cache_entry *e = NULL;
    int rc;

    if (!cache || !src)
        return -EINVAL;
    if (!cache->enabled)
        return write_bypass(cache, block, src);

    shard = &cache->shards[shard_for(cache, block)];
    pthread_mutex_lock(&shard->lock);
    rc = get_entry(cache, shard, block, 0, &e);
    if (rc == 0) {
        memcpy(e->data, src, cache->block_size);
        rc = publish_locked(cache, shard, e);
    }
    pthread_mutex_unlock(&shard->lock);
    return rc;
}

int fss_cache_read_at(struct fss_cache *cache, uint64_t block, uint32_t off,
                      void *dst, uint32_t len)
{
    uint8_t *blk;
    int rc;

    if (!cache || (!dst && len > 0))
        return -EINVAL;
    if (len == 0)
        return 0;
    if ((size_t)off + (size_t)len > cache->block_size)
        return -EINVAL;
    blk = alloc_aligned(cache->dev->align, cache->block_size);
    if (!blk)
        return -ENOMEM;
    rc = fss_cache_read(cache, block, blk);
    if (rc == 0)
        memcpy(dst, blk + off, len);
    free(blk);
    return rc;
}

int fss_cache_write_at(struct fss_cache *cache, uint64_t block, uint32_t off,
                       const void *src, uint32_t len)
{
    struct cache_shard *shard;
    struct cache_entry *e = NULL;
    int rc;

    if (!cache || (!src && len > 0))
        return -EINVAL;
    if (len == 0)
        return 0;
    if ((size_t)off + (size_t)len > cache->block_size)
        return -EINVAL;

    if (!cache->enabled) {
        uint8_t *blk = alloc_aligned(cache->dev->align, cache->block_size);
        if (!blk)
            return -ENOMEM;
        rc = read_bypass(cache, block, blk);
        if (rc == 0) {
            memcpy(blk + off, src, len);
            rc = write_bypass(cache, block, blk);
        }
        free(blk);
        return rc;
    }

    shard = &cache->shards[shard_for(cache, block)];
    pthread_mutex_lock(&shard->lock);
    rc = get_entry(cache, shard, block, 1, &e);
    if (rc == 0) {
        memcpy(e->data + off, src, len);
        rc = publish_locked(cache, shard, e);
    }
    pthread_mutex_unlock(&shard->lock);
    return rc;
}

void fss_cache_discard(struct fss_cache *cache, uint64_t block)
{
    struct cache_shard *shard;
    struct cache_entry *e;

    if (!cache || !cache->enabled)
        return;
    shard = &cache->shards[shard_for(cache, block)];
    pthread_mutex_lock(&shard->lock);
    e = hash_find(shard, block);
    if (e) {
        if (e->dirty && shard->dirty)
            shard->dirty--;
        hash_remove(shard, e);
        lru_remove(shard, e);
        if (shard->resident)
            shard->resident--;
        freelist_push(shard, e);
    }
    pthread_mutex_unlock(&shard->lock);
}

void fss_cache_get_stats(struct fss_cache *cache, fss_cache_stats *st)
{
    int i;

    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    if (!cache)
        return;
    st->enabled = cache->enabled;
    st->writeback = cache->writeback;
    st->disk_reads = atomic_load(&cache->bypass_reads);
    st->disk_writes = atomic_load(&cache->bypass_writes);
    if (!cache->enabled)
        return;
    for (i = 0; i < cache->nshards; i++) {
        struct cache_shard *shard = &cache->shards[i];
        pthread_mutex_lock(&shard->lock);
        st->hits += shard->hits;
        st->misses += shard->misses;
        st->evictions += shard->evictions;
        st->writebacks += shard->writebacks;
        st->disk_reads += shard->disk_reads;
        st->disk_writes += shard->disk_writes;
        st->resident += shard->resident;
        st->capacity += shard->capacity;
        st->dirty += shard->dirty;
        pthread_mutex_unlock(&shard->lock);
    }
}

void fss_cache_account_read(struct fss_cache *cache, uint64_t blocks)
{
    if (cache && blocks)
        atomic_fetch_add(&cache->bypass_reads, blocks);
}

void fss_cache_account_write(struct fss_cache *cache, uint64_t blocks)
{
    if (cache && blocks)
        atomic_fetch_add(&cache->bypass_writes, blocks);
}

int fss_cache_is_enabled(const struct fss_cache *cache)
{
    return cache && cache->enabled;
}
