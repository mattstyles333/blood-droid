#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BD_MAX_FDS 32u
#define BD_MAX_POLL 64u
#define BD_DOCKER_ID_MAX 128u
#define BD_DOCKER_TIMEOUT_MS 15000u
#define BD_DOCKER_API_TIMEOUT_MS 5000u
#define BD_DOCKER_REPLY_MAX 65536u
#define BD_FREEZE_TIMEOUT_MS 2000u

int32_t bd_stub_ok(void) {
    return 0;
}

int64_t bd_read_regular_file(const char *path, uint64_t max_bytes, uint8_t *out_buf, size_t out_cap) {
    if (path == NULL || path[0] == '\0' || out_buf == NULL) {
        return -EINVAL;
    }
    if (max_bytes > 33554432u) {
        max_bytes = 33554432u;
    }
    if (out_cap < (size_t)max_bytes) {
        max_bytes = (uint64_t)out_cap;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > max_bytes) {
        close(fd);
        return -EINVAL;
    }
    size_t expected = (size_t)st.st_size;
    size_t total = 0;
    while (total < expected) {
        ssize_t n = read(fd, out_buf + total, expected - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int e = errno;
            close(fd);
            return -e;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    close(fd);
    return (int64_t)total;
}

/* Exact size of a regular file no larger than `max_bytes` (itself capped at 32 MiB), or -errno. */
int64_t bd_regular_file_size(const char *path, uint64_t max_bytes) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    if (max_bytes > 33554432u) {
        max_bytes = 33554432u;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    close(fd);
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > max_bytes) {
        return -EINVAL;
    }
    return (int64_t)st.st_size;
}

int32_t bd_unlink_quiet(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    if (unlink(path) != 0 && errno != ENOENT) {
        return -errno;
    }
    return 0;
}

uint64_t bd_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

uint64_t bd_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

void bd_sleep_ms(uint64_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

static void bd_send_child_errno(int fd, int err);

static int32_t bd_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        off += (size_t)n;
    }
    return 0;
}

static int32_t bd_write_file(const char *path, const char *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    int32_t rc = bd_write_all(fd, buf, len);
    if (close(fd) != 0 && rc == 0) {
        rc = -errno;
    }
    return rc;
}

static int32_t bd_read_small_file(const char *path, char *buf, size_t cap, size_t *out_len) {
    if (cap == 0) {
        return -EINVAL;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    size_t total = 0;
    while (total < cap - 1) {
        ssize_t n = read(fd, buf + total, (cap - 1) - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int e = errno;
            close(fd);
            return -e;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    if (out_len != NULL) {
        *out_len = total;
    }
    return 0;
}

/* 0 if the socket at `path` may be replaced: nobody listens, or only this process does (it
 * rebinds after a guest crash while the old listener is still open). Another process's live
 * listener is -EADDRINUSE. The caller has checked the path length. */
static int bd_listener_probe(const char *path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1u);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    int rc;
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0) {
        struct ucred peer;
        socklen_t peer_len = sizeof(peer);
        rc = getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) == 0 && peer.pid == getpid()
                 ? 0
                 : -EADDRINUSE;
    } else if (errno == ECONNREFUSED || errno == ENOENT) {
        rc = 0;
    } else if (errno == EINPROGRESS || errno == EAGAIN) {
        rc = -EADDRINUSE;
    } else {
        rc = -errno;
    }
    (void)close(fd);
    return rc;
}

int32_t bd_unix_listen(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    struct sockaddr_un addr;
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            return -EEXIST;
        }
        int busy = bd_listener_probe(path);
        if (busy < 0) {
            return busy;
        }
        if (unlink(path) != 0 && errno != ENOENT) {
            return -errno;
        }
    } else if (errno != ENOENT) {
        return -errno;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, len + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (listen(fd, 16) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return (int32_t)fd;
}

int32_t bd_unix_connect(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    struct sockaddr_un addr;
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, len + 1);

    while (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        if (e == EINTR) {
            continue;
        }
        if (e == EISCONN) {
            break;
        }
        close(fd);
        return -e;
    }
    return (int32_t)fd;
}

int32_t bd_unix_accept_nb(int32_t listen_fd) {
    if (listen_fd < 0) {
        return -EBADF;
    }
    for (;;) {
        int fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -2;
            }
            return -errno;
        }
        return (int32_t)fd;
    }
}

int64_t bd_unix_send_fds(int32_t fd, const uint8_t *data, uint64_t len, const int32_t *fds, uint32_t nfds) {
    if (fd < 0) {
        return -EBADF;
    }
    if (nfds > BD_MAX_FDS) {
        return -EINVAL;
    }
    if (nfds > 0 && fds == NULL) {
        return -EINVAL;
    }
    if (len > 0 && data == NULL) {
        return -EINVAL;
    }
    if (len == 0 && nfds == 0) {
        return 0;
    }

    uint8_t dummy = 0;
    struct iovec iov;
    if (len == 0) {
        iov.iov_base = &dummy;
        iov.iov_len = 1;
    } else {
        iov.iov_base = (void *)data;
        iov.iov_len = (size_t)len;
    }

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    union {
        char buf[CMSG_SPACE(sizeof(int) * BD_MAX_FDS)];
        struct cmsghdr align;
    } cmsg_buf;

    if (nfds > 0) {
        size_t fds_bytes = sizeof(int) * (size_t)nfds;
        memset(&cmsg_buf, 0, sizeof(cmsg_buf));
        msg.msg_control = cmsg_buf.buf;
        msg.msg_controllen = CMSG_SPACE(fds_bytes);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(fds_bytes);
        memcpy(CMSG_DATA(cmsg), fds, fds_bytes);
    }

    for (;;) {
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        return (int64_t)(len == 0 ? 0 : n);
    }
}

int64_t bd_unix_recv_fds(int32_t fd, uint8_t *buf, uint64_t cap, int32_t *fds_out, uint32_t max_fds, uint32_t *nfds_out) {
    if (nfds_out != NULL) {
        *nfds_out = 0;
    }
    if (fd < 0) {
        return -EBADF;
    }
    if (cap > 0 && buf == NULL) {
        return -EINVAL;
    }
    if (max_fds > 0 && fds_out == NULL) {
        return -EINVAL;
    }
    if (cap == 0) {
        return 0;
    }

    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = (size_t)cap;

    union {
        char buf[CMSG_SPACE(sizeof(int) * BD_MAX_FDS)];
        struct cmsghdr align;
    } cmsg_buf;
    memset(&cmsg_buf, 0, sizeof(cmsg_buf));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);

    ssize_t n;
    for (;;) {
        n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -2;
            }
            return -errno;
        }
        break;
    }

    if (n == 0) {
        return 0;
    }

    /* A cut-off or over-long fd list would pair later requests with the wrong fds, so
     * close every fd that did arrive and fail. max_fds == 0 means "discard fds". */
    int overflow = (msg.msg_flags & MSG_CTRUNC) != 0;
    uint32_t stored = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            if (cmsg->cmsg_len < CMSG_LEN(0)) {
                continue;
            }
            size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
            size_t count = data_len / sizeof(int);
            const int *received = (const int *)CMSG_DATA(cmsg);
            for (size_t i = 0; i < count; i++) {
                if (stored < max_fds) {
                    fds_out[stored++] = (int32_t)received[i];
                } else {
                    close(received[i]);
                    overflow |= max_fds > 0;
                }
            }
        }
    }

    if (overflow) {
        for (uint32_t i = 0; i < stored; i++) {
            close(fds_out[i]);
            fds_out[i] = -1;
        }
        return -EOVERFLOW;
    }

    if (nfds_out != NULL) {
        *nfds_out = stored;
    }
    return (int64_t)n;
}

int32_t bd_memfd_create(const char *name, uint64_t size) {
    if (name == NULL || name[0] == '\0') {
        return -EINVAL;
    }
    if (size > (uint64_t)INT64_MAX) {
        return -EINVAL;
    }
    int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return (int32_t)fd;
}

int64_t bd_shm_read(int32_t fd, uint64_t offset, uint8_t *dst, uint64_t len) {
    if (fd < 0) {
        return -EBADF;
    }
    if (len == 0) {
        return 0;
    }
    if (dst == NULL) {
        return -EINVAL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -errno;
    }
    if (st.st_size < 0) {
        return -EINVAL;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    if (offset > fsize || len > fsize - offset) {
        return -EINVAL;
    }

    size_t total = 0;
    while (total < (size_t)len) {
        ssize_t n = pread(fd, dst + total, (size_t)len - total, (off_t)(offset + total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    return (int64_t)total;
}

int64_t bd_shm_write(int32_t fd, uint64_t offset, const uint8_t *src, uint64_t len) {
    if (fd < 0) {
        return -EBADF;
    }
    if (len == 0) {
        return 0;
    }
    if (src == NULL) {
        return -EINVAL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -errno;
    }
    if (st.st_size < 0) {
        return -EINVAL;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    if (offset > fsize || len > fsize - offset) {
        return -EINVAL;
    }

    size_t total = 0;
    while (total < (size_t)len) {
        ssize_t n = pwrite(fd, src + total, (size_t)len - total, (off_t)(offset + total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    return (int64_t)total;
}

/* 1 if a read sync was started, 0 if the fd does not support it, -errno otherwise. */
static int bd_dma_sync_start(int fd) {
    struct dma_buf_sync sync;
    memset(&sync, 0, sizeof(sync));
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    int err = 0;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0) {
            return 1;
        }
        err = errno;
        if (err != EINTR && err != EAGAIN) {
            break;
        }
    }
    if (err == ENOTTY || err == EOPNOTSUPP || err == EINVAL) {
        return 0;
    }
    return -(err > 0 ? err : EIO);
}

static void bd_dma_sync_end(int fd) {
    struct dma_buf_sync sync;
    memset(&sync, 0, sizeof(sync));
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0 || (errno != EINTR && errno != EAGAIN)) {
            break;
        }
    }
}

int64_t bd_dmabuf_read(int32_t fd, uint64_t offset, uint8_t *dst, uint64_t len) {
    if (fd < 0) {
        return -EBADF;
    }
    if (len == 0u) {
        return 0;
    }
    if (dst == NULL) {
        return -EINVAL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -errno;
    }
    if (st.st_size < 0) {
        return -EINVAL;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    if (len > 67108864u || fsize > 67108864u) {
        return -EINVAL;
    }
    if (offset > fsize || len > fsize - offset) {
        return -EINVAL;
    }
    if (offset > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX) {
        return -EOVERFLOW;
    }

    int synced = bd_dma_sync_start(fd);
    if (synced < 0) {
        return synced;
    }

    int64_t result = 0;
    size_t total = 0;
    int need_mmap = 0;
    while (total < (size_t)len) {
        ssize_t n = pread(fd, dst + total, (size_t)len - total, (off_t)(offset + total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (total == 0 && (errno == ESPIPE || errno == EINVAL)) {
                need_mmap = 1;
                break;
            }
            result = -errno;
            break;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }

    if (need_mmap) {
        if (fsize > (uint64_t)SIZE_MAX) {
            result = -EOVERFLOW;
        } else {
            size_t map_len = (size_t)fsize;
            void *map = mmap(NULL, map_len, PROT_READ, MAP_SHARED, fd, 0);
            if (map == MAP_FAILED) {
                result = -errno;
            } else {
                memcpy(dst, (const uint8_t *)map + (size_t)offset, (size_t)len);
                (void)munmap(map, map_len);
                result = (int64_t)len;
            }
        }
    } else if (result == 0) {
        result = (int64_t)total;
    }

    if (synced) {
        bd_dma_sync_end(fd);
    }

    return result;
}

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the RGBA word swizzles assume a little-endian host"
#endif

#define BD_MAX_DIM 8192u
#define BD_ROW_CHUNK 65536u
#define BD_DMABUF_MAX 67108864u

/* Byte order in memory: ARGB = [B,G,R,A], XRGB = [B,G,R,X], ABGR = [R,G,B,A], XBGR = [R,G,B,X]. */
enum bd_px { BD_PX_ARGB, BD_PX_XRGB, BD_PX_ABGR, BD_PX_XBGR };

/* Accepts the wl_shm codes (0, 1, fourcc) and the DRM fourccs. */
static int bd_px_kind(uint32_t format) {
    switch (format) {
    case 0u:
    case 0x34325241u:
        return BD_PX_ARGB;
    case 1u:
    case 0x34325258u:
        return BD_PX_XRGB;
    case 0x34324241u:
        return BD_PX_ABGR;
    case 0x34324258u:
        return BD_PX_XBGR;
    default:
        return -EINVAL;
    }
}

/* Converts `npx` pixels to RGBA; `dst == src` converts in place. */
static void bd_swizzle(uint8_t *dst, const uint8_t *src, size_t npx, int kind) {
    uint32_t px;
    switch (kind) {
    case BD_PX_ARGB:
        for (size_t i = 0; i < npx; i++) {
            memcpy(&px, src + i * 4u, 4);
            px = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
            memcpy(dst + i * 4u, &px, 4);
        }
        break;
    case BD_PX_XRGB:
        for (size_t i = 0; i < npx; i++) {
            memcpy(&px, src + i * 4u, 4);
            px = (px & 0x0000FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16) | 0xFF000000u;
            memcpy(dst + i * 4u, &px, 4);
        }
        break;
    case BD_PX_XBGR:
        for (size_t i = 0; i < npx; i++) {
            memcpy(&px, src + i * 4u, 4);
            px |= 0xFF000000u;
            memcpy(dst + i * 4u, &px, 4);
        }
        break;
    default:
        if (dst != src) {
            memcpy(dst, src, npx * 4u);
        }
        break;
    }
}

/* Reads exactly `len` bytes from the mapping if there is one, else with pread (never faults). */
static int bd_read_at(int fd, const uint8_t *map, uint64_t offset, uint8_t *dst, size_t len) {
    if (map != NULL) {
        memcpy(dst, map + (size_t)offset, len);
        return 0;
    }
    size_t total = 0;
    while (total < len) {
        ssize_t n = pread(fd, dst + total, len - total, (off_t)(offset + total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EIO; /* shrank after the size check */
        }
        total += (size_t)n;
    }
    return 0;
}

struct bd_frame {
    uint64_t offset;
    uint64_t stride;
    uint64_t row_bytes;
    uint64_t height;
    uint64_t total_src;
    uint64_t total_dst;
    int kind;
};

static int bd_frame_check(struct bd_frame *f, uint64_t offset, uint32_t stride, uint32_t width,
                          uint32_t height, uint32_t format, const uint8_t *dst, uint64_t dst_cap) {
    if (dst == NULL || width == 0u || height == 0u || width > BD_MAX_DIM || height > BD_MAX_DIM) {
        return -EINVAL;
    }
    /* Dimensions are bounded and stride is 32-bit, so neither product can overflow 64 bits. */
    f->offset = offset;
    f->stride = stride;
    f->row_bytes = (uint64_t)width * 4u;
    f->height = height;
    f->total_src = (uint64_t)stride * (uint64_t)height;
    f->total_dst = f->row_bytes * (uint64_t)height;
    f->kind = bd_px_kind(format);
    if (f->kind < 0 || f->stride < f->row_bytes || f->total_dst > dst_cap ||
        offset > UINT64_MAX - f->total_src) {
        return -EINVAL;
    }
    return 0;
}

static int64_t bd_frame_read(int fd, const uint8_t *map, const struct bd_frame *f, uint8_t *dst) {
    int rc;
    if (f->stride == f->row_bytes) {
        rc = bd_read_at(fd, map, f->offset, dst, (size_t)f->total_dst);
        if (rc < 0) {
            return rc;
        }
        if (f->kind != BD_PX_ABGR) {
            bd_swizzle(dst, dst, (size_t)(f->total_dst / 4u), f->kind);
        }
    } else if (f->stride <= BD_ROW_CHUNK) {
        _Alignas(64) uint8_t chunk[BD_ROW_CHUNK];
        uint64_t per_chunk = BD_ROW_CHUNK / f->stride;
        for (uint64_t y = 0; y < f->height; y += per_chunk) {
            uint64_t rows = f->height - y < per_chunk ? f->height - y : per_chunk;
            rc = bd_read_at(fd, map, f->offset + y * f->stride, chunk, (size_t)(rows * f->stride));
            if (rc < 0) {
                return rc;
            }
            for (uint64_t r = 0; r < rows; r++) {
                bd_swizzle(dst + (y + r) * f->row_bytes, chunk + r * f->stride,
                           (size_t)(f->row_bytes / 4u), f->kind);
            }
        }
    } else {
        for (uint64_t y = 0; y < f->height; y++) {
            uint8_t *row = dst + y * f->row_bytes;
            rc = bd_read_at(fd, map, f->offset + y * f->stride, row, (size_t)f->row_bytes);
            if (rc < 0) {
                return rc;
            }
            if (f->kind != BD_PX_ABGR) {
                bd_swizzle(row, row, (size_t)(f->row_bytes / 4u), f->kind);
            }
        }
    }
    return (int64_t)f->total_dst;
}

/* Copies a strided wl_shm frame into `dst` as tightly packed RGBA; returns the byte count. */
int64_t bd_shm_read_rgba(int32_t fd, uint64_t offset, uint32_t stride, uint32_t width, uint32_t height,
                         uint32_t wl_format, uint8_t *dst, uint64_t dst_cap) {
    if (fd < 0) {
        return -EBADF;
    }
    struct bd_frame f;
    int rc = bd_frame_check(&f, offset, stride, width, height, wl_format, dst, dst_cap);
    if (rc < 0) {
        return rc;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -errno;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || f.offset + f.total_src > (uint64_t)st.st_size) {
        return -EINVAL;
    }
    return bd_frame_read(fd, NULL, &f, dst);
}

/* As bd_shm_read_rgba, inside a dma-buf read sync and limited to 64 MiB buffers. */
int64_t bd_dmabuf_read_rgba(int32_t fd, uint64_t offset, uint32_t stride, uint32_t width, uint32_t height,
                            uint32_t drm_format, uint8_t *dst, uint64_t dst_cap) {
    if (fd < 0) {
        return -EBADF;
    }
    struct bd_frame f;
    int rc = bd_frame_check(&f, offset, stride, width, height, drm_format, dst, dst_cap);
    if (rc < 0) {
        return rc;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -errno;
    }
    /* A real dma-buf inode has no file type bits; memfd stand-ins are regular files. */
    int regular = S_ISREG(st.st_mode);
    if ((!regular && (st.st_mode & S_IFMT) != 0) || st.st_size < 0 ||
        (uint64_t)st.st_size > BD_DMABUF_MAX || f.offset + f.total_src > (uint64_t)st.st_size) {
        return -EINVAL;
    }
    int synced = bd_dma_sync_start(fd);
    if (synced < 0) {
        return synced;
    }
    /* dma-bufs have no read(); they cannot shrink, so mapping one cannot raise SIGBUS. */
    void *map = NULL;
    int64_t result = 0;
    uint8_t probe;
    if (!regular && pread(fd, &probe, 1, (off_t)f.offset) < 0 && (errno == ESPIPE || errno == EINVAL)) {
        map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            result = -errno;
            map = NULL;
        }
    }
    if (result == 0) {
        result = bd_frame_read(fd, map, &f, dst);
    }
    if (map != NULL) {
        (void)munmap(map, (size_t)st.st_size);
    }
    if (synced) {
        bd_dma_sync_end(fd);
    }
    return result;
}

int32_t bd_close(int32_t fd) {
    if (fd < 0) {
        return -EBADF;
    }
    return close(fd) == 0 ? 0 : -errno;
}

int32_t bd_set_nonblock(int32_t fd) {
    if (fd < 0) {
        return -EBADF;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -errno;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -errno;
    }
    return 0;
}

int32_t bd_poll_readable(int32_t fd, int32_t timeout_ms) {
    if (fd < 0) {
        return -EBADF;
    }
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    uint64_t deadline = timeout_ms > 0 ? bd_monotonic_ms() + (uint64_t)timeout_ms : 0;
    int wait_ms = timeout_ms;
    for (;;) {
        int rc = poll(&pfd, 1, wait_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                if (timeout_ms > 0) {
                    uint64_t now = bd_monotonic_ms();
                    wait_ms = now < deadline ? (int)(deadline - now) : 0;
                }
                continue;
            }
            return -errno;
        }
        if (rc == 0) {
            return 0;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return -EBADF;
        }
        return (pfd.revents & (POLLIN | POLLHUP | POLLERR)) ? 1 : 0;
    }
}

int32_t bd_poll_any(const int32_t *fds, uint32_t n, int32_t timeout_ms) {
    if (n > BD_MAX_POLL || (n > 0 && fds == NULL)) {
        return -EINVAL;
    }
    struct pollfd pfds[BD_MAX_POLL];
    nfds_t count = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (fds[i] >= 0) {
            pfds[count].fd = fds[i];
            pfds[count].events = POLLIN;
            pfds[count].revents = 0;
            count++;
        }
    }
    uint64_t deadline = timeout_ms > 0 ? bd_monotonic_ms() + (uint64_t)timeout_ms : 0;
    int wait_ms = timeout_ms;
    for (;;) {
        int rc = poll(count > 0 ? pfds : NULL, count, wait_ms);
        if (rc >= 0) {
            break;
        }
        if (errno != EINTR) {
            return -errno;
        }
        if (timeout_ms > 0) {
            uint64_t now = bd_monotonic_ms();
            wait_ms = now < deadline ? (int)(deadline - now) : 0;
        }
    }
    int32_t ready = 0;
    for (nfds_t i = 0; i < count; i++) {
        if ((pfds[i].revents & POLLNVAL) != 0) {
            return -EBADF;
        }
        if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            ready = 1;
        }
    }
    return ready;
}

static int bd_is_alnum_ascii(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int bd_valid_container_id(const char *id) {
    if (id == NULL || !bd_is_alnum_ascii(id[0])) {
        return 0;
    }
    size_t len = strnlen(id, BD_DOCKER_ID_MAX + 1u);
    if (len > BD_DOCKER_ID_MAX) {
        return 0;
    }
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!bd_is_alnum_ascii(c) && c != '_' && c != '.' && c != '-') {
            return 0;
        }
    }
    return 1;
}

static void bd_close_if_open(int *fd) {
    if (*fd >= 0) {
        (void)close(*fd);
        *fd = -1;
    }
}

/* Keeps a descriptor out of 0..2 so the child's dup2 calls cannot clobber it. */
static int bd_lift_fd(int *fd) {
    if (*fd > STDERR_FILENO) {
        return 0;
    }
    int up = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (up < 0) {
        return -errno;
    }
    (void)close(*fd);
    *fd = up;
    return 0;
}

static int bd_pipe_nb_read(int p[2]) {
    if (pipe2(p, O_CLOEXEC) != 0) {
        return -errno;
    }
    int rc = bd_lift_fd(&p[0]);
    if (rc == 0) {
        rc = bd_lift_fd(&p[1]);
    }
    if (rc == 0) {
        rc = bd_set_nonblock(p[0]);
    }
    if (rc < 0) {
        bd_close_if_open(&p[0]);
        bd_close_if_open(&p[1]);
    }
    return rc;
}

/* Keeps the first `cap` bytes and discards the rest; closes the fd on EOF or error. */
static void bd_drain(int *fd, char *buf, size_t cap, size_t *len) {
    while (*fd >= 0) {
        char chunk[256];
        ssize_t n = read(*fd, chunk, sizeof(chunk));
        if (n > 0) {
            size_t room = cap - *len;
            size_t take = (size_t)n < room ? (size_t)n : room;
            memcpy(buf + *len, chunk, take);
            *len += take;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == EAGAIN) {
            return;
        } else {
            bd_close_if_open(fd);
        }
    }
}

/* Fallback for a tcp:// or ssh:// DOCKER_HOST or a named DOCKER_CONTEXT; the caller has
 * validated both arguments. */
static int32_t bd_docker_cli(const char *container_id, int32_t action) {
    char *id = (char *)container_id;
    char *pause_argv[] = { "docker", "pause", id, NULL };
    char *unpause_argv[] = { "docker", "unpause", id, NULL };
    char *remove_argv[] = { "docker", "rm", "-f", id, NULL };
    char *inspect_argv[] = { "docker", "inspect", "-f", "{{.State.Running}}", id, NULL };
    char *state_argv[] = { "docker", "inspect", "-f", "{{.State.Running}} {{.State.Paused}}", id,
                           NULL };
    char **const argvs[] = { pause_argv, unpause_argv, remove_argv, inspect_argv, state_argv };
    int inspect = action >= 3;
    char **argv = argvs[action];

    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_fd < 0) {
        return -errno;
    }
    int err_pipe[2] = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    int diag_pipe[2] = { -1, -1 };
    int32_t rc = bd_lift_fd(&null_fd);
    if (rc == 0) {
        rc = bd_pipe_nb_read(err_pipe);
    }
    if (rc == 0 && inspect) {
        rc = bd_pipe_nb_read(out_pipe);
    }
    if (rc == 0 && inspect) {
        rc = bd_pipe_nb_read(diag_pipe);
    }
    pid_t pid = -1;
    if (rc == 0) {
        pid = fork();
        if (pid < 0) {
            rc = -errno;
        }
    }
    if (pid == 0) {
        int out_fd = inspect ? out_pipe[1] : null_fd;
        int diag_fd = inspect ? diag_pipe[1] : null_fd;
        if (dup2(null_fd, STDIN_FILENO) < 0 || dup2(out_fd, STDOUT_FILENO) < 0 ||
            dup2(diag_fd, STDERR_FILENO) < 0) {
            bd_send_child_errno(err_pipe[1], errno);
            _exit(127);
        }
        execvp("docker", argv);
        bd_send_child_errno(err_pipe[1], errno);
        _exit(127);
    }
    bd_close_if_open(&null_fd);
    bd_close_if_open(&err_pipe[1]);
    bd_close_if_open(&out_pipe[1]);
    bd_close_if_open(&diag_pipe[1]);

    if (rc == 0) {
        char out[16];
        size_t out_len = 0;
        char diag[1024];
        size_t diag_len = 0;
        int status = 0;
        uint64_t deadline = bd_monotonic_ms() + BD_DOCKER_TIMEOUT_MS;
        for (;;) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                break;
            }
            if (w < 0 && errno != EINTR) {
                rc = -errno;
                break;
            }
            if (bd_monotonic_ms() >= deadline) {
                (void)kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                rc = -ETIMEDOUT;
                break;
            }
            /* poll ignores a negative fd, so this is a plain 1 ms wait without a pipe. */
            struct pollfd pfd = { out_pipe[0], POLLIN, 0 };
            (void)poll(&pfd, 1, 1);
            bd_drain(&out_pipe[0], out, sizeof(out), &out_len);
            bd_drain(&diag_pipe[0], diag, sizeof(diag) - 1u, &diag_len);
        }
        if (rc == 0) {
            bd_drain(&out_pipe[0], out, sizeof(out), &out_len);
            bd_drain(&diag_pipe[0], diag, sizeof(diag) - 1u, &diag_len);
            diag[diag_len < sizeof(diag) ? diag_len : sizeof(diag) - 1u] = '\0';
            int child_err = 0;
            ssize_t r;
            do {
                r = read(err_pipe[0], &child_err, sizeof(child_err));
            } while (r < 0 && errno == EINTR);
            if (r == (ssize_t)sizeof(child_err)) {
                rc = child_err > 0 ? -child_err : -EIO;
            } else if (!WIFEXITED(status)) {
                rc = -EIO;
            } else if (WEXITSTATUS(status) != 0) {
                /* Only a missing container is "not running"; an unreachable daemon is not. */
                rc = inspect && (strcasestr(diag, "no such object") != NULL ||
                                 strcasestr(diag, "no such container") != NULL)
                         ? 0
                         : -EIO;
            } else if (action == 4) {
                if (out_len >= 10 && memcmp(out, "true false", 10) == 0) {
                    rc = 1;
                } else if (out_len >= 9 && memcmp(out, "true true", 9) == 0) {
                    rc = 2;
                } else if (out_len < 5 || memcmp(out, "false", 5) != 0) {
                    rc = -EIO;
                }
            } else if (action == 3) {
                if (out_len >= 4 && memcmp(out, "true", 4) == 0) {
                    rc = 1;
                } else if (out_len < 5 || memcmp(out, "false", 5) != 0) {
                    rc = -EIO;
                }
            }
        }
    }
    bd_close_if_open(&err_pipe[0]);
    bd_close_if_open(&out_pipe[0]);
    bd_close_if_open(&diag_pipe[0]);
    return rc;
}

/* Waits for `events` until the absolute deadline. */
static int bd_wait_fd(int fd, short events, uint64_t deadline) {
    for (;;) {
        uint64_t now = bd_monotonic_ms();
        if (now >= deadline) {
            return -ETIMEDOUT;
        }
        struct pollfd pfd = { fd, events, 0 };
        int rc = poll(&pfd, 1, (int)(deadline - now));
        if (rc > 0) {
            return 0;
        }
        if (rc < 0 && errno != EINTR) {
            return -errno;
        }
    }
}

/* Returns a connected non-blocking socket, or -errno. */
static int bd_docker_connect(const char *path, uint64_t deadline) {
    struct sockaddr_un addr;
    size_t len = strlen(path);
    if (len == 0) {
        return -EINVAL;
    }
    if (len >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, len + 1u);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return -errno;
    }
    for (;;) {
        if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        int e = errno;
        /* A full AF_UNIX backlog reports EAGAIN and cannot be polled for. */
        if ((e != EAGAIN && e != EINTR) || bd_monotonic_ms() >= deadline) {
            (void)close(fd);
            return e == EAGAIN || e == EINTR ? -ETIMEDOUT : -e;
        }
        bd_sleep_ms(1);
    }
}

static int bd_docker_send(int fd, const char *buf, size_t len, uint64_t deadline) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n >= 0) {
            off += (size_t)n;
        } else if (errno == EAGAIN) {
            int rc = bd_wait_fd(fd, POLLOUT, deadline);
            if (rc < 0) {
                return rc;
            }
        } else if (errno != EINTR) {
            return -errno;
        }
    }
    return 0;
}

/* Reads until EOF, a full buffer, or (status_only) the end of the status line. NUL-terminates. */
static int bd_docker_recv(int fd, char *buf, size_t cap, size_t *len, int status_only,
                          uint64_t deadline) {
    *len = 0;
    buf[0] = '\0';
    while (*len < cap - 1u) {
        /* Checked every turn so a peer that never stops sending cannot outlast the deadline. */
        if (bd_monotonic_ms() >= deadline) {
            return -ETIMEDOUT;
        }
        ssize_t n = recv(fd, buf + *len, cap - 1u - *len, 0);
        if (n > 0) {
            *len += (size_t)n;
            buf[*len] = '\0';
            if (status_only && memchr(buf, '\n', *len) != NULL) {
                break;
            }
        } else if (n == 0) {
            break;
        } else if (errno == EAGAIN) {
            int rc = bd_wait_fd(fd, POLLIN, deadline);
            if (rc < 0) {
                return rc;
            }
        } else if (errno != EINTR) {
            return -errno;
        }
    }
    return 0;
}

/* The NNN of a leading "HTTP/1.x NNN", or -EIO. */
static int bd_http_status(const char *buf, size_t len) {
    if (len < 13u || memcmp(buf, "HTTP/1.", 7) != 0 || buf[7] < '0' || buf[7] > '9' ||
        buf[8] != ' ' || (buf[12] != ' ' && buf[12] != '\r')) {
        return -EIO;
    }
    int code = 0;
    for (size_t i = 9; i < 12u; i++) {
        if (buf[i] < '0' || buf[i] > '9') {
            return -EIO;
        }
        code = code * 10 + (buf[i] - '0');
    }
    return code;
}

/* Joins chunk payloads in place; a cut-off body keeps what arrived. Returns the new length. */
static size_t bd_http_dechunk(char *body, size_t len) {
    size_t in = 0;
    size_t out = 0;
    while (in < len) {
        size_t size = 0;
        size_t digits = 0;
        while (in < len) {
            char c = body[in];
            int v = c >= '0' && c <= '9'   ? c - '0'
                    : c >= 'a' && c <= 'f' ? c - 'a' + 10
                    : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                           : -1;
            if (v < 0) {
                break;
            }
            if (size <= BD_DOCKER_REPLY_MAX) {
                size = size * 16u + (size_t)v;
            }
            digits++;
            in++;
        }
        while (in < len && body[in] != '\n') {
            in++;
        }
        if (digits == 0 || size == 0 || in >= len) {
            break;
        }
        in++;
        size_t take = size < len - in ? size : len - in;
        memmove(body + out, body + in, take);
        out += take;
        in += take;
        while (in < len && (body[in] == '\r' || body[in] == '\n')) {
            in++;
        }
    }
    return out;
}

/* Finds top-level "State" -> `key`: 1 true, 0 false, -EIO if absent or malformed. */
static int bd_json_state_flag(const char *json, size_t len, const char *key) {
    size_t key_len = strlen(key);
    size_t depth = 0;
    int in_state = 0;
    size_t i = 0;
    while (i < len) {
        char c = json[i];
        if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            if (depth == 0 || (in_state && depth == 2u)) {
                break;
            }
            depth--;
        } else if (c == '"') {
            size_t start = i + 1u;
            size_t end = start;
            while (end < len && json[end] != '"') {
                end += json[end] == '\\' ? 2u : 1u;
            }
            if (end >= len) {
                break;
            }
            i = end + 1u;
            size_t v = i;
            while (v < len && strchr(" \t\r\n", json[v]) != NULL && json[v] != '\0') {
                v++;
            }
            if (v >= len || json[v] != ':') {
                continue; /* a string value, not a key */
            }
            v++;
            while (v < len && strchr(" \t\r\n", json[v]) != NULL && json[v] != '\0') {
                v++;
            }
            size_t n = end - start;
            if (depth == 1u && n == 5u && memcmp(json + start, "State", 5) == 0) {
                if (v >= len || json[v] != '{') {
                    break;
                }
                in_state = 1;
            } else if (in_state && depth == 2u && n == key_len && memcmp(json + start, key, key_len) == 0) {
                if (len - v >= 4u && memcmp(json + v, "true", 4) == 0) {
                    return 1;
                }
                if (len - v >= 5u && memcmp(json + v, "false", 5) == 0) {
                    return 0;
                }
                break;
            }
            i = v;
            continue;
        }
        i++;
    }
    return -EIO;
}

static int32_t bd_docker_reply(char *buf, size_t len, int32_t action) {
    int code = bd_http_status(buf, len);
    if (code < 0) {
        return code;
    }
    if (action < 3) {
        /* Like `docker rm -f`, removing an absent container succeeds. */
        return code == 200 || code == 204 || (action == 2 && code == 404) ? 0 : -EIO;
    }
    if (code == 404) {
        return 0;
    }
    char *end = strstr(buf, "\r\n\r\n");
    if (code != 200 || end == NULL) {
        return -EIO;
    }
    *end = '\0';
    int chunked = strcasestr(buf, "\r\nTransfer-Encoding: chunked") != NULL;
    char *body = end + 4;
    size_t body_len = len - (size_t)(body - buf);
    if (chunked) {
        body_len = bd_http_dechunk(body, body_len);
    }
    int running = bd_json_state_flag(body, body_len, "Running");
    if (action == 3 || running != 1) {
        return running;
    }
    int paused = bd_json_state_flag(body, body_len, "Paused");
    return paused < 0 ? paused : 1 + paused;
}

static int32_t bd_docker_http(const char *sock_path, const char *container_id, int32_t action) {
    static const char *const methods[] = { "POST", "POST", "DELETE", "GET", "GET" };
    static const char *const suffixes[] = { "/pause", "/unpause", "?force=1", "/json", "/json" };
    char req[320];
    int n = snprintf(req, sizeof(req),
                     "%s /containers/%s%s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
                     methods[action], container_id, suffixes[action]);
    if (n < 0 || (size_t)n >= sizeof(req)) {
        return -ENAMETOOLONG;
    }
    char *reply = malloc(BD_DOCKER_REPLY_MAX);
    if (reply == NULL) {
        return -ENOMEM;
    }
    /* Removal deletes the container's layers before replying, so it keeps the longer bound. */
    uint64_t deadline =
        bd_monotonic_ms() + (action == 2 ? BD_DOCKER_TIMEOUT_MS : BD_DOCKER_API_TIMEOUT_MS);
    int32_t rc;
    int fd = bd_docker_connect(sock_path, deadline);
    if (fd < 0) {
        rc = fd;
    } else {
        size_t len = 0;
        rc = bd_docker_send(fd, req, (size_t)n, deadline);
        if (rc == 0) {
            rc = bd_docker_recv(fd, reply, BD_DOCKER_REPLY_MAX, &len, action < 3, deadline);
        }
        if (rc == 0) {
            rc = bd_docker_reply(reply, len, action);
        }
        (void)close(fd);
    }
    free(reply);
    return rc;
}

/* action: 0 pause, 1 unpause, 2 force-remove, 3 running (1/0, paused counts as running),
 * 4 state (0 stopped or absent, 1 running, 2 paused). */
int32_t bd_docker_ctl(const char *container_id, int32_t action) {
    if (!bd_valid_container_id(container_id) || action < 0 || action > 4) {
        return -EINVAL;
    }
    /* A named context may point at another (e.g. rootless) daemon: let the CLI resolve it. */
    const char *context = getenv("DOCKER_CONTEXT");
    if (context != NULL && context[0] != '\0' && strcmp(context, "default") != 0) {
        return bd_docker_cli(container_id, action);
    }
    const char *host = getenv("DOCKER_HOST");
    if (host == NULL || host[0] == '\0' || strcmp(host, "unix://") == 0) {
        return bd_docker_http("/var/run/docker.sock", container_id, action);
    }
    if (strncmp(host, "unix://", 7) == 0) {
        return bd_docker_http(host + 7, container_id, action);
    }
    return bd_docker_cli(container_id, action);
}

int32_t bd_cgroup_create(const char *path, uint64_t memory_high_bytes) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        return -errno;
    }
    if (memory_high_bytes > 0) {
        char file[512];
        int n = snprintf(file, sizeof(file), "%s/memory.high", path);
        if (n < 0 || (size_t)n >= sizeof(file)) {
            return -ENAMETOOLONG;
        }
        char val[64];
        int vn = snprintf(val, sizeof(val), "%llu\n", (unsigned long long)memory_high_bytes);
        if (vn < 0 || (size_t)vn >= sizeof(val)) {
            return -EINVAL;
        }
        return bd_write_file(file, val, (size_t)vn);
    }
    return 0;
}

int32_t bd_cgroup_freeze(const char *path, int32_t freeze) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    char file[512];
    int n = snprintf(file, sizeof(file), "%s/cgroup.freeze", path);
    if (n < 0 || (size_t)n >= sizeof(file)) {
        return -ENAMETOOLONG;
    }
    const char *val = freeze ? "1\n" : "0\n";
    int32_t rc = bd_write_file(file, val, 2);
    if (rc < 0) {
        return rc;
    }

    n = snprintf(file, sizeof(file), "%s/cgroup.events", path);
    if (n < 0 || (size_t)n >= sizeof(file)) {
        return -ENAMETOOLONG;
    }
    const char *want = freeze ? "frozen 1" : "frozen 0";
    char freeze_file[512];
    n = snprintf(freeze_file, sizeof(freeze_file), "%s/cgroup.freeze", path);
    if (n < 0 || (size_t)n >= sizeof(freeze_file)) {
        return -ENAMETOOLONG;
    }
    uint64_t deadline = bd_monotonic_ms() + BD_FREEZE_TIMEOUT_MS;
    for (;;) {
        char buf[256];
        rc = bd_read_small_file(file, buf, sizeof(buf), NULL);
        if (rc < 0) {
            if (freeze) {
                (void)bd_write_file(freeze_file, "0\n", 2);
            }
            return rc;
        }
        if (strstr(buf, want) != NULL) {
            return 0;
        }
        if (bd_monotonic_ms() >= deadline) {
            if (freeze) {
                /* Undo the request so the cgroup cannot freeze after the caller saw a failure. */
                (void)bd_write_file(freeze_file, "0\n", 2);
            }
            return -ETIMEDOUT;
        }
        bd_sleep_ms(1);
    }
}

int32_t bd_cgroup_state(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    char file[512];
    int n = snprintf(file, sizeof(file), "%s/cgroup.freeze", path);
    if (n < 0 || (size_t)n >= sizeof(file)) {
        return -ENAMETOOLONG;
    }
    char buf[32];
    size_t out_len = 0;
    int32_t rc = bd_read_small_file(file, buf, sizeof(buf), &out_len);
    if (rc < 0) {
        return rc;
    }
    if (out_len == 0) {
        return -EINVAL;
    }
    if (buf[0] == '1') {
        return 1;
    }
    if (buf[0] == '0') {
        return 0;
    }
    return -EINVAL;
}

int32_t bd_cgroup_kill(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -EINVAL;
    }
    char file[512];
    int n = snprintf(file, sizeof(file), "%s/cgroup.kill", path);
    if (n < 0 || (size_t)n >= sizeof(file)) {
        return -ENAMETOOLONG;
    }
    int32_t rc = bd_write_file(file, "1\n", 2);
    if (rc == 0) {
        return 0;
    }
    if (rc != -ENOENT && rc != -ENOSYS && rc != -EINVAL) {
        return rc;
    }

    int pn = snprintf(file, sizeof(file), "%s/cgroup.procs", path);
    if (pn < 0 || (size_t)pn >= sizeof(file)) {
        return -ENAMETOOLONG;
    }
    for (int pass = 0; pass < 64; pass++) {
        char buf[4096];
        size_t out_len = 0;
        rc = bd_read_small_file(file, buf, sizeof(buf), &out_len);
        if (rc < 0) {
            return rc;
        }
        int killed_any = 0;
        char *p = buf;
        while (*p != '\0') {
            char *nl = strchr(p, '\n');
            if (nl == NULL) {
                break;
            }
            *nl = '\0';
            char *end = NULL;
            long pid = strtol(p, &end, 10);
            if (end != p && pid > 0) {
                (void)kill((pid_t)pid, SIGKILL);
                killed_any = 1;
            }
            p = nl + 1;
        }
        if (!killed_any) {
            break;
        }
        struct timespec ts = { 0, 5000000L };
        (void)nanosleep(&ts, NULL);
    }
    return 0;
}

static size_t bd_u64_to_dec(uint64_t val, char *buf, size_t cap) {
    char tmp[32];
    size_t len = 0;
    if (val == 0) {
        tmp[len++] = '0';
    } else {
        while (val > 0 && len < sizeof(tmp)) {
            tmp[len++] = (char)('0' + (val % 10u));
            val /= 10u;
        }
    }
    if (len >= cap) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        buf[i] = tmp[len - 1u - i];
    }
    buf[len] = '\0';
    return len;
}

static void bd_send_child_errno(int fd, int err) {
    if (err == 0) {
        err = EIO;
    }
    ssize_t ignored = write(fd, &err, sizeof(err));
    (void)ignored;
}

static int bd_file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

int32_t bd_spawn_container_ex(
    const char *rootfs,
    const char *hostname,
    const char *cgroup_path,
    const char *binder_dir,
    const char *runtime_dir,
    const char *init_path
) {
    if (rootfs == NULL || rootfs[0] == '\0' || init_path == NULL || init_path[0] == '\0') {
        return -EINVAL;
    }

    char procs_path[512];
    int has_cgroup = (cgroup_path != NULL && cgroup_path[0] != '\0');
    if (has_cgroup) {
        int n = snprintf(procs_path, sizeof(procs_path), "%s/cgroup.procs", cgroup_path);
        if (n < 0 || (size_t)n >= sizeof(procs_path)) {
            return -ENAMETOOLONG;
        }
    } else {
        procs_path[0] = '\0';
    }

    int has_binder = (binder_dir != NULL && binder_dir[0] != '\0');
    int has_runtime = (runtime_dir != NULL && runtime_dir[0] != '\0');

    char dev_dir[512];
    char run_dir[512];
    char proc_mount[512];
    char sys_mount[512];
    char devpts_mount[512];
    char binder_mount[512];
    char runtime_mount[512];

    int n;
    n = snprintf(dev_dir, sizeof(dev_dir), "%s/dev", rootfs);
    if (n < 0 || (size_t)n >= sizeof(dev_dir)) {
        return -ENAMETOOLONG;
    }
    n = snprintf(run_dir, sizeof(run_dir), "%s/run", rootfs);
    if (n < 0 || (size_t)n >= sizeof(run_dir)) {
        return -ENAMETOOLONG;
    }
    n = snprintf(proc_mount, sizeof(proc_mount), "%s/proc", rootfs);
    if (n < 0 || (size_t)n >= sizeof(proc_mount)) {
        return -ENAMETOOLONG;
    }
    n = snprintf(sys_mount, sizeof(sys_mount), "%s/sys", rootfs);
    if (n < 0 || (size_t)n >= sizeof(sys_mount)) {
        return -ENAMETOOLONG;
    }
    n = snprintf(devpts_mount, sizeof(devpts_mount), "%s/dev/pts", rootfs);
    if (n < 0 || (size_t)n >= sizeof(devpts_mount)) {
        return -ENAMETOOLONG;
    }
    n = snprintf(binder_mount, sizeof(binder_mount), "%s/dev/binderfs", rootfs);
    if (n < 0 || (size_t)n >= sizeof(binder_mount)) {
        return -ENAMETOOLONG;
    }
    n = snprintf(runtime_mount, sizeof(runtime_mount), "%s/run/blood-droid", rootfs);
    if (n < 0 || (size_t)n >= sizeof(runtime_mount)) {
        return -ENAMETOOLONG;
    }

    size_t host_len = (hostname != NULL) ? strlen(hostname) : 0;

    int err_pipe[2];
    if (pipe2(err_pipe, O_CLOEXEC) != 0) {
        return -errno;
    }
    int pid_pipe[2];
    if (pipe2(pid_pipe, O_CLOEXEC) != 0) {
        int e = errno;
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -e;
    }

    pid_t pid1 = fork();
    if (pid1 < 0) {
        int e = errno;
        close(err_pipe[0]);
        close(err_pipe[1]);
        close(pid_pipe[0]);
        close(pid_pipe[1]);
        return -e;
    }
    if (pid1 == 0) {
        close(err_pipe[0]);
        close(pid_pipe[0]);

        if (has_cgroup) {
            char pid_buf[32];
            size_t pn = bd_u64_to_dec((uint64_t)getpid(), pid_buf, sizeof(pid_buf) - 1u);
            if (pn == 0) {
                bd_send_child_errno(err_pipe[1], EINVAL);
                _exit(127);
            }
            pid_buf[pn++] = '\n';
            int cfd = open(procs_path, O_WRONLY | O_CLOEXEC);
            if (cfd < 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
            int32_t wrc = bd_write_all(cfd, pid_buf, pn);
            if (close(cfd) != 0 && wrc == 0) {
                wrc = -errno;
            }
            if (wrc < 0) {
                bd_send_child_errno(err_pipe[1], -wrc);
                _exit(127);
            }
        }

        if (unshare(CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID | CLONE_NEWNET) != 0) {
            bd_send_child_errno(err_pipe[1], errno);
            _exit(127);
        }
        if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
            bd_send_child_errno(err_pipe[1], errno);
            _exit(127);
        }
        if (host_len > 0) {
            if (sethostname(hostname, host_len) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }

        pid_t pid2 = fork();
        if (pid2 < 0) {
            bd_send_child_errno(err_pipe[1], errno);
            _exit(127);
        }
        if (pid2 > 0) {
            int32_t gc_pid = (int32_t)pid2;
            int32_t wrc = bd_write_all(pid_pipe[1], (const char *)&gc_pid, sizeof(gc_pid));
            if (wrc < 0) {
                bd_send_child_errno(err_pipe[1], -wrc);
                close(pid_pipe[1]);
                close(err_pipe[1]);
                _exit(127);
            }
            close(pid_pipe[1]);
            close(err_pipe[1]);
            _exit(0);
        }

        /* Grandchild: PID 1 inside the new PID namespace. */
        close(pid_pipe[1]);

        if (mount(rootfs, rootfs, NULL, MS_BIND | MS_REC, NULL) != 0) {
            bd_send_child_errno(err_pipe[1], errno);
            _exit(127);
        }

        if (bd_file_exists(proc_mount)) {
            if (mount("proc", proc_mount, "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }
        if (bd_file_exists(sys_mount)) {
            if (mount("sysfs", sys_mount, "sysfs", MS_RDONLY | MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }
        if (bd_file_exists(devpts_mount)) {
            if (mount("devpts", devpts_mount, "devpts", 0, NULL) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }
        if (has_binder) {
            if (!bd_file_exists(binder_dir)) {
                bd_send_child_errno(err_pipe[1], ENOENT);
                _exit(127);
            }
            if (mkdir(dev_dir, 0755) != 0 && errno != EEXIST) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
            if (mkdir(binder_mount, 0755) != 0 && errno != EEXIST) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
            if (mount(binder_dir, binder_mount, NULL, MS_BIND, NULL) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }
        if (has_runtime) {
            if (!bd_file_exists(runtime_dir)) {
                bd_send_child_errno(err_pipe[1], ENOENT);
                _exit(127);
            }
            if (mkdir(run_dir, 0755) != 0 && errno != EEXIST) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
            if (mkdir(runtime_mount, 0755) != 0 && errno != EEXIST) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
            if (mount(runtime_dir, runtime_mount, NULL, MS_BIND, NULL) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }

        if (chdir(rootfs) != 0) {
            bd_send_child_errno(err_pipe[1], errno);
            _exit(127);
        }
        if (syscall(SYS_pivot_root, ".", ".") == 0) {
            if (umount2(".", MNT_DETACH) != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
            if (chdir("/") != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        } else {
            if (chroot(".") != 0 || chdir("/") != 0) {
                bd_send_child_errno(err_pipe[1], errno);
                _exit(127);
            }
        }

        char *const argv[] = {
            (char *)init_path,
            strcmp(init_path, "/init") == 0 ? "second_stage" : NULL,
            NULL,
        };
        execv(init_path, argv);
        bd_send_child_errno(err_pipe[1], errno);
        _exit(127);
    }

    close(err_pipe[1]);
    close(pid_pipe[1]);

    int32_t gc_pid = -1;
    ssize_t pr;
    do {
        pr = read(pid_pipe[0], &gc_pid, sizeof(gc_pid));
    } while (pr < 0 && errno == EINTR);
    close(pid_pipe[0]);

    int st = 0;
    while (waitpid(pid1, &st, 0) < 0 && errno == EINTR) {
    }

    int child_err = 0;
    ssize_t r;
    do {
        r = read(err_pipe[0], &child_err, sizeof(child_err));
    } while (r < 0 && errno == EINTR);
    int saved_errno = errno;
    close(err_pipe[0]);

    if (r == (ssize_t)sizeof(child_err)) {
        return child_err > 0 ? -child_err : -EIO;
    }
    if (r < 0) {
        return -saved_errno;
    }
    if (pr != (ssize_t)sizeof(gc_pid) || gc_pid <= 0) {
        return -EIO;
    }
    return gc_pid;
}

int32_t bd_pid_alive(int32_t pid) {
    if (pid <= 0) {
        return -EINVAL;
    }
    int status = 0;
    pid_t w = waitpid((pid_t)pid, &status, WNOHANG);
    if (w == (pid_t)pid) {
        return 0;
    }
    if (kill((pid_t)pid, 0) == 0 || errno == EPERM) {
        return 1;
    }
    if (errno == ESRCH) {
        return 0;
    }
    return -errno;
}

int32_t bd_kill_pid(int32_t pid, int32_t sig) {
    if (pid <= 0) {
        return -EINVAL;
    }
    return kill((pid_t)pid, sig) == 0 ? 0 : -errno;
}

int32_t bd_probe_host_caps(uint32_t *out_flags, uint32_t *out_uid) {
    uint32_t flags = 0;

    char buf[4096];
    size_t len = 0;
    if (bd_read_small_file("/proc/filesystems", buf, sizeof(buf), &len) == 0) {
        if (strstr(buf, "binder") != NULL) {
            flags |= (1u << 0);
        }
    }

    struct utsname uts;
    if (uname(&uts) == 0) {
        char mod_path[512];
        const char *exts[] = { ".ko", ".ko.zst", ".ko.xz", ".ko.gz" };
        for (size_t i = 0; i < 4; i++) {
            int n = snprintf(mod_path, sizeof(mod_path),
                             "/lib/modules/%s/kernel/drivers/android/binder_linux%s",
                             uts.release, exts[i]);
            if (n > 0 && (size_t)n < sizeof(mod_path) && bd_file_exists(mod_path)) {
                flags |= (1u << 1);
                break;
            }
        }
    }

    if (bd_file_exists("/sys/fs/cgroup/cgroup.controllers")) {
        flags |= (1u << 2);
    }

    if (bd_file_exists("/sys/fs/cgroup/cgroup.freeze") ||
        bd_file_exists("/sys/fs/cgroup/user.slice/cgroup.freeze")) {
        flags |= (1u << 3);
    } else if (bd_read_small_file("/proc/self/cgroup", buf, sizeof(buf), &len) == 0) {
        char *p = buf;
        while (*p != '\0') {
            char *nl = strchr(p, '\n');
            if (nl != NULL) {
                *nl = '\0';
            }
            if (strncmp(p, "0::", 3) == 0) {
                char freeze_path[512];
                int n = snprintf(freeze_path, sizeof(freeze_path), "/sys/fs/cgroup%s/cgroup.freeze", p + 3);
                if (n > 0 && (size_t)n < sizeof(freeze_path) && bd_file_exists(freeze_path)) {
                    flags |= (1u << 3);
                }
                break;
            }
            if (nl == NULL) {
                break;
            }
            p = nl + 1;
        }
    }

    if (bd_read_small_file("/proc/sys/kernel/unprivileged_userns_clone", buf, sizeof(buf), &len) == 0) {
        if (len > 0 && buf[0] == '1') {
            flags |= (1u << 4);
        }
    } else if (bd_read_small_file("/proc/sys/user/max_user_namespaces", buf, sizeof(buf), &len) == 0) {
        if (strtol(buf, NULL, 10) > 0) {
            flags |= (1u << 4);
        }
    }

    if (out_flags != NULL) {
        *out_flags = flags;
    }
    if (out_uid != NULL) {
        *out_uid = (uint32_t)getuid();
    }
    return 0;
}
