/* SPDX-License-Identifier: MIT */
/*
 * On-disk image (little-endian), block 0 is the superblock and is never cached:
 *
 *   [0, 1)                 superblock
 *   [bitmap_start, ...)    allocation bitmap, 1 bit per block, LSB first
 *   [inode_start, ...)     packed 128-byte inodes (inode 0 is reserved)
 *   [data_start, total)    file bytes, directory entries, indirect blocks
 *
 * An inode has 10 direct block pointers, one single-indirect block, and one
 * double-indirect block. A directory is a file of 128-byte entries.
 *
 * Lock order:
 *   sync_lock  ->  inode rwlock (parent before child)  ->  alloc_mu  ->  cache shard
 * fss_sync takes sync_lock exclusive. Every other call takes it shared, so
 * operations run in parallel and a sync waits for in-flight calls.
 * Unlink/create publish inode generations so a lookup cannot observe a reused inode.
 */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define OP_GET   0
#define OP_ALLOC 1
#define OP_SET   2

struct walk_result {
    uint32_t parent;
    uint32_t parent_gen;
    uint32_t ino;
    uint32_t gen;
    uint16_t mode;
    char name[FSS_NAME_MAX + 1];
};

static uint16_t rd_u16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return le16toh(v);
}

static void wr_u16(uint8_t *p, uint16_t v)
{
    v = htole16(v);
    memcpy(p, &v, 2);
}

static int64_t now_sec(void)
{
    return (int64_t)time(NULL);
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

static uint8_t *block_mem(const struct fss *fs)
{
    return alloc_aligned(fs->dev->align, fs->sb.block_size);
}

static int begin_op(struct fss *fs, int write)
{
    if (!fs || fs->magic != FSS_HANDLE_MAGIC)
        return -EINVAL;
    pthread_rwlock_rdlock(&fs->sync_lock);
    if (write && fs->read_only) {
        pthread_rwlock_unlock(&fs->sync_lock);
        return -EROFS;
    }
    return 0;
}

static void end_op(struct fss *fs)
{
    pthread_rwlock_unlock(&fs->sync_lock);
}

static uint64_t max_file_bytes(const struct fss *fs)
{
    uint64_t ppb = (uint64_t)fs->sb.block_size / 4u;
    uint64_t blocks = (uint64_t)FSS_NDIRECT + ppb + ppb * ppb;
    if (fs->sb.block_size != 0 && blocks > UINT64_MAX / fs->sb.block_size)
        return UINT64_MAX;
    return blocks * (uint64_t)fs->sb.block_size;
}

static int data_block_ok(const struct fss *fs, uint32_t block)
{
    if (block == 0)
        return 1;
    if ((uint64_t)block < fs->sb.data_start)
        return 0;
    if ((uint64_t)block >= fs->sb.total_blocks)
        return 0;
    return 1;
}

static void super_encode(const struct fss_super *s, uint8_t *dst, uint32_t block_size)
{
    uint32_t sum;

    memset(dst, 0, block_size);
    wr_u32(dst + 0, s->magic);
    wr_u32(dst + 4, s->version);
    wr_u32(dst + 8, s->block_size);
    wr_u32(dst + 12, s->flags);
    wr_u64(dst + 16, s->total_blocks);
    wr_u64(dst + 24, s->bitmap_start);
    wr_u32(dst + 32, s->bitmap_blocks);
    wr_u32(dst + 36, s->inode_count);
    wr_u64(dst + 40, s->inode_start);
    wr_u32(dst + 48, s->inode_blocks);
    wr_u32(dst + 52, s->root_ino);
    wr_u64(dst + 56, s->data_start);
    wr_u64(dst + 64, s->data_blocks);
    wr_u64(dst + 72, s->free_blocks);
    wr_u32(dst + 80, s->free_inodes);
    memcpy(dst + 88, s->label, 32);
    dst[88 + 31] = 0;
    sum = fss_crc32(dst, 120);
    wr_u32(dst + 120, sum);
}

static int super_decode(const uint8_t *src, struct fss_super *s)
{
    uint32_t stored;
    uint32_t sum;

    memset(s, 0, sizeof(*s));
    stored = rd_u32(src + 120);
    sum = fss_crc32(src, 120);
    if (sum != stored)
        return -EINVAL;
    s->magic = rd_u32(src + 0);
    s->version = rd_u32(src + 4);
    s->block_size = rd_u32(src + 8);
    s->flags = rd_u32(src + 12);
    s->total_blocks = rd_u64(src + 16);
    s->bitmap_start = rd_u64(src + 24);
    s->bitmap_blocks = rd_u32(src + 32);
    s->inode_count = rd_u32(src + 36);
    s->inode_start = rd_u64(src + 40);
    s->inode_blocks = rd_u32(src + 48);
    s->root_ino = rd_u32(src + 52);
    s->data_start = rd_u64(src + 56);
    s->data_blocks = rd_u64(src + 64);
    s->free_blocks = rd_u64(src + 72);
    s->free_inodes = rd_u32(src + 80);
    memcpy(s->label, src + 88, 32);
    s->label[31] = 0;
    s->checksum = stored;
    if (s->magic != FSS_MAGIC || s->version != FSS_VERSION)
        return -EINVAL;
    return 0;
}

static int super_layout_ok(const struct fss_super *s, uint64_t dev_bytes)
{
    uint64_t bits;
    uint64_t slots;

    if (s->block_size < 512 || s->block_size > 65536 ||
        (s->block_size & (s->block_size - 1)) != 0 ||
        (s->block_size % FSS_INODE_BYTES) != 0)
        return -EINVAL;
    if (s->total_blocks < 8 || s->total_blocks > UINT32_MAX)
        return -EINVAL;
    if (s->block_size != 0 && s->total_blocks > dev_bytes / s->block_size)
        return -EINVAL;
    if (s->bitmap_blocks == 0 || s->inode_blocks == 0 || s->inode_count < 16)
        return -EINVAL;
    if (s->bitmap_start != 1)
        return -EINVAL;
    if (s->inode_start != s->bitmap_start + s->bitmap_blocks)
        return -EINVAL;
    if (s->data_start != s->inode_start + s->inode_blocks)
        return -EINVAL;
    if (s->data_blocks == 0 || s->data_start + s->data_blocks != s->total_blocks)
        return -EINVAL;
    if (s->root_ino != FSS_ROOT_INO || s->root_ino >= s->inode_count)
        return -EINVAL;
    bits = (uint64_t)s->bitmap_blocks * s->block_size * 8u;
    if (bits < s->total_blocks)
        return -EINVAL;
    slots = (uint64_t)s->inode_blocks * (s->block_size / FSS_INODE_BYTES);
    if (slots < s->inode_count)
        return -EINVAL;
    return 0;
}

static void inode_encode(const struct fss_inode_disk *in, uint8_t out[FSS_INODE_BYTES])
{
    int i;

    memset(out, 0, FSS_INODE_BYTES);
    wr_u16(out + 0, in->mode);
    wr_u16(out + 2, in->nlink);
    wr_u32(out + 4, in->generation);
    wr_u64(out + 8, in->size);
    wr_i64(out + 16, in->mtime);
    wr_i64(out + 24, in->ctime);
    for (i = 0; i < FSS_NDIRECT; i++)
        wr_u32(out + 32 + i * 4, in->direct[i]);
    wr_u32(out + 72, in->indirect);
    wr_u32(out + 76, in->double_indirect);
}

static void inode_decode(const uint8_t in[FSS_INODE_BYTES], struct fss_inode_disk *out)
{
    int i;

    memset(out, 0, sizeof(*out));
    out->mode = rd_u16(in + 0);
    out->nlink = rd_u16(in + 2);
    out->generation = rd_u32(in + 4);
    out->size = rd_u64(in + 8);
    out->mtime = rd_i64(in + 16);
    out->ctime = rd_i64(in + 24);
    for (i = 0; i < FSS_NDIRECT; i++)
        out->direct[i] = rd_u32(in + 32 + i * 4);
    out->indirect = rd_u32(in + 72);
    out->double_indirect = rd_u32(in + 76);
}

static void dirent_encode(uint32_t ino, uint32_t gen, uint16_t mode, const char *name,
                          uint8_t raw[FSS_DIRENT_BYTES])
{
    size_t n = name ? strlen(name) : 0;

    memset(raw, 0, FSS_DIRENT_BYTES);
    if (n > FSS_NAME_MAX)
        n = FSS_NAME_MAX;
    wr_u32(raw + 0, ino);
    wr_u32(raw + 4, gen);
    raw[8] = (uint8_t)mode;
    raw[9] = (uint8_t)n;
    if (n)
        memcpy(raw + 12, name, n);
}

static int dirent_decode(const uint8_t raw[FSS_DIRENT_BYTES], uint32_t *ino,
                         uint32_t *gen, uint16_t *mode, char *name, size_t name_sz)
{
    uint8_t name_len;

    *ino = rd_u32(raw + 0);
    *gen = rd_u32(raw + 4);
    *mode = raw[8];
    name_len = raw[9];
    if (*ino == 0) {
        if (name && name_sz)
            name[0] = 0;
        return 0;
    }
    if (name_len > FSS_NAME_MAX || name_sz < (size_t)name_len + 1)
        return -EIO;
    memcpy(name, raw + 12, name_len);
    name[name_len] = 0;
    return 0;
}

static int commit_inode(struct fss *fs, uint32_t ino)
{
    uint32_t per = fs->sb.block_size / FSS_INODE_BYTES;
    uint64_t block;
    uint32_t off;
    uint8_t raw[FSS_INODE_BYTES];

    if (ino >= fs->sb.inode_count || per == 0)
        return -EIO;
    block = fs->sb.inode_start + (uint64_t)(ino / per);
    off = (ino % per) * FSS_INODE_BYTES;
    inode_encode(&fs->inodes[ino].disk, raw);
    return fss_cache_write_at(fs->cache, block, off, raw, FSS_INODE_BYTES);
}

static int bitmap_read_bit(struct fss *fs, uint64_t block, int *set)
{
    uint32_t bs = fs->sb.block_size;
    uint64_t byte_index = block / 8u;
    uint32_t bit = (uint32_t)(block % 8u);
    uint64_t bm = byte_index / bs;
    uint32_t off = (uint32_t)(byte_index % bs);
    uint8_t cur;
    int rc;

    if (block >= fs->sb.total_blocks || bm >= fs->sb.bitmap_blocks)
        return -EIO;
    rc = fss_cache_read_at(fs->cache, fs->sb.bitmap_start + bm, off, &cur, 1);
    if (rc)
        return rc;
    *set = (cur >> bit) & 1;
    return 0;
}

static int bitmap_write_bit(struct fss *fs, uint64_t block, int value)
{
    uint32_t bs = fs->sb.block_size;
    uint64_t byte_index = block / 8u;
    uint32_t bit = (uint32_t)(block % 8u);
    uint64_t bm = byte_index / bs;
    uint32_t off = (uint32_t)(byte_index % bs);
    uint8_t cur;
    int isset;
    int rc;

    if (block >= fs->sb.total_blocks || bm >= fs->sb.bitmap_blocks)
        return -EIO;
    rc = fss_cache_read_at(fs->cache, fs->sb.bitmap_start + bm, off, &cur, 1);
    if (rc)
        return rc;
    isset = (cur >> bit) & 1;
    if (isset == (value ? 1 : 0))
        return 0;
    if (value)
        cur = (uint8_t)(cur | (uint8_t)(1u << bit));
    else
        cur = (uint8_t)(cur & (uint8_t)~(1u << bit));
    return fss_cache_write_at(fs->cache, fs->sb.bitmap_start + bm, off, &cur, 1);
}

static int alloc_phys(struct fss *fs, uint32_t *out)
{
    uint64_t span;
    uint64_t examined = 0;
    uint64_t b;
    int rc = 0;

    pthread_mutex_lock(&fs->alloc_mu);
    if (fs->sb.free_blocks == 0) {
        pthread_mutex_unlock(&fs->alloc_mu);
        return -ENOSPC;
    }
    span = fs->sb.total_blocks - fs->sb.data_start;
    b = fs->alloc_cursor;
    if (b < fs->sb.data_start || b >= fs->sb.total_blocks)
        b = fs->sb.data_start;
    while (examined < span) {
        int set = 0;
        rc = bitmap_read_bit(fs, b, &set);
        if (rc)
            break;
        if (!set) {
            rc = bitmap_write_bit(fs, b, 1);
            if (rc)
                break;
            fs->sb.free_blocks--;
            fs->alloc_cursor = b + 1;
            if (fs->alloc_cursor >= fs->sb.total_blocks)
                fs->alloc_cursor = fs->sb.data_start;
            *out = (uint32_t)b;
            pthread_mutex_unlock(&fs->alloc_mu);
            return 0;
        }
        examined++;
        b++;
        if (b >= fs->sb.total_blocks)
            b = fs->sb.data_start;
    }
    pthread_mutex_unlock(&fs->alloc_mu);
    return rc ? rc : -ENOSPC;
}

static int free_phys(struct fss *fs, uint32_t block)
{
    int set = 0;
    int rc;

    if (!data_block_ok(fs, block) || block == 0)
        return -EIO;
    pthread_mutex_lock(&fs->alloc_mu);
    rc = bitmap_read_bit(fs, block, &set);
    if (rc == 0 && !set)
        rc = -EIO;
    if (rc == 0)
        fss_cache_discard(fs->cache, block);
    if (rc == 0)
        rc = bitmap_write_bit(fs, block, 0);
    if (rc == 0) {
        fs->sb.free_blocks++;
        if ((uint64_t)block < fs->alloc_cursor)
            fs->alloc_cursor = block;
    }
    pthread_mutex_unlock(&fs->alloc_mu);
    return rc;
}

static int zero_block(struct fss *fs, uint32_t block)
{
    return fss_cache_write_full(fs->cache, block, fs->zero);
}

static int read_ptrs(struct fss *fs, uint32_t phys, uint32_t *dst)
{
    uint32_t n = fs->sb.block_size / 4u;
    uint32_t i;
    uint8_t *buf;
    int rc;

    if (phys == 0 || !data_block_ok(fs, phys))
        return -EIO;
    buf = block_mem(fs);
    if (!buf)
        return -ENOMEM;
    rc = fss_cache_read(fs->cache, phys, buf);
    if (rc == 0) {
        for (i = 0; i < n; i++)
            dst[i] = rd_u32(buf + (size_t)i * 4u);
    }
    free(buf);
    return rc;
}

static int write_ptrs(struct fss *fs, uint32_t phys, const uint32_t *src)
{
    uint32_t n = fs->sb.block_size / 4u;
    uint32_t i;
    uint8_t *buf;
    int rc;

    if (phys == 0 || !data_block_ok(fs, phys))
        return -EIO;
    buf = block_mem(fs);
    if (!buf)
        return -ENOMEM;
    for (i = 0; i < n; i++)
        wr_u32(buf + (size_t)i * 4u, src[i]);
    rc = fss_cache_write_full(fs->cache, phys, buf);
    free(buf);
    return rc;
}

static int ensure_table(struct fss *fs, uint32_t *phys)
{
    uint32_t block;
    int rc;

    if (*phys)
        return 0;
    rc = alloc_phys(fs, &block);
    if (rc)
        return rc;
    rc = zero_block(fs, block);
    if (rc) {
        free_phys(fs, block);
        return rc;
    }
    *phys = block;
    return 0;
}

static int table_slot(struct fss *fs, uint32_t table, uint32_t slot, int op,
                      uint32_t newv, uint32_t *out, int *created)
{
    uint32_t ppb = fs->sb.block_size / 4u;
    uint32_t *table_vals;
    uint32_t allocated = 0;
    int dirty = 0;
    int rc;

    if (created)
        *created = 0;
    if (slot >= ppb || table == 0)
        return -EIO;
    table_vals = calloc(ppb, sizeof(*table_vals));
    if (!table_vals)
        return -ENOMEM;
    rc = read_ptrs(fs, table, table_vals);
    if (rc) {
        free(table_vals);
        return rc;
    }
    if (out)
        *out = table_vals[slot];
    if (op == OP_SET && table_vals[slot] != newv) {
        table_vals[slot] = newv;
        dirty = 1;
    } else if (op == OP_ALLOC && table_vals[slot] == 0) {
        rc = alloc_phys(fs, &allocated);
        if (rc) {
            free(table_vals);
            return rc;
        }
        table_vals[slot] = allocated;
        dirty = 1;
        if (out)
            *out = allocated;
        if (created)
            *created = 1;
    }
    if (dirty)
        rc = write_ptrs(fs, table, table_vals);
    if (rc && allocated)
        free_phys(fs, allocated);
    free(table_vals);
    return rc;
}

static int slot_op(struct fss *fs, struct fss_inode_disk *d, uint64_t index,
                   int op, uint32_t newv, uint32_t *out, int *created)
{
    uint32_t ppb = fs->sb.block_size / 4u;
    uint64_t max_blocks = (uint64_t)FSS_NDIRECT + ppb + (uint64_t)ppb * ppb;
    uint32_t ignored = 0;
    int rc;

    if (!out)
        out = &ignored;
    if (created)
        *created = 0;
    if (index >= max_blocks)
        return -EFBIG;

    if (index < FSS_NDIRECT) {
        uint32_t cur = d->direct[index];
        *out = cur;
        if (op == OP_GET)
            return 0;
        if (op == OP_SET) {
            d->direct[index] = newv;
            return 0;
        }
        if (cur == 0) {
            uint32_t block;
            rc = alloc_phys(fs, &block);
            if (rc)
                return rc;
            d->direct[index] = block;
            *out = block;
            if (created)
                *created = 1;
        }
        return 0;
    }

    if (index < (uint64_t)FSS_NDIRECT + ppb) {
        uint32_t slot = (uint32_t)(index - FSS_NDIRECT);
        if (d->indirect == 0) {
            if (op == OP_GET || (op == OP_SET && newv == 0)) {
                *out = 0;
                return 0;
            }
            rc = ensure_table(fs, &d->indirect);
            if (rc)
                return rc;
        }
        return table_slot(fs, d->indirect, slot, op, newv, out, created);
    }

    {
        uint64_t rel = index - FSS_NDIRECT - ppb;
        uint32_t d1 = (uint32_t)(rel / ppb);
        uint32_t d2 = (uint32_t)(rel % ppb);
        uint32_t second = 0;

        if (d->double_indirect == 0) {
            if (op == OP_GET || (op == OP_SET && newv == 0)) {
                *out = 0;
                return 0;
            }
            rc = ensure_table(fs, &d->double_indirect);
            if (rc)
                return rc;
        }
        rc = table_slot(fs, d->double_indirect, d1, OP_GET, 0, &second, NULL);
        if (rc)
            return rc;
        if (second == 0) {
            uint32_t block = 0;
            if (op == OP_GET || (op == OP_SET && newv == 0)) {
                *out = 0;
                return 0;
            }
            rc = alloc_phys(fs, &block);
            if (rc)
                return rc;
            rc = zero_block(fs, block);
            if (rc) {
                free_phys(fs, block);
                return rc;
            }
            rc = table_slot(fs, d->double_indirect, d1, OP_SET, block, NULL, NULL);
            if (rc) {
                free_phys(fs, block);
                return rc;
            }
            second = block;
        }
        return table_slot(fs, second, d2, op, newv, out, created);
    }
}

static int free_ptr_table(struct fss *fs, uint32_t table, int nested)
{
    uint32_t ppb;
    uint32_t *vals;
    uint32_t i;
    int rc;

    if (table == 0)
        return 0;
    ppb = fs->sb.block_size / 4u;
    vals = calloc(ppb, sizeof(*vals));
    if (!vals)
        return -ENOMEM;
    rc = read_ptrs(fs, table, vals);
    if (rc == 0) {
        for (i = 0; i < ppb; i++) {
            if (!vals[i])
                continue;
            if (nested)
                rc = free_ptr_table(fs, vals[i], 0);
            else
                rc = free_phys(fs, vals[i]);
            if (rc)
                break;
        }
    }
    free(vals);
    if (rc)
        return rc;
    return free_phys(fs, table);
}

static int free_all_blocks(struct fss *fs, struct fss_inode_disk *d)
{
    int i;
    int rc;

    for (i = 0; i < FSS_NDIRECT; i++) {
        if (!d->direct[i])
            continue;
        rc = free_phys(fs, d->direct[i]);
        if (rc)
            return rc;
        d->direct[i] = 0;
    }
    if (d->indirect) {
        rc = free_ptr_table(fs, d->indirect, 0);
        if (rc)
            return rc;
        d->indirect = 0;
    }
    if (d->double_indirect) {
        rc = free_ptr_table(fs, d->double_indirect, 1);
        if (rc)
            return rc;
        d->double_indirect = 0;
    }
    d->size = 0;
    return 0;
}

static int count_ptr_table(struct fss *fs, uint32_t table, int nested, uint64_t *count)
{
    uint32_t ppb;
    uint32_t *vals;
    uint32_t i;
    int rc;

    if (table == 0)
        return 0;
    ppb = fs->sb.block_size / 4u;
    vals = calloc(ppb, sizeof(*vals));
    if (!vals)
        return -ENOMEM;
    rc = read_ptrs(fs, table, vals);
    if (rc == 0) {
        (*count)++;
        for (i = 0; i < ppb; i++) {
            if (!vals[i])
                continue;
            if (nested) {
                rc = count_ptr_table(fs, vals[i], 0, count);
                if (rc)
                    break;
            } else {
                (*count)++;
            }
        }
    }
    free(vals);
    return rc;
}

static int count_blocks(struct fss *fs, const struct fss_inode_disk *d, uint64_t *count)
{
    int i;
    int rc = 0;

    *count = 0;
    for (i = 0; i < FSS_NDIRECT; i++) {
        if (d->direct[i])
            (*count)++;
    }
    if (d->indirect) {
        rc = count_ptr_table(fs, d->indirect, 0, count);
        if (rc)
            return rc;
    }
    if (d->double_indirect)
        rc = count_ptr_table(fs, d->double_indirect, 1, count);
    return rc;
}

static int drop_unused_tables(struct fss *fs, struct fss_inode_disk *d, uint64_t keep_blocks)
{
    uint32_t ppb = fs->sb.block_size / 4u;
    int rc;

    if (keep_blocks <= FSS_NDIRECT && d->indirect) {
        rc = free_phys(fs, d->indirect);
        if (rc)
            return rc;
        d->indirect = 0;
    }
    if (keep_blocks <= (uint64_t)FSS_NDIRECT + ppb && d->double_indirect) {
        rc = free_ptr_table(fs, d->double_indirect, 1);
        if (rc)
            return rc;
        d->double_indirect = 0;
        return 0;
    }
    if (d->double_indirect && keep_blocks > (uint64_t)FSS_NDIRECT + ppb) {
        uint32_t *top;
        uint32_t i;
        int dirty = 0;
        uint64_t base = (uint64_t)FSS_NDIRECT + ppb;

        top = calloc(ppb, sizeof(*top));
        if (!top)
            return -ENOMEM;
        rc = read_ptrs(fs, d->double_indirect, top);
        if (rc == 0) {
            for (i = 0; i < ppb; i++) {
                uint64_t start = base + (uint64_t)i * ppb;
                if (top[i] && start >= keep_blocks) {
                    rc = free_phys(fs, top[i]);
                    if (rc)
                        break;
                    top[i] = 0;
                    dirty = 1;
                }
            }
            if (rc == 0 && dirty)
                rc = write_ptrs(fs, d->double_indirect, top);
        }
        free(top);
        return rc;
    }
    return 0;
}

static int truncate_inode(struct fss *fs, uint32_t ino, uint64_t new_size)
{
    struct fss_inode_disk *d = &fs->inodes[ino].disk;
    uint32_t bs = fs->sb.block_size;
    uint64_t old = d->size;
    int rc;

    if (new_size > max_file_bytes(fs))
        return -EFBIG;
    if (new_size == old)
        return 0;
    if (new_size > old) {
        d->size = new_size;
        d->mtime = d->ctime = now_sec();
        return commit_inode(fs, ino);
    }
    if (new_size == 0) {
        rc = free_all_blocks(fs, d);
        if (rc)
            return rc;
        d->size = 0;
        d->mtime = d->ctime = now_sec();
        return commit_inode(fs, ino);
    }

    {
        uint64_t new_blocks = (new_size + bs - 1u) / bs;
        uint64_t old_blocks = (old + bs - 1u) / bs;
        uint64_t idx;

        for (idx = new_blocks; idx < old_blocks; idx++) {
            uint32_t phys = 0;
            rc = slot_op(fs, d, idx, OP_GET, 0, &phys, NULL);
            if (rc)
                return rc;
            if (!phys)
                continue;
            rc = free_phys(fs, phys);
            if (rc)
                return rc;
            rc = slot_op(fs, d, idx, OP_SET, 0, NULL, NULL);
            if (rc)
                return rc;
        }
        rc = drop_unused_tables(fs, d, new_blocks);
        if (rc)
            return rc;
        if ((new_size % bs) != 0) {
            uint32_t phys = 0;
            rc = slot_op(fs, d, new_size / bs, OP_GET, 0, &phys, NULL);
            if (rc)
                return rc;
            if (phys) {
                uint8_t *blk = block_mem(fs);
                if (!blk)
                    return -ENOMEM;
                rc = fss_cache_read(fs->cache, phys, blk);
                if (rc == 0) {
                    uint32_t tail = (uint32_t)(new_size % bs);
                    memset(blk + tail, 0, bs - tail);
                    rc = fss_cache_write_full(fs->cache, phys, blk);
                }
                free(blk);
                if (rc)
                    return rc;
            }
        }
    }
    d->size = new_size;
    d->mtime = d->ctime = now_sec();
    return commit_inode(fs, ino);
}

static int transfer_run(struct fss *fs, uint64_t block, uint32_t count,
                        uint8_t *buf, int do_write)
{
    size_t nbytes = (size_t)count * fs->sb.block_size;
    int need_bounce;
    int rc;

    need_bounce = fs->dev->o_direct &&
                  (((uintptr_t)buf % fs->dev->align) != 0);
    if (!need_bounce) {
        if (do_write)
            rc = fss_dev_write_blocks(fs->dev, block, count, buf);
        else
            rc = fss_dev_read_blocks(fs->dev, block, count, buf);
    } else {
        uint8_t *bounce = alloc_aligned(fs->dev->align, nbytes);
        if (!bounce)
            return -ENOMEM;
        if (do_write) {
            memcpy(bounce, buf, nbytes);
            rc = fss_dev_write_blocks(fs->dev, block, count, bounce);
        } else {
            rc = fss_dev_read_blocks(fs->dev, block, count, bounce);
            if (rc == 0)
                memcpy(buf, bounce, nbytes);
        }
        free(bounce);
    }
    if (rc == 0) {
        if (do_write)
            fss_cache_account_write(fs->cache, count);
        else
            fss_cache_account_read(fs->cache, count);
    }
    return rc;
}

static void rollback_block(struct fss *fs, struct fss_inode_disk *d, uint64_t index,
                           int created)
{
    uint32_t phys = 0;

    if (!created)
        return;
    if (slot_op(fs, d, index, OP_GET, 0, &phys, NULL) == 0 && phys)
        free_phys(fs, phys);
    slot_op(fs, d, index, OP_SET, 0, NULL, NULL);
}

static int inode_io_write(struct fss *fs, uint32_t ino, uint64_t offset,
                          const void *buf, size_t len, size_t *written)
{
    struct fss_inode_disk *d = &fs->inodes[ino].disk;
    const uint8_t *src = buf;
    uint32_t bs = fs->sb.block_size;
    size_t done = 0;
    int rc = 0;

    if (len == 0) {
        if (written)
            *written = 0;
        return 0;
    }
    if (offset > UINT64_MAX - len || offset + len > max_file_bytes(fs))
        return -EFBIG;

    while (done < len && rc == 0) {
        uint64_t pos = offset + done;
        uint64_t bindex = pos / bs;
        uint32_t boff = (uint32_t)(pos % bs);
        size_t chunk = (size_t)bs - boff;
        if (chunk > len - done)
            chunk = len - done;

        if (boff == 0 && chunk == bs && !fss_cache_is_enabled(fs->cache)) {
            enum { RUN = 64 };
            uint32_t phys[RUN];
            int created[RUN];
            size_t run = 0;
            uint32_t pending = 0;
            int pending_created = 0;
            int have_pending = 0;

            while (run < RUN && done + (run + 1) * (size_t)bs <= len) {
                uint32_t p = 0;
                int cflag = 0;
                rc = slot_op(fs, d, bindex + run, OP_ALLOC, 0, &p, &cflag);
                if (rc)
                    break;
                if (p == 0 || !data_block_ok(fs, p)) {
                    rc = -EIO;
                    break;
                }
                if (run > 0 && p != phys[0] + run) {
                    pending = p;
                    pending_created = cflag;
                    have_pending = 1;
                    break;
                }
                phys[run] = p;
                created[run] = cflag;
                run++;
            }
            if (rc) {
                size_t k;
                for (k = 0; k < run; k++)
                    rollback_block(fs, d, bindex + k, created[k]);
                if (have_pending)
                    rollback_block(fs, d, bindex + run, pending_created);
                break;
            }
            if (run > 0) {
                rc = transfer_run(fs, phys[0], (uint32_t)run,
                                  (uint8_t *)(src + done), 1);
                if (rc) {
                    size_t k;
                    for (k = 0; k < run; k++)
                        rollback_block(fs, d, bindex + k, created[k]);
                    if (have_pending)
                        rollback_block(fs, d, bindex + run, pending_created);
                    break;
                }
                done += run * (size_t)bs;
            }
            if (have_pending) {
                rc = transfer_run(fs, pending, 1, (uint8_t *)(src + done), 1);
                if (rc) {
                    rollback_block(fs, d, bindex + run, pending_created);
                    break;
                }
                done += bs;
            }
            continue;
        }

        {
            uint32_t phys = 0;
            int created = 0;
            uint8_t *blk;

            rc = slot_op(fs, d, bindex, OP_ALLOC, 0, &phys, &created);
            if (rc)
                break;
            if (phys == 0 || !data_block_ok(fs, phys)) {
                rc = -EIO;
                break;
            }
            blk = block_mem(fs);
            if (!blk) {
                rc = -ENOMEM;
                rollback_block(fs, d, bindex, created);
                break;
            }
            if (boff == 0 && chunk == bs) {
                memcpy(blk, src + done, bs);
            } else if (created) {
                memset(blk, 0, bs);
                memcpy(blk + boff, src + done, chunk);
            } else {
                rc = fss_cache_read(fs->cache, phys, blk);
                if (rc == 0)
                    memcpy(blk + boff, src + done, chunk);
            }
            if (rc == 0)
                rc = fss_cache_write_full(fs->cache, phys, blk);
            free(blk);
            if (rc) {
                rollback_block(fs, d, bindex, created);
                break;
            }
            done += chunk;
        }
    }

    if (done > 0) {
        uint64_t end = offset + done;
        if (end > d->size)
            d->size = end;
        d->mtime = now_sec();
    }
    if (done > 0 || rc != 0) {
        int crc = commit_inode(fs, ino);
        if (!rc)
            rc = crc;
    }
    if (written)
        *written = done;
    return rc;
}

static int inode_io_read(struct fss *fs, uint32_t ino, uint64_t offset,
                         void *buf, size_t len, size_t *nread)
{
    struct fss_inode_disk *d = &fs->inodes[ino].disk;
    uint8_t *dst = buf;
    uint32_t bs = fs->sb.block_size;
    size_t done = 0;
    int rc = 0;

    if (offset >= d->size) {
        if (nread)
            *nread = 0;
        return 0;
    }
    if (len > d->size - offset)
        len = (size_t)(d->size - offset);
    if (len == 0) {
        if (nread)
            *nread = 0;
        return 0;
    }

    while (done < len && rc == 0) {
        uint64_t pos = offset + done;
        uint64_t bindex = pos / bs;
        uint32_t boff = (uint32_t)(pos % bs);
        size_t chunk = (size_t)bs - boff;
        uint32_t phys = 0;

        if (chunk > len - done)
            chunk = len - done;

        if (boff == 0 && chunk == bs && !fss_cache_is_enabled(fs->cache)) {
            enum { RUN = 64 };
            uint32_t run_phys[RUN];
            size_t run = 0;

            while (run < RUN && done + (run + 1) * (size_t)bs <= len) {
                uint32_t p = 0;
                rc = slot_op(fs, d, bindex + run, OP_GET, 0, &p, NULL);
                if (rc)
                    break;
                if (p == 0 || (run > 0 && p != run_phys[0] + run))
                    break;
                if (!data_block_ok(fs, p)) {
                    rc = -EIO;
                    break;
                }
                run_phys[run++] = p;
            }
            if (rc)
                break;
            if (run > 0) {
                rc = transfer_run(fs, run_phys[0], (uint32_t)run, dst + done, 0);
                if (rc)
                    break;
                done += run * (size_t)bs;
                continue;
            }
        }

        rc = slot_op(fs, d, bindex, OP_GET, 0, &phys, NULL);
        if (rc)
            break;
        if (phys == 0) {
            memset(dst + done, 0, chunk);
        } else if (!data_block_ok(fs, phys)) {
            rc = -EIO;
            break;
        } else if (boff == 0 && chunk == bs) {
            rc = fss_cache_read(fs->cache, phys, dst + done);
            if (rc)
                break;
        } else {
            uint8_t *blk = block_mem(fs);
            if (!blk) {
                rc = -ENOMEM;
                break;
            }
            rc = fss_cache_read(fs->cache, phys, blk);
            if (rc == 0)
                memcpy(dst + done, blk + boff, chunk);
            free(blk);
            if (rc)
                break;
        }
        done += chunk;
    }
    if (nread)
        *nread = done;
    return rc;
}

static int dir_find(struct fss *fs, uint32_t dir, const char *name, uint32_t *ino,
                    uint32_t *gen, uint16_t *mode, uint64_t *off)
{
    struct fss_inode_disk *d = &fs->inodes[dir].disk;
    uint64_t o;

    if (d->mode != FSS_MODE_DIR)
        return -ENOTDIR;
    for (o = 0; o + FSS_DIRENT_BYTES <= d->size; o += FSS_DIRENT_BYTES) {
        uint8_t raw[FSS_DIRENT_BYTES];
        char ent_name[FSS_NAME_MAX + 1];
        uint32_t e_ino = 0;
        uint32_t e_gen = 0;
        uint16_t e_mode = 0;
        size_t n = 0;
        int rc = inode_io_read(fs, dir, o, raw, sizeof raw, &n);
        if (rc)
            return rc;
        if (n != sizeof raw)
            return -EIO;
        rc = dirent_decode(raw, &e_ino, &e_gen, &e_mode, ent_name, sizeof ent_name);
        if (rc)
            return rc;
        if (e_ino == 0)
            continue;
        if (strcmp(ent_name, name) == 0) {
            if (ino)
                *ino = e_ino;
            if (gen)
                *gen = e_gen;
            if (mode)
                *mode = e_mode;
            if (off)
                *off = o;
            return 0;
        }
    }
    return -ENOENT;
}

static int dir_add(struct fss *fs, uint32_t dir, const char *name, uint32_t ino,
                   uint32_t gen, uint16_t mode)
{
    struct fss_inode_disk *d = &fs->inodes[dir].disk;
    uint64_t slot = UINT64_MAX;
    uint64_t o;
    uint8_t raw[FSS_DIRENT_BYTES];
    size_t n = 0;
    size_t namelen;
    int rc;

    namelen = strlen(name);
    if (namelen == 0 || namelen > FSS_NAME_MAX)
        return -ENAMETOOLONG;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;
    if ((d->size % FSS_DIRENT_BYTES) != 0)
        return -EIO;

    for (o = 0; o + FSS_DIRENT_BYTES <= d->size; o += FSS_DIRENT_BYTES) {
        char ent_name[FSS_NAME_MAX + 1];
        uint32_t e_ino = 0, e_gen = 0;
        uint16_t e_mode = 0;
        uint8_t exist[FSS_DIRENT_BYTES];
        rc = inode_io_read(fs, dir, o, exist, sizeof exist, &n);
        if (rc)
            return rc;
        rc = dirent_decode(exist, &e_ino, &e_gen, &e_mode, ent_name, sizeof ent_name);
        if (rc)
            return rc;
        if (e_ino != 0 && strcmp(ent_name, name) == 0)
            return -EEXIST;
        if (e_ino == 0 && slot == UINT64_MAX)
            slot = o;
    }
    if (slot == UINT64_MAX)
        slot = d->size;
    d->ctime = now_sec();
    dirent_encode(ino, gen, mode, name, raw);
    rc = inode_io_write(fs, dir, slot, raw, sizeof raw, &n);
    if (rc)
        return rc;
    if (n != sizeof raw)
        return -EIO;
    return 0;
}

static int dir_clear(struct fss *fs, uint32_t dir, uint64_t off)
{
    uint8_t raw[FSS_DIRENT_BYTES];
    size_t n = 0;

    memset(raw, 0, sizeof raw);
    fs->inodes[dir].disk.ctime = now_sec();
    return inode_io_write(fs, dir, off, raw, sizeof raw, &n);
}

static int dir_is_empty(struct fss *fs, uint32_t dir)
{
    struct fss_inode_disk *d = &fs->inodes[dir].disk;
    uint64_t o;

    for (o = 0; o + FSS_DIRENT_BYTES <= d->size; o += FSS_DIRENT_BYTES) {
        uint8_t raw[FSS_DIRENT_BYTES];
        char ent_name[FSS_NAME_MAX + 1];
        uint32_t e_ino = 0, e_gen = 0;
        uint16_t e_mode = 0;
        size_t n = 0;
        int rc = inode_io_read(fs, dir, o, raw, sizeof raw, &n);
        if (rc)
            return rc;
        rc = dirent_decode(raw, &e_ino, &e_gen, &e_mode, ent_name, sizeof ent_name);
        if (rc)
            return rc;
        if (e_ino == 0)
            continue;
        if (strcmp(ent_name, ".") == 0 || strcmp(ent_name, "..") == 0)
            continue;
        return 0;
    }
    return 1;
}

static int alloc_inode(struct fss *fs, uint16_t mode, uint32_t *out)
{
    uint32_t ino;
    uint32_t gen;
    struct fss_inode_disk *d;
    int rc;

    pthread_mutex_lock(&fs->alloc_mu);
    if (fs->freelist_top == 0) {
        pthread_mutex_unlock(&fs->alloc_mu);
        return -ENOSPC;
    }
    ino = fs->freelist[--fs->freelist_top];
    fs->sb.free_inodes = fs->freelist_top;
    pthread_mutex_unlock(&fs->alloc_mu);

    pthread_rwlock_wrlock(&fs->inodes[ino].lock);
    d = &fs->inodes[ino].disk;
    gen = d->generation == 0 ? 1u : d->generation;
    memset(d, 0, sizeof(*d));
    d->mode = mode;
    d->generation = gen;
    d->nlink = (mode == FSS_MODE_DIR) ? 2u : 1u;
    d->ctime = d->mtime = now_sec();
    rc = commit_inode(fs, ino);
    pthread_rwlock_unlock(&fs->inodes[ino].lock);
    if (rc) {
        pthread_rwlock_wrlock(&fs->inodes[ino].lock);
        memset(&fs->inodes[ino].disk, 0, sizeof(fs->inodes[ino].disk));
        fs->inodes[ino].disk.generation = gen;
        pthread_mutex_lock(&fs->alloc_mu);
        fs->freelist[fs->freelist_top++] = ino;
        fs->sb.free_inodes = fs->freelist_top;
        commit_inode(fs, ino);
        pthread_mutex_unlock(&fs->alloc_mu);
        pthread_rwlock_unlock(&fs->inodes[ino].lock);
        return rc;
    }
    *out = ino;
    return 0;
}

static int free_inode_slot(struct fss *fs, uint32_t ino)
{
    struct fss_inode_disk *d = &fs->inodes[ino].disk;
    uint32_t gen;
    int rc;

    pthread_mutex_lock(&fs->alloc_mu);
    gen = d->generation + 1u;
    if (gen == 0)
        gen = 1;
    memset(d, 0, sizeof(*d));
    d->generation = gen;
    fs->freelist[fs->freelist_top++] = ino;
    fs->sb.free_inodes = fs->freelist_top;
    rc = commit_inode(fs, ino);
    pthread_mutex_unlock(&fs->alloc_mu);
    return rc;
}

static int split_path(const char *path, char comps[][FSS_NAME_MAX + 1], int maxc,
                      int *nout)
{
    const char *p;
    int n = 0;

    if (!path || path[0] != '/')
        return -EINVAL;
    if (strlen(path) > 4096)
        return -ENAMETOOLONG;
    p = path;
    while (*p) {
        const char *start;
        size_t len;
        while (*p == '/')
            p++;
        if (*p == 0)
            break;
        start = p;
        while (*p && *p != '/')
            p++;
        len = (size_t)(p - start);
        if (len > FSS_NAME_MAX)
            return -ENAMETOOLONG;
        if (len == 1 && start[0] == '.')
            continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n > 0)
                n--;
            continue;
        }
        if (n >= maxc)
            return -ENAMETOOLONG;
        memcpy(comps[n], start, len);
        comps[n][len] = 0;
        n++;
    }
    *nout = n;
    return 0;
}

static int lock_ino(struct fss *fs, uint32_t ino, uint32_t gen, int exclusive,
                    uint16_t expect)
{
    struct fss_inode_disk *d;

    if (ino == 0 || ino >= fs->sb.inode_count)
        return -ENOENT;
    if (exclusive)
        pthread_rwlock_wrlock(&fs->inodes[ino].lock);
    else
        pthread_rwlock_rdlock(&fs->inodes[ino].lock);
    d = &fs->inodes[ino].disk;
    if (d->mode == 0 || d->generation != gen) {
        pthread_rwlock_unlock(&fs->inodes[ino].lock);
        return -ENOENT;
    }
    if (expect && d->mode != expect) {
        int err = d->mode == FSS_MODE_DIR ? EISDIR : ENOTDIR;
        pthread_rwlock_unlock(&fs->inodes[ino].lock);
        return -err;
    }
    return 0;
}

static void unlock_ino(struct fss *fs, uint32_t ino)
{
    pthread_rwlock_unlock(&fs->inodes[ino].lock);
}

static int walk(struct fss *fs, const char *path, struct walk_result *w)
{
    char comps[128][FSS_NAME_MAX + 1];
    int ncomps = 0;
    uint32_t cur = FSS_ROOT_INO;
    uint32_t cur_gen;
    int i;
    int rc;

    memset(w, 0, sizeof(*w));
    rc = split_path(path, comps, 128, &ncomps);
    if (rc)
        return rc;

    pthread_rwlock_rdlock(&fs->inodes[cur].lock);
    if (fs->inodes[cur].disk.mode != FSS_MODE_DIR) {
        pthread_rwlock_unlock(&fs->inodes[cur].lock);
        return -EIO;
    }
    cur_gen = fs->inodes[cur].disk.generation;
    pthread_rwlock_unlock(&fs->inodes[cur].lock);

    if (ncomps == 0) {
        w->ino = cur;
        w->gen = cur_gen;
        w->mode = FSS_MODE_DIR;
        w->parent = 0;
        return 0;
    }

    for (i = 0; i < ncomps - 1; i++) {
        uint32_t next = 0;
        uint32_t next_gen = 0;
        uint16_t next_mode = 0;

        pthread_rwlock_rdlock(&fs->inodes[cur].lock);
        if (fs->inodes[cur].disk.generation != cur_gen ||
            fs->inodes[cur].disk.mode != FSS_MODE_DIR) {
            pthread_rwlock_unlock(&fs->inodes[cur].lock);
            return -ENOENT;
        }
        rc = dir_find(fs, cur, comps[i], &next, &next_gen, &next_mode, NULL);
        pthread_rwlock_unlock(&fs->inodes[cur].lock);
        if (rc)
            return rc;
        if (next_mode != FSS_MODE_DIR)
            return -ENOTDIR;
        cur = next;
        cur_gen = next_gen;
    }

    pthread_rwlock_rdlock(&fs->inodes[cur].lock);
    if (fs->inodes[cur].disk.generation != cur_gen ||
        fs->inodes[cur].disk.mode != FSS_MODE_DIR) {
        pthread_rwlock_unlock(&fs->inodes[cur].lock);
        return -ENOENT;
    }
    w->parent = cur;
    w->parent_gen = fs->inodes[cur].disk.generation;
    memcpy(w->name, comps[ncomps - 1], FSS_NAME_MAX + 1);
    rc = dir_find(fs, cur, w->name, &w->ino, &w->gen, &w->mode, NULL);
    pthread_rwlock_unlock(&fs->inodes[cur].lock);
    if (rc == -ENOENT) {
        w->ino = 0;
        return 0;
    }
    return rc;
}

static int check_parent_locked(struct fss *fs, const struct walk_result *w)
{
    struct fss_inode_disk *d = &fs->inodes[w->parent].disk;
    if (d->generation != w->parent_gen || d->mode != FSS_MODE_DIR)
        return -ENOENT;
    return 0;
}

static int destroy_inode(struct fss *fs, uint32_t ino)
{
    int rc = free_all_blocks(fs, &fs->inodes[ino].disk);
    if (rc)
        return rc;
    return free_inode_slot(fs, ino);
}

static int create_node(struct fss *fs, const char *path, uint16_t mode)
{
    struct walk_result w;
    uint32_t ino = 0;
    uint32_t gen;
    int rc;

    rc = walk(fs, path, &w);
    if (rc)
        return rc;
    if (w.parent == 0)
        return -EEXIST;
    if (w.ino != 0)
        return -EEXIST;

    pthread_rwlock_wrlock(&fs->inodes[w.parent].lock);
    rc = check_parent_locked(fs, &w);
    if (rc == 0) {
        uint32_t existing = 0;
        rc = dir_find(fs, w.parent, w.name, &existing, NULL, NULL, NULL);
        if (rc == -ENOENT)
            rc = 0;
        else if (rc == 0)
            rc = -EEXIST;
    }
    if (rc == 0)
        rc = alloc_inode(fs, mode, &ino);
    if (rc == 0 && mode == FSS_MODE_DIR) {
        uint8_t raw[FSS_DIRENT_BYTES * 2];
        size_t n = 0;
        pthread_rwlock_wrlock(&fs->inodes[ino].lock);
        gen = fs->inodes[ino].disk.generation;
        dirent_encode(ino, gen, FSS_MODE_DIR, ".", raw);
        dirent_encode(w.parent, fs->inodes[w.parent].disk.generation, FSS_MODE_DIR,
                      "..", raw + FSS_DIRENT_BYTES);
        rc = inode_io_write(fs, ino, 0, raw, sizeof raw, &n);
        if (rc == 0 && n != sizeof raw)
            rc = -EIO;
        if (rc)
            destroy_inode(fs, ino);
        pthread_rwlock_unlock(&fs->inodes[ino].lock);
    }
    if (rc == 0) {
        if (mode == FSS_MODE_DIR && fs->inodes[w.parent].disk.nlink < UINT16_MAX)
            fs->inodes[w.parent].disk.nlink++;
        rc = dir_add(fs, w.parent, w.name, ino, fs->inodes[ino].disk.generation, mode);
        if (rc) {
            if (mode == FSS_MODE_DIR && fs->inodes[w.parent].disk.nlink > 2)
                fs->inodes[w.parent].disk.nlink--;
            pthread_rwlock_wrlock(&fs->inodes[ino].lock);
            destroy_inode(fs, ino);
            pthread_rwlock_unlock(&fs->inodes[ino].lock);
        }
    }
    pthread_rwlock_unlock(&fs->inodes[w.parent].lock);
    return rc;
}

static int remove_node(struct fss *fs, const char *path, int directory)
{
    struct walk_result w;
    uint32_t ino = 0;
    uint32_t gen = 0;
    uint16_t mode = 0;
    uint64_t off = 0;
    int rc;

    rc = walk(fs, path, &w);
    if (rc)
        return rc;
    if (w.parent == 0)
        return -EINVAL;

    pthread_rwlock_wrlock(&fs->inodes[w.parent].lock);
    rc = check_parent_locked(fs, &w);
    if (rc == 0)
        rc = dir_find(fs, w.parent, w.name, &ino, &gen, &mode, &off);
    if (rc == 0) {
        if (directory && mode != FSS_MODE_DIR)
            rc = -ENOTDIR;
        if (!directory && mode != FSS_MODE_FILE)
            rc = -EISDIR;
    }
    if (rc == 0) {
        pthread_rwlock_wrlock(&fs->inodes[ino].lock);
        if (fs->inodes[ino].disk.generation != gen || fs->inodes[ino].disk.mode != mode)
            rc = -ENOENT;
        if (rc == 0 && directory) {
            int empty = dir_is_empty(fs, ino);
            if (empty < 0)
                rc = empty;
            else if (!empty)
                rc = -ENOTEMPTY;
        }
        if (rc == 0)
            rc = dir_clear(fs, w.parent, off);
        if (rc == 0 && directory && fs->inodes[w.parent].disk.nlink > 2) {
            fs->inodes[w.parent].disk.nlink--;
            rc = commit_inode(fs, w.parent);
        }
        if (rc == 0)
            rc = destroy_inode(fs, ino);
        pthread_rwlock_unlock(&fs->inodes[ino].lock);
    }
    pthread_rwlock_unlock(&fs->inodes[w.parent].lock);
    return rc;
}

static int sync_unlocked(struct fss *fs)
{
    uint8_t *blk;
    int rc;
    int rc2;

    if (fs->read_only)
        return 0;

    rc = fss_cache_flush(fs->cache);
    blk = block_mem(fs);
    if (!blk)
        return rc ? rc : -ENOMEM;
    pthread_mutex_lock(&fs->alloc_mu);
    super_encode(&fs->sb, blk, fs->sb.block_size);
    pthread_mutex_unlock(&fs->alloc_mu);
    rc2 = fss_dev_write_blocks(fs->dev, 0, 1, blk);
    free(blk);
    if (rc == 0)
        rc = rc2;
    rc2 = fss_dev_sync(fs->dev);
    if (rc == 0)
        rc = rc2;
    return rc;
}

static int scan_space(struct fss *fs)
{
    uint32_t bs = fs->sb.block_size;
    uint8_t *buf;
    uint32_t bi;
    uint64_t free_blocks = 0;
    uint64_t cursor = 0;
    uint32_t per;
    uint32_t ib;
    uint32_t i;

    buf = block_mem(fs);
    if (!buf)
        return -ENOMEM;
    for (bi = 0; bi < fs->sb.bitmap_blocks; bi++) {
        uint64_t base;
        uint64_t bit;
        int rc = fss_cache_read(fs->cache, fs->sb.bitmap_start + bi, buf);
        if (rc) {
            free(buf);
            return rc;
        }
        base = (uint64_t)bi * bs * 8u;
        for (bit = 0; bit < (uint64_t)bs * 8u; bit++) {
            uint64_t block = base + bit;
            int set;
            if (block >= fs->sb.total_blocks)
                break;
            set = (buf[bit / 8u] >> (bit % 8u)) & 1;
            if (block >= fs->sb.data_start && !set) {
                free_blocks++;
                if (cursor == 0)
                    cursor = block;
            }
        }
    }

    per = bs / FSS_INODE_BYTES;
    for (ib = 0; ib < fs->sb.inode_blocks; ib++) {
        int rc = fss_cache_read(fs->cache, fs->sb.inode_start + ib, buf);
        if (rc) {
            free(buf);
            return rc;
        }
        for (i = 0; i < per; i++) {
            uint32_t ino = ib * per + i;
            if (ino >= fs->sb.inode_count)
                break;
            inode_decode(buf + (size_t)i * FSS_INODE_BYTES, &fs->inodes[ino].disk);
        }
    }
    free(buf);

    fs->freelist_top = 0;
    for (i = fs->sb.inode_count - 1; i >= 1; i--) {
        if (fs->inodes[i].disk.mode == 0)
            fs->freelist[fs->freelist_top++] = i;
        if (i == 1)
            break;
    }
    fs->sb.free_inodes = fs->freelist_top;
    fs->sb.free_blocks = free_blocks;
    fs->alloc_cursor = cursor ? cursor : fs->sb.data_start;
    return 0;
}

static uint32_t choose_inodes(uint64_t total, uint32_t requested)
{
    uint64_t n;
    if (requested)
        return requested;
    n = total / 16u;
    if (n < 16)
        n = 16;
    if (n > 65536)
        n = 65536;
    return (uint32_t)n;
}

int fss_format(const char *path, const fss_format_opts *opts)
{
    struct fss_format_opts local;
    struct fss_dev *dev = NULL;
    struct fss_super sb;
    uint32_t bs;
    uint64_t size;
    uint64_t total;
    uint32_t inodes;
    uint32_t bitmap_blocks;
    uint32_t inode_blocks;
    uint64_t data_start;
    uint8_t *blk = NULL;
    uint64_t b;
    int rc;

    if (!path)
        return -EINVAL;
    if (!opts) {
        memset(&local, 0, sizeof local);
        opts = &local;
    }
    bs = opts->block_size ? opts->block_size : FSS_BLOCK_DEFAULT;
    if (bs < 512 || bs > 65536 || (bs & (bs - 1)) != 0 || (bs % FSS_INODE_BYTES) != 0)
        return -EINVAL;

    rc = fss_dev_open(path, 0, 0, 1, &dev);
    if (rc)
        return rc;
    size = opts->size_bytes ? opts->size_bytes : dev->size_bytes;
    if (size < bs) {
        fss_dev_close(dev);
        return -EINVAL;
    }
    size -= size % bs;
    rc = fss_dev_set_block_size(dev, bs);
    if (rc) {
        fss_dev_close(dev);
        return rc;
    }
    rc = fss_dev_set_size(dev, size);
    if (rc) {
        fss_dev_close(dev);
        return rc;
    }
    total = size / bs;
    if (total > UINT32_MAX || total < 8) {
        fss_dev_close(dev);
        return total > UINT32_MAX ? -EFBIG : -ENOSPC;
    }

    inodes = choose_inodes(total, opts->inode_count);
    for (;;) {
        uint64_t bitmap_bytes = (total + 7u) / 8u;
        bitmap_blocks = (uint32_t)((bitmap_bytes + bs - 1u) / bs);
        inode_blocks = (uint32_t)(((uint64_t)inodes * FSS_INODE_BYTES + bs - 1u) / bs);
        data_start = 1ull + bitmap_blocks + inode_blocks;
        if (data_start < total && inodes >= 16 &&
            (uint64_t)inode_blocks * (bs / FSS_INODE_BYTES) >= inodes)
            break;
        if (opts->inode_count || inodes <= 16) {
            fss_dev_close(dev);
            return -ENOSPC;
        }
        inodes /= 2;
        if (inodes < 16)
            inodes = 16;
    }

    blk = alloc_aligned(dev->align, bs);
    if (!blk) {
        fss_dev_close(dev);
        return -ENOMEM;
    }
    memset(blk, 0, bs);
    for (b = 0; b <= data_start; b++) {
        rc = fss_dev_write_blocks(dev, b, 1, blk);
        if (rc)
            goto out;
    }

    {
        uint64_t marked = data_start + 1;
        for (b = 0; b < bitmap_blocks; b++) {
            uint64_t base = b * (uint64_t)bs * 8u;
            uint64_t bit;
            memset(blk, 0, bs);
            for (bit = 0; bit < (uint64_t)bs * 8u; bit++) {
                uint64_t block = base + bit;
                if (block < marked && block < total)
                    blk[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
            }
            rc = fss_dev_write_blocks(dev, 1u + b, 1, blk);
            if (rc)
                goto out;
        }
    }

    {
        struct fss_inode_disk root;
        int64_t now = now_sec();
        memset(&root, 0, sizeof root);
        root.mode = FSS_MODE_DIR;
        root.nlink = 2;
        root.generation = 1;
        root.size = FSS_DIRENT_BYTES * 2;
        root.mtime = now;
        root.ctime = now;
        root.direct[0] = (uint32_t)data_start;
        memset(blk, 0, bs);
        inode_encode(&root, blk + FSS_INODE_BYTES);
        rc = fss_dev_write_blocks(dev, 1u + bitmap_blocks, 1, blk);
        if (rc)
            goto out;

        memset(blk, 0, bs);
        dirent_encode(FSS_ROOT_INO, 1, FSS_MODE_DIR, ".", blk);
        dirent_encode(FSS_ROOT_INO, 1, FSS_MODE_DIR, "..", blk + FSS_DIRENT_BYTES);
        rc = fss_dev_write_blocks(dev, data_start, 1, blk);
        if (rc)
            goto out;
    }

    memset(&sb, 0, sizeof sb);
    sb.magic = FSS_MAGIC;
    sb.version = FSS_VERSION;
    sb.block_size = bs;
    sb.total_blocks = total;
    sb.bitmap_start = 1;
    sb.bitmap_blocks = bitmap_blocks;
    sb.inode_count = inodes;
    sb.inode_start = 1u + bitmap_blocks;
    sb.inode_blocks = inode_blocks;
    sb.root_ino = FSS_ROOT_INO;
    sb.data_start = data_start;
    sb.data_blocks = total - data_start;
    sb.free_blocks = sb.data_blocks - 1;
    sb.free_inodes = inodes - 2;
    memset(sb.label, 0, sizeof sb.label);
    if (opts->label)
        snprintf(sb.label, sizeof sb.label, "%s", opts->label);
    else
        snprintf(sb.label, sizeof sb.label, "fss");
    super_encode(&sb, blk, bs);
    rc = fss_dev_write_blocks(dev, 0, 1, blk);
    if (rc)
        goto out;
    rc = fss_dev_sync(dev);

out:
    free(blk);
    fss_dev_close(dev);
    return rc;
}

int fss_open(const char *path, const fss_open_opts *opts, fss_t **out)
{
    struct fss_open_opts local;
    struct fss *fs;
    uint8_t *probe = NULL;
    int rc;

    if (!path || !out)
        return -EINVAL;
    if (!opts) {
        memset(&local, 0, sizeof local);
        opts = &local;
    }
    *out = NULL;
    fs = calloc(1, sizeof(*fs));
    if (!fs)
        return -ENOMEM;

    rc = fss_dev_open(path, opts->o_direct, opts->read_only, 0, &fs->dev);
    if (rc)
        goto fail;
    if (fs->dev->size_bytes < 4096) {
        rc = -EINVAL;
        goto fail;
    }
    probe = alloc_aligned(fs->dev->align, 4096);
    if (!probe) {
        rc = -ENOMEM;
        goto fail;
    }
    rc = fss_dev_read_bytes(fs->dev, 0, probe, 4096);
    if (rc == -EINVAL && fs->dev->o_direct) {
        rc = fss_dev_disable_direct(fs->dev);
        if (rc)
            goto fail;
        rc = fss_dev_read_bytes(fs->dev, 0, probe, 4096);
    }
    if (rc)
        goto fail;
    rc = super_decode(probe, &fs->sb);
    if (rc)
        goto fail;
    rc = super_layout_ok(&fs->sb, fs->dev->size_bytes);
    if (rc)
        goto fail;
    if (fs->dev->o_direct && (fs->sb.block_size % 4096u) != 0) {
        rc = fss_dev_disable_direct(fs->dev);
        if (rc)
            goto fail;
    }
    rc = fss_dev_set_block_size(fs->dev, fs->sb.block_size);
    if (rc)
        goto fail;

    rc = fss_cache_create(fs->dev, opts->cache_bytes, opts->writeback, &fs->cache);
    if (rc)
        goto fail;
    fs->zero = alloc_aligned(fs->dev->align, fs->sb.block_size);
    if (!fs->zero) {
        rc = -ENOMEM;
        goto fail;
    }
    memset(fs->zero, 0, fs->sb.block_size);

    fs->inodes = calloc(fs->sb.inode_count, sizeof(*fs->inodes));
    fs->freelist = calloc(fs->sb.inode_count, sizeof(*fs->freelist));
    if (!fs->inodes || !fs->freelist) {
        rc = -ENOMEM;
        goto fail;
    }
    rc = pthread_mutex_init(&fs->alloc_mu, NULL);
    if (rc) {
        rc = -rc;
        goto fail;
    }
    fs->alloc_ready = 1;
    rc = pthread_rwlock_init(&fs->sync_lock, NULL);
    if (rc) {
        rc = -rc;
        goto fail;
    }
    fs->sync_ready = 1;

    rc = scan_space(fs);
    if (rc)
        goto fail;
    if (fs->inodes[FSS_ROOT_INO].disk.mode != FSS_MODE_DIR ||
        fs->inodes[FSS_ROOT_INO].disk.generation == 0 ||
        fs->inodes[FSS_ROOT_INO].disk.direct[0] == 0) {
        rc = -EIO;
        goto fail;
    }

    for (fs->locks_ready = 0; fs->locks_ready < fs->sb.inode_count; fs->locks_ready++) {
        rc = pthread_rwlock_init(&fs->inodes[fs->locks_ready].lock, NULL);
        if (rc) {
            rc = -rc;
            goto fail;
        }
    }

    fs->read_only = opts->read_only ? 1 : 0;
    fs->magic = FSS_HANDLE_MAGIC;
    free(probe);
    *out = fs;
    return 0;

fail:
    if (fs) {
        uint32_t i;
        for (i = 0; i < fs->locks_ready; i++)
            pthread_rwlock_destroy(&fs->inodes[i].lock);
        if (fs->sync_ready)
            pthread_rwlock_destroy(&fs->sync_lock);
        if (fs->alloc_ready)
            pthread_mutex_destroy(&fs->alloc_mu);
        free(fs->freelist);
        free(fs->inodes);
        free(fs->zero);
        fss_cache_destroy(fs->cache);
        fss_dev_close(fs->dev);
        free(fs);
    }
    free(probe);
    return rc;
}

int fss_sync(fss_t *fs)
{
    int rc;
    if (!fs || fs->magic != FSS_HANDLE_MAGIC)
        return -EINVAL;
    pthread_rwlock_wrlock(&fs->sync_lock);
    rc = sync_unlocked(fs);
    pthread_rwlock_unlock(&fs->sync_lock);
    return rc;
}

int fss_close(fss_t *fs)
{
    uint32_t i;
    int rc;

    if (!fs || fs->magic != FSS_HANDLE_MAGIC)
        return -EINVAL;
    fs->magic = 0;
    rc = sync_unlocked(fs);
    for (i = 0; i < fs->locks_ready; i++)
        pthread_rwlock_destroy(&fs->inodes[i].lock);
    if (fs->sync_ready)
        pthread_rwlock_destroy(&fs->sync_lock);
    if (fs->alloc_ready)
        pthread_mutex_destroy(&fs->alloc_mu);
    free(fs->freelist);
    free(fs->inodes);
    free(fs->zero);
    fss_cache_destroy(fs->cache);
    fss_dev_close(fs->dev);
    free(fs);
    return rc;
}

int fss_mkdir(fss_t *fs, const char *path)
{
    int rc = begin_op(fs, 1);
    if (rc)
        return rc;
    rc = create_node(fs, path, FSS_MODE_DIR);
    end_op(fs);
    return rc;
}

int fss_rmdir(fss_t *fs, const char *path)
{
    int rc = begin_op(fs, 1);
    if (rc)
        return rc;
    rc = remove_node(fs, path, 1);
    end_op(fs);
    return rc;
}

int fss_create(fss_t *fs, const char *path)
{
    int rc = begin_op(fs, 1);
    if (rc)
        return rc;
    rc = create_node(fs, path, FSS_MODE_FILE);
    end_op(fs);
    return rc;
}

int fss_unlink(fss_t *fs, const char *path)
{
    int rc = begin_op(fs, 1);
    if (rc)
        return rc;
    rc = remove_node(fs, path, 0);
    end_op(fs);
    return rc;
}

int fss_truncate(fss_t *fs, const char *path, uint64_t size)
{
    struct walk_result w;
    int rc = begin_op(fs, 1);
    if (rc)
        return rc;
    rc = walk(fs, path, &w);
    if (rc == 0) {
        if (w.ino == 0)
            rc = -ENOENT;
        else
            rc = lock_ino(fs, w.ino, w.gen, 1, FSS_MODE_FILE);
    }
    if (rc == 0) {
        rc = truncate_inode(fs, w.ino, size);
        unlock_ino(fs, w.ino);
    }
    end_op(fs);
    return rc;
}

int fss_write(fss_t *fs, const char *path, uint64_t offset, const void *buf,
              size_t len, size_t *written)
{
    struct walk_result w;
    int rc;

    if (written)
        *written = 0;
    if (!buf && len > 0)
        return -EINVAL;
    rc = begin_op(fs, 1);
    if (rc)
        return rc;
    rc = walk(fs, path, &w);
    if (rc == 0) {
        if (w.ino == 0)
            rc = -ENOENT;
        else
            rc = lock_ino(fs, w.ino, w.gen, 1, FSS_MODE_FILE);
    }
    if (rc == 0) {
        rc = inode_io_write(fs, w.ino, offset, buf, len, written);
        unlock_ino(fs, w.ino);
    }
    end_op(fs);
    return rc;
}

int fss_read(fss_t *fs, const char *path, uint64_t offset, void *buf,
             size_t len, size_t *nread)
{
    struct walk_result w;
    int rc;

    if (nread)
        *nread = 0;
    if (!buf && len > 0)
        return -EINVAL;
    rc = begin_op(fs, 0);
    if (rc)
        return rc;
    rc = walk(fs, path, &w);
    if (rc == 0) {
        if (w.ino == 0)
            rc = -ENOENT;
        else
            rc = lock_ino(fs, w.ino, w.gen, 0, FSS_MODE_FILE);
    }
    if (rc == 0) {
        rc = inode_io_read(fs, w.ino, offset, buf, len, nread);
        unlock_ino(fs, w.ino);
    }
    end_op(fs);
    return rc;
}

int fss_stat(fss_t *fs, const char *path, fss_stat_t *st)
{
    struct walk_result w;
    int rc;

    if (!st)
        return -EINVAL;
    rc = begin_op(fs, 0);
    if (rc)
        return rc;
    rc = walk(fs, path, &w);
    if (rc == 0 && w.ino == 0)
        rc = -ENOENT;
    if (rc == 0)
        rc = lock_ino(fs, w.ino, w.gen, 0, 0);
    if (rc == 0) {
        struct fss_inode_disk *d = &fs->inodes[w.ino].disk;
        uint64_t blocks = 0;
        rc = count_blocks(fs, d, &blocks);
        if (rc == 0) {
            memset(st, 0, sizeof(*st));
            st->ino = w.ino;
            st->mode = d->mode;
            st->nlink = d->nlink;
            st->size = d->size;
            st->blocks = blocks;
            st->mtime = d->mtime;
            st->ctime = d->ctime;
        }
        unlock_ino(fs, w.ino);
    }
    end_op(fs);
    return rc;
}

int fss_list(fss_t *fs, const char *path, fss_dirent **out, size_t *count)
{
    struct walk_result w;
    struct fss_inode_disk *d;
    fss_dirent *ents = NULL;
    size_t n = 0;
    size_t cap = 0;
    uint64_t o;
    int rc;

    if (!out || !count)
        return -EINVAL;
    *out = NULL;
    *count = 0;
    rc = begin_op(fs, 0);
    if (rc)
        return rc;
    rc = walk(fs, path, &w);
    if (rc == 0 && w.ino == 0)
        rc = -ENOENT;
    if (rc == 0)
        rc = lock_ino(fs, w.ino, w.gen, 0, FSS_MODE_DIR);
    if (rc) {
        end_op(fs);
        return rc;
    }
    d = &fs->inodes[w.ino].disk;
    for (o = 0; o + FSS_DIRENT_BYTES <= d->size; o += FSS_DIRENT_BYTES) {
        uint8_t raw[FSS_DIRENT_BYTES];
        char ent_name[FSS_NAME_MAX + 1];
        uint32_t e_ino = 0, e_gen = 0;
        uint16_t e_mode = 0;
        size_t got = 0;
        rc = inode_io_read(fs, w.ino, o, raw, sizeof raw, &got);
        if (rc)
            break;
        rc = dirent_decode(raw, &e_ino, &e_gen, &e_mode, ent_name, sizeof ent_name);
        if (rc)
            break;
        if (e_ino == 0)
            continue;
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            fss_dirent *grown = realloc(ents, ncap * sizeof(*ents));
            if (!grown) {
                rc = -ENOMEM;
                break;
            }
            ents = grown;
            cap = ncap;
        }
        memset(&ents[n], 0, sizeof ents[n]);
        ents[n].ino = e_ino;
        ents[n].mode = e_mode;
        /* generation is parked in the size field temporarily, replaced below. */
        ents[n].size = e_gen;
        memcpy(ents[n].name, ent_name, sizeof ents[n].name);
        n++;
    }
    unlock_ino(fs, w.ino);
    if (rc == 0) {
        size_t i;
        for (i = 0; i < n; i++) {
            uint32_t e_ino = ents[i].ino;
            uint32_t e_gen = (uint32_t)ents[i].size;
            ents[i].size = 0;
            if (e_ino >= fs->sb.inode_count)
                continue;
            pthread_rwlock_rdlock(&fs->inodes[e_ino].lock);
            if (fs->inodes[e_ino].disk.generation == e_gen &&
                fs->inodes[e_ino].disk.mode != 0)
                ents[i].size = fs->inodes[e_ino].disk.size;
            pthread_rwlock_unlock(&fs->inodes[e_ino].lock);
        }
    }
    end_op(fs);
    if (rc) {
        free(ents);
        return rc;
    }
    *out = ents;
    *count = n;
    return 0;
}

void fss_list_free(fss_dirent *entries)
{
    free(entries);
}

int fss_info(fss_t *fs, fss_fsinfo *info)
{
    int rc = begin_op(fs, 0);
    if (rc)
        return rc;
    if (!info) {
        end_op(fs);
        return -EINVAL;
    }
    memset(info, 0, sizeof(*info));
    pthread_mutex_lock(&fs->alloc_mu);
    info->block_size = fs->sb.block_size;
    info->version = fs->sb.version;
    info->total_blocks = fs->sb.total_blocks;
    info->free_blocks = fs->sb.free_blocks;
    info->data_blocks = fs->sb.data_blocks;
    info->inode_count = fs->sb.inode_count;
    info->free_inodes = fs->sb.free_inodes;
    info->root_ino = fs->sb.root_ino;
    memcpy(info->label, fs->sb.label, sizeof info->label);
    pthread_mutex_unlock(&fs->alloc_mu);
    info->o_direct = fs->dev->o_direct;
    info->read_only = fs->read_only;
    fss_cache_get_stats(fs->cache, &info->cache);
    end_op(fs);
    return 0;
}

const char *fss_strerror(int err)
{
    static _Thread_local char buf[64];
    if (err < 0)
        err = -err;
    switch (err) {
    case 0:
        return "Success";
    case EINVAL:
        return "Invalid argument";
    case ENOENT:
        return "No such file or directory";
    case EEXIST:
        return "File exists";
    case ENOSPC:
        return "No space left on device";
    case ENOTDIR:
        return "Not a directory";
    case EISDIR:
        return "Is a directory";
    case ENOTEMPTY:
        return "Directory not empty";
    case ENAMETOOLONG:
        return "File name too long";
    case EIO:
        return "Input/output error";
    case ENOMEM:
        return "Out of memory";
    case EROFS:
        return "Read-only file system";
    case EBUSY:
        return "Device or resource busy";
    case EFBIG:
        return "File too large";
    case ENOTBLK:
        return "Block device required";
    default:
        snprintf(buf, sizeof buf, "Error %d", err);
        return buf;
    }
}
