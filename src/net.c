// HTTP through the goggles' own libcurl (BoringSSL, 7.58): loaded with dlopen, since the build
// allows only libc, libdl, libm and liblog as link-time dependencies. TLS is checked against the
// bundle the mod ships, not a system store (the goggles have none): the proxy's certificate chain
// ends in GTS Root R4, and the catalog is only as trustworthy as that check.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mp.h"

typedef void CURL;
typedef int CURLcode;
typedef int CURLoption;

/* libcurl's option numbers (curl/curl.h, stable): the names are not available without the header */
#define OPT_URL 10002
#define OPT_WRITEFUNCTION 20011
#define OPT_WRITEDATA 10001
#define OPT_ERRORBUFFER 10010
#define OPT_FOLLOWLOCATION 52
#define OPT_MAXREDIRS 68
#define OPT_TIMEOUT 13
#define OPT_LOW_SPEED_LIMIT 19
#define OPT_LOW_SPEED_TIME 20
#define OPT_CONNECTTIMEOUT 78
#define OPT_CAINFO 10065
#define OPT_SSL_VERIFYPEER 64
#define OPT_SSL_VERIFYHOST 81
#define OPT_USERAGENT 10018
#define OPT_FAILONERROR 45
#define OPT_NOSIGNAL 99
#define CURL_ERROR_SIZE 256

typedef struct {
    void *lib;
    CURL *(*init)(void);
    void (*cleanup)(CURL *);
    CURLcode (*setopt)(CURL *, CURLoption, ...);
    CURLcode (*perform)(CURL *);
    const char *(*strerror)(CURLcode);
    CURLcode (*global_init)(long);
} curl_t;

static curl_t g_curl;

static int curl_load(char *err, size_t n) {
    if (g_curl.lib) return 0;
    /* resolve into a temporary table: a library that opens but lacks a symbol must not be
     * published, or the next call would use the half-filled table */
    curl_t t;
    memset(&t, 0, sizeof t);
    const char *names[] = { "libcurl.so", "libcurl.so.4", NULL };
    for (int i = 0; names[i] && !t.lib; i++) t.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!t.lib) { snprintf(err, n, "no libcurl on the goggles: %s", dlerror()); return -1; }
    t.init = (CURL *(*)(void))dlsym(t.lib, "curl_easy_init");
    t.cleanup = (void (*)(CURL *))dlsym(t.lib, "curl_easy_cleanup");
    t.setopt = (CURLcode (*)(CURL *, CURLoption, ...))dlsym(t.lib, "curl_easy_setopt");
    t.perform = (CURLcode (*)(CURL *))dlsym(t.lib, "curl_easy_perform");
    t.strerror = (const char *(*)(CURLcode))dlsym(t.lib, "curl_easy_strerror");
    t.global_init = (CURLcode (*)(long))dlsym(t.lib, "curl_global_init");
    if (!t.init || !t.cleanup || !t.setopt || !t.perform || !t.global_init) {
        snprintf(err, n, "libcurl lacks the symbols this mod uses");
        dlclose(t.lib);
        return -1;
    }
    /* 3 = CURL_GLOBAL_ALL: SSL and the Windows socket layer; harmless elsewhere */
    if (t.global_init(3) != 0) {
        snprintf(err, n, "curl_global_init failed");
        dlclose(t.lib);
        return -1;
    }
    g_curl = t;
    return 0;
}

typedef struct {
    char *data;
    size_t len, cap;
    int fd;
    size_t limit;
    int too_big;
    int failed;
} sink_t;

static size_t write_cb(char *p, size_t size, size_t nmemb, void *user) {
    sink_t *s = user;
    size_t k = size * nmemb;
    if (s->failed) return 0;
    if (k > s->limit - s->len) { s->too_big = 1; return 0; }
    if (s->fd >= 0) {
        for (size_t off = 0; off < k;) {
            ssize_t w = write(s->fd, p + off, k - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { s->failed = 1; return 0; }
            off += (size_t)w;
        }
        s->len += k;
        return k;
    }
    if (s->len + k + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 65536;
        while (cap < s->len + k + 1) cap *= 2;
        char *nb = realloc(s->data, cap);
        if (!nb) { s->failed = 1; return 0; }
        s->data = nb;
        s->cap = cap;
    }
    memcpy(s->data + s->len, p, k);
    s->len += k;
    s->data[s->len] = 0;
    return k;
}

/* One GET. body_path set: into that file; else into a malloc'd string. */
static int get(const char *url, const char *ca, const char *body_path, char **body, size_t *len, size_t limit,
               char *err, size_t n) {
    if (curl_load(err, n) < 0) return -1;
    sink_t s = { .fd = -1, .limit = limit };
    if (body_path) {
        s.fd = open(body_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (s.fd < 0) { snprintf(err, n, "cannot write %s: %s", body_path, strerror(errno)); return -1; }
    }
    CURL *c = g_curl.init();
    if (!c) {
        if (s.fd >= 0) { close(s.fd); unlink(body_path); }
        snprintf(err, n, "cannot start a request");
        return -1;
    }
    char eb[CURL_ERROR_SIZE] = "";
    g_curl.setopt(c, OPT_URL, url);
    g_curl.setopt(c, OPT_CAINFO, ca);
    g_curl.setopt(c, OPT_SSL_VERIFYPEER, 1L);
    g_curl.setopt(c, OPT_SSL_VERIFYHOST, 2L);
    g_curl.setopt(c, OPT_FOLLOWLOCATION, 1L);
    g_curl.setopt(c, OPT_MAXREDIRS, 5L);
    /* TG_PROXY_TIMEOUT_S bounds the connect and stall windows, not the whole download: a slow
     * but steady transfer must not time out. Abort only when the stream stalls below 1 kB/s
     * for that long. */
    g_curl.setopt(c, OPT_CONNECTTIMEOUT, (long)TG_PROXY_TIMEOUT_S);
    g_curl.setopt(c, OPT_LOW_SPEED_LIMIT, 1024L);
    g_curl.setopt(c, OPT_LOW_SPEED_TIME, (long)TG_PROXY_TIMEOUT_S);
    g_curl.setopt(c, OPT_USERAGENT, TG_PROXY_USER_AGENT);
    g_curl.setopt(c, OPT_FAILONERROR, 1L);
    g_curl.setopt(c, OPT_NOSIGNAL, 1L);
    g_curl.setopt(c, OPT_ERRORBUFFER, eb);
    g_curl.setopt(c, OPT_WRITEFUNCTION, write_cb);
    g_curl.setopt(c, OPT_WRITEDATA, &s);
    CURLcode rc = g_curl.perform(c);
    g_curl.cleanup(c);
    if (s.fd >= 0 && close(s.fd) < 0) s.failed = 1;
    if (rc != 0 || s.failed || s.too_big) {
        const char *why = s.too_big ? "the answer is larger than this mod accepts"
                          : s.failed ? "writing the answer failed"
                          : eb[0] ? eb : g_curl.strerror ? g_curl.strerror(rc) : "the request failed";
        snprintf(err, n, "%s", why);
        if (body_path) unlink(body_path);
        free(s.data);
        return -1;
    }
    if (body_path) return 0;
    if (!s.data) {
        s.data = calloc(1, 1);
        if (!s.data) { snprintf(err, n, "out of memory"); return -1; }
    }
    if (body) *body = s.data;
    else free(s.data);
    if (len) *len = s.len;
    return 0;
}

/* The listing: 4 MiB is far past the proxy's whole catalog; a hostile or broken answer is cut off. */
#define LISTING_MAX (4 * 1024 * 1024)

int mp_http_get(const char *url, const char *ca, char **body, size_t *len, char *err, size_t n) {
    return get(url, ca, NULL, body, len, LISTING_MAX, err, n);
}

/* A mod archive: at most what the plan allows one to be. */
int mp_http_get_file(const char *url, const char *ca, const char *path, char *err, size_t n) {
    return get(url, ca, path, NULL, NULL, (size_t)TG_INSTALL_MAX_ARCHIVE_BYTES, err, n);
}

void mp_http_free(char *body) { free(body); }

/* ---- zip: busybox's unzip, the only one on the goggles -------------------------------------- */

#define UNZIP TG_ZIP_UNZIP

/* A test points TG_ZIP_UNZIP at a host unzip through the environment: on the goggles it is busybox,
 * which takes the applet's name as its first argument; a plain unzip does not. */
static const char *unzip_path(int *applet) {
#ifdef TG_HOST
    const char *p = getenv("TG_ZIP_UNZIP");
    if (p && *p) { *applet = 0; return p; }
#endif
    *applet = 1;
    return TG_ZIP_UNZIP;
}

/* Run a program, capturing what it prints; its exit status in *status. */
static int run_capture(char *const argv[], char *out, size_t n, int *status) {
    int fds[2];
    if (pipe(fds) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);
    size_t used = 0;
    for (;;) {
        ssize_t r = read(fds[0], out + used, n - 1 - used);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        used += (size_t)r;
        if (used + 1 >= n) {
            char junk[512];
            while (read(fds[0], junk, sizeof junk) > 0) {}
            break;
        }
    }
    close(fds[0]);
    out[used] = 0;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (status) *status = st;
    return 0;
}

/* The sizes the archive's directory declares, summed; -1 when the listing cannot be read. It is the
 * archive's own claim, so it does not replace the measurement below: it stops an honest archive that
 * is simply too big before anything is written. */
static int declared_bytes(const char *zip, long long *total) {
    char out[65536];
    int applet = 1;
    const char *path = unzip_path(&applet);
    char *argv[5];
    int k = 0;
    argv[k++] = (char *)path;
    if (applet) argv[k++] = "unzip";
    argv[k++] = "-l";
    argv[k++] = (char *)zip;
    argv[k] = NULL;
    int st = 0;
    *total = 0;
    if (run_capture(argv, out, sizeof out, &st) < 0 || st != 0) return -1;
    /* one line per entry: the size first; the header and the totals line have other shapes */
    char *save = NULL;
    for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *p = line;
        while (*p == ' ') p++;
        if (!isdigit((unsigned char)*p)) continue;
        char *end = NULL;
        long long sz = strtoll(p, &end, 10);
        if (!end || sz < 0) continue;
        while (*end == ' ') end++;
        /* a date follows on an entry line; the totals line has dashes there */
        if (!isdigit((unsigned char)*end)) continue;
        *total += sz;
    }
    return 0;
}

/* busybox unzip writes what the archive says, so its size is the archive's own claim, not the plan's
 * (release.json is checked afterwards, and only the files it lists stay). The limit comes from the
 * mod's contract: an archive that declares more is refused before it is written, and one that
 * unpacks past it anyway is refused and its directory removed. */
int mp_zip_extract(const char *zip, const char *dir, char *err, size_t n) {
    long long declared = 0;
    if (declared_bytes(zip, &declared) < 0) { snprintf(err, n, "the archive's listing cannot be read"); return -1; }
    if (declared > (long long)TG_INSTALL_MAX_UNPACKED_BYTES) {
        snprintf(err, n, "the archive unpacks past %lld MB", (long long)TG_INSTALL_MAX_UNPACKED_BYTES / (1024 * 1024));
        return -1;
    }
    if (mp_mkdirs(dir, 0755) < 0) { snprintf(err, n, "cannot create %s: %s", dir, strerror(errno)); return -1; }
    pid_t pid = fork();
    if (pid < 0) { snprintf(err, n, "fork: %s", strerror(errno)); return -1; }
    if (pid == 0) {
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
        int applet = 1;
        const char *path = unzip_path(&applet);
        if (applet) execl(path, "busybox", "unzip", "-o", "-q", zip, "-d", dir, (char *)NULL);
        else execl(path, path, "-o", "-q", zip, "-d", dir, (char *)NULL);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    {
        long long total = 0;
        if (mp_tree_bytes(dir, &total) < 0) {
            /* without the measurement the limit is not established: do not keep the tree */
            mp_rm_rf(dir);
            snprintf(err, n, "the unpacked size cannot be measured");
            return -1;
        }
        if (total > (long long)TG_INSTALL_MAX_UNPACKED_BYTES) {
            mp_rm_rf(dir);
            snprintf(err, n, "the archive unpacks past %lld MB", (long long)TG_INSTALL_MAX_UNPACKED_BYTES / (1024 * 1024));
            return -1;
        }
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        snprintf(err, n, "the archive could not be unpacked");
        return -1;
    }
    return 0;
}
