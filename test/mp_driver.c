// The marketplace's pure parts for the host tests (mp.test.ts): the JSON reader and writer, SemVer
// ranges, the proxy listing, the installed set, a plan, one unpacked release and the next version's
// stage. Commands come from stdin, one per line, fields tab-separated; each answer ends with a "--"
// line. Device paths are under $TG_ROOT (util.c), which `root` sets.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mp.h"
#include "index.h"       /* tgd's own loader, so a stage's index is checked by the code that takes it */

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

static int fields(char *line, char **f, int max) {
    int n = 0;
    char *p = line;
    while (n < max) {
        f[n++] = p;
        char *t = strchr(p, '\t');
        if (!t) break;
        *t = 0;
        p = t + 1;
    }
    return n;
}

static void cmd_json(const char *text) {
    char err[MP_ERR] = "";
    mp_jval *j = mp_json_parse(text, strlen(text), err, sizeof err);
    if (!j) { out("err %s", err); return; }
    char *w = malloc(65536);
    if (!w || mp_json_write(j, w, 65536) < 0) out("err too large");
    else out("ok %s", w);
    free(w);
    mp_json_free(j);
}

static void cmd_installed(void) {
    mp_installed in;
    char err[MP_ERR] = "";
    if (mp_installed_read(&in, TG_PATH_CURRENT, err, sizeof err) < 0) { out("err %s", err); return; }
    out("version %s id %s sdk %s rc %s ram %d", in.version, in.id, in.sdk, in.rc, mp_installed_is_ram());
    for (int i = 0; i < in.nmods; i++) {
        const mp_mod *m = &in.mod[i];
        printf("mod\t%s\t%s\t%s\t%.8s\t%s\t", m->id, m->version, m->kind, m->sha, m->src);
        for (int k = 0; k < m->nreq; k++) printf("%s%s=%s", k ? "," : "", m->req[k].id, m->req[k].range);
        printf("\t");
        for (int k = 0; k < m->nconf; k++) printf("%s%s=%s", k ? "," : "", m->conf[k].id, m->conf[k].range);
        printf("\n");
    }
    mp_installed_free(&in);
}

static void cmd_catalog(void) {
    mp_catalog c;
    memset(&c, 0, sizeof c);
    if (mp_catalog_load(&c) < 0) { out("err %s", c.err); return; }
    out("fetched %ld n %d", c.fetched, c.n);
    for (int i = 0; i < c.n; i++) {
        const mp_variant *v = &c.v[i];
        printf("v\t%s\t%s\t%.8s\t%d\t%s\t%s\t%s\t%d\n", v->id, v->version, v->sha, v->compatible, v->why, v->src.url,
               mp_maturity_text(v->maturity), (int)(v->size / 1024));
    }
    const mp_variant *pick = mp_catalog_pick(&c, "network", NULL);
    out("pick network %s", pick ? pick->version : "-");
    mp_catalog_free(&c);
}

static void print_plan(const mp_plan *p, const char *err) {
    if (err) { out("err %s", err); return; }
    out("n %d bytes %lld", p->n, mp_plan_bytes(p));
    for (int i = 0; i < p->n; i++) {
        const mp_target *t = &p->t[i];
        out("t %s %s from=%s update=%d size=%lld sha=%.8s tag=%s src=%s", t->id, t->version, t->from[0] ? t->from : "-",
            t->update, t->size, t->sha, t->tag, t->source);
    }
}

static void cmd_plan(const char *id) {
    mp_catalog c;
    mp_installed in;
    mp_plan p;
    mp_env e;
    char err[MP_ERR] = "";
    memset(&c, 0, sizeof c);
    if (mp_catalog_load(&c) < 0) { out("err catalog: %s", c.err); return; }
    if (mp_installed_read(&in, TG_PATH_CURRENT, err, sizeof err) < 0) { out("err %s", err); mp_catalog_free(&c); return; }
    mp_env_current(&e);
    int rc = mp_plan_make(&p, &c, &in, &e, !strcmp(id, "-") ? NULL : id, err, sizeof err);
    print_plan(&p, rc < 0 ? err : NULL);
    mp_installed_free(&in);
    mp_catalog_free(&c);
}

static void cmd_planfile(const char *path) {
    mp_catalog c;
    mp_installed in;
    mp_plan p, q;
    mp_env e;
    char err[MP_ERR] = "";
    memset(&c, 0, sizeof c);
    if (mp_catalog_load(&c) < 0) { out("err catalog: %s", c.err); return; }
    if (mp_installed_read(&in, TG_PATH_CURRENT, err, sizeof err) < 0) { out("err %s", err); mp_catalog_free(&c); return; }
    mp_env_current(&e);
    if (mp_plan_make(&p, &c, &in, &e, NULL, err, sizeof err) < 0) { out("err %s", err); goto done; }
    if (mp_plan_write(&p, path) < 0) { out("err write"); goto done; }
    if (mp_plan_read(&q, path, err, sizeof err) < 0) { out("err read %s", err); goto done; }
    if (q.n != p.n) { out("err count %d %d", q.n, p.n); goto done; }
    for (int i = 0; i < p.n; i++)
        if (strcmp(p.t[i].id, q.t[i].id) || strcmp(p.t[i].version, q.t[i].version) || strcmp(p.t[i].sha, q.t[i].sha) ||
            strcmp(p.t[i].source, q.t[i].source) || strcmp(p.t[i].from, q.t[i].from) || p.t[i].size != q.t[i].size ||
            p.t[i].release_id != q.t[i].release_id || p.t[i].asset_id != q.t[i].asset_id) {
            out("err target %d", i);
            goto done;
        }
    out("ok %d", q.n);
done:
    mp_installed_free(&in);
    mp_catalog_free(&c);
}

static void cmd_release(const char *dir, const char *id, const char *version) {
    mp_release r;
    char err[MP_ERR] = "";
    if (mp_release_read(&r, dir, *id ? id : NULL, *version ? version : NULL, err, sizeof err) < 0) {
        out("err %s", err);
        return;
    }
    out("ok %s %s sdk %s files %d panel %d", r.id, r.version, r.sdk, r.files.n, r.has_panel);
    for (int i = 0; i < r.files.n; i++) out("f %s %s %s %lld %.8s", r.files.f[i].path, r.files.f[i].mode, r.files.f[i].label,
                                            r.files.f[i].size, r.files.f[i].sha);
    for (int i = 0; i < r.panel.n; i++) out("p %s", r.panel.f[i].path);
    char meta[66000];
    if (mp_release_meta(&r, meta, sizeof meta) == 0) {
        char *nl = strchr(meta, '\n');
        if (nl) *nl = 0;
        out("meta %s", meta);
    }
    mp_release_free(&r);
}

/* The stage from the installed tree and these release dirs: its index, menu and settings, and every
 * file with its digest, so the test can check the id and the order itself. */
static void cmd_stage(const char *stage, char **dirs, int ndirs, const char *want) {
    mp_installed in;
    mp_release *rels = calloc((size_t)(ndirs ? ndirs : 1), sizeof *rels);
    char err[MP_ERR] = "";
    int n = 0, rc = -1;
    char dir[96] = "";
    if (!rels) { out("err oom"); return; }
    if (mp_installed_read(&in, TG_PATH_CURRENT, err, sizeof err) < 0) { out("err %s", err); free(rels); return; }
    for (int i = 0; i < ndirs; i++) {
        if (mp_release_read(&rels[i], dirs[i], NULL, NULL, err, sizeof err) < 0) { out("err release %d: %s", i, err); goto done; }
        if (i == 0) {
            snprintf(rels[i].source, sizeof rels[i].source, "%s", "https://github.com/tinkerglass-org/tinkerglass-mod-test");
            snprintf(rels[i].tag, sizeof rels[i].tag, "v%s", rels[i].version);
            mp_sha256_hex("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 64, rels[i].sha);
            rels[i].release_id = 11;
            rels[i].asset_id = 22;
        }
        n++;
    }
    if (mp_stage_build(stage, &in, rels, n, dir, sizeof dir, err, sizeof err) < 0) { out("err %s", err); goto done; }
    out("dir %s", dir);
    if (*want) {
        char p[MP_PATH], *text = NULL;
        snprintf(p, sizeof p, "%s/%s", stage, want);
        if (mp_read_alloc(p, &text, NULL) == 0) {
            out("--- %s", want);
            out("%s", text);
            free(text);
        }
    }
    rc = 0;
done:
    for (int i = 0; i < n; i++) mp_release_free(&rels[i]);
    free(rels);
    mp_installed_free(&in);
    (void)rc;
}

int main(void) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    static char text[65536];
    while ((len = getline(&line, &cap, stdin)) >= 0) {
        if (len && line[len - 1] == '\n') line[--len] = 0;
        if (!len || line[0] == '#') continue;
        char *f[64];
        int n = fields(line, f, 64);
        if (!strcmp(f[0], "root") && n >= 2) {
            setenv("TG_ROOT", f[1], 1);
            setenv("TG_FIRMWARE", n >= 3 ? f[2] : "1.0.1600", 1);
        } else if (!strcmp(f[0], "json") && n >= 2) {
            snprintf(text, sizeof text, "%s", f[1]);
            cmd_json(text);
        } else if (!strcmp(f[0], "cmp") && n >= 3) {
            mp_ver a, b;
            if (mp_ver_parse(f[1], &a) < 0 || mp_ver_parse(f[2], &b) < 0) out("err version");
            else out("%d", mp_ver_cmp(&a, &b));
        } else if (!strcmp(f[0], "sat") && n >= 3) {
            out("%d", mp_satisfies(f[1], f[2]));
        } else if (!strcmp(f[0], "installed")) {
            cmd_installed();
        } else if (!strcmp(f[0], "catalog")) {
            cmd_catalog();
        } else if (!strcmp(f[0], "plan") && n >= 2) {
            cmd_plan(f[1]);
        } else if (!strcmp(f[0], "planfile") && n >= 2) {
            cmd_planfile(f[1]);
        } else if (!strcmp(f[0], "planread") && n >= 2) {
            mp_plan q;
            char err[MP_ERR] = "";
            if (mp_plan_read(&q, f[1], err, sizeof err) < 0) out("err %s", err);
            else print_plan(&q, NULL);
        } else if (!strcmp(f[0], "release") && n >= 4) {
            cmd_release(f[1], f[2], f[3]);
        } else if (!strcmp(f[0], "stage") && n >= 2) {
            cmd_stage(f[1], f + 3, n - 3, n >= 3 ? f[2] : "");
        } else if (!strcmp(f[0], "extract") && n >= 3) {
            char err[MP_ERR] = "";
            if (mp_zip_extract(f[1], f[2], err, sizeof err) < 0) out("err %s", err);
            else out("ok");
        } else if (!strcmp(f[0], "idxcheck") && n >= 2) {
            idx_t x;
            char err[300] = "";
            if (idx_load(&x, f[1], err, sizeof err) < 0) { out("err %s", err); }
            else {
                out("ok %s %s files %d mods %d preload %d", x.version, x.id, x.nfiles, x.nmods, x.npreload);
                idx_free(&x);
            }
        } else if (!strcmp(f[0], "sha") && n >= 2) {
            char hex[65];
            mp_sha256_hex(f[1], strlen(f[1]), hex);
            out("%s", hex);
        } else {
            out("err unknown command %s", f[0]);
        }
        out("--");
    }
    free(line);
    return 0;
}
