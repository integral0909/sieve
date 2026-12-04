/* Literal extraction. From the simplified AST, find small sets of byte
 * strings that every match must start with (prefixes), end with
 * (suffixes), or contain (required literals). They feed the prefilters. */
#include "internal.h"

#define MAX_CLASS_CPS 16

void sv_litset_free(sv_litset *s) {
    size_t i;
    for (i = 0; i < s->n; i++)
        free(s->lits[i].bytes);
    free(s->lits);
    s->lits = NULL;
    s->n = 0;
}

static int set_add(sv_litset *s, const uint8_t *b, size_t len) {
    size_t i;
    sv_lit *nl;
    for (i = 0; i < s->n; i++)
        if (s->lits[i].len == len && memcmp(s->lits[i].bytes, b, len) == 0)
            return 0;
    nl = (sv_lit *)realloc(s->lits, (s->n + 1) * sizeof *nl);
    if (!nl)
        return -1;
    s->lits = nl;
    s->lits[s->n].bytes = (uint8_t *)malloc(len ? len : 1);
    if (!s->lits[s->n].bytes)
        return -1;
    if (len)
        memcpy(s->lits[s->n].bytes, b, len);
    s->lits[s->n].len = len;
    s->n++;
    return 0;
}

static void set_init(sv_litset *s) {
    s->lits = NULL;
    s->n = 0;
    s->exact = 1;
    s->infinite = 0;
}

static int set_empty_string(sv_litset *s) {
    set_init(s);
    return set_add(s, (const uint8_t *)"", 0);
}

static void set_infinite(sv_litset *s) {
    sv_litset_free(s);
    set_init(s);
    s->exact = 0;
    s->infinite = 1;
}

static size_t class_size(const sv_ranges *r) {
    size_t i, n = 0;
    for (i = 0; i < r->n; i++) {
        n += (size_t)(r->r[i].hi - r->r[i].lo) + 1;
        if (n > MAX_CLASS_CPS)
            return n;
    }
    return n;
}

/* Literal set for a single character node. */
static int char_set(const sv_ast *a, sv_litset *out) {
    uint8_t buf[4];
    set_init(out);
    if (a->kind == SV_AST_LITERAL)
        return set_add(out, buf, sv_utf8_encode(a->cp, buf));
    if (class_size(&a->cls) > MAX_CLASS_CPS) {
        set_infinite(out);
        return 0;
    }
    {
        size_t i;
        uint32_t c;
        for (i = 0; i < a->cls.n; i++)
            for (c = a->cls.r[i].lo; c <= a->cls.r[i].hi; c++) {
                if (c >= 0xD800 && c <= 0xDFFF)
                    continue;
                if (set_add(out, buf, sv_utf8_encode(c, buf)))
                    return -1;
            }
    }
    return 0;
}

/* Concatenate: out = a x b (prefix direction: a then b; suffix direction:
 * b then a). Returns 1 if the result had to be cut short. */
static int cross(sv_litset *a, const sv_litset *b, int suffix, int *err) {
    sv_litset r;
    size_t i, j;
    int cut = 0;
    if (a->n * b->n > SV_LIT_MAX_COUNT)
        return 1;
    set_init(&r);
    for (i = 0; i < a->n; i++) {
        for (j = 0; j < b->n; j++) {
            uint8_t tmp[2 * SV_LIT_MAX_LEN];
            const sv_lit *x = &a->lits[i], *y = &b->lits[j];
            size_t len = x->len + y->len;
            if (suffix) {
                memcpy(tmp, y->bytes, y->len);
                memcpy(tmp + y->len, x->bytes, x->len);
            } else {
                memcpy(tmp, x->bytes, x->len);
                memcpy(tmp + x->len, y->bytes, y->len);
            }
            if (len > SV_LIT_MAX_LEN) {
                cut = 1;
                if (suffix)
                    memmove(tmp, tmp + len - SV_LIT_MAX_LEN, SV_LIT_MAX_LEN);
                len = SV_LIT_MAX_LEN;
            }
            if (set_add(&r, tmp, len)) {
                *err = 1;
                sv_litset_free(&r);
                return 1;
            }
        }
    }
    sv_litset_free(a);
    *a = r;
    return cut;
}

static int extract(const sv_ast *a, int suffix, sv_litset *out) {
    size_t i;
    switch (a->kind) {
    case SV_AST_EMPTY:
    case SV_AST_LOOK:
        return set_empty_string(out);
    case SV_AST_LITERAL:
    case SV_AST_CLASS:
        return char_set(a, out);
    case SV_AST_GROUP:
        return extract(a->subs[0], suffix, out);
    case SV_AST_REPEAT:
        if (a->min == 0) {
            if (set_empty_string(out))
                return -1;
            out->exact = 0;
            return 0;
        }
        if (extract(a->subs[0], suffix, out))
            return -1;
        if (!(a->min == 1 && a->max == 1))
            out->exact = 0;
        return 0;
    case SV_AST_CONCAT: {
        if (set_empty_string(out))
            return -1;
        for (i = 0; i < a->nsubs; i++) {
            size_t k = suffix ? a->nsubs - 1 - i : i;
            sv_litset x;
            int err = 0;
            if (extract(a->subs[k], suffix, &x)) {
                sv_litset_free(&x);
                return -1;
            }
            if (x.infinite) {
                out->exact = 0;
                sv_litset_free(&x);
                break;
            }
            if (cross(out, &x, suffix, &err)) {
                sv_litset_free(&x);
                if (err)
                    return -1;
                out->exact = 0;
                break;
            }
            if (!x.exact) {
                out->exact = 0;
                sv_litset_free(&x);
                break;
            }
            sv_litset_free(&x);
        }
        return 0;
    }
    case SV_AST_ALT:
        set_init(out);
        for (i = 0; i < a->nsubs; i++) {
            sv_litset x;
            size_t j;
            if (extract(a->subs[i], suffix, &x)) {
                sv_litset_free(&x);
                return -1;
            }
            if (x.infinite || out->n + x.n > SV_LIT_MAX_COUNT) {
                sv_litset_free(&x);
                set_infinite(out);
                return 0;
            }
            for (j = 0; j < x.n; j++)
                if (set_add(out, x.lits[j].bytes, x.lits[j].len)) {
                    sv_litset_free(&x);
                    return -1;
                }
            if (!x.exact)
                out->exact = 0;
            sv_litset_free(&x);
        }
        return 0;
    }
    return 0;
}

/* A set with an empty literal cannot filter anything. */
static void finish(sv_litset *s) {
    size_t i;
    for (i = 0; i < s->n; i++) {
        if (s->lits[i].len == 0) {
            set_infinite(s);
            return;
        }
    }
    if (s->n == 0 && !s->infinite)
        s->exact = 1; /* matches nothing */
}

int sv_lit_prefixes(const sv_ast *a, sv_litset *out) {
    if (extract(a, 0, out)) {
        sv_litset_free(out);
        return -1;
    }
    finish(out);
    return 0;
}

int sv_lit_suffixes(const sv_ast *a, sv_litset *out) {
    if (extract(a, 1, out)) {
        sv_litset_free(out);
        return -1;
    }
    finish(out);
    return 0;
}

/* Higher is better: long shortest literal, few literals. */
static long score(const sv_litset *s) {
    size_t i, minlen = SIZE_MAX;
    if (s->infinite || s->n == 0)
        return -1;
    for (i = 0; i < s->n; i++)
        if (s->lits[i].len < minlen)
            minlen = s->lits[i].len;
    if (minlen == 0)
        return -1;
    if (minlen > 8)
        minlen = 8;
    return (long)minlen * 100 - (long)s->n;
}

static int required(const sv_ast *a, sv_litset *out);

/* Required set for the concatenation of subs[from..]. */
static int required_concat(const sv_ast *a, sv_litset *out) {
    size_t i;
    long best = -1;
    set_init(out);
    set_infinite(out);
    for (i = 0; i < a->nsubs; i++) {
        sv_ast tmp;
        sv_litset x;
        long sc;
        /* Prefixes of the rest of the concatenation starting at sub i. */
        memset(&tmp, 0, sizeof tmp);
        tmp.kind = SV_AST_CONCAT;
        tmp.subs = a->subs + i;
        tmp.nsubs = a->nsubs - i;
        if (sv_lit_prefixes(&tmp, &x))
            return -1;
        sc = score(&x);
        if (sc > best) {
            sv_litset_free(out);
            *out = x;
            best = sc;
        } else {
            sv_litset_free(&x);
        }
        /* A required set inside sub i also works. */
        if (a->subs[i]->kind != SV_AST_LITERAL && a->subs[i]->kind != SV_AST_CLASS) {
            if (required(a->subs[i], &x))
                return -1;
            sc = score(&x);
            if (sc > best) {
                sv_litset_free(out);
                *out = x;
                best = sc;
            } else {
                sv_litset_free(&x);
            }
        }
    }
    return 0;
}

static int required(const sv_ast *a, sv_litset *out) {
    size_t i;
    switch (a->kind) {
    case SV_AST_LITERAL:
    case SV_AST_CLASS:
        if (char_set(a, out))
            return -1;
        finish(out);
        return 0;
    case SV_AST_GROUP:
        return required(a->subs[0], out);
    case SV_AST_REPEAT:
        if (a->min == 0) {
            set_init(out);
            set_infinite(out);
            return 0;
        }
        return required(a->subs[0], out);
    case SV_AST_CONCAT:
        return required_concat(a, out);
    case SV_AST_ALT:
        set_init(out);
        for (i = 0; i < a->nsubs; i++) {
            sv_litset x;
            size_t j;
            if (required(a->subs[i], &x))
                return -1;
            if (x.infinite || out->n + x.n > SV_LIT_MAX_COUNT) {
                sv_litset_free(&x);
                set_infinite(out);
                return 0;
            }
            for (j = 0; j < x.n; j++)
                if (set_add(out, x.lits[j].bytes, x.lits[j].len)) {
                    sv_litset_free(&x);
                    return -1;
                }
            sv_litset_free(&x);
        }
        out->exact = 0;
        finish(out);
        return 0;
    default:
        set_init(out);
        set_infinite(out);
        return 0;
    }
}

int sv_lit_required(const sv_ast *a, sv_litset *out) {
    sv_litset suf;
    if (required(a, out)) {
        sv_litset_free(out);
        return -1;
    }
    finish(out);
    /* Every match ends with a suffix literal, so a suffix set is also a
     * required set; keep whichever scores better. */
    if (sv_lit_suffixes(a, &suf)) {
        sv_litset_free(out);
        return -1;
    }
    if (score(&suf) > score(out)) {
        sv_litset_free(out);
        *out = suf;
    } else {
        sv_litset_free(&suf);
    }
    out->exact = 0;
    return 0;
}
