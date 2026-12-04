/* libFuzzer entry point. Input layout: one flags byte, the pattern up to the
 * first newline, then the haystack. Every engine must agree with the Pike
 * VM, and nothing may crash or leak. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../src/internal.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void check_engines(sieve_regex *re, sieve_cache *c, const char *text, size_t len) {
    size_t ncaps = sieve_capture_count(re), pos = 0, last = SIEVE_NOPOS;
    sieve_span *a = (sieve_span *)calloc(ncaps, sizeof *a);
    sieve_span *b = (sieve_span *)calloc(ncaps, sizeof *b);
    int steps = 0;
    if (!a || !b)
        goto out;
    while (steps++ < 64) {
        size_t p2 = pos, l2 = last, k;
        int ra = sv_iter_step(re, c, SV_ENGINE_AUTO, text, len, &pos, &last, a, ncaps);
        int e;
        for (e = SV_ENGINE_PIKE; e < SV_ENGINE_COUNT; e++) {
            size_t p3 = p2, l3 = l2;
            int rb = sv_iter_step(re, c, e, text, len, &p3, &l3, b, ncaps);
            if (rb == SV_NOT_APPLICABLE)
                continue;
            if (ra != rb)
                abort();
            if (ra == 1) {
                size_t n = e == SV_ENGINE_DFA ? 1 : ncaps;
                for (k = 0; k < n; k++)
                    if (a[k].start != b[k].start || a[k].end != b[k].end)
                        abort();
            }
        }
        if (ra != 1)
            break;
    }
out:
    free(a);
    free(b);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    unsigned flags;
    const uint8_t *nl;
    size_t plen;
    sieve_error err;
    sieve_regex *re;
    if (size < 1)
        return 0;
    flags = data[0] & (SIEVE_CASELESS | SIEVE_MULTILINE | SIEVE_DOTALL | SIEVE_EXTENDED |
                       SIEVE_UNGREEDY | SIEVE_ASCII);
    data++;
    size--;
    nl = (const uint8_t *)memchr(data, '\n', size);
    plen = nl ? (size_t)(nl - data) : size;
    if (plen > 200)
        return 0;
    re = sieve_compile((const char *)data, plen, flags, &err);
    if (!re)
        return 0;
    if (nl) {
        const char *text = (const char *)nl + 1;
        size_t tlen = size - plen - 1;
        sieve_cache *c = sieve_cache_new(re);
        if (c && tlen <= 4096)
            check_engines(re, c, text, tlen);
        sieve_cache_free(c);
        {
            char *out = sieve_replace(re, text, tlen, "<$1>", 4, 0, NULL);
            sieve_string_free(out);
        }
    }
    sieve_free(re);
    return 0;
}
