/* Tests for literal extraction, byte searches and prefilters. */
#include <stdlib.h>

#include "../src/internal.h"
#include "testutil.h"

/* Format a literal set as "exact:{a,b}" or "inexact:{...}" or "none". */
static void fmt(const sv_litset *s, char *buf, size_t cap) {
    size_t i, len = 0;
    if (s->infinite) {
        snprintf(buf, cap, "none");
        return;
    }
    len += (size_t)snprintf(buf + len, cap - len, "%s:{", s->exact ? "exact" : "inexact");
    for (i = 0; i < s->n && len < cap; i++) {
        size_t k;
        if (i)
            buf[len++] = ',';
        for (k = 0; k < s->lits[i].len && len + 1 < cap; k++)
            buf[len++] = (char)s->lits[i].bytes[k];
    }
    snprintf(buf + len, cap - len, "}");
}

typedef int (*extract_fn)(const sv_ast *, sv_litset *);

static void check_lits(extract_fn fn, const char *pat, const char *want, int line) {
    sv_parsed p;
    sieve_error err;
    sv_litset s;
    char buf[512];
    t_checks++;
    if (sv_parse(pat, strlen(pat), 0, &p, &err)) {
        t_failures++;
        fprintf(stderr, "line %d: parse failed\n", line);
        return;
    }
    p.root = sv_ast_simplify(p.root);
    if (fn(p.root, &s)) {
        t_failures++;
        fprintf(stderr, "line %d: extraction failed\n", line);
        sv_parsed_free(&p);
        return;
    }
    /* Sort for a stable comparison. */
    {
        size_t i, j;
        for (i = 0; i < s.n; i++)
            for (j = i + 1; j < s.n; j++) {
                size_t li = s.lits[i].len, lj = s.lits[j].len;
                int c = memcmp(s.lits[i].bytes, s.lits[j].bytes, li < lj ? li : lj);
                if (c > 0 || (c == 0 && li > lj)) {
                    sv_lit t = s.lits[i];
                    s.lits[i] = s.lits[j];
                    s.lits[j] = t;
                }
            }
    }
    fmt(&s, buf, sizeof buf);
    if (strcmp(buf, want) != 0) {
        t_failures++;
        fprintf(stderr, "line %d: /%s/ want %s got %s\n", line, pat, want, buf);
    }
    sv_litset_free(&s);
    sv_parsed_free(&p);
}

#define PRE(p, w) check_lits(sv_lit_prefixes, p, w, __LINE__)
#define SUF(p, w) check_lits(sv_lit_suffixes, p, w, __LINE__)
#define REQ(p, w) check_lits(sv_lit_required, p, w, __LINE__)

static unsigned long long seed = 88172645463325252ull;
static unsigned rnd(unsigned n) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (unsigned)(seed % n);
}

static void byte_search(void) {
    uint8_t buf[300];
    int round;
    for (round = 0; round < 2000; round++) {
        size_t n = rnd(sizeof buf), i, off = rnd(8);
        uint8_t a = (uint8_t)('a' + rnd(6)), b = (uint8_t)('a' + rnd(6)),
                c = (uint8_t)('a' + rnd(6));
        const uint8_t *want1 = NULL, *want2 = NULL, *want3 = NULL, *wantr = NULL;
        if (off > n)
            off = n;
        for (i = 0; i < n; i++)
            buf[i] = (uint8_t)('a' + rnd(20));
        for (i = off; i < n; i++) {
            if (!want1 && buf[i] == a)
                want1 = buf + i;
            if (!want2 && (buf[i] == a || buf[i] == b))
                want2 = buf + i;
            if (!want3 && (buf[i] == a || buf[i] == b || buf[i] == c))
                want3 = buf + i;
        }
        for (i = n; i > off; i--)
            if (buf[i - 1] == a) {
                wantr = buf + i - 1;
                break;
            }
        CHECK(sv_memchr(buf + off, a, n - off) == want1);
        CHECK(sv_memchr2(buf + off, a, b, n - off) == want2);
        CHECK(sv_memchr3(buf + off, a, b, c, n - off) == want3);
        CHECK(sv_memrchr(buf + off, a, n - off) == wantr);
        {
            uint8_t nd[4];
            size_t nn = 1 + rnd(3), k;
            const uint8_t *naive = NULL;
            for (k = 0; k < nn; k++)
                nd[k] = (uint8_t)('a' + rnd(3));
            for (i = off; i + nn <= n; i++)
                if (memcmp(buf + i, nd, nn) == 0) {
                    naive = buf + i;
                    break;
                }
            CHECK(sv_memmem(buf + off, n - off, nd, nn) == naive);
        }
    }
}

static sv_litset make_set(const char *const *lits, size_t n) {
    sv_litset s;
    size_t i;
    s.lits = (sv_lit *)calloc(n, sizeof *s.lits);
    s.n = n;
    s.exact = 1;
    s.infinite = 0;
    for (i = 0; i < n; i++) {
        s.lits[i].len = strlen(lits[i]);
        s.lits[i].bytes = (uint8_t *)malloc(s.lits[i].len);
        memcpy(s.lits[i].bytes, lits[i], s.lits[i].len);
    }
    return s;
}

/* The prefilter must never report a position after the first real
 * occurrence of any literal. */
static void prefilter_bound(const char *const *lits, size_t n, const char *kind) {
    sv_litset s = make_set(lits, n);
    sv_prefilter *p = sv_prefilter_new(&s);
    int round;
    CHECK(p != NULL);
    if (!p) {
        sv_litset_free(&s);
        return;
    }
    CHECK_STR(sv_prefilter_kind(p), kind);
    for (round = 0; round < 500; round++) {
        uint8_t text[200];
        size_t len = rnd(sizeof text), i, at = rnd(10), first = SIZE_MAX, got;
        for (i = 0; i < len; i++)
            text[i] = (uint8_t)("abcdxyz"[rnd(7)]);
        if (at > len)
            at = len;
        for (i = at; i < len && first == SIZE_MAX; i++) {
            size_t k;
            for (k = 0; k < s.n; k++)
                if (i + s.lits[k].len <= len &&
                    memcmp(text + i, s.lits[k].bytes, s.lits[k].len) == 0) {
                    first = i;
                    break;
                }
        }
        got = sv_prefilter_find(p, text, at, len);
        if (first == SIZE_MAX) {
            /* No occurrence: a candidate may still be reported (memchr on
             * a first byte), but never before at. */
            CHECK(got == SIZE_MAX || got >= at);
        } else {
            CHECK_MSG(got != SIZE_MAX && got <= first && got >= at, "kind %s got %zu first %zu",
                      kind, got, first);
        }
    }
    sv_prefilter_free(p);
    sv_litset_free(&s);
}

void test_literal(void) {
    PRE("abc", "exact:{abc}");
    PRE("a|b", "exact:{a,b}");
    PRE("(?i)ab", "exact:{AB,Ab,aB,ab}");
    PRE("abc+", "inexact:{abc}");
    PRE("a*b", "none");
    PRE("\\w", "none");
    PRE("foo(bar|baz)", "exact:{foobar,foobaz}");
    PRE("x{3}", "inexact:{x}");
    PRE("\\bfoo\\b", "exact:{foo}");
    PRE("foo|bar|", "none");
    PRE("[ab][cd]", "exact:{ac,ad,bc,bd}");
    PRE("ab\\w", "inexact:{ab}");
    PRE("é", "exact:{é}");
    PRE("(?:abc){1,2}x", "inexact:{abc}");
    PRE("[^\\x00-\\x{10FFFF}]", "exact:{}");
    SUF("a+bc", "inexact:{abc}");
    SUF("\\w+\\.txt", "inexact:{.txt}");
    SUF("foo|bar", "exact:{bar,foo}");
    REQ("\\w+foo\\d", "inexact:{foo}");
    REQ("\\w+(?:foo|bar)\\d", "inexact:{bar,foo}");
    REQ("a\\w+longer", "inexact:{longer}");
    REQ("\\w+", "none");
    REQ("x*", "none");
    REQ("(?:a\\w+b)+", "inexact:{a}");
    byte_search();
    {
        const char *one[] = {"needle"};
        const char *bytes2[] = {"x", "zz"};
        const char *many[] = {"abcd", "bc", "dxy", "zzz", "yab"};
        const char *ac3[] = {"abc", "abd", "xbz"};
        prefilter_bound(one, 1, "memmem");
        prefilter_bound(bytes2, 2, "memchr2");
        prefilter_bound(many, 5, "aho-corasick");
        prefilter_bound(ac3, 3, "memchr2");
    }
    {
        const char *common[] = {"e"};
        sv_litset s = make_set(common, 1);
        CHECK(sv_prefilter_new(&s) == NULL);
        sv_litset_free(&s);
    }
}
