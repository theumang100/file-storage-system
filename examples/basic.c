/* SPDX-License-Identifier: MIT */
/* Small example of the public API. Writes ./example.img and prints the file. */
#include "fss.h"

#include <stdio.h>
#include <string.h>

int main(void)
{
    struct fss_format_opts fmt = {
        .size_bytes = 8u * 1024u * 1024u,
        .label = "example",
    };
    struct fss_open_opts open_opts = {
        .cache_bytes = 1024u * 1024u,
    };
    const char *msg = "hello from the file storage system\n";
    fss_t *fs = NULL;
    char buf[128];
    size_t n = 0;
    int rc;

    rc = fss_format("example.img", &fmt);
    if (rc) {
        fprintf(stderr, "format: %s\n", fss_strerror(rc));
        return 1;
    }
    rc = fss_open("example.img", &open_opts, &fs);
    if (rc) {
        fprintf(stderr, "open: %s\n", fss_strerror(rc));
        return 1;
    }
    rc = fss_mkdir(fs, "/docs");
    if (rc == 0)
        rc = fss_create(fs, "/docs/hello.txt");
    if (rc == 0)
        rc = fss_write(fs, "/docs/hello.txt", 0, msg, strlen(msg), &n);
    if (rc == 0)
        rc = fss_read(fs, "/docs/hello.txt", 0, buf, sizeof buf - 1, &n);
    if (rc) {
        fprintf(stderr, "io: %s\n", fss_strerror(rc));
        fss_close(fs);
        return 1;
    }
    buf[n] = 0;
    fputs(buf, stdout);
    fss_close(fs);
    return 0;
}
