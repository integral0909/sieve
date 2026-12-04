/* Helpers shared by the table tests and the fuzzer. */
#ifndef SIEVE_TEST_HARNESS_H
#define SIEVE_TEST_HARNESS_H

#include <stddef.h>

#include "../src/internal.h"

typedef struct {
    char *s;
    size_t len, cap;
} hbuf;

void hbuf_put(hbuf *b, const char *s);
void hbuf_free(hbuf *b);

/* Run all-match iteration with one engine and format the result in the
 * table format. Returns 0 on success, SV_NOT_APPLICABLE if the engine does
 * not apply, or another negative value on error. group0_only formats only
 * the whole-match spans. */
int h_iterate(const sieve_regex *re, sieve_cache *c, int engine, const char *text, size_t len,
              int group0_only, unsigned extra_flags, hbuf *out);

/* Same for the reference matcher. Returns -2 if it gave up. */
int h_iterate_ref(const sv_ast *ast, uint32_t ngroups, const char *text, size_t len, hbuf *out);

/* Strip capture groups from a formatted result. */
void h_group0(const char *want, hbuf *out);

const char *h_engine_name(int engine);

#endif
