// The marketplace on the goggles: a popup with the catalog by mod, each row what is installed and
// what the proxy offers. OK opens the mod's details and installs or updates it; the job runs in a
// copy under data/ and the popup follows it through its state file (job.state) until it is done.
// The session's switch ends this app with the rest of the old version's programs, so a job that
// gets that far finishes without it (the install is not lost when the popup closes).
//
// Two modes of the same program: the app the menu starts, and `--job <plan>` for the copy under
// data/marketplace/ that mp_job_start runs (job.c): the copy has no UI.
// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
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
    row_t row[MP_MAX_MODS + MP_MAX_TARGETS];
    int nrow;
} page_t;

/* The job's state file, as the page shows it. */
typedef struct {
    int alive, done, failed;
    long age;
    char phase[24], tone[16], value[80], detail[240];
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
    if ((p = strstr(text, "value="))) sscanf(p + 6, "%79[^\n]", j->value);
    if ((p = strstr(text, "detail="))) sscanf(p + 7, "%239[^\n]", j->detail);
    j->done = !strcmp(j->phase, "done");
    j->failed = !strcmp(j->phase, "failed");
}

static int row_rank(const row_t *r) { return r->update ? 0 : r->installed ? 2 : 1; }

/* The listing and the installed set into rows: one per mod, the catalog's pick where it has one. */
static void rows_build(page_t *p) {
    p->nrow = 0;
    for (int i = 0; i < p->cat.n; i++) {
        const mp_variant *v = &p->cat.v[i];
        if (!v->compatible) continue;
        int seen = 0;
        for (int k = 0; k < p->nrow; k++) if (!strcmp(p->row[k].id, v->id)) { seen = 1; break; }
        if (seen) continue;
        if (p->nrow >= (int)(sizeof p->row / sizeof p->row[0])) break;
        row_t *r = &p->row[p->nrow++];
        memset(r, 0, sizeof *r);
        snprintf(r->id, sizeof r->id, "%s", v->id);
        r->cat = mp_catalog_pick(&p->cat, v->id, NULL);
        r->installed = p->have_in ? mp_installed_version(&p->in, v->id) : NULL;
        if (r->cat && r->installed) {
            mp_ver a, b;
            r->update = mp_ver_parse(r->cat->version, &a) == 0 && mp_ver_parse(r->installed, &b) == 0 &&
                        mp_ver_cmp(&a, &b) > 0;
        }
    }
    /* installed mods the catalog does not offer (a local build, or no listing yet) */
    for (int i = 0; p->have_in && i < p->in.nmods; i++) {
        const mp_mod *m = &p->in.mod[i];
        if (!strcmp(m->kind, "core")) continue;
        int seen = 0;
        for (int k = 0; k < p->nrow; k++) if (!strcmp(p->row[k].id, m->id)) { seen = 1; break; }
        if (seen) continue;
        if (p->nrow >= (int)(sizeof p->row / sizeof p->row[0])) break;
        row_t *r = &p->row[p->nrow++];
        memset(r, 0, sizeof *r);
        snprintf(r->id, sizeof r->id, "%s", m->id);
        r->installed = m->version;
    }
    /* updates first, then what is not installed, then the rest; name order inside */
    for (int i = 1; i < p->nrow; i++)
        for (int k = i; k > 0; k--) {
            const row_t *a = &p->row[k - 1], *b = &p->row[k];
            int ra = row_rank(a), rb = row_rank(b);
            int c = ra != rb ? ra - rb : strcmp(a->id, b->id);
            if (c <= 0) break;
            row_t t = p->row[k];
            p->row[k] = p->row[k - 1];
            p->row[k - 1] = t;
        }
}

/* The saved listing and the installed set. `fetched`: the listing's time, 0 when there is none. */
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

static int count_updates(const page_t *p) {
    int n = 0;
    for (int i = 0; i < p->nrow; i++) n += p->row[i].update;
    return n;
}

/* ---- the list ------------------------------------------------------------------------------- */

/* One item more than the rows: the refresh, first, so a stale listing is one OK away. */
#define FIRST_ROW 1

typedef struct {
    page_t *p;
    job_view *job;
    int sel;                      /* 0 the refresh, then the rows */
    char note[200];
    int note_err;
} list_t;

static void job_line(const job_view *j, char *out, size_t n) {
    if (j->failed) snprintf(out, n, "%s", j->detail[0] ? j->detail : "the install failed");
    else if (j->done) snprintf(out, n, "%s installed", j->value);
    else snprintf(out, n, "%s%s%s", j->value, j->detail[0] ? " · " : "", j->detail);
}

static int list_draw(list_t *l) {
    static char label[MP_MAX_MODS + MP_MAX_TARGETS + 1][96];
    static char detail[MP_MAX_MODS + MP_MAX_TARGETS + 1][240];
    static char status[120], refresh[80], live_val[48], hint[80];
    tg_ui_item items[MP_MAX_MODS + MP_MAX_TARGETS + 2];
    int n = 0;
    const page_t *p = l->p;
    const job_view *j = l->job;
    const int running = j->alive && !j->done && !j->failed;
    const int up = count_updates(p);

    if (p->fetched) {
        long ago = (long)time(NULL) - p->fetched;
        snprintf(refresh, sizeof refresh, "%ld mod%s · read %s", (long)p->nrow, p->nrow == 1 ? "" : "s",
                 ago < 90 ? "just now" : ago < 5400 ? "less than 2 h ago" : ago < 86400 ? "today" : "over a day ago");
    } else snprintf(refresh, sizeof refresh, "%s", p->catalog_err[0] ? p->catalog_err : "no catalog yet");
    items[n++] = (tg_ui_item){ .label = p->have_listing ? "Refresh the catalog" : "Fetch the catalog",
                               .detail = refresh, .kind = TG_ITEM_ACTION, .icon = TG_ICON_WIFI };

    for (int i = 0; i < p->nrow; i++) {
        const row_t *r = &p->row[i];
        const char *maturity = r->cat ? mp_maturity_text(r->cat->maturity) : NULL;
        const char *tag = NULL;
        uint32_t dot = TG_UI_DOT_GREY;
        snprintf(label[n], sizeof label[n], "%s", r->cat ? r->cat->name : r->id);
        if (running && j->phase[0] && l->sel == n) {
            snprintf(detail[n], sizeof detail[n], "%s", j->value);
            tag = "working";
            dot = TG_UI_DOT_BLUE;
        } else if (r->update) {
            snprintf(detail[n], sizeof detail[n], "%s → %s", r->installed, r->cat->version);
            tag = "update";
            dot = TG_UI_DOT_AMBER;
        } else if (r->installed && r->cat) {
            snprintf(detail[n], sizeof detail[n], "%s · installed", r->installed);
            tag = maturity && strcmp(maturity, "stable") ? maturity : "installed";
            dot = TG_UI_DOT_GREEN;
        } else if (r->installed) {
            snprintf(detail[n], sizeof detail[n], "%s · not in the catalog", r->installed);
            tag = "installed";
            dot = TG_UI_DOT_GREEN;
        } else {
            snprintf(detail[n], sizeof detail[n], "%s · %s", r->cat->version, r->cat->summary);
            tag = maturity && strcmp(maturity, "stable") ? maturity : NULL;
        }
        items[n] = (tg_ui_item){ .label = label[n], .detail = detail[n], .kind = TG_ITEM_ACTION, .dot = dot, .tag = tag };
        n++;
    }
    if (!p->nrow) {
        snprintf(label[n], sizeof label[n], "%s", p->have_listing ? "No mods for these goggles" : "The catalog is empty");
        snprintf(detail[n], sizeof detail[n], "%s", p->have_listing ? "the proxy offers none for this firmware" : "refresh it when the goggles are on a network");
        items[n] = (tg_ui_item){ .label = label[n], .detail = detail[n], .kind = TG_ITEM_NOTE };
        n++;
    }

    if (running) snprintf(status, sizeof status, "%s · %s", j->value, j->phase);
    else if (p->fetched) snprintf(status, sizeof status, "%d mod%s · %d update%s", p->nrow, p->nrow == 1 ? "" : "s", up, up == 1 ? "" : "s");
    else snprintf(status, sizeof status, "%s", p->catalog_err[0] ? p->catalog_err : "no catalog yet");
    snprintf(live_val, sizeof live_val, "%s", running ? "installing" : up ? "update" : p->nrow ? "ready" : "none");
    snprintf(hint, sizeof hint, "%s", running ? "BACK  close (the install keeps going)" : "OK  open  ·  BACK  close");

    const tg_ui_tab tab = { .label = "Marketplace", .icon = TG_ICON_APPS,
                            .dot = running ? TG_UI_DOT_BLUE : up ? TG_UI_DOT_AMBER : p->have_listing ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY };
    const tg_ui_line live[2] = {
        { .label = "Catalog", .value = live_val, .dot = running ? TG_UI_DOT_BLUE : up ? TG_UI_DOT_AMBER : p->have_listing ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY },
        { .label = "Install", .value = running ? j->value : j->done ? "done" : j->failed ? "failed" : "idle",
          .dot = running ? TG_UI_DOT_BLUE : j->failed ? TG_UI_DOT_RED : j->done ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY },
    };
    const tg_ui_screen screen = { .tabs = &tab, .ntabs = 1, .tab = 0, .focus = 1,
                                  .head = { .title = "Marketplace", .note = l->note[0] ? l->note : NULL, .note_failed = l->note_err,
                                            .status = status },
                                  .live = live, .nlive = 2, .items = items, .n = n, .sel = l->sel, .hint = hint };
    tg_ui_pane(g_ui, &screen);
    tg_ui_present(g_ui);
    return 0;
}

/* ---- the details ---------------------------------------------------------------------------- */

/* The whole of what the page knows about a mod, for the scrolling detail view (tg_ui_detail: mono,
 * wrapped, newlines kept). */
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

/* The confirm dialog's one paragraph: tg_ui_dialog wraps three lines and keeps no newlines, so this
 * is what has to be said in that much (the detail view above has the rest). */
static void row_ask(const page_t *p, const row_t *r, char *out, size_t n) {
    const mp_variant *v = r->cat;
    if (!v) { snprintf(out, n, "%s", r->id); return; }
    size_t used = 0;
    used += (size_t)snprintf(out + used, n - used, "%s %s, %s, %lld KB.", v->name, v->version, mp_maturity_text(v->maturity),
                             v->size / 1024);
    if (r->installed && r->update) used += (size_t)snprintf(out + used, n - used, " Replaces %s.", r->installed);
    if (v->nreq && used < n) {
        used += (size_t)snprintf(out + used, n - used, " Needs");
        for (int i = 0; i < v->nreq && used < n; i++) {
            const char *have = p->have_in ? mp_installed_version(&p->in, v->req[i].id) : NULL;
            used += (size_t)snprintf(out + used, n - used, "%s %s %s%s", i ? "," : "", v->req[i].id, v->req[i].range,
                                     have ? " (have)" : "");
        }
    }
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
 * stops this app with the old version's other programs). */
static void wait_job(list_t *l) {
    for (;;) {
        job_read(l->job);
        list_draw(l);
        if (!l->job->alive || g_stop) return;
        int k = tg_ui_key(g_ui, 500);
        /* the busy screen says BACK closes: the job is detached and finishes without this app */
        if (k == TG_UI_EXIT || k == TG_UI_BACK) { g_stop = 1; return; }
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
        if (list.sel > page.nrow) list.sel = page.nrow;
        /* the Home row and the console page read this */
        {
            char detail[120];
            if (job.alive) {
                job_line(&job, detail, sizeof detail);
                mp_status("blue", job.value[0] ? job.value : "Installing", detail);
            } else if (job.failed) {
                job_line(&job, detail, sizeof detail);
                mp_status("red", "Install failed", detail);
            } else {
                int up = count_updates(&page);
                if (!page.have_listing) snprintf(detail, sizeof detail, "the catalog could not be read");
                else if (up) snprintf(detail, sizeof detail, "%d update%s available", up, up == 1 ? "" : "s");
                else snprintf(detail, sizeof detail, "%d mod%s in the catalog", page.nrow, page.nrow == 1 ? "" : "s");
                mp_status(!page.have_listing ? "grey" : up ? "amber" : "green",
                          !page.have_listing ? "No catalog" : up ? "Update" : "Ready", detail);
            }
        }
        list_draw(&list);
        int k = tg_ui_key(g_ui, 1000);
        job_read(&job);
        if (job.alive) continue;   /* the keys wait until the install ends */
        list.note[0] = 0;
        if (k == TG_UI_EXIT || k == TG_UI_BACK) { exit = 1; break; }
        if (k == TG_UI_UP && list.sel > 0) list.sel--;
        else if (k == TG_UI_DOWN && list.sel < page.nrow) list.sel++;
        else if (k == TG_UI_OK) {
            if (list.sel < FIRST_ROW || page.nrow == 0) {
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
            const row_t *r = &page.row[list.sel - FIRST_ROW];
            char text[4096], ask[512], err[MP_ERR] = "";
            row_text(&page, r, text, sizeof text);
            row_ask(&page, r, ask, sizeof ask);
            const char *ok = r->cat ? (r->installed ? (r->update ? "Update" : NULL) : "Install") : NULL;
            /* the details scroll first (tg_ui_detail keeps rows while tg_ui_dialog wraps three lines
             * without newlines), then the short confirm; a row with nothing to install has only the
             * view. tg_ui_detail's 0 covers OK and BACK alike, so the confirm only follows OK: a
             * BACK out of the details goes back to the list. */
            int go = 0;
            int viewed = tg_ui_detail(g_ui, r->cat ? r->cat->name : r->id, text, 0);
            if (viewed == -1) exit = 1;
            else if (viewed == 0 && ok) {
                list_draw(&list);   /* the dialog's backdrop is the list, not the detail view */
                int pick = tg_ui_dialog(g_ui, r->cat->name, ask, ok, "Not now", 0);
                if (pick == 1) go = 1;
                else if (pick == -1) exit = 1;
            }
            if (go) {
                if (start_install(r->id, err, sizeof err) == 0) {
                    mp_log('I', "marketplace", "installing %s", r->id);
                    wait_job(&list);
                    job_read(&job);
                    page_load(&page);
                    if (job.failed) {
                        job_line(&job, list.note, sizeof list.note);
                        list.note_err = 1;
                    } else if (job.done) {
                        snprintf(list.note, sizeof list.note, "%s installed", job.value);
                        list.note_err = 0;
                    }
                } else {
                    snprintf(list.note, sizeof list.note, "%s", err);
                    list.note_err = 1;
                    mp_log('W', "marketplace", "cannot install %s: %s", r->id, err);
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
