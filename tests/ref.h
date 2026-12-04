/* Reference backtracking matcher for tests. */
#ifndef SIEVE_TEST_REF_H
#define SIEVE_TEST_REF_H

#include "../src/internal.h"

/* Leftmost-first match starting the search at byte offset start. Fills
 * nslots slot values. Returns 1 on match, 0 on none, -2 if it gave up. */
int ref_find(const sv_ast *root, uint32_t ngroups, const uint8_t *text, size_t len, size_t start,
             size_t *slots, size_t nslots);

/* Patterns whose results the reference is expected to reproduce exactly:
 * no unbounded repetition of an expression that can match empty. */
int ref_comparable(const sv_ast *a);

#endif
