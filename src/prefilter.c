/* Prefilters: fast searches for literal text that every match must start
 * with. They only propose candidate positions; an engine confirms them.
 *
 * - one byte: libc memchr
 * - two or three bytes: SWAR (8 bytes at a time in a 64-bit word)
 * - one literal: scan for its rarest byte with memchr, then compare
 * - several literals: an Aho-Corasick automaton with byte classes */
#include "internal.h"

/* ------------------------------------------------------------------ */
/* Byte searches                                                        */
/* ------------------------------------------------------------------ */

#define LO8 0x0101010101010101ull
#define HI8 0x8080808080808080ull

static inline uint64_t load64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static inline uint64_t has_zero(uint64_t v) {
    return (v - LO8) & ~v & HI8;
}

const uint8_t *sv_memchr(const uint8_t *s, uint8_t c, size_t n) {
    return (const uint8_t *)memchr(s, c, n);
}

const uint8_t *sv_memchr2(const uint8_t *s, uint8_t a, uint8_t b, size_t n) {
    const uint8_t *p = s, *end = s + n;
    uint64_t va = LO8 * a, vb = LO8 * b;
    while ((size_t)(end - p) >= 8) {
        uint64_t v = load64(p);
        if (has_zero(v ^ va) | has_zero(v ^ vb))
            break;
        p += 8;
    }
    for (; p < end; p++)
        if (*p == a || *p == b)
            return p;
    return NULL;
}

const uint8_t *sv_memchr3(const uint8_t *s, uint8_t a, uint8_t b, uint8_t c, size_t n) {
    const uint8_t *p = s, *end = s + n;
    uint64_t va = LO8 * a, vb = LO8 * b, vc = LO8 * c;
    for (;;) {
        while ((size_t)(end - p) >= 8) {
            uint64_t v = load64(p);
            if (has_zero(v ^ va) | has_zero(v ^ vb) | has_zero(v ^ vc))
                break;
            p += 8;
        }
        {
            const uint8_t *stop = (size_t)(end - p) >= 8 ? p + 8 : end;
            for (; p < stop; p++)
                if (*p == a || *p == b || *p == c)
                    return p;
        }
        if (p >= end)
            return NULL;
    }
}

const uint8_t *sv_memrchr(const uint8_t *s, uint8_t c, size_t n) {
    while (n > 0) {
        if (s[n - 1] == c)
            return s + n - 1;
        n--;
    }
    return NULL;
}

/* Rough frequency rank of a byte in text and source code (higher is more
 * common). Used to pick which byte of a literal to scan for. */
static int byte_rank(uint8_t b) {
    static const char common[] = "etaoinsrhldcumfpgwybvkxjqz";
    const char *p;
    if (b == ' ')
        return 255;
    if (b >= 'a' && b <= 'z') {
        p = strchr(common, b);
        return 230 - (int)(p - common) * 4;
    }
    if (b >= 'A' && b <= 'Z')
        return 110;
    if (b >= '0' && b <= '9')
        return 120;
    if (b == '\n' || b == '\t' || b == '(' || b == ')' || b == ',' || b == '.' || b == ';' ||
        b == '_' || b == '=' || b == '"' || b == '/' || b == '-' || b == ':' || b == '*' ||
        b == '\'')
        return 140;
    if (b < 0x20 || b == 0x7F)
        return 5;
    if (b >= 0x80)
        return 40;
    return 60;
}

const uint8_t *sv_memmem(const uint8_t *h, size_t hn, const uint8_t *nd, size_t nn) {
    size_t rare = 0, i;
    const uint8_t *p, *end;
    if (nn == 0)
        return h;
    if (nn > hn)
        return NULL;
    for (i = 1; i < nn; i++)
        if (byte_rank(nd[i]) < byte_rank(nd[rare]))
            rare = i;
    p = h + rare;
    end = h + hn - (nn - rare) + 1;
    while (p < end) {
        const uint8_t *q = (const uint8_t *)memchr(p, nd[rare], (size_t)(end - p));
        if (!q)
            return NULL;
        if (memcmp(q - rare, nd, nn) == 0)
            return q - rare;
        p = q + 1;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Aho-Corasick                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t classes[256];
    uint32_t nclasses;
    uint32_t nstates;
    int32_t *trans;   /* nstates * nclasses */
    uint8_t *out;     /* 1 if some literal ends at this state */
    uint32_t *outlen; /* longest literal ending here (with suffixes) */
} ac_t;

static void ac_free(ac_t *a) {
    if (!a)
        return;
    free(a->trans);
    free(a->out);
    free(a->outlen);
    free(a);
}

static ac_t *ac_build(const sv_litset *s) {
    ac_t *a = (ac_t *)calloc(1, sizeof *a);
    uint8_t used[256];
    size_t total = 1, i, j;
    uint32_t *fail = NULL, *queue = NULL;
    uint32_t c, ns, qh = 0, qt = 0;
    if (!a)
        return NULL;
    memset(used, 0, sizeof used);
    for (i = 0; i < s->n; i++) {
        total += s->lits[i].len;
        for (j = 0; j < s->lits[i].len; j++)
            used[s->lits[i].bytes[j]] = 1;
    }
    /* Byte classes: each used byte gets its own class, the rest share 0. */
    c = 1;
    for (i = 0; i < 256; i++)
        a->classes[i] = used[i] ? (uint8_t)c++ : 0;
    a->nclasses = c;
    a->trans = (int32_t *)malloc(total * c * sizeof(int32_t));
    a->out = (uint8_t *)calloc(total, 1);
    a->outlen = (uint32_t *)calloc(total, sizeof(uint32_t));
    fail = (uint32_t *)calloc(total, sizeof(uint32_t));
    queue = (uint32_t *)calloc(total, sizeof(uint32_t));
    if (!a->trans || !a->out || !a->outlen || !fail || !queue)
        goto fail;
    for (i = 0; i < total * c; i++)
        a->trans[i] = -1;
    ns = 1;
    for (i = 0; i < s->n; i++) {
        uint32_t st = 0;
        for (j = 0; j < s->lits[i].len; j++) {
            uint32_t k = a->classes[s->lits[i].bytes[j]];
            int32_t *t = &a->trans[(size_t)st * c + k];
            if (*t < 0)
                *t = (int32_t)ns++;
            st = (uint32_t)*t;
        }
        a->out[st] = 1;
        if (a->outlen[st] < s->lits[i].len)
            a->outlen[st] = (uint32_t)s->lits[i].len;
    }
    a->nstates = ns;
    /* BFS to fill failure transitions (full DFA). */
    for (j = 0; j < c; j++) {
        int32_t *t = &a->trans[j];
        if (*t < 0) {
            *t = 0;
        } else {
            fail[*t] = 0;
            queue[qt++] = (uint32_t)*t;
        }
    }
    while (qh < qt) {
        uint32_t st = queue[qh++];
        uint32_t f = fail[st];
        if (a->out[f])
            a->out[st] = 1;
        if (a->outlen[f] > a->outlen[st])
            a->outlen[st] = a->outlen[f];
        for (j = 0; j < c; j++) {
            int32_t *t = &a->trans[(size_t)st * c + j];
            int32_t ft = a->trans[(size_t)f * c + j];
            if (*t < 0) {
                *t = ft;
            } else {
                fail[*t] = (uint32_t)ft;
                queue[qt++] = (uint32_t)*t;
            }
        }
    }
    /* Encode transitions as row offsets; a negative value marks a state
     * where some literal ends. */
    for (i = 0; i < (size_t)ns * c; i++) {
        int32_t tg = a->trans[i];
        int32_t enc = tg * (int32_t)c;
        a->trans[i] = a->out[tg] ? -enc - 1 : enc;
    }
    free(fail);
    free(queue);
    return a;
fail:
    free(fail);
    free(queue);
    ac_free(a);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Prefilter objects                                                    */
/* ------------------------------------------------------------------ */

enum { PF_BYTE1, PF_BYTE2, PF_BYTE3, PF_MEMMEM, PF_AC };

struct sv_prefilter {
    int kind;
    uint8_t b[3];
    uint8_t *needle;
    size_t nlen;
    size_t maxlen;
    ac_t *ac;
    uint8_t first[3]; /* first bytes for skipping in the AC start state */
    int nfirst;
};

void sv_prefilter_free(sv_prefilter *p) {
    if (!p)
        return;
    free(p->needle);
    ac_free(p->ac);
    free(p);
}

const char *sv_prefilter_kind(const sv_prefilter *p) {
    static const char *names[] = {"memchr", "memchr2", "memchr3", "memmem", "aho-corasick"};
    return p ? names[p->kind] : "none";
}

sv_prefilter *sv_prefilter_new(const sv_litset *s) {
    sv_prefilter *p;
    uint8_t firsts[256];
    int nfirst = 0;
    size_t i, minlen = SIZE_MAX, maxlen = 0;
    if (!s || s->infinite || s->n == 0)
        return NULL;
    memset(firsts, 0, sizeof firsts);
    for (i = 0; i < s->n; i++) {
        if (s->lits[i].len == 0)
            return NULL;
        if (s->lits[i].len < minlen)
            minlen = s->lits[i].len;
        if (s->lits[i].len > maxlen)
            maxlen = s->lits[i].len;
        if (!firsts[s->lits[i].bytes[0]]) {
            firsts[s->lits[i].bytes[0]] = 1;
            nfirst++;
        }
    }
    p = (sv_prefilter *)calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->maxlen = maxlen;
    if (s->n == 1 && s->lits[0].len > 1) {
        p->kind = PF_MEMMEM;
        p->needle = (uint8_t *)malloc(s->lits[0].len);
        if (!p->needle) {
            free(p);
            return NULL;
        }
        memcpy(p->needle, s->lits[0].bytes, s->lits[0].len);
        p->nlen = s->lits[0].len;
        return p;
    }
    if (nfirst <= 3 && (minlen == 1 || nfirst <= 2)) {
        int k = 0;
        /* Scanning for very common bytes costs more than it saves. */
        for (i = 0; i < 256; i++) {
            if (firsts[i] && byte_rank((uint8_t)i) > 200 && minlen == 1) {
                free(p);
                return NULL;
            }
        }
        for (i = 0; i < 256; i++)
            if (firsts[i])
                p->b[k++] = (uint8_t)i;
        p->kind = nfirst == 1 ? PF_BYTE1 : nfirst == 2 ? PF_BYTE2 : PF_BYTE3;
        return p;
    }
    if (minlen == 1) {
        /* Many single-byte alternatives: a scan would be about as slow as
         * the DFA itself. */
        free(p);
        return NULL;
    }
    p->ac = ac_build(s);
    if (!p->ac) {
        free(p);
        return NULL;
    }
    p->kind = PF_AC;
    if (nfirst <= 3) {
        /* Skip ahead with a byte scan only if the first bytes are rare
         * enough for the scan to pay off. */
        int rare = 1;
        for (i = 0; i < 256; i++)
            if (firsts[i] && byte_rank((uint8_t)i) > 150)
                rare = 0;
        for (i = 0; i < 256 && rare; i++)
            if (firsts[i])
                p->first[p->nfirst++] = (uint8_t)i;
    }
    return p;
}

static const uint8_t *find_first(const sv_prefilter *p, const uint8_t *s, size_t n) {
    switch (p->nfirst) {
    case 1:
        return sv_memchr(s, p->first[0], n);
    case 2:
        return sv_memchr2(s, p->first[0], p->first[1], n);
    default:
        return sv_memchr3(s, p->first[0], p->first[1], p->first[2], n);
    }
}

/* Returns the end offset of the first literal occurrence found, or
 * SIZE_MAX; *len receives the longest literal that ends there. */
static size_t ac_find(const sv_prefilter *p, const uint8_t *t, size_t at, size_t end, size_t *len) {
    const ac_t *a = p->ac;
    const int32_t *trans = a->trans;
    const uint8_t *cls = a->classes;
    int32_t off = 0;
    size_t i = at;
    while (i < end) {
        int32_t v;
        if (off == 0 && p->nfirst > 0) {
            const uint8_t *q = find_first(p, t + i, end - i);
            if (!q)
                return SIZE_MAX;
            i = (size_t)(q - t);
        }
        v = trans[off + cls[t[i]]];
        i++;
        if (v < 0) {
            *len = a->outlen[(uint32_t)(-v - 1) / a->nclasses];
            return i;
        }
        off = v;
    }
    return SIZE_MAX;
}

size_t sv_prefilter_find(const sv_prefilter *p, const uint8_t *t, size_t at, size_t end) {
    const uint8_t *q;
    if (at >= end)
        return SIZE_MAX;
    switch (p->kind) {
    case PF_BYTE1:
        q = sv_memchr(t + at, p->b[0], end - at);
        break;
    case PF_BYTE2:
        q = sv_memchr2(t + at, p->b[0], p->b[1], end - at);
        break;
    case PF_BYTE3:
        q = sv_memchr3(t + at, p->b[0], p->b[1], p->b[2], end - at);
        break;
    case PF_MEMMEM:
        q = sv_memmem(t + at, end - at, p->needle, p->nlen);
        break;
    default: {
        size_t len, e = ac_find(p, t, at, end, &len);
        if (e == SIZE_MAX)
            return SIZE_MAX;
        /* Any occurrence ends at or after e, so it starts at or after
         * e - maxlen. */
        return e - at >= p->maxlen ? e - p->maxlen : at;
    }
    }
    return q ? (size_t)(q - t) : SIZE_MAX;
}

int sv_prefilter_is_exact(const sv_prefilter *p) {
    return p->kind == PF_MEMMEM || p->kind == PF_AC || p->maxlen == 1;
}

size_t sv_prefilter_find_exact(const sv_prefilter *p, const uint8_t *t, size_t at, size_t end,
                               size_t *mlen) {
    const uint8_t *q;
    if (at >= end)
        return SIZE_MAX;
    switch (p->kind) {
    case PF_MEMMEM:
        q = sv_memmem(t + at, end - at, p->needle, p->nlen);
        *mlen = p->nlen;
        return q ? (size_t)(q - t) : SIZE_MAX;
    case PF_AC: {
        size_t len, e = ac_find(p, t, at, end, &len);
        if (e == SIZE_MAX)
            return SIZE_MAX;
        *mlen = len;
        return e - len;
    }
    default:
        *mlen = 1;
        return sv_prefilter_find(p, t, at, end);
    }
}
