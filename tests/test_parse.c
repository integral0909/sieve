/* Parser tests: AST shape after simplification, and error reporting. */
#include "../src/internal.h"
#include "testutil.h"

static void check_ast(const char *pat, unsigned flags, const char *want, int line) {
    sv_parsed p;
    sieve_error err;
    char buf[512];
    memset(&err, 0, sizeof err);
    t_checks++;
    if (sv_parse(pat, strlen(pat), flags, &p, &err)) {
        t_failures++;
        fprintf(stderr, "line %d: /%s/ failed to parse: %s\n", line, pat, err.message);
        return;
    }
    p.root = sv_ast_simplify(p.root);
    sv_ast_dump(p.root, buf, sizeof buf);
    if (strcmp(buf, want) != 0) {
        t_failures++;
        fprintf(stderr, "line %d: /%s/\n  want %s\n  got  %s\n", line, pat, want, buf);
    }
    sv_parsed_free(&p);
}

static void check_err(const char *pat, size_t len, int code, size_t off, const char *sub,
                      int line) {
    sv_parsed p;
    sieve_error err;
    memset(&err, 0, sizeof err);
    t_checks++;
    if (sv_parse(pat, len, 0, &p, &err) == 0) {
        t_failures++;
        fprintf(stderr, "line %d: /%s/ parsed but should fail\n", line, pat);
        sv_parsed_free(&p);
        return;
    }
    if (err.code != code || err.offset != off || !strstr(err.message, sub)) {
        t_failures++;
        fprintf(stderr, "line %d: /%s/ want code %d off %zu '%s', got code %d off %zu '%s'\n", line,
                pat, code, off, sub, err.code, err.offset, err.message);
    }
}

#define AST(p, w) check_ast(p, 0, w, __LINE__)
#define ASTF(p, f, w) check_ast(p, f, w, __LINE__)
#define ERR(p, c, o, s) check_err(p, strlen(p), c, o, s, __LINE__)

static void names(void) {
    sv_parsed p;
    sieve_error err;
    const char *pat = "(a)(?P<year>\\d+)(?<m>x)(?:y)";
    CHECK(sv_parse(pat, strlen(pat), 0, &p, &err) == 0);
    CHECK(p.ngroups == 3);
    CHECK(p.names[1] == NULL);
    CHECK_STR(p.names[2], "year");
    CHECK_STR(p.names[3], "m");
    sv_parsed_free(&p);
}

static void unicode_lookup(void) {
    int is_script;
    const sv_uprop *u = sv_unicode_lookup("greek", 5, &is_script);
    CHECK(u && is_script);
    u = sv_unicode_lookup("Uppercase Letter", 16, &is_script);
    CHECK(u && !is_script);
    u = sv_unicode_lookup("lu", 2, &is_script);
    CHECK(u && !is_script);
    CHECK(sv_unicode_lookup("nope", 4, &is_script) == NULL);
    CHECK(sv_unicode_is_word('a'));
    CHECK(sv_unicode_is_word(0xE9));   /* é */
    CHECK(sv_unicode_is_word(0x4E2D)); /* 中 */
    CHECK(!sv_unicode_is_word(' '));
    CHECK(!sv_unicode_is_word(0x2014)); /* em dash */
    CHECK(sv_unicode_fold_next('A') == 'a');
    CHECK(sv_unicode_fold_next('a') != 'a');
    CHECK(sv_unicode_fold_next('1') == '1');
}

static void utf8(void) {
    uint8_t b[4];
    uint32_t cp;
    const uint8_t s[] = {'a', 0xC3, 0xA9, 0xE2, 0x98, 0x83, 0xF0, 0x9F, 0x98, 0x80, 0xFF, 0xC3};
    CHECK(sv_utf8_encode(0x2603, b) == 3 && b[0] == 0xE2);
    CHECK(sv_utf8_decode(s + 1, 2, &cp) == 2 && cp == 0xE9);
    CHECK(sv_utf8_decode(s + 3, 3, &cp) == 3 && cp == 0x2603);
    CHECK(sv_utf8_decode(s + 6, 4, &cp) == 4 && cp == 0x1F600);
    CHECK(sv_utf8_decode(s + 10, 2, &cp) == 1 && cp == SV_INVALID_CP);
    CHECK(sv_utf8_decode(s + 11, 1, &cp) == 1 && cp == SV_INVALID_CP);
    CHECK(sv_utf8_decode_last(s, 3, &cp) == 2 && cp == 0xE9);
    CHECK(sv_utf8_decode_last(s, 10, &cp) == 4 && cp == 0x1F600);
    CHECK(sv_utf8_decode_last(s, 11, &cp) == 1 && cp == SV_INVALID_CP);
    CHECK(sv_is_char_boundary(s, sizeof s, 1));
    CHECK(!sv_is_char_boundary(s, sizeof s, 2));
    CHECK(!sv_is_char_boundary(s, sizeof s, 5));
    CHECK(sv_is_char_boundary(s, sizeof s, 6));
    CHECK(sv_is_char_boundary(s, sizeof s, 11));
    {
        /* Overlong and surrogate encodings are invalid. */
        const uint8_t over[] = {0xC0, 0x80, 0xE0, 0x80, 0x80, 0xED, 0xA0, 0x80};
        CHECK(sv_utf8_decode(over, 2, &cp) == 1 && cp == SV_INVALID_CP);
        CHECK(sv_utf8_decode(over + 2, 3, &cp) == 1 && cp == SV_INVALID_CP);
        CHECK(sv_utf8_decode(over + 5, 3, &cp) == 1 && cp == SV_INVALID_CP);
    }
}

void test_parse(void) {
    AST("abc", "cat(lit(a) lit(b) lit(c))");
    AST("a|b", "cls[a-b]");
    AST("a|bc", "alt(lit(a)|cat(lit(b) lit(c)))");
    AST("a|b|cd|e", "alt(cls[a-b]|cat(lit(c) lit(d))|lit(e))");
    AST("a*", "rep{0,}(lit(a))");
    AST("a+?", "rep{1,}?(lit(a))");
    AST("a??", "rep{0,1}?(lit(a))");
    AST("a{2,5}", "rep{2,5}(lit(a))");
    AST("a{,3}", "rep{0,3}(lit(a))");
    AST("a{3}", "rep{3,3}(lit(a))");
    AST("a{3,}", "rep{3,}(lit(a))");
    AST("a{1}", "lit(a)");
    AST("a{0}", "empty");
    AST("a{", "cat(lit(a) lit({))");
    AST("x{a}", "cat(lit(x) lit({) lit(a) lit(}))");
    AST("{", "lit({)");
    AST("(a)(?:b)", "cat(group1(lit(a)) lit(b))");
    AST("(?P<n>a)", "group1(lit(a))");
    AST("()", "group1(empty)");
    AST("(|a)", "group1(alt(empty|lit(a)))");
    AST("(a)|(b)", "alt(group1(lit(a))|group2(lit(b)))");
    AST("[a-c]", "cls[a-c]");
    AST("[]a]", "cls[\\x{5D}a]");
    AST("[a-]", "cls[\\x{2D}a]");
    AST("[-a]", "cls[\\x{2D}a]");
    AST("[^\\n]", "cls[\\x{0}-\\x{9}\\x{B}-\\x{10FFFF}]");
    AST(".", "cls[\\x{0}-\\x{9}\\x{B}-\\x{10FFFF}]");
    AST("(?s).", "cls[\\x{0}-\\x{10FFFF}]");
    AST("(?i)k", "cls[Kk\\x{212A}]");
    AST("(?i)[a-b]", "cls[A-Ba-b]");
    AST("(?i)[^a]", "cls[\\x{0}-@B-`b-\\x{10FFFF}]");
    AST("(?i)1", "lit(1)");
    AST("^a$", "cat(look(1) lit(a) look(2))");
    AST("(?m)^a$", "cat(look(4) lit(a) look(8))");
    AST("\\Aa\\z", "cat(look(1) lit(a) look(2))");
    AST("\\bx\\B", "cat(look(64) lit(x) look(128))");
    AST("(?-u:\\b)", "look(16)");
    ASTF("\\b", SIEVE_ASCII, "look(16)");
    ASTF("(?u)\\b", SIEVE_ASCII, "look(64)");
    ASTF("\\d", SIEVE_ASCII, "cls[0-9]");
    ASTF("\\w", SIEVE_ASCII, "cls[0-9A-Z_a-z]");
    ASTF("\\s", SIEVE_ASCII, "cls[\\x{9}-\\x{D}\\x{20}]");
    ASTF("\\S", SIEVE_ASCII, "cls[\\x{0}-\\x{8}\\x{E}-\\x{1F}!-\\x{10FFFF}]");
    AST("[[:alpha:]]", "cls[A-Za-z]");
    AST("[[:digit:][:space:]]", "cls[\\x{9}-\\x{D}\\x{20}0-9]");
    AST("[^[:^digit:]]", "cls[0-9]");
    AST("[a-z&&[^aeiou]]", "cls[b-df-hj-np-tv-z]");
    AST("[a-c[x-z]]", "cls[a-cx-z]");
    AST("[\\d&&[0-3]]", "cls[0-3]");
    AST("\\x41\\x{1F600}", "cat(lit(A) lit(\\x{1F600}))");
    AST("\\t\\n\\.\\*", "cat(lit(\\x{9}) lit(\\x{A}) lit(.) lit(*))");
    AST("a\\Q.*\\E", "cat(lit(a) lit(.) lit(*))");
    AST("\\Qab\\E+", "cat(lit(a) rep{1,}(lit(b)))");
    AST("(?x) a b # c", "cat(lit(a) lit(b))");
    AST("(?x) a \\  b", "cat(lit(a) lit(\\x{20}) lit(b))");
    AST("(?x)a +", "rep{1,}(lit(a))");
    AST("a(?i)b", "cat(lit(a) cls[Bb])");
    AST("(?i:a)b", "cat(cls[Aa] lit(b))");
    AST("((?i)a)b", "cat(group1(cls[Aa]) lit(b))");
    AST("(?i)a(?-i)b", "cat(cls[Aa] lit(b))");
    AST("(?U)a*", "rep{0,}?(lit(a))");
    AST("(?U)a*?", "rep{0,}(lit(a))");
    AST("^*", "empty");
    AST("(?:^)+a", "cat(look(1) lit(a))");
    AST("(?#comment)a", "lit(a)");
    AST("(?:(?:a))", "lit(a)");
    AST("(?:)", "empty");
    AST("a||b", "alt(lit(a)|empty|lit(b))");

    ERR("(", SIEVE_ERR_SYNTAX, 0, "unclosed group");
    ERR("(a|b", SIEVE_ERR_SYNTAX, 0, "unclosed group");
    ERR(")", SIEVE_ERR_SYNTAX, 0, "unmatched ')'");
    ERR("a)", SIEVE_ERR_SYNTAX, 1, "unmatched ')'");
    ERR("[a", SIEVE_ERR_SYNTAX, 0, "unclosed character class");
    ERR("x[]", SIEVE_ERR_SYNTAX, 1, "unclosed character class");
    ERR("*", SIEVE_ERR_SYNTAX, 0, "missing expression");
    ERR("a|*", SIEVE_ERR_SYNTAX, 2, "missing expression");
    ERR("(?i)*", SIEVE_ERR_SYNTAX, 4, "missing expression");
    ERR("{2}", SIEVE_ERR_SYNTAX, 0, "missing expression");
    ERR("a**", SIEVE_ERR_SYNTAX, 2, "nested repetition");
    ERR("a{2}{3}", SIEVE_ERR_SYNTAX, 4, "nested repetition");
    ERR("a{1001}", SIEVE_ERR_TOO_BIG, 1, "too large");
    ERR("a{3,2}", SIEVE_ERR_SYNTAX, 1, "minimum exceeds");
    ERR("[z-a]", SIEVE_ERR_SYNTAX, 1, "class range");
    ERR("\\1", SIEVE_ERR_UNSUPPORTED, 0, "backreferences");
    ERR("(a)\\k<a>", SIEVE_ERR_UNSUPPORTED, 3, "backreferences");
    ERR("(?P=a)", SIEVE_ERR_UNSUPPORTED, 0, "backreferences");
    ERR("(?=a)", SIEVE_ERR_UNSUPPORTED, 0, "look-around");
    ERR("x(?!a)", SIEVE_ERR_UNSUPPORTED, 1, "look-around");
    ERR("(?<=a)", SIEVE_ERR_UNSUPPORTED, 0, "look-around");
    ERR("(?<!a)", SIEVE_ERR_UNSUPPORTED, 0, "look-around");
    ERR("(?>a)", SIEVE_ERR_UNSUPPORTED, 0, "atomic");
    ERR("(?(1)a|b)", SIEVE_ERR_UNSUPPORTED, 0, "conditionals");
    ERR("(?R)", SIEVE_ERR_UNSUPPORTED, 0, "recursion");
    ERR("a*+", SIEVE_ERR_UNSUPPORTED, 1, "possessive");
    ERR("\\p{Foo}", SIEVE_ERR_SYNTAX, 0, "unknown Unicode property");
    ERR("\\p{Greek", SIEVE_ERR_SYNTAX, 0, "unclosed Unicode property");
    ERR("[[:foo:]]", SIEVE_ERR_SYNTAX, 1, "unknown POSIX class");
    ERR("\\q", SIEVE_ERR_SYNTAX, 0, "unrecognized escape");
    ERR("\\Z", SIEVE_ERR_UNSUPPORTED, 0, "not supported");
    ERR("(?P<a>x)(?P<a>y)", SIEVE_ERR_SYNTAX, 12, "duplicate group name");
    ERR("(?P<1a>x)", SIEVE_ERR_SYNTAX, 4, "invalid character in group name");
    ERR("(?P<>x)", SIEVE_ERR_SYNTAX, 4, "empty group name");
    ERR("(?z)", SIEVE_ERR_SYNTAX, 2, "unknown flag");
    ERR("(?i-)", SIEVE_ERR_SYNTAX, 4, "negation without flags");
    ERR("\\x{110000}", SIEVE_ERR_SYNTAX, 0, "out of range");
    ERR("\\x{D800}", SIEVE_ERR_SYNTAX, 0, "surrogate");
    ERR("\\xZ1", SIEVE_ERR_SYNTAX, 0, "hexadecimal");
    ERR("ab\\", SIEVE_ERR_SYNTAX, 2, "lone backslash");
    ERR("[\\b]", SIEVE_ERR_SYNTAX, 1, "not allowed in a class");
    check_err("a\xff", 2, SIEVE_ERR_SYNTAX, 1, "invalid UTF-8", __LINE__);
    {
        char deep[1000];
        size_t i;
        for (i = 0; i < 300; i++) {
            deep[i] = '(';
            deep[600 - 1 - i] = ')';
        }
        check_err(deep, 600, SIEVE_ERR_SYNTAX, 200, "nests too deeply", __LINE__);
    }
    names();
    unicode_lookup();
    utf8();
}
