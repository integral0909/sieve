/* One-pass DFA. Some regexes never have to keep more than one thread alive
 * for an anchored search: at every point, the next byte decides which way
 * to go. For those, captures can be found in a single pass with a plain
 * table lookup per byte. The builder checks that property and gives up
 * (returns NULL) when it does not hold. */
#include "internal.h"

#define MAX_ENTRIES 4096u
#define MAX_TABLE (1u << 18)

typedef struct {
    int32_t target; /* entry index, or -1 */
    uint32_t looks;
    uint64_t saves;
    uint8_t before_match; /* preferred over a match at the same position */
} optrans;

typedef struct {
    uint32_t inst;
    uint8_t has_match;
    uint32_t match_looks;
    uint64_t match_saves;
} opentry;

struct sv_onepass {
    const sv_prog *p;
    uint32_t stride;
    uint32_t nentries;
    opentry *entries;
    optrans *table;
};

void sv_onepass_free(sv_onepass *op) {
    if (!op)
        return;
    free(op->entries);
    free(op->table);
    free(op);
}

typedef struct {
    uint32_t pc;
    uint32_t looks;
    uint64_t saves;
} opframe;

sv_onepass *sv_onepass_build(const sv_prog *p) {
    sv_onepass *op = NULL;
    int32_t *entry_of = NULL;
    uint32_t *visited = NULL;
    opframe *stack = NULL;
    SV_VEC(opentry) entries = {0};
    SV_VEC(optrans) table = {0};
    uint32_t e, gen = 0, stride = p->nclasses;
    if (p->nslots > 64 || p->reverse)
        return NULL;
    entry_of = (int32_t *)malloc(p->ninsts * sizeof(int32_t));
    visited = (uint32_t *)sv_calloc(p->ninsts, sizeof(uint32_t));
    stack = (opframe *)sv_calloc(p->ninsts + 1, sizeof(opframe));
    if (!entry_of || !visited || !stack)
        goto fail;
    for (e = 0; e < p->ninsts; e++)
        entry_of[e] = -1;

#define ADD_ENTRY(pc, out)                                                                         \
    do {                                                                                           \
        if (entry_of[pc] < 0) {                                                                    \
            opentry ne_;                                                                           \
            size_t k_;                                                                             \
            if (entries.len >= MAX_ENTRIES || (entries.len + 1) * stride > MAX_TABLE)              \
                goto fail;                                                                         \
            memset(&ne_, 0, sizeof ne_);                                                           \
            ne_.inst = (pc);                                                                       \
            if (SV_PUSH(entries, ne_) || SV_RESERVE(table, entries.len * stride))                  \
                goto fail;                                                                         \
            for (k_ = (entries.len - 1) * stride; k_ < entries.len * stride; k_++) {               \
                table.data[k_].target = -1;                                                        \
                table.data[k_].looks = 0;                                                          \
                table.data[k_].saves = 0;                                                          \
                table.data[k_].before_match = 0;                                                   \
            }                                                                                      \
            table.len = entries.len * stride;                                                      \
            entry_of[pc] = (int32_t)(entries.len - 1);                                             \
        }                                                                                          \
        (out) = entry_of[pc];                                                                      \
    } while (0)

    {
        int32_t first;
        ADD_ENTRY(p->start_anchored, first);
        (void)first;
    }
    for (e = 0; e < entries.len; e++) {
        uint32_t sp = 0;
        int match_seen = 0;
        gen++;
        stack[sp].pc = entries.data[e].inst;
        stack[sp].looks = 0;
        stack[sp].saves = 0;
        sp++;
        while (sp > 0) {
            opframe f = stack[--sp];
            uint32_t pc = f.pc, lk = f.looks;
            uint64_t sv = f.saves;
            for (;;) {
                const sv_inst *in;
                if (visited[pc] == gen)
                    goto fail; /* two paths reach the same instruction */
                visited[pc] = gen;
                in = &p->insts[pc];
                switch (in->op) {
                case SV_OP_SPLIT:
                    stack[sp].pc = in->b;
                    stack[sp].looks = lk;
                    stack[sp].saves = sv;
                    sp++;
                    pc = in->a;
                    continue;
                case SV_OP_SAVE:
                    sv |= (uint64_t)1 << in->b;
                    pc = in->a;
                    continue;
                case SV_OP_NOP:
                    pc = in->a;
                    continue;
                case SV_OP_LOOK:
                    lk |= in->b;
                    pc = in->a;
                    continue;
                case SV_OP_MATCH:
                    entries.data[e].has_match = 1;
                    entries.data[e].match_looks = lk;
                    entries.data[e].match_saves = sv;
                    match_seen = 1;
                    break;
                case SV_OP_RANGE:
                case SV_OP_SPARSE: {
                    uint32_t k, n = in->op == SV_OP_RANGE ? 1 : in->b;
                    for (k = 0; k < n; k++) {
                        uint8_t lo, hi;
                        uint32_t next, c;
                        int32_t tgt;
                        if (in->op == SV_OP_RANGE) {
                            lo = in->lo;
                            hi = in->hi;
                            next = in->a;
                        } else {
                            lo = p->ranges[in->a + k].lo;
                            hi = p->ranges[in->a + k].hi;
                            next = p->ranges[in->a + k].next;
                        }
                        ADD_ENTRY(next, tgt);
                        for (c = p->byteclass[lo]; c <= p->byteclass[hi]; c++) {
                            optrans *t = &table.data[(size_t)e * stride + c];
                            if (t->target >= 0)
                                goto fail;
                            t->target = tgt;
                            t->looks = lk;
                            t->saves = sv;
                            t->before_match = (uint8_t)!match_seen;
                        }
                    }
                    break;
                }
                default:
                    break;
                }
                break;
            }
        }
    }
#undef ADD_ENTRY
    op = (sv_onepass *)calloc(1, sizeof *op);
    if (!op)
        goto fail;
    op->p = p;
    op->stride = stride;
    op->nentries = (uint32_t)entries.len;
    op->entries = entries.data;
    op->table = table.data;
    free(entry_of);
    free(visited);
    free(stack);
    return op;
fail:
    free(entry_of);
    free(visited);
    free(stack);
    SV_FREE(entries);
    SV_FREE(table);
    return NULL;
}

static int looks_hold(uint32_t looks, const sv_search *s, size_t pos) {
    while (looks) {
        uint32_t bit = looks & (~looks + 1);
        if (!sv_look_matches(bit, s->text, s->len, pos))
            return 0;
        looks &= looks - 1;
    }
    return 1;
}

static void apply_saves(uint64_t saves, size_t *slots, uint32_t ns, size_t pos) {
    while (saves) {
        uint64_t bit = saves & (~saves + 1);
        uint32_t k = 0;
        while (((uint64_t)1 << k) != bit)
            k++;
        if (k < ns)
            slots[k] = pos;
        saves &= saves - 1;
    }
}

int sv_onepass_search(const sv_onepass *op, const sv_search *s, size_t *slots, uint32_t nslots) {
    const sv_prog *p = op->p;
    uint32_t ns = nslots < p->nslots ? nslots : p->nslots;
    size_t cur[64];
    size_t i = s->start;
    uint32_t state = 0, k;
    int matched = 0;
    ns &= ~1u;
    for (k = 0; k < ns; k++)
        cur[k] = SIEVE_NOPOS;
    for (;;) {
        const opentry *en = &op->entries[state];
        const optrans *t;
        int match_ok = 0;
        if (en->has_match && looks_hold(en->match_looks, s, i)) {
            if (ns) {
                memcpy(slots, cur, ns * sizeof(size_t));
                apply_saves(en->match_saves, slots, ns, i);
            }
            matched = 1;
            match_ok = 1;
            if (s->earliest)
                return 1;
        }
        if (i >= s->end)
            break;
        t = &op->table[(size_t)state * op->stride + p->byteclass[s->text[i]]];
        if (t->target < 0 || (match_ok && !t->before_match))
            break;
        if (t->looks && !looks_hold(t->looks, s, i))
            break;
        apply_saves(t->saves, cur, ns, i);
        state = (uint32_t)t->target;
        i++;
    }
    return matched;
}
