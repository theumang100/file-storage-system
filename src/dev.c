/* SPDX-License-Identifier: MIT */
#include "internal.h"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <linux/fs.h>

static int io_full(int fd, int do_write, uint8_t *buf, size_t len, uint64_t offset)
{
    size_t done = 0;

    while (done < len) {
        ssize_t n;

        if (do_write)
            n = pwrite(fd, buf + done, len - done, (off_t)(offset + done));
        else
            n = pread(fd, buf + done, len - done, (off_t)(offset + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EIO;
        done += (size_t)n;
    }
    return 0;
}

static int open_fd(const char *path, int want_direct, int read_only, int create,
                   int *fd_out, int *direct_out)
{
    int flags = (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC;
    int fd;

    if (create && !read_only)
        flags |= O_CREAT;
    if (want_direct)
        flags |= O_DIRECT;

    fd = open(path, flags, 0644);
    if (fd < 0 && want_direct && (errno == EINVAL || errno == EOPNOTSUPP)) {
        flags &= ~O_DIRECT;
        want_direct = 0;
        fd = open(path, flags, 0644);
    }
    if (fd < 0)
        return -errno;

    if (flock(fd, (read_only ? LOCK_SH : LOCK_EX) | LOCK_NB) < 0) {
        int err = (errno == EWOULDBLOCK || errno == EAGAIN) ? EBUSY : errno;
        close(fd);
        return -err;
    }

    *fd_out = fd;
    *direct_out = want_direct;
    return 0;
}

int fss_dev_open(const char *path, int want_direct, int read_only, int create,
                 struct fss_dev **out)
{
    struct fss_dev *dev;
    struct stat st;
    int fd = -1;
    int direct = 0;
    int rc;

    if (!path || !out)
        return -EINVAL;

    rc = open_fd(path, want_direct, read_only, create, &fd, &direct);
    if (rc)
        return rc;
    if (fstat(fd, &st) < 0) {
        rc = -errno;
        close(fd);
        return rc;
    }

    dev = calloc(1, sizeof(*dev));
    if (!dev) {
        close(fd);
        return -ENOMEM;
    }
    dev->fd = fd;
    dev->path = strdup(path);
    if (!dev->path) {
        close(fd);
        free(dev);
        return -ENOMEM;
    }
    dev->o_direct = direct;
    dev->read_only = read_only;
    dev->align = 4096;
    dev->block_size = FSS_BLOCK_DEFAULT;
    dev->is_blk = S_ISBLK(st.st_mode) ? 1 : 0;

    if (dev->is_blk) {
        uint64_t bytes = 0;
        if (ioctl(fd, BLKGETSIZE64, &bytes) < 0) {
            rc = -errno;
            fss_dev_close(dev);
            return rc;
        }
        dev->size_bytes = bytes;
    } else if (S_ISREG(st.st_mode)) {
        dev->size_bytes = (uint64_t)st.st_size;
    } else {
        fss_dev_close(dev);
        return -ENOTBLK;
    }

    *out = dev;
    return 0;
}

void fss_dev_close(struct fss_dev *dev)
{
    if (!dev)
        return;
    if (dev->fd >= 0)
        close(dev->fd);
    free(dev->path);
    free(dev);
}

int fss_dev_set_block_size(struct fss_dev *dev, uint32_t block_size)
{
    if (!dev || block_size < 512 || block_size > 65536 ||
        (block_size & (block_size - 1)) != 0)
        return -EINVAL;
    dev->block_size = block_size;
    dev->align = block_size > 4096 ? block_size : 4096;
    return 0;
}

int fss_dev_set_size(struct fss_dev *dev, uint64_t size)
{
    int pr;

    if (!dev || size == 0)
        return -EINVAL;
    if (dev->is_blk) {
        if (size > dev->size_bytes)
            return -ENOSPC;
        dev->size_bytes = size;
        return 0;
    }
    if (ftruncate(dev->fd, (off_t)size) < 0)
        return -errno;
    pr = posix_fallocate(dev->fd, 0, (off_t)size);
    if (pr != 0 && pr != EINVAL && pr != EOPNOTSUPP && pr != ENOSYS)
        return -pr;
    dev->size_bytes = size;
    return 0;
}

int fss_dev_disable_direct(struct fss_dev *dev)
{
    int fd = -1;
    int direct = 0;
    int rc;

    if (!dev || !dev->o_direct)
        return 0;
    rc = open_fd(dev->path, 0, dev->read_only, 0, &fd, &direct);
    if (rc)
        return rc;
    close(dev->fd);
    dev->fd = fd;
    dev->o_direct = 0;
    return 0;
}

int fss_dev_sync(struct fss_dev *dev)
{
    if (!dev)
        return -EINVAL;
    if (fsync(dev->fd) < 0)
        return -errno;
    return 0;
}

int fss_dev_read_bytes(struct fss_dev *dev, uint64_t offset, void *buf, size_t len)
{
    if (!dev || (!buf && len > 0))
        return -EINVAL;
    if (len == 0)
        return 0;
    if (offset > dev->size_bytes || len > dev->size_bytes - offset)
        return -EIO;
    return io_full(dev->fd, 0, buf, len, offset);
}

static int check_range(const struct fss_dev *dev, uint64_t block, uint32_t count)
{
    uint64_t bytes;
    uint64_t off;

    if (!dev || dev->block_size == 0 || count == 0)
        return -EINVAL;
    if (block > UINT64_MAX / dev->block_size)
        return -EFBIG;
    off = block * (uint64_t)dev->block_size;
    bytes = (uint64_t)count * (uint64_t)dev->block_size;
    if (bytes / dev->block_size != count)
        return -EFBIG;
    if (off > dev->size_bytes || bytes > dev->size_bytes - off)
        return -EIO;
    return 0;
}

int fss_dev_read_blocks(struct fss_dev *dev, uint64_t block, uint32_t count, void *buf)
{
    int rc = check_range(dev, block, count);
    if (rc)
        return rc;
    return io_full(dev->fd, 0, buf, (size_t)count * dev->block_size,
                   block * (uint64_t)dev->block_size);
}

int fss_dev_write_blocks(struct fss_dev *dev, uint64_t block, uint32_t count,
                         const void *buf)
{
    int rc;

    if (!buf)
        return -EINVAL;
    if (dev && dev->read_only)
        return -EROFS;
    rc = check_range(dev, block, count);
    if (rc)
        return rc;
    return io_full(dev->fd, 1, (uint8_t *)buf, (size_t)count * dev->block_size,
                   block * (uint64_t)dev->block_size);
}
