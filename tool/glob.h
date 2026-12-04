/* Glob matching for file paths ('/' separated). */
#ifndef SV_GLOB_H
#define SV_GLOB_H

#include <stddef.h>

/* Match pattern pat against path s.
 *   *     any run of characters except '/'
 *   ?     one character except '/'
 *   [..]  a character class; [!..] or [^..] negates it; ranges allowed
 *   **    as a whole path segment, zero or more segments
 *   \x    the character x
 * Returns 1 on a match. */
int glob_match(const char *pat, size_t plen, const char *s, size_t slen);

#endif
