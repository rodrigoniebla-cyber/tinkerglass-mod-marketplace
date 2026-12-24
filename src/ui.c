// The marketplace on the goggles: a popup with the catalog by mod. OK opens the mod's details and
// installs or updates it; the job runs in a copy under data/ and the popup follows it through its
// state file (job.state) until it is done. The session's switch ends this app with the rest of the
// old version's programs, so a job that gets that far finishes without it (the install is not lost
// when the popup closes).
//
// Two modes of the same program: the app the menu starts, and `--job <plan>` for the copy under
// data/marketplace/ that mp_job_start runs (job.c): the copy has no UI.
//
// Two pages inside the popup: the main list (available mods + a link to the installed set), and the
// installed submenu (what is on /vendor already, with "update ready" marks). An install saves to
// /vendor and arms boot start; it does not restart anything in the session, so a dialog says so and
// offers to reboot right away.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mp.h"
#include "tg_ui.h"

static tg_ui *g_ui;
static volatile sig_atomic_t g_stop;

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

/* ---- what the page shows ------------------------------------------------------------------- */

typedef struct {
    char id[64];
    const mp_variant *cat;        /* the catalog's pick for these goggles, NULL when it has none */
    const char *installed;        /* the installed version, NULL when not installed */
    int update;                   /* installed and the catalog's is newer */
} row_t;

typedef struct {
    mp_catalog cat;
    mp_installed in;
    int have_in;
    int have_listing;
    long fetched;
    char catalog_err[MP_ERR];
    row_t avail[MP_MAX_MODS + MP_MAX_TARGETS];   /* not installed, newest first */
    int navail;
    row_t have[MP_MAX_MODS + MP_MAX_TARGETS];    /* installed (updates first) */
    int nhave;
    int nupdates;
} page_t;

/* The job's state file, as the page shows it. */
typedef struct {
    int alive, done, failed;
    long age;
    char phase[24], tone[16], mod[64], value[80], detail[240];
} job_view;

static void job_read(job_view *j) {
    char path[MP_PATH], text[1024] = "";
    memset(j, 0, sizeof *j);
    j->alive = mp_job_pid();
    j->age = (long)mp_job_age();
    mp_data_path(path, sizeof path, TG_MARKET_JOB_FILE);
    if (mp_read(path, text, sizeof text) < 0) return;
    char *p;
    if ((p = strstr(text, "phase="))) sscanf(p + 6, "%23[^\n]", j->phase);
    if ((p = strstr(text, "tone="))) sscanf(p + 5, "%15[^\n]", j->tone);
    if ((p = strstr(text, "mod="))) sscanf(p + 4, "%63[^\n]", j->mod);
    if ((p = strstr(text, "value="))) sscanf(p + 6, "%79[^\n]", j->value);
    if ((p = strstr(text, "detail="))) sscanf(p + 7, "%239[^\n]", j->detail);
    j->done = !strcmp(j->phase, "done");
    j->failed = !strcmp(j->phase, "failed");
}

/* "vendor <id> <committed> <previous>" in state/install_id vs run/session's dir: the committed
 * version differs from the one the session is running means a reboot will switch to the committed
 * one (what an install leaves behind). 0 when they match or either is missing. */
static int reboot_pending(void) {
    char path[MP_PATH], text[256];
    snprintf(path, sizeof path, "%s/%s", TG_PATH_STATE, TG_FILE_INSTALL_ID);
    if (mp_read(path, text, sizeof text) < 0) return 0;
    char kind[16], id[64], committed[96], previous[96];
    int got = sscanf(text, "%15s %63s %95s %95s", kind, id, committed, previous);
    if (got < 3 || !committed[0]) return 0;
    char sp[MP_PATH], sline[256];
    snprintf(sp, sizeof sp, "%s/%s", TG_PATH_RUN, TG_FILE_SESSION);
    if (mp_read(sp, sline, sizeof sline) < 0) return 0;
    const char *d = strstr(sline, " dir=");
    if (!d) return 0;
    d += 5;
    size_t k = strcspn(d, " \r\n");
    char sdir[96];
    if (k >= sizeof sdir) k = sizeof sdir - 1;
    memcpy(sdir, d, k);
    sdir[k] = 0;
    return strcmp(committed, sdir) != 0;
}

/* Fire `tgd power reboot` in a child; returns 0 on launch, -1 on fork/exec error (not on reboot
 * failure — the reboot happens asynchronously). */
static int do_reboot(char *err, size_t n) {
    char bin[MP_PATH];
    mp_current_path(bin, sizeof bin, TG_FILE_TGD);
    pid_t pid = fork();
    if (pid < 0) { snprintf(err, n, "fork: %s", strerror(errno)); return -1; }
    if (pid == 0) {
        execl(bin, "tgd", "power", "reboot", (char *)NULL);
        _exit(127);
    }
    /* reap so the process table stays clean; the reboot will arrive before this returns in practice */
    int st = 0;
    waitpid(pid, &st, WNOHANG);
    return 0;
}

static int row_rank_installed(const row_t *r) { return r->update ? 0 : 1; }

/* The listing and the installed set into two lists: available (not installed) and installed. */
static void rows_build(page_t *p) {
    p->navail = p->nhave = p->nupdates = 0;
    for (int i = 0; i < p->cat.n; i++) {
        const mp_variant *v = &p->cat.v[i];
        if (!v->compatible) continue;
        /* one row per mod id (the catalog may list several variants of one mod) */
        int seen = 0;
        for (int k = 0; k < p->navail; k++) if (!strcmp(p->avail[k].id, v->id)) { seen = 1; break; }
        if (!seen) for (int k = 0; k < p->nhave; k++) if (!strcmp(p->have[k].id, v->id)) { seen = 1; break; }
        if (seen) continue;
        const char *inst = p->have_in ? mp_installed_version(&p->in, v->id) : NULL;
        const mp_variant *pick = mp_catalog_pick(&p->cat, v->id, NULL);
        row_t r;
        memset(&r, 0, sizeof r);
        snprintf(r.id, sizeof r.id, "%s", v->id);
        r.cat = pick;
        r.installed = inst;
        if (pick && inst) {
            mp_ver a, b;
            r.update = mp_ver_parse(pick->version, &a) == 0 && mp_ver_parse(inst, &b) == 0 &&
                       mp_ver_cmp(&a, &b) > 0;
        }
        if (inst) {
            if (p->nhave < (int)(sizeof p->have / sizeof p->have[0])) p->have[p->nhave++] = r;
            if (r.update) p->nupdates++;
        } else {
            if (p->navail < (int)(sizeof p->avail / sizeof p->avail[0])) p->avail[p->navail++] = r;
        }
    }
    /* installed mods the catalog does not offer (a local build, or no listing yet): still "installed" */
    for (int i = 0; p->have_in && i < p->in.nmods; i++) {
        const mp_mod *m = &p->in.mod[i];
        if (!strcmp(m->kind, "core")) continue;
        int seen = 0;
        for (int k = 0; k < p->nhave; k++) if (!strcmp(p->have[k].id, m->id)) { seen = 1; break; }
        if (seen) continue;
        if (p->nhave >= (int)(sizeof p->have / sizeof p->have[0])) break;
        row_t *r = &p->have[p->nhave++];
        memset(r, 0, sizeof *r);
        snprintf(r->id, sizeof r->id, "%s", m->id);
        r->installed = m->version;
    }
    /* available: name order */
    for (int i = 1; i < p->navail; i++)
        for (int k = i; k > 0; k--) {
            if (strcmp(p->avail[k - 1].id, p->avail[k].id) <= 0) break;
            row_t t = p->avail[k];
            p->avail[k] = p->avail[k - 1];
            p->avail[k - 1] = t;
        }
    /* installed: updates first, then name order */
    for (int i = 1; i < p->nhave; i++)
        for (int k = i; k > 0; k--) {
            const row_t *a = &p->have[k - 1], *b = &p->have[k];
            int ra = row_rank_installed(a), rb = row_rank_installed(b);
            int c = ra != rb ? ra - rb : strcmp(a->id, b->id);
            if (c <= 0) break;
            row_t t = p->have[k];
            p->have[k] = p->have[k - 1];
            p->have[k - 1] = t;
        }
}

static void page_load(page_t *p) {
    char err[MP_ERR] = "";
    mp_catalog_free(&p->cat);
    if (p->have_in) mp_installed_free(&p->in);
    p->have_listing = mp_catalog_load(&p->cat) == 0;
    if (p->have_listing) {
        p->fetched = p->cat.fetched;
        p->catalog_err[0] = 0;
    } else {
        p->fetched = 0;
        snprintf(p->catalog_err, sizeof p->catalog_err, "%s", p->cat.err);
    }
    p->have_in = mp_installed_read(&p->in, TG_PATH_CURRENT, err, sizeof err) == 0;
    rows_build(p);
}

/* ---- the list ------------------------------------------------------------------------------- */

/* On the main page: 0 refresh, 1 the installed-mods link, 2..navail+1 available mods.
 * On the installed subpage: 0..nhave-1 the installed mods. */
enum { MODE_MAIN, MODE_INSTALLED };
#define MAIN_FIRST_AVAIL 2

typedef struct {
    page_t *p;
    job_view *job;
    int mode;
    int sel_main;
    int sel_inst;
    int reboot_pending;           /* banner/live line until the goggles reboot */
    char note[200];
    int note_err;
} list_t;

static void job_line(const job_view *j, char *out, size_t n) {
    if (j->failed) snprintf(out, n, "%s", j->detail[0] ? j->detail : "the install failed");
    else if (j->done) snprintf(out, n, "%s installed", j->value);
    else snprintf(out, n, "%s%s%s", j->value, j->detail[0] ? " · " : "", j->detail);
}

/* paint one mod as a grid tile: name on top, version + summary under, state chip at the foot */
static void paint_tile(const row_t *r, const job_view *j, int running,
                       char *label, size_t llen, char *version, size_t vlen,
                       char *detail, size_t dlen, tg_ui_item *item) {
    const char *maturity = r->cat ? mp_maturity_text(r->cat->maturity) : NULL;
    const char *tag = NULL;
    uint32_t dot = TG_UI_DOT_GREY;
    snprintf(label, llen, "%s", r->cat ? r->cat->name : r->id);
    if (running && j->phase[0] && j->mod[0] && !strcmp(r->id, j->mod)) {
        snprintf(version, vlen, "%s", j->value);
        snprintf(detail, dlen, "%s", j->detail);
        tag = "working";
        dot = TG_UI_DOT_BLUE;
    } else if (r->update) {
        snprintf(version, vlen, "%s → %s", r->installed, r->cat->version);
        snprintf(detail, dlen, "%s", r->cat->summary);
        tag = "update";
        dot = TG_UI_DOT_AMBER;
    } else if (r->installed && r->cat) {
        snprintf(version, vlen, "%s", r->installed);
        snprintf(detail, dlen, "%s", r->cat->summary);
        tag = "installed";
        dot = TG_UI_DOT_GREEN;
    } else if (r->installed) {
        snprintf(version, vlen, "%s", r->installed);
        snprintf(detail, dlen, "not in the catalog");
        tag = "installed";
        dot = TG_UI_DOT_GREEN;
    } else if (r->cat) {
        snprintf(version, vlen, "%s", r->cat->version);
        snprintf(detail, dlen, "%s", r->cat->summary);
        tag = maturity && strcmp(maturity, "stable") ? maturity : NULL;
    }
    *item = (tg_ui_item){ .label = label, .value = version, .detail = detail,
                          .kind = TG_ITEM_TILE, .dot = dot, .tag = tag };
}

/* paint one mod row into items[n] / label[n] / detail[n] (the working mark follows j->mod, not the
 * selection, so the user's cursor and the "working" tag don't drift apart when deps run first) */
static void paint_row(const row_t *r, const job_view *j, int running,
                      char *label, size_t llen, char *detail, size_t dlen,
                      tg_ui_item *item, int in_installed_view) {
    const char *maturity = r->cat ? mp_maturity_text(r->cat->maturity) : NULL;
    const char *tag = NULL;
    uint32_t dot = TG_UI_DOT_GREY;
    snprintf(label, llen, "%s", r->cat ? r->cat->name : r->id);
    if (running && j->phase[0] && j->mod[0] && !strcmp(r->id, j->mod)) {
        snprintf(detail, dlen, "%s%s%s", j->value, j->detail[0] ? " · " : "", j->detail);
        tag = "working";
        dot = TG_UI_DOT_BLUE;
    } else if (r->update) {
        snprintf(detail, dlen, "%s → %s", r->installed, r->cat->version);
        tag = "update";
        dot = TG_UI_DOT_AMBER;
    } else if (r->installed && r->cat) {
        snprintf(detail, dlen, "%s · installed", r->installed);
        tag = maturity && strcmp(maturity, "stable") ? maturity : "installed";
        dot = TG_UI_DOT_GREEN;
    } else if (r->installed) {
        snprintf(detail, dlen, "%s · not in the catalog", r->installed);
        tag = "installed";
        dot = TG_UI_DOT_GREEN;
    } else if (r->cat) {
        snprintf(detail, dlen, "%s · %s", r->cat->version, r->cat->summary);
        tag = maturity && strcmp(maturity, "stable") ? maturity : NULL;
    }
    (void)in_installed_view;
    *item = (tg_ui_item){ .label = label, .detail = detail, .kind = TG_ITEM_ACTION, .dot = dot, .tag = tag };
}

static int main_draw(list_t *l) {
    static char label[MP_MAX_MODS + MP_MAX_TARGETS + 2][96];
    static char version[MP_MAX_MODS + MP_MAX_TARGETS + 2][48];
    static char detail[MP_MAX_MODS + MP_MAX_TARGETS + 2][240];
    static char status[120], refresh[80], installed_detail[80], live_val[48], hint[80];
    tg_ui_item items[MP_MAX_MODS + MP_MAX_TARGETS + 3];
    int n = 0;
    const page_t *p = l->p;
    const job_view *j = l->job;
    const int running = j->alive && !j->done && !j->failed;

    /* row 0: refresh the catalog */
    if (p->fetched) {
        long ago = (long)time(NULL) - p->fetched;
        snprintf(refresh, sizeof refresh, "%d listed · read %s", p->navail + p->nhave,
                 ago < 90 ? "just now" : ago < 5400 ? "less than 2 h ago" : ago < 86400 ? "today" : "over a day ago");
    } else snprintf(refresh, sizeof refresh, "%s", p->catalog_err[0] ? p->catalog_err : "no catalog yet");
    items[n++] = (tg_ui_item){ .label = p->have_listing ? "Refresh the catalog" : "Fetch the catalog",
                               .detail = refresh, .kind = TG_ITEM_ACTION, .icon = TG_ICON_WIFI };

    /* row 1: installed mods submenu link */
    if (p->nupdates && l->reboot_pending)
        snprintf(installed_detail, sizeof installed_detail, "%d installed · %d update%s · reboot pending",
                 p->nhave, p->nupdates, p->nupdates == 1 ? "" : "s");
    else if (p->nupdates)
        snprintf(installed_detail, sizeof installed_detail, "%d installed · %d update%s ready",
                 p->nhave, p->nupdates, p->nupdates == 1 ? "" : "s");
    else if (l->reboot_pending)
        snprintf(installed_detail, sizeof installed_detail, "%d installed · reboot pending", p->nhave);
    else
        snprintf(installed_detail, sizeof installed_detail, "%d installed · up to date", p->nhave);
    items[n++] = (tg_ui_item){ .label = "Installed mods",
                               .detail = installed_detail, .kind = TG_ITEM_ACTION, .icon = TG_ICON_APPS,
                               .dot = l->reboot_pending ? TG_UI_DOT_BLUE : p->nupdates ? TG_UI_DOT_AMBER : TG_UI_DOT_GREEN,
                               .tag = l->reboot_pending ? "reboot" : p->nupdates ? "updates" : NULL };

    /* rows 2+: available mods as a 3-wide tile grid */
    for (int i = 0; i < p->navail; i++) {
        paint_tile(&p->avail[i], j, running, label[n], sizeof label[n],
                   version[n], sizeof version[n], detail[n], sizeof detail[n], &items[n]);
        n++;
    }
    if (!p->navail && !p->nhave) {
        snprintf(label[n], sizeof label[n], "%s", p->have_listing ? "No mods for these goggles" : "The catalog is empty");
        snprintf(detail[n], sizeof detail[n], "%s", p->have_listing ? "the proxy offers none for this firmware" : "refresh it when the goggles are on a network");
        items[n] = (tg_ui_item){ .label = label[n], .detail = detail[n], .kind = TG_ITEM_NOTE };
        n++;
    }

    if (running) snprintf(status, sizeof status, "%s · %s", j->mod[0] ? j->mod : j->value, j->phase);
    else if (l->reboot_pending) snprintf(status, sizeof status, "reboot the goggles to apply new mods");
    else if (p->fetched) snprintf(status, sizeof status, "%d available · %d installed · %d update%s",
                                   p->navail, p->nhave, p->nupdates, p->nupdates == 1 ? "" : "s");
    else snprintf(status, sizeof status, "%s", p->catalog_err[0] ? p->catalog_err : "no catalog yet");
    snprintf(live_val, sizeof live_val, "%s",
             running ? "installing" : l->reboot_pending ? "reboot" : p->nupdates ? "update" : p->navail ? "ready" : "none");
    snprintf(hint, sizeof hint, "%s", running ? "BACK  close (the install keeps going)"
             : (p->navail ? "UP DOWN LEFT RIGHT  move  ·  OK  open  ·  BACK  close"
                          : "OK  open  ·  BACK  close"));

    const tg_ui_tab tab = { .label = "Marketplace", .icon = TG_ICON_APPS,
                            .dot = running ? TG_UI_DOT_BLUE :
                                   l->reboot_pending ? TG_UI_DOT_BLUE :
                                   p->nupdates ? TG_UI_DOT_AMBER :
                                   p->have_listing ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY };
    const tg_ui_line live[2] = {
        { .label = "Catalog", .value = live_val,
          .dot = running ? TG_UI_DOT_BLUE : l->reboot_pending ? TG_UI_DOT_BLUE :
                 p->nupdates ? TG_UI_DOT_AMBER : p->have_listing ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY },
        { .label = "Install",
          .value = running ? (j->mod[0] ? j->mod : j->value) :
                   l->reboot_pending ? "reboot to apply" :
                   j->done ? "saved" : j->failed ? "failed" : "idle",
          .dot = running ? TG_UI_DOT_BLUE : l->reboot_pending ? TG_UI_DOT_BLUE :
                 j->failed ? TG_UI_DOT_RED : j->done ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY },
    };
    const tg_ui_screen screen = { .tabs = &tab, .ntabs = 1, .tab = 0, .focus = 1,
                                  .head = { .title = "Marketplace",
                                            .note = l->note[0] ? l->note : NULL, .note_failed = l->note_err,
                                            .status = status },
                                  .live = live, .nlive = 2, .items = items, .n = n, .sel = l->sel_main,
                                  .pinned_top = p->navail ? MAIN_FIRST_AVAIL : 0, .hint = hint };
    tg_ui_pane(g_ui, &screen);
    tg_ui_present(g_ui);
    return 0;
}

static int installed_draw(list_t *l) {
    static char label[MP_MAX_MODS + MP_MAX_TARGETS + 1][96];
    static char detail[MP_MAX_MODS + MP_MAX_TARGETS + 1][240];
    static char status[120], hint[80];
    tg_ui_item items[MP_MAX_MODS + MP_MAX_TARGETS + 2];
    int n = 0;
    const page_t *p = l->p;
    const job_view *j = l->job;
    const int running = j->alive && !j->done && !j->failed;

    for (int i = 0; i < p->nhave; i++) {
        paint_row(&p->have[i], j, running, label[n], sizeof label[n], detail[n], sizeof detail[n], &items[n], 1);
        n++;
    }
    if (!p->nhave) {
        snprintf(label[n], sizeof label[n], "Nothing installed yet");
        snprintf(detail[n], sizeof detail[n], "install a mod from the main marketplace page");
        items[n] = (tg_ui_item){ .label = label[n], .detail = detail[n], .kind = TG_ITEM_NOTE };
        n++;
    }

    if (running) snprintf(status, sizeof status, "%s · %s", j->mod[0] ? j->mod : j->value, j->phase);
    else if (l->reboot_pending) snprintf(status, sizeof status, "reboot the goggles to apply new mods");
    else snprintf(status, sizeof status, "%d installed · %d update%s ready", p->nhave, p->nupdates, p->nupdates == 1 ? "" : "s");
    snprintf(hint, sizeof hint, "%s", running ? "BACK  main (the install keeps going)" : "OK  open  ·  BACK  main");

    const tg_ui_tab tab = { .label = "Installed", .icon = TG_ICON_APPS,
                            .dot = running ? TG_UI_DOT_BLUE : l->reboot_pending ? TG_UI_DOT_BLUE :
                                   p->nupdates ? TG_UI_DOT_AMBER : TG_UI_DOT_GREEN };
    const tg_ui_line live[1] = {
        { .label = "Install",
          .value = running ? (j->mod[0] ? j->mod : j->value) :
                   l->reboot_pending ? "reboot to apply" :
                   j->done ? "saved" : j->failed ? "failed" : "idle",
          .dot = running ? TG_UI_DOT_BLUE : l->reboot_pending ? TG_UI_DOT_BLUE :
                 j->failed ? TG_UI_DOT_RED : j->done ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY },
    };
    const tg_ui_screen screen = { .tabs = &tab, .ntabs = 1, .tab = 0, .focus = 1,
                                  .head = { .title = "Installed mods",
                                            .note = l->note[0] ? l->note : NULL, .note_failed = l->note_err,
                                            .status = status },
                                  .live = live, .nlive = 1, .items = items, .n = n, .sel = l->sel_inst, .hint = hint };
    tg_ui_pane(g_ui, &screen);
    tg_ui_present(g_ui);
    return 0;
}

static int list_draw(list_t *l) {
    return l->mode == MODE_INSTALLED ? installed_draw(l) : main_draw(l);
}

/* ---- the details ---------------------------------------------------------------------------- */

static void row_text(const page_t *p, const row_t *r, char *out, size_t n) {
    const mp_variant *v = r->cat;
    if (!v) {
        snprintf(out, n, "%s %s is installed.\nThe catalog does not offer it for these goggles, so it cannot be updated from here.",
                 r->id, r->installed ? r->installed : "");
        return;
    }
    size_t used = 0;
    used += (size_t)snprintf(out + used, n - used, "%s %s · %s\n%s\n\n", v->name, v->version, mp_maturity_text(v->maturity),
                             v->summary);
    if (r->installed)
        used += (size_t)snprintf(out + used, n - used, "%s\n", r->update ? "An update is available." : "You have the newest version.");
    else used += (size_t)snprintf(out + used, n - used, "Not installed.\n");
    used += (size_t)snprintf(out + used, n - used,
                             "\nA reboot is needed after install for the new mod to take effect.\n");
    if (v->caps[0]) used += (size_t)snprintf(out + used, n - used, "\nWhat it does to the goggles:\n%s\n", v->caps);
    if (v->nreq) {
        used += (size_t)snprintf(out + used, n - used, "\nNeeds:\n");
        for (int i = 0; i < v->nreq && used < n; i++) {
            const char *have = p->have_in ? mp_installed_version(&p->in, v->req[i].id) : NULL;
            used += (size_t)snprintf(out + used, n - used, "  %s %s%s%s\n", v->req[i].id, v->req[i].range,
                                     have ? "  · have " : "", have ? have : "  · comes from the catalog");
        }
    }
    if (v->nconf) {
        used += (size_t)snprintf(out + used, n - used, "\nConflicts:\n");
        for (int i = 0; i < v->nconf && used < n; i++)
            used += (size_t)snprintf(out + used, n - used, "  %s %s\n", v->conf[i].id, v->conf[i].range);
    }
    if (used < n) snprintf(out + used, n - used, "\n%lld KB · %s", v->size / 1024, v->src.url);
}

/* Start an install for `id` (or every update when id is NULL): the plan file under data/, then
 * the job in a copy of this program. 0 started; -1 with err. */
static int start_install(const char *id, char *err, size_t n) {
    mp_catalog cat;
    mp_installed in;
    mp_plan plan;
    mp_env e;
    int rc = -1;
    memset(&cat, 0, sizeof cat);
    memset(&in, 0, sizeof in);
    if (mp_catalog_load(&cat) < 0) { snprintf(err, n, "%s", cat.err[0] ? cat.err : "no catalog yet"); goto done; }
    if (mp_installed_read(&in, TG_PATH_CURRENT, err, n) < 0) goto done;
    mp_env_current(&e);
    if (mp_plan_make(&plan, &cat, &in, &e, id, err, n) < 0) goto done;
    char path[MP_PATH];
    mp_data_path(path, sizeof path, TG_MARKET_PLAN_FILE);
    if (mp_plan_write(&plan, path) < 0) { snprintf(err, n, "cannot write the plan: %s", strerror(errno)); goto done; }
    mp_log('I', "marketplace", "plan for %s: %d mod(s), %lld KB", id ? id : "every update", plan.n, mp_plan_bytes(&plan) / 1024);
    if (mp_job_start(path) < 0) { snprintf(err, n, "cannot start the install: %s", strerror(errno)); goto done; }
    rc = 0;
done:
    mp_catalog_free(&cat);
    mp_installed_free(&in);
    return rc;
}

/* The catalog: the proxy's listing into data/, then the rows again. 0 fetched, -1 with note. */
static int fetch_catalog(page_t *p, char *note, size_t n) {
    mp_env e;
    mp_env_current(&e);
    char err[MP_ERR] = "";
    mp_catalog_free(&p->cat);
    if (mp_catalog_fetch(&p->cat, &e, err, sizeof err) < 0) {
        /* keep what the last listing gave: the page still lists it */
        page_load(p);
        snprintf(note, n, "%s", err[0] ? err : "the catalog could not be read");
        mp_log('W', "marketplace", "catalog fetch: %s", note);
        return -1;
    }
    p->have_listing = 1;
    p->fetched = p->cat.fetched;
    p->catalog_err[0] = 0;
    rows_build(p);
    mp_log('I', "marketplace", "catalog: %d variants", p->cat.n);
    return 0;
}

/* Redraw while the job runs; returns when it ends or the app is stopped (the session's switch
 * stops this app with the old version's other programs). The grandchild writes the first "start"
 * state a moment after mp_job_start returns, so give it a short window to appear before an early
 * "not alive" reads it as done. */
static void wait_job(list_t *l) {
    int seen_alive = 0;
    for (int startup_wait = 0; !seen_alive && startup_wait < 30; startup_wait++) {
        job_read(l->job);
        if (l->job->alive || l->job->done || l->job->failed) { seen_alive = 1; break; }
        struct timespec ts = { 0, 100 * 1000 * 1000 };   /* 100 ms */
        nanosleep(&ts, NULL);
    }
    for (;;) {
        job_read(l->job);
        list_draw(l);
        if (!l->job->alive || g_stop) return;
        int k = tg_ui_key(g_ui, 500);
        /* the busy screen says BACK closes: the job is detached and finishes without this app */
        if (k == TG_UI_EXIT || k == TG_UI_BACK) { g_stop = 1; return; }
    }
}

/* Offer to reboot after a successful commit; sets l->reboot_pending when the user declines. */
static void maybe_reboot(list_t *l, const char *name) {
    char text[240];
    snprintf(text, sizeof text, "%s is saved to /vendor. Reboot the goggles now to start using it, or later from the Home card.",
             name && name[0] ? name : "The new version");
    int c = tg_ui_dialog(g_ui, "Reboot required", text, "Reboot now", "Later", 0);
    if (c == 1) {
        char err[MP_ERR];
        if (do_reboot(err, sizeof err) < 0) {
            snprintf(l->note, sizeof l->note, "could not reboot: %s", err);
            l->note_err = 1;
            l->reboot_pending = 1;
        } else {
            snprintf(l->note, sizeof l->note, "rebooting…");
            l->note_err = 0;
            /* give the kernel a moment before the session tears us down */
            sleep(2);
            g_stop = 1;
        }
    } else {
        l->reboot_pending = 1;
    }
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "--job")) return mp_job_run(argv[2]);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);

    static page_t page;
    static job_view job;
    static list_t list;
    memset(&page, 0, sizeof page);
    memset(&list, 0, sizeof list);
    job_read(&job);
    if (job.alive) mp_log('I', "marketplace", "an install is running (pid %d)", job.alive);
    page_load(&page);
    list.p = &page;
    list.job = &job;
    list.mode = MODE_MAIN;
    list.reboot_pending = reboot_pending();

    g_ui = tg_ui_open_popup(MP_MOD);
    if (!g_ui) {
        mp_log('E', "marketplace", "cannot open the popup");
        mp_status("red", "No screen", "the popup could not open");
        return 1;
    }
    tg_ui_key_sounds(g_ui);

    /* a listing older than a few minutes, or none: read it now, so the page shows what the proxy
     * offers rather than what it offered the last time the goggles were online */
    if (!page.fetched || (long)time(NULL) - page.fetched > TG_MARKET_REFRESH_S) {
        char note[200];
        if (fetch_catalog(&page, note, sizeof note) == 0) {
            snprintf(list.note, sizeof list.note, "Catalog refreshed");
            list.note_err = 0;
        } else {
            snprintf(list.note, sizeof list.note, "%s", note);
            list.note_err = 1;
        }
    }

    int exit = 0;
    while (!g_stop && !exit) {
        job_read(&job);
        /* clamp selections after the row counts change */
        if (list.sel_main >= MAIN_FIRST_AVAIL + page.navail) list.sel_main = MAIN_FIRST_AVAIL + page.navail - 1;
        if (list.sel_main < 0) list.sel_main = 0;
        if (list.sel_inst >= page.nhave) list.sel_inst = page.nhave - 1;
        if (list.sel_inst < 0) list.sel_inst = 0;

        /* Home row + console page read this; status follows the live job */
        {
            char detail[160];
            if (job.alive) {
                job_line(&job, detail, sizeof detail);
                mp_status("blue", job.value[0] ? job.value : "Installing", detail);
            } else if (job.failed) {
                job_line(&job, detail, sizeof detail);
                mp_status("red", "Install failed", detail);
            } else if (list.reboot_pending) {
                snprintf(detail, sizeof detail, "reboot the goggles to apply the new mods");
                mp_status("blue", "Reboot pending", detail);
            } else {
                if (!page.have_listing) snprintf(detail, sizeof detail, "the catalog could not be read");
                else if (page.nupdates) snprintf(detail, sizeof detail, "%d update%s available", page.nupdates, page.nupdates == 1 ? "" : "s");
                else snprintf(detail, sizeof detail, "%d available · %d installed", page.navail, page.nhave);
                mp_status(!page.have_listing ? "grey" : page.nupdates ? "amber" : "green",
                          !page.have_listing ? "No catalog" : page.nupdates ? "Update" : "Ready", detail);
            }
        }
        list_draw(&list);
        int k = tg_ui_key(g_ui, 1000);
        job_read(&job);
        if (job.alive) continue;   /* the keys wait until the install ends */
        list.note[0] = 0;

        if (list.mode == MODE_MAIN) {
            int last = MAIN_FIRST_AVAIL + page.navail - 1;
            if (last < 1) last = 1;   /* always at least refresh and installed-link */
            if (k == TG_UI_EXIT || k == TG_UI_BACK) { exit = 1; break; }
            else if (k == TG_UI_UP) {
                /* in the tile grid: step up a row (3 columns); from the first tile row land on
                 * Installed; from Installed on Refresh; from Refresh wrap to the last tile */
                if (list.sel_main >= MAIN_FIRST_AVAIL + 3) list.sel_main -= 3;
                else if (list.sel_main >= MAIN_FIRST_AVAIL) list.sel_main = 1;
                else if (list.sel_main > 0) list.sel_main -= 1;
                else list.sel_main = last;
            }
            else if (k == TG_UI_DOWN) {
                if (list.sel_main < 1) list.sel_main = 1;
                else if (list.sel_main == 1) list.sel_main = page.navail ? MAIN_FIRST_AVAIL : 1;
                else {
                    int next = list.sel_main + 3;
                    list.sel_main = next <= last ? next : last;
                }
            }
            else if (k == TG_UI_LEFT) {
                if (list.sel_main > MAIN_FIRST_AVAIL &&
                    ((list.sel_main - MAIN_FIRST_AVAIL) % 3) != 0) list.sel_main -= 1;
            }
            else if (k == TG_UI_RIGHT) {
                if (list.sel_main >= MAIN_FIRST_AVAIL &&
                    list.sel_main < last &&
                    ((list.sel_main - MAIN_FIRST_AVAIL) % 3) != 2) list.sel_main += 1;
            }
            else if (k == TG_UI_OK) {
                if (list.sel_main == 0) {
                    /* refresh */
                    char note[200];
                    if (fetch_catalog(&page, note, sizeof note) == 0) {
                        snprintf(list.note, sizeof list.note, "Catalog refreshed");
                        list.note_err = 0;
                    } else {
                        snprintf(list.note, sizeof list.note, "%s", note);
                        list.note_err = 1;
                    }
                    continue;
                }
                if (list.sel_main == 1) {
                    /* enter the installed submenu */
                    list.mode = MODE_INSTALLED;
                    list.sel_inst = 0;
                    continue;
                }
                int ai = list.sel_main - MAIN_FIRST_AVAIL;
                if (ai < 0 || ai >= page.navail) continue;
                const row_t *r = &page.avail[ai];
                char text[4096], err[MP_ERR] = "";
                row_text(&page, r, text, sizeof text);
                const char *ok = r->cat ? "Install" : NULL;
                int viewed = tg_ui_detail(g_ui, r->cat ? r->cat->name : r->id, text, 0, ok);
                if (viewed == -1) { exit = 1; break; }
                if (viewed == 1 && ok) {
                    if (start_install(r->id, err, sizeof err) == 0) {
                        mp_log('I', "marketplace", "installing %s", r->id);
                        wait_job(&list);
                        job_read(&job);
                        page_load(&page);
                        if (job.failed) {
                            job_line(&job, list.note, sizeof list.note);
                            list.note_err = 1;
                        } else if (job.done) {
                            maybe_reboot(&list, r->cat ? r->cat->name : r->id);
                        }
                    } else {
                        snprintf(list.note, sizeof list.note, "%s", err);
                        list.note_err = 1;
                        mp_log('W', "marketplace", "cannot install %s: %s", r->id, err);
                    }
                }
            }
        } else {
            /* MODE_INSTALLED */
            int last = page.nhave - 1;
            if (k == TG_UI_EXIT) { exit = 1; break; }
            else if (k == TG_UI_BACK) { list.mode = MODE_MAIN; continue; }
            else if (k == TG_UI_UP)   list.sel_inst = page.nhave ? (list.sel_inst > 0 ? list.sel_inst - 1 : last) : 0;
            else if (k == TG_UI_DOWN) list.sel_inst = page.nhave ? (list.sel_inst < last ? list.sel_inst + 1 : last) : 0;
            else if (k == TG_UI_OK) {
                if (list.sel_inst < 0 || list.sel_inst >= page.nhave) continue;
                const row_t *r = &page.have[list.sel_inst];
                char text[4096], err[MP_ERR] = "";
                row_text(&page, r, text, sizeof text);
                const char *ok = r->update ? "Update" : NULL;
                int viewed = tg_ui_detail(g_ui, r->cat ? r->cat->name : r->id, text, 0, ok);
                if (viewed == -1) { exit = 1; break; }
                if (viewed == 1 && ok) {
                    if (start_install(r->id, err, sizeof err) == 0) {
                        mp_log('I', "marketplace", "updating %s", r->id);
                        wait_job(&list);
                        job_read(&job);
                        page_load(&page);
                        if (job.failed) {
                            job_line(&job, list.note, sizeof list.note);
                            list.note_err = 1;
                        } else if (job.done) {
                            maybe_reboot(&list, r->cat ? r->cat->name : r->id);
                        }
                    } else {
                        snprintf(list.note, sizeof list.note, "%s", err);
                        list.note_err = 1;
                        mp_log('W', "marketplace", "cannot update %s: %s", r->id, err);
                    }
                }
            }
        }
    }
    tg_ui_close(g_ui);
    g_ui = NULL;
    mp_catalog_free(&page.cat);
    mp_installed_free(&page.in);
    return 0;
}
