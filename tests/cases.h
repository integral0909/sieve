/* Shared declarations for the match test table. */
#ifndef SIEVE_TEST_CASES_H
#define SIEVE_TEST_CASES_H

typedef struct {
    const char *pattern;
    unsigned flags;
    const char *text;
    /* All matches found by iteration. Each match is written as its group 0
     * span followed by one span per capture group, "[start,end]" or "[-]"
     * for a group that did not take part. Matches are separated by spaces.
     * "" means no match and "ERR" means the pattern must fail to compile. */
    const char *want;
} sv_tcase;

extern const sv_tcase sv_cases[];
extern const unsigned long sv_ncases;

#endif
