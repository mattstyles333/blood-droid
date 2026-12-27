/*
 * Zero-dependency Wayland wl_shm frame benchmark client.
 *
 * Speaks the wire protocol directly over an AF_UNIX socket (no libwayland).
 * Each measured frame sends attach, damage, frame, commit and
 * wl_display.sync, then waits for both wl_callback.done events, so the
 * latency covers the server's shm copy and pixel conversion.
 *
 * Little-endian hosts only (matches the server's wire encoding).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_MSG 65532u
#define MAX_DIM 4096ul
#define MAX_FRAMES 100000ul

enum {
    ID_DISPLAY = 1,
    ID_REGISTRY,
    ID_COMPOSITOR,
    ID_SHM,
    ID_SURFACE,
    ID_POOL,
    ID_BUFFER,
    ID_FIRST_CALLBACK
};

static int sock = -1;
static unsigned char rx[2 * MAX_MSG];
static size_t rx_len;

static uint32_t compositor_name, shm_name;
static uint32_t wait_cb[2];
static int got_cb[2];

static void die(const char *what) {
    fprintf(stderr, "wayland_bench_client: %s%s%s\n", what, errno ? ": " : "",
            errno ? strerror(errno) : "");
    exit(1);
}

static void fail(const char *what) {
    errno = 0;
    die(what);
}

static void send_all(const void *data, size_t len, int pass_fd) {
    const unsigned char *p = data;
    while (len > 0) {
        struct iovec iov = {.iov_base = (void *)p, .iov_len = len};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } ctl;
        if (pass_fd >= 0) {
            memset(&ctl, 0, sizeof(ctl));
            mh.msg_control = ctl.buf;
            mh.msg_controllen = sizeof(ctl.buf);
            struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
        }
        ssize_t n = sendmsg(sock, &mh, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            die("sendmsg");
        }
        p += n;
        len -= (size_t)n;
        pass_fd = -1;
    }
}

/* Request with up to 8 u32 arguments. */
static void request(uint32_t obj, uint16_t opcode, const uint32_t *args,
                    size_t nargs, int pass_fd) {
    uint32_t m[10];
    if (nargs > 8) {
        fail("request too large");
    }
    m[0] = obj;
    m[1] = (uint32_t)((8 + 4 * nargs) << 16) | opcode;
    if (nargs > 0) {
        memcpy(&m[2], args, 4 * nargs);
    }
    send_all(m, 8 + 4 * nargs, pass_fd);
}

static void bind_global(uint32_t name, const char *iface, uint32_t version,
                        uint32_t new_id) {
    uint32_t m[32] = {0};
    size_t slen = strlen(iface) + 1;
    size_t words = (slen + 3) / 4;
    if (words > 24) {
        fail("interface name too long");
    }
    size_t total = 4 * (2 + 1 + 1 + words + 2);
    m[0] = ID_REGISTRY;
    m[1] = (uint32_t)(total << 16) | 0; /* wl_registry.bind */
    m[2] = name;
    m[3] = (uint32_t)slen;
    memcpy(&m[4], iface, slen);
    m[4 + words] = version;
    m[5 + words] = new_id;
    send_all(m, total, -1);
}

static uint32_t get_u32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void handle_event(uint32_t obj, uint16_t opcode, const unsigned char *body,
                         size_t len) {
    if (obj == ID_DISPLAY && opcode == 0) { /* wl_display.error */
        fail("server sent wl_display.error");
    }
    if (obj == ID_REGISTRY && opcode == 0) { /* wl_registry.global */
        if (len < 8) {
            fail("short global event");
        }
        uint32_t name = get_u32(body);
        uint32_t slen = get_u32(body + 4);
        if (slen == 0 || slen > len - 8 || body[8 + slen - 1] != 0) {
            fail("bad global interface string");
        }
        const char *iface = (const char *)body + 8;
        if (strcmp(iface, "wl_compositor") == 0) {
            compositor_name = name;
        } else if (strcmp(iface, "wl_shm") == 0) {
            shm_name = name;
        }
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (obj == wait_cb[i] && opcode == 0) { /* wl_callback.done */
            got_cb[i] = 1;
        }
    }
}

static void pump(void) {
    ssize_t n = recv(sock, rx + rx_len, sizeof(rx) - rx_len, 0);
    if (n < 0 && errno == EINTR) {
        return;
    }
    if (n < 0) {
        die("recv");
    }
    if (n == 0) {
        fail("server closed connection");
    }
    rx_len += (size_t)n;
    size_t pos = 0;
    while (rx_len - pos >= 8) {
        uint32_t obj = get_u32(rx + pos);
        uint32_t word = get_u32(rx + pos + 4);
        size_t size = word >> 16;
        if (size < 8 || size % 4 != 0 || size > MAX_MSG) {
            fail("invalid wire message size");
        }
        if (rx_len - pos < size) {
            break;
        }
        handle_event(obj, (uint16_t)(word & 0xffff), rx + pos + 8, size - 8);
        pos += size;
    }
    memmove(rx, rx + pos, rx_len - pos);
    rx_len -= pos;
}

static void arm(uint32_t a, uint32_t b) {
    wait_cb[0] = a;
    wait_cb[1] = b;
    got_cb[0] = 0;
    got_cb[1] = b == 0;
}

static void wait_armed(void) {
    while (!got_cb[0] || !got_cb[1]) {
        pump();
    }
}

static void roundtrip(uint32_t cb) {
    arm(cb, 0);
    request(ID_DISPLAY, 0, &cb, 1, -1); /* wl_display.sync */
    wait_armed();
}

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        die("clock_gettime");
    }
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static unsigned long parse_num(const char *s, unsigned long lo, unsigned long hi) {
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi) {
        errno = 0;
        die("numeric argument out of range");
    }
    return v;
}

int main(int argc, char **argv) {
    const char *path = NULL;
    unsigned long width = 0, height = 0, frames = 0, warmup = 0;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 >= argc) {
            fail("missing option value");
        }
        if (strcmp(argv[i], "--socket") == 0) {
            path = argv[i + 1];
        } else if (strcmp(argv[i], "--width") == 0) {
            width = parse_num(argv[i + 1], 1, MAX_DIM);
        } else if (strcmp(argv[i], "--height") == 0) {
            height = parse_num(argv[i + 1], 1, MAX_DIM);
        } else if (strcmp(argv[i], "--frames") == 0) {
            frames = parse_num(argv[i + 1], 1, MAX_FRAMES);
        } else if (strcmp(argv[i], "--warmup") == 0) {
            warmup = parse_num(argv[i + 1], 0, MAX_FRAMES);
        } else {
            fail("unknown option");
        }
    }
    if (!path || !width || !height || !frames) {
        fail("usage: --socket P --width W --height H --frames N [--warmup W]");
    }

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fail("socket path too long");
    }
    memcpy(addr.sun_path, path, strlen(path) + 1);
    sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0) {
        die("socket");
    }
    struct timeval tv = {.tv_sec = 30};
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
        die("setsockopt");
    }
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        die("connect");
    }

    uint32_t next_cb = ID_FIRST_CALLBACK;
    uint32_t reg = ID_REGISTRY;
    request(ID_DISPLAY, 1, &reg, 1, -1); /* get_registry */
    roundtrip(next_cb++);
    if (!compositor_name || !shm_name) {
        fail("missing wl_compositor or wl_shm global");
    }
    bind_global(compositor_name, "wl_compositor", 4, ID_COMPOSITOR);
    bind_global(shm_name, "wl_shm", 1, ID_SHM);
    uint32_t surf = ID_SURFACE;
    request(ID_COMPOSITOR, 0, &surf, 1, -1); /* create_surface */

    size_t stride = width * 4;
    size_t size = stride * height;
    int fd = memfd_create("wayland-bench-shm", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) {
        die("memfd");
    }
    uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        die("mmap");
    }
    for (size_t y = 0; y < height; y++) {
        for (size_t x = 0; x < width; x++) {
            uint32_t r = (uint32_t)(x * 255 / width);
            uint32_t g = (uint32_t)(y * 255 / height);
            px[y * width + x] = 0xff000000u | (r << 16) | (g << 8) | 128u;
        }
    }

    uint32_t pool_args[2] = {ID_POOL, (uint32_t)size};
    request(ID_SHM, 0, pool_args, 2, fd); /* create_pool */
    uint32_t buf_args[6] = {ID_BUFFER, 0, (uint32_t)width, (uint32_t)height,
                            (uint32_t)stride, 0 /* ARGB8888 */};
    request(ID_POOL, 0, buf_args, 6, -1); /* create_buffer */
    roundtrip(next_cb++);

    double *lat = calloc(frames, sizeof(*lat));
    if (!lat) {
        die("calloc");
    }
    uint64_t measured_start = 0;
    for (unsigned long i = 0; i < warmup + frames; i++) {
        uint32_t frame_cb = next_cb++;
        uint32_t sync_cb = next_cb++;
        uint32_t attach[3] = {ID_BUFFER, 0, 0};
        uint32_t damage[4] = {0, 0, (uint32_t)width, (uint32_t)height};
        uint64_t t0 = now_ns();
        if (i == warmup) {
            measured_start = t0;
        }
        arm(frame_cb, sync_cb);
        request(ID_SURFACE, 1, attach, 3, -1);
        request(ID_SURFACE, 2, damage, 4, -1);
        request(ID_SURFACE, 3, &frame_cb, 1, -1);
        request(ID_SURFACE, 6, NULL, 0, -1); /* commit */
        request(ID_DISPLAY, 0, &sync_cb, 1, -1);
        wait_armed();
        if (i >= warmup) {
            lat[i - warmup] = (double)(now_ns() - t0) / 1000.0;
        }
    }
    double elapsed_ms = (double)(now_ns() - measured_start) / 1e6;

    printf("{\"width\":%lu,\"height\":%lu,\"frames\":%lu,\"warmup\":%lu,"
           "\"elapsed_ms\":%.3f,\"fps\":%.3f,\"latencies_us\":[",
           width, height, frames, warmup, elapsed_ms,
           (double)frames * 1000.0 / elapsed_ms);
    for (unsigned long i = 0; i < frames; i++) {
        printf("%s%.3f", i ? "," : "", lat[i]);
    }
    printf("]}\n");
    free(lat);
    munmap(px, size);
    close(fd);
    close(sock);
    return ferror(stdout) || fflush(stdout) != 0;
}
