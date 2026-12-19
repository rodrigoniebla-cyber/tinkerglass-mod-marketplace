// What the page offers and what an install changes: the newest compatible release of a mod that is
// not installed, of an installed one when the catalog's is newer, and the requirements an install
// pulls in. A plan is refused unless the whole set holds together afterwards: every requirement and
// conflict of every mod in the result — installed ones that stay and the plan's — is checked with
// the same SemVer rules the host's plan uses (host/core/src/mod/plan.ts).
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "mp.h"

#define PLAN_HEADER "tinkerglass-marketplace-plan"
#define PLAN_FORMAT 1

int mp_plan_has(const mp_plan *p, const char *id) {
    for (int i = 0; i < p->n; i++) if (!strcmp(p->t[i].id, id)) return 1;
    return 0;
}

long long mp_plan_bytes(const mp_plan *p) {
    long long sum = 0;
    for (int i = 0; i < p->n; i++) sum += p->t[i].size;
    return sum;
}

static const char *installed_version(const mp_installed *in, const char *id) {
    for (int i = 0; i < in->nmods; i++) if (!strcmp(in->mod[i].id, id)) return in->mod[i].version;
    return NULL;
}

static int add_target(mp_plan *p, const mp_variant *v, const mp_installed *in) {
    if (mp_plan_has(p, v->id)) return 0;
    if (p->n >= MP_MAX_TARGETS) return -1;
    mp_target *t = &p->t[p->n++];
    memset(t, 0, sizeof *t);
    snprintf(t->id, sizeof t->id, "%s", v->id);
    snprintf(t->version, sizeof t->version, "%s", v->version);
    snprintf(t->tag, sizeof t->tag, "%s", v->tag);
    snprintf(t->sha, sizeof t->sha, "%s", v->sha);
    snprintf(t->source, sizeof t->source, "%s", v->src.url);
    t->size = v->size;
    t->release_id = v->release_id;
    t->asset_id = v->asset_id;
    const char *from = installed_version(in, v->id);
    if (from) snprintf(t->from, sizeof t->from, "%s", from);
    t->update = from != NULL;
    return 0;
}

/* The version `id` has in the result: the plan's, else the installed one. */
static const char *result_version(const mp_plan *p, const mp_installed *in, const char *id) {
    for (int i = 0; i < p->n; i++) if (!strcmp(p->t[i].id, id)) return p->t[i].version;
    return installed_version(in, id);
}

/* A mod's requirements in the result: the plan's catalog variant for a target, the installed
 * release.json's for a kept mod. */
static void needs_of(const mp_plan *p, const mp_catalog *c, const mp_installed *in, const char *id,
                     const mp_variant **v, const mp_mod **m) {
    *v = NULL;
    *m = NULL;
    for (int i = 0; i < p->n; i++)
        if (!strcmp(p->t[i].id, id))
            for (int k = 0; k < c->n; k++)
                if (!strcmp(c->v[k].id, id) && !strcmp(c->v[k].sha, p->t[i].sha)) { *v = &c->v[k]; return; }
    for (int i = 0; i < in->nmods; i++) if (!strcmp(in->mod[i].id, id)) *m = &in->mod[i];
}

/* One requirement (or conflict) of `by` against the result: 1 holds, 0 is a conflict, -1 is a
 * missing requirement the caller may add from the catalog. */
static int check_one(const mp_plan *p, const mp_installed *in, const char *by, const char *id,
                     const char *range, int conflict, char *why, size_t wn) {
    const char *have = result_version(p, in, id);
    if (conflict) {
        if (have && mp_satisfies(have, range)) {
            snprintf(why, wn, "%s conflicts with %s %s (the goggles would have %s)", by, id, range, have);
            return 0;
        }
        return 1;
    }
    if (!have) {
        snprintf(why, wn, "%s needs %s (%s)", by, id, range);
        return -1;
    }
    if (!mp_satisfies(have, range)) {
        snprintf(why, wn, "%s needs %s %s; the goggles would have %s", by, id, range, have);
        return 0;
    }
    return 1;
}

/* Check the whole result, adding a missing requirement from the catalog when a compatible variant
 * of it fits, then check again. 0 when the plan can be installed. */
static int close_plan(mp_plan *p, const mp_catalog *c, const mp_installed *in, char *err, size_t n) {
    char ids[MP_MAX_MODS + MP_MAX_TARGETS][64];
    for (int pass = 0; pass <= MP_MAX_TARGETS; pass++) {
        int changed = 0, nids = 0;
        for (int i = 0; i < in->nmods && nids < MP_MAX_MODS + MP_MAX_TARGETS; i++)
            snprintf(ids[nids++], sizeof ids[0], "%s", in->mod[i].id);
        for (int i = 0; i < p->n && nids < MP_MAX_MODS + MP_MAX_TARGETS; i++)
            snprintf(ids[nids++], sizeof ids[0], "%s", p->t[i].id);
        for (int i = 0; i < nids; i++) {
            const mp_variant *v;
            const mp_mod *m;
            needs_of(p, c, in, ids[i], &v, &m);
            const mp_need *req = v ? v->req : m ? m->req : NULL;
            const mp_need *conf = v ? v->conf : m ? m->conf : NULL;
            int nreq = v ? v->nreq : m ? m->nreq : 0;
            int nconf = v ? v->nconf : m ? m->nconf : 0;
            for (int r = 0; r < nconf; r++) {
                char why[MP_ERR];
                if (check_one(p, in, ids[i], conf[r].id, conf[r].range, 1, why, sizeof why) == 0) {
                    snprintf(err, n, "%s", why);
                    return -1;
                }
            }
            for (int r = 0; r < nreq; r++) {
                char why[MP_ERR];
                int ok = check_one(p, in, ids[i], req[r].id, req[r].range, 0, why, sizeof why);
                if (ok == 0) { snprintf(err, n, "%s", why); return -1; }
                if (ok > 0) continue;
                /* a core module is the platform's: the catalog has no variant of it */
                if (!strncmp(req[r].id, "core.", 5)) {
                    snprintf(err, n, "%s: the platform does not have it", why);
                    return -1;
                }
                const mp_variant *dep = mp_catalog_pick(c, req[r].id, req[r].range);
                if (!dep) {
                    snprintf(err, n, "%s: the catalog has no version that fits", why);
                    return -1;
                }
                if (add_target(p, dep, in) < 0) { snprintf(err, n, "too many mods to install at once"); return -1; }
                mp_log('I', "marketplace", "%s needs %s %s: adding %s %s", ids[i], req[r].id, req[r].range,
                       dep->id, dep->version);
                changed = 1;
            }
        }
        if (!changed) return 0;
    }
    snprintf(err, n, "the requirements cannot be satisfied");
    return -1;
}

/* The catalog's newest compatible variant of an installed mod, when it is newer. Only a release from
 * the repository the installed one came from counts: the same id in another repository is another
 * mod, and its release.json would not describe what is on the goggles. */
static const mp_variant *update_for(const mp_catalog *c, const mp_installed *in, const mp_mod *m) {
    (void)in;
    /* a repository-installed mod names its repository; a local build has none, and its digest
     * alone is not proof of origin: it is not updated from the catalog */
    if (strcmp(m->kind, "mod") || !m->sha[0] || !m->src[0]) return NULL;
    mp_ver have, best_v;
    if (mp_ver_parse(m->version, &have) < 0) return NULL;
    const mp_variant *best = NULL;
    for (int k = 0; k < c->n; k++) {
        const mp_variant *v = &c->v[k];
        if (strcmp(v->id, m->id) || !v->compatible || !strcmp(v->sha, m->sha)) continue;
        if (strcmp(m->src, v->src.url)) continue;
        mp_ver ver;
        if (mp_ver_parse(v->version, &ver) < 0) continue;
        if (!best || mp_ver_cmp(&ver, &best_v) > 0) { best = v; best_v = ver; }
    }
    if (!best || mp_ver_cmp(&best_v, &have) <= 0) return NULL;
    return best;
}

int mp_plan_updates(mp_plan *p, const mp_catalog *c, const mp_installed *in) {
    memset(p, 0, sizeof *p);
    for (int i = 0; i < in->nmods; i++) {
        const mp_variant *v = update_for(c, in, &in->mod[i]);
        if (v && add_target(p, v, in) < 0) return -1;
    }
    return 0;
}

int mp_plan_make(mp_plan *p, const mp_catalog *c, const mp_installed *in, const mp_env *e,
                 const char *id, char *err, size_t n) {
    (void)e;
    memset(p, 0, sizeof *p);
    if (!id) {
        if (mp_plan_updates(p, c, in) < 0) { snprintf(err, n, "too many updates at once"); return -1; }
        if (!p->n) { snprintf(err, n, "every mod is up to date"); return -1; }
    } else {
        const mp_mod *m = NULL;
        for (int i = 0; i < in->nmods; i++) if (!strcmp(in->mod[i].id, id)) m = &in->mod[i];
        const mp_variant *v;
        if (m) {
            /* an installed mod moves within its own repository: another repository's mod of the
             * same id is another mod (its release.json would not describe what is installed) */
            v = update_for(c, in, m);
            if (!v) {
                snprintf(err, n, "%s %s is installed; the catalog has nothing newer from its repository", id, m->version);
                return -1;
            }
        } else {
            v = mp_catalog_pick(c, id, NULL);
            if (!v) { snprintf(err, n, "the catalog does not have %s for this firmware", id); return -1; }
            if (!v->compatible) {
                snprintf(err, n, "%s %s is not for these goggles: %s", v->id, v->version, v->why);
                return -1;
            }
        }
        if (add_target(p, v, in) < 0) { snprintf(err, n, "too many mods to install at once"); return -1; }
    }
    if (close_plan(p, c, in, err, n) < 0) { p->n = 0; return -1; }
    return 0;
}

/* One line per target, the source last because it is the only field that could hold anything:
 * "target <id> <version> <tag> <sha> <size> <release_id> <asset_id> <from|-> <source>" */
int mp_plan_write(const mp_plan *p, const char *path) {
    size_t cap = 128 + (size_t)p->n * 600;
    char *buf = malloc(cap);
    if (!buf) return -1;
    size_t off = (size_t)snprintf(buf, cap, "%s %d\n", PLAN_HEADER, PLAN_FORMAT);
    for (int i = 0; i < p->n; i++) {
        const mp_target *t = &p->t[i];
        off += (size_t)snprintf(buf + off, cap - off, "target %s %s %s %s %lld %lld %lld %s %s\n", t->id, t->version,
                                t->tag, t->sha, t->size, t->release_id, t->asset_id, t->from[0] ? t->from : "-",
                                t->source);
    }
    int rc = mp_write(path, buf, off, 0644);
    free(buf);
    return rc;
}

int mp_plan_read(mp_plan *p, const char *path, char *err, size_t n) {
    memset(p, 0, sizeof *p);
    char *text = NULL;
    if (mp_read_alloc(path, &text, NULL) < 0) { snprintf(err, n, "no plan to install"); return -1; }
    char *save = NULL;
    int header = 0;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *f[11];
        int k = 0;
        char *q = line;
        while (k < 11 && q && *q) {
            f[k++] = q;
            char *sp = strchr(q, ' ');
            if (sp) { *sp = 0; q = sp + 1; } else q = NULL;
        }
        if (!header) {
            if (k != 2 || strcmp(f[0], PLAN_HEADER) || atoi(f[1]) != PLAN_FORMAT) {
                snprintf(err, n, "the plan is not format %d", PLAN_FORMAT);
                free(text);
                return -1;
            }
            header = 1;
            continue;
        }
        if (strcmp(f[0], "target") || k < 9) continue;
        if (p->n >= MP_MAX_TARGETS) { snprintf(err, n, "the plan has too many mods"); free(text); return -1; }
        mp_target *t = &p->t[p->n++];
        memset(t, 0, sizeof *t);
        snprintf(t->id, sizeof t->id, "%s", f[1]);
        snprintf(t->version, sizeof t->version, "%s", f[2]);
        snprintf(t->tag, sizeof t->tag, "%s", f[3]);
        snprintf(t->sha, sizeof t->sha, "%s", f[4]);
        t->size = atoll(f[5]);
        t->release_id = atoll(f[6]);
        t->asset_id = atoll(f[7]);
        if (strcmp(f[8], "-")) snprintf(t->from, sizeof t->from, "%s", f[8]);
        if (k == 10) snprintf(t->source, sizeof t->source, "%s", f[9]);
        t->update = t->from[0] != 0;
        if (!t->id[0] || strlen(t->sha) != 64 || !t->source[0]) {
            snprintf(err, n, "the plan has an incomplete line");
            free(text);
            return -1;
        }
    }
    free(text);
    if (!header || !p->n) { snprintf(err, n, "the plan has nothing to install"); return -1; }
    return 0;
}
