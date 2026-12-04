/* Glob matching for file paths. */
#include "glob.h"

#include <string.h>

/* Match a bracket class starting at *pp (just after '['). Returns 1 if c is
 * in the class, 0 if not, -1 if the class is malformed (then '[' is taken
 * literally). Advances *pp past the closing ']'. */
static int match_class(const char **pp, const char *pe, char c) {
    const char *p = *pp;
    int neg = 0, found = 0, first = 1;
    if (p < pe && (*p == '!' || *p == '^')) {
        neg = 1;
        p++;
    }
    while (p < pe && (*p != ']' || first)) {
        char lo = *p, hi;
        first = 0;
        if (lo == '\\' && p + 1 < pe)
            lo = *++p;
        p++;
        hi = lo;
        if (p + 1 < pe && *p == '-' && p[1] != ']') {
            hi = p[1];
            if (hi == '\\' && p + 2 < pe) {
                hi = p[2];
                p++;
            }
            p += 2;
        }
        if ((unsigned char)c >= (unsigned char)lo && (unsigned char)c <= (unsigned char)hi)
            found = 1;
    }
    if (p >= pe)
        return -1;
    *pp = p + 1;
    return neg ? !found : found;
}

static int match_from(const char *base, const char *p, const char *pe, const char *s,
                      const char *se) {
    while (p < pe) {
        char c = *p;
        if (c == '*') {
            int seg_start = (p == base || p[-1] == '/');
            if (p + 1 < pe && p[1] == '*' && seg_start && (p + 2 == pe || p[2] == '/')) {
                const char *rest = p + 2, *q;
                if (rest == pe)
                    return 1;
                rest++; /* skip '/' */
                for (q = s;;) {
                    if (match_from(base, rest, pe, q, se))
                        return 1;
                    q = (const char *)memchr(q, '/', (size_t)(se - q));
                    if (!q)
                        return 0;
                    q++;
                }
            }
            while (p < pe && *p == '*')
                p++;
            for (;;) {
                if (match_from(base, p, pe, s, se))
                    return 1;
                if (s >= se || *s == '/')
                    return 0;
                s++;
            }
        }
        if (s >= se)
            return 0;
        if (c == '?') {
            if (*s == '/')
                return 0;
            p++;
            s++;
            continue;
        }
        if (c == '[') {
            const char *q = p + 1;
            int r;
            if (*s == '/')
                return 0;
            r = match_class(&q, pe, *s);
            if (r >= 0) {
                if (!r)
                    return 0;
                p = q;
                s++;
                continue;
            }
        }
        if (c == '\\' && p + 1 < pe) {
            p++;
            c = *p;
        }
        if (c != *s)
            return 0;
        p++;
        s++;
    }
    return s == se;
}

int glob_match(const char *pat, size_t plen, const char *s, size_t slen) {
    return match_from(pat, pat, pat + plen, s, s + slen);
}
