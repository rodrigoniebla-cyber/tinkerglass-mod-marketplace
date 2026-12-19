// SemVer versions and the range forms the mod manifests and the proxy's catalog use: `^1.2.0`,
// `~1.2.3`, `>=0.3.0 <1.0.0`, `^0.5.0 || ^0.6.0`, a bare version, `*`. A pre-release only matches a
// range that names one of its own version, as node-semver (which the host checks with) has it.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "mp.h"

/* Parse a non-negative integer with overflow check; host's supported range fits in 32 bits.
 * Returns -1 on syntax error or overflow. */
static int digits(const char **p) {
    long long v = 0;
    const char *s = *p;
    while (isdigit((unsigned char)*s)) {
        v = v * 10 + (*s - '0');
        if (v > INT_MAX) return -1;  /* overflow: reject instead of truncating */
        s++;
    }
    if (s == *p) return -1;
    *p = s;
    return (int)v;
}

int mp_ver_parse(const char *s, mp_ver *v) {
    memset(v, 0, sizeof *v);
    if (!s || !isdigit((unsigned char)*s)) return -1;
    const char *p = s;
    if ((v->major = digits(&p)) < 0) return -1;
    v->minor = v->patch = 0;
    if (*p == '.') {
        p++;
        if ((v->minor = digits(&p)) < 0) return -1;
        if (*p == '.') {
            p++;
            if ((v->patch = digits(&p)) < 0) return -1;
        }
    }
    if (*p == '-') {
        p++;
        size_t n = 0;
        while (*p && *p != '+' && n < sizeof v->pre - 1) v->pre[n++] = *p++;
        v->pre[n] = 0;
        if (!n) return -1;
    }
    if (*p == '+') {
        p++;
        if (!*p) return -1;
        while (*p) p++;
    }
    return *p ? -1 : 0;
}

/* A pre-release's identifiers: numeric ones compare as numbers and sort below words. */
static int pre_cmp(const char *a, const char *b) {
    while (*a && *b) {
        const char *ea = a, *eb = b;
        while (*ea && *ea != '.') ea++;
        while (*eb && *eb != '.') eb++;
        size_t la = (size_t)(ea - a), lb = (size_t)(eb - b);
        int na = la > 0, nb = lb > 0;
        for (size_t i = 0; i < la; i++) if (!isdigit((unsigned char)a[i])) na = 0;
        for (size_t i = 0; i < lb; i++) if (!isdigit((unsigned char)b[i])) nb = 0;
        if (na && nb) {
            long x = strtol(a, NULL, 10), y = strtol(b, NULL, 10);
            if (x != y) return x < y ? -1 : 1;
        } else if (na != nb) {
            return na ? -1 : 1;
        } else {
            size_t n = la < lb ? la : lb;
            int c = strncmp(a, b, n);
            if (c) return c < 0 ? -1 : 1;
            if (la != lb) return la < lb ? -1 : 1;
        }
        a = *ea ? ea + 1 : ea;
        b = *eb ? eb + 1 : eb;
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

int mp_ver_cmp(const mp_ver *a, const mp_ver *b) {
    if (a->major != b->major) return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor) return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch) return a->patch < b->patch ? -1 : 1;
    if (!a->pre[0] && !b->pre[0]) return 0;
    if (!a->pre[0]) return 1;
    if (!b->pre[0]) return -1;
    return pre_cmp(a->pre, b->pre);
}

typedef struct {
    int op;          /* 0 =, 1 >, 2 >=, 3 <, 4 <=, 5 ^, 6 ~, 7 >= v and < v2 */
    mp_ver v, v2;
} cmp_t;

/* A version that may be partial or wildcarded ("1", "1.5", "1.x", "1.5.x", "*"), as node-semver
 * accepts in a range. np: how many numeric components were given, 0 for a wildcard-only one. */
static int parse_partial(const char *p, mp_ver *v, int *np) {
    memset(v, 0, sizeof *v);
    *np = 0;
    for (int i = 0; i < 3; i++) {
        int wild = *p == 'x' || *p == 'X' || *p == '*';
        int val = 0;
        if (wild) p++;
        else if (isdigit((unsigned char)*p)) {
            const char *q = p;
            if ((val = digits(&q)) < 0) return -1;
            p = q;
            *np = i + 1;
        } else return -1;
        if (i == 0) v->major = val;
        else if (i == 1) v->minor = val;
        else v->patch = val;
        if (wild) break;   /* anything after x is ignored, as in node-semver */
        if (i < 2) {
            if (*p != '.') break;
            p++;
        }
    }
    if (*p == '-') {   /* a pre-release only on a full version */
        if (*np < 3) return -1;
        p++;
        size_t n = 0;
        while (*p && *p != '+' && n < sizeof v->pre - 1) v->pre[n++] = *p++;
        v->pre[n] = 0;
        if (!n) return -1;
    }
    if (*p == '+') {
        p++;
        if (!*p) return -1;
        while (*p) p++;
    }
    return *p ? -1 : 0;
}

static void with_zero_pre(mp_ver *v) { v->pre[0] = '0'; v->pre[1] = 0; }

/* A range with an exclusive upper bound: the upper version is the next one past the given parts.
 * n: how many parts the range named. */
static cmp_t range_pair(mp_ver lo, int n) {
    cmp_t c;
    memset(&c, 0, sizeof c);
    c.op = 7;
    c.v = lo;
    mp_ver hi = lo;
    hi.pre[0] = 0;
    if (n <= 1) { hi.major = lo.major + 1; hi.minor = hi.patch = 0; }
    else if (n == 2) { hi.minor = lo.minor + 1; hi.patch = 0; }
    with_zero_pre(&hi);
    c.v2 = hi;
    return c;
}

/* One token of a range into comparators: one, or two for a partial ("1.5" is >=1.5.0 <1.6.0-0) and
 * for ^ and ~. *nout receives how many were written; -1 when the token is not a range. */
static int parse_cmp(const char *s, size_t n, cmp_t *out, int *nout) {
    char b[80];
    *nout = 0;
    if (n >= sizeof b) return -1;
    memcpy(b, s, n);
    b[n] = 0;
    const char *p = b;
    int op;
    if (!strncmp(p, ">=", 2)) { op = 2; p += 2; }
    else if (!strncmp(p, "<=", 2)) { op = 4; p += 2; }
    else if (!strncmp(p, ">", 1)) { op = 1; p += 1; }
    else if (!strncmp(p, "<", 1)) { op = 3; p += 1; }
    else if (!strncmp(p, "=", 1)) { op = 0; p += 1; }
    else if (!strncmp(p, "^", 1)) { op = 5; p += 1; }
    else if (!strncmp(p, "~", 1)) { op = 6; p += 1; }
    else op = 0;
    if (!*p) {   /* ">= " and the like: no operand */
        if (op == 0) { cmp_t c; memset(&c, 0, sizeof c); c.op = 2; out[0] = c; *nout = 1; return 0; }
        return -1;
    }
    mp_ver v;
    int np = 0;
    if (parse_partial(p, &v, &np) < 0) return -1;
    if (np == 0) {   /* x, X, * */
        cmp_t c;
        memset(&c, 0, sizeof c);
        c.op = 2;   /* >= 0.0.0: anything */
        out[0] = c;
        *nout = 1;
        return 0;
    }
    if (op == 5 || op == 6) {
        /* ^ allows changes that do not modify the leftmost given non-zero part; ~ allows patch
         * changes when a minor is given, the whole major otherwise (node-semver's rules) */
        mp_ver hi;
        memset(&hi, 0, sizeof hi);
        if (op == 6 && np >= 2) {
            hi.major = v.major;
            hi.minor = v.minor + 1;
        } else if (op == 6 || np == 1) {
            hi.major = v.major + 1;
        } else if (v.major > 0) {
            hi.major = v.major + 1;
        } else if (np == 2 || v.minor > 0) {
            hi.minor = v.minor + 1;
        } else {
            hi.patch = v.patch + 1;
        }
        with_zero_pre(&hi);
        out[0].op = 7; out[0].v = v; out[0].v2 = hi;
        *nout = 1;
        return 0;
    }
    if (op == 0) {   /* bare, =: a partial is a range, a full version is exact */
        if (np == 3) { cmp_t c; memset(&c, 0, sizeof c); c.op = 0; c.v = v; out[0] = c; *nout = 1; return 0; }
        out[0] = range_pair(v, np);
        *nout = 1;
        return 0;
    }
    if (np == 3) {
        cmp_t c;
        memset(&c, 0, sizeof c);
        c.op = op; c.v = v;
        out[0] = c; *nout = 1;
        return 0;
    }
    /* a partial with an operator, as node-semver turns it */
    cmp_t c;
    memset(&c, 0, sizeof c);
    if (op == 1) {         /* >1.2   -> >=1.3.0 */
        c.op = 2; c.v = range_pair(v, np).v2; c.v.pre[0] = 0;
    } else if (op == 2) {  /* >=1.2  -> >=1.2.0 */
        c.op = 2; c.v = v;
    } else if (op == 3) {  /* <1.2   -> <1.2.0-0 */
        c.op = 3; c.v = v; with_zero_pre(&c.v);
    } else {               /* <=1.2  -> <1.3.0-0 */
        c.op = 3; c.v = range_pair(v, np).v2;
    }
    out[0] = c;
    *nout = 1;
    return 0;
}

/* Whether one comparator holds, ignoring the pre-release rule. */
static int holds(const cmp_t *c, const mp_ver *v) {
    int d = mp_ver_cmp(v, &c->v);
    switch (c->op) {
    case 0: return d == 0;
    case 1: return d > 0;
    case 2: return d >= 0;
    case 3: return d < 0;
    case 4: return d <= 0;
    case 7: return d >= 0 && mp_ver_cmp(v, &c->v2) < 0;
    }
    return 0;
}

int mp_satisfies(const char *version, const char *range) {
    mp_ver v;
    if (!range || !*range) return 1;
    if (mp_ver_parse(version, &v) < 0) return 0;
    const char *p = range;
    for (;;) {
        const char *or_end = strstr(p, "||");
        const char *end = or_end ? or_end : p + strlen(p);
        /* one AND set: comparators separated by spaces */
        cmp_t set[16];
        int n = 0, bad = 0, pre_ok = !v.pre[0];
        const char *s = p;
        while (s < end) {
            while (s < end && isspace((unsigned char)*s)) s++;
            if (s >= end) break;
            const char *e = s;
            while (e < end && !isspace((unsigned char)*e)) e++;
            cmp_t got[2];
            int ng = 0;
            if (n + 2 > 16 || parse_cmp(s, (size_t)(e - s), got, &ng) < 0) { bad = 1; break; }
            for (int i = 0; i < ng; i++) {
                if (got[i].v.pre[0] && got[i].v.major == v.major && got[i].v.minor == v.minor && got[i].v.patch == v.patch)
                    pre_ok = 1;
                set[n++] = got[i];
            }
            s = e;
        }
        if (!bad && pre_ok) {
            int all = n > 0;
            for (int i = 0; i < n; i++) if (!holds(&set[i], &v)) { all = 0; break; }
            if (all) return 1;
        }
        if (!or_end) return 0;
        p = or_end + 2;
    }
}
