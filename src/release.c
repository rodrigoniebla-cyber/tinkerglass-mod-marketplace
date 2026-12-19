// One unpacked archive, checked the way the host checks a release (host/core/src/mod/release.ts),
// and the next version's tree built from the installed one: the same index, menu and settings
// files `tg mod apply` writes, so tgd's commit takes it exactly as a host install's stage.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "mp.h"

/* docs/mods.md: ids, versions and tags travel in the index's space-separated lines */
static int token(const char *s, size_t max) {
    size_t n = s ? strlen(s) : 0;
    if (!n || n > max) return 0;
    for (const char *p = s; *p; p++)
        if (*p <= 0x20 || *p >= 0x7f) return 0;
    return 1;
}

/* A relative install path: components of a-z A-Z 0-9 . _ -, no . or .. (bundle.ts's rule) */
static int relpath(const char *s) {
    size_t n = strlen(s);
    if (!n || n > TG_LIMIT_MAX_PATH) return 0;
    const char *c = s;
    for (;;) {
        const char *e = strchr(c, '/');
        size_t k = e ? (size_t)(e - c) : strlen(c);
        if (!k) return 0;
        for (size_t i = 0; i < k; i++) {
            char ch = c[i];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || isdigit((unsigned char)ch) || ch == '.' || ch == '_' || ch == '-'))
                return 0;
        }
        if ((k == 1 && c[0] == '.') || (k == 2 && c[0] == '.' && c[1] == '.')) return 0;
        if (!e) return 1;
        c = e + 1;
    }
}

static int hex64(const char *s) {
    if (!s || strlen(s) != 64) return 0;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return 0;
    return 1;
}

void mp_release_free(mp_release *r) {
    free(r->release);
    free(r->manifest);
    free(r->files.f);
    free(r->panel.f);
    memset(r, 0, sizeof *r);
}

static int add_file(mp_files *fs, const mp_file *f) {
    if (fs->n == fs->cap) {
        int cap = fs->cap ? fs->cap * 2 : 16;
        mp_file *nf = realloc(fs->f, (size_t)cap * sizeof *nf);
        if (!nf) return -1;
        fs->f = nf;
        fs->cap = cap;
    }
    fs->f[fs->n++] = *f;
    return 0;
}

/* A {path, size, sha256} entry */
static int panel_entry(const mp_jval *v, mp_file *f) {
    const char *path = mp_json_str(v, "path"), *sha = mp_json_str(v, "sha256");
    double size = mp_json_num(v, "size", -1);
    if (!path || !relpath(path) || !hex64(sha) || size < 0 || size > 9007199254740991.0) return -1;
    memset(f, 0, sizeof *f);
    snprintf(f->path, sizeof f->path, "%s", path);
    snprintf(f->sha, sizeof f->sha, "%s", sha);
    f->size = (long long)size;
    return 0;
}

/* The manifest's `assets` and build.images name what an assets/ file may be: any asset once the
 * manifest declares assets at all, else the built images (release.ts checks the same). */
static int asset_allowed(const mp_jval *m, const char *name) {
    const mp_jval *assets = mp_json_get(m, "assets");
    if (assets && assets->t == MP_ARR && assets->n) return 1;
    const mp_jval *build = mp_json_get(m, "build"), *images = build ? mp_json_get(build, "images") : NULL;
    if (images && images->t == MP_OBJ) {
        for (int i = 0; i < images->n; i++) if (!strcmp(images->keys[i], name)) return 1;
    }
    return 0;
}

/* Where release.json says a file goes, and whether its mode and label fit that place. */
static int classify(const mp_jval *m, const char *path, const char *mode, const char *label, const char *id) {
    size_t root = strlen(id) + 6;   /* "mods/" + id + "/" */
    if (strncmp(path, "mods/", 5) || strncmp(path + 5, id, strlen(id)) || path[5 + strlen(id)] != '/') return -1;
    const char *rel = path + root;
    char preload[128];
    snprintf(preload, sizeof preload, "%s.so", id);
    int is_preload = !strcmp(rel, preload) && mp_json_get(m, "build") && mp_json_get(mp_json_get(m, "build"), "preload");
    int is_bin = 0;
    if (!strncmp(rel, "bin/", 4)) {
        const mp_jval *build = mp_json_get(m, "build"), *bins = build ? mp_json_get(build, "bins") : NULL;
        is_bin = bins && bins->t == MP_OBJ && mp_json_get(bins, rel + 4) != NULL;
    }
    int is_asset = !strncmp(rel, "assets/", 7) && asset_allowed(m, rel + 7);
    if (!is_preload && !is_bin && !is_asset) return -1;
    const char *want_mode = is_bin ? "0755" : "0644";
    const char *want_label = is_bin ? "exec" : is_preload ? "lib" : "file";
    return !strcmp(mode, want_mode) && !strcmp(label, want_label) ? 0 : -1;
}

int mp_release_read(mp_release *r, const char *dir, const char *expect_id, const char *expect_version,
                    char *err, size_t n) {
    memset(r, 0, sizeof *r);
    snprintf(r->dir, sizeof r->dir, "%s", dir);
    char path[MP_PATH];
    snprintf(path, sizeof path, "%s/release.json", dir);
    if (mp_read_alloc(path, &r->release, NULL) < 0) { snprintf(err, n, "the archive has no release.json"); return -1; }
    char perr[MP_ERR] = "";
    mp_jval *root = mp_json_parse(r->release, strlen(r->release), perr, sizeof perr);
    if (!root) { snprintf(err, n, "release.json: %s", perr); mp_release_free(r); return -1; }
    const char *why = NULL;
    const mp_jval *files = mp_json_get(root, "files"), *manifest = mp_json_get(root, "manifest");
    const char *sdk = mp_json_str(root, "sdk");
    if (mp_json_int(root, "schema", 0) != 1 || !sdk || !manifest || !files || files->t != MP_ARR) {
        why = "release.json is not a mod release";
        goto bad;
    }
    /* the loader's rule: same major, no newer than the app (release.ts, sdkCompatible) */
    {
        mp_ver a, b;
        if (mp_ver_parse(sdk, &a) < 0 || mp_ver_parse(TG_SDK_VERSION, &b) < 0 || a.major != b.major || mp_ver_cmp(&a, &b) > 0) {
            why = "the release was built for another SDK";
            goto bad;
        }
    }
    const char *id = mp_json_str(manifest, "id"), *name = mp_json_str(manifest, "name");
    const char *version = mp_json_str(manifest, "version"), *msdk = mp_json_str(manifest, "sdk");
    if (mp_json_int(manifest, "schema", 0) != 3 || !id || !name || !version || !msdk || !token(id, 63) || !token(version, 63)) {
        why = "the archive's manifest is not a schema 3 manifest";
        goto bad;
    }
    if (expect_id && strcmp(id, expect_id)) { why = "the archive holds another mod"; goto bad; }
    if (expect_version && strcmp(version, expect_version)) { why = "the archive holds another version"; goto bad; }
    snprintf(r->id, sizeof r->id, "%s", id);
    snprintf(r->name, sizeof r->name, "%s", name);
    snprintf(r->version, sizeof r->version, "%s", version);
    snprintf(r->sdk, sizeof r->sdk, "%s", sdk);
    {
        char *text = malloc(65536);
        if (!text || mp_json_write(manifest, text, 65536) < 0) { free(text); why = "the manifest is too large"; goto bad; }
        r->manifest = text;
    }
    const mp_jval *web = mp_json_get(manifest, "web");
    int declares_panel = web && mp_json_str(web, "panel") != NULL;
    const mp_jval *panel = mp_json_get(root, "panel");
    if (declares_panel != (panel != NULL)) { why = "the release's panel does not match its manifest"; goto bad; }

    /* every listed file: present, the right size and digest, in a place its mode and label fit */
    for (int i = 0; i < files->n; i++) {
        mp_file f;
        const char *mode = mp_json_str(files->items[i], "mode"), *label = mp_json_str(files->items[i], "label");
        if (panel_entry(files->items[i], &f) < 0 || !mode || !label ||
            classify(manifest, f.path, mode, label, id) < 0) { why = "a release file is not where its mode and label belong"; goto bad; }
        for (int k = 0; k < r->files.n; k++) if (!strcmp(r->files.f[k].path, f.path)) { why = "a release lists a file twice"; goto bad; }
        snprintf(f.mode, sizeof f.mode, "%s", mode);
        snprintf(f.label, sizeof f.label, "%s", label);
        char p[MP_PATH], hex[65];
        long long size = 0;
        snprintf(p, sizeof p, "%s/files/%s", dir, f.path);
        if (mp_sha256_file(p, hex, &size) < 0) { snprintf(err, n, "the archive lacks %s", f.path); mp_json_free(root); mp_release_free(r); return -1; }
        if (size != f.size || strcmp(hex, f.sha)) { snprintf(err, n, "the digest of %s does not match release.json", f.path); mp_json_free(root); mp_release_free(r); return -1; }
        if (add_file(&r->files, &f) < 0) { why = "out of memory"; goto bad; }
    }
    /* a preload and every binary the manifest builds are in it (release.ts) */
    {
        const mp_jval *build = mp_json_get(manifest, "build");
        char pre[MP_PATH];
        snprintf(pre, sizeof pre, "mods/%s/%s.so", id, id);
        int found = 0;
        for (int i = 0; i < r->files.n; i++) if (!strcmp(r->files.f[i].path, pre)) found = 1;
        if (build && mp_json_get(build, "preload") && !found) { why = "the preload library is missing"; goto bad; }
        const mp_jval *bins = build ? mp_json_get(build, "bins") : NULL;
        for (int i = 0; bins && bins->t == MP_OBJ && i < bins->n; i++) {
            char b[MP_PATH];
            snprintf(b, sizeof b, "mods/%s/bin/%s", id, bins->keys[i]);
            found = 0;
            for (int k = 0; k < r->files.n; k++) if (!strcmp(r->files.f[k].path, b)) found = 1;
            if (!found) { why = "a binary the manifest builds is missing"; goto bad; }
        }
    }
    /* the panel: every file listed, present and checked; the entry among them */
    if (panel) {
        const char *entry = mp_json_str(panel, "entry");
        const mp_jval *pf = mp_json_get(panel, "files");
        if (!entry || !pf || pf->t != MP_ARR || !pf->n) { why = "the panel's metadata is incomplete"; goto bad; }
        for (int i = 0; i < pf->n; i++) {
            mp_file f;
            if (panel_entry(pf->items[i], &f) < 0) { why = "a panel file is not a path, size and digest"; goto bad; }
            for (int k = 0; k < r->panel.n; k++) if (!strcmp(r->panel.f[k].path, f.path)) { why = "the panel lists a file twice"; goto bad; }
            char p[MP_PATH], hex[65];
            long long size = 0;
            snprintf(p, sizeof p, "%s/panel/%s", dir, f.path);
            if (mp_sha256_file(p, hex, &size) < 0 || size != f.size || strcmp(hex, f.sha)) {
                why = "a panel file does not match release.json";
                goto bad;
            }
            if (add_file(&r->panel, &f) < 0) { why = "out of memory"; goto bad; }
        }
        int found = 0;
        for (int i = 0; i < r->panel.n; i++) if (!strcmp(r->panel.f[i].path, entry)) found = 1;
        if (!found) { why = "the panel's entry file is not in it"; goto bad; }
        r->has_panel = 1;
    }
    /* the screenshots the manifest names: present, and nothing else in the archive */
    {
        const mp_jval *images = mp_json_get(manifest, "images");
        for (int i = 0; images && images->t == MP_ARR && i < images->n; i++) {
            const mp_jval *img = images->items[i];
            if (img->t != MP_STR || !relpath(img->str)) { why = "a screenshot path is invalid"; goto bad; }
            char p[MP_PATH];
            snprintf(p, sizeof p, "%s/images/%s", dir, img->str);
            if (!mp_exists(p)) { why = "a screenshot the manifest names is missing"; goto bad; }
        }
    }
    /* the tree's release.json is written from this record: refuse a release that cannot fit it
     * here, where it is read, rather than in staging after the download */
    {
        char meta[TG_INSTALL_MAX_META_BYTES];
        if (mp_release_meta(r, meta, sizeof meta) < 0) { why = "the release's metadata is too large"; goto bad; }
    }
    mp_json_free(root);
    return 0;
bad:
    mp_json_free(root);
    mp_release_free(r);
    snprintf(err, n, "%s", why);
    return -1;
}

void mp_release_path(char *out, size_t n, const char *id) {
    snprintf(out, n, "mods/%s/%s", id, TG_FILE_MOD_RELEASE);
}

/* The release.json an installed tree carries for a marketplace install (compose.ts, addMod): the
 * plan's identity around the archive's own release metadata. The host's installed.ts reads the
 * "mod" as a release meta with a schema 3 manifest, and it must equal the manifest the index's
 * mod line names. */
/* The installed tree's release.json (compose.ts): the archive's own release.json — schema, SDK,
 * manifest, files, panel — under "mod", with the identity the plan downloaded it by around it. */
int mp_release_meta(const mp_release *r, char *out, size_t n) {
    char err[MP_ERR];
    mp_jval *root = mp_json_parse(r->release, strlen(r->release), err, sizeof err);
    if (!root) return -1;
    char *modtext = malloc(65536);
    if (!modtext || mp_json_write(root, modtext, 65536) < 0) {
        free(modtext);
        mp_json_free(root);
        return -1;
    }
    int k = snprintf(out, n,
                     "{\"schema\":1,\"source\":\"%s\",\"tag\":\"%s\",\"releaseId\":%lld,\"assetId\":%lld,\"sha256\":\"%s\",\"mod\":%s}\n",
                     r->source, r->tag, r->release_id, r->asset_id, r->sha, modtext);
    free(modtext);
    mp_json_free(root);
    return k > 0 && (size_t)k < n ? 0 : -1;
}
