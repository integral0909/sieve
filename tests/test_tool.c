/* Unit tests for the sv tool's glob matcher and ignore rules. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../tool/glob.h"
#include "../tool/ignore.h"

static int checks, failures;

static void g(const char *pat, const char *s, int want, int line) {
    int got = glob_match(pat, strlen(pat), s, strlen(s));
    checks++;
    if (got != want) {
        failures++;
        fprintf(stderr, "line %d: glob '%s' on '%s': want %d got %d\n", line, pat, s, want, got);
    }
}
#define G(p, s, w) g(p, s, w, __LINE__)

static void ig(const char *rules, const char *path, int is_dir, int want, int line) {
    ig_file f;
    int got;
    memset(&f, 0, sizeof f);
    ig_parse(&f, "", rules, strlen(rules));
    got = ig_match(&f, path, is_dir);
    checks++;
    if (got != want) {
        failures++;
        fprintf(stderr, "line %d: rules '%s' on '%s': want %d got %d\n", line, rules, path, want,
                got);
    }
    {
        size_t i;
        for (i = 0; i < f.n; i++)
            free(f.rules[i].pat);
        free(f.rules);
        free(f.base);
    }
}
#define IG(r, p, d, w) ig(r, p, d, w, __LINE__)

int main(void) {
    G("*.c", "main.c", 1);
    G("*.c", "main.h", 0);
    G("*.c", "dir/main.c", 0);
    G("*", "", 1);
    G("a?c", "abc", 1);
    G("a?c", "a/c", 0);
    G("[ab]x", "bx", 1);
    G("[!ab]x", "bx", 0);
    G("[^ab]x", "cx", 1);
    G("[a-c]*", "box", 1);
    G("[a-c]*", "dog", 0);
    G("\\*", "*", 1);
    G("\\*", "a", 0);
    G("**/foo", "foo", 1);
    G("**/foo", "a/b/foo", 1);
    G("**/foo", "a/b/foox", 0);
    G("foo/**", "foo/a/b", 1);
    G("a/**/b", "a/b", 1);
    G("a/**/b", "a/x/y/b", 1);
    G("a/**/b", "a/x/y/c", 0);
    G("**", "any/thing", 1);
    G("a**b", "axxb", 1);
    G("a**b", "ax/xb", 0);
    G("*.min.js", "app.min.js", 1);
    G("[", "[", 1);
    G("src/*.rs", "src/main.rs", 1);
    G("src/*.rs", "src/a/main.rs", 0);

    IG("*.log", "a.log", 0, 1);
    IG("*.log", "dir/a.log", 0, 1);
    IG("*.log\n!keep.log", "keep.log", 0, -1);
    IG("build/", "build", 1, 1);
    IG("build/", "build", 0, 0);
    IG("/root.txt", "root.txt", 0, 1);
    IG("/root.txt", "sub/root.txt", 0, 0);
    IG("doc/*.md", "doc/a.md", 0, 1);
    IG("doc/*.md", "x/doc/a.md", 0, 0);
    IG("**/tmp", "a/b/tmp", 1, 1);
    IG("# comment\n\n  \n", "x", 0, 0);
    IG("\\#hash", "#hash", 0, 1);
    IG("trail   ", "trail", 0, 1);
    IG("a\r\nb\r\n", "b", 0, 1);
    {
        ig_file f;
        memset(&f, 0, sizeof f);
        ig_parse(&f, "sub/", "*.o\n", 4);
        checks += 2;
        if (ig_match(&f, "sub/x.o", 0) != 1 || ig_match(&f, "other/x.o", 0) != 0)
            failures++;
        free(f.rules[0].pat);
        free(f.rules);
        free(f.base);
    }
    printf("tool unit tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
