// The installed set: the version's index (device/runtime/tgd/index.h), and for each mod its
// release.json, which carries the manifest's requirements and the digest it came from. Everything
// the next version's tree keeps comes from here.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/mount.h>       /* struct statfs for the host build */
#else
#include <sys/statfs.h>
#endif
#include "mp.h"

void mp_installed_free(mp_installed *in) {
    free(in->index);
    memset(in, 0, sizeof *in);
}

const char *mp_installed_version(const mp_installed *in, const char *id) {
    for (int i = 0; i < in->nmods; i++) if (!strcmp(in->mod[i].id, id)) return in->mod[i].version;
    return NULL;
}

/* A RAM try mounts a tmpfs over the vendor root: tgd's own test (install.c, tgd_is_ram). */
int mp_installed_is_ram(void) {
    char path[MP_PATH];
    mp_current_path(path, sizeof path, NULL);
    struct statfs st;
    return statfs(path, &st) == 0 && (unsigned long)st.f_type == 0x01021994UL;   /* TMPFS_MAGIC */
}

/* The id line of the version current now: 0 with it in out, -1 when there is no index to read. The
 * job compares it with the id it built the stage from, so another install's version is not
 * overwritten by a stage built from an older one. */
int mp_installed_id(char *out, size_t n) {
    char path[MP_PATH];
    mp_current_path(path, sizeof path, TG_FILE_INDEX);
    char *text = NULL;
    if (mp_read_alloc(path, &text, NULL) < 0) return -1;
    int rc = -1;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "id ", 3)) continue;
        snprintf(out, n, "%s", line + 3);
        rc = 0;
        break;
    }
    free(text);
    return rc;
}

/* A mod's release.json: its manifest's requires/conflicts, and the digest it was built from (absent
 * for a local build: `{"local":true,...}`). */
static void read_release(mp_installed *in, mp_mod *m, const char *root) {
    (void)in;
    char path[MP_PATH];
    snprintf(path, sizeof path, "%s/mods/%s/%s", root, m->id, TG_FILE_MOD_RELEASE);
    char *text = NULL;
    if (mp_read_alloc(path, &text, NULL) < 0) return;
    char err[MP_ERR];
    mp_jval *j = mp_json_parse(text, strlen(text), err, sizeof err);
    free(text);
    if (!j) return;
    const char *sha = mp_json_str(j, "sha256");
    if (sha && strlen(sha) == 64) snprintf(m->sha, sizeof m->sha, "%s", sha);
    const char *src = mp_json_str(j, "source");
    if (src) snprintf(m->src, sizeof m->src, "%s", src);
    const mp_jval *mod = mp_json_get(j, "mod"), *man = mod ? mp_json_get(mod, "manifest") : NULL;
    if (man && man->t == MP_OBJ) {
        /* a manifest that does not fit is read as one with no requirements: it still has a version
         * to update from, and a dropped requirement must not pass for a satisfied one */
        const mp_jval *req = mp_json_get(man, "requires"), *conf = mp_json_get(man, "conflicts");
        int ok = (req ? req->n : 0) <= MP_MAX_REQ && (conf ? conf->n : 0) <= MP_MAX_REQ;
        for (int i = 0; ok && req && req->t == MP_OBJ && i < req->n; i++) {
            if (req->items[i]->t != MP_STR) continue;
            ok = strlen(req->keys[i]) < sizeof m->req[0].id && strlen(req->items[i]->str) < sizeof m->req[0].range;
            if (!ok) break;
            snprintf(m->req[m->nreq].id, sizeof m->req[0].id, "%s", req->keys[i]);
            snprintf(m->req[m->nreq].range, sizeof m->req[0].range, "%s", req->items[i]->str);
            m->nreq++;
        }
        for (int i = 0; ok && conf && conf->t == MP_OBJ && i < conf->n; i++) {
            if (conf->items[i]->t != MP_STR) continue;
            ok = strlen(conf->keys[i]) < sizeof m->conf[0].id && strlen(conf->items[i]->str) < sizeof m->conf[0].range;
            if (!ok) break;
            snprintf(m->conf[m->nconf].id, sizeof m->conf[0].id, "%s", conf->keys[i]);
            snprintf(m->conf[m->nconf].range, sizeof m->conf[0].range, "%s", conf->items[i]->str);
            m->nconf++;
        }
        if (!ok) m->nreq = m->nconf = 0;
    }
    mp_json_free(j);
}

/* One line of the index: "file <path> <mode> <label> <sha256> <size>" and the rest are checked as
 * tgd checks them (index.c), because a stage built from a bad one would be refused there. */
static int split(char *line, char *f[8], int max) {
    int n = 0;
    char *p = line;
    while (n < max) {
        f[n++] = p;
        char *sp = strchr(p, ' ');
        if (!sp) break;
        *sp = 0;
        p = sp + 1;
    }
    return n;
}

int mp_installed_read(mp_installed *in, const char *root, char *err, size_t n) {
    memset(in, 0, sizeof *in);
#ifdef TG_HOST
    /* the host build's tree is under $TG_ROOT (util.c) */
    const char *pre = getenv("TG_ROOT");
    snprintf(in->root, sizeof in->root, "%s%s", pre && *pre ? pre : "", root);
#else
    snprintf(in->root, sizeof in->root, "%s", root);
#endif
    char path[MP_PATH];
    snprintf(path, sizeof path, "%s/%s", in->root, TG_FILE_INDEX);
    if (mp_read_alloc(path, &in->index, NULL) < 0) {
        snprintf(err, n, "the installed index is unreadable: %s", strerror(errno));
        return -1;
    }
    char *copy = strdup(in->index), *save = NULL;
    int header = 0, files = 0;
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!*line) continue;
        char *f[8];
        int k = split(line, f, 8);
        if (!header) {
            if (k != 2 || strcmp(f[0], "tinkerglass-index") || atoi(f[1]) != TG_INDEX_FORMAT) {
                snprintf(err, n, "the installed index is not format %d", TG_INDEX_FORMAT);
                goto bad;
            }
            header = 1;
            continue;
        }
        if (!strcmp(f[0], "version") && k == 2) snprintf(in->version, sizeof in->version, "%s", f[1]);
        else if (!strcmp(f[0], "id") && k == 2) snprintf(in->id, sizeof in->id, "%s", f[1]);
        else if (!strcmp(f[0], "sdk") && k == 2) snprintf(in->sdk, sizeof in->sdk, "%s", f[1]);
        else if (!strcmp(f[0], "file") && k == 6) {
            if (++files > TG_LIMIT_MAX_FILES) { snprintf(err, n, "the installed index has too many files"); goto bad; }
        } else if (!strcmp(f[0], "mod") && k == 4) {
            if (in->nmods >= MP_MAX_MODS) { snprintf(err, n, "the installed index has too many mods"); goto bad; }
            mp_mod *m = &in->mod[in->nmods++];
            memset(m, 0, sizeof *m);
            snprintf(m->id, sizeof m->id, "%s", f[1]);
            snprintf(m->version, sizeof m->version, "%s", f[2]);
            snprintf(m->kind, sizeof m->kind, "%s", f[3]);
        } else if ((!strcmp(f[0], "boot_rc") || !strcmp(f[0], "rc")) && k == 2)
            snprintf(in->rc, sizeof in->rc, "%s", f[1]);
        /* preload and dir lines are rebuilt from the mods that stay */
    }
    if (!header || !in->version[0] || !in->id[0]) {
        free(copy);
        snprintf(err, n, "the installed index lacks its version or id");
        goto bad;
    }
    free(copy);
    for (int i = 0; i < in->nmods; i++)
        if (strcmp(in->mod[i].kind, "core")) read_release(in, &in->mod[i], in->root);
    return 0;
bad:
    mp_installed_free(in);
    return -1;
}
