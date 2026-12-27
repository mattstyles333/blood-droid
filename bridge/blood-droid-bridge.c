/*
 * blood-droid-bridge — Android-side Unix socket daemon for blood-droid.
 *
 * Connects to blood-droid bridge.sock (AF_UNIX, SOCK_STREAM), speaks the
 * newline-delimited JSON wire protocol defined in pkg/runtime/bridge.blood,
 * reports installed apps, sends optional notifications, responds to pings,
 * leaves Android untouched while every permission is allowed (no extra calls),
 * launches Android intents, injects input, installs APKs, force-stops packages
 * and enforces the host firewall policy inside Android, all through
 * execve("/system/bin/cmd", ...) (`am`, `pm` and `input` are only shell
 * wrappers around it), and streams bounded logcat snapshots. A request with a
 * non-zero `req_id` is answered with a correlated reply (`cmd_reply`,
 * `install_reply`, `logcat_reply`).
 *
 * It also restarts a deadlocked vendor composer, with or without a host
 * connection. BLOOD_DROID_WATCHDOG selects when: "always" (default),
 * "boot-only" (only until sys.boot_completed=1) or "off". Always off under
 * --once and --test-mode.
 *
 * Zero external dependencies beyond libc. No system(); the only shell is the
 * one the host asks for explicitly with `shell_exec`.
 */

#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SOCKET_PATH "/run/blood-droid/bridge.sock"
#define MAX_LINE_BYTES      65536
#define RECV_CHUNK_BYTES    4096
#define BACKOFF_INITIAL_MS  100
#define BACKOFF_MAX_MS      5000
#define MAX_APPS            4096
#define MAX_PKG_LEN         256
#define MAX_ACTIVITY_LEN    256
#define MAX_URI_LEN         2048
#define MAX_APK_PATH_LEN    1024
#define MAX_LOGCAT_BYTES    32768
/* Longest JSON line we send, excluding the newline. */
#define MAX_REPLY_BYTES     (MAX_LINE_BYTES - 2)
#define MAX_ERROR_JSON      1024
#define MAX_TAG_LEN         128
#define MAX_SHELL_OUTPUT    32768
#define MAX_UIDUMP_BYTES    (48 * 1024)
#define SEND_TIMEOUT_S      5
#define MAX_INPUT_TEXT_LEN  256
#define MAX_CAPTURE_PATH_LEN 256
#define INSTALL_TIMEOUT_MS  30000ULL
#define LOGCAT_TIMEOUT_MS   5000ULL
#define CAPTURE_TIMEOUT_MS  4000ULL
#define INPUT_TIMEOUT_MS    3000ULL
#define ACTIVITY_TIMEOUT_MS 5000ULL
#define UNINSTALL_TIMEOUT_MS 30000ULL
#define CLEAR_TIMEOUT_MS    15000ULL
#define UIDUMP_TIMEOUT_MS   15000ULL
#define POLICY_CMD_TIMEOUT_MS   3000ULL
#define POLICY_TOTAL_TIMEOUT_MS 60000ULL
#define MAX_CLIPBOARD_BYTES 4096
/* Room for MAX_APPS maximum-length `package:` lines. */
#define PKG_LIST_BYTES      (MAX_APPS * (MAX_PKG_LEN + 10))
#define TICK_RETRY_MS       2000ULL
/* A policy that keeps failing is retried less often, never abandoned. */
#define POLICY_RETRY_MAX_MS 60000ULL
#define VERIFY_TRIES        5
/* Survives a reboot with the same /data, where earlier denies persist. */
#define RESTRICTED_MARKER   "/data/local/tmp/.blood-droid-restricted"
#define PACKAGES_LIST_PATH  "/data/system/packages.list"
#ifndef CMD_BIN
#define CMD_BIN             "/system/bin/cmd"
#endif
#ifndef SH_BIN
#define SH_BIN              "/system/bin/sh"
#endif
#ifndef GETPROP_BIN
#define GETPROP_BIN         "/system/bin/getprop"
#endif
#ifndef SETPROP_BIN
#define SETPROP_BIN         "/system/bin/setprop"
#endif
#ifndef UIAUTOMATOR_BIN
#define UIAUTOMATOR_BIN     "/system/bin/uiautomator"
#endif
#ifndef UIDUMP_PATH
#define UIDUMP_PATH         "/data/local/tmp/blood-droid-uidump.xml"
#endif

/* run_cmd_capture flags */
#define CAP_TAIL  1u /* keep the newest bytes instead of the oldest */
#define CAP_GROUP 2u /* own process group; return once the direct child exits */

static void composer_watchdog_tick(void);

extern char **environ;

static volatile sig_atomic_t g_stop = 0;

typedef struct {
    char pkg[MAX_PKG_LEN];
    char label[128];
    char activity[MAX_ACTIVITY_LEN];
    uint32_t accent;
} AppEntry;

typedef struct {
    const char *socket_path;
    bool once;
    bool test_mode;
    bool has_notice;
    const char *notice_pkg;
    const char *notice_title;
    const char *notice_body;
} Config;

struct bridge_policy {
    int camera;
    int mic;
    int gps;
    int clipboard;
    int contacts;
    int notifications;
    int synced;
    /* Sticky: once set, the zero-overhead fast paths are off. */
    int ever_restricted;
};

/* Unrestricted until the host says otherwise. */
static struct bridge_policy g_policy = { 1, 1, 1, 1, 1, 1, 0, 0 };
/* Main-loop work: a policy not fully enforced yet, and an app list to send. */
static bool g_policy_pending = false;
static const char *g_policy_key = "t";
static bool g_apps_due = false;
static uint64_t g_next_tick_ms = 0;
static uint64_t g_policy_retry_ms = TICK_RETRY_MS;
static uint64_t g_policy_next_ms = 0;
static char g_clipboard[MAX_CLIPBOARD_BYTES + 1];

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint64_t realtime_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void sleep_ms(int ms) {
    if (ms <= 0 || g_stop) {
        return;
    }
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (!g_stop && nanosleep(&req, &req) == -1 && errno == EINTR) {
        /* retry remaining time unless stopped */
    }
}

/* ---- Dynamic byte buffer ---- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool overflow;
} StrBuf;

static void sb_init(StrBuf *sb, size_t initial_cap) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->overflow = false;
    if (initial_cap > 0) {
        sb->data = (char *)malloc(initial_cap);
        if (sb->data) {
            sb->cap = initial_cap;
            sb->data[0] = '\0';
        } else {
            sb->overflow = true;
        }
    }
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static bool sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->overflow) {
        return false;
    }
    if (extra > SIZE_MAX - sb->len - 1) {
        sb->overflow = true;
        return false;
    }
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap) {
        return true;
    }
    size_t new_cap = sb->cap ? sb->cap : 256;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char *p = (char *)realloc(sb->data, new_cap);
    if (!p) {
        sb->overflow = true;
        return false;
    }
    sb->data = p;
    sb->cap = new_cap;
    return true;
}

static void sb_push_char(StrBuf *sb, char c) {
    if (!sb_reserve(sb, 1)) {
        return;
    }
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_push_str(StrBuf *sb, const char *s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    if (!sb_reserve(sb, n)) {
        return;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_push_u64(StrBuf *sb, uint64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v);
    if (n > 0) {
        sb_push_str(sb, tmp);
    }
}

/* Length of the valid UTF-8 sequence at p (NUL-terminated), or 0. */
static size_t utf8_len(const unsigned char *p) {
    unsigned char c = p[0];
    if (c < 0x80) {
        return 1;
    }
    size_t n = (c >= 0xc2 && c <= 0xdf) ? 2 : (c >= 0xe0 && c <= 0xef) ? 3
             : (c >= 0xf0 && c <= 0xf4) ? 4 : 0;
    for (size_t i = 1; i < n; i++) {
        if ((p[i] & 0xc0) != 0x80) {
            return 0;
        }
    }
    if (n == 0 || (c == 0xe0 && p[1] < 0xa0) || (c == 0xed && p[1] > 0x9f) ||
        (c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] > 0x8f)) {
        return 0;
    }
    return n;
}

/* JSON form of the next character at p: writes it to `unit`, returns its
 * length and the bytes consumed. Invalid UTF-8 becomes '?', because the host
 * drops a whole line that is not UTF-8. */
static size_t json_unit(const unsigned char *p, char unit[8], size_t *in_len) {
    static const char hex[] = "0123456789abcdef";
    static const char from[] = "\"\\\b\f\n\r\t";
    static const char to[] = "\"\\bfnrt";
    unsigned char c = *p;
    *in_len = 1;
    const char *e = strchr(from, c);
    if (c && e) {
        unit[0] = '\\';
        unit[1] = to[e - from];
        return 2;
    }
    if (c < 0x20 || c == 0x7f) {
        unit[0] = '\\';
        unit[1] = 'u';
        unit[2] = '0';
        unit[3] = '0';
        unit[4] = hex[(c >> 4) & 0xf];
        unit[5] = hex[c & 0xf];
        return 6;
    }
    size_t n = utf8_len(p);
    if (n == 0) {
        unit[0] = '?';
        return 1;
    }
    memcpy(unit, p, n);
    *in_len = n;
    return n;
}

/* Keeps the start of `s`: stops before the line would exceed max_total_bytes
 * (closing quote included), never splitting a character or an escape. */
static void sb_push_json_str_bounded(StrBuf *sb, const char *s, size_t max_total_bytes) {
    if (sb->len + 2 > max_total_bytes) {
        return;
    }
    sb_push_char(sb, '"');
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    while (*p) {
        char unit[8];
        size_t in_len;
        size_t out_len = json_unit(p, unit, &in_len);
        if (sb->len + out_len + 1 > max_total_bytes || !sb_reserve(sb, out_len)) {
            break;
        }
        memcpy(sb->data + sb->len, unit, out_len);
        sb->len += out_len;
        sb->data[sb->len] = '\0';
        p += in_len;
    }
    sb_push_char(sb, '"');
}

/* Keeps the end of `s` instead. */
static void sb_push_json_str_tail(StrBuf *sb, const char *s, size_t max_total_bytes) {
    const unsigned char *start = (const unsigned char *)(s ? s : "");
    char unit[8];
    size_t in_len;
    size_t total = 0;
    for (const unsigned char *p = start; *p; p += in_len) {
        total += json_unit(p, unit, &in_len);
    }
    while (*start && sb->len + total + 2 > max_total_bytes) {
        total -= json_unit(start, unit, &in_len);
        start += in_len;
    }
    sb_push_json_str_bounded(sb, (const char *)start, max_total_bytes);
}

static void sb_push_json_str(StrBuf *sb, const char *s) {
    sb_push_json_str_bounded(sb, s, SIZE_MAX);
}

/* ---- Socket I/O ---- */

static int write_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR && !g_stop) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int send_json_line(int fd, const StrBuf *sb) {
    if (sb->overflow || !sb->data) {
        return -1;
    }
    if (write_all(fd, sb->data, sb->len) != 0 || write_all(fd, "\n", 1) != 0) {
        /* A partial line would corrupt the stream: end the session. */
        (void)shutdown(fd, SHUT_RDWR);
        return -1;
    }
    return 0;
}

static int connect_unix_socket(const char *path) {
    size_t plen = strlen(path);
    struct sockaddr_un addr;
    if (plen == 0 || plen >= sizeof(addr.sun_path)) {
        fprintf(stderr, "[blood-droid-bridge] invalid socket path length: %zu\n", plen);
        return -1;
    }
    int sock_type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
    sock_type |= SOCK_CLOEXEC;
#endif
    int fd = socket(AF_UNIX, sock_type, 0);
    if (fd < 0) {
        return -1;
    }
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, plen + 1);
    /* Bounds connect() and every write, so a stalled host cannot freeze us. */
    struct timeval send_timeout = { SEND_TIMEOUT_S, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- Validation ---- */

static bool is_ascii_alpha(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_ascii_alnum(unsigned char c) {
    return is_ascii_alpha(c) || (c >= '0' && c <= '9');
}

static bool validate_package(const char *s) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t len = strlen(s);
    if (len >= MAX_PKG_LEN) {
        return false;
    }
    if (!is_ascii_alpha((unsigned char)s[0])) {
        return false;
    }
    bool saw_dot = false;
    bool prev_dot = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (prev_dot || i + 1 == len) {
                return false;
            }
            saw_dot = true;
            prev_dot = true;
        } else if (is_ascii_alnum(c) || c == '_') {
            prev_dot = false;
        } else {
            return false;
        }
    }
    return saw_dot;
}

static bool validate_activity(const char *s) {
    if (!s || s[0] == '\0') {
        return true;
    }
    size_t len = strlen(s);
    if (len >= MAX_ACTIVITY_LEN) {
        return false;
    }
    if (s[0] == '-') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(is_ascii_alnum(c) || c == '.' || c == '_' || c == '$')) {
            return false;
        }
    }
    return true;
}

static bool validate_uri(const char *s) {
    if (!s || s[0] == '\0') {
        return true;
    }
    size_t len = strlen(s);
    if (len > MAX_URI_LEN) {
        return false;
    }
    if (s[0] == '-') {
        return false;
    }
    if (!is_ascii_alpha((unsigned char)s[0])) {
        return false;
    }
    size_t colon = 0;
    for (size_t i = 1; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ':') {
            colon = i;
            break;
        }
        if (!(is_ascii_alnum(c) || c == '+' || c == '.' || c == '-')) {
            return false;
        }
    }
    if (colon == 0) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f) {
            return false;
        }
    }
    return true;
}

/* Strict APK path validation:
 * - MUST start with "/data/local/tmp/" or "/run/blood-droid/"
 * - MUST end with ".apk"
 * - ONLY [A-Za-z0-9._/-]
 * - NO ".." anywhere
 * - NO leading '-'
 */
static bool validate_apk_path(const char *s) {
    static const char p1[] = "/data/local/tmp/";
    static const char p2[] = "/run/blood-droid/";
    if (!s || s[0] == '\0' || s[0] == '-') {
        return false;
    }
    size_t len = strlen(s);
    if (len >= MAX_APK_PATH_LEN || len < 5) {
        return false;
    }
    bool ok_prefix = (strncmp(s, p1, sizeof(p1) - 1) == 0 && len > sizeof(p1) - 1 + 4) ||
                     (strncmp(s, p2, sizeof(p2) - 1) == 0 && len > sizeof(p2) - 1 + 4);
    if (!ok_prefix) {
        return false;
    }
    if (strcmp(s + len - 4, ".apk") != 0) {
        return false;
    }
    if (strstr(s, "..") != NULL || strstr(s, "//") != NULL) {
        return false;
    }
    const char *slash = strrchr(s, '/');
    if (!slash || len - (size_t)(slash + 1 - s) <= 4) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(is_ascii_alnum(c) || c == '.' || c == '_' || c == '/' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* ---- Minimal safe JSON field parser ---- */

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static const char *parse_json_string(const char *p, char *out, size_t out_cap) {
    if (out && out_cap > 0) {
        out[0] = '\0';
    }
    p = skip_ws(p);
    if (*p != '"') {
        return NULL;
    }
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        unsigned char ch = (unsigned char)*p++;
        if (ch == '\\') {
            if (*p == '\0') {
                goto fail;
            }
            char esc = *p++;
            switch (esc) {
                case '"':  ch = '"';  break;
                case '\\': ch = '\\'; break;
                case '/':  ch = '/';  break;
                case 'b':  ch = '\b'; break;
                case 'f':  ch = '\f'; break;
                case 'n':  ch = '\n'; break;
                case 'r':  ch = '\r'; break;
                case 't':  ch = '\t'; break;
                case 'u': {
                    if (!p[0] || !p[1] || !p[2] || !p[3]) {
                        goto fail;
                    }
                    int h0 = hex_val(p[0]);
                    int h1 = hex_val(p[1]);
                    int h2 = hex_val(p[2]);
                    int h3 = hex_val(p[3]);
                    if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) {
                        goto fail;
                    }
                    unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    p += 4;
                    if (cp == 0) {
                        goto fail;
                    }
                    if (cp >= 0xd800 && cp <= 0xdfff) {
                        unsigned int low = 0;
                        if (cp <= 0xdbff && p[0] == '\\' && p[1] == 'u') {
                            for (int k = 2; k < 6; k++) {
                                int h = hex_val(p[k]);
                                if (h < 0) {
                                    goto fail;
                                }
                                low = (low << 4) | (unsigned int)h;
                            }
                        }
                        if (low >= 0xdc00 && low <= 0xdfff) {
                            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                            p += 6;
                        } else {
                            cp = 0xfffd; /* lone surrogate */
                        }
                    }
                    char utf[4];
                    size_t n = 0;
                    if (cp < 0x80) {
                        utf[n++] = (char)cp;
                    } else if (cp < 0x800) {
                        utf[n++] = (char)(0xc0 | (cp >> 6));
                        utf[n++] = (char)(0x80 | (cp & 0x3f));
                    } else if (cp < 0x10000) {
                        utf[n++] = (char)(0xe0 | (cp >> 12));
                        utf[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                        utf[n++] = (char)(0x80 | (cp & 0x3f));
                    } else {
                        utf[n++] = (char)(0xf0 | (cp >> 18));
                        utf[n++] = (char)(0x80 | ((cp >> 12) & 0x3f));
                        utf[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                        utf[n++] = (char)(0x80 | (cp & 0x3f));
                    }
                    if (out) {
                        if (i + n >= out_cap) {
                            goto fail;
                        }
                        memcpy(out + i, utf, n);
                        i += n;
                    }
                    continue;
                }
                default:
                    goto fail;
            }
        }
        if (out) {
            if (i + 1 >= out_cap) {
                goto fail;
            }
            out[i++] = (char)ch;
        }
    }
    if (*p != '"') {
        goto fail;
    }
    if (out && out_cap > 0) {
        out[i] = '\0';
    }
    return p + 1;

fail:
    if (out && out_cap > 0) {
        out[0] = '\0';
    }
    return NULL;
}

static const char *skip_json_value(const char *p) {
    p = skip_ws(p);
    if (*p == '"') {
        return parse_json_string(p, NULL, 0);
    }
    if (*p == '{' || *p == '[') {
        char open = *p++;
        char close = (open == '{') ? '}' : ']';
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = parse_json_string(p, NULL, 0);
                if (!p) return NULL;
            } else if (*p == open) {
                depth++;
                p++;
            } else if (*p == close) {
                depth--;
                p++;
            } else {
                p++;
            }
        }
        return (depth == 0) ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static const char *json_find_field(const char *obj, const char *target_key) {
    const char *p = skip_ws(obj);
    if (*p != '{') {
        return NULL;
    }
    p++;
    while (true) {
        p = skip_ws(p);
        if (*p == '}' || *p == '\0') {
            return NULL;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        char key[64];
        p = parse_json_string(p, key, sizeof(key));
        if (!p) {
            return NULL;
        }
        p = skip_ws(p);
        if (*p != ':') {
            return NULL;
        }
        p = skip_ws(p + 1);
        if (strcmp(key, target_key) == 0) {
            return p;
        }
        p = skip_json_value(p);
        if (!p) {
            return NULL;
        }
    }
}

static bool json_get_str(const char *obj, const char *key, char *out, size_t out_cap) {
    const char *v = json_find_field(obj, key);
    if (!v) {
        return false;
    }
    return parse_json_string(v, out, out_cap) != NULL;
}

static bool json_get_u64(const char *obj, const char *key, uint64_t *out) {
    const char *v = json_find_field(obj, key);
    if (!v || !isdigit((unsigned char)*v)) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long val = strtoull(v, &end, 10);
    if (errno != 0 || end == v) {
        return false;
    }
    *out = (uint64_t)val;
    return true;
}

static bool json_get_bool(const char *obj, const char *key, bool *out) {
    const char *v = json_find_field(obj, key);
    if (!v) {
        return false;
    }
    if (strncmp(v, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (strncmp(v, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool json_get_i32(const char *obj, const char *key, int32_t *out) {
    const char *v = json_find_field(obj, key);
    if (!v || (*v != '-' && !isdigit((unsigned char)*v))) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long long val = strtoll(v, &end, 10);
    if (errno != 0 || end == v || val < INT32_MIN || val > INT32_MAX) {
        return false;
    }
    if (*end != '\0' && *end != ',' && *end != '}' && !isspace((unsigned char)*end)) {
        return false;
    }
    *out = (int32_t)val;
    return true;
}

static bool validate_capture_path(const char *s) {
    static const char prefix[] = "/run/blood-droid/";
    size_t prefix_len = sizeof(prefix) - 1;
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t len = strlen(s);
    if (len > MAX_CAPTURE_PATH_LEN || len <= prefix_len + 4) {
        return false;
    }
    if (strncmp(s, prefix, prefix_len) != 0) {
        return false;
    }
    const char *base = s + prefix_len;
    size_t base_len = len - prefix_len;
    if (base_len <= 4 || base[0] == '-') {
        return false;
    }
    if (strcmp(base + base_len - 4, ".png") != 0) {
        return false;
    }
    if (strstr(base, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < base_len; i++) {
        unsigned char c = (unsigned char)base[i];
        if (c == '/') {
            return false;
        }
        if (!(is_ascii_alnum(c) || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* ---- Android helpers ---- */

static size_t load_test_apps(AppEntry *apps, size_t max_apps) {
    static const AppEntry fallback[] = {
        { "org.mozilla.firefox", "Firefox", ".App", 0xff7139u },
        { "com.termux", "Termux", ".app.TermuxActivity", 0x262626u },
        { "org.lineageos.jelly", "Browser", ".MainActivity", 0x3b82f6u },
    };
    size_t n = sizeof(fallback) / sizeof(fallback[0]);
    if (n > max_apps) {
        n = max_apps;
    }
    memcpy(apps, fallback, n * sizeof(AppEntry));
    return n;
}

static void set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

static void reap_children(void) {
    int status = 0;
    while (waitpid(-1, &status, WNOHANG) > 0) {
        /* reaped */
    }
}

static size_t parse_package_line(char *line, AppEntry *apps, size_t count, size_t max_apps) {
    if (count >= max_apps || strncmp(line, "package:", 8) != 0) {
        return count;
    }
    char *pkg = line + 8;
    size_t len = strlen(pkg);
    while (len > 0 && (pkg[len - 1] == '\n' || pkg[len - 1] == '\r')) {
        pkg[--len] = '\0';
    }
    if (!validate_package(pkg)) {
        return count;
    }
    AppEntry *e = &apps[count++];
    memset(e, 0, sizeof(*e));
    size_t pkg_len = strnlen(pkg, sizeof(e->pkg) - 1);
    memcpy(e->pkg, pkg, pkg_len);
    e->pkg[pkg_len] = '\0';
    const char *dot = strrchr(pkg, '.');
    const char *lbl = dot ? dot + 1 : pkg;
    size_t lbl_len = strnlen(lbl, sizeof(e->label) - 1);
    memcpy(e->label, lbl, lbl_len);
    e->label[lbl_len] = '\0';
    if (e->label[0]) {
        e->label[0] = (char)toupper((unsigned char)e->label[0]);
    }
    e->activity[0] = '\0';
    e->accent = 0x4f46e5u;
    return count;
}

static int run_cmd_capture_ex(char *const argv[], char *out, size_t out_cap, uint64_t timeout_ms,
                              bool *timed_out_out, unsigned flags, bool *truncated_out) {
    if (out && out_cap > 0) {
        out[0] = '\0';
    }
    if (timed_out_out) {
        *timed_out_out = false;
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }
    set_cloexec(pipefd[0]);
    set_cloexec(pipefd[1]);

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        if (flags & CAP_GROUP) {
            (void)setpgid(0, 0);
        }
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        if (pipefd[1] > STDERR_FILENO) {
            close(pipefd[1]);
        }
        if (argv[0][0] == '/') {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0 && devnull != STDIN_FILENO) {
                dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
            execve(argv[0], argv, environ);
        } else {
            execvp(argv[0], argv);
        }
        _exit(127);
    }

    if (flags & CAP_GROUP) {
        (void)setpgid(pid, pid);
    }
    close(pipefd[1]);
    int status = 0;
    bool reaped = false;
    bool truncated = false;
    size_t used = 0;
    char chunk[1024];
    uint64_t deadline_ms = monotonic_ms() + timeout_ms;
    bool timed_out = false;

    while (!g_stop) {
        uint64_t now = monotonic_ms();
        if (now >= deadline_ms) {
            timed_out = true;
            break;
        }
        uint64_t rem = deadline_ms - now;
        int wait_ms = (rem < 250ULL) ? (int)rem : 250;
        composer_watchdog_tick();
        /* A background child can hold the pipe open after the command exits. */
        if ((flags & CAP_GROUP) && !reaped && waitpid(pid, &status, WNOHANG) == pid) {
            reaped = true;
        }
        struct pollfd pfd;
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, reaped ? 0 : wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            if (reaped) {
                break;
            }
            continue;
        }
        ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        if (!out || out_cap < 2) {
            continue;
        }
        size_t len = (size_t)n;
        const char *src = chunk;
        for (size_t i = 0; i < len; i++) {
            if (chunk[i] == '\0') {
                chunk[i] = ' '; /* the output is handled as a C string */
            }
        }
        size_t room = out_cap - 1;
        if (len > room - used) {
            truncated = true;
            if (!(flags & CAP_TAIL)) {
                len = room - used;
            } else if (len >= room) {
                src += len - room;
                len = room;
                used = 0;
            } else {
                size_t drop = used + len - room;
                memmove(out, out + drop, used - drop);
                used -= drop;
            }
        }
        memcpy(out + used, src, len);
        used += len;
        out[used] = '\0';
    }
    close(pipefd[0]);
    if (truncated_out) {
        *truncated_out = truncated;
    }

    if (timed_out || g_stop) {
        if (flags & CAP_GROUP) {
            (void)kill(-pid, SIGKILL);
        }
        if (!reaped) {
            (void)kill(pid, SIGKILL);
        }
    }
    if (timed_out_out) {
        *timed_out_out = timed_out;
    }

    bool killed = (timed_out || g_stop);
    uint64_t reap_deadline = monotonic_ms() + 1000ULL;
    while (!reaped) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = true;
            break;
        }
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (monotonic_ms() >= reap_deadline) {
            if (!killed) {
                (void)kill(pid, SIGKILL);
                killed = true;
                reap_deadline = monotonic_ms() + 500ULL;
                continue;
            }
            break;
        }
        struct timespec ts = { 0, 10000000L }; /* 10ms */
        nanosleep(&ts, NULL);
    }
    if (timed_out) {
        return -2;
    }
    if (!reaped || g_stop) {
        return -1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

static int run_cmd_capture(char *const argv[], char *out, size_t out_cap, uint64_t timeout_ms,
                           bool *timed_out_out) {
    return run_cmd_capture_ex(argv, out, out_cap, timeout_ms, timed_out_out, 0, NULL);
}

static bool android_boot_completed(void) {
    char out[32];
    char *argv[] = { GETPROP_BIN, "sys.boot_completed", NULL };
    bool timed_out = false;
    int rc = run_cmd_capture(argv, out, sizeof(out), POLICY_CMD_TIMEOUT_MS, &timed_out);
    return rc == 0 && out[0] == '1' && (out[1] == '\0' || out[1] == '\n' || out[1] == '\r');
}

/* True when `out` filled its buffer; drops the partial last line and logs it. */
static bool listing_truncated(char *out, size_t cap) {
    if (strlen(out) < cap - 1) {
        return false;
    }
    char *nl = strrchr(out, '\n');
    *(nl ? nl + 1 : out) = '\0';
    fprintf(stderr, "[blood-droid-bridge] package list over %zu bytes; truncated\n", cap);
    return true;
}

typedef struct {
    AppEntry *v;
    size_t n;
    size_t cap;
} AppList;

typedef struct {
    char (*v)[MAX_PKG_LEN];
    size_t n;
    size_t cap;
} PkgList;

/* Doubles `v` up to MAX_APPS entries; NULL (v untouched) at the cap or OOM. */
static void *grow(void *v, size_t *cap, size_t item) {
    if (*cap >= MAX_APPS) {
        return NULL;
    }
    size_t next = *cap ? *cap * 2 : 64;
    if (next > MAX_APPS) {
        next = MAX_APPS;
    }
    void *p = realloc(v, next * item);
    if (p) {
        *cap = next;
    }
    return p;
}

static bool pkg_push(PkgList *l, const char *pkg) {
    if (l->n == l->cap) {
        void *p = grow(l->v, &l->cap, sizeof(*l->v));
        if (!p) {
            return false;
        }
        l->v = p;
    }
    memcpy(l->v[l->n++], pkg, strlen(pkg) + 1);
    return true;
}

/* Fills apps with the real third-party packages; false when pm cannot answer. */
static bool scan_installed_apps(AppList *apps) {
    char *out = (char *)malloc(PKG_LIST_BYTES);
    if (!out) {
        return false;
    }
    char *argv[] = { CMD_BIN, "package", "list", "packages", "-3", NULL };
    bool timed_out = false;
    if (run_cmd_capture(argv, out, PKG_LIST_BYTES, 5000ULL, &timed_out) != 0) {
        free(out);
        return false;
    }
    (void)listing_truncated(out, PKG_LIST_BYTES);
    apps->n = 0;
    char *line = out;
    while (*line) {
        if (apps->n == apps->cap) {
            void *p = grow(apps->v, &apps->cap, sizeof(*apps->v));
            if (!p) {
                fprintf(stderr, "[blood-droid-bridge] app list truncated at %zu packages\n", apps->n);
                break;
            }
            apps->v = p;
        }
        char *nl = strchr(line, '\n');
        char *next = nl ? nl + 1 : line + strlen(line);
        if (nl) {
            *nl = '\0';
        }
        apps->n = parse_package_line(line, apps->v, apps->n, apps->cap);
        line = next;
    }
    free(out);
    return true;
}

/* ---- Firewall policy enforcement ---- */

typedef struct {
    uint64_t deadline_ms;
    char error[160];
} PolicyRun;

static void policy_fail(PolicyRun *run, const char *what, const char *detail) {
    fprintf(stderr, "[blood-droid-bridge] policy: %s %s failed\n", what, detail);
    if (run->error[0] == '\0') {
        snprintf(run->error, sizeof(run->error), "%s %s failed", what, detail);
    }
}

/* Runs one `cmd` invocation within the overall policy deadline. */
static int policy_cmd(PolicyRun *run, char *const argv[], char *out, size_t out_cap) {
    char scratch[256];
    if (!out) {
        out = scratch;
        out_cap = sizeof(scratch);
    }
    out[0] = '\0';
    uint64_t now = monotonic_ms();
    if (now >= run->deadline_ms) {
        policy_fail(run, "policy", "deadline");
        return -2;
    }
    uint64_t budget = run->deadline_ms - now;
    if (budget > POLICY_CMD_TIMEOUT_MS) {
        budget = POLICY_CMD_TIMEOUT_MS;
    }
    bool timed_out = false;
    return run_cmd_capture(argv, out, out_cap, budget, &timed_out);
}

/* Fills pkgs with installed third-party packages. */
static void list_third_party(PolicyRun *run, PkgList *pkgs) {
    pkgs->n = 0;
    char *out = (char *)malloc(PKG_LIST_BYTES);
    if (!out) {
        policy_fail(run, "package", "list");
        return;
    }
    char *argv[] = { CMD_BIN, "package", "list", "packages", "-3", NULL };
    if (policy_cmd(run, argv, out, PKG_LIST_BYTES) != 0 || listing_truncated(out, PKG_LIST_BYTES)) {
        policy_fail(run, "package", "list");
    }
    char *line = out;
    while (*line) {
        char *nl = strchr(line, '\n');
        char *next = nl ? nl + 1 : line + strlen(line);
        if (nl) {
            *nl = '\0';
        }
        line[strcspn(line, "\r")] = '\0';
        if (strncmp(line, "package:", 8) == 0 && validate_package(line + 8) && !pkg_push(pkgs, line + 8)) {
            policy_fail(run, "package", "list truncated at cap; enforcement");
            break;
        }
        line = next;
    }
    free(out);
}

/* One entry per policy field; its index is the field's bit in a policy mask. */
static const struct {
    size_t field;
    char *ops[2];
    char *perms[3];
} g_rules[] = {
    { offsetof(struct bridge_policy, camera), { "CAMERA" },
      { "android.permission.CAMERA" } },
    { offsetof(struct bridge_policy, mic), { "RECORD_AUDIO" },
      { "android.permission.RECORD_AUDIO" } },
    { offsetof(struct bridge_policy, gps), { "COARSE_LOCATION", "FINE_LOCATION" },
      { "android.permission.ACCESS_COARSE_LOCATION", "android.permission.ACCESS_FINE_LOCATION",
        "android.permission.ACCESS_BACKGROUND_LOCATION" } },
    { offsetof(struct bridge_policy, contacts), { "READ_CONTACTS", "WRITE_CONTACTS" },
      { "android.permission.READ_CONTACTS", "android.permission.WRITE_CONTACTS",
        "android.permission.GET_ACCOUNTS" } },
    { offsetof(struct bridge_policy, clipboard), { "READ_CLIPBOARD", "WRITE_CLIPBOARD" },
      { NULL } },
    { offsetof(struct bridge_policy, notifications), { "POST_NOTIFICATION" },
      { "android.permission.POST_NOTIFICATIONS" } },
};
#define RULE_COUNT (sizeof(g_rules) / sizeof(g_rules[0]))

static bool rule_allowed(size_t r) {
    int value = 0;
    memcpy(&value, (const char *)&g_policy + g_rules[r].field, sizeof(value));
    return value != 0;
}

/* What has been applied successfully: bit r of `mask` is only meaningful when
 * bit r of `valid` is set. A failed command leaves its valid bit clear. */
typedef struct {
    unsigned mask;
    unsigned valid;
} Applied;

typedef struct {
    char pkg[MAX_PKG_LEN]; /* empty = free slot */
    Applied applied;
} PolicyCacheEntry;

static PolicyCacheEntry *g_cache;
static size_t g_cache_len;
static size_t g_cache_cap;
static Applied g_global;

static bool applied_matches(const Applied *a, size_t r, bool allowed) {
    unsigned bit = 1u << r;
    return (a->valid & bit) != 0 && ((a->mask & bit) != 0) == allowed;
}

static void applied_record(Applied *a, size_t r, bool allowed) {
    unsigned bit = 1u << r;
    a->valid |= bit;
    a->mask = allowed ? (a->mask | bit) : (a->mask & ~bit);
}

static PolicyCacheEntry *cache_find(const char *pkg) {
    for (size_t i = 0; i < g_cache_len; i++) {
        if (g_cache[i].pkg[0] && strcmp(g_cache[i].pkg, pkg) == 0) {
            return &g_cache[i];
        }
    }
    return NULL;
}

/* Returns NULL when the table is full; the caller then applies uncached. */
static PolicyCacheEntry *cache_add(const char *pkg) {
    size_t i = 0;
    while (i < g_cache_len && g_cache[i].pkg[0]) {
        i++;
    }
    if (i == g_cache_len) {
        if (g_cache_len == g_cache_cap) {
            void *p = grow(g_cache, &g_cache_cap, sizeof(*g_cache));
            if (!p) {
                return NULL;
            }
            g_cache = p;
        }
        g_cache_len++;
    }
    memset(&g_cache[i], 0, sizeof(g_cache[i]));
    memcpy(g_cache[i].pkg, pkg, strlen(pkg) + 1);
    return &g_cache[i];
}

static void cache_forget(const char *pkg) {
    PolicyCacheEntry *e = cache_find(pkg);
    if (e) {
        e->pkg[0] = '\0';
    }
}

static void cache_clear(void) {
    g_cache_len = 0;
}

static bool list_has(const PkgList *l, const char *pkg) {
    for (size_t i = 0; i < l->n; i++) {
        if (strcmp(l->v[i], pkg) == 0) {
            return true;
        }
    }
    return false;
}

/* A failed deny is an enforcement failure; a failed allow only leaves less access. */
static bool apply_op(PolicyRun *run, char *pkg, char *op, bool allowed) {
    char *argv[] = { CMD_BIN, "appops", "set", "--uid", pkg, op, allowed ? "allow" : "ignore", NULL };
    int rc = policy_cmd(run, argv, NULL, 0);
    if (rc < 0 || (rc != 0 && !allowed)) {
        policy_fail(run, "appops", op);
    }
    return rc == 0;
}

/* Non-zero exit is normal only when there is nothing to revoke. */
static bool revoke_perm(PolicyRun *run, char *pkg, char *perm) {
    char *argv[] = { CMD_BIN, "package", "revoke", pkg, perm, NULL };
    char out[1024];
    int rc = policy_cmd(run, argv, out, sizeof(out));
    if (rc == 0 || (rc > 0 && (strstr(out, "has not requested") || strstr(out, "Unknown permission") ||
                               strstr(out, "not a changeable")))) {
        return true;
    }
    policy_fail(run, "revoke", perm);
    return false;
}

/* Applies only the rules that are not already recorded as applied. */
static void apply_policy_for_package(PolicyRun *run, char *pkg) {
    PolicyCacheEntry *e = cache_find(pkg);
    if (!e) {
        e = cache_add(pkg);
    }
    for (size_t r = 0; r < RULE_COUNT; r++) {
        bool allowed = rule_allowed(r);
        if (e && applied_matches(&e->applied, r, allowed)) {
            continue;
        }
        if (e) {
            e->applied.valid &= ~(1u << r);
        }
        bool ok = true;
        for (size_t i = 0; i < 2 && g_rules[r].ops[i]; i++) {
            ok = apply_op(run, pkg, g_rules[r].ops[i], allowed) && ok;
        }
        for (size_t i = 0; !allowed && i < 3 && g_rules[r].perms[i]; i++) {
            ok = revoke_perm(run, pkg, g_rules[r].perms[i]) && ok;
        }
        if (e && ok) {
            applied_record(&e->applied, r, allowed);
        }
    }
}

/* Mode reported for `op` in `appops get` output, or NULL when not listed. */
static const char *appops_mode(const char *out, const char *op) {
    size_t n = strlen(op);
    for (const char *line = out; line && *line; line = strchr(line, '\n')) {
        while (*line == '\n' || *line == ' ') {
            line++;
        }
        if (strncmp(line, "Uid mode: ", 10) == 0) {
            line += 10;
        }
        if (strncmp(line, op, n) == 0 && line[n] == ':' && line[n + 1] == ' ') {
            return line + n + 2;
        }
    }
    return NULL;
}

static bool mode_denied(const char *mode) {
    return strncmp(mode, "ignore", 6) == 0 || strncmp(mode, "deny", 4) == 0;
}

/*
 * One `appops get` for a cached package: forgets every denied rule whose op is
 * no longer reported as denied, so it is applied again. All ops default to
 * allow, so a missing op is drift. Android files FINE_LOCATION under
 * COARSE_LOCATION, so it may be absent.
 */
static void forget_drifted(PolicyRun *run, PolicyCacheEntry *e) {
    bool need = false;
    for (size_t r = 0; r < RULE_COUNT; r++) {
        need = need || (!rule_allowed(r) && applied_matches(&e->applied, r, false));
    }
    if (!need) {
        return;
    }
    char out[4096];
    char *argv[] = { CMD_BIN, "appops", "get", "--uid", e->pkg, NULL };
    if (policy_cmd(run, argv, out, sizeof(out)) != 0) {
        e->applied.valid = 0;
        return;
    }
    for (size_t r = 0; r < RULE_COUNT; r++) {
        if (rule_allowed(r)) {
            continue;
        }
        for (size_t i = 0; i < 2 && g_rules[r].ops[i]; i++) {
            const char *mode = appops_mode(out, g_rules[r].ops[i]);
            bool optional = strcmp(g_rules[r].ops[i], "FINE_LOCATION") == 0;
            if (mode ? !mode_denied(mode) : !optional) {
                e->applied.valid &= ~(1u << r);
            }
        }
    }
}

/*
 * Single-package query for an uncached package: system packages are never
 * touched, and only `-3` leaves out updated system apps (they live in /data
 * too). The filter matches substrings, so the line must be exact. A failed or
 * truncated query fails closed.
 */
static bool is_third_party(PolicyRun *run, char *pkg) {
    char out[4096];
    char *argv[] = { CMD_BIN, "package", "list", "packages", "-3", pkg, NULL };
    if (policy_cmd(run, argv, out, sizeof(out)) != 0 || strlen(out) >= sizeof(out) - 1) {
        policy_fail(run, "package", "list");
        return false;
    }
    size_t n = strlen(pkg);
    for (const char *line = out; line; line = strchr(line, '\n')) {
        line += *line == '\n';
        if (strncmp(line, "package:", 8) == 0 && strncmp(line + 8, pkg, n) == 0 &&
            (line[8 + n] == '\0' || line[8 + n] == '\r' || line[8 + n] == '\n')) {
            return true;
        }
    }
    return false;
}

/*
 * True when `dumpsys sensor_privacy` shows `sensor` (1 microphone, 2 camera) in
 * the wanted state. Each entry is `sensor=N` followed by `state_type=S`, with
 * 1 = blocked and 2 = open; a sensor without an entry was never toggled: open.
 */
static bool sensor_privacy_shows(PolicyRun *run, int sensor, bool allowed) {
    static char out[16384];
    char *argv[] = { "/system/bin/dumpsys", "sensor_privacy", NULL };
    if (policy_cmd(run, argv, out, sizeof(out)) != 0 || strlen(out) >= sizeof(out) - 1 ||
        !strstr(out, "sensor_privacy") || strstr(out, "Can't find service")) {
        return false;
    }
    bool found = false;
    bool blocked = false;
    int current = 0;
    for (const char *p = out; *p; p++) {
        if (strncmp(p, "sensor=", 7) == 0) {
            current = atoi(p + 7);
        } else if (current == sensor && strncmp(p, "state_type=", 11) == 0) {
            found = true;
            blocked = blocked || atoi(p + 11) == 1;
        }
    }
    return allowed ? !blocked : (found && blocked);
}

/*
 * Runs only when the value changed or has never been applied successfully.
 * `cmd` can exit 0 before the service has registered its sensors, so nothing is
 * cached until Android has booted and, for sensors, dumpsys agrees.
 */
static void apply_global_toggle(PolicyRun *run, char *const argv[], size_t r, const char *what,
                                int sensor, bool booted) {
    bool allowed = rule_allowed(r);
    if (applied_matches(&g_global, r, allowed)) {
        return;
    }
    g_global.valid &= ~(1u << r);
    char out[1024]; /* stdout and stderr */
    int rc = policy_cmd(run, argv, out, sizeof(out));
    bool ok = rc == 0 && !strstr(out, "Can't find service") && !strstr(out, "Error") &&
              !strstr(out, "Exception");
    if (!booted) {
        policy_fail(run, "toggle", "pending boot");
        return;
    }
    if (ok && sensor != 0) {
        ok = sensor_privacy_shows(run, sensor, allowed);
        for (int i = 1; !ok && i < VERIFY_TRIES && !g_stop; i++) {
            sleep_ms(50);
            ok = sensor_privacy_shows(run, sensor, allowed);
        }
    }
    if (rc < 0 || (!ok && !allowed)) {
        policy_fail(run, "toggle", what);
    }
    if (ok) {
        applied_record(&g_global, r, allowed);
    }
}

static bool global_converged(void) {
    return applied_matches(&g_global, 0, rule_allowed(0)) &&
           applied_matches(&g_global, 1, rule_allowed(1)) &&
           applied_matches(&g_global, 2, rule_allowed(2));
}

static void apply_global_policy(PolicyRun *run) {
    if (global_converged()) {
        return;
    }
    bool booted = android_boot_completed();
    char *camera[] = { CMD_BIN, "sensor_privacy", g_policy.camera ? "disable" : "enable",
                       "0", "camera", NULL };
    char *mic[] = { CMD_BIN, "sensor_privacy", g_policy.mic ? "disable" : "enable",
                    "0", "microphone", NULL };
    char *gps[] = { CMD_BIN, "location", "set-location-enabled", g_policy.gps ? "true" : "false",
                    "--user", "0", NULL };
    /* Indexes into g_rules, then the dumpsys sensor id. */
    apply_global_toggle(run, camera, 0, "camera", 2, booted);
    apply_global_toggle(run, mic, 1, "microphone", 1, booted);
    apply_global_toggle(run, gps, 2, "location", 0, booted);
}

static void policy_begin(PolicyRun *run) {
    run->deadline_ms = monotonic_ms() + POLICY_TOTAL_TIMEOUT_MS;
    run->error[0] = '\0';
}

/*
 * Retries the global toggles not yet applied, on install and launch, when
 * system_server is more likely to be up than at policy_sync. A failure is only
 * logged: the per-package rules still decide whether an app may start.
 */
static void retry_global_policy(void) {
    PolicyRun run;
    policy_begin(&run);
    apply_global_policy(&run);
}

/*
 * Applies the stored policy. With `only` set (launch), just that package, with
 * no package listing; otherwise the global toggles and every third-party
 * package. Only differences from what is already applied run.
 */
static bool enforce_policy(const char *only, char *err, size_t err_cap) {
    PolicyRun run;
    policy_begin(&run);
    if (only) {
        char pkg[MAX_PKG_LEN];
        if (!validate_package(only)) {
            return false;
        }
        memcpy(pkg, only, strlen(only) + 1);
        retry_global_policy();
        PolicyCacheEntry *e = cache_find(pkg);
        if (e) {
            forget_drifted(&run, e);
            apply_policy_for_package(&run, pkg);
        } else if (is_third_party(&run, pkg)) {
            apply_policy_for_package(&run, pkg);
        }
    } else {
        apply_global_policy(&run);
        static PkgList pkgs;
        list_third_party(&run, &pkgs);
        /* Forget uninstalled packages so their slots are reused. */
        for (size_t i = 0; run.error[0] == '\0' && i < g_cache_len; i++) {
            if (g_cache[i].pkg[0] && !list_has(&pkgs, g_cache[i].pkg)) {
                g_cache[i].pkg[0] = '\0';
            }
        }
        for (size_t i = 0; i < pkgs.n && !g_stop; i++) {
            apply_policy_for_package(&run, pkgs.v[i]);
        }
    }
    if (err && err_cap > 0) {
        snprintf(err, err_cap, "%s", run.error);
    }
    return run.error[0] == '\0';
}

/* Outcome of one host command; sent as cmd_reply when req_id > 0. */
typedef struct {
    bool ok;
    bool keep_tail; /* truncate output from the front */
    char *output;   /* owned, may be NULL */
    char error[256];
} CmdResult;

static void cmd_fail(CmdResult *res, const char *fmt, const char *detail) {
    res->ok = false;
    snprintf(res->error, sizeof(res->error), fmt, detail);
    fprintf(stderr, "[blood-droid-bridge] command failed: %s\n", res->error);
}

/* `am`/`input`/`pm` can exit 0 and only print the error. Only line starts are
 * matched: the echoed intent contains the caller's URI. */
static bool output_reports_error(const char *out) {
    static const char *const marks[] = { "Error", "Exception", "Security exception", "java.lang.",
                                         "Failure", "Can't find service" };
    for (const char *line = out; line; line = strchr(line, '\n')) {
        line += *line == '\n';
        for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
            if (strncmp(line, marks[i], strlen(marks[i])) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* Runs argv and records a failed exit, timeout or printed error. */
static bool cmd_run(CmdResult *res, char *const argv[], uint64_t timeout_ms, const char *what) {
    char out[2048];
    bool timed_out = false;
    int rc = run_cmd_capture(argv, out, sizeof(out), timeout_ms, &timed_out);
    if (timed_out) {
        cmd_fail(res, "%s timed out", what);
    } else if (rc != 0 || output_reports_error(out)) {
        if (out[0]) {
            cmd_fail(res, "%s", out);
        } else {
            cmd_fail(res, "%s failed", what);
        }
    } else {
        res->ok = true;
    }
    return res->ok;
}

static void do_launch(CmdResult *res, bool test_mode, const char *pkg, const char *activity, const char *uri) {
    if (!validate_package(pkg)) {
        cmd_fail(res, "%s", "invalid package_id");
        return;
    }
    if (!validate_activity(activity)) {
        cmd_fail(res, "%s", "invalid activity");
        return;
    }
    if (!validate_uri(uri)) {
        cmd_fail(res, "%s", "invalid uri");
        return;
    }

    if (test_mode) {
        fprintf(stderr, "[blood-droid-bridge] test-mode launch pkg=%s activity=%s uri=%s\n",
                pkg, activity[0] ? activity : "-", uri[0] ? uri : "-");
        res->ok = true;
        return;
    }

    char component[MAX_PKG_LEN + MAX_ACTIVITY_LEN + 2];
    char *argv[13];
    int argc = 0;
    argv[argc++] = CMD_BIN;
    argv[argc++] = "activity";
    argv[argc++] = "start";
    if (activity[0] != '\0') {
        snprintf(component, sizeof(component), "%s/%s", pkg, activity);
        argv[argc++] = "-n";
        argv[argc++] = component;
        if (uri[0] != '\0') {
            argv[argc++] = "-a";
            argv[argc++] = "android.intent.action.VIEW";
            argv[argc++] = "-d";
            argv[argc++] = (char *)uri;
        }
    } else if (uri[0] != '\0') {
        argv[argc++] = "-a";
        argv[argc++] = "android.intent.action.VIEW";
        argv[argc++] = "-d";
        argv[argc++] = (char *)uri;
        argv[argc++] = "-p";
        argv[argc++] = (char *)pkg;
    } else {
        argv[argc++] = "-a";
        argv[argc++] = "android.intent.action.MAIN";
        argv[argc++] = "-c";
        argv[argc++] = "android.intent.category.LAUNCHER";
        argv[argc++] = "-p";
        argv[argc++] = (char *)pkg;
    }
    argv[argc] = NULL;

    /* Fail closed: never start an app the policy could not be applied to. */
    char err[160] = "";
    if (g_policy.ever_restricted && !enforce_policy(pkg, err, sizeof(err))) {
        cmd_fail(res, "denied by policy: %s", err[0] ? err : "not enforced");
        return;
    }

    (void)cmd_run(res, argv, ACTIVITY_TIMEOUT_MS, "am start");
}

static void do_force_stop(CmdResult *res, bool test_mode, const char *pkg) {
    if (!validate_package(pkg)) {
        cmd_fail(res, "%s", "invalid package_id");
        return;
    }
    if (test_mode) {
        fprintf(stderr, "[blood-droid-bridge] test-mode force_stop pkg=%s\n", pkg);
        res->ok = true;
        return;
    }
    char *argv[] = { CMD_BIN, "activity", "force-stop", (char *)pkg, NULL };
    (void)cmd_run(res, argv, ACTIVITY_TIMEOUT_MS, "am force-stop");
}

/* uninstall_pkg and clear_data. */
static void do_package_op(CmdResult *res, bool test_mode, const char *pkg, bool uninstall) {
    if (!validate_package(pkg)) {
        cmd_fail(res, "%s", "invalid package_id");
        return;
    }
    if (test_mode) {
        res->ok = true;
        return;
    }
    char *argv[] = { CMD_BIN, "package", uninstall ? "uninstall" : "clear", (char *)pkg, NULL };
    bool ok = cmd_run(res, argv, uninstall ? UNINSTALL_TIMEOUT_MS : CLEAR_TIMEOUT_MS,
                      uninstall ? "pm uninstall" : "pm clear");
    /* Clearing resets grants, and a timed-out uninstall may have happened. */
    cache_forget(pkg);
    if (ok && !uninstall && g_policy.ever_restricted && !enforce_policy(pkg, NULL, 0)) {
        cmd_fail(res, "%s", "data cleared, but policy could not be re-applied");
    }
}

/* Runs `input ...` as `cmd input ...`; the `input` shell wrapper is used only
 * where there is no `cmd` binary at all. `args` is `input <verb> ... NULL`. */
static void run_input(CmdResult *res, char *const args[], uint64_t timeout_ms) {
    char *argv[10] = { CMD_BIN };
    size_t n = 1;
    for (size_t i = 0; args[i] && n + 1 < sizeof(argv) / sizeof(argv[0]); i++) {
        argv[n++] = args[i];
    }
    argv[n] = NULL;
    if (access(CMD_BIN, F_OK) != 0 && errno == ENOENT) {
        argv[1] = "/system/bin/input";
        (void)cmd_run(res, argv + 1, timeout_ms, "input");
        return;
    }
    (void)cmd_run(res, argv, timeout_ms, "input");
}

static bool get_coord(const char *msg, const char *key, char out[16]) {
    int32_t v = 0;
    if (!json_get_i32(msg, key, &v) || v < 0 || v > 8192) {
        return false;
    }
    snprintf(out, 16, "%d", (int)v);
    return true;
}

static void do_input(CmdResult *res, bool test_mode, const char *msg) {
    char kind[32];
    char x1[16], y1[16], x2[16], y2[16], num[24];
    if (!json_get_str(msg, "kind", kind, sizeof(kind))) {
        cmd_fail(res, "%s", "missing input kind");
    } else if (strcmp(kind, "tap") == 0) {
        if (!get_coord(msg, "x1", x1) || !get_coord(msg, "y1", y1)) {
            cmd_fail(res, "%s", "invalid coordinates");
            return;
        }
        char *argv[] = { "input", "tap", x1, y1, NULL };
        if (!test_mode) {
            run_input(res, argv, INPUT_TIMEOUT_MS);
        }
        res->ok = test_mode || res->ok;
    } else if (strcmp(kind, "swipe") == 0) {
        if (!get_coord(msg, "x1", x1) || !get_coord(msg, "y1", y1) ||
            !get_coord(msg, "x2", x2) || !get_coord(msg, "y2", y2)) {
            cmd_fail(res, "%s", "invalid coordinates");
            return;
        }
        uint64_t duration = 0;
        if (!json_get_u64(msg, "duration_ms", &duration) || duration == 0) {
            duration = 200;
        }
        duration = duration < 10 ? 10 : duration > 5000 ? 5000 : duration;
        snprintf(num, sizeof(num), "%llu", (unsigned long long)duration);
        char *argv[] = { "input", "swipe", x1, y1, x2, y2, num, NULL };
        if (!test_mode) {
            run_input(res, argv, INPUT_TIMEOUT_MS + duration);
        }
        res->ok = test_mode || res->ok;
    } else if (strcmp(kind, "key") == 0) {
        uint64_t keycode = 0;
        if (!json_get_u64(msg, "keycode", &keycode) || keycode < 1 || keycode > 1000) {
            cmd_fail(res, "%s", "invalid keycode");
            return;
        }
        snprintf(num, sizeof(num), "%llu", (unsigned long long)keycode);
        char *argv[] = { "input", "keyevent", num, NULL };
        if (!test_mode) {
            run_input(res, argv, INPUT_TIMEOUT_MS);
        }
        res->ok = test_mode || res->ok;
    } else if (strcmp(kind, "text") == 0 || strcmp(kind, "type") == 0) {
        char text[MAX_INPUT_TEXT_LEN + 1];
        if (!json_get_str(msg, "text", text, sizeof(text)) || text[0] == '\0') {
            cmd_fail(res, "%s", "text must be 1 to 256 bytes");
            return;
        }
        char safe[MAX_INPUT_TEXT_LEN * 2 + 1];
        size_t j = 0;
        for (size_t i = 0; text[i]; i++) {
            unsigned char c = (unsigned char)text[i];
            if (c == ' ') {
                safe[j++] = '%';
                safe[j++] = 's';
            } else if (c >= 0x21 && c <= 0x7e) {
                safe[j++] = (char)c;
            } else {
                cmd_fail(res, "%s", "text supports printable ASCII only (no newlines)");
                return;
            }
        }
        safe[j] = '\0';
        char *argv[] = { "input", "text", safe, NULL };
        if (!test_mode) {
            run_input(res, argv, INPUT_TIMEOUT_MS);
        }
        res->ok = test_mode || res->ok;
    } else {
        cmd_fail(res, "%s", "unknown input kind");
    }
}

static void do_shell(CmdResult *res, bool test_mode, const char *msg) {
    size_t cap = strlen(msg) + 1; /* decoding never grows a string */
    char *command = (char *)malloc(cap);
    res->output = (char *)calloc(1, MAX_SHELL_OUTPUT + 1);
    res->keep_tail = true;
    if (!command || !res->output) {
        cmd_fail(res, "%s", "out of memory");
    } else if (!json_get_str(msg, "command", command, cap) || command[0] == '\0') {
        cmd_fail(res, "%s", "empty or invalid command");
    } else if (test_mode) {
        cmd_fail(res, "%s", "test-mode");
    } else {
        uint64_t timeout = 0;
        if (!json_get_u64(msg, "timeout_ms", &timeout) || timeout == 0) {
            timeout = 10000;
        }
        timeout = timeout < 100 ? 100 : timeout > 30000 ? 30000 : timeout;
        char *argv[] = { SH_BIN, "-c", command, NULL };
        bool timed_out = false;
        int rc = run_cmd_capture_ex(argv, res->output, MAX_SHELL_OUTPUT + 1, timeout, &timed_out,
                                    CAP_TAIL | CAP_GROUP, NULL);
        char num[24];
        if (timed_out) {
            snprintf(num, sizeof(num), "%llu", (unsigned long long)timeout);
            cmd_fail(res, "timed out after %s ms", num);
        } else if (rc != 0) {
            snprintf(num, sizeof(num), "%d", rc);
            cmd_fail(res, rc < 0 ? "terminated abnormally (%s)" : "exit status %s", num);
        } else {
            res->ok = true;
        }
    }
    free(command);
}

static void do_ui_dump(CmdResult *res, bool test_mode) {
    if (test_mode) {
        cmd_fail(res, "%s", "test-mode");
        return;
    }
    res->output = (char *)calloc(1, MAX_UIDUMP_BYTES + 1);
    if (!res->output) {
        cmd_fail(res, "%s", "out of memory");
        return;
    }
    (void)unlink(UIDUMP_PATH); /* never return a stale dump */
    char *argv[] = { UIAUTOMATOR_BIN, "dump", UIDUMP_PATH, NULL };
    if (cmd_run(res, argv, UIDUMP_TIMEOUT_MS, "uiautomator dump")) {
        int fd = open(UIDUMP_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        struct stat st;
        size_t used = 0;
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            while (used < MAX_UIDUMP_BYTES) {
                ssize_t n = read(fd, res->output + used, MAX_UIDUMP_BYTES - used);
                if (n < 0 && errno == EINTR && !g_stop) {
                    continue;
                }
                if (n <= 0) {
                    break;
                }
                used += (size_t)n;
            }
            if (st.st_size > MAX_UIDUMP_BYTES) {
                snprintf(res->error, sizeof(res->error), "ui dump truncated");
            }
        }
        if (fd >= 0) {
            close(fd);
        }
        if (used == 0) {
            cmd_fail(res, "%s", "uiautomator produced no dump");
        }
    }
    (void)unlink(UIDUMP_PATH);
}

/* ---- Protocol encoders ---- */

static int send_app_list(int fd, const AppEntry *apps, size_t count) {
    StrBuf sb;
    StrBuf item;
    sb_init(&sb, 512);
    sb_push_str(&sb, "{\"t\":\"apps\",\"items\":[");
    for (size_t i = 0; i < count; i++) {
        sb_init(&item, 256);
        if (i > 0) {
            sb_push_char(&item, ',');
        }
        sb_push_str(&item, "{\"pkg\":");
        sb_push_json_str(&item, apps[i].pkg);
        sb_push_str(&item, ",\"label\":");
        sb_push_json_str(&item, apps[i].label);
        sb_push_str(&item, ",\"activity\":");
        sb_push_json_str(&item, apps[i].activity);
        sb_push_str(&item, ",\"accent\":");
        sb_push_u64(&item, (uint64_t)apps[i].accent);
        sb_push_char(&item, '}');
        if (item.overflow || sb.len + item.len + 3 > MAX_REPLY_BYTES) {
            sb_free(&item);
            fprintf(stderr, "[blood-droid-bridge] app list over %d bytes; sending %zu of %zu\n",
                    MAX_LINE_BYTES, i, count);
            break;
        }
        if (sb_reserve(&sb, item.len)) {
            memcpy(sb.data + sb.len, item.data, item.len);
            sb.len += item.len;
            sb.data[sb.len] = '\0';
        }
        sb_free(&item);
    }
    sb_push_str(&sb, "]}");
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

static int send_ping(int fd, uint64_t seq) {
    StrBuf sb;
    sb_init(&sb, 64);
    sb_push_str(&sb, "{\"t\":\"ping\",\"seq\":");
    sb_push_u64(&sb, seq);
    sb_push_char(&sb, '}');
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

static int send_pong(int fd, uint64_t seq) {
    StrBuf sb;
    sb_init(&sb, 64);
    sb_push_str(&sb, "{\"t\":\"pong\",\"seq\":");
    sb_push_u64(&sb, seq);
    sb_push_char(&sb, '}');
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

/* `"req_id":N,` only for requests that carried one (legacy hosts do not). */
static void sb_push_req_id(StrBuf *sb, uint64_t req_id) {
    if (req_id > 0) {
        sb_push_str(sb, "\"req_id\":");
        sb_push_u64(sb, req_id);
        sb_push_char(sb, ',');
    }
}

static int send_install_reply(int fd, uint64_t req_id, bool ok, const char *pkg, const char *err) {
    StrBuf sb;
    sb_init(&sb, 256);
    sb_push_str(&sb, "{\"t\":\"install_reply\",");
    sb_push_req_id(&sb, req_id);
    sb_push_str(&sb, "\"ok\":");
    sb_push_str(&sb, ok ? "true" : "false");
    sb_push_str(&sb, ",\"pkg\":");
    sb_push_json_str(&sb, pkg ? pkg : "");
    sb_push_str(&sb, ",\"package\":");
    sb_push_json_str(&sb, pkg ? pkg : "");
    sb_push_str(&sb, ",\"error\":");
    sb_push_json_str(&sb, err ? err : "");
    sb_push_char(&sb, '}');
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

static int send_logcat_reply(int fd, uint64_t req_id, const char *text) {
    StrBuf sb;
    sb_init(&sb, 512);
    sb_push_str(&sb, "{\"t\":\"logcat_reply\",");
    sb_push_req_id(&sb, req_id);
    sb_push_str(&sb, "\"text\":");
    /* One byte for the closing '}'. */
    sb_push_json_str_tail(&sb, text, MAX_REPLY_BYTES - 1);
    sb_push_char(&sb, '}');
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

static void send_cmd_reply(int fd, uint64_t req_id, const CmdResult *res) {
    StrBuf sb;
    sb_init(&sb, 256);
    sb_push_str(&sb, "{\"t\":\"cmd_reply\",");
    sb_push_req_id(&sb, req_id);
    sb_push_str(&sb, "\"ok\":");
    sb_push_str(&sb, res->ok ? "true" : "false");
    sb_push_str(&sb, ",\"error\":");
    sb_push_json_str_bounded(&sb, res->error, sb.len + MAX_ERROR_JSON);
    sb_push_str(&sb, ",\"output\":");
    if (res->keep_tail) {
        sb_push_json_str_tail(&sb, res->output, MAX_REPLY_BYTES - 1);
    } else {
        sb_push_json_str_bounded(&sb, res->output, MAX_REPLY_BYTES - 1);
    }
    sb_push_char(&sb, '}');
    (void)send_json_line(fd, &sb);
    sb_free(&sb);
}

static int send_capture_reply(int fd, uint64_t req_id, bool ok, const char *err) {
    StrBuf sb;
    sb_init(&sb, 256);
    sb_push_str(&sb, "{\"t\":\"capture_reply\",\"req_id\":");
    sb_push_u64(&sb, req_id);
    sb_push_str(&sb, ",\"ok\":");
    sb_push_str(&sb, ok ? "true" : "false");
    sb_push_str(&sb, ",\"error\":");
    sb_push_json_str(&sb, err ? err : "");
    sb_push_char(&sb, '}');
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

static void handle_capture_req(int fd, bool test_mode, uint64_t req_id, const char *path) {
    static const char prefix[] = "/run/blood-droid/";
    static const uint8_t png_magic[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    if (!validate_capture_path(path)) {
        (void)send_capture_reply(fd, req_id, false, "invalid capture path");
        return;
    }
    if (test_mode) {
        (void)send_capture_reply(fd, req_id, false, "test-mode");
        return;
    }

    int dirfd = open("/run/blood-droid", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirfd < 0) {
        (void)send_capture_reply(fd, req_id, false, "failed to open capture dir");
        return;
    }

    const char *basename = path + (sizeof(prefix) - 1);
    char tmpname[128];
    int tn = snprintf(tmpname, sizeof(tmpname), ".tmp_cap_%ld_%llu.png",
                      (long)getpid(), (unsigned long long)req_id);
    if (tn < 0 || (size_t)tn >= sizeof(tmpname)) {
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "temp name overflow");
        return;
    }

    int outfd = openat(dirfd, tmpname, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (outfd < 0) {
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "failed to create temp capture file");
        return;
    }
    (void)fchmod(outfd, 0644);

    pid_t pid = fork();
    if (pid < 0) {
        close(outfd);
        (void)unlinkat(dirfd, tmpname, 0);
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "fork failed");
        return;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        if (dup2(outfd, STDOUT_FILENO) < 0) {
            _exit(127);
        }
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        if (outfd > STDERR_FILENO) {
            close(outfd);
        }
        close(dirfd);
        char *argv[] = { "/system/bin/screencap", "-p", NULL };
        execvp(argv[0], argv);
        _exit(127);
    }

    uint64_t deadline_ms = monotonic_ms() + CAPTURE_TIMEOUT_MS;
    int status = 0;
    bool reaped = false;
    bool timed_out = false;
    bool killed = false;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = true;
            break;
        }
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (g_stop || monotonic_ms() >= deadline_ms) {
            if (!killed) {
                (void)kill(pid, SIGKILL);
                killed = true;
                timed_out = !g_stop;
                deadline_ms = monotonic_ms() + 500ULL;
                continue;
            }
            break;
        }
        composer_watchdog_tick();
        struct timespec ts = { 0, 10000000L }; /* 10ms */
        nanosleep(&ts, NULL);
    }

    if (timed_out) {
        close(outfd);
        (void)unlinkat(dirfd, tmpname, 0);
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "screencap timed out");
        return;
    }
    if (!reaped || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        close(outfd);
        (void)unlinkat(dirfd, tmpname, 0);
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "screencap failed");
        return;
    }

    struct stat st;
    if (fstat(outfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 64 || st.st_size > 33554432) {
        close(outfd);
        (void)unlinkat(dirfd, tmpname, 0);
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "capture file invalid size");
        return;
    }

    uint8_t magic[8];
    if (pread(outfd, magic, sizeof(magic), 0) != (ssize_t)sizeof(magic) ||
        memcmp(magic, png_magic, sizeof(png_magic)) != 0) {
        close(outfd);
        (void)unlinkat(dirfd, tmpname, 0);
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "capture file not png");
        return;
    }

    close(outfd);
    if (renameat(dirfd, tmpname, dirfd, basename) != 0) {
        (void)unlinkat(dirfd, tmpname, 0);
        close(dirfd);
        (void)send_capture_reply(fd, req_id, false, "failed to publish capture file");
        return;
    }
    close(dirfd);
    (void)send_capture_reply(fd, req_id, true, "");
}

static int send_notice(int fd, const char *pkg, const char *title, const char *body) {
    char id[64];
    uint64_t now = realtime_ms();
    snprintf(id, sizeof(id), "n-%llu", (unsigned long long)now);
    StrBuf sb;
    sb_init(&sb, 256);
    sb_push_str(&sb, "{\"t\":\"notice\",\"id\":");
    sb_push_json_str(&sb, id);
    sb_push_str(&sb, ",\"pkg\":");
    sb_push_json_str(&sb, pkg);
    sb_push_str(&sb, ",\"title\":");
    sb_push_json_str(&sb, title);
    sb_push_str(&sb, ",\"body\":");
    sb_push_json_str(&sb, body);
    sb_push_str(&sb, ",\"time_ms\":");
    sb_push_u64(&sb, now);
    sb_push_char(&sb, '}');
    int rc = send_json_line(fd, &sb);
    sb_free(&sb);
    return rc;
}

/*
 * Enforces the policy after a successful install. A newly appeared package is
 * the only one touched and is returned in `installed`. An upgrade (same set) or
 * an unreadable list forgets everything and re-applies to all. Failures are
 * logged and the launch path checks again.
 */
static void enforce_after_install(const PkgList *before, bool before_ok, char *installed) {
    static PkgList after;
    PolicyRun run;
    policy_begin(&run);
    list_third_party(&run, &after);
    size_t added = 0;
    if (before_ok && run.error[0] == '\0') {
        for (size_t i = 0; i < after.n && !g_stop; i++) {
            if (list_has(before, after.v[i])) {
                continue;
            }
            if (added++ == 0) {
                memcpy(installed, after.v[i], strlen(after.v[i]) + 1);
                apply_global_policy(&run);
            }
            PolicyCacheEntry *e = cache_find(after.v[i]);
            if (e) {
                e->applied.valid = 0;
            }
            apply_policy_for_package(&run, after.v[i]);
        }
    }
    if (added > 1) {
        installed[0] = '\0'; /* ambiguous */
    }
    if (added == 0) {
        cache_clear();
        (void)enforce_policy(NULL, NULL, 0);
    }
}

/* Reads the package names from packages.list; false when unreadable or over cap. */
static bool read_packages_list(PkgList *pkgs) {
    pkgs->n = 0;
    FILE *f = fopen(PACKAGES_LIST_PATH, "re");
    if (!f) {
        return false;
    }
    char line[2048];
    bool ok = true;
    bool line_start = true;
    while (fgets(line, sizeof(line), f)) {
        bool starts = line_start;
        line_start = strchr(line, '\n') != NULL;
        if (!starts) {
            continue;
        }
        line[strcspn(line, " \r\n")] = '\0';
        if (!validate_package(line)) {
            continue;
        }
        if (!pkg_push(pkgs, line)) {
            ok = false;
            break;
        }
    }
    fclose(f);
    return ok;
}

/* The one package that appeared since `before`, else empty (upgrade or unknown). */
static void new_package(const PkgList *before, char *installed) {
    static PkgList after;
    installed[0] = '\0';
    if (!read_packages_list(&after)) {
        return;
    }
    size_t added = 0;
    for (size_t i = 0; i < after.n; i++) {
        if (!list_has(before, after.v[i])) {
            added++;
            memcpy(installed, after.v[i], strlen(after.v[i]) + 1);
        }
    }
    if (added != 1) {
        installed[0] = '\0';
    }
}

static void handle_install_apk(int fd, bool test_mode, uint64_t req_id, const char *path, bool replace) {
    if (!validate_apk_path(path)) {
        fprintf(stderr, "[blood-droid-bridge] rejected install: invalid apk path\n");
        (void)send_install_reply(fd, req_id, false, "", "invalid apk path");
        return;
    }

    if (test_mode) {
        const char *slash = strrchr(path, '/');
        const char *base = slash ? slash + 1 : path;
        char pkg[MAX_PKG_LEN];
        size_t blen = strlen(base);
        if (blen > 4 && strcmp(base + blen - 4, ".apk") == 0) {
            blen -= 4;
        }
        if (blen >= sizeof(pkg)) {
            blen = sizeof(pkg) - 1;
        }
        memcpy(pkg, base, blen);
        pkg[blen] = '\0';
        fprintf(stderr, "[blood-droid-bridge] test-mode install path=%s replace=%s\n",
                path, replace ? "true" : "false");
        (void)send_install_reply(fd, req_id, true, pkg, "");
        return;
    }

    const char *base_dir = (strncmp(path, "/data/local/tmp/", 16) == 0)
                               ? "/data/local/tmp"
                               : "/run/blood-droid";
    char resolved_base[PATH_MAX];
    char resolved_path[PATH_MAX];
    if (!realpath(base_dir, resolved_base) || !realpath(path, resolved_path)) {
        (void)send_install_reply(fd, req_id, false, "", "invalid apk path");
        return;
    }
    size_t base_len = strlen(resolved_base);
    size_t path_len = strlen(resolved_path);
    if (path_len <= base_len + 5 ||
        strncmp(resolved_path, resolved_base, base_len) != 0 ||
        resolved_path[base_len] != '/' ||
        strcmp(resolved_path + path_len - 4, ".apk") != 0) {
        (void)send_install_reply(fd, req_id, false, "", "apk path escapes allowed directory");
        return;
    }
    struct stat st;
    if (stat(resolved_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)send_install_reply(fd, req_id, false, "", "apk path is not a regular file");
        return;
    }

    bool restricted = g_policy.ever_restricted != 0;
    static PkgList before;
    static PkgList known;
    bool before_ok = false;
    bool known_ok = false;
    if (restricted) {
        retry_global_policy();
        PolicyRun run;
        policy_begin(&run);
        list_third_party(&run, &before);
        before_ok = run.error[0] == '\0';
    } else {
        known_ok = read_packages_list(&known);
    }

    char *argv[7];
    int argc = 0;
    argv[argc++] = CMD_BIN;
    argv[argc++] = "package";
    argv[argc++] = "install";
    if (replace) {
        argv[argc++] = "-r";
    }
    argv[argc++] = resolved_path;
    argv[argc] = NULL;

    char output[1024];
    bool timed_out = false;
    int rc = run_cmd_capture(argv, output, sizeof(output), INSTALL_TIMEOUT_MS, &timed_out);
    if (timed_out) {
        cache_clear(); /* the install may still have happened */
        (void)send_install_reply(fd, req_id, false, "", "pm install timed out");
        return;
    }
    if (rc == 0 && strstr(output, "Success") != NULL) {
        /* The install command does not name the package, so diff the list. */
        char installed[MAX_PKG_LEN] = "";
        if (restricted) {
            enforce_after_install(&before, before_ok, installed);
        } else if (known_ok) {
            new_package(&known, installed);
        }
        (void)send_install_reply(fd, req_id, true, installed, "");
        /* Sent from the idle loop, so a launch that follows is not delayed. */
        g_apps_due = true;
        g_next_tick_ms = monotonic_ms() + 250ULL;
    } else {
        cache_clear();
        (void)send_install_reply(fd, req_id, false, "", output[0] ? output : "pm install failed");
    }
}

static bool validate_tag(const char *s) {
    if (s[0] == '-') {
        return false;
    }
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (!(is_ascii_alnum(c) || c == '_' || c == '.' || c == ':' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* Start of the last `lines` lines of `s`. */
static const char *last_lines(const char *s, uint64_t lines) {
    size_t i = strlen(s);
    if (i > 0 && s[i - 1] == '\n') {
        i--;
    }
    for (; i > 0; i--) {
        if (s[i - 1] == '\n' && --lines == 0) {
            break;
        }
    }
    return s + i;
}

static void handle_logcat(int fd, bool test_mode, uint64_t req_id, const char *msg) {
    uint64_t lines = 50;
    (void)json_get_u64(msg, "lines", &lines);
    if (lines < 1) {
        lines = 1;
    } else if (lines > 500) {
        lines = 500;
    }
    uint64_t pid = 0;
    (void)json_get_u64(msg, "pid", &pid);
    char tag[MAX_TAG_LEN] = "";
    if (json_find_field(msg, "tag") &&
        (!json_get_str(msg, "tag", tag, sizeof(tag)) || !validate_tag(tag))) {
        (void)send_logcat_reply(fd, req_id, "blood-droid-bridge: invalid logcat tag\n");
        return;
    }

    if (test_mode) {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "I/blood-droid(1001): test-mode logcat lines=%llu\n"
                 "I/ActivityManager(1001): bridge connected\n",
                 (unsigned long long)lines);
        (void)send_logcat_reply(fd, req_id, buf);
        return;
    }

    char lines_arg[16];
    char pid_arg[32];
    char filter[MAX_TAG_LEN + 3];
    snprintf(lines_arg, sizeof(lines_arg), "%llu", (unsigned long long)lines);
    char *argv[9];
    int argc = 0;
    argv[argc++] = "logcat";
    argv[argc++] = "-d";
    /* -t counts lines before the tag filter, so a tag is tailed here instead. */
    if (!tag[0]) {
        argv[argc++] = "-t";
        argv[argc++] = lines_arg;
    }
    if (pid > 0 && pid <= INT32_MAX) {
        snprintf(pid_arg, sizeof(pid_arg), "--pid=%llu", (unsigned long long)pid);
        argv[argc++] = pid_arg;
    }
    if (tag[0]) {
        snprintf(filter, sizeof(filter), "%s:*", tag);
        argv[argc++] = filter;
        argv[argc++] = "*:S";
    }
    argv[argc] = NULL;

    char *buf = (char *)malloc(MAX_LOGCAT_BYTES);
    if (!buf) {
        (void)send_logcat_reply(fd, req_id, "");
        return;
    }
    bool timed_out = false;
    bool truncated = false;
    (void)run_cmd_capture_ex(argv, buf, MAX_LOGCAT_BYTES, LOGCAT_TIMEOUT_MS, &timed_out, CAP_TAIL,
                             &truncated);
    const char *text = buf;
    if (truncated && strchr(buf, '\n')) {
        text = strchr(buf, '\n') + 1; /* drop the cut first line */
    }
    (void)send_logcat_reply(fd, req_id, tag[0] ? last_lines(text, lines) : text);
    free(buf);
}

/* Replies reuse the request's discriminator key ("t" or "type"). */
static void send_policy_applied(int fd, const char *key, bool ok, const char *err) {
    StrBuf sb;
    sb_init(&sb, 256);
    sb_push_char(&sb, '{');
    sb_push_json_str(&sb, key);
    sb_push_str(&sb, ":\"policy_applied\",\"ok\":");
    sb_push_str(&sb, ok ? "true" : "false");
    sb_push_str(&sb, ",\"error\":");
    sb_push_json_str(&sb, err);
    sb_push_char(&sb, '}');
    (void)send_json_line(fd, &sb);
    sb_free(&sb);
}

static int policy_field(const char *msg, const char *name, bool fallback) {
    bool value = fallback;
    if (!json_get_bool(msg, name, &value)) {
        value = fallback;
    }
    return value ? 1 : 0;
}

static bool policy_allows_all(void) {
    return g_policy.camera && g_policy.mic && g_policy.gps && g_policy.clipboard &&
           g_policy.contacts && g_policy.notifications;
}

static void write_restricted_marker(void) {
    int marker = open(RESTRICTED_MARKER, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (marker < 0) {
        fprintf(stderr, "[blood-droid-bridge] cannot create %s: %s\n", RESTRICTED_MARKER,
                strerror(errno));
        return;
    }
    close(marker);
}

static void handle_policy_sync(int fd, bool test_mode, const char *key, const char *msg) {
    g_policy.camera = policy_field(msg, "camera", false);
    g_policy.mic = policy_field(msg, "mic", false);
    g_policy.gps = policy_field(msg, "gps", false);
    g_policy.clipboard = policy_field(msg, "clipboard", false);
    g_policy.contacts = policy_field(msg, "contacts", false);
    g_policy.notifications = policy_field(msg, "notifications", true);
    g_policy.synced = 1;
    if (!g_policy.clipboard) {
        memset(g_clipboard, 0, sizeof(g_clipboard));
    }
    fprintf(stderr, "[blood-droid-bridge] policy_sync camera=%d mic=%d gps=%d clipboard=%d contacts=%d notifications=%d\n",
            g_policy.camera, g_policy.mic, g_policy.gps, g_policy.clipboard,
            g_policy.contacts, g_policy.notifications);
    bool all_allowed = policy_allows_all();
    if (!all_allowed) {
        g_policy.ever_restricted = 1;
        if (!test_mode) {
            write_restricted_marker();
        }
    }
    g_policy_key = strcmp(key, "type") == 0 ? "type" : "t";
    g_policy_pending = false;
    char err[160] = "";
    bool ok = true;
    if (!test_mode && g_policy.ever_restricted) {
        /* Someone may have flipped a toggle inside Android since it was set. */
        g_global.valid = 0;
        ok = enforce_policy(NULL, err, sizeof(err));
        g_policy_pending = !ok || !global_converged();
        g_next_tick_ms = monotonic_ms() + TICK_RETRY_MS;
        g_policy_retry_ms = TICK_RETRY_MS;
        g_policy_next_ms = g_next_tick_ms;
        if (all_allowed && !g_policy_pending) {
            (void)unlink(RESTRICTED_MARKER);
        }
    }
    send_policy_applied(fd, key, ok, err);
}

/* Idle work: finish a policy that early boot refused, then report the apps. */
static int session_tick(int fd) {
    if ((!g_policy_pending && !g_apps_due) || monotonic_ms() < g_next_tick_ms) {
        return 0;
    }
    g_next_tick_ms = monotonic_ms() + TICK_RETRY_MS;
    if (!android_boot_completed()) {
        return 0;
    }
    if (g_policy_pending && monotonic_ms() >= g_policy_next_ms) {
        char err[160] = "";
        /* Early boot may have had no /data/local/tmp to put it in. */
        if (!policy_allows_all()) {
            write_restricted_marker();
        }
        if (enforce_policy(NULL, err, sizeof(err)) && global_converged()) {
            g_policy_pending = false;
            if (policy_allows_all()) {
                (void)unlink(RESTRICTED_MARKER);
            }
            send_policy_applied(fd, g_policy_key, true, "");
        } else {
            g_policy_next_ms = monotonic_ms() + g_policy_retry_ms;
            g_policy_retry_ms *= 2;
            if (g_policy_retry_ms > POLICY_RETRY_MAX_MS) {
                g_policy_retry_ms = POLICY_RETRY_MAX_MS;
            }
        }
    }
    if (g_apps_due) {
        static AppList apps;
        if (scan_installed_apps(&apps)) {
            g_apps_due = false;
            return send_app_list(fd, apps.v, apps.n);
        }
    }
    return 0;
}

/* apps_req, and the refresh after an uninstall. */
static void do_apps(CmdResult *res, int fd, bool test_mode) {
    if (test_mode) {
        AppEntry apps[3];
        res->ok = send_app_list(fd, apps, load_test_apps(apps, 3)) == 0;
        return;
    }
    static AppList apps;
    if (!scan_installed_apps(&apps)) {
        g_apps_due = true;
        cmd_fail(res, "%s", "package list failed");
        return;
    }
    g_apps_due = false;
    res->ok = send_app_list(fd, apps.v, apps.n) == 0;
}

static void do_clipboard(CmdResult *res, int fd, bool test_mode, const char *key, const char *kind,
                         const char *msg) {
    if (!g_policy.clipboard) {
        cmd_fail(res, "%s", "denied by policy: clipboard");
        return;
    }
    char text[MAX_CLIPBOARD_BYTES + 1];
    if (!json_get_str(msg, "text", text, sizeof(text))) {
        cmd_fail(res, "%s", "clipboard text invalid or over 4096 bytes");
        return;
    }
    /* Held in bridge memory only: Android 13 has no `cmd clipboard` setter. */
    memcpy(g_clipboard, text, strlen(text) + 1);
    fprintf(stderr, "[blood-droid-bridge] clipboard stored bytes=%zu\n", strlen(g_clipboard));
    res->ok = true;
    if (test_mode) {
        StrBuf sb;
        sb_init(&sb, 256);
        sb_push_char(&sb, '{');
        sb_push_json_str(&sb, key);
        sb_push_char(&sb, ':');
        sb_push_json_str(&sb, kind);
        sb_push_str(&sb, ",\"text\":");
        sb_push_json_str(&sb, g_clipboard);
        sb_push_char(&sb, '}');
        (void)send_json_line(fd, &sb);
        sb_free(&sb);
    }
}

/* The package id under the contract name, else the legacy one; "" if neither. */
static void get_package(const char *msg, char out[MAX_PKG_LEN]) {
    if (!json_get_str(msg, "package", out, MAX_PKG_LEN) && !json_get_str(msg, "pkg", out, MAX_PKG_LEN)) {
        out[0] = '\0';
    }
}

/* Commands answered by cmd_reply; false when `kind` is not one of them. */
static bool handle_command(int fd, bool test_mode, const char *key, const char *kind,
                           const char *msg, uint64_t req_id) {
    CmdResult res;
    memset(&res, 0, sizeof(res));
    char pkg[MAX_PKG_LEN];
    if (strcmp(kind, "launch") == 0 || strcmp(kind, "launch_intent") == 0) {
        char activity[MAX_ACTIVITY_LEN] = "";
        char uri[MAX_URI_LEN + 1] = "";
        get_package(msg, pkg);
        const char *act_v = json_find_field(msg, "activity");
        const char *uri_v = json_find_field(msg, "uri");
        if (act_v && parse_json_string(act_v, activity, sizeof(activity)) == NULL) {
            cmd_fail(&res, "%s", "invalid activity string");
        } else if (uri_v && parse_json_string(uri_v, uri, sizeof(uri)) == NULL) {
            cmd_fail(&res, "%s", "invalid uri string");
        } else {
            do_launch(&res, test_mode, pkg, activity, uri);
        }
    } else if (strcmp(kind, "force_stop") == 0) {
        get_package(msg, pkg);
        do_force_stop(&res, test_mode, pkg);
    } else if (strcmp(kind, "input_event") == 0) {
        do_input(&res, test_mode, msg);
    } else if (strcmp(kind, "uninstall_pkg") == 0) {
        get_package(msg, pkg);
        do_package_op(&res, test_mode, pkg, true);
        if (res.ok) {
            CmdResult refresh;
            memset(&refresh, 0, sizeof(refresh));
            do_apps(&refresh, fd, test_mode);
        }
    } else if (strcmp(kind, "clear_data") == 0) {
        get_package(msg, pkg);
        do_package_op(&res, test_mode, pkg, false);
    } else if (strcmp(kind, "apps_req") == 0) {
        do_apps(&res, fd, test_mode);
    } else if (strcmp(kind, "ui_dump") == 0) {
        do_ui_dump(&res, test_mode);
    } else if (strcmp(kind, "shell_exec") == 0) {
        do_shell(&res, test_mode, msg);
    } else if (strcmp(kind, "clipboard") == 0 || strcmp(kind, "clipboard_sync") == 0) {
        do_clipboard(&res, fd, test_mode, key, kind, msg);
    } else {
        return false;
    }
    if (req_id > 0) {
        send_cmd_reply(fd, req_id, &res);
    }
    free(res.output);
    return true;
}

/* ---- Message dispatch ---- */

static bool handle_message(int fd, const Config *cfg, const char *line, uint64_t ping_sent_ms) {
    const char *p = skip_ws(line);
    if (*p == '\0') {
        return false;
    }
    char kind[32];
    const char *key = "t";
    if (!json_find_field(p, key)) {
        key = "type";
    }
    if (!json_get_str(p, key, kind, sizeof(kind))) {
        fprintf(stderr, "[blood-droid-bridge] ignoring malformed message\n");
        return false;
    }
    uint64_t req_id = 0;
    if (!json_get_u64(p, "req_id", &req_id)) {
        req_id = 0;
    }
    if (handle_command(fd, cfg->test_mode, key, kind, p, req_id)) {
        return false;
    }
    if (strcmp(kind, "ping") == 0) {
        uint64_t seq = 0;
        if (json_get_u64(p, "seq", &seq)) {
            (void)send_pong(fd, seq);
        }
    } else if (strcmp(kind, "pong") == 0) {
        uint64_t seq = 0;
        if (json_get_u64(p, "seq", &seq)) {
            uint64_t rtt = (ping_sent_ms > 0) ? (monotonic_ms() - ping_sent_ms) : 0;
            fprintf(stderr, "[blood-droid-bridge] pong seq=%llu rtt=%llums\n",
                    (unsigned long long)seq, (unsigned long long)rtt);
            return true;
        }
    } else if (strcmp(kind, "install") == 0 || strcmp(kind, "install_apk") == 0) {
        char path[MAX_APK_PATH_LEN];
        bool replace = true;
        if (!json_get_str(p, "path", path, sizeof(path))) {
            fprintf(stderr, "[blood-droid-bridge] rejected install: invalid or missing path\n");
            (void)send_install_reply(fd, req_id, false, "", "invalid or missing path");
            return false;
        }
        (void)json_get_bool(p, "replace", &replace);
        handle_install_apk(fd, cfg->test_mode, req_id, path, replace);
    } else if (strcmp(kind, "logcat") == 0 || strcmp(kind, "logcat_req") == 0) {
        handle_logcat(fd, cfg->test_mode, req_id, p);
    } else if (strcmp(kind, "capture_req") == 0) {
        char cpath[MAX_CAPTURE_PATH_LEN + 1];
        if (!json_get_str(p, "path", cpath, sizeof(cpath))) {
            (void)send_capture_reply(fd, req_id, false, "invalid or missing path");
            return false;
        }
        handle_capture_req(fd, cfg->test_mode, req_id, cpath);
    } else if (strcmp(kind, "perm_reply") == 0) {
        bool granted = false;
        char reason[256];
        reason[0] = '\0';
        if (json_find_field(p, "req_id") && json_get_bool(p, "granted", &granted)) {
            if (!json_get_str(p, "reason", reason, sizeof(reason))) {
                reason[0] = '\0';
            }
            fprintf(stderr, "[blood-droid-bridge] perm_reply req_id=%llu granted=%s reason=%s\n",
                    (unsigned long long)req_id, granted ? "true" : "false", reason);
        }
    } else if (strcmp(kind, "policy_sync") == 0) {
        handle_policy_sync(fd, cfg->test_mode, key, p);
    }
    return false;
}

/*
 * Waydroid's hwcomposer calls wl_display_roundtrip() on the queue its Wayland
 * thread already dispatches, so that thread can read the reply first and leave
 * the caller in poll() forever: the composer never registers, or later stops
 * answering SurfaceFlinger. A healthy composer has one thread in poll; two that
 * stay there is that deadlock, and only a restart clears it.
 *
 * The tick runs from every waiting loop (session, reconnect backoff, command
 * capture), so it needs no host connection and no idle main loop.
 */
#define COMPOSER_CMDLINE      "/vendor/bin/hw/android.hardware.graphics.composer@"
#define COMPOSER_SERVICE      "vendor.hwcomposer-2-1"
#define COMPOSER_COUNT_FILE   "/dev/blood-droid-composer-restarts"
#define COMPOSER_SAMPLE_MS    2000
#define COMPOSER_STUCK_MS     10000
#define COMPOSER_MAX_GAP_MS   5000 /* longer between samples is not "continuous" */
#define COMPOSER_MAX_RESTARTS 3
#define COMPOSER_EVENTS       8

static bool read_small(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    out[n > 0 ? n : 0] = '\0';
    return n > 0;
}

static long composer_pid(void) {
    DIR *proc = opendir("/proc");
    if (!proc) {
        return 0;
    }
    long found = 0;
    struct dirent *e;
    while (found == 0 && (e = readdir(proc)) != NULL) {
        long pid = strtol(e->d_name, NULL, 10);
        char path[64];
        char cmd[128];
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
        if (pid > 0 && read_small(path, cmd, sizeof(cmd)) &&
            strncmp(cmd, COMPOSER_CMDLINE, strlen(COMPOSER_CMDLINE)) == 0) {
            found = pid;
        }
    }
    closedir(proc);
    return found;
}

static int threads_in_poll(long pid) {
    static bool warned;
    char path[320];
    snprintf(path, sizeof(path), "/proc/%ld/task", pid);
    DIR *tasks = opendir(path);
    if (!tasks) {
        return 0;
    }
    int count = 0;
    struct dirent *e;
    while ((e = readdir(tasks)) != NULL) {
        char wchan[64];
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%ld/task/%s/wchan", pid, e->d_name);
        /* do_poll or poll_schedule_timeout, not epoll's ep_poll. */
        if (!read_small(path, wchan, sizeof(wchan))) {
            if (!warned) {
                warned = true;
                fprintf(stderr, "[blood-droid-bridge] cannot read %s; composer watchdog is blind\n", path);
            }
        } else if (strncmp(wchan, "do_poll", 7) == 0 || strncmp(wchan, "poll_schedule", 13) == 0) {
            count++;
        }
    }
    closedir(tasks);
    return count;
}

/* init drops a service's stderr; the kernel log is what boot dumps keep. */
static void composer_log(const char *what, long n) {
    char line[160];
    int len = snprintf(line, sizeof(line), "<4>blood-droid-bridge: composer %s (%ld)\n", what, n);
    fputs(line + 3, stderr);
    int fd = open("/dev/kmsg", O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
        (void)write_all(fd, line, (size_t)len);
        close(fd);
    }
}

typedef struct {
    long count;
    long pid;
    bool boot;
} ComposerEvent;

/* Restarts not yet told to the host, oldest first. */
static ComposerEvent g_events[COMPOSER_EVENTS];
static size_t g_event_head;
static size_t g_event_count;

static void queue_composer_event(long count, long pid, bool boot) {
    if (g_event_count == COMPOSER_EVENTS) {
        g_event_head = (g_event_head + 1) % COMPOSER_EVENTS;
        g_event_count--;
    }
    ComposerEvent *e = &g_events[(g_event_head + g_event_count++) % COMPOSER_EVENTS];
    e->count = count;
    e->pid = pid;
    e->boot = boot;
}

static int flush_composer_events(int fd) {
    while (g_event_count > 0) {
        const ComposerEvent *e = &g_events[g_event_head];
        char line[160];
        snprintf(line, sizeof(line), "{\"t\":\"composer_restart\",\"count\":%ld,\"pid\":%ld,\"phase\":\"%s\"}",
                 e->count, e->pid, e->boot ? "boot" : "runtime");
        StrBuf sb;
        sb_init(&sb, sizeof(line));
        sb_push_str(&sb, line);
        int rc = send_json_line(fd, &sb);
        sb_free(&sb);
        if (rc != 0) {
            return -1;
        }
        g_event_head = (g_event_head + 1) % COMPOSER_EVENTS;
        g_event_count--;
    }
    return 0;
}

static enum { WATCHDOG_OFF, WATCHDOG_ALWAYS, WATCHDOG_BOOT_ONLY } g_watchdog = WATCHDOG_OFF;

static long composer_restarts(void) {
    char text[16] = "0";
    (void)read_small(COMPOSER_COUNT_FILE, text, sizeof(text));
    return strtol(text, NULL, 10);
}

static bool write_composer_restarts(long n) {
    char text[16];
    int len = snprintf(text, sizeof(text), "%ld", n);
    int fd = open(COMPOSER_COUNT_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && write_all(fd, text, (size_t)len) == 0;
    if (!ok) {
        fprintf(stderr, "[blood-droid-bridge] cannot write %s: %s\n", COMPOSER_COUNT_FILE,
                strerror(errno));
    }
    if (fd >= 0) {
        close(fd);
    }
    return ok;
}

static void restart_composer(long pid) {
    static bool booted;
    static bool gave_up;
    static int failures;
    booted = booted || android_boot_completed();
    if (g_watchdog == WATCHDOG_BOOT_ONLY && booted) {
        return;
    }
    /* On tmpfs: the restart takes this daemon down too on some images. */
    long restarts = composer_restarts();
    if (restarts >= COMPOSER_MAX_RESTARTS || failures >= COMPOSER_MAX_RESTARTS) {
        if (!gave_up) {
            gave_up = true;
            composer_log("still deadlocked, giving up after restarts", restarts);
        }
        return;
    }
    composer_log("deadlocked, restarting; attempt", restarts + 1);
    /* Counted first, in case we are killed with the composer; undone if the
     * restart was not accepted. */
    if (!write_composer_restarts(restarts + 1)) {
        return;
    }
    char out[64];
    char *argv[] = { SETPROP_BIN, "ctl.restart", COMPOSER_SERVICE, NULL };
    bool timed_out = false;
    if (run_cmd_capture(argv, out, sizeof(out), POLICY_CMD_TIMEOUT_MS, &timed_out) != 0) {
        failures++;
        composer_log("restart failed; attempt", restarts + 1);
        (void)write_composer_restarts(restarts);
        return;
    }
    queue_composer_event(restarts + 1, pid, !booted);
}

static void composer_watchdog_tick(void) {
    static uint64_t next_ms;
    static uint64_t last_ms;
    static uint64_t since_ms;
    static long stuck_pid;
    static bool busy; /* the commands below wait in loops that call us */
    uint64_t now = monotonic_ms();
    if (g_watchdog == WATCHDOG_OFF || busy || now < next_ms) {
        return;
    }
    next_ms = now + COMPOSER_SAMPLE_MS;

    long pid = composer_pid();
    if (pid <= 0 || threads_in_poll(pid) < 2) {
        stuck_pid = 0;
        return;
    }
    if (pid != stuck_pid || now - last_ms > COMPOSER_MAX_GAP_MS) {
        stuck_pid = pid;
        since_ms = now;
    }
    last_ms = now;
    if (now - since_ms < COMPOSER_STUCK_MS) {
        return;
    }
    stuck_pid = 0;
    busy = true;
    restart_composer(pid);
    busy = false;
}

/* Reconnect backoff that keeps the watchdog running. */
static void backoff_wait(int ms) {
    uint64_t end = monotonic_ms() + (uint64_t)ms;
    while (!g_stop) {
        reap_children();
        composer_watchdog_tick();
        uint64_t now = monotonic_ms();
        if (now >= end) {
            break;
        }
        sleep_ms(end - now > 250 ? 250 : (int)(end - now));
    }
}

static int run_session(int fd, const Config *cfg) {
    g_policy_pending = false;
    g_apps_due = !cfg->test_mode;
    g_next_tick_ms = 0;
    if (cfg->test_mode) {
        AppEntry apps[3];
        size_t app_count = load_test_apps(apps, 3);
        if (send_app_list(fd, apps, app_count) != 0) {
            return 1;
        }
    }
    if (cfg->has_notice) {
        if (send_notice(fd, cfg->notice_pkg, cfg->notice_title, cfg->notice_body) != 0) {
            return 1;
        }
    }
    uint64_t ping_sent_ms = monotonic_ms();
    if (send_ping(fd, 1) != 0) {
        return 1;
    }

    char *line_buf = (char *)malloc(MAX_LINE_BYTES + 1);
    if (!line_buf) {
        return 1;
    }
    size_t line_len = 0;
    bool discard_until_nl = false;
    bool got_pong = false;
    uint64_t deadline_ms = cfg->once ? (monotonic_ms() + 3000ULL) : 0;

    char chunk[RECV_CHUNK_BYTES];
    while (!g_stop) {
        reap_children();
        composer_watchdog_tick();
        if (flush_composer_events(fd) != 0) {
            break;
        }
        /* Every iteration: a busy host must not starve it. It paces itself. */
        if (!cfg->test_mode && session_tick(fd) != 0) {
            break;
        }
        if (cfg->once && got_pong) {
            break;
        }
        int timeout_ms = 250;
        if (cfg->once) {
            uint64_t now = monotonic_ms();
            if (now >= deadline_ms) {
                fprintf(stderr, "[blood-droid-bridge] --once timed out waiting for pong\n");
                break;
            }
            uint64_t rem = deadline_ms - now;
            if (rem < (uint64_t)timeout_ms) {
                timeout_ms = (int)rem;
            }
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            break;
        }
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = chunk[i];
            if (discard_until_nl) {
                if (c == '\n') {
                    discard_until_nl = false;
                    line_len = 0;
                }
            } else if (c == '\n') {
                line_buf[line_len] = '\0';
                if (handle_message(fd, cfg, line_buf, ping_sent_ms)) {
                    got_pong = true;
                }
                line_len = 0;
            } else if (line_len >= MAX_LINE_BYTES) {
                fprintf(stderr, "[blood-droid-bridge] line exceeded %d bytes; discarding\n", MAX_LINE_BYTES);
                discard_until_nl = true;
                line_len = 0;
            } else {
                line_buf[line_len++] = c;
            }
        }
    }

    free(line_buf);
    if (cfg->once) {
        return got_pong ? 0 : 1;
    }
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "Options:\n"
            "  --socket <path>                  Unix socket path (default: %s)\n"
            "  --once                           Single connect/sync/ping/pong cycle and exit\n"
            "  --test-mode                      Use built-in app catalog and log actions\n"
            "  --send-notice <pkg> <t> <body>   Send a one-shot notice after AppList\n"
            "  -h, --help                       Show this help\n",
            prog, DEFAULT_SOCKET_PATH);
}

int main(int argc, char **argv) {
    Config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_path = DEFAULT_SOCKET_PATH;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            cfg.socket_path = argv[++i];
        } else if (strcmp(argv[i], "--once") == 0) {
            cfg.once = true;
        } else if (strcmp(argv[i], "--test-mode") == 0) {
            cfg.test_mode = true;
        } else if (strcmp(argv[i], "--send-notice") == 0 && i + 3 < argc) {
            cfg.has_notice = true;
            cfg.notice_pkg = argv[++i];
            cfg.notice_title = argv[++i];
            cfg.notice_body = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "[blood-droid-bridge] unknown or incomplete option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (!cfg.test_mode && access(RESTRICTED_MARKER, F_OK) == 0) {
        g_policy.ever_restricted = 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (!cfg.once && !cfg.test_mode) {
        const char *mode = getenv("BLOOD_DROID_WATCHDOG");
        g_watchdog = WATCHDOG_ALWAYS;
        if (mode && strcmp(mode, "off") == 0) {
            g_watchdog = WATCHDOG_OFF;
        } else if (mode && strcmp(mode, "boot-only") == 0) {
            g_watchdog = WATCHDOG_BOOT_ONLY;
        } else if (mode && mode[0] && strcmp(mode, "always") != 0) {
            fprintf(stderr, "[blood-droid-bridge] unknown BLOOD_DROID_WATCHDOG; using always\n");
        }
        /* A restart that took us down with it is still reported. */
        long restarts = composer_restarts();
        if (restarts > 0) {
            queue_composer_event(restarts, 0, !android_boot_completed());
        }
    }

    int backoff_ms = BACKOFF_INITIAL_MS;
    while (!g_stop) {
        int fd = connect_unix_socket(cfg.socket_path);
        if (fd < 0) {
            fprintf(stderr, "[blood-droid-bridge] connect %s failed: %s\n",
                    cfg.socket_path, strerror(errno));
            if (cfg.once) {
                return 1;
            }
            backoff_wait(backoff_ms);
            backoff_ms *= 2;
            if (backoff_ms > BACKOFF_MAX_MS) {
                backoff_ms = BACKOFF_MAX_MS;
            }
            continue;
        }

        backoff_ms = BACKOFF_INITIAL_MS;
        fprintf(stderr, "[blood-droid-bridge] connected to %s\n", cfg.socket_path);
        int rc = run_session(fd, &cfg);
        close(fd);
        if (cfg.once) {
            return rc;
        }
        if (!g_stop) {
            backoff_wait(backoff_ms);
        }
    }

    return 0;
}
