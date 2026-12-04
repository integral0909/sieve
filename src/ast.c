/* AST construction, simplification and queries. */
#include <stdio.h>

#include "internal.h"

sv_ast *sv_ast_new(sv_ast_kind kind) {
    sv_ast *a = (sv_ast *)calloc(1, sizeof *a);
    if (a)
        a->kind = kind;
    return a;
}

void sv_ast_free(sv_ast *a) {
    size_t i;
    if (!a)
        return;
    for (i = 0; i < a->nsubs; i++)
        sv_ast_free(a->subs[i]);
    free(a->subs);
    sv_ranges_free(&a->cls);
    free(a);
}

int sv_ast_push(sv_ast *p, sv_ast *c) {
    sv_ast **ns;
    if (!c)
        return -1;
    ns = (sv_ast **)realloc(p->subs, (p->nsubs + 1) * sizeof *ns);
    if (!ns) {
        sv_ast_free(c);
        return -1;
    }
    p->subs = ns;
    p->subs[p->nsubs++] = c;
    return 0;
}

sv_ast *sv_ast_clone(const sv_ast *a) {
    sv_ast *c = sv_ast_new(a->kind);
    size_t i;
    if (!c)
        return NULL;
    c->cp = a->cp;
    c->look = a->look;
    c->min = a->min;
    c->max = a->max;
    c->greedy = a->greedy;
    c->cap = a->cap;
    if (a->cls.n && sv_ranges_copy(&c->cls, &a->cls)) {
        sv_ast_free(c);
        return NULL;
    }
    for (i = 0; i < a->nsubs; i++) {
        if (sv_ast_push(c, sv_ast_clone(a->subs[i]))) {
            sv_ast_free(c);
            return NULL;
        }
    }
    return c;
}

/* Replace node a with its only child. */
static sv_ast *take_child(sv_ast *a, size_t i) {
    sv_ast *c = a->subs[i];
    a->subs[i] = NULL;
    sv_ast_free(a);
    return c;
}

static int is_single_char(const sv_ast *a) {
    return a->kind == SV_AST_LITERAL || (a->kind == SV_AST_CLASS && a->cls.n > 0);
}

static int class_add_node(sv_ranges *r, const sv_ast *a) {
    if (a->kind == SV_AST_LITERAL)
        return sv_ranges_add(r, a->cp, a->cp);
    return sv_ranges_add_set(r, a->cls.r, a->cls.n);
}

static int has_group(const sv_ast *a) {
    size_t i;
    if (a->kind == SV_AST_GROUP)
        return 1;
    for (i = 0; i < a->nsubs; i++)
        if (has_group(a->subs[i]))
            return 1;
    return 0;
}

static int is_zero_width(const sv_ast *a) {
    size_t i;
    switch (a->kind) {
    case SV_AST_EMPTY:
    case SV_AST_LOOK:
        return 1;
    case SV_AST_CONCAT:
    case SV_AST_ALT:
        for (i = 0; i < a->nsubs; i++)
            if (!is_zero_width(a->subs[i]))
                return 0;
        return 1;
    default:
        return 0;
    }
}

sv_ast *sv_ast_simplify(sv_ast *a) {
    size_t i, w;
    if (!a)
        return NULL;
    for (i = 0; i < a->nsubs; i++) {
        a->subs[i] = sv_ast_simplify(a->subs[i]);
        if (!a->subs[i]) {
            sv_ast_free(a);
            return NULL;
        }
    }
    switch (a->kind) {
    case SV_AST_CLASS:
        sv_ranges_canon(&a->cls);
        if (a->cls.n == 1 && a->cls.r[0].lo == a->cls.r[0].hi) {
            a->kind = SV_AST_LITERAL;
            a->cp = a->cls.r[0].lo;
            sv_ranges_free(&a->cls);
        }
        return a;
    case SV_AST_CONCAT: {
        /* Flatten nested concatenations and drop empty nodes. */
        sv_ast **out;
        size_t n = 0;
        for (i = 0; i < a->nsubs; i++) {
            if (a->subs[i]->kind == SV_AST_CONCAT)
                n += a->subs[i]->nsubs;
            else
                n++;
        }
        out = (sv_ast **)sv_calloc(n, sizeof *out);
        if (!out) {
            sv_ast_free(a);
            return NULL;
        }
        w = 0;
        for (i = 0; i < a->nsubs; i++) {
            sv_ast *c = a->subs[i];
            if (c->kind == SV_AST_CONCAT) {
                size_t j;
                for (j = 0; j < c->nsubs; j++) {
                    if (c->subs[j]->kind == SV_AST_EMPTY)
                        sv_ast_free(c->subs[j]);
                    else
                        out[w++] = c->subs[j];
                }
                c->nsubs = 0;
                sv_ast_free(c);
            } else if (c->kind == SV_AST_EMPTY) {
                sv_ast_free(c);
            } else {
                out[w++] = c;
            }
        }
        free(a->subs);
        a->subs = out;
        a->nsubs = w;
        if (w == 0) {
            a->kind = SV_AST_EMPTY;
            return a;
        }
        if (w == 1)
            return take_child(a, 0);
        return a;
    }
    case SV_AST_ALT: {
        sv_ast **out;
        size_t n = 0;
        for (i = 0; i < a->nsubs; i++)
            n += a->subs[i]->kind == SV_AST_ALT ? a->subs[i]->nsubs : 1;
        out = (sv_ast **)sv_calloc(n, sizeof *out);
        if (!out) {
            sv_ast_free(a);
            return NULL;
        }
        w = 0;
        for (i = 0; i < a->nsubs; i++) {
            sv_ast *c = a->subs[i];
            if (c->kind == SV_AST_ALT) {
                size_t j;
                for (j = 0; j < c->nsubs; j++)
                    out[w++] = c->subs[j];
                c->nsubs = 0;
                sv_ast_free(c);
            } else {
                out[w++] = c;
            }
        }
        free(a->subs);
        a->subs = out;
        a->nsubs = w;
        /* Merge runs of adjacent single-character alternatives into one
         * class. Order among single characters does not matter because
         * each consumes exactly one character. */
        w = 0;
        for (i = 0; i < a->nsubs; i++) {
            sv_ast *c = a->subs[i];
            if (w > 0 && is_single_char(c) && is_single_char(a->subs[w - 1])) {
                sv_ast *prev = a->subs[w - 1];
                if (prev->kind == SV_AST_LITERAL) {
                    uint32_t cp = prev->cp;
                    prev->kind = SV_AST_CLASS;
                    if (sv_ranges_add(&prev->cls, cp, cp)) {
                        a->nsubs = w;
                        for (; i < n; i++)
                            sv_ast_free(out[i]);
                        sv_ast_free(a);
                        return NULL;
                    }
                }
                if (class_add_node(&prev->cls, c)) {
                    a->nsubs = w;
                    for (; i < n; i++)
                        sv_ast_free(out[i]);
                    sv_ast_free(a);
                    return NULL;
                }
                sv_ranges_canon(&prev->cls);
                sv_ast_free(c);
            } else {
                a->subs[w++] = c;
            }
        }
        a->nsubs = w;
        if (w == 1)
            return take_child(a, 0);
        return a;
    }
    case SV_AST_REPEAT: {
        sv_ast *c = a->subs[0];
        if (a->min == 1 && a->max == 1)
            return take_child(a, 0);
        if (a->max == 0 || c->kind == SV_AST_EMPTY) {
            sv_ast_free(a);
            return sv_ast_new(SV_AST_EMPTY);
        }
        if (is_zero_width(c) && !has_group(c)) {
            /* Repeating an assertion changes nothing but whether it is
             * required. */
            if (a->min == 0) {
                sv_ast_free(a);
                return sv_ast_new(SV_AST_EMPTY);
            }
            return take_child(a, 0);
        }
        return a;
    }
    default:
        return a;
    }
}

int sv_ast_nullable(const sv_ast *a) {
    size_t i;
    switch (a->kind) {
    case SV_AST_EMPTY:
    case SV_AST_LOOK:
        return 1;
    case SV_AST_LITERAL:
    case SV_AST_CLASS:
        return 0;
    case SV_AST_REPEAT:
        return a->min == 0 || sv_ast_nullable(a->subs[0]);
    case SV_AST_GROUP:
        return sv_ast_nullable(a->subs[0]);
    case SV_AST_CONCAT:
        for (i = 0; i < a->nsubs; i++)
            if (!sv_ast_nullable(a->subs[i]))
                return 0;
        return 1;
    case SV_AST_ALT:
        for (i = 0; i < a->nsubs; i++)
            if (sv_ast_nullable(a->subs[i]))
                return 1;
        return 0;
    }
    return 0;
}

unsigned sv_ast_looks(const sv_ast *a) {
    unsigned r = a->kind == SV_AST_LOOK ? a->look : 0;
    size_t i;
    for (i = 0; i < a->nsubs; i++)
        r |= sv_ast_looks(a->subs[i]);
    return r;
}

int sv_ast_anchored_start(const sv_ast *a) {
    size_t i;
    switch (a->kind) {
    case SV_AST_LOOK:
        return a->look == SV_LOOK_START_TEXT;
    case SV_AST_GROUP:
        return sv_ast_anchored_start(a->subs[0]);
    case SV_AST_REPEAT:
        return a->min > 0 && sv_ast_anchored_start(a->subs[0]);
    case SV_AST_CONCAT:
        for (i = 0; i < a->nsubs; i++) {
            if (sv_ast_anchored_start(a->subs[i]))
                return 1;
            if (!is_zero_width(a->subs[i]))
                return 0;
        }
        return 0;
    case SV_AST_ALT:
        for (i = 0; i < a->nsubs; i++)
            if (!sv_ast_anchored_start(a->subs[i]))
                return 0;
        return a->nsubs > 0;
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Dumping                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t cap, len;
} dumpbuf;

static void dput(dumpbuf *d, const char *s) {
    size_t n = strlen(s);
    if (d->len + 1 >= d->cap)
        return;
    if (n > d->cap - d->len - 1)
        n = d->cap - d->len - 1;
    memcpy(d->buf + d->len, s, n);
    d->len += n;
    d->buf[d->len] = '\0';
}

static void dcp(dumpbuf *d, uint32_t cp) {
    char tmp[16];
    if (cp >= 0x21 && cp < 0x7F && cp != '[' && cp != ']' && cp != '-' && cp != '\\') {
        tmp[0] = (char)cp;
        tmp[1] = '\0';
    } else {
        snprintf(tmp, sizeof tmp, "\\x{%X}", (unsigned)cp);
    }
    dput(d, tmp);
}

static void dump(const sv_ast *a, dumpbuf *d) {
    size_t i;
    char tmp[64];
    switch (a->kind) {
    case SV_AST_EMPTY:
        dput(d, "empty");
        return;
    case SV_AST_LITERAL:
        dput(d, "lit(");
        dcp(d, a->cp);
        dput(d, ")");
        return;
    case SV_AST_CLASS:
        dput(d, "cls[");
        for (i = 0; i < a->cls.n; i++) {
            dcp(d, a->cls.r[i].lo);
            if (a->cls.r[i].hi != a->cls.r[i].lo) {
                dput(d, "-");
                dcp(d, a->cls.r[i].hi);
            }
        }
        dput(d, "]");
        return;
    case SV_AST_LOOK:
        snprintf(tmp, sizeof tmp, "look(%u)", a->look);
        dput(d, tmp);
        return;
    case SV_AST_REPEAT:
        if (a->max == SV_REPEAT_INF)
            snprintf(tmp, sizeof tmp, "rep{%u,}%s(", (unsigned)a->min, a->greedy ? "" : "?");
        else
            snprintf(tmp, sizeof tmp, "rep{%u,%u}%s(", (unsigned)a->min, (unsigned)a->max,
                     a->greedy ? "" : "?");
        dput(d, tmp);
        dump(a->subs[0], d);
        dput(d, ")");
        return;
    case SV_AST_GROUP:
        snprintf(tmp, sizeof tmp, "group%u(", (unsigned)a->cap);
        dput(d, tmp);
        dump(a->subs[0], d);
        dput(d, ")");
        return;
    case SV_AST_CONCAT:
    case SV_AST_ALT:
        dput(d, a->kind == SV_AST_CONCAT ? "cat(" : "alt(");
        for (i = 0; i < a->nsubs; i++) {
            if (i)
                dput(d, a->kind == SV_AST_CONCAT ? " " : "|");
            dump(a->subs[i], d);
        }
        dput(d, ")");
        return;
    }
}

void sv_ast_dump(const sv_ast *a, char *buf, size_t cap) {
    dumpbuf d;
    d.buf = buf;
    d.cap = cap;
    d.len = 0;
    if (cap)
        buf[0] = '\0';
    dump(a, &d);
}
