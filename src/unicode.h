/* Unicode data tables and helpers. */
#ifndef SIEVE_UNICODE_H
#define SIEVE_UNICODE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t lo, hi;
} sv_urange;

typedef struct {
    const char *name;
    const sv_urange *ranges;
    size_t count;
} sv_uprop;

typedef struct {
    uint32_t cp, next;
} sv_ufold;

extern const char sv_unicode_version[];
extern const sv_uprop sv_ugc[];
extern const size_t sv_ugc_count;
extern const sv_uprop sv_uscript[];
extern const size_t sv_uscript_count;
extern const sv_uprop sv_uperl_word;
extern const sv_uprop sv_uperl_digit;
extern const sv_uprop sv_uperl_space;
extern const sv_ufold sv_ufold_orbit[];
extern const size_t sv_ufold_orbit_count;

/* Look up a general category or script by name. Matching ignores case,
 * spaces, underscores and hyphens. Returns NULL if unknown. */
const sv_uprop *sv_unicode_lookup(const char *name, size_t len, int *is_script);

/* Returns 1 if cp is a Unicode word character (\w with Unicode on). */
int sv_unicode_is_word(uint32_t cp);

/* Next code point in the simple case folding orbit of cp, or cp itself. */
uint32_t sv_unicode_fold_next(uint32_t cp);

/* Index of the first orbit entry with cp >= lo. */
size_t sv_unicode_fold_lower_bound(uint32_t lo);

#endif
