# sieve

sieve is a regular expression engine written in C11, and `sv` is a grep-like
search tool built on it. The library needs only the C standard library. The
tool also uses threads (pthreads, or the Win32 API on Windows).

A search takes time linear in the length of the input. The engine never
backtracks without bounds, so patterns such as `(a*)*b` or `(x+x+)+y` cannot
make it slow. (As with RE2 and Rust's regex crate, iterating over all matches
can still cost more than one pass in rare cases, because each search may read
past the end of the match it returns.) The price is that a few Perl features are not
available: backreferences and look-around are rejected with an error that
says why.

## Quick start

Build with CMake (3.16 or newer):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build        # run the tests
```

Search with the tool:

```sh
./build/sv -n 'sv_dfa_find_(fwd|rev)\(' src
```

```
src/dfa.c:422:int sv_dfa_find_fwd(sv_dfa *d, const sv_search *s, const sv_prefilter *pre, size_t *end) {
src/dfa.c:486:int sv_dfa_find_rev(sv_dfa *d, const sv_search *s, size_t *start) {
src/internal.h:325:int sv_dfa_find_fwd(sv_dfa *d, const sv_search *s, const struct sv_prefilter *pre, size_t *end);
src/internal.h:328:int sv_dfa_find_rev(sv_dfa *d, const sv_search *s, size_t *start);
src/regex.c:256:    r = sv_dfa_find_fwd(c->fwd, s, pre, &end);
src/regex.c:271:    r = sv_dfa_find_rev(c->rev, &rs, &start);
```

Context lines and errors:

```
$ sv -n -C1 possessive src/parse.c
997-            sv_ast_free(r);
998:            perr(P, SIEVE_ERR_UNSUPPORTED, qstart, "possessive quantifiers are not supported");
999-            return NULL;

$ sv '(?<=x)' src
sv: regex error: look-around is not supported: it cannot be combined with linear-time matching in this engine
    (?<=x)
    ^
```

Use the library:

```c
#include <stdio.h>
#include <string.h>
#include "sieve.h"

int main(void) {
    sieve_error err;
    const char *pat = "(?P<key>\\w+)=(?P<value>[\\w.]+)";
    sieve_regex *re = sieve_compile(pat, strlen(pat), 0, &err);
    if (!re) {
        fprintf(stderr, "error at %zu: %s\n", err.offset, err.message);
        return 1;
    }
    const char *text = "name=ana host=example.org port=8080";
    sieve_iter it;
    sieve_span caps[3];
    sieve_iter_init(&it, re, text, strlen(text));
    while (sieve_iter_next(&it, caps, 3) == 1)
        printf("%.*s -> %.*s\n",
               (int)(caps[1].end - caps[1].start), text + caps[1].start,
               (int)(caps[2].end - caps[2].start), text + caps[2].start);
    size_t n;
    char *out = sieve_replace(re, text, strlen(text), "${value}:$1", 11, 0, &n);
    printf("%s\n", out);
    sieve_string_free(out);
    sieve_free(re);
    return 0;
}
```

Output:

```
name -> ana
host -> example.org
port -> 8080
ana:name example.org:host 8080:port
```

The public header is [include/sieve.h](include/sieve.h). It states the
ownership rules: everything returned by `*_compile` or `*_new` is freed with
the matching `*_free`, and strings from `sieve_replace` with
`sieve_string_free`. A compiled regex may be shared between threads if each
thread searches with its own `sieve_cache` and `sieve_search`; the simple
functions (`sieve_find` and friends) use a cache inside the regex and are
not safe to call on the same regex from two threads at once.

## The sv tool

```
sv [options] PATTERN [PATH...]
```

Directories are searched recursively in sorted order. `.gitignore` and
`.ignore` files are honoured (negation, directory-only rules, anchored rules
and `**`), hidden files and directories are skipped, and files that contain
a NUL byte are treated as binary: sv reports `Binary file X matches` instead
of printing lines. Several files are searched at once on a thread pool, and
the output still comes out in the same order as with one thread.

| option | meaning |
|---|---|
| `-e PAT` | add a pattern (may be repeated) |
| `-i`, `-w`, `-F` | ignore case; whole words (wraps the pattern in `\b`); literal string |
| `-v` | select non-matching lines |
| `-n`, `-H`, `-h` | line numbers; always / never show file names |
| `-o`, `-c`, `-l`, `-q` | only the matched parts; counts; file names; exit status only |
| `-m NUM` | stop after NUM selected lines per file |
| `-A`, `-B`, `-C NUM` | context lines after, before, both |
| `-g GLOB` | include files matching GLOB; `-g '!GLOB'` excludes |
| `-a` | search binary files as text |
| `-j NUM` | threads (default: CPU count, at most 16) |
| `--hidden`, `--no-ignore` | search hidden files; ignore `.gitignore`/`.ignore` |
| `--color=WHEN` | `never`, `always` or `auto` |
| `--files` | list the files that would be searched |

Patterns are matched per line: `^` and `$` match at line boundaries and a
match never spans a newline. Exit status is 0 if a line was selected, 1 if
none was, and 2 on errors (as in grep). Without a path, sv reads standard
input when it is not a terminal and searches `.` otherwise.

Differences from grep worth knowing: `-w` wraps the pattern in `\b`, which
behaves differently from `grep -w` when the pattern starts or ends with a
non-word character; `.gitignore` files are used even outside a git repository, and
ignore files in parent directories of the search root are not read;
symbolic links are not followed during directory walks.

## Syntax

| feature | syntax | notes |
|---|---|---|
| literals | `a`, `\.`, `\Q...\E` | any ASCII punctuation can be escaped |
| escapes | `\t \n \r \f \v \a \e \0`, `\xHH`, `\x{10FFFF}` | surrogates are rejected |
| any character | `.` | excludes `\n` unless `(?s)` |
| classes | `[abc]`, `[^a-z]`, `[]a]`, `[a-]` | |
| class operations | `[a-z&&[^aeiou]]`, `[a[bc]]` | intersection and union; `--` and `~~` are not supported |
| POSIX classes | `[[:alpha:]]`, `[[:^digit:]]` | ASCII only |
| Perl classes | `\d \D \w \W \s \S` | Unicode by default, ASCII with `(?-u)` |
| Unicode | `\pL`, `\p{Greek}`, `\p{Lu}`, `\p{^L}`, `\P{N}`, `\p{sc=Latin}`, `\p{gc=Nd}`, `\p{Any}`, `\p{ASCII}` | general categories and scripts from Unicode 16.0 |
| anchors | `^ $ \A \z` | `$` matches only at the very end unless `(?m)` (no special case for a final `\n`) |
| word boundaries | `\b \B` | Unicode by default; `(?-u:\b)` is ASCII |
| repetition | `* + ? {n} {n,} {n,m} {,m}` | counts up to 1000; a `{` that does not start a valid count is a literal |
| lazy repetition | `*? +? ?? {n,m}?` | |
| groups | `(...)`, `(?:...)`, `(?P<name>...)`, `(?<name>...)` | |
| alternation | `a|b` | leftmost-first, as in Perl |
| flags | `(?imsxUu)`, `(?i-s)`, `(?i:...)` | `i` case-insensitive (Unicode simple case folding), `m` multi-line, `s` dot matches newline, `x` extended, `U` swap greed, `u` Unicode classes |
| comments | `(?#...)`, `#` in `(?x)` mode | |

Rejected with an error message:

| feature | why |
|---|---|
| backreferences `\1`, `\k<n>`, `(?P=n)` | matching them is NP-hard; no linear-time method exists |
| look-ahead and look-behind `(?=` `(?!` `(?<=` `(?<!` | they need either backtracking or a separate engine that tracks extra state; this engine has neither (see the roadmap) |
| possessive quantifiers, atomic groups | they only make sense for backtracking engines |
| conditionals, recursion, branch reset | not regular |
| `\Z \G \K \R \X \C` and other PCRE escapes | not implemented |

Matching rules: leftmost-first semantics (the first alternative that leads to
a match wins), byte offsets everywhere, and invalid UTF-8 in the haystack
never matches `.`, a class or a literal. Iteration (`sieve_iter_next`,
`sieve_replace`, `sv -o`) never reports an empty match right after the
previous match, and never reports an empty match that would split a UTF-8
encoded character.

## Architecture

```
 pattern ──> parse.c ──> AST ──> ast.c simplify ──┬──> literal.c ──> prefilter.c
                                                  │      prefix / suffix /   memchr, SWAR,
                                                  │      required literals   memmem, Aho-Corasick
                                                  v
                                             compile.c (UTF-8 range trie)
                                             forward NFA       reverse NFA
                                                  │                 │
          ┌──────────────────┬────────────────────┼─────────────┐   │
          v                  v                    v             v   v
      pikevm.c          backtrack.c           onepass.c        dfa.c (lazy)
   any input,          small inputs,         captures when    forward: match end
   captures            captures              one path only    reverse: match start
          └──────────────────┴─────────┬──────────┴─────────────┘
                                       v
                       regex.c meta engine: picks per regex and input
                                       v
                       api.c: iteration, replace, sets  ──>  tool/sv.c
```

| file | what it does |
|---|---|
| `include/sieve.h` | public API |
| `src/parse.c` | pattern parser with error positions |
| `src/ast.c` | AST helpers and simplification |
| `src/util.c` | UTF-8, assertions, code point range sets, case folding |
| `src/unicode_tables.c` | generated Unicode tables (do not edit) |
| `src/compile.c` | AST to byte-level NFA; UTF-8 range splitting and range trie |
| `src/pikevm.c` | Pike VM (NFA simulation with captures) |
| `src/backtrack.c` | bounded backtracker with a visited bitset |
| `src/dfa.c` | lazy DFA with a bounded cache, forward and reverse |
| `src/onepass.c` | one-pass DFA for captures |
| `src/literal.c` | literal extraction |
| `src/prefilter.c` | byte and literal searches used as prefilters |
| `src/regex.c` | regex object, caches, engine selection |
| `src/api.c` | replacement and regex sets |
| `tool/sv.c` | the `sv` command line tool |
| `tool/glob.c`, `tool/ignore.c` | glob matching and ignore rules |
| `tool/platform.c` | directories, files and threads for POSIX and Windows |
| `scripts/gen_unicode.py` | builds `src/unicode_tables.c` from UCD files |
| `tests/` | match table, reference matcher, fuzzer, unit and CLI tests |
| `fuzz/fuzz_regex.c` | libFuzzer target |
| `bench/` | corpus generator and benchmark script |

[docs/internals.md](docs/internals.md) explains each part in more detail.

To regenerate the Unicode tables, download `UnicodeData.txt`, `Scripts.txt`,
`CaseFolding.txt`, `PropList.txt` and `DerivedCoreProperties.txt` from
`https://www.unicode.org/Public/16.0.0/ucd/` into a directory and run
`python3 scripts/gen_unicode.py DIR > src/unicode_tables.c`.

## How correctness is checked

- **Match table** (`tests/cases.c`): 583 cases, each a pattern, an input and
  every match with all capture groups. Many follow the style of the RE2 and
  Rust regex test suites (written for this project, not copied). Every case
  runs through every engine that applies (meta, Pike VM, backtracker, lazy
  DFA, one-pass DFA), with and without prefilters, and all must give the
  expected result.
- **Reference matcher** (`tests/ref.c`): a naive backtracking matcher that
  works on code points and the unsimplified AST and shares no matching code
  with the engines. It must agree with the table, except for patterns that
  repeat an expression which can match the empty string without bound, where
  backtracking and automata engines legitimately differ on captures.
- **Differential fuzzer** (`tests/fuzz_diff.c`): a seeded generator of random
  patterns and inputs. All engines must agree with the Pike VM, the yes/no
  search must agree with the full search, the reference matcher must agree
  where it applies, and a DFA with a 600-byte cache (cleared over and over)
  must find the same match ends. Six runs of 20,000 patterns each (seeds 101
  to 106) found no mismatch; CI runs 3,000 in the test suite and 30,000 more
  with a new seed on each run.
- **libFuzzer** (`fuzz/fuzz_regex.c`): built with `-DSIEVE_FUZZER=ON` when the
  compiler provides libFuzzer (clang on Linux; Apple clang does not). A
  60-second run with ASan and UBSan found nothing.
- **Linear time** (`tests/test_patho.c`): patterns such as `(a*)*b`,
  `(x+x+)+y`, `(a|aa)+$`, `(.*a){12}` and `[ab]*a[ab]{14}` (which makes the DFA
  thrash and fall back to the NFA) are timed on inputs of n and 8n units;
  one long search must not take more than about three times as long as eight
  short ones.
- **Unit tests** for the parser (AST shapes and 43 error cases with
  offsets), literal extraction, byte searches and prefilters, the public API,
  the glob matcher and ignore rules, and 47 end-to-end checks of `sv`.
- **Sanitizers**: the whole test suite runs under ASan and UBSan
  (`-DSIEVE_SANITIZE=ON`), with leak checking on Linux.
- **Compilers**: built with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion
  -Werror` and tested with Apple clang 15 on macOS and with GCC 13.3 and
  Clang 18.1 on Ubuntu 24.04 (in a container). The Windows (MSVC) CI job has
  not been run yet at the time of writing; the Windows code paths in
  `tool/platform.c` have not been compiled.

## Performance

`bench/gen_corpus.py` writes a 32 MB text file (prose, names, dates, log
lines, some non-ASCII words); `bench/bench.py` runs `sv -c` and `grep -c` on
it and reports the best of five runs. Both tools are single-threaded here
(one file). The counts of both tools matched for every pattern.

Ubuntu 24.04 in a container on an Apple M1, GCC 13.3 `-O2` build, GNU grep
3.11, `LANG=C.UTF-8`, CPU seconds:

| pattern | sv | GNU grep |
|---|---:|---:|
| `Sherlock` | 0.036 | 0.051 |
| `zqxjv` (no match) | 0.048 | 0.034 |
| `-i sherlock` | 0.178 | 0.074 |
| `Sherlock\|Holmes\|Watson\|Irene\|Adler` | 0.126 | 0.067 |
| `[a-z]+ing` | 0.158 | 1.631 |
| `[0-9]{4}-[0-9]{2}-[0-9]{2}` | 0.033 | 0.019 |
| `[A-Z][a-z]+ [A-Z][a-z]+` | 0.255 | 0.831 |
| `ERROR.*took [0-9]{4}ms` | 0.072 | 0.019 |
| `Straße\|東京` | 0.043 | 0.045 |
| `\w{12}` (grep: `[[:alnum:]_]{12}`) | 0.218 | 5.302 |

GNU grep is faster on most literal-heavy patterns. sv is faster on the class
patterns above, but mostly because GNU grep is slow with classes in a UTF-8
locale: with `LC_ALL=C` the same grep takes 0.137 s for `[a-z]+ing`, 0.074 s
for the two-word pattern and 0.144 s for `[[:alnum:]_]{12}` (sv's `\w` is
Unicode-aware, so that last one is not the same work).

macOS 26.2 on the same M1, Apple clang 15, the system BSD grep 2.6.0, CPU
seconds (the machine was running other jobs, so treat these as rough):

| pattern | sv | BSD grep |
|---|---:|---:|
| `Sherlock` | 0.017 | 0.193 |
| `zqxjv` (no match) | 0.014 | 0.134 |
| `-i sherlock` | 0.264 | 0.689 |
| `Sherlock\|Holmes\|Watson\|Irene\|Adler` | 0.122 | 1.158 |
| `[a-z]+ing` | 0.214 | 0.561 |
| `[0-9]{4}-[0-9]{2}-[0-9]{2}` | 0.021 | 0.732 |
| `[A-Z][a-z]+ [A-Z][a-z]+` | 0.338 | 0.843 |
| `ERROR.*took [0-9]{4}ms` | 0.101 | 0.180 |
| `Straße\|東京` | 0.090 | 0.822 |
| `\w{12}` (grep: `[[:alnum:]_]{12}`) | 0.364 | 1.995 |

To reproduce:

```sh
python3 bench/gen_corpus.py /tmp/corpus.txt 32
python3 bench/bench.py build/sv /tmp/corpus.txt
```

No SIMD is used. The byte scans are libc `memchr` (one byte) and 8-bytes-at-
a-time SWAR loops (two or three bytes); multi-literal searches use a plain
Aho-Corasick automaton, which is the main reason grep wins on literal sets.

## Status

Version 0.1.0. The library, the tool and the tests described above work on
macOS and Linux. Known gaps:

- Windows support is written but not yet compiled or tested.
- Regex sets use the Pike VM only, so they are much slower than single
  regexes on large inputs.
- The lazy DFA gives up when a Unicode word boundary (`\b`) meets a
  non-ASCII byte; the slower NFA engines then take over for that search.
- Suffix literals are extracted but only used as required literals, not to
  start a reverse search.
- No streaming API: the whole haystack must be in memory.

## Roadmap

1. SIMD prefilters (SSE2/NEON) for byte sets and a Teddy-style multi-literal
   search, to close the gap with grep on literal patterns.
2. Look-around through a separate engine that tracks look-around state
   alongside the NFA, keeping the linear-time bound.
3. A PCRE compatibility mode for `$` before a final newline, `\Z`, and
   octal escapes.
4. Python bindings.
5. Streaming matching over input that arrives in chunks.

## License

MIT. See [LICENSE](LICENSE).
