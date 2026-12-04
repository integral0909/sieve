/* Seeded random differential tester.
 *
 * Generates random patterns and inputs, runs every engine on them and
 * checks that all of them agree with the Pike VM. For patterns where the
 * semantics of the naive reference matcher coincide with the engines, the
 * reference must agree too. Also checks a DFA with a tiny cache (so that
 * the cache is cleared during the search).
 *
 * Usage: sieve_fuzz [iterations] [seed] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"
#include "ref.h"

static unsigned long long rng_state;

static unsigned rnd(unsigned n) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (unsigned)((rng_state >> 11) % n);
}

typedef struct {
    char buf[512];
    size_t len;
    int groups;
} gen;

static void put(gen *g, const char *s) {
    size_t n = strlen(s);
    if (g->len + n < sizeof g->buf - 1) {
        memcpy(g->buf + g->len, s, n);
        g->len += n;
        g->buf[g->len] = '\0';
    }
}

static void gen_alt(gen *g, int depth);

static void gen_atom(gen *g, int depth) {
    static const char *lits[] = {"a", "b", "c", "é", "☃", "A", "\\n", " ", "1", "_"};
    static const char *classes[] = {"[ab]",
                                    "[^a]",
                                    "[a-c]",
                                    "\\w",
                                    "\\d",
                                    "\\s",
                                    "\\W",
                                    ".",
                                    "[é☃]",
                                    "[^\\n]",
                                    "\\pL",
                                    "[[:alpha:]]",
                                    "(?s:.)",
                                    "[^é]",
                                    "(?i)a",
                                    "(?i:é)",
                                    "[\\x{80}-\\x{10FFFF}]"};
    static const char *looks[] = {"^",      "$",   "\\b", "\\B",       "(?m:^)",
                                  "(?m:$)", "\\A", "\\z", "(?-u:\\b)", "(?-u:\\B)"};
    unsigned k = rnd(20);
    if (k < 8) {
        put(g, lits[rnd(sizeof lits / sizeof lits[0])]);
    } else if (k < 13) {
        put(g, classes[rnd(sizeof classes / sizeof classes[0])]);
    } else if (k < 15) {
        put(g, looks[rnd(sizeof looks / sizeof looks[0])]);
    } else if (depth > 0) {
        unsigned t = rnd(3);
        if (t == 0) {
            put(g, "(");
            g->groups++;
        } else if (t == 1) {
            put(g, "(?:");
        } else {
            static const char *fl[] = {"(?i:", "(?s:", "(?U:", "(?m:", "(?-u:", "(?P<n"};
            unsigned f = rnd(6);
            if (f == 5) {
                char nm[32];
                snprintf(nm, sizeof nm, "(?P<n%d>", g->groups);
                put(g, nm);
                g->groups++;
            } else {
                put(g, fl[f]);
            }
        }
        gen_alt(g, depth - 1);
        put(g, ")");
    } else {
        put(g, "a");
    }
}

static void gen_piece(gen *g, int depth) {
    static const char *quants[] = {"*",   "+",     "?",     "*?",   "+?",     "??",
                                   "{2}", "{0,2}", "{1,3}", "{2,}", "{0,1}?", "{1,}?"};
    gen_atom(g, depth);
    if (rnd(3) == 0)
        put(g, quants[rnd(sizeof quants / sizeof quants[0])]);
}

static void gen_concat(gen *g, int depth) {
    unsigned n = 1 + rnd(4), i;
    for (i = 0; i < n; i++)
        gen_piece(g, depth);
}

static void gen_alt(gen *g, int depth) {
    gen_concat(g, depth);
    while (rnd(4) == 0) {
        put(g, "|");
        if (rnd(6) != 0)
            gen_concat(g, depth);
    }
}

static size_t gen_text(char *out, size_t cap, size_t maxlen) {
    static const char *parts[] = {"a", "b", "c",  "A",  " ",    "\n", "é", "☃",
                                  "_", "1", "aa", "ab", "\xff", "É",  "x"};
    size_t len = 0, n = rnd((unsigned)maxlen + 1), i;
    for (i = 0; i < n; i++) {
        const char *p = parts[rnd(sizeof parts / sizeof parts[0])];
        size_t l = strlen(p);
        if (len + l >= cap)
            break;
        memcpy(out + len, p, l);
        len += l;
    }
    out[len] = '\0';
    return len;
}

static long failures;

static void report(const char *what, const char *pat, const char *text, const char *a,
                   const char *b) {
    failures++;
    if (failures <= 20) {
        fprintf(stderr, "MISMATCH (%s)\n  pattern: %s\n  text:    \"", what, pat);
        for (; *text; text++) {
            unsigned char ch = (unsigned char)*text;
            if (ch == '\n')
                fputs("\\n", stderr);
            else if (ch < 0x20 || ch == 0xff)
                fprintf(stderr, "\\x%02x", ch);
            else
                fputc(ch, stderr);
        }
        fprintf(stderr, "\"\n  expected: %s\n  got:      %s\n", a, b);
    }
}

static long ref_runs, dfa_runs, onepass_runs, small_cache_runs, small_cache_clears;

static void check_small_dfa(const sieve_regex *re, sieve_cache *c, const char *pat,
                            const char *text, size_t len) {
    sv_dfa *d = sv_dfa_new(re->prog, SV_DFA_LEFTMOST_FIRST, 600);
    size_t at;
    if (!d)
        return;
    for (at = 0; at <= len; at++) {
        sv_search s;
        size_t end = 0, k;
        int r, rp;
        s.text = (const uint8_t *)text;
        s.len = len;
        s.start = at;
        s.end = len;
        s.anchored = 0;
        s.earliest = 0;
        if (re->prog->anchored_start) {
            if (at > 0)
                break;
            s.anchored = 1;
        }
        r = sv_dfa_find_fwd(d, &s, NULL, &end);
        if (r == SV_GAVE_UP)
            continue;
        for (k = 0; k < c->nslots; k++)
            c->slots[k] = SIEVE_NOPOS;
        rp = sv_pike_search(&c->pike, &s, NULL, c->slots, 2);
        small_cache_runs++;
        if (r != rp || (r == 1 && end != c->slots[1])) {
            char a[64], b[64];
            snprintf(a, sizeof a, "r=%d end=%zu", rp, rp == 1 ? c->slots[1] : (size_t)0);
            snprintf(b, sizeof b, "r=%d end=%zu (start %zu)", r, r == 1 ? end : (size_t)0, at);
            report("small-cache dfa", pat, text, a, b);
            break;
        }
    }
    small_cache_clears += (long)sv_dfa_clears(d);
    sv_dfa_free(d);
}

int main(int argc, char **argv) {
    long iters = argc > 1 ? atol(argv[1]) : 20000;
    unsigned long long seed = argc > 2 ? strtoull(argv[2], NULL, 10) : 12345;
    long i, compiled = 0;
    rng_state = seed * 2654435761ull + 1;
    for (i = 0; i < iters; i++) {
        gen g;
        sieve_error err;
        sieve_regex *re;
        sieve_cache *c;
        sv_parsed parsed;
        int comparable = 0, t;
        memset(&g, 0, sizeof g);
        gen_alt(&g, 2);
        re = sieve_compile(g.buf, g.len, rnd(8) == 0 ? SIEVE_CASELESS : 0, &err);
        if (!re)
            continue;
        compiled++;
        c = sieve_cache_new(re);
        if (sv_parse(g.buf, g.len, re->flags, &parsed, &err) == 0) {
            comparable = ref_comparable(parsed.root) && g.len < 40;
        } else {
            parsed.root = NULL;
        }
        for (t = 0; t < 4; t++) {
            char text[256];
            size_t len = gen_text(text, sizeof text, t == 3 ? 40 : 8);
            hbuf base = {0}, base0 = {0};
            int e;
            h_iterate(re, c, SV_ENGINE_PIKE, text, len, 0, SV_INPUT_NO_PREFILTER, &base);
            h_group0(base.s, &base0);
            for (e = 0; e < SV_ENGINE_COUNT; e++) {
                int pass;
                for (pass = 0; pass < 2; pass++) {
                    hbuf got = {0};
                    int g0 = e == SV_ENGINE_DFA;
                    int r =
                        h_iterate(re, c, e, text, len, g0, pass ? SV_INPUT_NO_PREFILTER : 0, &got);
                    if (r == SV_NOT_APPLICABLE || (e == SV_ENGINE_AUTO && pass)) {
                        hbuf_free(&got);
                        continue;
                    }
                    if (e == SV_ENGINE_DFA && !pass)
                        dfa_runs++;
                    if (e == SV_ENGINE_ONEPASS && !pass)
                        onepass_runs++;
                    if (r != 0 || strcmp(got.s, g0 ? base0.s : base.s) != 0)
                        report(h_engine_name(e), g.buf, text, g0 ? base0.s : base.s, got.s);
                    hbuf_free(&got);
                }
            }
            /* Yes/no answers must agree with the full search. */
            {
                sieve_input in;
                int r;
                in.text = text;
                in.len = len;
                in.start = 0;
                in.end = len;
                in.flags = SIEVE_EARLIEST;
                r = sieve_search(re, c, &in, NULL, 0);
                if (r != (base.s[0] != '\0'))
                    report("earliest", g.buf, text, base.s[0] ? "match" : "none",
                           r == 1 ? "match" : "none");
            }
            if (comparable && parsed.root && t < 3) {
                hbuf ref = {0};
                int r = h_iterate_ref(parsed.root, parsed.ngroups, text, len, &ref);
                if (r == 0) {
                    ref_runs++;
                    if (strcmp(ref.s, base.s) != 0)
                        report("reference", g.buf, text, ref.s, base.s);
                }
                hbuf_free(&ref);
            }
            if (t == 3)
                check_small_dfa(re, c, g.buf, text, len);
            hbuf_free(&base);
            hbuf_free(&base0);
        }
        if (parsed.root)
            sv_parsed_free(&parsed);
        sieve_cache_free(c);
        sieve_free(re);
    }
    printf("fuzz: seed %llu, %ld patterns (%ld compiled), dfa runs %ld, onepass runs %ld, "
           "reference runs %ld, small-cache dfa runs %ld (%ld cache clears), %ld mismatches\n",
           seed, iters, compiled, dfa_runs, onepass_runs, ref_runs, small_cache_runs,
           small_cache_clears, failures);
    return failures ? 1 : 0;
}
