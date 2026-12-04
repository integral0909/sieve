/* Replacement and regex sets. */
#include "internal.h"

void sieve_string_free(char *s) {
    free(s);
}

typedef struct {
    char *s;
    size_t len, cap;
    int failed;
} sbuf;

static void sb_put(sbuf *b, const char *p, size_t n) {
    if (b->failed || n == 0)
        return;
    if (sv_reserve(&b->s, &b->cap, b->len + n + 1, 1)) {
        b->failed = 1;
        return;
    }
    memcpy(b->s + b->len, p, n);
    b->len += n;
}

static int is_name_char(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* Look up group by number or name text; returns -1 if none. */
static long group_ref(const sieve_regex *re, const char *p, size_t n) {
    size_t i;
    int digits = n > 0;
    char name[128];
    for (i = 0; i < n; i++)
        if (p[i] < '0' || p[i] > '9')
            digits = 0;
    if (digits) {
        unsigned long v = 0;
        for (i = 0; i < n; i++) {
            v = v * 10 + (unsigned long)(p[i] - '0');
            if (v > re->ngroups)
                return -1;
        }
        return (long)v;
    }
    if (n == 0 || n >= sizeof name)
        return -1;
    memcpy(name, p, n);
    name[n] = '\0';
    return sieve_capture_index(re, name);
}

static void expand(sbuf *b, const sieve_regex *re, const char *text, const sieve_span *caps,
                   const char *r, size_t rn) {
    size_t i = 0;
    while (i < rn) {
        const char *d = (const char *)memchr(r + i, '$', rn - i);
        size_t j, ref_len;
        const char *ref;
        long g;
        if (!d) {
            sb_put(b, r + i, rn - i);
            return;
        }
        sb_put(b, r + i, (size_t)(d - (r + i)));
        i = (size_t)(d - r) + 1;
        if (i < rn && r[i] == '$') {
            sb_put(b, "$", 1);
            i++;
            continue;
        }
        if (i < rn && r[i] == '{') {
            const char *close = (const char *)memchr(r + i, '}', rn - i);
            if (!close) {
                sb_put(b, "$", 1);
                continue;
            }
            ref = r + i + 1;
            ref_len = (size_t)(close - ref);
            i = (size_t)(close - r) + 1;
        } else if (i < rn && r[i] >= '0' && r[i] <= '9') {
            j = i;
            while (j < rn && r[j] >= '0' && r[j] <= '9')
                j++;
            ref = r + i;
            ref_len = j - i;
            i = j;
        } else if (i < rn && is_name_char((unsigned char)r[i])) {
            j = i;
            while (j < rn && is_name_char((unsigned char)r[j]))
                j++;
            ref = r + i;
            ref_len = j - i;
            i = j;
        } else {
            sb_put(b, "$", 1);
            continue;
        }
        g = group_ref(re, ref, ref_len);
        if (g >= 0 && caps[g].start != SIEVE_NOPOS)
            sb_put(b, text + caps[g].start, caps[g].end - caps[g].start);
    }
}

char *sieve_replace(sieve_regex *re, const char *text, size_t len, const char *repl,
                    size_t repl_len, size_t limit, size_t *out_len) {
    sbuf b = {0};
    sieve_iter it;
    size_t ncaps = sieve_capture_count(re), last = 0, count = 0;
    sieve_span *caps = (sieve_span *)sv_calloc(ncaps, sizeof *caps);
    int r;
    if (!caps)
        return NULL;
    sieve_iter_init(&it, re, text, len);
    while ((r = sieve_iter_next(&it, caps, ncaps)) == 1) {
        sb_put(&b, text + last, caps[0].start - last);
        expand(&b, re, text, caps, repl, repl_len);
        last = caps[0].end;
        if (limit && ++count == limit)
            break;
    }
    free(caps);
    if (r < 0) {
        free(b.s);
        return NULL;
    }
    sb_put(&b, text + last, len - last);
    if (!b.failed && sv_reserve(&b.s, &b.cap, b.len + 1, 1))
        b.failed = 1;
    if (b.failed) {
        free(b.s);
        return NULL;
    }
    b.s[b.len] = '\0';
    if (out_len)
        *out_len = b.len;
    return b.s;
}

/* ------------------------------------------------------------------ */
/* Sets                                                                 */
/* ------------------------------------------------------------------ */

struct sieve_set {
    sv_prog *prog;
    sv_pike pike;
    size_t n;
};

sieve_set *sieve_set_compile(const char *const *patterns, const size_t *lens, size_t count,
                             unsigned flags, sieve_error *err) {
    sieve_set *set = NULL;
    sv_ast **roots;
    size_t i, built = 0;
    sieve_error local;
    if (!err)
        err = &local;
    memset(err, 0, sizeof *err);
    if (count == 0) {
        sv_set_error(err, SIEVE_ERR_SYNTAX, 0, "a set needs at least one pattern");
        return NULL;
    }
    roots = (sv_ast **)sv_calloc(count, sizeof *roots);
    if (!roots) {
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        return NULL;
    }
    for (i = 0; i < count; i++) {
        sv_parsed p;
        size_t len = lens ? lens[i] : strlen(patterns[i]);
        if (sv_parse(patterns[i], len, flags, &p, err)) {
            err->pattern = i;
            goto out;
        }
        roots[i] = sv_ast_simplify(p.root);
        p.root = NULL;
        sv_parsed_free(&p);
        built++;
        if (!roots[i]) {
            sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
            err->pattern = i;
            goto out;
        }
    }
    set = (sieve_set *)calloc(1, sizeof *set);
    if (!set) {
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        goto out;
    }
    set->n = count;
    set->prog = sv_compile_set(roots, count, err);
    if (!set->prog || sv_pike_init(&set->pike, set->prog)) {
        if (err->code == SIEVE_OK)
            sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        sieve_set_free(set);
        set = NULL;
    }
out:
    for (i = 0; i < built; i++)
        sv_ast_free(roots[i]);
    free(roots);
    return set;
}

void sieve_set_free(sieve_set *set) {
    if (!set)
        return;
    if (set->prog)
        sv_pike_free(&set->pike);
    sv_prog_free(set->prog);
    free(set);
}

size_t sieve_set_len(const sieve_set *set) {
    return set->n;
}

long sieve_set_matches(sieve_set *set, const char *text, size_t len, unsigned char *matched) {
    sv_search s;
    s.text = (const uint8_t *)text;
    s.len = len;
    s.start = 0;
    s.end = len;
    s.anchored = 0;
    s.earliest = 0;
    return sv_pike_set(&set->pike, &s, matched);
}
