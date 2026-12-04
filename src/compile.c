/* Compiler: AST -> byte-level Thompson NFA program.
 *
 * Unicode classes are turned into UTF-8 byte sequences with the usual range
 * splitting method, inserted into a range trie (which also handles the
 * overlapping ranges that appear when sequences are reversed) and emitted
 * with identical nodes shared. */
#include <stdio.h>

#include "internal.h"

#define NIL UINT32_MAX
#define LEAF (UINT32_MAX - 1)

typedef struct {
    uint32_t start;
    uint32_t head, tail; /* patch list */
} frag;

#define CLASS_CACHE 16

struct trie_s;

typedef struct {
    SV_VEC(sv_inst) insts;
    SV_VEC(sv_brange) ranges;
    int reverse;
    int failed;
    sieve_error *err;
    /* Recently built class tries, reused when a class repeats. */
    struct {
        sv_ranges r;
        struct trie_s *T;
        uint32_t root;
    } cache[CLASS_CACHE];
    int ncache;
} compiler;

static void cfail(compiler *C, int code, const char *msg) {
    if (C->failed)
        return;
    C->failed = 1;
    sv_set_error(C->err, code, 0, "%s", msg);
}

static uint32_t emit(compiler *C, uint8_t op, uint8_t lo, uint8_t hi, uint32_t a, uint32_t b) {
    sv_inst in;
    if (C->failed)
        return NIL;
    if (C->insts.len >= SV_MAX_INSTS) {
        cfail(C, SIEVE_ERR_TOO_BIG,
              "pattern too large: the compiled program exceeds the size limit");
        return NIL;
    }
    in.op = op;
    in.lo = lo;
    in.hi = hi;
    in.a = a;
    in.b = b;
    if (SV_PUSH(C->insts, in)) {
        cfail(C, SIEVE_ERR_NOMEM, "out of memory");
        return NIL;
    }
    return (uint32_t)(C->insts.len - 1);
}

/* Patch list entries: (index << 2) | field. field 0 = inst.a, 1 = inst.b,
 * 2 = ranges[index].next. The field itself holds the next entry. */
static uint32_t *patch_field(compiler *C, uint32_t p) {
    uint32_t idx = p >> 2;
    switch (p & 3) {
    case 0:
        return &C->insts.data[idx].a;
    case 1:
        return &C->insts.data[idx].b;
    default:
        return &C->ranges.data[idx].next;
    }
}

static uint32_t mkpatch(uint32_t idx, uint32_t field) {
    return (idx << 2) | field;
}

static void patch(compiler *C, uint32_t head, uint32_t target) {
    while (head != NIL) {
        uint32_t *f = patch_field(C, head);
        head = *f;
        *f = target;
    }
}

/* Append list b to list a; returns new (head, tail) in *h, *t. */
static void plist_append(compiler *C, uint32_t *h, uint32_t *t, uint32_t bh, uint32_t bt) {
    if (bh == NIL)
        return;
    if (*h == NIL) {
        *h = bh;
        *t = bt;
        return;
    }
    *patch_field(C, *t) = bh;
    *t = bt;
}

static frag single_hole(uint32_t start, uint32_t hole) {
    frag f;
    f.start = start;
    f.head = f.tail = hole;
    return f;
}

static frag fail_frag(void) {
    frag f;
    f.start = NIL;
    f.head = f.tail = NIL;
    return f;
}

static frag c_nop(compiler *C) {
    uint32_t i = emit(C, SV_OP_NOP, 0, 0, NIL, 0);
    if (i == NIL)
        return fail_frag();
    return single_hole(i, mkpatch(i, 0));
}

static frag c_fail(compiler *C) {
    frag f;
    uint32_t i = emit(C, SV_OP_FAIL, 0, 0, 0, 0);
    f.start = i;
    f.head = f.tail = NIL;
    return f;
}

static frag c_byte_range(compiler *C, uint8_t lo, uint8_t hi) {
    uint32_t i = emit(C, SV_OP_RANGE, lo, hi, NIL, 0);
    if (i == NIL)
        return fail_frag();
    return single_hole(i, mkpatch(i, 0));
}

static frag c_cat(compiler *C, frag a, frag b) {
    frag f;
    if (C->failed)
        return fail_frag();
    patch(C, a.head, b.start);
    f.start = a.start;
    f.head = b.head;
    f.tail = b.tail;
    return f;
}

/* ------------------------------------------------------------------ */
/* UTF-8 sequences and the range trie                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t lo[4], hi[4];
    int n;
} utf8_seq;

typedef struct {
    uint8_t lo, hi;
    uint32_t child; /* node index or LEAF */
} trans;

typedef struct {
    SV_VEC(trans) t;
    uint32_t refs;
    uint32_t inst; /* emitted instruction or NIL */
} tnode;

typedef struct trie_s {
    SV_VEC(tnode) nodes;
    int failed;
} trie;

static void trie_free(trie *T) {
    size_t i;
    if (!T)
        return;
    for (i = 0; i < T->nodes.len; i++)
        SV_FREE(T->nodes.data[i].t);
    SV_FREE(T->nodes);
    free(T);
}

static void compiler_free_cache(compiler *C) {
    int i;
    for (i = 0; i < C->ncache; i++) {
        sv_ranges_free(&C->cache[i].r);
        trie_free(C->cache[i].T);
    }
    C->ncache = 0;
}

static int ranges_equal(const sv_ranges *a, const sv_ranges *b) {
    return a->n == b->n && memcmp(a->r, b->r, a->n * sizeof *a->r) == 0;
}

static uint32_t trie_new_node(trie *T) {
    tnode n;
    memset(&n, 0, sizeof n);
    n.refs = 1;
    n.inst = NIL;
    if (SV_PUSH(T->nodes, n)) {
        T->failed = 1;
        return NIL;
    }
    return (uint32_t)(T->nodes.len - 1);
}

static uint32_t trie_clone(trie *T, uint32_t src) {
    uint32_t id = trie_new_node(T);
    size_t i, n;
    if (id == NIL)
        return NIL;
    n = T->nodes.data[src].t.len;
    if (SV_RESERVE(T->nodes.data[id].t, n)) {
        T->failed = 1;
        return NIL;
    }
    for (i = 0; i < n; i++) {
        trans tr = T->nodes.data[src].t.data[i];
        if (tr.child != LEAF)
            T->nodes.data[tr.child].refs++;
        T->nodes.data[id].t.data[i] = tr;
    }
    T->nodes.data[id].t.len = n;
    return id;
}

static void trie_insert(trie *T, uint32_t node, const uint8_t *lo, const uint8_t *hi, int n);

static uint32_t trie_fresh(trie *T, const uint8_t *lo, const uint8_t *hi, int n) {
    uint32_t id;
    if (n == 0)
        return LEAF;
    id = trie_new_node(T);
    if (id != NIL)
        trie_insert(T, id, lo, hi, n);
    return id;
}

static void trie_insert(trie *T, uint32_t node, const uint8_t *lo, const uint8_t *hi, int n) {
    SV_VEC(trans) out = {0};
    size_t i, len;
    int cur = lo[0];
    int rlo = lo[0], rhi = hi[0];
    if (T->failed)
        return;
    len = T->nodes.data[node].t.len;
    /* Fast paths: forward UTF-8 sequences arrive in increasing order, so
     * the new range either follows the last one or equals it. */
    if (len == 0 || T->nodes.data[node].t.data[len - 1].hi < rlo) {
        trans x;
        x.lo = (uint8_t)rlo;
        x.hi = (uint8_t)rhi;
        x.child = trie_fresh(T, lo + 1, hi + 1, n - 1);
        if (T->failed || SV_PUSH(T->nodes.data[node].t, x))
            T->failed = 1;
        return;
    }
    {
        trans last = T->nodes.data[node].t.data[len - 1];
        if (last.lo == rlo && last.hi == rhi) {
            if (n == 1 || last.child == LEAF)
                return;
            if (T->nodes.data[last.child].refs == 1) {
                trie_insert(T, last.child, lo + 1, hi + 1, n - 1);
                return;
            }
        }
    }
    for (i = 0; i < len && !T->failed; i++) {
        trans t = T->nodes.data[node].t.data[i];
        trans x;
        int olo, ohi, uses = 0;
        if (t.lo > rhi && cur <= rhi) {
            x.lo = (uint8_t)cur;
            x.hi = (uint8_t)rhi;
            x.child = trie_fresh(T, lo + 1, hi + 1, n - 1);
            if (SV_PUSH(out, x))
                T->failed = 1;
            cur = rhi + 1;
        }
        if (t.hi < rlo || t.lo > rhi) {
            if (SV_PUSH(out, t))
                T->failed = 1;
            continue;
        }
        if (t.lo < rlo) {
            x.lo = t.lo;
            x.hi = (uint8_t)(rlo - 1);
            x.child = t.child;
            uses++;
            if (SV_PUSH(out, x))
                T->failed = 1;
        }
        olo = t.lo > rlo ? t.lo : rlo;
        ohi = t.hi < rhi ? t.hi : rhi;
        if (cur < olo) {
            x.lo = (uint8_t)cur;
            x.hi = (uint8_t)(olo - 1);
            x.child = trie_fresh(T, lo + 1, hi + 1, n - 1);
            if (SV_PUSH(out, x))
                T->failed = 1;
        }
        x.lo = (uint8_t)olo;
        x.hi = (uint8_t)ohi;
        if (n == 1 || t.child == LEAF) {
            /* Both sequences end here; UTF-8 never makes one sequence a
             * prefix of another, so the child is a leaf on both sides. */
            x.child = t.child;
            uses++;
        } else if (T->nodes.data[t.child].refs == 1 && t.lo >= rlo && t.hi <= rhi) {
            x.child = t.child;
            uses++;
            trie_insert(T, t.child, lo + 1, hi + 1, n - 1);
        } else {
            x.child = trie_clone(T, t.child);
            if (x.child != NIL)
                trie_insert(T, x.child, lo + 1, hi + 1, n - 1);
        }
        if (SV_PUSH(out, x))
            T->failed = 1;
        if (t.hi > rhi) {
            x.lo = (uint8_t)(rhi + 1);
            x.hi = t.hi;
            x.child = t.child;
            uses++;
            if (SV_PUSH(out, x))
                T->failed = 1;
        }
        if (t.child != LEAF && !T->failed) {
            if (uses == 0)
                T->nodes.data[t.child].refs--;
            else
                T->nodes.data[t.child].refs += (uint32_t)(uses - 1);
        }
        cur = ohi + 1;
    }
    if (!T->failed && cur <= rhi) {
        trans x;
        x.lo = (uint8_t)cur;
        x.hi = (uint8_t)rhi;
        x.child = trie_fresh(T, lo + 1, hi + 1, n - 1);
        if (SV_PUSH(out, x))
            T->failed = 1;
    }
    if (T->failed) {
        SV_FREE(out);
        return;
    }
    SV_FREE(T->nodes.data[node].t);
    T->nodes.data[node].t.data = out.data;
    T->nodes.data[node].t.len = out.len;
    T->nodes.data[node].t.cap = out.cap;
}

/* Emit the UTF-8 sequences covering [s, e] (no surrogates inside). */
static int utf8_sequences(uint32_t s0, uint32_t e0, int (*cb)(void *, const utf8_seq *),
                          void *ctx) {
    uint32_t stack[64][2];
    int sp = 0;
    stack[sp][0] = s0;
    stack[sp][1] = e0;
    sp++;
    while (sp > 0) {
        uint32_t s, e;
        sp--;
        s = stack[sp][0];
        e = stack[sp][1];
    again: {
        static const uint32_t maxes[3] = {0x7F, 0x7FF, 0xFFFF};
        int k;
        for (k = 0; k < 3; k++) {
            if (s <= maxes[k] && maxes[k] < e) {
                stack[sp][0] = maxes[k] + 1;
                stack[sp][1] = e;
                sp++;
                e = maxes[k];
                goto again;
            }
        }
    }
        if (e <= 0x7F) {
            utf8_seq q;
            q.n = 1;
            q.lo[0] = (uint8_t)s;
            q.hi[0] = (uint8_t)e;
            if (cb(ctx, &q))
                return -1;
            continue;
        }
        {
            int i;
            for (i = 1; i < 4; i++) {
                uint32_t m = (1u << (6 * i)) - 1;
                if ((s & ~m) != (e & ~m)) {
                    if ((s & m) != 0) {
                        stack[sp][0] = (s | m) + 1;
                        stack[sp][1] = e;
                        sp++;
                        e = s | m;
                        goto again;
                    }
                    if ((e & m) != m) {
                        stack[sp][0] = e & ~m;
                        stack[sp][1] = e;
                        sp++;
                        e = (e & ~m) - 1;
                        goto again;
                    }
                }
            }
        }
        {
            utf8_seq q;
            uint8_t a[4], b[4];
            size_t na = sv_utf8_encode(s, a), k;
            sv_utf8_encode(e, b);
            q.n = (int)na;
            for (k = 0; k < na; k++) {
                q.lo[k] = a[k];
                q.hi[k] = b[k];
            }
            if (cb(ctx, &q))
                return -1;
        }
    }
    return 0;
}

typedef struct {
    trie *T;
    uint32_t root;
    int reverse;
} seq_ctx;

static int seq_insert(void *vctx, const utf8_seq *q) {
    seq_ctx *x = (seq_ctx *)vctx;
    uint8_t lo[4], hi[4];
    int i;
    for (i = 0; i < q->n; i++) {
        int j = x->reverse ? q->n - 1 - i : i;
        lo[i] = q->lo[j];
        hi[i] = q->hi[j];
    }
    trie_insert(x->T, x->root, lo, hi, q->n);
    return x->T->failed ? -1 : 0;
}

/* Hash-consing of emitted trie nodes. */
typedef struct {
    SV_VEC(uint32_t) keys; /* flattened: count, then (lo<<8|hi, child) pairs */
    uint32_t *table;       /* key offset + 1, or 0 */
    uint32_t *insts;
    size_t tcap;
} conser;

static uint64_t hash_key(const uint32_t *k, size_t n) {
    uint64_t h = 1469598103934665603ull;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= k[i];
        h *= 1099511628211ull;
    }
    return h;
}

typedef struct {
    compiler *C;
    trie *T;
    conser cs;
    uint32_t head, tail; /* patch list of leaf transitions */
} emitter;

static uint32_t emit_node(emitter *E, uint32_t node) {
    compiler *C = E->C;
    tnode *nd;
    uint32_t key[1 + 2 * 256];
    size_t nk, i, ntr;
    uint64_t h;
    size_t slot;
    uint32_t inst;
    nd = &E->T->nodes.data[node];
    if (nd->inst != NIL)
        return nd->inst;
    ntr = nd->t.len;
    for (i = 0; i < ntr; i++) {
        uint32_t ch = E->T->nodes.data[node].t.data[i].child;
        if (ch != LEAF && emit_node(E, ch) == NIL)
            return NIL;
    }
    nd = &E->T->nodes.data[node];
    key[0] = (uint32_t)ntr;
    for (i = 0; i < ntr; i++) {
        trans t = nd->t.data[i];
        key[1 + 2 * i] = ((uint32_t)t.lo << 8) | t.hi;
        key[2 + 2 * i] = t.child == LEAF ? LEAF : E->T->nodes.data[t.child].inst;
    }
    nk = 1 + 2 * ntr;
    h = hash_key(key, nk);
    slot = (size_t)(h & (E->cs.tcap - 1));
    while (E->cs.table[slot]) {
        uint32_t off = E->cs.table[slot] - 1;
        if (E->cs.keys.data[off] == key[0] &&
            memcmp(E->cs.keys.data + off, key, nk * sizeof(uint32_t)) == 0) {
            nd->inst = E->cs.insts[slot];
            return nd->inst;
        }
        slot = (slot + 1) & (E->cs.tcap - 1);
    }
    /* Emit. */
    if (ntr == 1) {
        trans t = nd->t.data[0];
        uint32_t next = key[2] == LEAF ? NIL : key[2];
        inst = emit(C, SV_OP_RANGE, t.lo, t.hi, next, 0);
        if (inst == NIL)
            return NIL;
        if (key[2] == LEAF)
            plist_append(C, &E->head, &E->tail, mkpatch(inst, 0), mkpatch(inst, 0));
    } else {
        uint32_t base = (uint32_t)C->ranges.len;
        if (SV_RESERVE(C->ranges, C->ranges.len + ntr)) {
            cfail(C, SIEVE_ERR_NOMEM, "out of memory");
            return NIL;
        }
        for (i = 0; i < ntr; i++) {
            sv_brange br;
            br.lo = nd->t.data[i].lo;
            br.hi = nd->t.data[i].hi;
            br.next = key[2 + 2 * i] == LEAF ? NIL : key[2 + 2 * i];
            C->ranges.data[C->ranges.len++] = br;
            if (key[2 + 2 * i] == LEAF) {
                uint32_t p = mkpatch(base + (uint32_t)i, 2);
                plist_append(C, &E->head, &E->tail, p, p);
            }
        }
        inst = emit(C, SV_OP_SPARSE, 0, 0, base, (uint32_t)ntr);
        if (inst == NIL)
            return NIL;
    }
    nd->inst = inst;
    {
        uint32_t off = (uint32_t)E->cs.keys.len;
        size_t k;
        for (k = 0; k < nk; k++) {
            if (SV_PUSH(E->cs.keys, key[k])) {
                cfail(C, SIEVE_ERR_NOMEM, "out of memory");
                return NIL;
            }
        }
        E->cs.table[slot] = off + 1;
        E->cs.insts[slot] = inst;
    }
    return inst;
}

/* Reverse programs: reverse the edges of the forward class automaton (after
 * merging equal nodes). The result may be nondeterministic, which the NFA
 * engines and the DFA handle; building a deterministic reverse trie can
 * take quadratic time for large classes. */
typedef struct {
    uint32_t from, to;
    uint8_t lo, hi;
    uint32_t patch_at; /* (index << 2) | field of the emitted transition */
} redge;

static int redge_cmp(const void *a, const void *b) {
    const redge *x = (const redge *)a, *y = (const redge *)b;
    if (x->from != y->from)
        return x->from < y->from ? -1 : 1;
    if (x->lo != y->lo)
        return x->lo < y->lo ? -1 : 1;
    return (int)x->hi - (int)y->hi;
}

/* Assign canonical ids bottom-up so equal subtrees share an id. */
static uint32_t canon_node(trie *T, uint32_t node, uint32_t *canon, uint32_t *ncanon,
                           SV_VEC(uint32_t) * keys, uint32_t *table, size_t tcap,
                           uint32_t *table_id) {
    tnode *nd;
    uint32_t key[1 + 2 * 256];
    size_t i, nk, slot;
    if (canon[node] != NIL)
        return canon[node];
    for (i = 0; i < T->nodes.data[node].t.len; i++) {
        uint32_t ch = T->nodes.data[node].t.data[i].child;
        if (ch != LEAF)
            canon_node(T, ch, canon, ncanon, keys, table, tcap, table_id);
    }
    nd = &T->nodes.data[node];
    key[0] = (uint32_t)nd->t.len;
    for (i = 0; i < nd->t.len; i++) {
        key[1 + 2 * i] = ((uint32_t)nd->t.data[i].lo << 8) | nd->t.data[i].hi;
        key[2 + 2 * i] = nd->t.data[i].child == LEAF ? LEAF : canon[nd->t.data[i].child];
    }
    nk = 1 + 2 * nd->t.len;
    slot = (size_t)(hash_key(key, nk) & (tcap - 1));
    while (table[slot]) {
        uint32_t off = table[slot] - 1;
        if (keys->data[off] == key[0] &&
            memcmp(keys->data + off, key, nk * sizeof(uint32_t)) == 0) {
            canon[node] = table_id[slot];
            return canon[node];
        }
        slot = (slot + 1) & (tcap - 1);
    }
    table[slot] = (uint32_t)keys->len + 1;
    for (i = 0; i < nk; i++)
        if (SV_PUSH(*keys, key[i]))
            T->failed = 1;
    table_id[slot] = (*ncanon)++;
    canon[node] = table_id[slot];
    return canon[node];
}

static frag emit_reverse(compiler *C, trie *T, uint32_t root) {
    frag f = fail_frag();
    size_t nn = T->nodes.len, tcap = 64, i, j;
    uint32_t *canon = (uint32_t *)malloc(nn * sizeof(uint32_t));
    uint32_t *table, *table_id, *entry = NULL, *rep = NULL;
    uint8_t *done = NULL;
    SV_VEC(uint32_t) keys = {0};
    SV_VEC(redge) edges = {0};
    uint32_t ncanon = 0, leafid, rootid;
    while (tcap < nn * 2)
        tcap *= 2;
    table = (uint32_t *)sv_calloc(tcap, sizeof(uint32_t));
    table_id = (uint32_t *)sv_calloc(tcap, sizeof(uint32_t));
    if (!canon || !table || !table_id) {
        cfail(C, SIEVE_ERR_NOMEM, "out of memory");
        goto out;
    }
    for (i = 0; i < nn; i++)
        canon[i] = NIL;
    rootid = canon_node(T, root, canon, &ncanon, (void *)&keys, table, tcap, table_id);
    leafid = ncanon;
    rep = (uint32_t *)malloc((ncanon + 1) * sizeof(uint32_t));
    done = (uint8_t *)sv_calloc(ncanon + 1, 1);
    entry = (uint32_t *)malloc((ncanon + 1) * sizeof(uint32_t));
    if (T->failed || !rep || !done || !entry) {
        cfail(C, SIEVE_ERR_NOMEM, "out of memory");
        goto out;
    }
    for (i = 0; i < nn; i++)
        if (canon[i] != NIL)
            rep[canon[i]] = (uint32_t)i;
    /* Reverse every edge of every canonical node once. */
    for (i = 0; i < ncanon; i++) {
        const tnode *nd = &T->nodes.data[rep[i]];
        for (j = 0; j < nd->t.len; j++) {
            redge e;
            e.from = nd->t.data[j].child == LEAF ? leafid : canon[nd->t.data[j].child];
            e.to = (uint32_t)i;
            e.lo = nd->t.data[j].lo;
            e.hi = nd->t.data[j].hi;
            e.patch_at = NIL;
            if (SV_PUSH(edges, e)) {
                cfail(C, SIEVE_ERR_NOMEM, "out of memory");
                goto out;
            }
        }
    }
    qsort(edges.data, edges.len, sizeof *edges.data, redge_cmp);
    for (i = 0; i <= ncanon; i++)
        entry[i] = NIL;
    /* Emit each reverse node: its edges split into groups of disjoint
     * ranges; each group is one RANGE or SPARSE, joined by SPLITs. */
    for (i = 0; i < edges.len;) {
        uint32_t from = edges.data[i].from;
        size_t end = i, k;
        uint32_t groups[64];
        int ng = 0, g;
        while (end < edges.len && edges.data[end].from == from)
            end++;
        {
            uint8_t used[256];
            size_t remaining = end - i;
            uint8_t *taken = (uint8_t *)sv_calloc(end - i, 1);
            if (!taken) {
                cfail(C, SIEVE_ERR_NOMEM, "out of memory");
                goto out;
            }
            while (remaining > 0 && !C->failed) {
                uint32_t base = (uint32_t)C->ranges.len, cnt = 0, inst;
                int last_hi = -1;
                memset(used, 0, sizeof used);
                for (k = i; k < end; k++) {
                    redge *e = &edges.data[k];
                    sv_brange br;
                    if (taken[k - i] || (int)e->lo <= last_hi)
                        continue;
                    br.lo = e->lo;
                    br.hi = e->hi;
                    br.next = NIL;
                    if (SV_PUSH(C->ranges, br)) {
                        cfail(C, SIEVE_ERR_NOMEM, "out of memory");
                        break;
                    }
                    e->patch_at = mkpatch(base + cnt, 2);
                    cnt++;
                    last_hi = e->hi;
                    taken[k - i] = 1;
                    remaining--;
                }
                inst = emit(C, SV_OP_SPARSE, 0, 0, base, cnt);
                if (inst == NIL)
                    break;
                if (ng < 64) {
                    groups[ng++] = inst;
                } else {
                    /* Chain overflow groups behind the last split. */
                    uint32_t s2 = emit(C, SV_OP_SPLIT, 0, 0, groups[63], inst);
                    groups[63] = s2;
                }
            }
            free(taken);
            if (C->failed)
                goto out;
        }
        /* SPLIT chain over the groups. */
        {
            uint32_t head = groups[ng - 1];
            for (g = ng - 2; g >= 0; g--) {
                uint32_t sp = emit(C, SV_OP_SPLIT, 0, 0, groups[g], head);
                if (sp == NIL)
                    goto out;
                head = sp;
            }
            entry[from] = head;
        }
        i = end;
    }
    /* Patch edge targets. */
    f.head = f.tail = NIL;
    for (i = 0; i < edges.len; i++) {
        redge *e = &edges.data[i];
        if (e->to == rootid) {
            C->ranges.data[e->patch_at >> 2].next = NIL;
            plist_append(C, &f.head, &f.tail, e->patch_at, e->patch_at);
        } else {
            C->ranges.data[e->patch_at >> 2].next = entry[e->to];
        }
    }
    f.start = entry[leafid];
out:
    free(canon);
    free(table);
    free(table_id);
    free(entry);
    free(rep);
    free(done);
    SV_FREE(keys);
    SV_FREE(edges);
    return f;
}

static frag c_class(compiler *C, const sv_ranges *cls) {
    sv_ranges r = {0};
    size_t i;
    int ascii = 1;
    frag f = fail_frag();
    /* Drop surrogates, which UTF-8 cannot encode. */
    for (i = 0; i < cls->n; i++) {
        uint32_t lo = cls->r[i].lo, hi = cls->r[i].hi;
        int rc = 0;
        if (hi < 0xD800 || lo > 0xDFFF) {
            rc = sv_ranges_add(&r, lo, hi);
        } else {
            if (lo < 0xD800)
                rc = sv_ranges_add(&r, lo, 0xD7FF);
            if (!rc && hi > 0xDFFF)
                rc = sv_ranges_add(&r, 0xE000, hi);
        }
        if (rc) {
            sv_ranges_free(&r);
            cfail(C, SIEVE_ERR_NOMEM, "out of memory");
            return f;
        }
    }
    if (r.n == 0) {
        sv_ranges_free(&r);
        return c_fail(C);
    }
    for (i = 0; i < r.n; i++)
        if (r.r[i].hi > 0x7F)
            ascii = 0;
    if (ascii) {
        if (r.n == 1) {
            f = c_byte_range(C, (uint8_t)r.r[0].lo, (uint8_t)r.r[0].hi);
        } else {
            uint32_t base = (uint32_t)C->ranges.len, inst;
            f.head = f.tail = NIL;
            if (SV_RESERVE(C->ranges, C->ranges.len + r.n)) {
                cfail(C, SIEVE_ERR_NOMEM, "out of memory");
            } else {
                for (i = 0; i < r.n; i++) {
                    sv_brange br;
                    uint32_t p = mkpatch(base + (uint32_t)i, 2);
                    br.lo = (uint8_t)r.r[i].lo;
                    br.hi = (uint8_t)r.r[i].hi;
                    br.next = NIL;
                    C->ranges.data[C->ranges.len++] = br;
                    plist_append(C, &f.head, &f.tail, p, p);
                }
                inst = emit(C, SV_OP_SPARSE, 0, 0, base, (uint32_t)r.n);
                f.start = inst;
            }
        }
        sv_ranges_free(&r);
        return f;
    }
    {
        trie *T = NULL;
        uint32_t root = NIL;
        emitter E;
        int k, cached = 0;
        memset(&E, 0, sizeof E);
        for (k = 0; k < C->ncache; k++) {
            if (ranges_equal(&C->cache[k].r, &r)) {
                T = C->cache[k].T;
                root = C->cache[k].root;
                cached = 1;
                break;
            }
        }
        if (!T) {
            seq_ctx sx;
            T = (trie *)calloc(1, sizeof *T);
            if (!T) {
                cfail(C, SIEVE_ERR_NOMEM, "out of memory");
                sv_ranges_free(&r);
                return f;
            }
            sx.T = T;
            sx.reverse = 0;
            sx.root = trie_new_node(T);
            if (sx.root != NIL) {
                for (i = 0; i < r.n && !T->failed; i++)
                    utf8_sequences(r.r[i].lo, r.r[i].hi, seq_insert, &sx);
            }
            root = sx.root;
            if (T->failed || root == NIL) {
                cfail(C, SIEVE_ERR_NOMEM, "out of memory");
                trie_free(T);
                sv_ranges_free(&r);
                return f;
            }
        }
        if (C->reverse) {
            f = emit_reverse(C, T, root);
            goto emitted;
        }
        for (i = 0; i < T->nodes.len; i++)
            T->nodes.data[i].inst = NIL;
        E.C = C;
        E.T = T;
        E.head = E.tail = NIL;
        E.cs.tcap = 64;
        while (E.cs.tcap < T->nodes.len * 2)
            E.cs.tcap *= 2;
        E.cs.table = (uint32_t *)sv_calloc(E.cs.tcap, sizeof(uint32_t));
        E.cs.insts = (uint32_t *)sv_calloc(E.cs.tcap, sizeof(uint32_t));
        if (!E.cs.table || !E.cs.insts) {
            cfail(C, SIEVE_ERR_NOMEM, "out of memory");
        } else {
            uint32_t start = emit_node(&E, root);
            if (start != NIL) {
                f.start = start;
                f.head = E.head;
                f.tail = E.tail;
            }
        }
        free(E.cs.table);
        free(E.cs.insts);
        SV_FREE(E.cs.keys);
    emitted:
        if (!cached) {
            if (C->ncache < CLASS_CACHE) {
                C->cache[C->ncache].r = r;
                C->cache[C->ncache].T = T;
                C->cache[C->ncache].root = root;
                C->ncache++;
                return f;
            }
            trie_free(T);
        }
    }
    sv_ranges_free(&r);
    return f;
}

/* ------------------------------------------------------------------ */
/* AST compilation                                                      */
/* ------------------------------------------------------------------ */

static frag c_node(compiler *C, const sv_ast *a);

static frag c_literal(compiler *C, uint32_t cp) {
    uint8_t buf[4];
    size_t n = sv_utf8_encode(cp, buf), i;
    frag f = fail_frag();
    for (i = 0; i < n; i++) {
        uint8_t b = C->reverse ? buf[n - 1 - i] : buf[i];
        frag x = c_byte_range(C, b, b);
        f = (i == 0) ? x : c_cat(C, f, x);
    }
    return f;
}

static frag c_split(compiler *C, frag x, int greedy, int loop) {
    /* x? (loop == 0) or x* (loop == 1). */
    frag f;
    uint32_t s;
    if (C->failed)
        return fail_frag();
    if (greedy) {
        s = emit(C, SV_OP_SPLIT, 0, 0, x.start, NIL);
        if (s == NIL)
            return fail_frag();
        f.start = s;
        f.head = f.tail = mkpatch(s, 1);
    } else {
        s = emit(C, SV_OP_SPLIT, 0, 0, NIL, x.start);
        if (s == NIL)
            return fail_frag();
        f.start = s;
        f.head = f.tail = mkpatch(s, 0);
    }
    if (loop)
        patch(C, x.head, s);
    else
        plist_append(C, &f.head, &f.tail, x.head, x.tail);
    return f;
}

static frag c_repeat(compiler *C, const sv_ast *a) {
    const sv_ast *sub = a->subs[0];
    frag f = fail_frag();
    uint32_t i;
    int have = 0;
    if (a->min == 0 && a->max == SV_REPEAT_INF)
        return c_split(C, c_node(C, sub), a->greedy, 1);
    if (a->min == 0 && a->max == 1)
        return c_split(C, c_node(C, sub), a->greedy, 0);
    /* Mandatory copies. For {n,}, the last copy becomes x+. */
    for (i = 0; i < a->min && !C->failed; i++) {
        frag x = c_node(C, sub);
        if (a->max == SV_REPEAT_INF && i + 1 == a->min) {
            uint32_t s;
            if (C->failed)
                return fail_frag();
            if (a->greedy)
                s = emit(C, SV_OP_SPLIT, 0, 0, x.start, NIL);
            else
                s = emit(C, SV_OP_SPLIT, 0, 0, NIL, x.start);
            if (s == NIL)
                return fail_frag();
            patch(C, x.head, s);
            x.head = x.tail = mkpatch(s, a->greedy ? 1 : 0);
        }
        f = have ? c_cat(C, f, x) : x;
        have = 1;
    }
    if (a->max != SV_REPEAT_INF && a->max > a->min) {
        /* Nested optional copies: (x(x(x)?)?)? */
        uint32_t extra = a->max - a->min;
        frag tailf = fail_frag();
        int have_tail = 0;
        for (i = 0; i < extra && !C->failed; i++) {
            frag x = c_node(C, sub);
            frag opt;
            if (have_tail)
                x = c_cat(C, x, tailf);
            opt = c_split(C, x, a->greedy, 0);
            tailf = opt;
            have_tail = 1;
        }
        f = have ? c_cat(C, f, tailf) : tailf;
        have = 1;
    }
    if (!have)
        return c_nop(C);
    return f;
}

static frag c_node(compiler *C, const sv_ast *a) {
    size_t i;
    if (C->failed)
        return fail_frag();
    switch (a->kind) {
    case SV_AST_EMPTY:
        return c_nop(C);
    case SV_AST_LITERAL:
        return c_literal(C, a->cp);
    case SV_AST_CLASS:
        return c_class(C, &a->cls);
    case SV_AST_LOOK: {
        unsigned look = C->reverse ? sv_look_reverse(a->look) : a->look;
        uint32_t in = emit(C, SV_OP_LOOK, 0, 0, NIL, look);
        if (in == NIL)
            return fail_frag();
        return single_hole(in, mkpatch(in, 0));
    }
    case SV_AST_REPEAT:
        return c_repeat(C, a);
    case SV_AST_GROUP: {
        frag x, s0, s1;
        uint32_t i0, i1;
        if (C->reverse)
            return c_node(C, a->subs[0]);
        i0 = emit(C, SV_OP_SAVE, 0, 0, NIL, 2 * a->cap);
        if (i0 == NIL)
            return fail_frag();
        s0 = single_hole(i0, mkpatch(i0, 0));
        x = c_node(C, a->subs[0]);
        i1 = emit(C, SV_OP_SAVE, 0, 0, NIL, 2 * a->cap + 1);
        if (i1 == NIL)
            return fail_frag();
        s1 = single_hole(i1, mkpatch(i1, 0));
        return c_cat(C, c_cat(C, s0, x), s1);
    }
    case SV_AST_CONCAT: {
        frag f = fail_frag();
        for (i = 0; i < a->nsubs; i++) {
            size_t k = C->reverse ? a->nsubs - 1 - i : i;
            frag x = c_node(C, a->subs[k]);
            f = i == 0 ? x : c_cat(C, f, x);
        }
        return f;
    }
    case SV_AST_ALT: {
        /* SPLIT(x1, SPLIT(x2, ... xn)) */
        frag f = fail_frag();
        uint32_t prev = NIL;
        for (i = 0; i < a->nsubs; i++) {
            frag x = c_node(C, a->subs[i]);
            if (C->failed)
                return fail_frag();
            if (i + 1 < a->nsubs) {
                uint32_t s = emit(C, SV_OP_SPLIT, 0, 0, x.start, NIL);
                if (s == NIL)
                    return fail_frag();
                if (prev == NIL)
                    f.start = s;
                else
                    C->insts.data[prev].b = s;
                prev = s;
            } else {
                if (prev == NIL)
                    f.start = x.start;
                else
                    C->insts.data[prev].b = x.start;
            }
            if (i == 0) {
                f.head = x.head;
                f.tail = x.tail;
            } else {
                plist_append(C, &f.head, &f.tail, x.head, x.tail);
            }
        }
        return f;
    }
    }
    return fail_frag();
}

/* ------------------------------------------------------------------ */
/* Finishing                                                            */
/* ------------------------------------------------------------------ */

static uint32_t resolve(const sv_inst *in, uint32_t t) {
    int guard = 0;
    while (t != NIL && in[t].op == SV_OP_NOP && guard++ < 1000000)
        t = in[t].a;
    return t;
}

static void compute_byteclasses(sv_prog *p) {
    uint8_t mark[257];
    uint32_t i, cls = 0;
    memset(mark, 0, sizeof mark);
    for (i = 0; i < p->ninsts; i++) {
        const sv_inst *in = &p->insts[i];
        if (in->op == SV_OP_RANGE) {
            mark[in->lo] = 1;
            mark[in->hi + 1] = 1;
        } else if (in->op == SV_OP_SPARSE) {
            uint32_t k;
            for (k = 0; k < in->b; k++) {
                mark[p->ranges[in->a + k].lo] = 1;
                mark[p->ranges[in->a + k].hi + 1] = 1;
            }
        }
    }
    if (p->looks & (SV_LOOK_START_LINE | SV_LOOK_END_LINE)) {
        mark['\n'] = 1;
        mark['\n' + 1] = 1;
    }
    if (p->looks & SV_LOOK_WORD_MASK) {
        mark['0'] = mark['9' + 1] = 1;
        mark['A'] = mark['Z' + 1] = 1;
        mark['_'] = mark['_' + 1] = 1;
        mark['a'] = mark['z' + 1] = 1;
    }
    if (p->looks & SV_LOOK_UNI_MASK)
        mark[0x80] = 1;
    for (i = 0; i < 256; i++) {
        if (i > 0 && mark[i])
            cls++;
        p->byteclass[i] = (uint8_t)cls;
    }
    p->nclasses = cls + 1;
}

static sv_prog *finish(compiler *C, uint32_t start_anchored, int unanchored_loop,
                       sieve_error *err) {
    sv_prog *p;
    uint32_t i;
    compiler_free_cache(C);
    if (!C->failed && unanchored_loop) {
        uint32_t s = emit(C, SV_OP_SPLIT, 0, 0, start_anchored, NIL);
        uint32_t any = emit(C, SV_OP_RANGE, 0, 255, s, 0);
        if (s != NIL && any != NIL)
            C->insts.data[s].b = any;
    }
    if (C->failed) {
        SV_FREE(C->insts);
        SV_FREE(C->ranges);
        return NULL;
    }
    p = (sv_prog *)calloc(1, sizeof *p);
    if (!p) {
        SV_FREE(C->insts);
        SV_FREE(C->ranges);
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        return NULL;
    }
    p->insts = C->insts.data;
    p->ninsts = (uint32_t)C->insts.len;
    p->ranges = C->ranges.data;
    p->nranges = (uint32_t)C->ranges.len;
    /* Bypass NOPs. */
    for (i = 0; i < p->ninsts; i++) {
        sv_inst *in = &p->insts[i];
        switch (in->op) {
        case SV_OP_RANGE:
        case SV_OP_SAVE:
        case SV_OP_LOOK:
        case SV_OP_NOP:
            in->a = resolve(p->insts, in->a);
            break;
        case SV_OP_SPLIT:
            in->a = resolve(p->insts, in->a);
            in->b = resolve(p->insts, in->b);
            break;
        default:
            break;
        }
        if (in->op == SV_OP_LOOK)
            p->looks |= in->b;
    }
    for (i = 0; i < p->nranges; i++)
        p->ranges[i].next = resolve(p->insts, p->ranges[i].next);
    p->start_anchored = resolve(p->insts, start_anchored);
    p->start_unanchored = unanchored_loop ? p->ninsts - 2 : p->start_anchored;
    compute_byteclasses(p);
    return p;
}

sv_prog *sv_compile(const sv_ast *root, uint32_t ngroups, int reverse, sieve_error *err) {
    compiler C;
    frag f;
    uint32_t m;
    sv_prog *p;
    memset(&C, 0, sizeof C);
    C.reverse = reverse;
    C.err = err;
    f = c_node(&C, root);
    if (!reverse && !C.failed) {
        uint32_t s0 = emit(&C, SV_OP_SAVE, 0, 0, f.start, 0);
        uint32_t s1 = emit(&C, SV_OP_SAVE, 0, 0, NIL, 1);
        if (s0 != NIL && s1 != NIL) {
            patch(&C, f.head, s1);
            f.start = s0;
            f.head = f.tail = mkpatch(s1, 0);
        }
    }
    m = emit(&C, SV_OP_MATCH, 0, 0, 0, 0);
    if (!C.failed)
        patch(&C, f.head, m);
    p = finish(&C, f.start, !reverse, err);
    if (!p)
        return NULL;
    p->reverse = reverse;
    p->nslots = 2 * (ngroups + 1);
    p->npatterns = 1;
    p->anchored_start = !reverse && sv_ast_anchored_start(root);
    return p;
}

sv_prog *sv_compile_set(sv_ast *const *roots, size_t n, sieve_error *err) {
    compiler C;
    uint32_t start = NIL, prev = NIL;
    size_t i;
    sv_prog *p;
    memset(&C, 0, sizeof C);
    C.err = err;
    for (i = 0; i < n && !C.failed; i++) {
        frag f = c_node(&C, roots[i]);
        uint32_t m = emit(&C, SV_OP_MATCH, 0, 0, (uint32_t)i, 0);
        if (C.failed)
            break;
        patch(&C, f.head, m);
        if (i + 1 < n) {
            uint32_t s = emit(&C, SV_OP_SPLIT, 0, 0, f.start, NIL);
            if (s == NIL)
                break;
            if (prev == NIL)
                start = s;
            else
                C.insts.data[prev].b = s;
            prev = s;
        } else {
            if (prev == NIL)
                start = f.start;
            else
                C.insts.data[prev].b = f.start;
        }
    }
    p = finish(&C, start, 1, err);
    if (!p)
        return NULL;
    p->nslots = 2;
    p->npatterns = (uint32_t)n;
    return p;
}

void sv_prog_free(sv_prog *p) {
    if (!p)
        return;
    free(p->insts);
    free(p->ranges);
    free(p);
}

void sv_prog_dump(const sv_prog *p, char *buf, size_t cap) {
    size_t len = 0;
    uint32_t i;
    if (cap)
        buf[0] = '\0';
    for (i = 0; i < p->ninsts && len + 1 < cap; i++) {
        const sv_inst *in = &p->insts[i];
        int w = 0;
        switch (in->op) {
        case SV_OP_MATCH:
            w = snprintf(buf + len, cap - len, "%u: match %u\n", i, in->a);
            break;
        case SV_OP_RANGE:
            w = snprintf(buf + len, cap - len, "%u: %02x-%02x -> %u\n", i, in->lo, in->hi, in->a);
            break;
        case SV_OP_SPARSE: {
            uint32_t k;
            w = snprintf(buf + len, cap - len, "%u: sparse", i);
            for (k = 0; k < in->b && w >= 0 && len + (size_t)w < cap; k++) {
                const sv_brange *r = &p->ranges[in->a + k];
                int w2 = snprintf(buf + len + (size_t)w, cap - len - (size_t)w, " %02x-%02x->%u",
                                  r->lo, r->hi, r->next);
                if (w2 < 0)
                    break;
                w += w2;
            }
            if (w >= 0 && len + (size_t)w + 1 < cap) {
                buf[len + (size_t)w] = '\n';
                buf[len + (size_t)w + 1] = '\0';
                w++;
            }
            break;
        }
        case SV_OP_SPLIT:
            w = snprintf(buf + len, cap - len, "%u: split %u, %u\n", i, in->a, in->b);
            break;
        case SV_OP_SAVE:
            w = snprintf(buf + len, cap - len, "%u: save %u -> %u\n", i, in->b, in->a);
            break;
        case SV_OP_LOOK:
            w = snprintf(buf + len, cap - len, "%u: look %u -> %u\n", i, in->b, in->a);
            break;
        case SV_OP_NOP:
            w = snprintf(buf + len, cap - len, "%u: nop -> %u\n", i, in->a);
            break;
        default:
            w = snprintf(buf + len, cap - len, "%u: fail\n", i);
            break;
        }
        if (w < 0)
            break;
        len += (size_t)w;
        if (len >= cap) {
            len = cap - 1;
            break;
        }
    }
}
