// Files, SHA-256, the log and the status file. Built for the goggles and, with -DTG_HOST, for the
// tests: every device path then lives under $TG_ROOT, as the runtime's own host builds have it.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mp.h"
#include "tg_status.h"
#ifndef TG_HOST
#include <sys/system_properties.h>
#endif

int mp_exists(const char *path) { return access(path, F_OK) == 0; }

int mp_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ---- paths ----------------------------------------------------------------------------------- */

static const char *root(void) {
#ifdef TG_HOST
    const char *r = getenv("TG_ROOT");
    return r && *r ? r : "";
#else
    return "";
#endif
}

void mp_current_path(char *out, size_t n, const char *rel) {
    if (rel && *rel) snprintf(out, n, "%s%s/%s", root(), TG_PATH_CURRENT, rel);
    else snprintf(out, n, "%s%s", root(), TG_PATH_CURRENT);
}

void mp_data_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s%s/%s/%s", root(), TG_PATH_DATA, MP_MOD, name);
}

void mp_run_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s%s/%s/%s", root(), TG_PATH_RUN, MP_MOD, name);
}

void mp_env_current(mp_env *e) {
    static char fw[32];
    e->platform = TG_PLATFORM;
    e->sdk = TG_SDK_VERSION;
    e->firmware = NULL;
#ifdef TG_HOST
    const char *f = getenv("TG_FIRMWARE");
    if (f && *f) {
        snprintf(fw, sizeof fw, "%s", f);
        e->firmware = fw;
    }
#else
    char build[64] = "";
    __system_property_get("ro.dji.build.version", build);
    if (build[0]) {
        /* the build the firmware matrix knows (contract/firmware.json), as a SemVer version */
        static const char *const pairs[] = TG_FIRMWARE_BUILDS;
        for (int i = 0; i + 1 < TG_FIRMWARE_BUILDS_COUNT; i += 2)
            if (!strcmp(build, pairs[i])) { snprintf(fw, sizeof fw, "%s", pairs[i + 1]); e->firmware = fw; break; }
    }
#endif
}

/* ---- files ----------------------------------------------------------------------------------- */

int mp_read(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r;
    do r = read(fd, buf, n - 1); while (r < 0 && errno == EINTR);
    int e = errno;
    close(fd);
    if (r < 0) { errno = e; return -1; }
    buf[r] = 0;
    return (int)r;
}

int mp_read_alloc(const char *path, char **out, size_t *len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t cap = 65536, n = 0;
    char *b = malloc(cap);
    if (!b) { close(fd); errno = ENOMEM; return -1; }
    for (;;) {
        if (n + 1 >= cap) {
            char *nb = realloc(b, cap * 2);
            if (!nb) { free(b); close(fd); errno = ENOMEM; return -1; }
            b = nb;
            cap *= 2;
        }
        ssize_t r = read(fd, b + n, cap - n - 1);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { int e = errno; free(b); close(fd); errno = e; return -1; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    b[n] = 0;
    if (out) *out = b;
    else free(b);
    if (len) *len = n;
    return 0;
}

int mp_write(const char *path, const void *data, size_t len, int mode) {
    char tmp[MP_PATH];
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    const char *p = data;
    size_t left = len;
    while (left) {
        ssize_t w = write(fd, p, left);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { int e = errno; close(fd); unlink(tmp); errno = e; return -1; }
        p += w;
        left -= (size_t)w;
    }
    if (fchmod(fd, (mode_t)mode) < 0) { int e = errno; close(fd); unlink(tmp); errno = e; return -1; }
    if (close(fd) < 0 || rename(tmp, path) < 0) {
        int e = errno;
        unlink(tmp);
        errno = e;
        return -1;
    }
    return 0;
}

int mp_mkdirs(const char *path, int mode) {
    char b[MP_PATH];
    snprintf(b, sizeof b, "%s", path);
    for (char *s = b + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(b, (mode_t)mode) < 0 && errno != EEXIST) return -1;
        *s = '/';
    }
    if (mkdir(b, (mode_t)mode) < 0 && errno != EEXIST) return -1;
    return 0;
}

int mp_rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path) < 0 && errno != ENOENT ? -1 : 0;
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[MP_PATH];
        int k = snprintf(p, sizeof p, "%s/%s", path, e->d_name);
        if (k < 0 || (size_t)k >= sizeof p || mp_rm_rf(p) < 0) rc = -1;
    }
    closedir(d);
    if (rmdir(path) < 0 && errno != ENOENT) rc = -1;
    return rc;
}

/* The bytes a directory tree holds, regular files only: an archive's unpacked size. */
static int tree_bytes_at(const char *path, long long *total) {
    struct stat st;
    if (lstat(path, &st) < 0) return -1;
    if (S_ISREG(st.st_mode)) { *total += st.st_size; return 0; }
    if (!S_ISDIR(st.st_mode)) return 0;
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[MP_PATH];
        int k = snprintf(p, sizeof p, "%s/%s", path, e->d_name);
        if (k < 0 || (size_t)k >= sizeof p || tree_bytes_at(p, total) < 0) rc = -1;
    }
    closedir(d);
    return rc;
}

int mp_tree_bytes(const char *path, long long *total) {
    *total = 0;
    return tree_bytes_at(path, total);
}

int mp_copy(const char *from, const char *to, int mode) {
    int in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { rc = -1; break; }
        if (r == 0) break;
        for (ssize_t off = 0; off < r;) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc < 0) break;
    }
    if (rc == 0 && fchmod(out, (mode_t)mode) < 0) rc = -1;
    if (close(out) < 0 && rc == 0) rc = -1;
    close(in);
    return rc;
}

/* ---- SHA-256 (FIPS 180-4): an archive is checked against the proxy's digest, and every staged
 * file against the index tgd verifies, without a program of its own ---------------------------- */

typedef struct {
    uint32_t s[8];
    uint64_t n;
    uint8_t b[64];
    size_t bl;
} sha;

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void block(sha *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3], e = c->s[4], f = c->s[5], g = c->s[6], h = c->s[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25), ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22), maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
    c->s[4] += e; c->s[5] += f; c->s[6] += g; c->s[7] += h;
}

static void sha_init(sha *c) {
    static const uint32_t h0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->s, h0, sizeof h0);
    c->n = 0;
    c->bl = 0;
}

static void sha_update(sha *c, const void *data, size_t len) {
    const uint8_t *p = data;
    c->n += len;
    while (len) {
        size_t k = 64 - c->bl;
        if (k > len) k = len;
        memcpy(c->b + c->bl, p, k);
        c->bl += k;
        p += k;
        len -= k;
        if (c->bl == 64) { block(c, c->b); c->bl = 0; }
    }
}

static void sha_final(sha *c, uint8_t out[32]) {
    uint64_t bits = c->n * 8;
    uint8_t pad = 0x80;
    sha_update(c, &pad, 1);
    pad = 0;
    while (c->bl != 56) sha_update(c, &pad, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(c, len, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->s[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->s[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->s[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->s[i];
    }
}

static void hex(const uint8_t d[32], char out[65]) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 15];
    }
    out[64] = 0;
}

void mp_sha256_hex(const void *data, size_t len, char out[65]) {
    sha c;
    uint8_t d[32];
    sha_init(&c);
    sha_update(&c, data, len);
    sha_final(&c, d);
    hex(d, out);
}

int mp_sha256_file(const char *path, char out[65], long long *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    sha c;
    uint8_t d[32];
    sha_init(&c);
    char buf[65536];
    long long total = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { int e = errno; close(fd); errno = e; return -1; }
        if (r == 0) break;
        sha_update(&c, buf, (size_t)r);
        total += r;
    }
    close(fd);
    sha_final(&c, d);
    hex(d, out);
    if (size) *size = total;
    return 0;
}

/* ---- log, status and the job's state --------------------------------------------------------- */

void mp_log(char level, const char *component, const char *fmt, ...) {
    char line[1024], path[MP_PATH];
    int k = snprintf(line, sizeof line, "%lld %c %s: ", (long long)time(NULL), level, component);
    if (k < 0 || (size_t)k >= sizeof line) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + k, sizeof line - (size_t)k - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    mp_run_path(path, sizeof path, TG_MARKET_LOG_FILE);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (write(fd, line, len) < 0) {}
    close(fd);
    /* a log that keeps growing would wear the flash; one older file is enough for a look back */
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > TG_MARKET_LOG_MAX_BYTES) {
        char old[MP_PATH];
        mp_run_path(old, sizeof old, TG_MARKET_LOG_FILE ".1");
        rename(path, old);
    }
}

void mp_status(const char *tone, const char *value, const char *detail) {
    char path[MP_PATH], text[TG_HOME_STATUS_MAX], self[64];
    tg_status_self(self, sizeof self);
    snprintf(text, sizeof text, "%stone=%s\nvalue=%s\ndetail=%s\n", self, tone, value, detail ? detail : "");
    mp_run_path(path, sizeof path, TG_MARKET_STATUS_FILE);
    mp_write(path, text, strlen(text), 0644);
}

/* /proc/<pid>/stat's 22nd field: the process's start time in clock ticks. Two runs of the same pid
 * differ here, so it tells the job this file names from a later process that reused its pid. */
static long long start_time(int pid) {
    char path[64], text[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    if (mp_read(path, text, sizeof text) < 0) return -1;
    const char *rp = strrchr(text, ')');
    if (!rp || rp[1] != ' ' || !rp[2] || rp[2] == 'Z') return -1;   /* gone, or a zombie */
    const char *p = rp + 2;
    for (int field = 3; field < 22 && p; field++) {
        p = strchr(p, ' ');
        if (p) p++;
    }
    return p ? atoll(p) : -1;
}

void mp_job_state(const char *phase, const char *tone, const char *mod, const char *value, const char *detail) {
    char path[MP_PATH], text[640];
    snprintf(text, sizeof text, "pid=%d\nstart=%lld\nphase=%s\ntone=%s\nmod=%s\nvalue=%s\ndetail=%s\nsince=%lld\n",
             (int)getpid(), start_time((int)getpid()), phase, tone, mod ? mod : "", value ? value : "", detail ? detail : "",
             (long long)time(NULL));
    mp_data_path(path, sizeof path, TG_MARKET_JOB_FILE);
    mp_write(path, text, strlen(text), 0644);
}

int mp_job_pid(void) {
    char path[MP_PATH], text[512];
    mp_data_path(path, sizeof path, TG_MARKET_JOB_FILE);
    if (mp_read(path, text, sizeof text) < 0) return 0;
    const char *p = strstr(text, "pid=");
    if (!p) return 0;
    long pid = strtol(p + 4, NULL, 10);
    if (pid <= 1) return 0;
    /* a pid that a later process reused is not the job: its start time differs */
    const char *q = strstr(text, "start=");
    long long was = q ? atoll(q + 6) : 0;
    long long now = start_time((int)pid);
    if (now < 0 || (was > 0 && now != was)) return 0;
    return (int)pid;
}

/* Seconds since the job last wrote its state: the page shows how long an install has run. */
long long mp_job_age(void) {
    char path[MP_PATH], text[512];
    mp_data_path(path, sizeof path, TG_MARKET_JOB_FILE);
    if (mp_read(path, text, sizeof text) < 0) return -1;
    const char *p = strstr(text, "since=");
    if (!p) return -1;
    long long since = atoll(p + 6);
    long long now = (long long)time(NULL);
    return since > 0 && now >= since ? now - since : 0;
}
