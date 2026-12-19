// The proxy's listing (GET /repos) into what the page shows: one variant per mod and release,
// checked here against the goggles' own SDK, platform and firmware, because the proxy does not
// select for the device (docs/mod-proxy.md, "Data"). The last listing is saved, so the page opens
// without the network; a variant's compatibility is checked each time it is read, since the
// firmware may have changed under a saved listing.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mp.h"

static const char *ORG = "https://github.com/tinkerglass-org/";

void mp_catalog_free(mp_catalog *c) {
    for (int i = 0; i < c->n; i++) free(c->v[i].manifest);
    free(c->v);
    c->v = NULL;
    c->n = c->cap = 0;
    c->fetched = 0;
}

static int add(mp_catalog *c, mp_variant *v) {
    if (c->n == c->cap) {
        int cap = c->cap ? c->cap * 2 : 32;
        mp_variant *nv = realloc(c->v, (size_t)cap * sizeof *nv);
        if (!nv) return -1;
        c->v = nv;
        c->cap = cap;
    }
    c->v[c->n++] = *v;
    return 0;
}

/* A release is tagged for its mod's version: v1.2.3 or 1.2.3 */
static int tag_matches(const char *tag, const char *version) {
    return tag && (!strcmp(tag, version) || (tag[0] == 'v' && !strcmp(tag + 1, version)));
}

static int hex64(const char *s) {
    if (!s || strlen(s) != 64) return 0;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return 0;
    return 1;
}

/* docs/mods.md: a mod id starts with a letter, 2 to 32 of a-z, 0-9 and _ */
static int id_ok(const char *id) {
    size_t n = id ? strlen(id) : 0;
    if (n < 2 || n > 32 || !(id[0] >= 'a' && id[0] <= 'z')) return 0;
    for (size_t i = 1; i < n; i++)
        if (!((id[i] >= 'a' && id[i] <= 'z') || isdigit((unsigned char)id[i]) || id[i] == '_')) return 0;
    return 1;
}

/* Copy into a fixed field: -1 rather than a truncated value. A shortened range loses an OR
 * alternative or a bound, which would change what the manifest says. */
static int fit(char *dst, size_t n, const char *src) {
    size_t l = strlen(src);
    if (l >= n) return -1;
    memcpy(dst, src, l + 1);
    return 0;
}

/* The requirements and conflicts of a manifest, all of them or none: the host's schema has no
 * eight-entry limit, so a dropped entry would let a plan through that the host refuses. */
static int read_needs(const mp_jval *m, const char *key, mp_need *out, int *n) {
    const mp_jval *obj = mp_json_get(m, key);
    *n = 0;
    if (!obj) return 0;
    if (obj->t != MP_OBJ || obj->n > MP_MAX_REQ) return -1;
    for (int i = 0; i < obj->n; i++) {
        if (obj->items[i]->t != MP_STR) continue;
        if (fit(out[*n].id, sizeof out[0].id, obj->keys[i]) < 0 ||
            fit(out[*n].range, sizeof out[0].range, obj->items[i]->str) < 0)
            return -1;
        (*n)++;
    }
    return 0;
}

/* The listing's manifest: what the page shows and the device decides with. 0 when it is not a
 * schema 3 manifest of this mod at this tag. */
static int read_manifest(mp_variant *v, const mp_jval *m) {
    const char *id = mp_json_str(m, "id"), *version = mp_json_str(m, "version"), *sdk = mp_json_str(m, "sdk");
    const char *name = mp_json_str(m, "name"), *summary = mp_json_str(m, "summary");
    if (!id || !version || !sdk || !name || !summary) return -1;
    if (mp_json_int(m, "schema", 0) != 3 || strcmp(id, v->id) || !tag_matches(v->tag, version)) return -1;
    mp_ver parsed;
    if (mp_ver_parse(version, &parsed) < 0) return -1;
    if (fit(v->version, sizeof v->version, version) < 0 || fit(v->sdk, sizeof v->sdk, sdk) < 0) return -1;
    snprintf(v->name, sizeof v->name, "%s", name);
    snprintf(v->summary, sizeof v->summary, "%s", summary);
    const char *maturity = mp_json_str(m, "maturity");
    v->maturity = maturity && !strcmp(maturity, "beta") ? 1 : maturity && !strcmp(maturity, "alpha") ? 2
                : maturity && !strcmp(maturity, "eol") ? 3 : 0;
    const mp_jval *build = mp_json_get(m, "build"), *web = mp_json_get(m, "web");
    v->preload = build && mp_json_get(build, "preload") ? 1 : 0;
    v->bins = build && mp_json_get(build, "bins") ? 1 : 0;
    v->panel = web && mp_json_str(web, "panel") ? 1 : 0;
    /* what installing it adds to the goggles, shown before the install (docs/mods.md) */
    v->caps[0] = 0;
    const mp_jval *caps = mp_json_get(m, "capabilities");
    if (caps && caps->t == MP_ARR)
        for (int i = 0; i < caps->n; i++) {
            const mp_jval *cap = caps->items[i];
            if (cap->t != MP_STR) continue;
            size_t used = strlen(v->caps);
            snprintf(v->caps + used, sizeof v->caps - used, "%s%s", used ? "; " : "", cap->str);
        }
    v->nreq = v->nconf = 0;
    if (read_needs(m, "requires", v->req, &v->nreq) < 0) return -1;
    if (read_needs(m, "conflicts", v->conf, &v->nconf) < 0) return -1;
    return 0;
}

/* The goggles' own values: the SDK range, and the platform's firmware range. A firmware the matrix
 * does not know cannot be checked; the mod is offered then, as the host does with no firmware. */
static void compatibility(mp_variant *v, const mp_jval *manifest, const mp_env *e) {
    v->compatible = 1;
    v->why[0] = 0;
    if (!mp_satisfies(e->sdk, v->sdk)) {
        v->compatible = 0;
        snprintf(v->why, sizeof v->why, "needs SDK %s", v->sdk);
        return;
    }
    const mp_jval *plat = mp_json_get(manifest, "platforms");
    const char *range = plat && plat->t == MP_OBJ ? mp_json_str(plat, e->platform) : NULL;
    if (!range) {
        v->compatible = 0;
        snprintf(v->why, sizeof v->why, "not for %s", e->platform);
    } else if (e->firmware && !mp_satisfies(e->firmware, range)) {
        v->compatible = 0;
        snprintf(v->why, sizeof v->why, "needs firmware %s", range);
    }
}

/* One repository's listing; -1 when it is not shaped as docs/mod-proxy.md says (the whole listing
 * is then refused: a half-read catalog is not one to install from). */
static int read_repo(mp_catalog *c, const mp_jval *repo, const mp_env *e) {
    const char *url = mp_json_str(repo, "url");
    const mp_jval *releases = mp_json_get(repo, "releases");
    if (!url || strlen(url) >= sizeof c->v[0].src.url || strncmp(url, "https://github.com/", 19) ||
        !releases || releases->t != MP_ARR)
        return -1;
    for (int r = 0; r < releases->n; r++) {
        const mp_jval *rel = releases->items[r];
        const char *tag = mp_json_str(rel, "tag");
        long long release_id = mp_json_id(rel, "releaseId");
        const mp_jval *mods = mp_json_get(rel, "mods");
        if (!tag || strlen(tag) >= 64 || release_id <= 0 || !mods || mods->t != MP_OBJ) return -1;
        for (int k = 0; k < mods->n; k++) {
            const mp_jval *variants = mods->items[k];
            if (!id_ok(mods->keys[k]) || variants->t != MP_ARR) return -1;
            for (int i = 0; i < variants->n; i++) {
                const mp_jval *x = variants->items[i];
                const char *sha = mp_json_str(x, "sha256");
                const mp_jval *manifest = mp_json_get(x, "manifest");
                long long asset_id = mp_json_id(x, "assetId");
                double size = mp_json_num(x, "size", -1);
                if (!hex64(sha) || asset_id <= 0 || size < 0 || !manifest || manifest->t != MP_OBJ) return -1;
                if (mp_json_get(x, "yanked")) continue;   /* the proxy answers 410; nothing to offer */
                if (size > (double)TG_INSTALL_MAX_ARCHIVE_BYTES) continue;
                mp_variant v;
                memset(&v, 0, sizeof v);
                snprintf(v.id, sizeof v.id, "%s", mods->keys[k]);
                snprintf(v.src.url, sizeof v.src.url, "%s", url);
                snprintf(v.tag, sizeof v.tag, "%s", tag);
                snprintf(v.sha, sizeof v.sha, "%s", sha);
                v.size = (long long)size;
                v.release_id = release_id;
                v.asset_id = asset_id;
                if (read_manifest(&v, manifest) < 0) continue;   /* not a mod release: not for us */
                /* the manifest verbatim, for the page's details and the job's checks */
                v.manifest = malloc(65536);
                if (!v.manifest) return -1;
                if (mp_json_write(manifest, v.manifest, 65536) < 0) { free(v.manifest); return -1; }
                compatibility(&v, manifest, e);
                if (add(c, &v) < 0) { free(v.manifest); return -1; }
            }
        }
    }
    return 0;
}

/* A saved listing: {"fetched":<unix>,"repos":[…]}, the proxy's own array. */
static int read_listing(mp_catalog *c, const char *text, size_t len, const mp_env *e, char *err, size_t n) {
    char perr[MP_ERR] = "";
    mp_jval *root = mp_json_parse(text, len, perr, sizeof perr);
    if (!root) {
        snprintf(err, n, "the catalog is not JSON (%s)", perr);
        return -1;
    }
    const mp_jval *repos = mp_json_get(root, "repos"), *at = mp_json_get(root, "fetched");
    int ok = repos && repos->t == MP_ARR;
    for (int i = 0; ok && i < repos->n; i++)
        if (read_repo(c, repos->items[i], e) < 0) ok = 0;
    if (ok) c->fetched = at && at->t == MP_NUM ? (long)at->num : 0;
    mp_json_free(root);
    if (!ok) {
        snprintf(err, n, "the catalog does not match the proxy's API");
        return -1;
    }
    return 0;
}

int mp_catalog_load(mp_catalog *c) {
    char path[MP_PATH], *text = NULL;
    size_t len = 0;
    mp_data_path(path, sizeof path, TG_MARKET_STATE_FILE);
    if (mp_read_alloc(path, &text, &len) < 0) {
        snprintf(c->err, sizeof c->err, "no saved catalog");
        return -1;
    }
    mp_env e;
    mp_env_current(&e);
    int rc = read_listing(c, text, len, &e, c->err, sizeof c->err);
    free(text);
    if (rc < 0) mp_catalog_free(c);
    return rc;
}

int mp_catalog_fetch(mp_catalog *c, const mp_env *e, char *err, size_t n) {
    char url[200], *body = NULL, ca[MP_PATH];
    size_t len = 0;
    snprintf(url, sizeof url, "%s%s", TG_MOD_PROXY, TG_PROXY_REPOS_PATH);
    mp_current_path(ca, sizeof ca, TG_PROXY_CA);
    if (mp_http_get(url, ca, &body, &len, err, n) < 0) {
        snprintf(c->err, sizeof c->err, "%s", err);
        return -1;
    }
    mp_catalog next;
    memset(&next, 0, sizeof next);
    if (read_listing(&next, body, len, e, err, n) < 0) {
        mp_http_free(body);
        mp_catalog_free(&next);
        snprintf(c->err, sizeof c->err, "%s", err);
        return -1;
    }
    /* Saved as the proxy sent it (a body that is one object) under a header that adds when it was
     * read: the next open needs no network, and a re-read only replaces the whole file. The page
     * plans from the saved file, so a listing that cannot be saved is not one to show: it would
     * offer what the older file does not have. */
    char path[MP_PATH], head[64];
    mp_data_path(path, sizeof path, TG_MARKET_STATE_FILE);
    int h = snprintf(head, sizeof head, "{\"fetched\":%lld,\"repos\":", (long long)time(NULL));
    const char *repos = strstr(body, "\"repos\"");
    repos = repos ? strchr(repos, '[') : NULL;
    if (h <= 0 || !repos || len == 0 || body[len - 1] != '}') {
        mp_http_free(body);
        mp_catalog_free(&next);
        snprintf(err, n, "the proxy's answer is not a listing");
        snprintf(c->err, sizeof c->err, "%s", err);
        return -1;
    }
    size_t tail = (size_t)(body + len - repos);
    char *save = malloc((size_t)h + tail + 2);
    int saved = -1;
    if (save) {
        memcpy(save, head, (size_t)h);
        memcpy(save + h, repos, tail);   /* the array, up to and including the last } */
        save[h + tail] = '\n';
        mp_mkdirs(TG_PATH_DATA_ROOT "/" MP_MOD, TG_TREE_DATA_MODE);
        saved = mp_write(path, save, (size_t)h + tail + 1, 0644);
        free(save);
    }
    mp_http_free(body);
    if (saved < 0) {
        mp_catalog_free(&next);
        snprintf(err, n, "cannot save the catalog: %s", strerror(errno));
        snprintf(c->err, sizeof c->err, "%s", err);
        return -1;
    }
    next.fetched = (long)time(NULL);
    mp_catalog_free(c);
    *c = next;
    return 0;
}

/* The catalog's best variant of `id` that satisfies `range` (or * if NULL), compatible,
 * newest; the organization's repository first on a tie. */
const mp_variant *mp_catalog_pick(const mp_catalog *c, const char *id, const char *range) {
    const mp_variant *best = NULL;
    mp_ver best_v;
    for (int i = 0; i < c->n; i++) {
        const mp_variant *v = &c->v[i];
        if (strcmp(v->id, id) || !v->compatible) continue;
        if (range && !mp_satisfies(v->version, range)) continue;
        mp_ver ver;
        if (mp_ver_parse(v->version, &ver) < 0) continue;
        if (!best) { best = v; best_v = ver; continue; }
        int d = mp_ver_cmp(&ver, &best_v);
        /* one version, several variants (a digest each): the organization's repository first */
        if (d > 0 || (d == 0 && !strncmp(v->src.url, ORG, strlen(ORG)) && strncmp(best->src.url, ORG, strlen(ORG)))) {
            best = v;
            best_v = ver;
        }
    }
    return best;
}

int mp_catalog_ids(const mp_catalog *c, const char **ids, int max) {
    int n = 0;
    for (int i = 0; i < c->n && n < max; i++) {
        int seen = 0;
        for (int k = 0; k < n; k++) if (!strcmp(ids[k], c->v[i].id)) { seen = 1; break; }
        if (!seen) ids[n++] = c->v[i].id;
    }
    return n;
}

const char *mp_maturity_text(int m) {
    static const char *const names[] = { "stable", "beta", "alpha", "eol" };
    return m >= 0 && m < 4 ? names[m] : "stable";
}
