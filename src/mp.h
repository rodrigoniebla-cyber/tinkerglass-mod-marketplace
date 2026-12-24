/*
 * The marketplace: install and update mods on the goggles themselves, from the mod proxy
 * (docs/mod-proxy.md). The app lists what the proxy serves; an install downloads the archive,
 * checks it against the proxy's digest, unpacks it, builds the next version's tree in an upload
 * stage and lets the running tgd commit it — the transaction `tg mod apply` runs from a host — so
 * /vendor is written by tgd alone. The install itself runs in a copy of this program under data/,
 * because the session's switch stops every program that runs from the install area.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef MP_H
#define MP_H

#include <stddef.h>
#include <stdio.h>

#include "tg_contract.h"
#include "tg_marketplace_contract.h"

#define MP_MOD "marketplace"
#define MP_PATH 512
#define MP_MAX_MODS 64
#define MP_MAX_REQ 64
#define MP_MAX_TARGETS 24
#define MP_ERR 300

/* ---- json ------------------------------------------------------------------------------- */

typedef enum { MP_NULL, MP_BOOL, MP_NUM, MP_STR, MP_ARR, MP_OBJ } mp_jtype;

typedef struct mp_jval {
    mp_jtype t;
    int b;
    double num;
    char *str;                    /* MP_STR: UTF-8 as given; not necessarily NUL-terminated if embedded NULs exist */
    size_t len;                   /* MP_STR: decoded byte length (excluding any trailing NUL) */
    struct mp_jval **items;       /* MP_ARR, MP_OBJ values */
    char **keys;                  /* MP_OBJ keys, parallel to items */
    size_t *klens;                /* MP_OBJ: each key's decoded length, for keys with an embedded NUL */
    int n, cap;
} mp_jval;

mp_jval *mp_json_parse(const char *text, size_t len, char *err, size_t n);
void mp_json_free(mp_jval *v);
const mp_jval *mp_json_get(const mp_jval *obj, const char *key);
const char *mp_json_str(const mp_jval *obj, const char *key);
double mp_json_num(const mp_jval *obj, const char *key, double dflt);
int mp_json_int(const mp_jval *obj, const char *key, int dflt);
/* a positive integer id as the proxy sends it: 0 when missing, negative or not a number */
long long mp_json_id(const mp_jval *obj, const char *key);
/* compact JSON into out; -1 when it does not fit */
int mp_json_write(const mp_jval *v, char *out, size_t n);

/* ---- versions and ranges: the subset of SemVer the manifests and the catalog use ---------- */

typedef struct {
    int major, minor, patch;
    char pre[32];
} mp_ver;

int mp_ver_parse(const char *s, mp_ver *v);
/* <0, 0, >0: numeric parts, a pre-release below its release; two different pre-releases of one
 * release compare equal (a development build's hash has no order) */
int mp_ver_cmp(const mp_ver *a, const mp_ver *b);
/* `^1.2.0`, `>=0.3.0 <1.0.0`, `^0.5.0 || ^0.6.0`, `1.0.1600`, `*`; a pre-release only matches a
 * range that names one of the same version (node-semver's rule, which the host's checks use) */
int mp_satisfies(const char *version, const char *range);

/* ---- http and zip ----------------------------------------------------------------------- */

int mp_http_get(const char *url, const char *ca, char **body, size_t *len, char *err, size_t n);
/* A GET into a file, for an archive. */
int mp_http_get_file(const char *url, const char *ca, const char *path, char *err, size_t n);
void mp_http_free(char *body);
/* busybox's unzip, the only one on the goggles: every entry into dir */
int mp_zip_extract(const char *zip, const char *dir, char *err, size_t n);

/* ---- files, log and status -------------------------------------------------------------- */

int mp_read(const char *path, char *buf, size_t n);
int mp_read_alloc(const char *path, char **out, size_t *len);
int mp_write(const char *path, const void *data, size_t len, int mode);
int mp_mkdirs(const char *path, int mode);
int mp_rm_rf(const char *path);
int mp_copy(const char *from, const char *to, int mode);
/* The bytes a tree's regular files hold: an archive's unpacked size. */
int mp_tree_bytes(const char *path, long long *total);
int mp_sha256_file(const char *path, char hex[65], long long *size);
void mp_sha256_hex(const void *data, size_t len, char hex[65]);
int mp_exists(const char *path);
int mp_is_dir(const char *path);
/* "<current>/<rel>" */
void mp_current_path(char *out, size_t n, const char *rel);
/* "<data root>/marketplace/<name>", "<run root>/marketplace/<name>" */
void mp_data_path(char *out, size_t n, const char *name);
void mp_run_path(char *out, size_t n, const char *name);
/* data/marketplace/marketplace.log, the file the console's Logs screen reads: "<seconds> <level>
 * <component>: <text>", which it shows without the leading number and levels by the words in it */
void mp_log(char level, const char *component, const char *fmt, ...) __attribute__((format(printf, 3, 4)));/* tone/value/detail in run/marketplace/status, the file the console shows */
void mp_status(const char *tone, const char *value, const char *detail);
/* data/marketplace/job.state: phase, tone, mod, value, detail and the job's pid; written whole.
 * mod is the mod id the job is working on right now (""/NULL when no single one applies). */
void mp_job_state(const char *phase, const char *tone, const char *mod, const char *value, const char *detail);
/* the pid the job state names, 0 when none or gone */
int mp_job_pid(void);

/* ---- the goggles' own values ------------------------------------------------------------ */

typedef struct {
    const char *platform;         /* TG_PLATFORM */
    const char *firmware;         /* "1.0.1600", or NULL when unknown */
    const char *sdk;              /* TG_SDK_VERSION */
} mp_env;

void mp_env_current(mp_env *e);

/* ---- the catalog ------------------------------------------------------------------------ */

typedef struct {
    char url[200];
} mp_source;

typedef struct {
    char id[64], range[64];
} mp_need;

typedef struct {
    char id[64], name[96], version[64], summary[240];
    mp_source src;
    char tag[64], sha[65], sdk[64];
    long long size;
    long long release_id, asset_id;
    int compatible;
    char why[96];                 /* why not, when compatible is 0 */
    int panel, preload, bins;
    int maturity;                 /* 0 stable, 1 beta, 2 alpha, 3 eol */
    char caps[240];
    mp_need req[MP_MAX_REQ], conf[MP_MAX_REQ];
    int nreq, nconf;
    char *manifest;               /* the proxy's manifest, verbatim: the page's details and the checks */
} mp_variant;

typedef struct {
    mp_variant *v;
    int n, cap;
    long fetched;                 /* unix seconds of the listing this was parsed from */
    char err[MP_ERR];
} mp_catalog;

void mp_catalog_free(mp_catalog *c);
/* The saved listing, no network: 0 when there is one (its time in `fetched`). */
int mp_catalog_load(mp_catalog *c);
/* GET the proxy's listing into `c` and save it for the next open. */
int mp_catalog_fetch(mp_catalog *c, const mp_env *e, char *err, size_t n);
/* The catalog's best variant of `id` that satisfies `range` (or * if NULL), compatible,
 * newest; the organization's repository first on a tie. NULL when the catalog has none. */
const mp_variant *mp_catalog_pick(const mp_catalog *c, const char *id, const char *range);
/* Every mod id the catalog lists once, newest first. */
int mp_catalog_ids(const mp_catalog *c, const char **ids, int max);
const char *mp_maturity_text(int m);

/* ---- what is installed ------------------------------------------------------------------ */

typedef struct {
    char id[64], version[64], kind[8];
    mp_need req[MP_MAX_REQ], conf[MP_MAX_REQ];
    int nreq, nconf;
    char sha[65];                 /* its release's digest, "" for a local build */
    char src[200];                /* the repository it came from, "" for a local build */
} mp_mod;

typedef struct {
    char root[MP_PATH];           /* the version dir the index came from */
    char version[64], id[9], sdk[64], rc[32];
    mp_mod mod[MP_MAX_MODS];
    int nmods;
    char *index;                  /* the whole file, for the tree builder */
} mp_installed;

int mp_installed_read(mp_installed *in, const char *root, char *err, size_t n);
/* the id line of the index current now; -1 when there is none */
int mp_installed_id(char *out, size_t n);
void mp_installed_free(mp_installed *in);
const char *mp_installed_version(const mp_installed *in, const char *id);
int mp_installed_is_ram(void);

/* ---- the plan --------------------------------------------------------------------------- */

typedef struct {
    char id[64];
    char version[64], tag[64], sha[65], source[200];
    long long size;
    long long release_id, asset_id;   /* the proxy's ids: not bounded to 32 bits */
    char from[64];                /* the installed version, "" when new */
    int update;
} mp_target;

typedef struct {
    mp_target t[MP_MAX_TARGETS];
    int n;
} mp_plan;

/* What installing `id` changes: the mod, its requirements (from the catalog when the installed
 * set does not satisfy them) and the installed mods whose requirements the result must still
 * satisfy. NULL id: every update the catalog offers. */
int mp_plan_make(mp_plan *p, const mp_catalog *c, const mp_installed *in, const mp_env *e,
                 const char *id, char *err, size_t n);
int mp_plan_updates(mp_plan *p, const mp_catalog *c, const mp_installed *in);
int mp_plan_has(const mp_plan *p, const char *id);
long long mp_plan_bytes(const mp_plan *p);
/* The plan as the job reads it (data/marketplace/plan.json) and back. */
int mp_plan_write(const mp_plan *p, const char *path);
int mp_plan_read(mp_plan *p, const char *path, char *err, size_t n);

/* ---- one release, and the next version -------------------------------------------------- */

typedef struct {
    char path[MP_PATH];
    char sha[65];
    long long size;
    char mode[8];                 /* "0755" or "0644" */
    char label[8];                /* exec, lib, file */
} mp_file;

typedef struct {
    mp_file *f;
    int n, cap;
} mp_files;

typedef struct {
    char id[64], name[96], version[64], sdk[64];
    char dir[MP_PATH];            /* where busybox unpacked the archive */
    char *release;                /* release.json, verbatim */
    char *manifest;               /* its manifest, verbatim */
    mp_files files;               /* install-relative paths, as release.json lists them */
    mp_files panel;               /* panel/<path> in the archive */
    int has_panel;
    /* the identity its release.json gets in the tree (the plan's): what the next update reads */
    char source[200], tag[64], sha[65];
    long long release_id, asset_id;
} mp_release;

/* Read and check one unpacked archive (dir: where busybox put it): release.json, its SDK, the
 * manifest, every listed file's size and digest, and the panel rules (host/core/src/mod/release.ts).
 * The plan's id and version are checked when given. */
int mp_release_read(mp_release *r, const char *dir, const char *expect_id, const char *expect_version,
                    char *err, size_t n);
void mp_release_free(mp_release *r);
/* The release.json the tree carries: the archive's "mod", with the plan's identity around it. */
int mp_release_meta(const mp_release *r, char *out, size_t n);

/* Build the next version in `stage` (stage/index and stage/files/<path>) from the installed tree
 * plus these releases, and its menu and settings. The new version's dir name in `dir`. */
int mp_stage_build(const char *stage, const mp_installed *in, const mp_release *rel, int nrel,
                   char *dir, size_t dn, char *err, size_t en);

/* The job: download, unpack, build the stage, commit, switch, settle (or revert). */
int mp_job_run(const char *plan_path);
/* Start the job in a copy of this program under data/ (it outlives the switch). */
int mp_job_start(const char *plan_path);

/* Whether the job in data/ is alive and how long it has been running, for the page. */
long long mp_job_age(void);

#endif
