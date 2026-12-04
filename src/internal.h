/* Internal declarations shared by the library sources. Not a public API. */
#ifndef SIEVE_INTERNAL_H
#define SIEVE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sieve.h"
#include "unicode.h"

/* ------------------------------------------------------------------ */
/* Growable arrays                                                      */
/* ------------------------------------------------------------------ */

#define SV_VEC(T)                                                                                  \
    struct {                                                                                       \
        T *data;                                                                                   \
        size_t len, cap;                                                                           \
    }

/* Grow the array whose data pointer is stored at pdata to hold need elements.
 * Returns 0 on success and -1 on overflow or allocation failure. */
int sv_reserve(void *pdata, size_t *cap, size_t need, size_t elem);

#define SV_RESERVE(v, n)                                                                           \
    ((size_t)(n) <= (v).cap ? 0 : sv_reserve(&(v).data, &(v).cap, (size_t)(n), sizeof(*(v).data)))
#define SV_PUSH(v, x) (SV_RESERVE(v, (v).len + 1) ? -1 : ((v).data[(v).len++] = (x), 0))
#define SV_FREE(v) (free((v).data), (v).data = NULL, (v).len = (v).cap = 0)

void *sv_calloc(size_t n, size_t size);
char *sv_strndup(const char *s, size_t n);

/* ------------------------------------------------------------------ */
/* UTF-8                                                                */
/* ------------------------------------------------------------------ */

#define SV_INVALID_CP 0xFFFFFFFFu
#define SV_MAX_CP 0x10FFFFu

/* Decode one code point from s[0..n). Returns the number of bytes used (at
 * least 1 when n > 0). Invalid input yields SV_INVALID_CP and length 1. */
size_t sv_utf8_decode(const uint8_t *s, size_t n, uint32_t *cp);

/* Decode the code point that ends right before s[n]. Returns its length or
 * 1 with SV_INVALID_CP when the bytes are not a valid encoding. */
size_t sv_utf8_decode_last(const uint8_t *s, size_t n, uint32_t *cp);

/* Encode cp into out. Returns 1..4. */
size_t sv_utf8_encode(uint32_t cp, uint8_t out[4]);

/* Is pos the start of a character (or the end of text)? A position inside a
 * valid multi-byte encoding is not a boundary. */
int sv_is_char_boundary(const uint8_t *s, size_t n, size_t pos);

/* ------------------------------------------------------------------ */
/* Look-around assertions                                               */
/* ------------------------------------------------------------------ */

enum {
    SV_LOOK_START_TEXT = 1u << 0,
    SV_LOOK_END_TEXT = 1u << 1,
    SV_LOOK_START_LINE = 1u << 2,
    SV_LOOK_END_LINE = 1u << 3,
    SV_LOOK_WORD_ASCII = 1u << 4,
    SV_LOOK_NWORD_ASCII = 1u << 5,
    SV_LOOK_WORD_UNI = 1u << 6,
    SV_LOOK_NWORD_UNI = 1u << 7
};
#define SV_LOOK_UNI_MASK (SV_LOOK_WORD_UNI | SV_LOOK_NWORD_UNI)
#define SV_LOOK_WORD_MASK                                                                          \
    (SV_LOOK_WORD_ASCII | SV_LOOK_NWORD_ASCII | SV_LOOK_WORD_UNI | SV_LOOK_NWORD_UNI)

static inline int sv_is_word_byte(uint8_t b) {
    return (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b == '_';
}

/* Does the assertion hold at pos in text[0..len)? */
int sv_look_matches(unsigned look, const uint8_t *text, size_t len, size_t pos);

/* The same assertion when the text is read backwards (used to build the
 * reverse program): start and end swap, word boundaries stay. */
unsigned sv_look_reverse(unsigned look);

/* ------------------------------------------------------------------ */
/* Code point range sets                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    sv_urange *r;
    size_t n, cap;
} sv_ranges;

int sv_ranges_add(sv_ranges *s, uint32_t lo, uint32_t hi);
int sv_ranges_add_set(sv_ranges *s, const sv_urange *r, size_t n);
void sv_ranges_canon(sv_ranges *s); /* sort and merge */
int sv_ranges_negate(sv_ranges *s); /* complement in [0, 0x10FFFF] */
int sv_ranges_intersect(sv_ranges *s, const sv_ranges *o);
int sv_ranges_casefold(sv_ranges *s); /* add simple case folding orbits */
int sv_ranges_contains(const sv_ranges *s, uint32_t cp);
int sv_ranges_copy(sv_ranges *dst, const sv_ranges *src);
void sv_ranges_free(sv_ranges *s);

/* ------------------------------------------------------------------ */
/* Abstract syntax tree                                                 */
/* ------------------------------------------------------------------ */

typedef enum {
    SV_AST_EMPTY,
    SV_AST_LITERAL, /* one code point, matched exactly */
    SV_AST_CLASS,   /* set of code points; empty set never matches */
    SV_AST_LOOK,
    SV_AST_REPEAT,
    SV_AST_GROUP, /* capturing group */
    SV_AST_CONCAT,
    SV_AST_ALT
} sv_ast_kind;

#define SV_REPEAT_INF 0xFFFFFFFFu
#define SV_MAX_REPEAT 1000u

typedef struct sv_ast {
    sv_ast_kind kind;
    uint32_t cp;       /* LITERAL */
    sv_ranges cls;     /* CLASS */
    unsigned look;     /* LOOK */
    uint32_t min, max; /* REPEAT */
    int greedy;        /* REPEAT */
    uint32_t cap;      /* GROUP index (>= 1) */
    struct sv_ast **subs;
    size_t nsubs;
} sv_ast;

sv_ast *sv_ast_new(sv_ast_kind kind);
void sv_ast_free(sv_ast *a);
int sv_ast_push(sv_ast *parent, sv_ast *child); /* frees child on failure */
sv_ast *sv_ast_clone(const sv_ast *a);

/* Simplify in place; returns the new root (the old one may be freed). NULL
 * on allocation failure (the tree is freed). */
sv_ast *sv_ast_simplify(sv_ast *a);

/* Can the expression match the empty string? */
int sv_ast_nullable(const sv_ast *a);
/* Union of look kinds used anywhere in the tree. */
unsigned sv_ast_looks(const sv_ast *a);
/* Does every match have to start at the start of the text (\A)? */
int sv_ast_anchored_start(const sv_ast *a);

/* Debug printing into a buffer (used by tests). */
void sv_ast_dump(const sv_ast *a, char *buf, size_t cap);

typedef struct {
    sv_ast *root;
    uint32_t ngroups; /* capture groups, not counting group 0 */
    char **names;     /* ngroups + 1 entries, NULL for unnamed */
} sv_parsed;

/* Parse a pattern. On failure returns -1 and fills err. */
int sv_parse(const char *pattern, size_t len, unsigned flags, sv_parsed *out, sieve_error *err);
void sv_parsed_free(sv_parsed *p);

void sv_set_error(sieve_error *err, int code, size_t offset, const char *fmt, ...);

/* ------------------------------------------------------------------ */
/* Programs                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    SV_OP_MATCH,  /* a = pattern id */
    SV_OP_RANGE,  /* lo..hi then a */
    SV_OP_SPARSE, /* ranges[a .. a+b) */
    SV_OP_SPLIT,  /* prefer a, then b */
    SV_OP_SAVE,   /* slot b, then a */
    SV_OP_LOOK,   /* look b, then a */
    SV_OP_NOP,    /* then a */
    SV_OP_FAIL
} sv_op;

typedef struct {
    uint8_t lo, hi;
    uint32_t next;
} sv_brange;

typedef struct {
    uint8_t op;
    uint8_t lo, hi;
    uint32_t a, b;
} sv_inst;

#define SV_MAX_INSTS 400000u

typedef struct sv_prog {
    sv_inst *insts;
    uint32_t ninsts;
    sv_brange *ranges;
    uint32_t nranges;
    uint32_t start_anchored;
    uint32_t start_unanchored;
    uint32_t nslots;    /* 2 * (groups + 1) */
    uint32_t npatterns; /* > 1 only for sets */
    unsigned looks;     /* union of looks in the program */
    int reverse;
    int anchored_start; /* every match starts at offset 0 */
    uint8_t byteclass[256];
    uint32_t nclasses;
} sv_prog;

/* Compile a simplified AST. reverse builds a program that reads text
 * backwards and ignores captures. */
sv_prog *sv_compile(const sv_ast *root, uint32_t ngroups, int reverse, sieve_error *err);
/* Compile several patterns into one program with MATCH ids 0..n-1. */
sv_prog *sv_compile_set(sv_ast *const *roots, size_t n, sieve_error *err);
void sv_prog_free(sv_prog *p);
void sv_prog_dump(const sv_prog *p, char *buf, size_t cap);

/* Byte b matches instruction i (RANGE or SPARSE)? Returns next or UINT32_MAX. */
static inline uint32_t sv_prog_step(const sv_prog *p, const sv_inst *in, uint8_t b) {
    if (in->op == SV_OP_RANGE)
        return (b >= in->lo && b <= in->hi) ? in->a : UINT32_MAX;
    {
        const sv_brange *r = p->ranges + in->a;
        uint32_t lo = 0, hi = in->b;
        if (hi <= 8) {
            for (uint32_t k = 0; k < hi; k++) {
                if (b < r[k].lo)
                    return UINT32_MAX;
                if (b <= r[k].hi)
                    return r[k].next;
            }
            return UINT32_MAX;
        }
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (b < r[mid].lo)
                hi = mid;
            else if (b > r[mid].hi)
                lo = mid + 1;
            else
                return r[mid].next;
        }
        return UINT32_MAX;
    }
}

/* ------------------------------------------------------------------ */
/* Engines                                                              */
/* ------------------------------------------------------------------ */

#define SV_GAVE_UP (-100)
#define SV_NOT_APPLICABLE (-101)

/* One search request. Assertions use the full text for context. */
typedef struct {
    const uint8_t *text;
    size_t len;
    size_t start, end;
    int anchored;
    int earliest;
} sv_search;

struct sv_prefilter;

/* Sparse set of instruction ids. */
typedef struct {
    uint32_t *dense, *sparse;
    uint32_t len, cap;
} sv_sparse;
int sv_sparse_init(sv_sparse *s, uint32_t cap);
void sv_sparse_free(sv_sparse *s);
static inline int sv_sparse_has(const sv_sparse *s, uint32_t i) {
    uint32_t d = s->sparse[i];
    return d < s->len && s->dense[d] == i;
}
static inline void sv_sparse_add(sv_sparse *s, uint32_t i) {
    s->sparse[i] = s->len;
    s->dense[s->len++] = i;
}

/* Pike VM */
typedef struct {
    const sv_prog *prog;
    sv_sparse set[2];
    size_t *slots[2]; /* per instruction slot tables */
    uint32_t nslots;  /* slots per thread actually tracked */
    void *stack;
    size_t stack_cap;
    size_t *scratch;
    unsigned char *matched; /* set mode */
} sv_pike;

int sv_pike_init(sv_pike *vm, const sv_prog *prog);
void sv_pike_free(sv_pike *vm);
/* slots: nslots entries (even), receives group positions. */
int sv_pike_search(sv_pike *vm, const sv_search *s, const struct sv_prefilter *pre, size_t *slots,
                   uint32_t nslots);
/* Set mode: mark every MATCH id reachable anywhere. Returns count. */
long sv_pike_set(sv_pike *vm, const sv_search *s, unsigned char *matched);

/* Bounded backtracker */
typedef struct {
    const sv_prog *prog;
    uint64_t *visited;
    size_t visited_words;
    void *stack;
    size_t stack_len, stack_cap;
    size_t *slots;
} sv_bt;

#define SV_BT_MAX_BITS (256u * 1024u * 8u)
int sv_bt_init(sv_bt *bt, const sv_prog *prog);
void sv_bt_free(sv_bt *bt);
/* Can the backtracker handle a window of this many bytes? */
int sv_bt_fits(const sv_prog *prog, size_t window);
int sv_bt_search(sv_bt *bt, const sv_search *s, size_t *slots, uint32_t nslots);

/* Lazy DFA */
struct sv_dfa;
typedef struct sv_dfa sv_dfa;
enum { SV_DFA_LEFTMOST_FIRST = 0, SV_DFA_ALL = 1 };
sv_dfa *sv_dfa_new(const sv_prog *prog, int kind, size_t cache_bytes);
void sv_dfa_free(sv_dfa *d);
/* Forward search; *end receives the end of the leftmost-first match. */
int sv_dfa_find_fwd(sv_dfa *d, const sv_search *s, const struct sv_prefilter *pre, size_t *end);
/* Reverse anchored search from s->end down to s->start. *start receives the
 * smallest start position (longest match). */
int sv_dfa_find_rev(sv_dfa *d, const sv_search *s, size_t *start);
/* Statistics for tests: number of cache clears so far. */
size_t sv_dfa_clears(const sv_dfa *d);

/* One-pass DFA */
struct sv_onepass;
typedef struct sv_onepass sv_onepass;
sv_onepass *sv_onepass_build(const sv_prog *prog);
void sv_onepass_free(sv_onepass *op);
/* Anchored search only. slots as for the Pike VM. */
int sv_onepass_search(const sv_onepass *op, const sv_search *s, size_t *slots, uint32_t nslots);

/* ------------------------------------------------------------------ */
/* Literals and prefilters                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *bytes;
    size_t len;
} sv_lit;

typedef struct {
    sv_lit *lits;
    size_t n;
    int exact;    /* every literal is a complete match */
    int infinite; /* no useful finite set */
} sv_litset;

#define SV_LIT_MAX_COUNT 64
#define SV_LIT_MAX_LEN 32

void sv_litset_free(sv_litset *s);
/* Prefix literals: every match starts with one of them. */
int sv_lit_prefixes(const sv_ast *a, sv_litset *out);
/* Suffix literals: every match ends with one of them. */
int sv_lit_suffixes(const sv_ast *a, sv_litset *out);
/* A set of literals at least one of which occurs in every match. */
int sv_lit_required(const sv_ast *a, sv_litset *out);

typedef struct sv_prefilter sv_prefilter;
/* Build a prefilter from a literal set, or NULL if not worthwhile. */
sv_prefilter *sv_prefilter_new(const sv_litset *s);
void sv_prefilter_free(sv_prefilter *p);
/* Find the first position >= at where a match might start (a lower bound
 * that never skips a real candidate), or SIZE_MAX if none before end. */
size_t sv_prefilter_find(const sv_prefilter *p, const uint8_t *text, size_t at, size_t end);
/* Does the prefilter report exact literal occurrences? (Then *mlen gets the
 * length of the literal found.) */
size_t sv_prefilter_find_exact(const sv_prefilter *p, const uint8_t *text, size_t at, size_t end,
                               size_t *mlen);
const char *sv_prefilter_kind(const sv_prefilter *p);
/* Does sv_prefilter_find_exact report real literal occurrences? */
int sv_prefilter_is_exact(const sv_prefilter *p);

/* Byte search helpers. */
const uint8_t *sv_memchr(const uint8_t *s, uint8_t c, size_t n);
const uint8_t *sv_memchr2(const uint8_t *s, uint8_t a, uint8_t b, size_t n);
const uint8_t *sv_memchr3(const uint8_t *s, uint8_t a, uint8_t b, uint8_t c, size_t n);
const uint8_t *sv_memrchr(const uint8_t *s, uint8_t c, size_t n);
const uint8_t *sv_memmem(const uint8_t *h, size_t hn, const uint8_t *n, size_t nn);

/* ------------------------------------------------------------------ */
/* The regex object                                                     */
/* ------------------------------------------------------------------ */

struct sieve_regex {
    char *pattern;
    size_t pattern_len;
    unsigned flags;
    sv_ast *ast; /* simplified */
    uint32_t ngroups;
    char **names;
    sv_prog *prog;
    sv_prog *rprog;
    sv_onepass *onepass;
    sv_prefilter *pre;      /* prefix prefilter */
    sv_prefilter *required; /* required literal prefilter (quick reject) */
    int literal_only;       /* pattern is exactly one literal string */
    int literal_set;        /* every occurrence of a prefix literal is a match */
    uint8_t *literal;
    size_t literal_len;
    int nullable;       /* can match the empty string */
    sieve_cache *cache; /* for the convenience API */
};

struct sieve_cache {
    const sieve_regex *re;
    sv_pike pike;
    sv_bt bt;
    sv_dfa *fwd;
    sv_dfa *rev;
    size_t *slots;
    size_t nslots;
};

/* Engines that tests can force. */
enum {
    SV_ENGINE_AUTO = 0,
    SV_ENGINE_PIKE,
    SV_ENGINE_BACKTRACK,
    SV_ENGINE_DFA,
    SV_ENGINE_ONEPASS,
    SV_ENGINE_COUNT
};
#define SV_INPUT_NO_PREFILTER (1u << 8)

/* Search with a chosen engine. Returns SV_NOT_APPLICABLE when the engine
 * cannot run this regex or input, SV_GAVE_UP when the DFA gave up. */
int sv_search_engine(const sieve_regex *re, sieve_cache *c, const sieve_input *in, int engine,
                     sieve_span *caps, size_t ncaps);

/* One iteration step with a chosen engine (used by the iterator and tests). */
int sv_iter_step(const sieve_regex *re, sieve_cache *c, int engine, const char *text, size_t len,
                 size_t *pos, size_t *last_end, sieve_span *caps, size_t ncaps);

/* Information for tools and tests. */
const sv_prefilter *sv_regex_required(const sieve_regex *re);
/* The prefix prefilter if the regex is just a set of literal strings (every
 * occurrence is a match), else NULL. */
const sv_prefilter *sv_regex_literal_set(const sieve_regex *re);
int sv_regex_has_onepass(const sieve_regex *re);

#endif
