/* Tests of the public API: errors, groups, iteration, replacement, sets,
 * explicit caches, and large inputs checked against the Pike VM. */
#include <stdlib.h>

#include "harness.h"
#include "testutil.h"

static sieve_regex *re_new(const char *p) {
    sieve_error err;
    sieve_regex *re = sieve_compile(p, strlen(p), 0, &err);
    if (!re)
        fprintf(stderr, "compile /%s/ failed: %s\n", p, err.message);
    return re;
}

static void errors(void) {
    sieve_error err;
    CHECK(sieve_compile("a(b", 3, 0, &err) == NULL);
    CHECK(err.code == SIEVE_ERR_SYNTAX && err.offset == 1);
    CHECK(strstr(err.message, "unclosed group") != NULL);
    CHECK(sieve_compile("(?=x)", 5, 0, &err) == NULL);
    CHECK(err.code == SIEVE_ERR_UNSUPPORTED);
    CHECK(sieve_compile("x{2000}", 7, 0, &err) == NULL);
    CHECK(err.code == SIEVE_ERR_TOO_BIG);
    CHECK(sieve_compile("(?:\\pL{100}){100}", 17, 0, &err) == NULL);
    CHECK(err.code == SIEVE_ERR_TOO_BIG);
    sieve_free(sieve_compile("a", 1, 0, NULL));
    {
        sieve_regex *re = sieve_compile(NULL, 0, 0, &err);
        CHECK(re != NULL);
        sieve_free(re);
    }
    sieve_free(NULL);
    CHECK_STR(sieve_version(), "0.1.0");
}

static void groups(void) {
    sieve_regex *re = re_new("(?P<year>\\d{4})-(\\d{2})(?:-(?<day>\\d{2}))?");
    sieve_span caps[4];
    const char *t = "on 2026-12-04.";
    CHECK(sieve_capture_count(re) == 4);
    CHECK(sieve_capture_index(re, "year") == 1);
    CHECK(sieve_capture_index(re, "day") == 3);
    CHECK(sieve_capture_index(re, "nope") == -1);
    CHECK(sieve_capture_index(re, NULL) == -1);
    CHECK_STR(sieve_capture_name(re, 1), "year");
    CHECK(sieve_capture_name(re, 2) == NULL);
    CHECK(sieve_capture_name(re, 9) == NULL);
    CHECK(sieve_captures(re, t, strlen(t), 0, caps, 4) == 1);
    CHECK(caps[0].start == 3 && caps[0].end == 13);
    CHECK(caps[1].start == 3 && caps[1].end == 7);
    CHECK(caps[3].start == 11 && caps[3].end == 13);
    /* Fewer spans than groups is fine. */
    CHECK(sieve_captures(re, t, strlen(t), 0, caps, 2) == 1 && caps[1].end == 7);
    /* More spans than groups: the extra ones are unset. */
    {
        sieve_span many[6];
        CHECK(sieve_captures(re, "2026-12", 7, 0, many, 6) == 1);
        CHECK(many[3].start == SIEVE_NOPOS && many[5].start == SIEVE_NOPOS);
    }
    sieve_free(re);
}

static void find_basic(void) {
    sieve_regex *re = re_new("b+");
    sieve_span m;
    CHECK(sieve_match(re, "abbc", 4) == 1);
    CHECK(sieve_match(re, "ac", 2) == 0);
    CHECK(sieve_find(re, "abbc", 4, &m) == 1 && m.start == 1 && m.end == 3);
    CHECK(sieve_find_at(re, "abbcb", 5, 2, &m) == 1 && m.start == 2 && m.end == 3);
    CHECK(sieve_find_at(re, "abbcb", 5, 4, &m) == 1 && m.start == 4);
    CHECK(sieve_find_at(re, "abbcb", 5, 6, &m) == 0);
    sieve_free(re);
    /* Look-behind context is kept by find_at. */
    re = re_new("\\bx");
    CHECK(sieve_find_at(re, "ax x", 4, 1, &m) == 1 && m.start == 3);
    sieve_free(re);
    re = re_new("^x");
    CHECK(sieve_find_at(re, "xx", 2, 1, &m) == 0);
    sieve_free(re);
    /* Embedded NUL bytes in pattern and text. */
    {
        sieve_error err;
        sieve_regex *r2 = sieve_compile("a\0b", 3, 0, &err);
        CHECK(r2 != NULL);
        CHECK(sieve_find(r2, "xa\0b", 4, &m) == 1 && m.start == 1 && m.end == 4);
        sieve_free(r2);
    }
}

static void iteration(void) {
    sieve_regex *re = re_new("a*");
    sieve_iter it;
    sieve_span m;
    char got[128] = "";
    sieve_iter_init(&it, re, "baaab", 5);
    while (sieve_iter_next(&it, &m, 1) == 1) {
        char tmp[32];
        snprintf(tmp, sizeof tmp, "%zu-%zu ", m.start, m.end);
        strcat(got, tmp);
    }
    CHECK_STR(got, "0-0 1-4 5-5 ");
    CHECK(sieve_iter_next(&it, &m, 1) == 0);
    sieve_free(re);
    re = re_new("(\\w)(\\d)?");
    {
        sieve_span caps[3];
        int n = 0;
        sieve_iter_init(&it, re, "a1 b", 4);
        while (sieve_iter_next(&it, caps, 3) == 1) {
            if (n == 0)
                CHECK(caps[2].start == 1);
            if (n == 1)
                CHECK(caps[1].start == 3 && caps[2].start == SIEVE_NOPOS);
            n++;
        }
        CHECK(n == 2);
    }
    /* ncaps 0 is allowed. */
    sieve_iter_init(&it, re, "ab", 2);
    CHECK(sieve_iter_next(&it, NULL, 0) == 1);
    sieve_free(re);
}

static void replace_check(const char *pat, const char *text, const char *repl, size_t limit,
                          const char *want, int line) {
    sieve_regex *re = re_new(pat);
    size_t n = 0;
    char *out;
    t_checks++;
    if (!re) {
        t_failures++;
        return;
    }
    out = sieve_replace(re, text, strlen(text), repl, strlen(repl), limit, &n);
    if (!out || strcmp(out, want) != 0 || n != strlen(want)) {
        t_failures++;
        fprintf(stderr, "line %d: replace /%s/ in \"%s\" with \"%s\": want \"%s\" got \"%s\"\n",
                line, pat, text, repl, want, out ? out : "(null)");
    }
    sieve_string_free(out);
    sieve_free(re);
}

#define REPL(p, t, r, l, w) replace_check(p, t, r, l, w, __LINE__)

static void replace(void) {
    REPL("a", "banana", "o", 0, "bonono");
    REPL("a", "banana", "o", 2, "bonona");
    REPL("(\\w+)@(\\w+)", "x joe@site y", "$2 at $1", 0, "x site at joe y");
    REPL("(?P<k>\\w+)=(?P<v>\\w+)", "a=1, b=2", "${v}=${k}", 0, "1=a, 2=b");
    REPL("(?P<k>\\w+)=(?P<v>\\w+)", "a=1", "$v:$k", 0, "1:a");
    REPL("(\\d)", "a1b2", "<$1$1>", 0, "a<11>b<22>");
    REPL("(\\d)", "a1", "${1}0", 0, "a10");
    REPL("(\\d)", "a1", "$10", 0, "a");
    REPL("x", "axb", "$$", 0, "a$b");
    REPL("x", "axb", "$", 0, "a$b");
    REPL("x", "axb", "${", 0, "a${b");
    REPL("x", "axb", "$!", 0, "a$!b");
    REPL("x", "axb", "${nope}", 0, "ab");
    REPL("(a)|(b)", "ab", "[$1|$2]", 0, "[a|][|b]");
    REPL("", "abc", "-", 0, "-a-b-c-");
    REPL("a*", "baaac", "-", 0, "-b-c-");
    REPL("é", "café é", "e", 0, "cafe e");
    REPL("zzz", "abc", "-", 0, "abc");
    REPL("^", "abc", ">", 0, ">abc");
    REPL("(?m)^", "a\nb", "> ", 0, "> a\n> b");
}

static void sets(void) {
    const char *pats[] = {"foo", "bar", "\\d+", "^x", "é", "(?i)HELLO"};
    sieve_error err;
    sieve_set *set = sieve_set_compile(pats, NULL, 6, 0, &err);
    unsigned char m[6];
    CHECK(set != NULL);
    if (!set)
        return;
    CHECK(sieve_set_len(set) == 6);
    CHECK(sieve_set_matches(set, "xx bar 42", 9, m) == 3);
    CHECK(!m[0] && m[1] && m[2] && m[3] && !m[4] && !m[5]);
    CHECK(sieve_set_matches(set, "café hello foo", 15, m) == 3);
    CHECK(m[0] && !m[1] && !m[2] && !m[3] && m[4] && m[5]);
    CHECK(sieve_set_matches(set, "", 0, m) == 0);
    sieve_set_free(set);
    {
        const char *bad[] = {"ok", "(", "x"};
        CHECK(sieve_set_compile(bad, NULL, 3, 0, &err) == NULL);
        CHECK(err.pattern == 1 && err.code == SIEVE_ERR_SYNTAX);
        CHECK(sieve_set_compile(bad, NULL, 0, 0, &err) == NULL);
    }
    {
        const char *one[] = {"(?m)^b$"};
        size_t lens[] = {7};
        set = sieve_set_compile(one, lens, 1, 0, &err);
        CHECK(set && sieve_set_matches(set, "a\nb\nc", 5, m) == 1 && m[0]);
        sieve_set_free(set);
    }
}

static void caches(void) {
    sieve_regex *re = re_new("(\\w+)@(\\w+)");
    sieve_cache *c1 = sieve_cache_new(re), *c2 = sieve_cache_new(re);
    sieve_input in;
    sieve_span caps[3];
    const char *t = "mail a@b now";
    in.text = t;
    in.len = strlen(t);
    in.start = 0;
    in.end = in.len;
    in.flags = 0;
    CHECK(sieve_search(re, c1, &in, caps, 3) == 1 && caps[2].start == 7);
    CHECK(sieve_search(re, c2, &in, caps, 3) == 1 && caps[1].start == 5);
    in.flags = SIEVE_ANCHORED;
    CHECK(sieve_search(re, c1, &in, caps, 3) == 0);
    in.start = 5;
    CHECK(sieve_search(re, c1, &in, caps, 3) == 1 && caps[0].end == 8);
    in.flags = SIEVE_EARLIEST;
    in.start = 0;
    CHECK(sieve_search(re, c1, &in, NULL, 0) == 1);
    in.end = 6; /* the match must end before byte 6 */
    CHECK(sieve_search(re, c1, &in, NULL, 0) == 0);
    in.start = 9;
    in.end = 3;
    CHECK(sieve_search(re, c1, &in, NULL, 0) == 0);
    sieve_cache_free(c1);
    sieve_cache_free(c2);
    sieve_cache_free(NULL);
    sieve_free(re);
}

/* Large generated inputs: the meta engine (with prefilters and the DFA)
 * must agree with the Pike VM without prefilters. */
static void big_inputs(void) {
    static const char *words[] = {"the",      "quick",  "brown",  "fox",   "jumps",  "over", "lazy",
                                  "dog",      "foo123", "barbaz", "hello", "HELLO",  "café", "αβγ",
                                  "555-1234", "#tag",   "x_y",    "naïve", "testing"};
    static const char *pats[] = {"foo\\w+",
                                 "\\bthe\\b",
                                 "[0-9]{3}-[0-9]{4}",
                                 "(?i)hello",
                                 "\\w+ing",
                                 "x[a-z]*y|abc",
                                 "(?m)^#.*$",
                                 "é+",
                                 "\\p{Greek}+",
                                 "z.*z",
                                 "\\bcaf\\w\\b",
                                 "(fox|dog) (\\w+)",
                                 "(?-u:\\b)\\w+",
                                 "[^a-z ]+",
                                 "lazy dog\\nthe",
                                 "q[^u]",
                                 "(?s)over.{0,40}fox",
                                 "\\d+",
                                 "brown|barbaz|testing|naïve",
                                 "(?i)ΑΒΓ"};
    size_t cap = 300000, len = 0, i;
    unsigned long long s = 99;
    char *text = (char *)malloc(cap + 32);
    while (len < cap) {
        const char *w;
        size_t wl;
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        w = words[s % (sizeof words / sizeof words[0])];
        wl = strlen(w);
        memcpy(text + len, w, wl);
        len += wl;
        text[len++] = (s >> 20) % 9 == 0 ? '\n' : ' ';
    }
    text[len] = '\0';
    for (i = 0; i < sizeof pats / sizeof pats[0]; i++) {
        sieve_regex *re = re_new(pats[i]);
        sieve_cache *c;
        hbuf a = {0}, b = {0};
        if (!re) {
            t_failures++;
            continue;
        }
        c = sieve_cache_new(re);
        h_iterate(re, c, SV_ENGINE_AUTO, text, len, 0, 0, &a);
        h_iterate(re, c, SV_ENGINE_PIKE, text, len, 0, SV_INPUT_NO_PREFILTER, &b);
        t_checks++;
        if (strcmp(a.s, b.s) != 0) {
            t_failures++;
            fprintf(stderr, "big input /%s/: meta and pikevm differ (%zu vs %zu bytes)\n", pats[i],
                    a.len, b.len);
        }
        hbuf_free(&a);
        hbuf_free(&b);
        sieve_cache_free(c);
        sieve_free(re);
    }
    free(text);
}

void test_api(void) {
    errors();
    groups();
    find_basic();
    iteration();
    replace();
    sets();
    caches();
    big_inputs();
}
