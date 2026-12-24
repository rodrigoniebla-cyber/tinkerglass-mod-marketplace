// One install, as the transaction a host runs: download every target's archive, check it against
// the proxy's digest, unpack and check it against its own release.json, build the next version's
// tree in an upload stage and let the running tgd commit it — so /vendor is written by tgd alone —
// then switch the running session to it and settle it once it reports healthy, or revert.
//
// The job is a copy of this program under data/marketplace/: the switch stops every program that
// runs from the install area, and the job must outlive that to settle or revert the version it
// installed.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mp.h"

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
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

static int jbool(const mp_jval *o, const char *key) {
    const mp_jval *v = mp_json_get(o, key);
    return v && v->t == MP_BOOL && v->b;
}

/* The last non-empty line of tgd's output: what tgd_fail printed. */
static void last_line(const char *out, char *dst, size_t n) {
    const char *end = out + strlen(out);
    while (end > out && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) end--;
    const char *start = end;
    while (start > out && start[-1] != '\n') start--;
    size_t k = (size_t)(end - start);
    if (k >= n) k = n - 1;
    memcpy(dst, start, k);
    dst[k] = 0;
}

/* `installed <dir>[ in RAM] (install id <id>, previous <prev>)[; …]`: tgd's cmd_commit line. Leaves
 * each `dst*` empty when its marker is missing. `prev` of "none" is reported as empty. */
static void parse_installed(const char *out, char *dir, size_t dn, char *id, size_t in, char *prev, size_t pn) {
    const char *p;
    dir[0] = id[0] = prev[0] = 0;
    if ((p = strstr(out, "installed "))) {
        p += 10;
        size_t k = strcspn(p, " \t\r\n(");
        if (k > 0 && k < dn) { memcpy(dir, p, k); dir[k] = 0; }
    }
    if ((p = strstr(out, "install id "))) {
        p += 11;
        size_t k = strcspn(p, " ,)\r\n");
        if (k > 0 && k < in) { memcpy(id, p, k); id[k] = 0; }
    }
    if ((p = strstr(out, "previous "))) {
        p += 9;
        size_t k = strcspn(p, ",)\r\n");
        while (k > 0 && p[k - 1] == ' ') k--;
        if (k > 0 && k < pn) { memcpy(prev, p, k); prev[k] = 0; }
        if (!strcmp(prev, "none")) prev[0] = 0;
    }
}

/* JSON-escape `in` into `out` (minimal: " and \ and control chars). */
static void json_escape(char *out, size_t n, const char *in) {
    size_t o = 0;
    for (; *in && o + 2 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) { if (o + 6 >= n) break; o += (size_t)snprintf(out + o, n - o, "\\u%04x", c); }
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

/* `<current>/bin/tgd <args…>`. tgd prints plain text and reports via exit status (0 ok, 1 fail,
 * 2 usage, 3 partly done; AGENTS.md); its commit line names the install id, dir and previous.
 * Builds a synthetic JSON for the rest of the job (the old wire format) so each caller reads the
 * same keys whether or not the next tgd is reworked. */
static int tgd_call(char *const args[], mp_jval **j, char *err, size_t n) {
    *j = NULL;
    char bin[MP_PATH];
    mp_current_path(bin, sizeof bin, TG_FILE_TGD);
    char *argv[8];
    int k = 0;
    argv[k++] = bin;
    int is_commit = *args && !strcmp(*args, "commit");
    for (; *args && k < 7; args++) argv[k++] = *args;
    argv[k] = NULL;
    char out[8192];
    int st = 0;
    if (run_capture(argv, out, sizeof out, &st) < 0) { snprintf(err, n, "cannot run tgd: %s", strerror(errno)); return -1; }
    int exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    char jerr[MP_ERR] = "", esc[600];
    char json[1024];
    /* 0 done; 3 partly done — commit still names the receipt the job can act on */
    if (exit_code == 0 || exit_code == 3) {
        char dir[128], id[64], prev[128];
        parse_installed(out, dir, sizeof dir, id, sizeof id, prev, sizeof prev);
        if (is_commit && id[0] && dir[0]) {
            char line[256];
            last_line(out, line, sizeof line);
            json_escape(esc, sizeof esc, exit_code == 3 ? line : "");
            snprintf(json, sizeof json, "{\"ok\":%s,\"install_id\":\"%s\",\"dir\":\"%s\",\"previous\":\"%s\",\"boot_start\":true%s%s%s}",
                     exit_code == 0 ? "true" : "false", id, dir, prev, exit_code == 3 ? ",\"error\":\"" : "", exit_code == 3 ? esc : "", exit_code == 3 ? "\"" : "");
        } else {
            snprintf(json, sizeof json, "{\"ok\":true}");
        }
    } else {
        char line[600];
        last_line(out, line, sizeof line);
        if (!line[0]) snprintf(line, sizeof line, "tgd exited with status %d", exit_code);
        json_escape(esc, sizeof esc, line);
        snprintf(json, sizeof json, "{\"ok\":false,\"error\":\"%s\"}", esc);
    }
    *j = mp_json_parse(json, strlen(json), jerr, sizeof jerr);
    if (!*j) { snprintf(err, n, "cannot parse tgd answer: %s", jerr[0] ? jerr : "unknown"); return -1; }
    if (!jbool(*j, "ok")) {
        const char *why = mp_json_str(*j, "error");
        snprintf(err, n, "%s", why ? why : "tgd refused");
        return -1;
    }
    return 0;
}

/* The proxy's archive route (docs/mod-proxy.md): the repository's path under the proxy, then the
 * release, mod and digest the listing gave. */
static int archive_url(const mp_target *t, char *out, size_t n) {
    static const char *const github = "https://github.com/";
    if (strncmp(t->source, github, strlen(github))) return -1;
    int k = snprintf(out, n, "%s/repos/github.com/%s/-/releases/%s/mods/%s/variants/%s/archive", TG_MOD_PROXY,
                     t->source + strlen(github), t->tag, t->id, t->sha);
    return k > 0 && (size_t)k < n ? 0 : -1;
}

/* The session's file: "mode=… tgd=<pid> ui=<pid> started=<ms> healthy=0|1 dir=<dir>"; it counts
 * while the session holds its lock (tgc_session_running). */
typedef struct {
    int running, healthy;
    char dir[128];
} session_t;

static void session_read(session_t *s) {
    memset(s, 0, sizeof *s);
    char lock[MP_PATH], path[MP_PATH], line[256];
    snprintf(lock, sizeof lock, "%s/%s.lock", TG_PATH_RUN, TG_FILE_SESSION);
    int fd = open(lock, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        s->running = flock(fd, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK;
        close(fd);
    }
    snprintf(path, sizeof path, "%s/%s", TG_PATH_RUN, TG_FILE_SESSION);
    if (mp_read(path, line, sizeof line) < 0) return;
    const char *h = strstr(line, "healthy="), *d = strstr(line, " dir=");
    s->healthy = h && h[8] == '1';
    if (d) {
        d += 5;
        size_t k = strcspn(d, " \r\n");
        if (k >= sizeof s->dir) k = sizeof s->dir - 1;
        memcpy(s->dir, d, k);
        s->dir[k] = 0;
    }
}

static void state(const char *phase, const char *tone, const char *mod, const char *value, const char *detail) {
    mp_job_state(phase, tone, mod, value, detail);
    /* the Home row reads the status file, not the job's state; the popup may have closed before this
     * job's last word, so the terminal result goes there too (the popup rewrites it while it is open) */
    if (!strcmp(phase, "done")) mp_status(tone, value, detail);
    else if (!strcmp(phase, "failed")) mp_status(tone, "Install failed", detail);
}

/* Ask the running session to switch to the installed version; 1 when it took the request. */
static int request_switch(void) {
    char p[MP_PATH];
    snprintf(p, sizeof p, "%s/%s", TG_PATH_RUN, TG_FILE_SWITCH_REQ);
    if (mp_write(p, "switch\n", 7, 0644) < 0) return 0;
    for (int i = 0; i < 30; i++) {
        sleep_ms(100);
        if (!mp_exists(p)) return 1;
    }
    unlink(p);
    return 0;
}

/* Whether the platform starts at power-on: the marker tgd plants when armed. */
static int boot_armed(void) {
    char p[MP_PATH];
    snprintf(p, sizeof p, "%s/%s", TG_PATH_STATE, TG_FILE_ARMED);
    return mp_exists(p);
}

/* The new version's health: the session runs it and reports healthy=1. tgd's own check comes
 * TG_LIMIT_HEALTH_CHECK_S after the UI starts, so the wait is that plus the settle budget. */
static int wait_healthy(const char *dir, int settle_s) {
    long long t0 = now_ms();
    long long deadline = (long long)(TG_LIMIT_HEALTH_CHECK_S + settle_s) * 1000;
    session_t s;
    for (;;) {
        long long gone = now_ms() - t0;
        session_read(&s);
        if (s.running && s.healthy && !strcmp(s.dir, dir)) return 0;
        if (gone > deadline) return -1;
        char value[64];
        snprintf(value, sizeof value, "%lld s", gone / 1000);
        state("health", "blue", "", value, "waiting for the new version");
        sleep_ms(TG_INSTALL_POLL_MS);
    }
}

int mp_job_run(const char *plan_path) {
    mp_plan plan;
    mp_installed in;
    mp_release *rels = NULL;
    char err[MP_ERR] = "";
    char stage[MP_PATH] = "", install_id[33] = "", newdir[96] = "", previous[96] = "";
    int rc = -1;

    memset(&plan, 0, sizeof plan);
    memset(&in, 0, sizeof in);
    signal(SIGPIPE, SIG_IGN);
    /* the lock mp_job_start took: held to the end, so a second install cannot start meanwhile */
    state("start", "blue", "", "Starting", "");

    if (mp_plan_read(&plan, plan_path, err, sizeof err) < 0) goto failed;
    if (mp_installed_is_ram()) {
        snprintf(err, sizeof err, "the mods run from a RAM try; restart the goggles to install for good");
        goto failed;
    }
    if (mp_installed_read(&in, TG_PATH_CURRENT, err, sizeof err) < 0) goto failed;
    {
        session_t s;
        session_read(&s);
        if (!s.running) {
            snprintf(err, sizeof err, "the mods are not running; start them from the menu, then install");
            goto failed;
        }
    }

    /* every archive first: a plan whose downloads do not all check out changes nothing */
    char ca[MP_PATH], dl[MP_PATH];
    mp_current_path(ca, sizeof ca, TG_PROXY_CA);
    mp_data_path(dl, sizeof dl, TG_MARKET_DOWNLOADS);
    if (mp_mkdirs(dl, TG_TREE_DATA_MODE) < 0) {
        snprintf(err, sizeof err, "cannot create %s: %s", dl, strerror(errno));
        goto failed;
    }
    rels = calloc((size_t)plan.n, sizeof *rels);
    if (!rels) { snprintf(err, sizeof err, "out of memory"); goto failed; }
    for (int i = 0; i < plan.n; i++) {
        const mp_target *t = &plan.t[i];
        char value[64], detail[200], url[400], dir[MP_PATH], zip[MP_PATH];
        snprintf(value, sizeof value, "%d of %d", i + 1, plan.n);
        snprintf(detail, sizeof detail, "%s %s", t->id, t->version);
        state("download", "blue", t->id, value, detail);
        if (archive_url(t, url, sizeof url) < 0) {
            snprintf(err, sizeof err, "%s is not a GitHub repository", t->source);
            goto failed;
        }
        snprintf(dir, sizeof dir, "%s/%s-%.8s", dl, t->id, t->sha);
        snprintf(zip, sizeof zip, "%s/archive.zip", dir);
        mp_rm_rf(dir);
        if (mp_mkdirs(dir, TG_TREE_DATA_MODE) < 0) {
            snprintf(err, sizeof err, "cannot create %s: %s", dir, strerror(errno));
            goto failed;
        }
        mp_log('I', "marketplace", "downloading %s %s (%lld KB)", t->id, t->version, t->size / 1024);
        if (mp_http_get_file(url, ca, zip, err, sizeof err) < 0) goto failed;
        char hex[65];
        long long size = 0;
        if (mp_sha256_file(zip, hex, &size) < 0) {
            snprintf(err, sizeof err, "cannot read the archive of %s", t->id);
            goto failed;
        }
        if (strcmp(hex, t->sha)) {
            snprintf(err, sizeof err, "the archive of %s does not match the catalog's digest", t->id);
            goto failed;
        }
        if (mp_zip_extract(zip, dir, err, sizeof err) < 0) goto failed;
        unlink(zip);
        if (mp_release_read(&rels[i], dir, t->id, t->version, err, sizeof err) < 0) {
            mp_rm_rf(dir);
            goto failed;
        }
        snprintf(rels[i].source, sizeof rels[i].source, "%s", t->source);
        snprintf(rels[i].tag, sizeof rels[i].tag, "%s", t->tag);
        snprintf(rels[i].sha, sizeof rels[i].sha, "%s", t->sha);
        rels[i].release_id = t->release_id;
        rels[i].asset_id = t->asset_id;
        mp_log('I', "marketplace", "%s %s checked (%d files)", t->id, t->version, rels[i].files.n);
    }

    /* the next version's tree, in the platform's upload area: tgd takes it from there */
    state("build", "blue", plan.n == 1 ? plan.t[0].id : "", "Building", plan.n == 1 ? plan.t[0].id : "the new version");
    {
        unsigned char rnd[8];
        if (getentropy(rnd, sizeof rnd) < 0) { snprintf(err, sizeof err, "no randomness for the stage name"); goto failed; }
        char hex[17];
        for (size_t i = 0; i < sizeof rnd; i++) snprintf(hex + 2 * i, 3, "%02x", rnd[i]);
        snprintf(stage, sizeof stage, "%s/%s/%s", TG_PATH_TMP, MP_MOD, hex);
    }
    {
        char dir[96];
        if (mp_stage_build(stage, &in, rels, plan.n, dir, sizeof dir, err, sizeof err) < 0) goto failed;
        mp_log('I', "marketplace", "stage %s for %s", stage, dir);
    }

    state("commit", "blue", plan.n == 1 ? plan.t[0].id : "", "Installing", "the new version is written now");
    int boot_start = 0;
    /* the stage was built from the version that was current when the job started: if another install
     * published one meanwhile, committing would bring its own base back and drop that install. The
     * check and the commit are not one lock (tgd takes it inside commit), so this narrows the window
     * and refuses rather than overwrites */
    {
        char now[16] = "";
        if (mp_installed_id(now, sizeof now) == 0 && strcmp(now, in.id)) {
            snprintf(err, sizeof err, "another version was installed while this one was prepared; open the marketplace again");
            goto failed;
        }
    }
    {
        mp_jval *j = NULL;
        char *args[] = { "commit", stage, NULL };
        int rc = tgd_call(args, &j, err, sizeof err);
        const char *id = j ? mp_json_str(j, "install_id") : NULL, *d = j ? mp_json_str(j, "dir") : NULL;
        const char *p = j ? mp_json_str(j, "previous") : NULL;
        /* tgd can publish the new version and then fail (a sync or remount error after the swap): its
         * answer still names the receipt, so the job switches, checks and can revert that version
         * instead of leaving it current with nothing to act on */
        if (id && strlen(id) == 32 && d) {
            snprintf(install_id, sizeof install_id, "%s", id);
            snprintf(newdir, sizeof newdir, "%s", d);
            if (p) snprintf(previous, sizeof previous, "%s", p);
            boot_start = jbool(j, "boot_start");
            if (rc) mp_log('W', "marketplace", "commit reported an error after publishing %s (%s): checking it", newdir, install_id);
        } else if (rc) {
            mp_json_free(j);
            goto failed;
        } else {
            mp_json_free(j);
            snprintf(err, sizeof err, "tgd committed without an install ID: not switching, settling or reverting it");
            goto failed;
        }
        mp_json_free(j);
    }
    stage[0] = 0;
    (void)boot_start;   /* commit armed boot start; the new version comes up on the next reboot */
    mp_log('I', "marketplace", "committed %s (%s): takes effect on next reboot", newdir, install_id);

    /* no session switch, no settle: an install mid-session makes the stock UI lag while the mods
     * are reloaded in place. The commit is on /vendor and boot start is armed, so the new version
     * comes up on the next normal reboot; if the user reboots and it is healthy, tgd auto-settles
     * on the boot-start path (if not, it reverts). */
    {
        char value[128], detail[128];
        if (plan.n == 1) {
            snprintf(value, sizeof value, "%s %s", plan.t[0].id, plan.t[0].version);
            snprintf(detail, sizeof detail, "%s; reboot to apply", plan.t[0].update ? "update saved" : "installed");
        } else {
            snprintf(value, sizeof value, "%d mods", plan.n);
            snprintf(detail, sizeof detail, "saved; reboot to apply");
        }
        state("done", "green", plan.n == 1 ? plan.t[0].id : "", value, detail);
        mp_log('I', "marketplace", "%s saved; reboot to apply", newdir);
    }
    rc = 0;
    goto done;

failed:
    mp_log('E', "marketplace", "install failed: %s", err);
    state("failed", "red", plan.n > 0 ? plan.t[0].id : "", "Install failed", err);
    if (stage[0]) mp_rm_rf(stage);
    /* a committed version that did not become healthy goes back to the one before it; the revert
     * stops the session it restores, so the previous version has to be started again (install.ts) */
    if (install_id[0] && previous[0]) {
        mp_jval *j = NULL;
        char why[MP_ERR];
        char *args[] = { "revert", newdir, install_id, previous, NULL };
        mp_log('W', "marketplace", "reverting to %s", previous);
        if (tgd_call(args, &j, why, sizeof why) < 0) {
            mp_log('E', "marketplace", "revert: %s", why);
            snprintf(err, sizeof err, "the new version did not become healthy and the rollback failed: %s", why);
        } else {
            /* the host takes the swap even when revert also reports a cleanup error: the previous
             * version is current, so it is started again */
            int swapped = jbool(j, "swapped");
            if (swapped) {
                char bin[MP_PATH];
                mp_current_path(bin, sizeof bin, TG_FILE_TGD);
                char *start[] = { bin, "start", "--detach", NULL };
                char out[512];
                int st = 0;
                if (run_capture(start, out, sizeof out, &st) < 0 || st != 0) {
                    mp_log('E', "marketplace", "the previous version is in place but did not start");
                    snprintf(err, sizeof err, "the new version did not become healthy; %s is in place but did not start", previous);
                } else {
                    mp_log('I', "marketplace", "started %s again", previous);
                }
            }
        }
        mp_json_free(j);
    }
done:
    if (rels) for (int i = 0; i < plan.n; i++) mp_release_free(&rels[i]);
    free(rels);
    mp_installed_free(&in);
    /* the archives' scratch dirs go once the stage has taken what it needs from them */
    {
        char dl[MP_PATH];
        mp_data_path(dl, sizeof dl, TG_MARKET_DOWNLOADS);
        mp_rm_rf(dl);
    }
    return rc;
}

/* Start the job in a copy of this program under data/: the switch stops everything that runs from
 * the install area, and the job has to outlive it to settle or revert what it installed.
 *
 * The pipe's write end is close-on-exec: the parent reads EOF when the worker's exec succeeds and a
 * byte when it fails, so a failed launch is reported here instead of the popup showing an older
 * job's result. */
int mp_job_start(const char *plan_path) {
    char dir[MP_PATH], copy[MP_PATH], lock[MP_PATH];
    snprintf(dir, sizeof dir, "%s/%s", TG_PATH_DATA, MP_MOD);
    if (mp_mkdirs(dir, TG_TREE_DATA_MODE) < 0) return -1;
    mp_data_path(copy, sizeof copy, TG_MARKET_JOB_COPY);
    if (mp_copy("/proc/self/exe", copy, 0755) < 0) return -1;
    /* one install at a time: the worker keeps this lock (it is not close-on-exec) until it exits,
     * so a second OK while the first is starting up is refused instead of racing it */
    mp_data_path(lock, sizeof lock, TG_MARKET_JOB_LOCK);
    int lk = open(lock, O_RDWR | O_CREAT, 0644);
    if (lk < 0) return -1;
    if (flock(lk, LOCK_EX | LOCK_NB) < 0) { close(lk); errno = EBUSY; return -1; }
    int ready[2];
    if (pipe2(ready, O_CLOEXEC) < 0) { close(lk); return -1; }
    pid_t pid = fork();
    if (pid < 0) { close(lk); close(ready[0]); close(ready[1]); return -1; }
    if (pid == 0) {
        close(ready[0]);
        pid_t mid = fork();
        if (mid != 0) {   /* the intermediate child only reports the worker's fork */
            if (mid < 0) { if (write(ready[1], "e", 1) < 0) {} _exit(1); }
            _exit(0);
        }
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
            if (nul > 2) close(nul);
        }
        execl(copy, copy, "--job", plan_path, (char *)NULL);
        if (write(ready[1], "e", 1) < 0) {}
        _exit(127);
    }
    close(ready[1]);
    char b = 0;
    ssize_t got;
    do { got = read(ready[0], &b, 1); } while (got < 0 && errno == EINTR);
    close(ready[0]);
    waitpid(pid, NULL, 0);
    close(lk);   /* the worker holds it; this closes only the parent's descriptor */
    return got == 0 ? 0 : -1;
}
