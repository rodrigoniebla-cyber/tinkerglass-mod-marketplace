// A small JSON reader for the proxy's catalog and a release's metadata: objects, arrays, strings,
// numbers, true/false/null, UTF-8 escapes (\uXXXX to UTF-8, surrogate pairs included). Depth and
// node count are bounded, so a hostile catalog cannot exhaust the program.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include <stdlib.h>
#include <string.h>

#include "mp.h"

#define MP_JSON_MAX_DEPTH 64
#define MP_JSON_MAX_NODES 200000

typedef struct {
    const char *p, *end;
    char *err;
    size_t n;
    int nodes;
    int depth;
} parser;

static mp_jval *node(mp_jtype t) {
    mp_jval *v = calloc(1, sizeof *v);
    if (v) v->t = t;
    return v;
}

static void fail(parser *s, const char *what) {
    if (s->err && !s->err[0]) snprintf(s->err, s->n, "%s", what);
}

static void ws(parser *s) {
    while (s->p < s->end && (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r')) s->p++;
}

static int push(mp_jval *v, mp_jtype t) {
    if (v->n == v->cap) {
        int cap = v->cap ? v->cap * 2 : 8;
        mp_jval **items = realloc(v->items, (size_t)cap * sizeof *items);
        if (!items) return -1;
        v->items = items;
        if (t == MP_OBJ) {
            char **keys = realloc(v->keys, (size_t)cap * sizeof *keys);
            if (!keys) return -1;
            v->keys = keys;
            size_t *klens = realloc(v->klens, (size_t)cap * sizeof *klens);
            if (!klens) return -1;
            v->klens = klens;
        }
        v->cap = cap;
    }
    return 0;
}

static int utf8(char *out, unsigned cp) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xc0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3f)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); out[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static int hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    return 0;
}

/* A string, into a fresh buffer with tracked length; NULL on a syntax error.
 * The buffer grows with the decoded content; embedded NULs are preserved. */
static char *string(parser *s, size_t *out_len) {
    if (s->p >= s->end || *s->p != '"') { fail(s, "expected a string"); return NULL; }
    s->p++;
    size_t cap = 256, len = 0;
    char *out = malloc(cap);
    if (!out) { fail(s, "out of memory"); return NULL; }
    /* every branch writes through this: an escape is one byte like a plain character, and a
     * string of them would otherwise run past a buffer only the plain path grew */
#define PUT(c)                                                                                     \
    do {                                                                                           \
        if (len + 1 >= cap) {                                                                      \
            cap *= 2;                                                                              \
            char *nout = realloc(out, cap);                                                        \
            if (!nout) { free(out); fail(s, "out of memory"); return NULL; }                        \
            out = nout;                                                                            \
        }                                                                                          \
        out[len++] = (char)(c);                                                                    \
    } while (0)
    while (s->p < s->end) {
        unsigned char c = (unsigned char)*s->p++;
        if (c == '"') {
            out[len] = 0;
            if (out_len) *out_len = len;
            return out;
        }
        if (c < 0x20) break;
        if (c != '\\') { PUT(c); continue; }
        if (s->p >= s->end) break;
        char e = *s->p++;
        switch (e) {
        case '"': PUT('"'); break;
        case '\\': PUT('\\'); break;
        case '/': PUT('/'); break;
        case 'b': PUT('\b'); break;
        case 'f': PUT('\f'); break;
        case 'n': PUT('\n'); break;
        case 'r': PUT('\r'); break;
        case 't': PUT('\t'); break;
        case 'u': {
            unsigned cp, lo;
            if (s->end - s->p < 4 || hex4(s->p, &cp)) { free(out); fail(s, "bad \\u escape"); return NULL; }
            s->p += 4;
            if (cp >= 0xd800 && cp <= 0xdbff && s->end - s->p >= 6 && s->p[0] == '\\' && s->p[1] == 'u' &&
                hex4(s->p + 2, &lo) == 0 && lo >= 0xdc00 && lo <= 0xdfff) {
                cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                s->p += 6;
            } else if (cp >= 0xd800 && cp <= 0xdfff) {
                cp = 0xfffd;
            }
            if (len + 4 >= cap) {
                cap *= 2;
                char *nout = realloc(out, cap);
                if (!nout) { free(out); fail(s, "out of memory"); return NULL; }
                out = nout;
            }
            len += (size_t)utf8(out + len, cp);
            break;
        }
        default: free(out); fail(s, "bad escape"); return NULL;
        }
    }
    free(out);
    fail(s, "unterminated string");
    return NULL;
}

static mp_jval *value(parser *s);

static mp_jval *object(parser *s) {
    mp_jval *v = node(MP_OBJ);
    if (!v) { fail(s, "out of memory"); return NULL; }
    s->p++;   /* { */
    ws(s);
    if (s->p < s->end && *s->p == '}') { s->p++; return v; }
    for (;;) {
        ws(s);
        size_t klen = 0;
        char *k = string(s, &klen);
        if (!k) { mp_json_free(v); return NULL; }
        ws(s);
        if (s->p >= s->end || *s->p != ':') { free(k); mp_json_free(v); fail(s, "expected ':'"); return NULL; }
        s->p++;
        mp_jval *x = value(s);
        if (!x) { free(k); mp_json_free(v); return NULL; }
        if (push(v, MP_OBJ) < 0) { free(k); mp_json_free(x); mp_json_free(v); fail(s, "out of memory"); return NULL; }
        v->keys[v->n] = k;
        v->klens[v->n] = klen;
        v->items[v->n] = x;
        v->n++;
        ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; continue; }
        if (s->p < s->end && *s->p == '}') { s->p++; return v; }
        mp_json_free(v);
        fail(s, "expected ',' or '}'");
        return NULL;
    }
}

static mp_jval *array(parser *s) {
    mp_jval *v = node(MP_ARR);
    if (!v) { fail(s, "out of memory"); return NULL; }
    s->p++;   /* [ */
    ws(s);
    if (s->p < s->end && *s->p == ']') { s->p++; return v; }
    for (;;) {
        mp_jval *x = value(s);
        if (!x) { mp_json_free(v); return NULL; }
        if (push(v, MP_ARR) < 0) { mp_json_free(x); mp_json_free(v); fail(s, "out of memory"); return NULL; }
        v->items[v->n++] = x;
        ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; continue; }
        if (s->p < s->end && *s->p == ']') { s->p++; return v; }
        mp_json_free(v);
        fail(s, "expected ',' or ']'");
        return NULL;
    }
}

static mp_jval *value(parser *s) {
    if (++s->nodes > MP_JSON_MAX_NODES || ++s->depth > MP_JSON_MAX_DEPTH) {
        fail(s, "too deep or too large");
        return NULL;
    }
    ws(s);
    mp_jval *v = NULL;
    if (s->p >= s->end) { fail(s, "unexpected end"); }
    else if (*s->p == '{') v = object(s);
    else if (*s->p == '[') v = array(s);
        else if (*s->p == '"') {
            size_t slen = 0;
            char *str = string(s, &slen);
            if (str && (v = node(MP_STR))) {
                v->str = str;
                v->len = slen;
            }
            else free(str);
    } else if (!strncmp(s->p, "true", 4)) { s->p += 4; if ((v = node(MP_BOOL))) v->b = 1; }
    else if (!strncmp(s->p, "false", 5)) { s->p += 5; if ((v = node(MP_BOOL))) v->b = 0; }
    else if (!strncmp(s->p, "null", 4)) { s->p += 4; v = node(MP_NULL); }
    else {
        char *end;
        double d = strtod(s->p, &end);
        if (end == s->p || (size_t)(end - s->p) > (size_t)(s->end - s->p)) fail(s, "unexpected character");
        else { s->p = end; if ((v = node(MP_NUM))) v->num = d; }
    }
    s->depth--;
    return v;
}

mp_jval *mp_json_parse(const char *text, size_t len, char *err, size_t n) {
    parser s = { .p = text, .end = text + len, .err = err, .n = n, .nodes = 0, .depth = 0 };
    if (err && n) err[0] = 0;
    mp_jval *v = value(&s);
    if (!v) return NULL;
    ws(&s);
    if (s.p != s.end) {
        mp_json_free(v);
        fail(&s, "trailing data after the value");
        return NULL;
    }
    return v;
}

void mp_json_free(mp_jval *v) {
    if (!v) return;
    for (int i = 0; i < v->n; i++) {
        mp_json_free(v->items[i]);
        if (v->keys) free(v->keys[i]);
    }
    free(v->items);
    free(v->keys);
    free(v->klens);
    free(v->str);
    free(v);
}

const mp_jval *mp_json_get(const mp_jval *obj, const char *key) {
    if (!obj || obj->t != MP_OBJ) return NULL;
    size_t klen = strlen(key);
    for (int i = 0; i < obj->n; i++)
        if (obj->klens[i] == klen && !memcmp(obj->keys[i], key, klen)) return obj->items[i];
    return NULL;
}

const char *mp_json_str(const mp_jval *obj, const char *key) {
    const mp_jval *v = mp_json_get(obj, key);
    return v && v->t == MP_STR ? v->str : NULL;
}

double mp_json_num(const mp_jval *obj, const char *key, double dflt) {
    const mp_jval *v = mp_json_get(obj, key);
    return v && v->t == MP_NUM ? v->num : dflt;
}

int mp_json_int(const mp_jval *obj, const char *key, int dflt) {
    return (int)mp_json_num(obj, key, dflt);
}

/* The proxy's numeric ids are not bounded to 32 bits: read them as long long, 0 when absent,
 * negative or out of the safe-integer range the host accepts. */
long long mp_json_id(const mp_jval *obj, const char *key) {
    const mp_jval *v = mp_json_get(obj, key);
    if (!v || v->t != MP_NUM || !(v->num >= 1) || v->num > 9007199254740991.0) return 0;
    return (long long)v->num;
}

/* ---- writing (a manifest kept for the page and the install) ------------------------------------ */

typedef struct { char *out; size_t n, cap; int fail; } writer;

static void w_bytes(writer *w, const char *s, size_t k) {
    if (w->fail) return;
    if (w->n + k >= w->cap) { w->fail = 1; return; }
    memcpy(w->out + w->n, s, k);
    w->n += k;
    w->out[w->n] = 0;
}

static void w_str(writer *w, const char *s, size_t len) {
    char b[8];
    w_bytes(w, "\"", 1);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': w_bytes(w, "\\\"", 2); break;
        case '\\': w_bytes(w, "\\\\", 2); break;
        case '\n': w_bytes(w, "\\n", 2); break;
        case '\r': w_bytes(w, "\\r", 2); break;
        case '\t': w_bytes(w, "\\t", 2); break;
        case '\0': w_bytes(w, "\\u0000", 6); break;
        default:
            if (c < 0x20) { snprintf(b, sizeof b, "\\u%04x", c); w_bytes(w, b, 6); }
            else w_bytes(w, (const char *)&c, 1);
        }
    }
    w_bytes(w, "\"", 1);
}

static void w_val(writer *w, const mp_jval *v) {
    char b[64];
    switch (v->t) {
    case MP_NULL: w_bytes(w, "null", 4); break;
    case MP_BOOL: w_bytes(w, v->b ? "true" : "false", v->b ? 4 : 5); break;
    case MP_NUM:
        snprintf(b, sizeof b, "%.17g", v->num);
        w_bytes(w, b, strlen(b));
        break;
    case MP_STR: w_str(w, v->str, v->len); break;
    case MP_ARR:
        w_bytes(w, "[", 1);
        for (int i = 0; i < v->n; i++) {
            if (i) w_bytes(w, ",", 1);
            w_val(w, v->items[i]);
        }
        w_bytes(w, "]", 1);
        break;
    case MP_OBJ:
        w_bytes(w, "{", 1);
        for (int i = 0; i < v->n; i++) {
            if (i) w_bytes(w, ",", 1);
            w_str(w, v->keys[i], v->klens[i]);
            w_bytes(w, ":", 1);
            w_val(w, v->items[i]);
        }
        w_bytes(w, "}", 1);
        break;
    }
}

/* The value as compact JSON into out; -1 when it does not fit. */
int mp_json_write(const mp_jval *v, char *out, size_t n) {
    writer w = { out, 0, n, 0 };
    if (!n) return -1;
    out[0] = 0;
    w_val(&w, v);
    return w.fail ? -1 : 0;
}

