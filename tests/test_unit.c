/* SPDX-License-Identifier: MIT */
#include "fss.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern uint32_t fss_crc32(const void *data, size_t len);

static int g_pass;
static int g_fail;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            g_fail++;                                                          \
        } else {                                                               \
            g_pass++;                                                          \
        }                                                                      \
    } while (0)

static void check_eq_u64(const char *file, int line, unsigned long long a,
                         unsigned long long b, const char *as, const char *bs)
{
    if (a != b) {
        fprintf(stderr, "FAIL %s:%d: %s (%llu) != %s (%llu)\n", file, line, as,
                a, bs, b);
        g_fail++;
    } else {
        g_pass++;
    }
}

#define CHECK_EQ(a, b)                                                         \
    check_eq_u64(__FILE__, __LINE__, (unsigned long long)(a),                  \
                 (unsigned long long)(b), #a, #b)

static int tmp_image(char *buf, size_t n)
{
    int fd;
    snprintf(buf, n, "/tmp/fss-unit-%d-XXXXXX", (int)getpid());
    fd = mkstemp(buf);
    if (fd < 0)
        return -1;
    close(fd);
    unlink(buf);
    return 0;
}

static int open_fmt(const char *path, uint64_t size, size_t cache, int writeback,
                    fss_t **fs)
{
    struct fss_format_opts fmt = {.size_bytes = size};
    struct fss_open_opts opt = {
        .cache_bytes = cache,
        .writeback = writeback,
    };
    int rc = fss_format(path, &fmt);
    if (rc)
        return rc;
    return fss_open(path, &opt, fs);
}

static void test_crc(void)
{
    const char *s = "123456789";
    CHECK(fss_crc32(s, 9) == 0xCBF43926u);
}

static void test_basic_roundtrip(void)
{
    char path[64];
    fss_t *fs = NULL;
    fss_fsinfo info;
    fss_stat_t st;
    fss_dirent *ents = NULL;
    size_t nent = 0;
    size_t n = 0;
    char buf[128];
    const char *msg = "hello storage";
    int rc;
    int saw = 0;
    size_t i;

    CHECK(tmp_image(path, sizeof path) == 0);
    rc = open_fmt(path, 8u * 1024u * 1024u, 1024u * 1024u, 0, &fs);
    CHECK(rc == 0);
    if (rc)
        return;

    CHECK(fss_info(fs, &info) == 0);
    CHECK(info.block_size == 4096);
    CHECK(info.free_blocks > 0);
    CHECK(info.free_inodes > 0);
    CHECK(strcmp(info.label, "fss") == 0);

    CHECK(fss_mkdir(fs, "/docs") == 0);
    CHECK(fss_mkdir(fs, "/docs") == -EEXIST);
    CHECK(fss_create(fs, "/docs/a.txt") == 0);
    CHECK(fss_create(fs, "/docs/a.txt") == -EEXIST);
    CHECK(fss_write(fs, "/docs/a.txt", 0, msg, strlen(msg), &n) == 0);
    CHECK_EQ(n, strlen(msg));
    memset(buf, 0, sizeof buf);
    CHECK(fss_read(fs, "/docs/a.txt", 0, buf, sizeof buf, &n) == 0);
    CHECK_EQ(n, strlen(msg));
    CHECK(memcmp(buf, msg, n) == 0);
    CHECK(fss_read(fs, "/docs/a.txt", n, buf, sizeof buf, &n) == 0);
    CHECK_EQ(n, 0);

    CHECK(fss_stat(fs, "/docs/a.txt", &st) == 0);
    CHECK(st.mode == FSS_MODE_FILE);
    CHECK_EQ(st.size, strlen(msg));
    CHECK(fss_stat(fs, "/docs", &st) == 0);
    CHECK(st.mode == FSS_MODE_DIR);

    CHECK(fss_write(fs, "/docs", 0, "x", 1, &n) == -EISDIR);
    CHECK(fss_read(fs, "/docs", 0, buf, 1, &n) == -EISDIR);
    CHECK(fss_unlink(fs, "/docs") == -EISDIR);
    CHECK(fss_rmdir(fs, "/docs") == -ENOTEMPTY);
    CHECK(fss_unlink(fs, "/missing") == -ENOENT);
    CHECK(fss_mkdir(fs, "/docs/a.txt/nope") == -ENOTDIR);

    CHECK(fss_list(fs, "/docs", &ents, &nent) == 0);
    for (i = 0; i < nent; i++) {
        if (strcmp(ents[i].name, "a.txt") == 0) {
            saw = 1;
            CHECK_EQ(ents[i].size, strlen(msg));
        }
    }
    CHECK(saw == 1);
    fss_list_free(ents);

    CHECK(fss_close(fs) == 0);
    {
        struct fss_open_opts opt = {.cache_bytes = 0};
        CHECK(fss_open(path, &opt, &fs) == 0);
    }
    memset(buf, 0, sizeof buf);
    CHECK(fss_read(fs, "/docs/a.txt", 0, buf, sizeof buf, &n) == 0);
    CHECK(memcmp(buf, msg, strlen(msg)) == 0);
    CHECK(fss_close(fs) == 0);
    unlink(path);
}

static void test_edges_and_space(void)
{
    char path[64];
    fss_t *fs = NULL;
    fss_fsinfo before, mid, after;
    uint8_t *big = NULL;
    uint8_t *got = NULL;
    const size_t big_n = 5u * 1024u * 1024u;
    size_t n = 0;
    size_t i;
    uint8_t cross[200];
    uint8_t back[200];
    char hole[16];
    char name[140];
    int rc;

    CHECK(tmp_image(path, sizeof path) == 0);
    rc = open_fmt(path, 32u * 1024u * 1024u, 0, 0, &fs);
    CHECK(rc == 0);
    if (rc)
        return;
    memset(cross, 0x5a, sizeof cross);
    CHECK(fss_create(fs, "/cross") == 0);
    CHECK(fss_write(fs, "/cross", 4090, cross, sizeof cross, &n) == 0);
    CHECK_EQ(n, sizeof cross);
    memset(back, 0, sizeof back);
    CHECK(fss_read(fs, "/cross", 4090, back, sizeof back, &n) == 0);
    CHECK(n == sizeof back && memcmp(back, cross, sizeof back) == 0);

    CHECK(fss_create(fs, "/hole") == 0);
    CHECK(fss_write(fs, "/hole", 10000, "xyz", 4, &n) == 0);
    memset(hole, 1, sizeof hole);
    CHECK(fss_read(fs, "/hole", 0, hole, sizeof hole, &n) == 0);
    CHECK_EQ(n, sizeof hole);
    CHECK(hole[0] == 0 && hole[15] == 0);
    CHECK(fss_read(fs, "/hole", 10000, hole, 4, &n) == 0);
    CHECK(memcmp(hole, "xyz", 4) == 0);

    CHECK(fss_create(fs, "/trunc") == 0);
    CHECK(fss_write(fs, "/trunc", 0, "abcdefghij", 10, &n) == 0);
    CHECK(fss_truncate(fs, "/trunc", 4) == 0);
    CHECK(fss_read(fs, "/trunc", 0, hole, 8, &n) == 0);
    CHECK_EQ(n, 4);
    CHECK(memcmp(hole, "abcd", 4) == 0);
    CHECK(fss_truncate(fs, "/trunc", 10) == 0);
    CHECK(fss_read(fs, "/trunc", 0, hole, 10, &n) == 0);
    CHECK_EQ(n, 10);
    CHECK(memcmp(hole, "abcd", 4) == 0);
    CHECK(hole[4] == 0 && hole[9] == 0);
    CHECK(fss_truncate(fs, "/trunc", 0) == 0);

    big = malloc(big_n);
    got = malloc(big_n);
    CHECK(big && got);
    if (big && got) {
        for (i = 0; i < big_n; i++)
            big[i] = (uint8_t)(i * 17u + 3u);
        CHECK(fss_info(fs, &before) == 0);
        CHECK(fss_create(fs, "/big") == 0);
        CHECK(fss_write(fs, "/big", 0, big, big_n, &n) == 0);
        CHECK_EQ(n, big_n);
        CHECK(fss_info(fs, &mid) == 0);
        CHECK(mid.free_blocks < before.free_blocks);
        memset(got, 0, big_n);
        CHECK(fss_read(fs, "/big", 0, got, big_n, &n) == 0);
        CHECK_EQ(n, big_n);
        CHECK(memcmp(big, got, big_n) == 0);
        CHECK(fss_read(fs, "/big", big_n - 10, got, 10, &n) == 0);
        CHECK(memcmp(got, big + big_n - 10, 10) == 0);
        CHECK(fss_unlink(fs, "/big") == 0);
        CHECK(fss_info(fs, &after) == 0);
        CHECK_EQ(after.free_blocks, before.free_blocks);
        CHECK_EQ(after.free_inodes, before.free_inodes);
    }
    free(big);
    free(got);

    memset(name, 'a', sizeof name - 1);
    name[0] = '/';
    name[sizeof name - 1] = 0;
    CHECK(fss_create(fs, name) == -ENAMETOOLONG);
    CHECK(fss_create(fs, "relative") == -EINVAL);
    CHECK(fss_mkdir(fs, "/") == -EEXIST);
    CHECK(fss_unlink(fs, "/") == -EINVAL);

    CHECK(fss_mkdir(fs, "/a") == 0);
    CHECK(fss_mkdir(fs, "/a/b") == 0);
    CHECK(fss_create(fs, "/a/b/c") == 0);
    CHECK(fss_write(fs, "/a/../a/./b/c", 0, "z", 1, &n) == 0);
    CHECK(fss_rmdir(fs, "/a/b") == -ENOTEMPTY);
    CHECK(fss_unlink(fs, "/a/b/c") == 0);
    CHECK(fss_rmdir(fs, "/a/b") == 0);
    CHECK(fss_rmdir(fs, "/a") == 0);

    CHECK(fss_close(fs) == 0);
    unlink(path);
}

static void test_cache_modes(void)
{
    char path[64];
    fss_t *fs = NULL;
    struct fss_open_opts opt;
    fss_fsinfo info1, info2;
    uint8_t *data;
    uint8_t *got;
    const size_t nblocks = 32;
    const size_t bs = 4096;
    size_t n = 0;
    size_t i;
    int rc;

    data = malloc(nblocks * bs);
    got = malloc(nblocks * bs);
    CHECK(data && got);
    if (!data || !got) {
        free(data);
        free(got);
        return;
    }
    for (i = 0; i < nblocks * bs; i++)
        data[i] = (uint8_t)(i + 9);

    CHECK(tmp_image(path, sizeof path) == 0);
    memset(&opt, 0, sizeof opt);
    opt.cache_bytes = 4u * bs;
    opt.writeback = 1;
    {
        struct fss_format_opts fmt = {.size_bytes = 8u * 1024u * 1024u};
        CHECK(fss_format(path, &fmt) == 0);
    }
    rc = fss_open(path, &opt, &fs);
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(fss_create(fs, "/wb") == 0);
        CHECK(fss_write(fs, "/wb", 0, data, nblocks * bs, &n) == 0);
        CHECK_EQ(n, nblocks * bs);
        CHECK(fss_close(fs) == 0);
        memset(&opt, 0, sizeof opt);
        CHECK(fss_open(path, &opt, &fs) == 0);
        memset(got, 0, nblocks * bs);
        CHECK(fss_read(fs, "/wb", 0, got, nblocks * bs, &n) == 0);
        CHECK(memcmp(data, got, nblocks * bs) == 0);
        CHECK(fss_close(fs) == 0);
    }

    memset(&opt, 0, sizeof opt);
    opt.cache_bytes = 1u * 1024u * 1024u;
    CHECK(fss_open(path, &opt, &fs) == 0);
    CHECK(fss_info(fs, &info1) == 0);
    CHECK(fss_read(fs, "/wb", 0, got, nblocks * bs, &n) == 0);
    CHECK(fss_info(fs, &info2) == 0);
    CHECK(info2.cache.misses > info1.cache.misses);
    info1 = info2;
    CHECK(fss_read(fs, "/wb", 0, got, nblocks * bs, &n) == 0);
    CHECK(fss_info(fs, &info2) == 0);
    CHECK(info2.cache.hits > info1.cache.hits);
    CHECK(fss_close(fs) == 0);

    /* Second open of a live image is rejected. */
    CHECK(fss_open(path, &opt, &fs) == 0);
    {
        fss_t *other = NULL;
        CHECK(fss_open(path, &opt, &other) == -EBUSY);
        if (other)
            fss_close(other);
    }
    opt.read_only = 1;
    {
        fss_t *ro = NULL;
        /* Writer holds the exclusive lock, so the reader is busy too. */
        CHECK(fss_open(path, &opt, &ro) == -EBUSY);
    }
    CHECK(fss_close(fs) == 0);
    opt.read_only = 1;
    opt.cache_bytes = 0;
    CHECK(fss_open(path, &opt, &fs) == 0);
    CHECK(fss_write(fs, "/wb", 0, "x", 1, &n) == -EROFS);
    CHECK(fss_close(fs) == 0);

    {
        FILE *fp = fopen(path, "r+b");
        CHECK(fp != NULL);
        if (fp) {
            CHECK(fseek(fp, 90, SEEK_SET) == 0);
            CHECK(fputc(0xFF, fp) == 0xFF);
            fclose(fp);
        }
    }
    CHECK(fss_open(path, &opt, &fs) == -EINVAL);

    free(data);
    free(got);
    unlink(path);
}

static void test_enospc(void)
{
    char path[64];
    fss_t *fs = NULL;
    uint8_t block[4096];
    size_t n = 0;
    size_t total = 0;
    int rc;
    int saw = 0;

    CHECK(tmp_image(path, sizeof path) == 0);
    rc = open_fmt(path, 256u * 1024u, 0, 0, &fs);
    CHECK(rc == 0);
    if (rc)
        return;
    CHECK(fss_create(fs, "/fill") == 0);
    memset(block, 0x11, sizeof block);
    for (;;) {
        rc = fss_write(fs, "/fill", total, block, sizeof block, &n);
        if (rc == -ENOSPC)
            break;
        CHECK(rc == 0);
        if (rc != 0)
            break;
        total += n;
        if (total > 1024u * 1024u) {
            CHECK(0);
            break;
        }
    }
    CHECK(rc == -ENOSPC);
    CHECK(total > 0);
    saw = 1;
    CHECK(saw == 1);
    {
        uint8_t *got = malloc(total);
        CHECK(got != NULL);
        if (got) {
            CHECK(fss_read(fs, "/fill", 0, got, total, &n) == 0);
            CHECK_EQ(n, total);
            free(got);
        }
    }
    CHECK(fss_close(fs) == 0);
    unlink(path);
}

static void test_direct_if_available(void)
{
    char path[64];
    struct fss_format_opts fmt = {.size_bytes = 4u * 1024u * 1024u};
    struct fss_open_opts opt = {.o_direct = 1, .cache_bytes = 256u * 1024u};
    fss_t *fs = NULL;
    fss_fsinfo info;
    char buf[64];
    size_t n = 0;
    int rc;

    CHECK(tmp_image(path, sizeof path) == 0);
    CHECK(fss_format(path, &fmt) == 0);
    rc = fss_open(path, &opt, &fs);
    CHECK(rc == 0);
    if (rc) {
        unlink(path);
        return;
    }
    CHECK(fss_info(fs, &info) == 0);
    CHECK(fss_create(fs, "/d") == 0);
    CHECK(fss_write(fs, "/d", 0, "direct-io", 9, &n) == 0);
    memset(buf, 0, sizeof buf);
    CHECK(fss_read(fs, "/d", 0, buf, sizeof buf, &n) == 0);
    CHECK(memcmp(buf, "direct-io", 9) == 0);
    if (!info.o_direct)
        printf("note: O_DIRECT fell back to buffered I/O on this filesystem\n");
    CHECK(fss_close(fs) == 0);
    unlink(path);
}

int main(void)
{
    test_crc();
    test_basic_roundtrip();
    test_edges_and_space();
    test_cache_modes();
    test_enospc();
    test_direct_if_available();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
