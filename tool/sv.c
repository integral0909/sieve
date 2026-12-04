/* sv: search files for lines that match a regular expression. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/internal.h"
#include "glob.h"
#include "ignore.h"
#include "platform.h"

#define SV_TOOL_VERSION "0.1.0"

/* ------------------------------------------------------------------ */
/* Options                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    int ignore_case, word, fixed, invert, count, files_with_matches, quiet;
    int line_number, only_matching, with_filename, color, text, hidden, no_ignore;
    int list_files, max_count_set;
    long max_count;
    int threads;
    long before, after;
    char **patterns;
    size_t npatterns;
    char **globs;
    size_t nglobs;
    char **paths;
    size_t npaths;
    int implicit_cwd;
} options;

static options opt;
static sieve_regex *g_re;
static const sv_prefilter *g_required;
static const sv_prefilter *g_litset;

static plat_mutex *g_lock;
static int g_matched, g_errors;

static void usage(FILE *f) {
    fputs("usage: sv [options] PATTERN [PATH...]\n"
          "\n"
          "Search files for lines matching PATTERN. Directories are searched\n"
          "recursively; .gitignore and .ignore rules, hidden files and binary\n"
          "files are skipped by default.\n"
          "\n"
          "options:\n"
          "  -e PATTERN        use PATTERN (may be given more than once)\n"
          "  -i                ignore case\n"
          "  -w                match whole words only (wraps the pattern in \\b)\n"
          "  -F                treat the pattern as a literal string\n"
          "  -v                select lines that do not match\n"
          "  -n                show line numbers\n"
          "  -o                print only the matched parts\n"
          "  -c                print a count of matching lines per file\n"
          "  -l                print only names of files with matches\n"
          "  -q                quiet; exit status only\n"
          "  -m NUM            stop after NUM selected lines per file\n"
          "  -A NUM, -B NUM, -C NUM\n"
          "                    print NUM lines of context after, before, or both\n"
          "  -H, -h            always / never print file names\n"
          "  -a                search binary files as text\n"
          "  -g GLOB           include files matching GLOB; !GLOB excludes\n"
          "  -j NUM            number of threads (default: CPU count, at most 16)\n"
          "  --hidden          search hidden files and directories\n"
          "  --no-ignore       do not read .gitignore or .ignore files\n"
          "  --color=WHEN      never, always or auto (default)\n"
          "  --files           list the files that would be searched\n"
          "  --version         print the version\n"
          "\n"
          "Exit status: 0 if a line was selected, 1 if none, 2 on error.\n",
          f);
}

static void die(const char *fmt, ...) {
    va_list ap;
    fputs("sv: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p)
        die("out of memory");
    return p;
}

static void push_str(char ***arr, size_t *n, char *s) {
    char **na = (char **)realloc(*arr, (*n + 1) * sizeof *na);
    if (!na)
        die("out of memory");
    *arr = na;
    (*arr)[(*n)++] = s;
}

static long parse_num(const char *s, const char *what) {
    char *end;
    long v = strtol(s, &end, 10);
    if (!*s || *end || v < 0)
        die("invalid number for %s: %s", what, s);
    return v;
}

static void parse_args(int argc, char **argv) {
    int i, rest = 0;
    char *color = NULL;
    memset(&opt, 0, sizeof opt);
    opt.with_filename = -1;
    opt.threads = 0;
    for (i = 1; i < argc; i++) {
        char *a = argv[i];
        if (rest || a[0] != '-' || a[1] == '\0') {
            if (opt.npatterns == 0 && !opt.list_files)
                push_str(&opt.patterns, &opt.npatterns, a);
            else
                push_str(&opt.paths, &opt.npaths, a);
            continue;
        }
        if (strcmp(a, "--") == 0) {
            rest = 1;
            continue;
        }
        if (a[1] == '-') {
            if (strcmp(a, "--hidden") == 0)
                opt.hidden = 1;
            else if (strcmp(a, "--no-ignore") == 0)
                opt.no_ignore = 1;
            else if (strcmp(a, "--files") == 0)
                opt.list_files = 1;
            else if (strncmp(a, "--color=", 8) == 0 || strncmp(a, "--colour=", 9) == 0)
                color = strchr(a, '=') + 1;
            else if (strcmp(a, "--color") == 0)
                color = "always";
            else if (strcmp(a, "--help") == 0) {
                usage(stdout);
                exit(0);
            } else if (strcmp(a, "--version") == 0) {
                printf("sv %s (sieve %s, Unicode %s)\n", SV_TOOL_VERSION, sieve_version(),
                       sv_unicode_version);
                exit(0);
            } else {
                fprintf(stderr, "sv: unknown option %s\n", a);
                usage(stderr);
                exit(2);
            }
            continue;
        }
        /* Bundled short options: -in, -A3, -A 3. */
        {
            const char *p = a + 1;
            while (*p) {
                char c = *p++;
                const char *val = NULL;
                if (strchr("eAmBCgj", c)) {
                    if (*p) {
                        val = p;
                    } else if (i + 1 < argc) {
                        val = argv[++i];
                    } else {
                        die("option -%c needs a value", c);
                    }
                    p += strlen(p);
                }
                switch (c) {
                case 'e':
                    push_str(&opt.patterns, &opt.npatterns, (char *)val);
                    break;
                case 'A':
                    opt.after = parse_num(val, "-A");
                    break;
                case 'B':
                    opt.before = parse_num(val, "-B");
                    break;
                case 'C':
                    opt.before = opt.after = parse_num(val, "-C");
                    break;
                case 'm':
                    opt.max_count = parse_num(val, "-m");
                    opt.max_count_set = 1;
                    break;
                case 'g':
                    push_str(&opt.globs, &opt.nglobs, (char *)val);
                    break;
                case 'j':
                    opt.threads = (int)parse_num(val, "-j");
                    break;
                case 'i':
                    opt.ignore_case = 1;
                    break;
                case 'w':
                    opt.word = 1;
                    break;
                case 'F':
                    opt.fixed = 1;
                    break;
                case 'v':
                    opt.invert = 1;
                    break;
                case 'n':
                    opt.line_number = 1;
                    break;
                case 'o':
                    opt.only_matching = 1;
                    break;
                case 'c':
                    opt.count = 1;
                    break;
                case 'l':
                    opt.files_with_matches = 1;
                    break;
                case 'q':
                    opt.quiet = 1;
                    break;
                case 'H':
                    opt.with_filename = 1;
                    break;
                case 'h':
                    opt.with_filename = 0;
                    break;
                case 'a':
                    opt.text = 1;
                    break;
                default:
                    fprintf(stderr, "sv: unknown option -%c\n", c);
                    usage(stderr);
                    exit(2);
                }
            }
        }
    }
    if (opt.npatterns == 0 && !opt.list_files) {
        usage(stderr);
        exit(2);
    }
    if (!color || strcmp(color, "auto") == 0)
        opt.color = plat_stdout_is_tty();
    else if (strcmp(color, "always") == 0)
        opt.color = 1;
    else if (strcmp(color, "never") == 0)
        opt.color = 0;
    else
        die("invalid --color value: %s", color);
    if (opt.threads <= 0) {
        opt.threads = plat_cpu_count();
        if (opt.threads > 16)
            opt.threads = 16;
    }
}

/* ------------------------------------------------------------------ */
/* Output buffers                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char *s;
    size_t len, cap;
} obuf;

static void ob_put(obuf *b, const char *s, size_t n) {
    if (n == 0)
        return;
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        char *ns;
        while (nc < b->len + n)
            nc *= 2;
        ns = (char *)realloc(b->s, nc);
        if (!ns)
            die("out of memory");
        b->s = ns;
        b->cap = nc;
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
}

static void ob_str(obuf *b, const char *s) {
    ob_put(b, s, strlen(s));
}

static void ob_num(obuf *b, size_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof tmp, "%zu", v);
    ob_put(b, tmp, (size_t)n);
}

#define COLOR_PATH "\x1b[35m"
#define COLOR_LINE "\x1b[32m"
#define COLOR_MATCH "\x1b[1;31m"
#define COLOR_SEP "\x1b[36m"
#define COLOR_RESET "\x1b[0m"

/* ------------------------------------------------------------------ */
/* Searching one buffer                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    const char *buf;
    size_t len;
    sieve_cache *cache;
    obuf *out;
    /* line number cache */
    size_t ln_pos, ln_num;
    /* next matching line, cached for -v */
    size_t nm_from, nm_ls, nm_le;
    int nm_valid, nm_found;
    /* context state */
    size_t printed_end;
    int any_printed;
    long after_left;
} scan;

static size_t line_start(const scan *S, size_t pos) {
    const uint8_t *p = sv_memrchr((const uint8_t *)S->buf, '\n', pos);
    return p ? (size_t)(p - (const uint8_t *)S->buf) + 1 : 0;
}

static size_t line_end(const scan *S, size_t pos) {
    const uint8_t *p = sv_memchr((const uint8_t *)S->buf + pos, '\n', S->len - pos);
    return p ? (size_t)(p - (const uint8_t *)S->buf) : S->len;
}

static size_t line_number(scan *S, size_t pos) {
    size_t i, n = 0;
    if (pos < S->ln_pos) {
        S->ln_pos = 0;
        S->ln_num = 1;
    }
    for (i = S->ln_pos; i < pos; i++)
        n += S->buf[i] == '\n';
    S->ln_num += n;
    S->ln_pos = pos;
    return S->ln_num;
}

/* Search [start, end) of the buffer; matches may not cross end. */
static int search_range(scan *S, size_t start, size_t end, sieve_span *m) {
    sieve_input in;
    int r;
    in.text = S->buf;
    in.len = S->len;
    in.start = start;
    in.end = end;
    in.flags = 0;
    r = sieve_search(g_re, S->cache, &in, m, 1);
    if (r < 0)
        die("out of memory");
    return r == 1;
}

/* Find the next line at or after `from` that contains a match. */
static int find_match_line(scan *S, size_t from, size_t *ls, size_t *le) {
    while (from < S->len) {
        size_t cand, s, e;
        sieve_span m;
        if (g_litset) {
            /* The regex is a set of literals: an occurrence is a match, as
             * long as it does not run past the end of its line. */
            size_t mlen;
            cand = sv_prefilter_find_exact(g_litset, (const uint8_t *)S->buf, from, S->len, &mlen);
            if (cand == SIZE_MAX)
                return 0;
            s = line_start(S, cand);
            if (s < from)
                s = from;
            e = line_end(S, cand);
            if (cand + mlen <= e || search_range(S, s, e, &m)) {
                *ls = s;
                *le = e;
                return 1;
            }
            from = e + 1;
            continue;
        }
        if (g_required) {
            cand = sv_prefilter_find(g_required, (const uint8_t *)S->buf, from, S->len);
            if (cand == SIZE_MAX)
                return 0;
            s = line_start(S, cand);
            if (s < from)
                s = from;
            e = line_end(S, cand);
            if (search_range(S, s, e, &m)) {
                *ls = s;
                *le = e;
                return 1;
            }
            from = e + 1;
            continue;
        }
        if (!search_range(S, from, S->len, &m))
            return 0;
        s = line_start(S, m.start);
        if (s < from)
            s = from;
        e = line_end(S, m.start);
        if (m.end <= e || search_range(S, s, e, &m)) {
            *ls = s;
            *le = e;
            return 1;
        }
        from = e + 1;
    }
    return 0;
}

/* Next selected line (matching, or not matching with -v). */
static int next_selected(scan *S, size_t from, size_t *ls, size_t *le) {
    if (!opt.invert)
        return find_match_line(S, from, ls, le);
    while (from < S->len) {
        if (!S->nm_valid || S->nm_from > from || (S->nm_found && S->nm_ls < from)) {
            S->nm_found = find_match_line(S, from, &S->nm_ls, &S->nm_le);
            S->nm_from = from;
            S->nm_valid = 1;
        }
        if (!S->nm_found || S->nm_ls > from) {
            *ls = from;
            *le = line_end(S, from);
            return 1;
        }
        from = S->nm_le + 1;
    }
    return 0;
}

static void put_prefix(scan *S, size_t ls, char sep) {
    char sp[2];
    sp[0] = sep;
    sp[1] = '\0';
    if (opt.with_filename) {
        if (opt.color)
            ob_str(S->out, COLOR_PATH);
        ob_str(S->out, S->name);
        if (opt.color)
            ob_str(S->out, COLOR_RESET COLOR_SEP);
        ob_put(S->out, sp, 1);
        if (opt.color)
            ob_str(S->out, COLOR_RESET);
    }
    if (opt.line_number) {
        if (opt.color)
            ob_str(S->out, COLOR_LINE);
        ob_num(S->out, line_number(S, ls));
        if (opt.color)
            ob_str(S->out, COLOR_RESET COLOR_SEP);
        ob_put(S->out, sp, 1);
        if (opt.color)
            ob_str(S->out, COLOR_RESET);
    }
}

static void put_line(scan *S, size_t ls, size_t le, char sep, int highlight) {
    put_prefix(S, ls, sep);
    if (highlight && opt.color && !opt.invert) {
        size_t pos = ls, last = ls;
        sieve_span m;
        while (pos <= le && search_range(S, pos, le, &m)) {
            if (m.end > m.start) {
                ob_put(S->out, S->buf + last, m.start - last);
                ob_str(S->out, COLOR_MATCH);
                ob_put(S->out, S->buf + m.start, m.end - m.start);
                ob_str(S->out, COLOR_RESET);
                last = m.end;
                pos = m.end;
            } else {
                pos = m.end + 1;
            }
        }
        ob_put(S->out, S->buf + last, le - last);
    } else {
        ob_put(S->out, S->buf + ls, le - ls);
    }
    ob_put(S->out, "\n", 1);
}

static void put_only_matching(scan *S, size_t ls, size_t le) {
    size_t pos = ls;
    sieve_span m;
    while (pos <= le && search_range(S, pos, le, &m)) {
        if (m.end > m.start) {
            put_prefix(S, ls, ':');
            if (opt.color)
                ob_str(S->out, COLOR_MATCH);
            ob_put(S->out, S->buf + m.start, m.end - m.start);
            if (opt.color)
                ob_str(S->out, COLOR_RESET);
            ob_put(S->out, "\n", 1);
            pos = m.end;
        } else {
            pos = m.end + 1;
        }
    }
}

/* Print after-context lines up to (not including) position limit. */
static void flush_after(scan *S, size_t limit) {
    while (S->after_left > 0 && S->printed_end < limit && S->printed_end < S->len) {
        size_t e = line_end(S, S->printed_end);
        put_line(S, S->printed_end, e, '-', 0);
        S->printed_end = e + 1;
        S->after_left--;
    }
}

static void emit_selected(scan *S, size_t ls, size_t le) {
    int context = opt.before > 0 || opt.after > 0;
    size_t bs = ls;
    long k;
    if (opt.only_matching && !opt.invert) {
        put_only_matching(S, ls, le);
        return;
    }
    if (!context) {
        put_line(S, ls, le, ':', 1);
        return;
    }
    flush_after(S, ls);
    for (k = 0; k < opt.before && bs > S->printed_end && bs > 0; k++)
        bs = line_start(S, bs - 1);
    if (bs < S->printed_end)
        bs = S->printed_end;
    if (S->any_printed && bs > S->printed_end) {
        if (opt.color)
            ob_str(S->out, COLOR_SEP "--" COLOR_RESET "\n");
        else
            ob_str(S->out, "--\n");
    }
    while (bs < ls) {
        size_t e = line_end(S, bs);
        put_line(S, bs, e, '-', 0);
        bs = e + 1;
    }
    put_line(S, ls, le, ':', 1);
    S->printed_end = le + 1;
    S->any_printed = 1;
    S->after_left = opt.after;
}

/* Search one buffer. Returns the number of selected lines. */
static size_t search_buffer(const char *name, const char *buf, size_t len, sieve_cache *cache,
                            obuf *out) {
    scan S;
    size_t pos = 0, ls, le, count = 0;
    memset(&S, 0, sizeof S);
    S.name = name;
    S.buf = buf;
    S.len = len;
    S.cache = cache;
    S.out = out;
    S.ln_num = 1;
    if (!opt.text && memchr(buf, '\0', len)) {
        /* Binary file: report whether it matches, but print no lines. */
        if (!next_selected(&S, 0, &ls, &le))
            return 0;
        if (opt.quiet)
            return 1;
        if (opt.files_with_matches) {
            ob_str(out, name);
            ob_put(out, "\n", 1);
        } else if (opt.count) {
            while (next_selected(&S, pos, &ls, &le)) {
                count++;
                pos = le + 1;
                if (opt.max_count_set && (long)count >= opt.max_count)
                    break;
            }
            goto print_count;
        } else {
            ob_str(out, "Binary file ");
            ob_str(out, name);
            ob_str(out, " matches\n");
        }
        return 1;
    }
    while (next_selected(&S, pos, &ls, &le)) {
        if (opt.max_count_set && (long)count >= opt.max_count)
            break;
        count++;
        if (opt.quiet)
            return count;
        if (opt.files_with_matches) {
            if (opt.color)
                ob_str(out, COLOR_PATH);
            ob_str(out, name);
            if (opt.color)
                ob_str(out, COLOR_RESET);
            ob_put(out, "\n", 1);
            return count;
        }
        if (!opt.count)
            emit_selected(&S, ls, le);
        pos = le + 1;
    }
    if (!opt.count) {
        flush_after(&S, len);
        return count;
    }
print_count:
    if (opt.with_filename) {
        ob_str(out, name);
        ob_put(out, ":", 1);
    }
    ob_num(out, count);
    ob_put(out, "\n", 1);
    return count;
}

/* ------------------------------------------------------------------ */
/* Work queue with ordered output                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;
    char *display;
} job;

typedef struct {
    obuf out;
    int done;
} result;

static struct {
    job *jobs;
    size_t njobs, cap, next;
    int closed;
    result *results;
    size_t rcap, printed;
    plat_cond *cond;
} Q;

static void report_error(const char *path, const char *msg) {
    plat_mutex_lock(g_lock);
    g_errors = 1;
    fprintf(stderr, "sv: %s: %s\n", path, msg);
    plat_mutex_unlock(g_lock);
}

static void search_file(const job *j, sieve_cache *cache, obuf *out) {
    char *buf;
    size_t len, n;
    char err[256];
    if (plat_read_file(j->path, &buf, &len, err, sizeof err)) {
        report_error(j->display, err);
        return;
    }
    n = search_buffer(j->display, buf, len, cache, out);
    free(buf);
    if (n > 0) {
        plat_mutex_lock(g_lock);
        g_matched = 1;
        plat_mutex_unlock(g_lock);
    }
}

/* Print finished results in submission order. Call with the lock held. */
static void flush_results(void) {
    while (Q.printed < Q.njobs && Q.results[Q.printed].done) {
        result *r = &Q.results[Q.printed];
        if (r->out.len)
            fwrite(r->out.s, 1, r->out.len, stdout);
        free(r->out.s);
        r->out.s = NULL;
        free(Q.jobs[Q.printed].path);
        free(Q.jobs[Q.printed].display);
        Q.jobs[Q.printed].path = Q.jobs[Q.printed].display = NULL;
        Q.printed++;
    }
}

static void worker(void *arg) {
    sieve_cache *cache = sieve_cache_new(g_re);
    (void)arg;
    if (!cache)
        die("out of memory");
    for (;;) {
        size_t idx;
        job j;
        obuf out = {0};
        plat_mutex_lock(g_lock);
        while (Q.next >= Q.njobs && !Q.closed)
            plat_cond_wait(Q.cond, g_lock);
        if (Q.next >= Q.njobs) {
            plat_mutex_unlock(g_lock);
            break;
        }
        idx = Q.next++;
        j = Q.jobs[idx];
        plat_mutex_unlock(g_lock);
        search_file(&j, cache, &out);
        plat_mutex_lock(g_lock);
        Q.results[idx].out = out;
        Q.results[idx].done = 1;
        flush_results();
        plat_mutex_unlock(g_lock);
    }
    sieve_cache_free(cache);
}

static sieve_cache *g_main_cache;

static void submit(char *path, char *display) {
    if (opt.list_files) {
        fputs(display, stdout);
        fputc('\n', stdout);
        free(path);
        free(display);
        return;
    }
    if (opt.threads <= 1) {
        job j;
        obuf out = {0};
        j.path = path;
        j.display = display;
        search_file(&j, g_main_cache, &out);
        if (out.len)
            fwrite(out.s, 1, out.len, stdout);
        free(out.s);
        free(path);
        free(display);
        return;
    }
    plat_mutex_lock(g_lock);
    if (Q.njobs == Q.cap) {
        size_t nc = Q.cap ? Q.cap * 2 : 256;
        job *nj = (job *)realloc(Q.jobs, nc * sizeof *nj);
        result *nr = (result *)realloc(Q.results, nc * sizeof *nr);
        if (!nj || !nr)
            die("out of memory");
        Q.jobs = nj;
        Q.results = nr;
        memset(Q.results + Q.cap, 0, (nc - Q.cap) * sizeof *nr);
        Q.cap = nc;
    }
    Q.jobs[Q.njobs].path = path;
    Q.jobs[Q.njobs].display = display;
    Q.njobs++;
    plat_cond_broadcast(Q.cond);
    plat_mutex_unlock(g_lock);
}

/* ------------------------------------------------------------------ */
/* Directory walking                                                    */
/* ------------------------------------------------------------------ */

static char *join(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *s = (char *)xmalloc(la + lb + 2);
    memcpy(s, a, la);
    if (la && a[la - 1] != '/' && a[la - 1] != '\\')
        s[la++] = '/';
    memcpy(s + la, b, lb + 1);
    return s;
}

static int glob_allows(const char *rel, int is_dir) {
    size_t i;
    int have_include = 0, included = 0;
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    for (i = 0; i < opt.nglobs; i++) {
        const char *g = opt.globs[i];
        int neg = g[0] == '!';
        const char *pat = neg ? g + 1 : g;
        const char *subject = strchr(pat, '/') ? rel : base;
        int m = glob_match(pat, strlen(pat), subject, strlen(subject));
        if (neg) {
            if (m)
                return 0;
        } else {
            have_include = 1;
            if (m)
                included = 1;
        }
    }
    if (is_dir)
        return 1;
    return !have_include || included;
}

typedef struct {
    ig_file **files;
    size_t n, cap;
} ig_stack;

static int is_ignored(const ig_stack *st, const char *rel, int is_dir) {
    size_t i;
    for (i = st->n; i-- > 0;) {
        int r;
        if (!st->files[i])
            continue;
        r = ig_match(st->files[i], rel, is_dir);
        if (r)
            return r > 0;
    }
    return 0;
}

static void walk(const char *dir, const char *display, const char *rel, ig_stack *st) {
    plat_dirent *list;
    size_t n, i;
    char err[256];
    ig_file *ig = NULL;
    if (plat_list_dir(dir, &list, &n, err, sizeof err)) {
        report_error(display, err);
        return;
    }
    if (!opt.no_ignore) {
        char *base = rel[0] ? join(rel, "") : NULL;
        ig = ig_load(dir, base ? base : "");
        free(base);
    }
    if (st->n == st->cap) {
        st->cap = st->cap ? st->cap * 2 : 16;
        st->files = (ig_file **)realloc(st->files, st->cap * sizeof *st->files);
        if (!st->files)
            die("out of memory");
    }
    st->files[st->n++] = ig;
    for (i = 0; i < n; i++) {
        const char *name = list[i].name;
        int is_dir = list[i].type == PLAT_DIR;
        char *crel;
        if (list[i].type == PLAT_SYMLINK || list[i].type == PLAT_OTHER)
            continue;
        if (is_dir && strcmp(name, ".git") == 0)
            continue;
        if (!opt.hidden && name[0] == '.')
            continue;
        crel = rel[0] ? join(rel, name) : join("", name);
        if ((!opt.no_ignore && is_ignored(st, crel, is_dir)) || !glob_allows(crel, is_dir)) {
            free(crel);
            continue;
        }
        if (is_dir) {
            char *cdir = join(dir, name);
            char *cdisp = display[0] ? join(display, name) : join("", name);
            walk(cdir, cdisp, crel, st);
            free(cdir);
            free(cdisp);
        } else {
            submit(join(dir, name), display[0] ? join(display, name) : join("", name));
        }
        free(crel);
    }
    st->n--;
    ig_free(ig);
    plat_free_list(list, n);
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */

static void append_escaped(obuf *b, const char *s) {
    for (; *s; s++) {
        if (strchr("\\.+*?()|[]{}^$#&-~ ", *s))
            ob_put(b, "\\", 1);
        ob_put(b, s, 1);
    }
}

static void compile_pattern(void) {
    obuf p = {0};
    size_t i;
    sieve_error err;
    unsigned flags = SIEVE_MULTILINE | (opt.ignore_case ? SIEVE_CASELESS : 0u);
    if (opt.word)
        ob_str(&p, "\\b(?:");
    for (i = 0; i < opt.npatterns; i++) {
        if (i)
            ob_str(&p, "|");
        ob_str(&p, "(?:");
        if (opt.fixed)
            append_escaped(&p, opt.patterns[i]);
        else
            ob_str(&p, opt.patterns[i]);
        ob_str(&p, ")");
    }
    if (opt.word)
        ob_str(&p, ")\\b");
    if (opt.npatterns == 1 && !opt.word && opt.fixed) {
        g_re = sieve_compile(opt.patterns[0], strlen(opt.patterns[0]), flags | SIEVE_LITERAL, &err);
        if (!g_re) {
            fprintf(stderr, "sv: %s\n", err.message);
            exit(2);
        }
        free(p.s);
        return;
    }
    if (opt.npatterns == 1 && !opt.word && !opt.fixed) {
        /* Report errors against the pattern as typed. */
        g_re = sieve_compile(opt.patterns[0], strlen(opt.patterns[0]), flags, &err);
        if (g_re) {
            free(p.s);
            return;
        }
        fprintf(stderr, "sv: regex error: %s\n    %s\n    %*s^\n", err.message, opt.patterns[0],
                (int)err.offset, "");
        exit(2);
    }
    g_re = sieve_compile(p.s ? p.s : "", p.len, flags, &err);
    if (!g_re) {
        fprintf(stderr, "sv: regex error: %s\n", err.message);
        exit(2);
    }
    free(p.s);
}

int main(int argc, char **argv) {
    size_t i;
    plat_thread **threads = NULL;
    int nthreads = 0;
    static char outbuf[1 << 16];
    parse_args(argc, plat_utf8_argv(argc, argv));
    plat_stdout_binary();
    setvbuf(stdout, outbuf, _IOFBF, sizeof outbuf);
    g_lock = plat_mutex_new();
    if (!g_lock)
        die("out of memory");
    if (!opt.list_files) {
        compile_pattern();
        g_required = sv_regex_required(g_re);
        g_litset = sv_regex_literal_set(g_re);
        g_main_cache = sieve_cache_new(g_re);
        if (!g_main_cache)
            die("out of memory");
    }
    if (opt.npaths == 0) {
        if (!plat_stdin_is_tty() && !opt.list_files) {
            char *buf;
            size_t len;
            obuf out = {0};
            if (opt.with_filename < 0)
                opt.with_filename = 0;
            if (plat_read_stdin(&buf, &len))
                die("cannot read standard input");
            if (search_buffer("(standard input)", buf, len, g_main_cache, &out) > 0)
                g_matched = 1;
            fwrite(out.s ? out.s : "", 1, out.len, stdout);
            free(out.s);
            free(buf);
            goto done;
        }
        push_str(&opt.paths, &opt.npaths, ".");
        opt.implicit_cwd = 1;
    }
    if (opt.with_filename < 0) {
        opt.with_filename = opt.npaths > 1;
        for (i = 0; i < opt.npaths; i++)
            if (plat_path_type(opt.paths[i]) == PLAT_DIR)
                opt.with_filename = 1;
    }
    if (opt.threads > 1 && !opt.list_files) {
        int k;
        Q.cond = plat_cond_new();
        if (!Q.cond)
            die("out of memory");
        threads = (plat_thread **)xmalloc((size_t)opt.threads * sizeof *threads);
        for (k = 0; k < opt.threads; k++) {
            threads[k] = plat_thread_start(worker, NULL);
            if (!threads[k])
                break;
            nthreads++;
        }
        if (nthreads == 0)
            opt.threads = 1;
    }
    for (i = 0; i < opt.npaths; i++) {
        const char *p = opt.paths[i];
        int type = plat_path_type(p);
        if (type == PLAT_DIR) {
            ig_stack st = {0};
            walk(p, opt.implicit_cwd ? "" : p, "", &st);
            free(st.files);
        } else if (type >= 0) {
            size_t l = strlen(p);
            char *a = (char *)xmalloc(l + 1), *b = (char *)xmalloc(l + 1);
            memcpy(a, p, l + 1);
            memcpy(b, p, l + 1);
            submit(a, b);
        } else {
            report_error(p, "No such file or directory");
        }
    }
    if (nthreads > 0) {
        int k;
        plat_mutex_lock(g_lock);
        Q.closed = 1;
        plat_cond_broadcast(Q.cond);
        plat_mutex_unlock(g_lock);
        for (k = 0; k < nthreads; k++)
            plat_thread_join(threads[k]);
        plat_mutex_lock(g_lock);
        flush_results();
        plat_mutex_unlock(g_lock);
        free(threads);
        free(Q.jobs);
        free(Q.results);
        plat_cond_free(Q.cond);
    }
done:
    fflush(stdout);
    sieve_cache_free(g_main_cache);
    sieve_free(g_re);
    plat_mutex_free(g_lock);
    free(opt.patterns);
    free(opt.paths);
    free(opt.globs);
    if (opt.list_files)
        return g_errors ? 2 : 0;
    if (opt.quiet && g_matched)
        return 0;
    if (g_errors)
        return 2;
    return g_matched ? 0 : 1;
}
