/*
 * sieve: a regular expression engine with linear-time matching.
 *
 * Ownership rules
 * ---------------
 * - Every object returned by a *_new or *_compile function is owned by the
 *   caller and must be released with the matching *_free function.
 * - Strings returned by sieve_replace are allocated with malloc and must be
 *   released with sieve_string_free (or free from the same C runtime).
 * - The library never keeps pointers to pattern or text buffers after a call
 *   returns, except sieve_iter, which borrows the regex and the text until the
 *   iterator is no longer used.
 *
 * Thread safety
 * -------------
 * A compiled sieve_regex is immutable except for one internal search cache.
 * The convenience functions (sieve_match, sieve_find, sieve_captures, the
 * iterator and sieve_replace) use that internal cache, so a single regex must
 * not be used from two threads at once through them. To search from several
 * threads, give each thread its own sieve_cache from sieve_cache_new and call
 * sieve_search. The regex itself may then be shared freely.
 *
 * Text
 * ----
 * Patterns must be valid UTF-8. Haystacks are arbitrary bytes; invalid UTF-8
 * never matches '.', a class or a literal, but can sit between matches.
 * All positions are byte offsets.
 */
#ifndef SIEVE_H
#define SIEVE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SIEVE_VERSION_MAJOR 0
#define SIEVE_VERSION_MINOR 1
#define SIEVE_VERSION_PATCH 0

/* Compile flags. They set the initial state of the inline flags. */
enum {
    SIEVE_CASELESS = 1u << 0,  /* (?i) Unicode simple case folding */
    SIEVE_MULTILINE = 1u << 1, /* (?m) ^ and $ also match at line breaks */
    SIEVE_DOTALL = 1u << 2,    /* (?s) . also matches \n */
    SIEVE_EXTENDED = 1u << 3,  /* (?x) ignore whitespace and # comments */
    SIEVE_UNGREEDY = 1u << 4,  /* (?U) swap greedy and lazy repetition */
    SIEVE_ASCII = 1u << 5,     /* (?-u) \w \d \s \b are ASCII only */
    SIEVE_LITERAL = 1u << 6    /* the whole pattern is a literal string */
};

/* Error codes. */
enum {
    SIEVE_OK = 0,
    SIEVE_ERR_SYNTAX = 1,      /* malformed pattern */
    SIEVE_ERR_UNSUPPORTED = 2, /* valid elsewhere, but not supported here */
    SIEVE_ERR_TOO_BIG = 3,     /* compiled program exceeds the size limit */
    SIEVE_ERR_NOMEM = 4        /* memory allocation failed */
};

/* Value used in sieve_span for groups that did not take part in a match. */
#define SIEVE_NOPOS ((size_t) - 1)

typedef struct sieve_regex sieve_regex;
typedef struct sieve_cache sieve_cache;
typedef struct sieve_set sieve_set;

/* Byte span [start, end). */
typedef struct {
    size_t start;
    size_t end;
} sieve_span;

/* Error details filled in by sieve_compile and sieve_set_compile. */
typedef struct {
    int code;          /* SIEVE_OK or SIEVE_ERR_* */
    size_t offset;     /* byte offset into the pattern */
    size_t pattern;    /* index of the failing pattern (sets only) */
    char message[160]; /* NUL-terminated description */
} sieve_error;

/* Library version as "major.minor.patch". */
const char *sieve_version(void);

/* Compile a pattern of len bytes. Returns NULL on failure and fills err if
 * err is not NULL. The pattern buffer is not retained. */
sieve_regex *sieve_compile(const char *pattern, size_t len, unsigned flags, sieve_error *err);

/* Release a regex. NULL is ignored. */
void sieve_free(sieve_regex *re);

/* Number of capture groups including group 0 (the whole match). */
size_t sieve_capture_count(const sieve_regex *re);

/* Index of the named group, or -1 if there is none. */
int sieve_capture_index(const sieve_regex *re, const char *name);

/* Name of a group, or NULL if it is unnamed or out of range. The string is
 * owned by the regex. */
const char *sieve_capture_name(const sieve_regex *re, size_t index);

/*
 * Searching. All functions return 1 for a match, 0 for no match and a
 * negative SIEVE_ERR_* code (only -SIEVE_ERR_NOMEM) on failure.
 */

/* Is there a match anywhere in text? */
int sieve_match(sieve_regex *re, const char *text, size_t len);

/* Leftmost-first match in text, stored in *m. */
int sieve_find(sieve_regex *re, const char *text, size_t len, sieve_span *m);

/* Like sieve_find, but the search starts at byte offset start. Look-around
 * assertions (^, \b, ...) still see the bytes before start. */
int sieve_find_at(sieve_regex *re, const char *text, size_t len, size_t start, sieve_span *m);

/* Leftmost-first match starting the search at start, with capture groups.
 * caps must hold ncaps spans; group i goes into caps[i]. Groups beyond ncaps
 * are not reported. Groups that did not match are {SIEVE_NOPOS, SIEVE_NOPOS}. */
int sieve_captures(sieve_regex *re, const char *text, size_t len, size_t start, sieve_span *caps,
                   size_t ncaps);

/* Search input for sieve_search. */
typedef struct {
    const char *text; /* haystack */
    size_t len;       /* haystack length */
    size_t start;     /* first byte offset a match may start at */
    size_t end;       /* matches must end at or before this offset */
    unsigned flags;   /* SIEVE_ANCHORED, SIEVE_EARLIEST */
} sieve_input;

enum {
    SIEVE_ANCHORED = 1u << 0, /* the match must start exactly at start */
    SIEVE_EARLIEST = 1u << 1  /* stop at the first match seen (yes/no use) */
};

/* Create a search cache for re. A cache may be used with only one regex and
 * by one thread at a time. */
sieve_cache *sieve_cache_new(const sieve_regex *re);
void sieve_cache_free(sieve_cache *cache);

/* General search with an explicit cache. caps may be NULL when ncaps is 0.
 * With SIEVE_EARLIEST the reported span is not meaningful; use it only to
 * ask whether a match exists. */
int sieve_search(const sieve_regex *re, sieve_cache *cache, const sieve_input *in, sieve_span *caps,
                 size_t ncaps);

/*
 * Iteration over successive non-overlapping matches.
 * An empty match directly after the previous match is skipped, and the
 * search always moves forward by at least one character after an empty
 * match, so iteration ends.
 */
typedef struct {
    sieve_regex *re;
    const char *text;
    size_t len;
    size_t pos;      /* where the next search starts */
    size_t last_end; /* end of the previous match, or SIEVE_NOPOS */
    int done;
} sieve_iter;

void sieve_iter_init(sieve_iter *it, sieve_regex *re, const char *text, size_t len);

/* Fill caps (ncaps entries, at least 1) with the next match. Returns 1 if a
 * match was found, 0 when finished, negative on error. */
int sieve_iter_next(sieve_iter *it, sieve_span *caps, size_t ncaps);

/*
 * Replace up to limit matches (0 means all) with repl. In repl, $N or ${N}
 * inserts group N, $name or ${name} inserts a named group, and $$ inserts a
 * literal $. A group that did not match inserts nothing. Returns a new
 * NUL-terminated string, or NULL on allocation failure. The length without
 * the terminator is stored in *out_len when out_len is not NULL.
 */
char *sieve_replace(sieve_regex *re, const char *text, size_t len, const char *repl,
                    size_t repl_len, size_t limit, size_t *out_len);
void sieve_string_free(char *s);

/*
 * Regex sets: report which of many patterns match, in one pass.
 */
sieve_set *sieve_set_compile(const char *const *patterns, const size_t *lens, size_t count,
                             unsigned flags, sieve_error *err);
void sieve_set_free(sieve_set *set);
size_t sieve_set_len(const sieve_set *set);

/* matched must hold sieve_set_len(set) bytes; matched[i] is set to 1 if
 * pattern i matches anywhere in text and 0 otherwise. Returns the number of
 * matching patterns, or a negative error code. Not safe to call on one set
 * from several threads at once. */
long sieve_set_matches(sieve_set *set, const char *text, size_t len, unsigned char *matched);

#ifdef __cplusplus
}
#endif

#endif
