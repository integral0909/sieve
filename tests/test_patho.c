/* Pathological patterns must take time linear in the input length. For each
 * pattern, one search over an input of 8n units is compared with eight
 * searches over an input of n units. With linear time both take about the
 * same; quadratic time would make the long search eight times slower. The
 * check allows a factor of three for timer noise. Every search must also
 * finish quickly in absolute terms. */
#include <stdlib.h>
#include <time.h>

#include "harness.h"
#include "testutil.h"

static double now(void) {
    return (double)clock() / CLOCKS_PER_SEC;
}

static char *repeat_text(const char *unit, size_t n, const char *tail) {
    size_t ul = strlen(unit), tl = strlen(tail), i;
    char *t = (char *)malloc(ul * n + tl + 1);
    for (i = 0; i < n; i++)
        memcpy(t + i * ul, unit, ul);
    memcpy(t + n * ul, tail, tl + 1);
    return t;
}

/* Time one search (all matches) with the given engine. */
static double time_search(sieve_regex *re, sieve_cache *c, int engine, const char *text, size_t len,
                          long *matches) {
    size_t pos = 0, last = SIEVE_NOPOS;
    sieve_span m;
    double t0 = now();
    int r;
    *matches = 0;
    while ((r = sv_iter_step(re, c, engine, text, len, &pos, &last, &m, 1)) == 1)
        (*matches)++;
    if (r < 0 && r != SV_NOT_APPLICABLE)
        *matches = -1;
    return now() - t0;
}

static void check_linear(const char *pat, const char *unit, const char *tail, size_t n,
                         int engine) {
    sieve_error err;
    sieve_regex *re = sieve_compile(pat, strlen(pat), 0, &err);
    sieve_cache *c;
    char *small, *big;
    double ts = 0, tb = 0;
    long ms, mb;
    int k;
    t_checks++;
    if (!re) {
        t_failures++;
        fprintf(stderr, "patho: /%s/ failed to compile\n", pat);
        return;
    }
    c = sieve_cache_new(re);
    small = repeat_text(unit, n, tail);
    big = repeat_text(unit, 8 * n, tail);
    /* Warm up caches, then take the best of three runs. */
    time_search(re, c, engine, small, strlen(small), &ms);
    time_search(re, c, engine, big, strlen(big), &mb);
    for (k = 0; k < 3; k++) {
        double a = 0, b;
        int rep;
        for (rep = 0; rep < 8; rep++)
            a += time_search(re, c, engine, small, strlen(small), &ms);
        b = time_search(re, c, engine, big, strlen(big), &mb);
        if (k == 0 || a < ts)
            ts = a;
        if (k == 0 || b < tb)
            tb = b;
    }
    if (ms < 0 || mb < 0) {
        t_failures++;
        fprintf(stderr, "patho: /%s/ search error\n", pat);
    } else if (tb > 10.0 || tb > 3.0 * ts + 0.003) {
        t_failures++;
        fprintf(stderr, "patho: /%s/ %s not linear: %.4fs for 8 x %zu units, %.4fs for %zu units\n",
                pat, h_engine_name(engine), ts, n, tb, 8 * n);
    }
    free(small);
    free(big);
    sieve_cache_free(c);
    sieve_free(re);
}

void test_patho(void) {
    static const struct {
        const char *pat, *unit, *tail;
        size_t n;
    } cases[] = {
        {"(a*)*b", "a", "", 20000},
        {"(a*)*b", "a", "b", 20000},
        {"(x+x+)+y", "x", "", 20000},
        {"(a|aa)+$", "a", "!", 20000},
        {"(a|a)*b", "a", "", 20000},
        {"(.*a){12}", "a", "", 5000},
        {"(\\w+\\s?)+$", "word ", "!", 4000},
        {"^(a+)+$", "a", "b", 20000},
        {"(?:a?){30}a{30}", "a", "", 2000},
        {"[a-z]*[0-9]", "abcdefgh", "", 4000},
        {"(\\p{L}|\\d)+x", "é1", "", 5000},
        {"a{1,200}b", "a", "", 8000},
        {".*.*=.*", "x", "", 20000},
        {"[ab]*a[ab]{14}", "ab", "", 100000},
        {"(?:x|y)*y[xy]{10}z", "xy", "", 20000},
    };
    size_t i;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        check_linear(cases[i].pat, cases[i].unit, cases[i].tail, cases[i].n, SV_ENGINE_AUTO);
        check_linear(cases[i].pat, cases[i].unit, cases[i].tail, cases[i].n / 4, SV_ENGINE_PIKE);
    }
}
