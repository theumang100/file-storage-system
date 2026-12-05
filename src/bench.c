/* SPDX-License-Identifier: MIT */
/* Multi-threaded read/write benchmark. Prints one RESULT line per measurement. */
#include "fss.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct cfg {
    const char *image;
    uint64_t image_bytes;
    int threads;
    int files;
    uint64_t file_bytes;
    size_t io;
    size_t cache_bytes;
    int writeback;
    int direct;
    int read_passes;
    int verify;
};

struct lat {
    uint64_t *samples;
    size_t n;
    size_t cap;
    uint64_t sum_ns;
    uint64_t bytes;
    int rc;
};

struct job {
    fss_t *fs;
    int id;
    int files;
    int threads;
    uint64_t file_bytes;
    size_t io;
    int do_write;
    int verify;
    struct lat lat;
};

static uint64_t nsec_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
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
        if (end[1])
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
    *out = (uint64_t)v * mul;
    return 0;
}

static int parse_int(const char *s, long *out)
{
    char *end = NULL;
    long v;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || end == s || *end)
        return -1;
    *out = v;
    return 0;
}

static void fill_pattern(uint8_t *buf, size_t n, uint64_t off, int file)
{
    size_t i;
    for (i = 0; i < n; i++)
        buf[i] = (uint8_t)((off + i) * 131u + (unsigned)file * 17u + 1u);
}

static int check_pattern(const uint8_t *buf, size_t n, uint64_t off, int file)
{
    size_t i;
    for (i = 0; i < n; i++) {
        uint8_t expect = (uint8_t)((off + i) * 131u + (unsigned)file * 17u + 1u);
        if (buf[i] != expect)
            return -1;
    }
    return 0;
}

static void file_path(char *dst, size_t n, int file)
{
    snprintf(dst, n, "/f%d", file);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t percentile(uint64_t *v, size_t n, int pct)
{
    size_t idx;
    if (n == 0)
        return 0;
    idx = (size_t)(((n - 1) * (size_t)pct) / 100u);
    return v[idx];
}

static void *worker(void *arg)
{
    struct job *job = arg;
    uint8_t *buf = NULL;
    int file;

    if (posix_memalign((void **)&buf, 4096, job->io) != 0 || !buf) {
        job->lat.rc = -ENOMEM;
        return NULL;
    }
    for (file = job->id; file < job->files; file += job->threads) {
        char path[32];
        uint64_t off = 0;
        file_path(path, sizeof path, file);
        while (off < job->file_bytes && job->lat.rc == 0) {
            size_t chunk = job->io;
            size_t n = 0;
            uint64_t t0, t1;
            int rc;
            if ((uint64_t)chunk > job->file_bytes - off)
                chunk = (size_t)(job->file_bytes - off);
            t0 = nsec_now();
            if (job->do_write) {
                fill_pattern(buf, chunk, off, file);
                rc = fss_write(job->fs, path, off, buf, chunk, &n);
            } else {
                rc = fss_read(job->fs, path, off, buf, chunk, &n);
                if (rc == 0 && job->verify && check_pattern(buf, n, off, file) != 0)
                    rc = -EIO;
            }
            t1 = nsec_now();
            if (rc || n != chunk) {
                job->lat.rc = rc ? rc : -EIO;
                break;
            }
            if (job->lat.n < job->lat.cap) {
                job->lat.samples[job->lat.n++] = t1 - t0;
                job->lat.sum_ns += t1 - t0;
            }
            job->lat.bytes += n;
            off += n;
        }
    }
    free(buf);
    return NULL;
}

static int run_parallel(fss_t *fs, const struct cfg *cfg, int do_write, int verify,
                        const char *op, const char *config_name)
{
    struct job *jobs;
    pthread_t *threads;
    uint64_t *all = NULL;
    size_t all_n = 0;
    size_t cap = 0;
    uint64_t bytes = 0;
    uint64_t sum_ns = 0;
    uint64_t t0, t1;
    fss_fsinfo before, after;
    int i;
    int rc = 0;
    size_t per_file_ops;

    jobs = calloc((size_t)cfg->threads, sizeof(*jobs));
    threads = calloc((size_t)cfg->threads, sizeof(*threads));
    if (!jobs || !threads) {
        free(jobs);
        free(threads);
        return -ENOMEM;
    }
    per_file_ops = (size_t)((cfg->file_bytes + cfg->io - 1) / cfg->io);
    for (i = 0; i < cfg->threads; i++) {
        int owned = 0;
        int f;
        jobs[i].fs = fs;
        jobs[i].id = i;
        jobs[i].files = cfg->files;
        jobs[i].threads = cfg->threads;
        jobs[i].file_bytes = cfg->file_bytes;
        jobs[i].io = cfg->io;
        jobs[i].do_write = do_write;
        jobs[i].verify = verify && !do_write;
        for (f = i; f < cfg->files; f += cfg->threads)
            owned++;
        jobs[i].lat.cap = (size_t)owned * per_file_ops + 1;
        jobs[i].lat.samples = calloc(jobs[i].lat.cap, sizeof(uint64_t));
        if (!jobs[i].lat.samples)
            rc = -ENOMEM;
    }
    if (rc) {
        for (i = 0; i < cfg->threads; i++)
            free(jobs[i].lat.samples);
        free(jobs);
        free(threads);
        return rc;
    }

    fss_info(fs, &before);
    t0 = nsec_now();
    {
        int started = 0;
        for (i = 0; i < cfg->threads; i++) {
            if (pthread_create(&threads[i], NULL, worker, &jobs[i]) != 0) {
                rc = -errno;
                break;
            }
            started++;
        }
        for (i = 0; i < started; i++)
            pthread_join(threads[i], NULL);
    }
    t1 = nsec_now();
    fss_info(fs, &after);

    for (i = 0; i < cfg->threads; i++) {
        if (jobs[i].lat.rc && rc == 0)
            rc = jobs[i].lat.rc;
        bytes += jobs[i].lat.bytes;
        sum_ns += jobs[i].lat.sum_ns;
        cap += jobs[i].lat.n;
    }
    if (rc == 0 && cap) {
        all = malloc(cap * sizeof(*all));
        if (!all)
            rc = -ENOMEM;
    }
    if (all) {
        for (i = 0; i < cfg->threads; i++) {
            memcpy(all + all_n, jobs[i].lat.samples, jobs[i].lat.n * sizeof(uint64_t));
            all_n += jobs[i].lat.n;
        }
        qsort(all, all_n, sizeof(*all), cmp_u64);
    }

    {
        double seconds = (double)(t1 - t0) / 1e9;
        double mb_s = seconds > 0 ? ((double)bytes / (1024.0 * 1024.0)) / seconds : 0;
        double avg_us = all_n ? ((double)sum_ns / (double)all_n) / 1000.0 : 0;
        double p50 = all ? (double)percentile(all, all_n, 50) / 1000.0 : 0;
        double p99 = all ? (double)percentile(all, all_n, 99) / 1000.0 : 0;
        uint64_t hits = after.cache.hits - before.cache.hits;
        uint64_t misses = after.cache.misses - before.cache.misses;
        printf("RESULT op=%s config=%s direct=%d mb_s=%.2f avg_us=%.2f p50_us=%.2f "
               "p99_us=%.2f bytes=%llu seconds=%.4f hits=%llu misses=%llu\n",
               op, config_name, after.o_direct, mb_s, avg_us, p50, p99,
               (unsigned long long)bytes, seconds, (unsigned long long)hits,
               (unsigned long long)misses);
        fflush(stdout);
    }

    free(all);
    for (i = 0; i < cfg->threads; i++)
        free(jobs[i].lat.samples);
    free(jobs);
    free(threads);
    return rc;
}

static int verify_files(fss_t *fs, const struct cfg *cfg)
{
    int file;
    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, 4096, cfg->io) != 0 || !buf)
        return -ENOMEM;
    for (file = 0; file < cfg->files; file++) {
        char path[32];
        uint64_t off = 0;
        file_path(path, sizeof path, file);
        while (off < cfg->file_bytes) {
            size_t chunk = cfg->io;
            size_t n = 0;
            int rc;
            if ((uint64_t)chunk > cfg->file_bytes - off)
                chunk = (size_t)(cfg->file_bytes - off);
            rc = fss_read(fs, path, off, buf, chunk, &n);
            if (rc || n != chunk || check_pattern(buf, n, off, file) != 0) {
                fprintf(stderr, "verify failed for %s at %llu\n", path,
                        (unsigned long long)off);
                free(buf);
                return rc ? rc : -EIO;
            }
            off += n;
        }
    }
    free(buf);
    return 0;
}

static int prepare_files(fss_t *fs, const struct cfg *cfg)
{
    int file;
    for (file = 0; file < cfg->files; file++) {
        char path[32];
        int rc;
        file_path(path, sizeof path, file);
        rc = fss_create(fs, path);
        if (rc)
            return rc;
    }
    return 0;
}

static int open_cfg(const struct cfg *cfg, size_t cache, int writeback, fss_t **fs,
                    int *direct_out)
{
    struct fss_open_opts opt;
    fss_fsinfo info;
    int rc;

    memset(&opt, 0, sizeof opt);
    opt.cache_bytes = cache;
    opt.writeback = writeback;
    opt.o_direct = cfg->direct;
    rc = fss_open(cfg->image, &opt, fs);
    if (rc)
        return rc;
    rc = fss_info(*fs, &info);
    if (rc) {
        fss_close(*fs);
        *fs = NULL;
        return rc;
    }
    if (direct_out)
        *direct_out = info.o_direct;
    return 0;
}

static int format_image(const struct cfg *cfg)
{
    struct fss_format_opts fmt;
    memset(&fmt, 0, sizeof fmt);
    fmt.size_bytes = cfg->image_bytes;
    fmt.label = "bench";
    return fss_format(cfg->image, &fmt);
}

static int bench_write(const struct cfg *cfg, size_t cache, int writeback,
                       const char *name)
{
    fss_t *fs = NULL;
    int direct = 0;
    int rc;

    rc = format_image(cfg);
    if (rc)
        return rc;
    rc = open_cfg(cfg, cache, writeback, &fs, &direct);
    if (rc)
        return rc;
    rc = prepare_files(fs, cfg);
    if (rc == 0)
        rc = run_parallel(fs, cfg, 1, 0, "write", name);
    if (rc == 0 && cfg->verify)
        rc = verify_files(fs, cfg);
    if (rc == 0 && writeback) {
        uint64_t t0 = nsec_now();
        uint64_t t1;
        rc = fss_sync(fs);
        t1 = nsec_now();
        if (rc == 0) {
            double seconds = (double)(t1 - t0) / 1e9;
            double mb = (double)cfg->files * (double)cfg->file_bytes / (1024.0 * 1024.0);
            printf("RESULT op=sync config=%s direct=%d mb_s=%.2f avg_us=0 p50_us=0 "
                   "p99_us=0 bytes=%llu seconds=%.4f hits=0 misses=0\n",
                   name, direct, seconds > 0 ? mb / seconds : 0,
                   (unsigned long long)((uint64_t)cfg->files * cfg->file_bytes), seconds);
        }
    }
    {
        int cr = fss_close(fs);
        if (!rc)
            rc = cr;
    }
    return rc;
}

static int bench_read(const struct cfg *cfg, size_t cache, int writeback,
                      const char *name)
{
    fss_t *fs = NULL;
    int pass;
    int rc = open_cfg(cfg, cache, writeback, &fs, NULL);
    if (rc)
        return rc;
    for (pass = 0; pass < cfg->read_passes; pass++) {
        const char *op = "read-warm";
        char extra[32];
        if (pass == 0)
            op = "read-cold";
        else if (pass > 1) {
            snprintf(extra, sizeof extra, "read-pass%d", pass + 1);
            op = extra;
        }
        rc = run_parallel(fs, cfg, 0, 0, op, name);
        if (rc)
            break;
    }
    if (rc == 0 && cfg->verify)
        rc = verify_files(fs, cfg);
    {
        int cr = fss_close(fs);
        if (!rc)
            rc = cr;
    }
    return rc;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: fss-bench [options]\n"
            "  --image PATH       image file (default /tmp/fss-bench.img)\n"
            "  --size SIZE        image size, K/M/G suffix allowed (default 64M)\n"
            "  --threads N        worker threads (default 4)\n"
            "  --files N          files written and read (default 4)\n"
            "  --file-mb N        bytes per file, in MiB (default 4)\n"
            "  --io-kb N          size of each read/write (default 64)\n"
            "  --cache-mb N       cache size for the single-config run (default 32)\n"
            "  --no-cache         disable the userspace cache\n"
            "  --writeback        write-back instead of write-through\n"
            "  --direct           request O_DIRECT\n"
            "  --read-passes N    read loops after a cold open (default 2)\n"
            "  --compare          cache off, write-through, and write-back, then reads\n"
            "  --no-verify        skip the data check\n");
}

int main(int argc, char **argv)
{
    struct cfg cfg;
    int compare = 0;
    int i;
    int rc;

    memset(&cfg, 0, sizeof cfg);
    cfg.image = "/tmp/fss-bench.img";
    cfg.image_bytes = 64ull * 1024ull * 1024ull;
    cfg.threads = 4;
    cfg.files = 4;
    cfg.file_bytes = 4ull * 1024ull * 1024ull;
    cfg.io = 64u * 1024u;
    cfg.cache_bytes = 32ull * 1024ull * 1024ull;
    cfg.read_passes = 2;
    cfg.verify = 1;

    for (i = 1; i < argc; i++) {
        long v;
        if (strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            cfg.image = argv[++i];
        } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            if (parse_size(argv[++i], &cfg.image_bytes))
                return 1;
        } else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            if (parse_int(argv[++i], &v) || v < 1)
                return 1;
            cfg.threads = (int)v;
        } else if (strcmp(argv[i], "--files") == 0 && i + 1 < argc) {
            if (parse_int(argv[++i], &v) || v < 1)
                return 1;
            cfg.files = (int)v;
        } else if (strcmp(argv[i], "--file-mb") == 0 && i + 1 < argc) {
            if (parse_int(argv[++i], &v) || v < 1)
                return 1;
            cfg.file_bytes = (uint64_t)v * 1024ull * 1024ull;
        } else if (strcmp(argv[i], "--io-kb") == 0 && i + 1 < argc) {
            if (parse_int(argv[++i], &v) || v < 1)
                return 1;
            cfg.io = (size_t)v * 1024u;
        } else if (strcmp(argv[i], "--cache-mb") == 0 && i + 1 < argc) {
            if (parse_int(argv[++i], &v) || v < 0)
                return 1;
            cfg.cache_bytes = (size_t)v * 1024u * 1024u;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            cfg.cache_bytes = 0;
        } else if (strcmp(argv[i], "--writeback") == 0) {
            cfg.writeback = 1;
        } else if (strcmp(argv[i], "--direct") == 0) {
            cfg.direct = 1;
        } else if (strcmp(argv[i], "--read-passes") == 0 && i + 1 < argc) {
            if (parse_int(argv[++i], &v) || v < 1)
                return 1;
            cfg.read_passes = (int)v;
        } else if (strcmp(argv[i], "--compare") == 0) {
            compare = 1;
        } else if (strcmp(argv[i], "--no-verify") == 0) {
            cfg.verify = 0;
        } else {
            usage();
            return 1;
        }
    }

    if ((uint64_t)cfg.files * cfg.file_bytes + (8ull << 20) > cfg.image_bytes) {
        fprintf(stderr, "image is too small for the working set\n");
        return 1;
    }

    printf("bench image=%s size=%llu threads=%d files=%d file_bytes=%llu io=%zu "
           "verify=%d\n",
           cfg.image, (unsigned long long)cfg.image_bytes, cfg.threads, cfg.files,
           (unsigned long long)cfg.file_bytes, cfg.io, cfg.verify);

    if (compare) {
        cfg.direct = 1;
        rc = bench_write(&cfg, 0, 0, "cache-off");
        if (rc == 0)
            rc = bench_write(&cfg, cfg.cache_bytes, 0, "write-through");
        if (rc == 0)
            rc = bench_write(&cfg, cfg.cache_bytes, 1, "write-back");
        if (rc == 0)
            rc = bench_read(&cfg, 0, 0, "cache-off");
        if (rc == 0)
            rc = bench_read(&cfg, cfg.cache_bytes, 0, "write-through");
    } else {
        rc = bench_write(&cfg, cfg.cache_bytes, cfg.writeback,
                         cfg.cache_bytes ? (cfg.writeback ? "write-back" : "write-through")
                                         : "cache-off");
        if (rc == 0)
            rc = bench_read(&cfg, cfg.cache_bytes, 0,
                            cfg.cache_bytes ? "write-through" : "cache-off");
    }
    if (rc) {
        fprintf(stderr, "benchmark failed: %s\n", fss_strerror(rc));
        return 1;
    }
    return 0;
}
