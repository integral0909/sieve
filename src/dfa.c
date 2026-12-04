/* Lazy DFA. States are ordered sets of NFA instructions plus a few bits of
 * look-behind context. They are built on demand while searching and kept
 * in a bounded cache; when the cache is full it is cleared and the search
 * goes on. If the cache is cleared too often, or the regex needs Unicode
 * word boundaries next to non-ASCII bytes, the DFA gives up and the caller
 * falls back to an NFA engine.
 *
 * As in RE2, a match is reported one byte late: the state reached after
 * reading byte i says whether a match ended right before byte i. That lets
 * end-of-match assertions ($, \b) see the next byte. */
#include "internal.h"

#define F_MATCH 1u
#define F_START 2u
#define F_WORD 4u
#define F_NL 8u

#define T_UNKNOWN (-1)
#define T_QUIT (-2)
#define DEAD 0

#define R_GAVE_UP (-4)
#define R_NOMEM (-5)

#define EOI 256u

typedef struct {
    uint32_t off, n;
    uint8_t flags;
    uint8_t is_start;
} dstate;

struct sv_dfa {
    const sv_prog *p;
    int kind;
    size_t limit;
    uint32_t stride;
    SV_VEC(dstate) states;
    SV_VEC(uint32_t) pool;
    int32_t *trans;
    size_t trans_states;
    uint32_t *table;
    size_t table_cap;
    int32_t start[2][4];
    sv_sparse set, kset;
    uint32_t *stack;
    uint32_t *kbuf, *kbuf2;
    unsigned flagmask;
    int uni;
    size_t mem;
    size_t clears_total;
    size_t clears_search;
    size_t pos_at_clear;
    size_t cur_pos;
};

static void dfa_reset(sv_dfa *d) {
    int a, c;
    d->states.len = 0;
    d->pool.len = 0;
    memset(d->table, 0, d->table_cap * sizeof(uint32_t));
    for (a = 0; a < 2; a++)
        for (c = 0; c < 4; c++)
            d->start[a][c] = T_UNKNOWN;
    d->mem = 0;
    {
        /* State 0 is the dead state. */
        dstate dead;
        size_t k;
        dead.off = 0;
        dead.n = 0;
        dead.flags = 0;
        dead.is_start = 0;
        d->states.data[0] = dead;
        d->states.len = 1;
        for (k = 0; k < d->stride; k++)
            d->trans[k] = DEAD;
    }
}

sv_dfa *sv_dfa_new(const sv_prog *prog, int kind, size_t cache_bytes) {
    sv_dfa *d = (sv_dfa *)calloc(1, sizeof *d);
    if (!d)
        return NULL;
    d->p = prog;
    d->kind = kind;
    d->limit = cache_bytes;
    d->stride = prog->nclasses;
    d->uni = (prog->looks & SV_LOOK_UNI_MASK) != 0;
    d->flagmask = F_MATCH;
    if (prog->looks & (SV_LOOK_START_TEXT | SV_LOOK_START_LINE))
        d->flagmask |= F_START;
    if (prog->looks & SV_LOOK_START_LINE)
        d->flagmask |= F_NL;
    if (prog->looks & SV_LOOK_WORD_MASK)
        d->flagmask |= F_WORD;
    d->table_cap = 1024;
    d->table = (uint32_t *)calloc(d->table_cap, sizeof(uint32_t));
    d->trans_states = 64;
    d->trans = (int32_t *)malloc(d->trans_states * d->stride * sizeof(int32_t));
    d->stack = (uint32_t *)sv_calloc(prog->ninsts + 1, sizeof(uint32_t));
    d->kbuf = (uint32_t *)sv_calloc(prog->ninsts + 1, sizeof(uint32_t));
    d->kbuf2 = (uint32_t *)sv_calloc(prog->ninsts + 1, sizeof(uint32_t));
    if (!d->table || !d->trans || !d->stack || !d->kbuf || !d->kbuf2 ||
        sv_sparse_init(&d->set, prog->ninsts) || sv_sparse_init(&d->kset, prog->ninsts) ||
        SV_RESERVE(d->states, 64)) {
        sv_dfa_free(d);
        return NULL;
    }
    dfa_reset(d);
    return d;
}

void sv_dfa_free(sv_dfa *d) {
    if (!d)
        return;
    SV_FREE(d->states);
    SV_FREE(d->pool);
    free(d->trans);
    free(d->table);
    free(d->stack);
    free(d->kbuf);
    free(d->kbuf2);
    sv_sparse_free(&d->set);
    sv_sparse_free(&d->kset);
    free(d);
}

size_t sv_dfa_clears(const sv_dfa *d) {
    return d->clears_total;
}

static int look_ok(unsigned look, unsigned flags, unsigned sym) {
    int pw, nw;
    switch (look) {
    case SV_LOOK_START_TEXT:
        return (flags & F_START) != 0;
    case SV_LOOK_END_TEXT:
        return sym == EOI;
    case SV_LOOK_START_LINE:
        return (flags & (F_START | F_NL)) != 0;
    case SV_LOOK_END_LINE:
        return sym == EOI || sym == '\n';
    default:
        pw = (flags & F_WORD) != 0;
        nw = sym < EOI && sv_is_word_byte((uint8_t)sym);
        if (look == SV_LOOK_WORD_ASCII || look == SV_LOOK_WORD_UNI)
            return pw != nw;
        return pw == nw;
    }
}

/* Compute the closure of kernel[0..n) under context (flags, sym). Returns
 * whether a match was seen; the next kernel (after reading sym, if sym is a
 * byte) goes into out/outn. */
static int closure(sv_dfa *d, const uint32_t *kernel, uint32_t n, unsigned flags, unsigned sym,
                   uint32_t *out, uint32_t *outn) {
    const sv_prog *p = d->p;
    uint32_t i, sp = 0, on = 0;
    int match = 0;
    d->set.len = 0;
    d->kset.len = 0;
    for (i = 0; i < n; i++) {
        d->stack[sp++] = kernel[i];
        while (sp > 0) {
            uint32_t pc = d->stack[--sp];
            for (;;) {
                const sv_inst *in;
                if (sv_sparse_has(&d->set, pc))
                    break;
                sv_sparse_add(&d->set, pc);
                in = &p->insts[pc];
                switch (in->op) {
                case SV_OP_SPLIT:
                    d->stack[sp++] = in->b;
                    pc = in->a;
                    continue;
                case SV_OP_SAVE:
                case SV_OP_NOP:
                    pc = in->a;
                    continue;
                case SV_OP_LOOK:
                    if (!look_ok(in->b, flags, sym))
                        break;
                    pc = in->a;
                    continue;
                case SV_OP_MATCH:
                    match = 1;
                    if (d->kind == SV_DFA_LEFTMOST_FIRST)
                        goto done;
                    break;
                case SV_OP_RANGE:
                case SV_OP_SPARSE:
                    if (sym < EOI) {
                        uint32_t nx = sv_prog_step(p, in, (uint8_t)sym);
                        if (nx != UINT32_MAX && !sv_sparse_has(&d->kset, nx)) {
                            sv_sparse_add(&d->kset, nx);
                            out[on++] = nx;
                        }
                    }
                    break;
                default:
                    break;
                }
                break;
            }
        }
    }
done:
    *outn = on;
    return match;
}

static uint64_t hash_state(unsigned flags, const uint32_t *k, uint32_t n) {
    uint64_t h = 1469598103934665603ull ^ flags;
    uint32_t i;
    for (i = 0; i < n; i++) {
        h ^= k[i];
        h *= 1099511628211ull;
    }
    return h ^ (h >> 29);
}

static int grow_table(sv_dfa *d) {
    size_t ncap = d->table_cap * 2, i;
    uint32_t *nt = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!nt)
        return -1;
    for (i = 1; i < d->states.len; i++) {
        const dstate *s = &d->states.data[i];
        size_t slot = (size_t)hash_state(s->flags, d->pool.data + s->off, s->n) & (ncap - 1);
        while (nt[slot])
            slot = (slot + 1) & (ncap - 1);
        nt[slot] = (uint32_t)i + 1;
    }
    free(d->table);
    d->table = nt;
    d->table_cap = ncap;
    return 0;
}

/* Find or add a state. Returns its id, R_NOMEM, or -3 when the cache is
 * full. */
static int32_t find_or_add(sv_dfa *d, unsigned flags, const uint32_t *k, uint32_t n) {
    uint64_t h = hash_state(flags, k, n);
    size_t slot = (size_t)h & (d->table_cap - 1);
    size_t cost;
    dstate st;
    uint32_t id;
    while (d->table[slot]) {
        const dstate *s = &d->states.data[d->table[slot] - 1];
        if (s->flags == flags && s->n == n &&
            memcmp(d->pool.data + s->off, k, n * sizeof(uint32_t)) == 0)
            return (int32_t)(d->table[slot] - 1);
        slot = (slot + 1) & (d->table_cap - 1);
    }
    cost = sizeof(dstate) + n * sizeof(uint32_t) + d->stride * sizeof(int32_t) + 8;
    if (d->mem + cost > d->limit && d->states.len > 8)
        return -3;
    if (d->states.len >= INT32_MAX / 2)
        return -3;
    if (SV_RESERVE(d->pool, d->pool.len + n) || SV_RESERVE(d->states, d->states.len + 1))
        return R_NOMEM;
    if (d->states.len >= d->trans_states) {
        size_t ns = d->trans_states * 2;
        int32_t *t = (int32_t *)realloc(d->trans, ns * d->stride * sizeof(int32_t));
        if (!t)
            return R_NOMEM;
        d->trans = t;
        d->trans_states = ns;
    }
    if ((d->states.len + 1) * 2 > d->table_cap) {
        if (grow_table(d))
            return R_NOMEM;
        slot = (size_t)h & (d->table_cap - 1);
        while (d->table[slot])
            slot = (slot + 1) & (d->table_cap - 1);
    }
    st.off = (uint32_t)d->pool.len;
    st.n = n;
    st.flags = (uint8_t)flags;
    st.is_start = (uint8_t)(n == 1 && k[0] == d->p->start_unanchored && !(flags & F_MATCH) &&
                            d->p->start_unanchored != d->p->start_anchored);
    if (n)
        memcpy(d->pool.data + d->pool.len, k, n * sizeof(uint32_t));
    d->pool.len += n;
    id = (uint32_t)d->states.len;
    d->states.data[d->states.len++] = st;
    {
        size_t c;
        int32_t *row = d->trans + (size_t)id * d->stride;
        for (c = 0; c < d->stride; c++)
            row[c] = T_UNKNOWN;
    }
    d->table[slot] = id + 1;
    d->mem += cost;
    return (int32_t)id;
}

/* Clear the cache. Returns R_GAVE_UP if the cache is thrashing. */
static int clear_cache(sv_dfa *d) {
    size_t nstates = d->states.len;
    d->clears_total++;
    d->clears_search++;
    if (d->clears_search > 3 && d->cur_pos - d->pos_at_clear < 10 * nstates)
        return R_GAVE_UP;
    d->pos_at_clear = d->cur_pos;
    dfa_reset(d);
    return 0;
}

static int32_t add_or_clear(sv_dfa *d, unsigned flags, const uint32_t *k, uint32_t n,
                            int *cleared) {
    int32_t id = find_or_add(d, flags, k, n);
    if (id == -3) {
        int r = clear_cache(d);
        if (r)
            return r;
        *cleared = 1;
        id = find_or_add(d, flags, k, n);
        if (id == -3)
            return R_NOMEM;
    }
    return id;
}

static unsigned flags_after(const sv_dfa *d, uint8_t b) {
    unsigned f = 0;
    if (sv_is_word_byte(b))
        f |= F_WORD;
    if (b == '\n')
        f |= F_NL;
    return f & d->flagmask;
}

/* Compute the transition from sid on byte b. Returns the next state, or a
 * negative code. */
static int32_t next_state(sv_dfa *d, int32_t sid, uint8_t b) {
    dstate src = d->states.data[sid];
    uint32_t on = 0, cls = d->p->byteclass[b];
    int match, cleared = 0;
    int32_t target;
    unsigned nflags;
    if (d->uni && b >= 0x80) {
        d->trans[(size_t)sid * d->stride + cls] = T_QUIT;
        return T_QUIT;
    }
    /* The source kernel may move if the cache is cleared; copy it. */
    if (src.n)
        memcpy(d->kbuf2, d->pool.data + src.off, src.n * sizeof(uint32_t));
    match = closure(d, d->kbuf2, src.n, src.flags, b, d->kbuf, &on);
    nflags = flags_after(d, b) | (match ? F_MATCH : 0u);
    if (on == 0 && !match) {
        target = DEAD;
    } else {
        target = add_or_clear(d, nflags, d->kbuf, on, &cleared);
        if (target < 0)
            return target;
    }
    if (cleared) {
        /* Re-add the source so the transition can be cached. */
        int c2 = 0;
        int32_t s2 = add_or_clear(d, src.flags, d->kbuf2, src.n, &c2);
        if (s2 < 0)
            return s2;
        if (c2) {
            target = add_or_clear(d, nflags, d->kbuf, on, &c2);
            if (target < 0)
                return target;
        }
        sid = s2;
    }
    d->trans[(size_t)sid * d->stride + cls] = target;
    return target;
}

/* Context index for the byte before the search (or after, in reverse). */
static int ctx_of(const sv_dfa *d, int have, uint8_t b, int *quit) {
    *quit = 0;
    if (!have)
        return 0;
    if (d->uni && b >= 0x80)
        *quit = 1;
    if (b == '\n')
        return 1;
    if (sv_is_word_byte(b))
        return 2;
    return 3;
}

static int32_t start_state(sv_dfa *d, int anchored, int ctx) {
    static const unsigned ctxflags[4] = {F_START, F_NL, F_WORD, 0};
    int32_t sid = d->start[anchored][ctx];
    uint32_t k;
    int cleared = 0;
    if (sid >= 0)
        return sid;
    k = anchored ? d->p->start_anchored : d->p->start_unanchored;
    sid = add_or_clear(d, ctxflags[ctx] & d->flagmask, &k, 1, &cleared);
    if (sid >= 0)
        d->start[anchored][ctx] = sid;
    return sid;
}

/* Does a match end here, given the next symbol? */
static int final_match(sv_dfa *d, int32_t sid, unsigned sym) {
    const dstate *s = &d->states.data[sid];
    uint32_t on;
    if (d->uni && sym < EOI && sym >= 0x80)
        return T_QUIT;
    if (s->n)
        memcpy(d->kbuf2, d->pool.data + s->off, s->n * sizeof(uint32_t));
    return closure(d, d->kbuf2, s->n, s->flags, sym, d->kbuf, &on);
}

static int map_err(int32_t r) {
    if (r == T_QUIT || r == R_GAVE_UP)
        return SV_GAVE_UP;
    return -SIEVE_ERR_NOMEM;
}

int sv_dfa_find_fwd(sv_dfa *d, const sv_search *s, const sv_prefilter *pre, size_t *end) {
    const uint8_t *t = s->text;
    size_t i = s->start, last = SIZE_MAX;
    int quit, ctx;
    int32_t sid;
    int anchored = s->anchored;
    d->clears_search = 0;
    d->pos_at_clear = s->start;
    ctx = ctx_of(d, s->start > 0, s->start > 0 ? t[s->start - 1] : 0, &quit);
    if (quit)
        return SV_GAVE_UP;
    sid = start_state(d, anchored, ctx);
    if (sid < 0)
        return map_err(sid);
    while (i < s->end) {
        int32_t nx;
        if (pre && d->states.data[sid].is_start) {
            size_t p = sv_prefilter_find(pre, t, i, s->end);
            if (p == SIZE_MAX)
                return last != SIZE_MAX ? (*end = last, 1) : 0;
            if (p > i) {
                i = p;
                ctx = ctx_of(d, 1, t[i - 1], &quit);
                if (quit)
                    return SV_GAVE_UP;
                sid = start_state(d, 0, ctx);
                if (sid < 0)
                    return map_err(sid);
            }
        }
        nx = d->trans[(size_t)sid * d->stride + d->p->byteclass[t[i]]];
        if (nx < 0) {
            if (nx == T_QUIT)
                return SV_GAVE_UP;
            d->cur_pos = i;
            nx = next_state(d, sid, t[i]);
            if (nx < 0)
                return map_err(nx);
        }
        sid = nx;
        if (sid == DEAD)
            break;
        if (d->states.data[sid].flags & F_MATCH) {
            last = i;
            if (s->earliest) {
                *end = last;
                return 1;
            }
        }
        i++;
    }
    if (sid != DEAD) {
        int m = final_match(d, sid, s->end < s->len ? t[s->end] : EOI);
        if (m == T_QUIT)
            return SV_GAVE_UP;
        if (m)
            last = s->end;
    }
    if (last == SIZE_MAX)
        return 0;
    *end = last;
    return 1;
}

int sv_dfa_find_rev(sv_dfa *d, const sv_search *s, size_t *start) {
    const uint8_t *t = s->text;
    size_t i = s->end, last = SIZE_MAX;
    int quit, ctx;
    int32_t sid;
    d->clears_search = 0;
    d->pos_at_clear = 0;
    ctx = ctx_of(d, s->end < s->len, s->end < s->len ? t[s->end] : 0, &quit);
    if (quit)
        return SV_GAVE_UP;
    sid = start_state(d, 1, ctx);
    if (sid < 0)
        return map_err(sid);
    while (i > s->start) {
        int32_t nx = d->trans[(size_t)sid * d->stride + d->p->byteclass[t[i - 1]]];
        if (nx < 0) {
            if (nx == T_QUIT)
                return SV_GAVE_UP;
            d->cur_pos = s->end - i;
            nx = next_state(d, sid, t[i - 1]);
            if (nx < 0)
                return map_err(nx);
        }
        sid = nx;
        if (sid == DEAD)
            break;
        if (d->states.data[sid].flags & F_MATCH)
            last = i;
        i--;
    }
    if (sid != DEAD) {
        int m = final_match(d, sid, s->start > 0 ? t[s->start - 1] : EOI);
        if (m == T_QUIT)
            return SV_GAVE_UP;
        if (m)
            last = s->start;
    }
    if (last == SIZE_MAX)
        return 0;
    *start = last;
    return 1;
}
