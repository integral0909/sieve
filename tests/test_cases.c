/* Runs the match table through every engine and the reference matcher. */
#include <stdlib.h>

#include "cases.h"
#include "harness.h"
#include "ref.h"
#include "testutil.h"

static unsigned long ran[SV_ENGINE_COUNT + 1];

static void run_case(const sv_tcase *tc, unsigned long idx) {
    sieve_error err;
    sieve_regex *re = sieve_compile(tc->pattern, strlen(tc->pattern), tc->flags, &err);
    sieve_cache *c;
    hbuf want0 = {0};
    int engine;
    size_t tlen = strlen(tc->text);
    t_checks++;
    if (strcmp(tc->want, "ERR") == 0) {
        if (re) {
            t_failures++;
            fprintf(stderr, "case %lu /%s/: expected a compile error\n", idx, tc->pattern);
            sieve_free(re);
        }
        return;
    }
    if (!re) {
        t_failures++;
        fprintf(stderr, "case %lu /%s/: compile error: %s\n", idx, tc->pattern, err.message);
        return;
    }
    c = sieve_cache_new(re);
    h_group0(tc->want, &want0);
    for (engine = 0; engine < SV_ENGINE_COUNT; engine++) {
        int pass;
        for (pass = 0; pass < 2; pass++) {
            hbuf got = {0};
            int g0 = engine == SV_ENGINE_DFA;
            unsigned fl = pass ? SV_INPUT_NO_PREFILTER : 0;
            int r = h_iterate(re, c, engine, tc->text, tlen, g0, fl, &got);
            if (r == SV_NOT_APPLICABLE || (engine == SV_ENGINE_AUTO && pass)) {
                hbuf_free(&got);
                continue;
            }
            t_checks++;
            if (!pass)
                ran[engine]++;
            if (r != 0 || strcmp(got.s, g0 ? want0.s : tc->want) != 0) {
                t_failures++;
                fprintf(stderr,
                        "case %lu /%s/ on \"%s\" engine %s%s: want \"%s\" got \"%s\" (r=%d)\n", idx,
                        tc->pattern, tc->text, h_engine_name(engine), pass ? " (no prefilter)" : "",
                        g0 ? want0.s : tc->want, got.s, r);
            }
            hbuf_free(&got);
        }
    }
    {
        sv_parsed p;
        sieve_error e2;
        if (sv_parse(tc->pattern, strlen(tc->pattern), tc->flags, &p, &e2) == 0) {
            if (ref_comparable(p.root)) {
                hbuf got = {0};
                int r = h_iterate_ref(p.root, p.ngroups, tc->text, tlen, &got);
                t_checks++;
                ran[SV_ENGINE_COUNT]++;
                if (r != 0 || strcmp(got.s, tc->want) != 0) {
                    t_failures++;
                    fprintf(stderr, "case %lu /%s/ on \"%s\" reference: want \"%s\" got \"%s\"\n",
                            idx, tc->pattern, tc->text, tc->want, got.s);
                }
                hbuf_free(&got);
            }
            sv_parsed_free(&p);
        }
    }
    hbuf_free(&want0);
    sieve_cache_free(c);
    sieve_free(re);
}

void test_cases(void) {
    unsigned long i;
    for (i = 0; i < sv_ncases; i++)
        run_case(&sv_cases[i], i);
    printf("  %lu table cases; runs per engine:", sv_ncases);
    for (i = 0; i < SV_ENGINE_COUNT; i++)
        printf(" %s=%lu", h_engine_name((int)i), ran[i]);
    printf(" reference=%lu\n", ran[SV_ENGINE_COUNT]);
}
