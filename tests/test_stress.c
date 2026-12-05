/* SPDX-License-Identifier: MIT */
#include "fss.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NTHREADS 4
#define PRIVATE_FILES 12
#define ROUNDS 40

static int g_fail;
static fss_t *g_fs;
static pthread_barrier_t g_bar;

static void fail_msg(const char *what, int rc)
{
    fprintf(stderr, "FAIL stress: %s (%s)\n", what, fss_strerror(rc));
    __sync_fetch_and_add(&g_fail, 1);
}

struct worker {
    int id;
};

static void *worker_fn(void *arg)
{
    struct worker *w = arg;
    char path[64];
    uint8_t payload[3000];
    uint8_t got[3000];
    uint8_t block[4096];
    int i;
    int round;

    pthread_barrier_wait(&g_bar);

    snprintf(path, sizeof path, "/t%d", w->id);
    if (fss_mkdir(g_fs, path) != 0)
        fail_msg("mkdir", -1);

    for (i = 0; i < PRIVATE_FILES; i++) {
        size_t n = 0;
        int rc;
        snprintf(path, sizeof path, "/t%d/f%d", w->id, i);
        memset(payload, (uint8_t)(0x40 + w->id), sizeof payload);
        payload[0] = (uint8_t)i;
        rc = fss_create(g_fs, path);
        if (rc)
            fail_msg("create", rc);
        rc = fss_write(g_fs, path, 10, payload, sizeof payload, &n);
        if (rc || n != sizeof payload)
            fail_msg("write", rc ? rc : -EIO);
        memset(got, 0, sizeof got);
        rc = fss_read(g_fs, path, 10, got, sizeof got, &n);
        if (rc || n != sizeof got || memcmp(got, payload, sizeof got) != 0)
            fail_msg("read", rc ? rc : -EIO);
        if ((i % 2) == 0) {
            rc = fss_unlink(g_fs, path);
            if (rc)
                fail_msg("unlink", rc);
        }
        snprintf(path, sizeof path, "/hot/n%d-%d", w->id, i);
        rc = fss_create(g_fs, path);
        if (rc)
            fail_msg("hot create", rc);
        rc = fss_write(g_fs, path, 0, &w->id, sizeof w->id, &n);
        if (rc)
            fail_msg("hot write", rc);
    }

    memset(block, (uint8_t)(0xA0 + w->id), sizeof block);
    for (round = 0; round < ROUNDS; round++) {
        size_t n = 0;
        int rc = fss_write(g_fs, "/shared", (uint64_t)w->id * sizeof block, block,
                           sizeof block, &n);
        if (rc || n != sizeof block)
            fail_msg("shared write", rc ? rc : -EIO);
        if ((round % 3) == 0) {
            uint8_t view[4096];
            int owner;
            int uniform;
            int b;
            for (owner = 0; owner < NTHREADS; owner++) {
                uint8_t expect_new = (uint8_t)(0xA0 + owner);
                rc = fss_read(g_fs, "/shared", (uint64_t)owner * sizeof view, view,
                              sizeof view, &n);
                if (rc || n != sizeof view) {
                    fail_msg("shared read", rc ? rc : -EIO);
                    break;
                }
                uniform = 1;
                for (b = 1; b < (int)sizeof view; b++) {
                    if (view[b] != view[0])
                        uniform = 0;
                }
                if (!uniform || (view[0] != 0x5A && view[0] != expect_new))
                    fail_msg("torn or corrupt shared block", -EIO);
            }
        }
    }
    return NULL;
}

int main(void)
{
    char path[64];
    struct fss_format_opts fmt = {.size_bytes = 32u * 1024u * 1024u};
    struct fss_open_opts opt = {.cache_bytes = 2u * 1024u * 1024u, .writeback = 1};
    pthread_t threads[NTHREADS];
    struct worker workers[NTHREADS];
    uint8_t initial[4096 * NTHREADS];
    size_t n = 0;
    int fd;
    int i;
    int rc;

    snprintf(path, sizeof path, "/tmp/fss-stress-%d-XXXXXX", (int)getpid());
    fd = mkstemp(path);
    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(fd);
    unlink(path);

    rc = fss_format(path, &fmt);
    if (rc) {
        fprintf(stderr, "format: %s\n", fss_strerror(rc));
        return 1;
    }
    rc = fss_open(path, &opt, &g_fs);
    if (rc) {
        fprintf(stderr, "open: %s\n", fss_strerror(rc));
        return 1;
    }
    if (fss_mkdir(g_fs, "/hot") != 0 || fss_create(g_fs, "/shared") != 0) {
        fprintf(stderr, "setup failed\n");
        return 1;
    }
    memset(initial, 0x5A, sizeof initial);
    rc = fss_write(g_fs, "/shared", 0, initial, sizeof initial, &n);
    if (rc || n != sizeof initial) {
        fprintf(stderr, "seed shared: %s\n", fss_strerror(rc));
        return 1;
    }

    pthread_barrier_init(&g_bar, NULL, NTHREADS);
    for (i = 0; i < NTHREADS; i++) {
        workers[i].id = i;
        if (pthread_create(&threads[i], NULL, worker_fn, &workers[i]) != 0) {
            perror("pthread_create");
            return 1;
        }
    }
    for (i = 0; i < NTHREADS; i++)
        pthread_join(threads[i], NULL);
    pthread_barrier_destroy(&g_bar);

    /* Private odd files and hot files must still read back. */
    for (i = 0; i < NTHREADS; i++) {
        int f;
        for (f = 1; f < PRIVATE_FILES; f += 2) {
            uint8_t payload[3000];
            uint8_t got[3000];
            char fp[64];
            snprintf(fp, sizeof fp, "/t%d/f%d", i, f);
            memset(payload, (uint8_t)(0x40 + i), sizeof payload);
            payload[0] = (uint8_t)f;
            rc = fss_read(g_fs, fp, 10, got, sizeof got, &n);
            if (rc || n != sizeof got || memcmp(got, payload, sizeof got) != 0)
                fail_msg("final private read", rc ? rc : -EIO);
        }
    }

    rc = fss_close(g_fs);
    if (rc)
        fail_msg("close", rc);

    /* Write-back close must have flushed. Re-read from a cold image. */
    opt.writeback = 0;
    opt.cache_bytes = 0;
    g_fs = NULL;
    rc = fss_open(path, &opt, &g_fs);
    if (rc)
        fail_msg("reopen", rc);
    else {
        for (i = 0; i < NTHREADS; i++) {
            int f;
            uint8_t view[4096];
            rc = fss_read(g_fs, "/shared", (uint64_t)i * sizeof view, view,
                          sizeof view, &n);
            if (rc || n != sizeof view || view[0] != (uint8_t)(0xA0 + i))
                fail_msg("durable shared block", rc ? rc : -EIO);
            for (f = 1; f < PRIVATE_FILES; f += 2) {
                uint8_t payload[3000];
                uint8_t got[3000];
                char fp[64];
                snprintf(fp, sizeof fp, "/t%d/f%d", i, f);
                memset(payload, (uint8_t)(0x40 + i), sizeof payload);
                payload[0] = (uint8_t)f;
                rc = fss_read(g_fs, fp, 10, got, sizeof got, &n);
                if (rc || n != sizeof got || memcmp(got, payload, sizeof got) != 0)
                    fail_msg("durable private read", rc ? rc : -EIO);
            }
        }
        fss_close(g_fs);
    }
    unlink(path);

    if (g_fail) {
        fprintf(stderr, "stress failures: %d\n", g_fail);
        return 1;
    }
    printf("stress ok (%d threads)\n", NTHREADS);
    return 0;
}
