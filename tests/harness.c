/* Helpers shared by the table tests and the fuzzer. */
#include "harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ref.h"

void hbuf_put(hbuf *b, const char *s) {
    size_t n = strlen(s);
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 64;
        char *p;
        while (nc < b->len + n + 1)
            nc *= 2;
        p = (char *)realloc(b->s, nc);
        if (!p)
            abort();
        b->s = p;
        b->cap = nc;
    }
    memcpy(b->s + b->len, s, n + 1);
    b->len += n;
}

void hbuf_free(hbuf *b) {
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}

static void put_span(hbuf *b, size_t s, size_t e) {
    char tmp[64];
    if (s == SIEVE_NOPOS || e == SIEVE_NOPOS)
        snprintf(tmp, sizeof tmp, "[-]");
    else
        snprintf(tmp, sizeof tmp, "[%zu,%zu]", s, e);
    hbuf_put(b, tmp);
}

const char *h_engine_name(int engine) {
    static const char *names[] = {"auto", "pikevm", "backtrack", "dfa", "onepass"};
    return engine >= 0 && engine < SV_ENGINE_COUNT ? names[engine] : "?";
}

/* Iteration step with input flags (copy of the library's rules). */
static int step(const sieve_regex *re, sieve_cache *c, int engine, const char *text, size_t len,
                size_t *pos, size_t *last_end, sieve_span *caps, size_t ncaps, unsigned flags) {
    for (;;) {
        sieve_input in;
        int r;
        if (*pos > len)
            return 0;
        in.text = text;
        in.len = len;
        in.start = *pos;
        in.end = len;
        in.flags = flags;
        if (engine == SV_ENGINE_AUTO && flags == 0)
            r = sieve_search(re, c, &in, caps, ncaps);
        else
            r = sv_search_engine(re, c, &in, engine, caps, ncaps);
        if (r != 1)
            return r;
        if (caps[0].start == caps[0].end) {
            if ((*last_end != SIEVE_NOPOS && caps[0].end == *last_end) ||
                !sv_is_char_boundary((const uint8_t *)text, len, caps[0].start)) {
                *pos = caps[0].start + 1;
                continue;
            }
            *pos = caps[0].end + 1;
        } else {
            *pos = caps[0].end;
        }
        *last_end = caps[0].end;
        return 1;
    }
}

int h_iterate(const sieve_regex *re, sieve_cache *c, int engine, const char *text, size_t len,
              int group0_only, unsigned extra_flags, hbuf *out) {
    size_t ncaps = sieve_capture_count(re), pos = 0, last_end = SIEVE_NOPOS, i;
    sieve_span *caps = (sieve_span *)calloc(ncaps, sizeof *caps);
    int first = 1, r;
    hbuf_put(out, "");
    if (!caps)
        return -1;
    for (;;) {
        r = step(re, c, engine, text, len, &pos, &last_end, caps, ncaps, extra_flags);
        if (r != 1)
            break;
        if (!first)
            hbuf_put(out, " ");
        first = 0;
        for (i = 0; i < (group0_only ? 1 : ncaps); i++)
            put_span(out, caps[i].start, caps[i].end);
    }
    free(caps);
    return r == 0 ? 0 : r;
}

int h_iterate_ref(const sv_ast *ast, uint32_t ngroups, const char *text, size_t len, hbuf *out) {
    size_t nslots = 2 * ((size_t)ngroups + 1), pos = 0, last_end = SIEVE_NOPOS, i;
    size_t *slots = (size_t *)calloc(nslots, sizeof *slots);
    int first = 1, r = 0;
    hbuf_put(out, "");
    if (!slots)
        return -1;
    for (;;) {
        if (pos > len)
            break;
        r = ref_find(ast, ngroups, (const uint8_t *)text, len, pos, slots, nslots);
        if (r != 1)
            break;
        if (slots[0] == slots[1]) {
            if ((last_end != SIEVE_NOPOS && slots[1] == last_end) ||
                !sv_is_char_boundary((const uint8_t *)text, len, slots[0])) {
                pos = slots[0] + 1;
                continue;
            }
            pos = slots[1] + 1;
        } else {
            pos = slots[1];
        }
        last_end = slots[1];
        if (!first)
            hbuf_put(out, " ");
        first = 0;
        for (i = 0; i < nslots; i += 2)
            put_span(out, slots[i], slots[i + 1]);
    }
    free(slots);
    return r < 0 ? r : 0;
}

void h_group0(const char *want, hbuf *out) {
    const char *p = want;
    int at_start = 1;
    hbuf_put(out, "");
    while (*p) {
        if (*p == ' ') {
            hbuf_put(out, " ");
            at_start = 1;
            p++;
            continue;
        }
        if (*p == '[') {
            const char *e = strchr(p, ']');
            if (!e)
                return;
            if (at_start) {
                char tmp[64];
                size_t n = (size_t)(e - p + 1);
                if (n >= sizeof tmp)
                    n = sizeof tmp - 1;
                memcpy(tmp, p, n);
                tmp[n] = '\0';
                hbuf_put(out, tmp);
            }
            at_start = 0;
            p = e + 1;
            continue;
        }
        p++;
    }
}
