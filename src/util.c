/* Small shared helpers: arrays, UTF-8, assertions, range sets, errors. */
#include <stdarg.h>
#include <stdio.h>

#include "internal.h"

int sv_reserve(void *pdata, size_t *cap, size_t need, size_t elem) {
    void *old, *nw;
    size_t ncap;
    if (need <= *cap)
        return 0;
    ncap = *cap ? *cap : 8;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2)
            return -1;
        ncap *= 2;
    }
    if (ncap > SIZE_MAX / elem)
        return -1;
    memcpy(&old, pdata, sizeof old);
    nw = realloc(old, ncap * elem);
    if (!nw)
        return -1;
    memcpy(pdata, &nw, sizeof nw);
    *cap = ncap;
    return 0;
}

void *sv_calloc(size_t n, size_t size) {
    if (n == 0 || size == 0)
        return calloc(1, 1);
    return calloc(n, size);
}

char *sv_strndup(const char *s, size_t n) {
    char *d = (char *)malloc(n + 1);
    if (!d)
        return NULL;
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

void sv_set_error(sieve_error *err, int code, size_t offset, const char *fmt, ...) {
    va_list ap;
    if (!err)
        return;
    err->code = code;
    err->offset = offset;
    va_start(ap, fmt);
    vsnprintf(err->message, sizeof err->message, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* UTF-8                                                                */
/* ------------------------------------------------------------------ */

size_t sv_utf8_decode(const uint8_t *s, size_t n, uint32_t *cp) {
    uint8_t b0;
    uint32_t c;
    size_t len, i;
    if (n == 0) {
        *cp = SV_INVALID_CP;
        return 0;
    }
    b0 = s[0];
    if (b0 < 0x80) {
        *cp = b0;
        return 1;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        len = 2;
        c = b0 & 0x1Fu;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        len = 3;
        c = b0 & 0x0Fu;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        len = 4;
        c = b0 & 0x07u;
    } else {
        *cp = SV_INVALID_CP;
        return 1;
    }
    if (n < len) {
        *cp = SV_INVALID_CP;
        return 1;
    }
    for (i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            *cp = SV_INVALID_CP;
            return 1;
        }
        c = (c << 6) | (s[i] & 0x3Fu);
    }
    if ((len == 3 && c < 0x800) || (len == 4 && (c < 0x10000 || c > SV_MAX_CP)) ||
        (c >= 0xD800 && c <= 0xDFFF)) {
        *cp = SV_INVALID_CP;
        return 1;
    }
    *cp = c;
    return len;
}

size_t sv_utf8_decode_last(const uint8_t *s, size_t n, uint32_t *cp) {
    size_t k;
    if (n == 0) {
        *cp = SV_INVALID_CP;
        return 0;
    }
    if (s[n - 1] < 0x80) {
        *cp = s[n - 1];
        return 1;
    }
    for (k = 2; k <= 4 && k <= n; k++) {
        uint32_t c;
        uint8_t b = s[n - k];
        if ((b & 0xC0) == 0x80)
            continue;
        if (sv_utf8_decode(s + n - k, k, &c) == k) {
            *cp = c;
            return k;
        }
        break;
    }
    *cp = SV_INVALID_CP;
    return 1;
}

size_t sv_utf8_encode(uint32_t cp, uint8_t out[4]) {
    if (cp < 0x80) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (uint8_t)(0xC0 | (cp >> 6));
        out[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (uint8_t)(0xE0 | (cp >> 12));
        out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | (cp >> 18));
    out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

int sv_is_char_boundary(const uint8_t *s, size_t n, size_t pos) {
    size_t k;
    if (pos == 0 || pos >= n)
        return 1;
    if ((s[pos] & 0xC0) != 0x80)
        return 1;
    for (k = 1; k <= 3 && k <= pos; k++) {
        uint32_t c;
        size_t l = sv_utf8_decode(s + pos - k, n - (pos - k), &c);
        if (c != SV_INVALID_CP && l > k)
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Assertions                                                           */
/* ------------------------------------------------------------------ */

static int uni_word_before(const uint8_t *t, size_t pos) {
    uint32_t cp;
    if (pos == 0)
        return 0;
    sv_utf8_decode_last(t, pos, &cp);
    return cp != SV_INVALID_CP && sv_unicode_is_word(cp);
}

static int uni_word_after(const uint8_t *t, size_t len, size_t pos) {
    uint32_t cp;
    if (pos >= len)
        return 0;
    sv_utf8_decode(t + pos, len - pos, &cp);
    return cp != SV_INVALID_CP && sv_unicode_is_word(cp);
}

int sv_look_matches(unsigned look, const uint8_t *t, size_t len, size_t pos) {
    switch (look) {
    case SV_LOOK_START_TEXT:
        return pos == 0;
    case SV_LOOK_END_TEXT:
        return pos == len;
    case SV_LOOK_START_LINE:
        return pos == 0 || t[pos - 1] == '\n';
    case SV_LOOK_END_LINE:
        return pos == len || t[pos] == '\n';
    case SV_LOOK_WORD_ASCII:
    case SV_LOOK_NWORD_ASCII: {
        int a = pos > 0 && sv_is_word_byte(t[pos - 1]);
        int b = pos < len && sv_is_word_byte(t[pos]);
        return (look == SV_LOOK_WORD_ASCII) ? (a != b) : (a == b);
    }
    case SV_LOOK_WORD_UNI:
    case SV_LOOK_NWORD_UNI: {
        int a = uni_word_before(t, pos);
        int b = uni_word_after(t, len, pos);
        return (look == SV_LOOK_WORD_UNI) ? (a != b) : (a == b);
    }
    default:
        return 0;
    }
}

unsigned sv_look_reverse(unsigned look) {
    switch (look) {
    case SV_LOOK_START_TEXT:
        return SV_LOOK_END_TEXT;
    case SV_LOOK_END_TEXT:
        return SV_LOOK_START_TEXT;
    case SV_LOOK_START_LINE:
        return SV_LOOK_END_LINE;
    case SV_LOOK_END_LINE:
        return SV_LOOK_START_LINE;
    default:
        return look;
    }
}

/* ------------------------------------------------------------------ */
/* Range sets                                                           */
/* ------------------------------------------------------------------ */

int sv_ranges_add(sv_ranges *s, uint32_t lo, uint32_t hi) {
    if (lo > hi)
        return 0;
    if (s->n == s->cap && sv_reserve(&s->r, &s->cap, s->n + 1, sizeof *s->r))
        return -1;
    s->r[s->n].lo = lo;
    s->r[s->n].hi = hi;
    s->n++;
    return 0;
}

int sv_ranges_add_set(sv_ranges *s, const sv_urange *r, size_t n) {
    size_t i;
    if (sv_reserve(&s->r, &s->cap, s->n + n, sizeof *s->r))
        return -1;
    for (i = 0; i < n; i++)
        s->r[s->n++] = r[i];
    return 0;
}

static int range_cmp(const void *a, const void *b) {
    const sv_urange *x = (const sv_urange *)a, *y = (const sv_urange *)b;
    if (x->lo != y->lo)
        return x->lo < y->lo ? -1 : 1;
    if (x->hi != y->hi)
        return x->hi < y->hi ? -1 : 1;
    return 0;
}

void sv_ranges_canon(sv_ranges *s) {
    size_t i, w = 0;
    if (s->n < 2)
        return;
    qsort(s->r, s->n, sizeof *s->r, range_cmp);
    for (i = 1; i < s->n; i++) {
        if (s->r[i].lo <= s->r[w].hi || s->r[i].lo == s->r[w].hi + 1) {
            if (s->r[i].hi > s->r[w].hi)
                s->r[w].hi = s->r[i].hi;
        } else {
            s->r[++w] = s->r[i];
        }
    }
    s->n = w + 1;
}

int sv_ranges_negate(sv_ranges *s) {
    sv_ranges out = {0};
    uint32_t next = 0;
    size_t i;
    sv_ranges_canon(s);
    for (i = 0; i < s->n; i++) {
        if (s->r[i].lo > next && sv_ranges_add(&out, next, s->r[i].lo - 1))
            goto fail;
        next = s->r[i].hi + 1;
    }
    if (next <= SV_MAX_CP && sv_ranges_add(&out, next, SV_MAX_CP))
        goto fail;
    sv_ranges_free(s);
    *s = out;
    return 0;
fail:
    sv_ranges_free(&out);
    return -1;
}

int sv_ranges_intersect(sv_ranges *s, const sv_ranges *o) {
    sv_ranges out = {0};
    size_t i = 0, j = 0;
    sv_ranges_canon(s);
    while (i < s->n && j < o->n) {
        uint32_t lo = s->r[i].lo > o->r[j].lo ? s->r[i].lo : o->r[j].lo;
        uint32_t hi = s->r[i].hi < o->r[j].hi ? s->r[i].hi : o->r[j].hi;
        if (lo <= hi && sv_ranges_add(&out, lo, hi)) {
            sv_ranges_free(&out);
            return -1;
        }
        if (s->r[i].hi < o->r[j].hi)
            i++;
        else
            j++;
    }
    sv_ranges_free(s);
    *s = out;
    return 0;
}

size_t sv_unicode_fold_lower_bound(uint32_t lo) {
    size_t a = 0, b = sv_ufold_orbit_count;
    while (a < b) {
        size_t m = a + (b - a) / 2;
        if (sv_ufold_orbit[m].cp < lo)
            a = m + 1;
        else
            b = m;
    }
    return a;
}

uint32_t sv_unicode_fold_next(uint32_t cp) {
    size_t i = sv_unicode_fold_lower_bound(cp);
    if (i < sv_ufold_orbit_count && sv_ufold_orbit[i].cp == cp)
        return sv_ufold_orbit[i].next;
    return cp;
}

int sv_ranges_casefold(sv_ranges *s) {
    size_t n = s->n, i;
    for (i = 0; i < n; i++) {
        uint32_t lo = s->r[i].lo, hi = s->r[i].hi;
        size_t k = sv_unicode_fold_lower_bound(lo);
        for (; k < sv_ufold_orbit_count && sv_ufold_orbit[k].cp <= hi; k++) {
            uint32_t c = sv_ufold_orbit[k].next;
            while (c != sv_ufold_orbit[k].cp) {
                if (c < lo || c > hi) {
                    if (sv_ranges_add(s, c, c))
                        return -1;
                }
                c = sv_unicode_fold_next(c);
            }
        }
    }
    sv_ranges_canon(s);
    return 0;
}

int sv_ranges_contains(const sv_ranges *s, uint32_t cp) {
    size_t a = 0, b = s->n;
    while (a < b) {
        size_t m = a + (b - a) / 2;
        if (cp < s->r[m].lo)
            b = m;
        else if (cp > s->r[m].hi)
            a = m + 1;
        else
            return 1;
    }
    return 0;
}

int sv_ranges_copy(sv_ranges *dst, const sv_ranges *src) {
    dst->r = NULL;
    dst->n = dst->cap = 0;
    return sv_ranges_add_set(dst, src->r, src->n);
}

void sv_ranges_free(sv_ranges *s) {
    free(s->r);
    s->r = NULL;
    s->n = s->cap = 0;
}

/* ------------------------------------------------------------------ */
/* Unicode helpers                                                      */
/* ------------------------------------------------------------------ */

static int norm_char(int c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 'a';
    return c;
}

static int is_skip(int c) {
    return c == ' ' || c == '_' || c == '-';
}

static int name_eq(const char *a, size_t alen, const char *b) {
    size_t i = 0;
    const char *p = b;
    for (;;) {
        while (i < alen && is_skip((unsigned char)a[i]))
            i++;
        while (*p && is_skip((unsigned char)*p))
            p++;
        if (i == alen || !*p)
            return i == alen && !*p;
        if (norm_char((unsigned char)a[i]) != norm_char((unsigned char)*p))
            return 0;
        i++;
        p++;
    }
}

const sv_uprop *sv_unicode_lookup(const char *name, size_t len, int *is_script) {
    size_t i;
    *is_script = 0;
    for (i = 0; i < sv_ugc_count; i++) {
        if (name_eq(name, len, sv_ugc[i].name))
            return &sv_ugc[i];
    }
    for (i = 0; i < sv_uscript_count; i++) {
        if (name_eq(name, len, sv_uscript[i].name)) {
            *is_script = 1;
            return &sv_uscript[i];
        }
    }
    return NULL;
}

int sv_unicode_is_word(uint32_t cp) {
    size_t a = 0, b = sv_uperl_word.count;
    if (cp < 0x80)
        return sv_is_word_byte((uint8_t)cp);
    while (a < b) {
        size_t m = a + (b - a) / 2;
        if (cp < sv_uperl_word.ranges[m].lo)
            b = m;
        else if (cp > sv_uperl_word.ranges[m].hi)
            a = m + 1;
        else
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Sparse sets                                                          */
/* ------------------------------------------------------------------ */

int sv_sparse_init(sv_sparse *s, uint32_t cap) {
    s->dense = (uint32_t *)sv_calloc(cap, sizeof(uint32_t));
    s->sparse = (uint32_t *)sv_calloc(cap, sizeof(uint32_t));
    s->len = 0;
    s->cap = cap;
    if (!s->dense || !s->sparse) {
        sv_sparse_free(s);
        return -1;
    }
    return 0;
}

void sv_sparse_free(sv_sparse *s) {
    free(s->dense);
    free(s->sparse);
    s->dense = s->sparse = NULL;
    s->len = s->cap = 0;
}
