/* SPDX-License-Identifier: MIT */
#include "fss.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(FILE *fp)
{
    fprintf(fp,
            "usage: fss [options] <command> [args]\n"
            "\n"
            "options:\n"
            "  --cache-mb N     userspace block cache size (default 16)\n"
            "  --no-cache       disable the userspace cache\n"
            "  --writeback      write-back cache (default is write-through)\n"
            "  --direct         request O_DIRECT for device I/O\n"
            "\n"
            "commands:\n"
            "  format -s SIZE [-b BYTES] [-l LABEL] [-f] IMAGE\n"
            "  info IMAGE\n"
            "  mkdir IMAGE PATH\n"
            "  rmdir IMAGE PATH\n"
            "  ls IMAGE [PATH]\n"
            "  create IMAGE PATH\n"
            "  put IMAGE LOCAL PATH\n"
            "  get IMAGE PATH LOCAL\n"
            "  cat IMAGE PATH\n"
            "  stat IMAGE PATH\n"
            "  rm IMAGE PATH\n"
            "\n"
            "SIZE accepts a bare byte count or a K/M/G suffix (1024-based).\n"
            "PATH is an absolute path inside the image, such as /docs/a.txt.\n"
            "format refuses to overwrite an existing file or device without -f.\n");
}

static int parse_size(const char *s, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;
    uint64_t mul = 1;

    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno || end == s)
        return -1;
    if (*end) {
        if (end[1] != 0)
            return -1;
        switch (*end) {
        case 'K':
        case 'k':
            mul = 1024ull;
            break;
        case 'M':
        case 'm':
            mul = 1024ull * 1024ull;
            break;
        case 'G':
        case 'g':
            mul = 1024ull * 1024ull * 1024ull;
            break;
        default:
            return -1;
        }
    }
    if (v > UINT64_MAX / mul)
        return -1;
    *out = (uint64_t)v * mul;
    return 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint64_t v;
    if (parse_size(s, &v) || v > UINT32_MAX || v == 0)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

struct opt {
    size_t cache_bytes;
    int writeback;
    int direct;
    int no_cache;
};

static int open_image(const char *path, const struct opt *o, int ro, fss_t **fs)
{
    struct fss_open_opts open_opts;
    fss_fsinfo info;
    int rc;

    memset(&open_opts, 0, sizeof open_opts);
    open_opts.cache_bytes = o->no_cache ? 0 : o->cache_bytes;
    open_opts.writeback = o->writeback;
    open_opts.o_direct = o->direct;
    open_opts.read_only = ro;
    rc = fss_open(path, &open_opts, fs);
    if (rc) {
        fprintf(stderr, "fss: open %s: %s\n", path, fss_strerror(rc));
        return rc;
    }
    if (o->direct) {
        rc = fss_info(*fs, &info);
        if (rc == 0 && !info.o_direct)
            fprintf(stderr, "fss: O_DIRECT unavailable, using buffered I/O\n");
    }
    return 0;
}

static int cmd_format(int argc, char **argv)
{
    struct fss_format_opts fmt;
    const char *image = NULL;
    int force = 0;
    int i;

    memset(&fmt, 0, sizeof fmt);
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            if (parse_size(argv[++i], &fmt.size_bytes)) {
                fprintf(stderr, "fss: bad size\n");
                return 1;
            }
        } else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &fmt.block_size)) {
                fprintf(stderr, "fss: bad block size\n");
                return 1;
            }
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            fmt.label = argv[++i];
        } else if (strcmp(argv[i], "-f") == 0) {
            force = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "fss: unknown format option %s\n", argv[i]);
            return 1;
        } else if (!image) {
            image = argv[i];
        } else {
            fprintf(stderr, "fss: extra argument %s\n", argv[i]);
            return 1;
        }
    }
    if (!image || fmt.size_bytes == 0) {
        fprintf(stderr, "fss: format needs -s SIZE and an image path\n");
        return 1;
    }
    if (!force) {
        FILE *fp = fopen(image, "rb");
        if (fp) {
            fclose(fp);
            fprintf(stderr, "fss: %s exists; pass -f to format it\n", image);
            return 1;
        }
    }
    {
        int rc = fss_format(image, &fmt);
        if (rc) {
            fprintf(stderr, "fss: format: %s\n", fss_strerror(rc));
            return 1;
        }
    }
    return 0;
}

static int cmd_info(const char *image, const struct opt *o)
{
    fss_t *fs = NULL;
    fss_fsinfo info;
    int rc = open_image(image, o, 1, &fs);
    if (rc)
        return 1;
    rc = fss_info(fs, &info);
    if (rc) {
        fprintf(stderr, "fss: info: %s\n", fss_strerror(rc));
        fss_close(fs);
        return 1;
    }
    printf("label          %s\n", info.label);
    printf("version        %u\n", info.version);
    printf("block_size     %u\n", info.block_size);
    printf("total_blocks   %llu\n", (unsigned long long)info.total_blocks);
    printf("data_blocks    %llu\n", (unsigned long long)info.data_blocks);
    printf("free_blocks    %llu\n", (unsigned long long)info.free_blocks);
    printf("inodes         %u\n", info.inode_count);
    printf("free_inodes    %u\n", info.free_inodes);
    printf("o_direct       %s\n", info.o_direct ? "yes" : "no");
    printf("cache          %s\n", info.cache.enabled ? "on" : "off");
    printf("cache_mode     %s\n", info.cache.writeback ? "write-back" : "write-through");
    printf("cache_blocks   %llu / %llu\n", (unsigned long long)info.cache.resident,
           (unsigned long long)info.cache.capacity);
    printf("cache_hits     %llu\n", (unsigned long long)info.cache.hits);
    printf("cache_misses   %llu\n", (unsigned long long)info.cache.misses);
    printf("disk_reads     %llu blocks\n", (unsigned long long)info.cache.disk_reads);
    printf("disk_writes    %llu blocks\n", (unsigned long long)info.cache.disk_writes);
    fss_close(fs);
    return 0;
}

static int with_fs(const char *image, const struct opt *o, int ro,
                   int (*fn)(fss_t *, void *), void *arg)
{
    fss_t *fs = NULL;
    int rc = open_image(image, o, ro, &fs);
    if (rc)
        return 1;
    rc = fn(fs, arg);
    {
        int cr = fss_close(fs);
        if (rc == 0 && cr) {
            fprintf(stderr, "fss: close: %s\n", fss_strerror(cr));
            return 1;
        }
    }
    return rc ? 1 : 0;
}

struct path_arg {
    const char *a;
    const char *b;
};

static int do_mkdir(fss_t *fs, void *arg)
{
    int rc = fss_mkdir(fs, arg);
    if (rc)
        fprintf(stderr, "fss: mkdir: %s\n", fss_strerror(rc));
    return rc;
}

static int do_rmdir(fss_t *fs, void *arg)
{
    int rc = fss_rmdir(fs, arg);
    if (rc)
        fprintf(stderr, "fss: rmdir: %s\n", fss_strerror(rc));
    return rc;
}

static int do_create(fss_t *fs, void *arg)
{
    int rc = fss_create(fs, arg);
    if (rc)
        fprintf(stderr, "fss: create: %s\n", fss_strerror(rc));
    return rc;
}

static int do_unlink(fss_t *fs, void *arg)
{
    int rc = fss_unlink(fs, arg);
    if (rc)
        fprintf(stderr, "fss: rm: %s\n", fss_strerror(rc));
    return rc;
}

static int do_ls(fss_t *fs, void *arg)
{
    const char *path = arg ? arg : "/";
    fss_dirent *ents = NULL;
    size_t n = 0;
    size_t i;
    int rc = fss_list(fs, path, &ents, &n);
    if (rc) {
        fprintf(stderr, "fss: ls: %s\n", fss_strerror(rc));
        return rc;
    }
    for (i = 0; i < n; i++) {
        if (strcmp(ents[i].name, ".") == 0 || strcmp(ents[i].name, "..") == 0)
            continue;
        printf("%s %10llu  %s\n", ents[i].mode == FSS_MODE_DIR ? "d" : "f",
               (unsigned long long)ents[i].size, ents[i].name);
    }
    fss_list_free(ents);
    return 0;
}

static int do_stat(fss_t *fs, void *arg)
{
    fss_stat_t st;
    int rc = fss_stat(fs, arg, &st);
    if (rc) {
        fprintf(stderr, "fss: stat: %s\n", fss_strerror(rc));
        return rc;
    }
    printf("ino     %u\n", st.ino);
    printf("mode    %s\n", st.mode == FSS_MODE_DIR ? "dir" : "file");
    printf("nlink   %u\n", st.nlink);
    printf("size    %llu\n", (unsigned long long)st.size);
    printf("blocks  %llu\n", (unsigned long long)st.blocks);
    printf("mtime   %lld\n", (long long)st.mtime);
    return 0;
}

static int copy_in(fss_t *fs, const char *local, const char *fspath)
{
    FILE *fp;
    fss_stat_t st;
    uint8_t *buf;
    uint64_t off = 0;
    int rc;

    fp = fopen(local, "rb");
    if (!fp) {
        fprintf(stderr, "fss: open %s: %s\n", local, strerror(errno));
        return -errno;
    }
    rc = fss_stat(fs, fspath, &st);
    if (rc == -ENOENT)
        rc = fss_create(fs, fspath);
    else if (rc == 0 && st.mode == FSS_MODE_DIR)
        rc = -EISDIR;
    else if (rc == 0)
        rc = fss_truncate(fs, fspath, 0);
    if (rc) {
        fprintf(stderr, "fss: put: %s\n", fss_strerror(rc));
        fclose(fp);
        return rc;
    }
    buf = malloc(1024u * 1024u);
    if (!buf) {
        fclose(fp);
        return -ENOMEM;
    }
    for (;;) {
        size_t got = fread(buf, 1, 1024u * 1024u, fp);
        size_t n = 0;
        if (got) {
            rc = fss_write(fs, fspath, off, buf, got, &n);
            if (rc || n != got) {
                if (!rc)
                    rc = -EIO;
                fprintf(stderr, "fss: put: %s\n", fss_strerror(rc));
                break;
            }
            off += n;
        }
        if (got < 1024u * 1024u) {
            if (ferror(fp)) {
                fprintf(stderr, "fss: read %s: %s\n", local, strerror(errno));
                rc = -EIO;
            }
            break;
        }
    }
    free(buf);
    fclose(fp);
    return rc;
}

static int copy_out(fss_t *fs, const char *fspath, const char *local)
{
    FILE *fp;
    uint8_t *buf;
    uint64_t off = 0;
    int rc = 0;

    fp = fopen(local, "wb");
    if (!fp) {
        fprintf(stderr, "fss: open %s: %s\n", local, strerror(errno));
        return -errno;
    }
    buf = malloc(1024u * 1024u);
    if (!buf) {
        fclose(fp);
        return -ENOMEM;
    }
    for (;;) {
        size_t n = 0;
        rc = fss_read(fs, fspath, off, buf, 1024u * 1024u, &n);
        if (rc) {
            fprintf(stderr, "fss: get: %s\n", fss_strerror(rc));
            break;
        }
        if (n == 0)
            break;
        if (fwrite(buf, 1, n, fp) != n) {
            fprintf(stderr, "fss: write %s failed\n", local);
            rc = -EIO;
            break;
        }
        off += n;
    }
    free(buf);
    if (fclose(fp) != 0 && rc == 0)
        rc = -EIO;
    return rc;
}

static int do_put(fss_t *fs, void *arg)
{
    struct path_arg *p = arg;
    return copy_in(fs, p->a, p->b);
}

static int do_get(fss_t *fs, void *arg)
{
    struct path_arg *p = arg;
    return copy_out(fs, p->a, p->b);
}

static int do_cat(fss_t *fs, void *arg)
{
    uint8_t buf[8192];
    uint64_t off = 0;
    for (;;) {
        size_t n = 0;
        int rc = fss_read(fs, arg, off, buf, sizeof buf, &n);
        if (rc) {
            fprintf(stderr, "fss: cat: %s\n", fss_strerror(rc));
            return rc;
        }
        if (n == 0)
            return 0;
        if (fwrite(buf, 1, n, stdout) != n)
            return -EIO;
        off += n;
    }
}

int main(int argc, char **argv)
{
    struct opt opt = {.cache_bytes = 16u * 1024u * 1024u};
    int i = 1;

    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--cache-mb") == 0 && i + 1 < argc) {
            char *end = NULL;
            unsigned long mb;
            errno = 0;
            mb = strtoul(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end) {
                fprintf(stderr, "fss: bad --cache-mb\n");
                return 1;
            }
            opt.cache_bytes = (size_t)mb * 1024u * 1024u;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            opt.no_cache = 1;
        } else if (strcmp(argv[i], "--writeback") == 0) {
            opt.writeback = 1;
        } else if (strcmp(argv[i], "--direct") == 0) {
            opt.direct = 1;
        } else if (strncmp(argv[i], "-", 1) == 0) {
            fprintf(stderr, "fss: unknown option %s\n", argv[i]);
            return 1;
        } else {
            break;
        }
    }
    if (i >= argc) {
        usage(stderr);
        return 1;
    }
    if (strcmp(argv[i], "format") == 0)
        return cmd_format(argc - i - 1, argv + i + 1);
    if (strcmp(argv[i], "info") == 0 && i + 1 < argc)
        return cmd_info(argv[i + 1], &opt);
    if (strcmp(argv[i], "mkdir") == 0 && i + 2 < argc)
        return with_fs(argv[i + 1], &opt, 0, do_mkdir, argv[i + 2]);
    if (strcmp(argv[i], "rmdir") == 0 && i + 2 < argc)
        return with_fs(argv[i + 1], &opt, 0, do_rmdir, argv[i + 2]);
    if (strcmp(argv[i], "create") == 0 && i + 2 < argc)
        return with_fs(argv[i + 1], &opt, 0, do_create, argv[i + 2]);
    if (strcmp(argv[i], "rm") == 0 && i + 2 < argc)
        return with_fs(argv[i + 1], &opt, 0, do_unlink, argv[i + 2]);
    if (strcmp(argv[i], "ls") == 0 && i + 1 < argc)
        return with_fs(argv[i + 1], &opt, 1, do_ls, i + 2 < argc ? argv[i + 2] : "/");
    if (strcmp(argv[i], "stat") == 0 && i + 2 < argc)
        return with_fs(argv[i + 1], &opt, 1, do_stat, argv[i + 2]);
    if (strcmp(argv[i], "cat") == 0 && i + 2 < argc)
        return with_fs(argv[i + 1], &opt, 1, do_cat, argv[i + 2]);
    if (strcmp(argv[i], "put") == 0 && i + 3 < argc) {
        struct path_arg p = {.a = argv[i + 2], .b = argv[i + 3]};
        return with_fs(argv[i + 1], &opt, 0, do_put, &p);
    }
    if (strcmp(argv[i], "get") == 0 && i + 3 < argc) {
        struct path_arg p = {.a = argv[i + 2], .b = argv[i + 3]};
        return with_fs(argv[i + 1], &opt, 1, do_get, &p);
    }
    usage(stderr);
    return 1;
}
