/* A naive backtracking matcher used only as a reference in tests. It works
 * on the parser's AST (before simplification) and on decoded code points,
 * so it shares no matching code with the engines. It can take exponential
 * time and is only run on small patterns and inputs. */
#include "ref.h"

#include <stdlib.h>
#include <string.h>

enum { K_NODE, K_CONCAT, K_REP, K_CLOSE };

typedef struct cont {
    int kind;
    const sv_ast *node;
    size_t idx;   /* K_CONCAT: next sub; K_REP: iterations done */
    size_t start; /* K_REP: char index where the iteration started */
    const struct cont *next;
} cont;

typedef struct {
    const uint8_t *text;
    size_t len;
    uint32_t *cps; /* code point per char (SV_INVALID_CP for bad bytes) */
    size_t *offs;  /* byte offset per char, plus one entry for the end */
    size_t nchars;
    size_t *slots;
    size_t nslots;
    size_t end; /* char index of the match end */
    long steps;
    int gave_up;
} R;

static int m(R *r, const sv_ast *n, size_t i, const cont *k);
static int rep(R *r, const sv_ast *n, size_t count, size_t i, const cont *k);

static int run(R *r, const cont *k, size_t i) {
    if (++r->steps > 2000000) {
        r->gave_up = 1;
        return 0;
    }
    if (r->gave_up)
        return 0;
    if (!k) {
        r->end = i;
        return 1;
    }
    switch (k->kind) {
    case K_NODE:
        return m(r, k->node, i, k->next);
    case K_CONCAT: {
        cont c;
        if (k->idx >= k->node->nsubs)
            return run(r, k->next, i);
        c.kind = K_CONCAT;
        c.node = k->node;
        c.idx = k->idx + 1;
        c.start = 0;
        c.next = k->next;
        return m(r, k->node->subs[k->idx], i, &c);
    }
    case K_REP: {
        const sv_ast *n = k->node;
        /* An iteration beyond the minimum of an unbounded loop that matched
         * nothing does not count (the engines differ from backtracking
         * here; tests do not compare such patterns). */
        if (n->max == SV_REPEAT_INF && k->idx > n->min && i == k->start)
            return 0;
        return rep(r, n, k->idx, i, k->next);
    }
    default: { /* K_CLOSE */
        size_t slot = 2 * (size_t)k->node->cap + 1;
        size_t old = r->slots[slot];
        r->slots[slot] = r->offs[i];
        if (run(r, k->next, i))
            return 1;
        r->slots[slot] = old;
        return 0;
    }
    }
}

static int rep(R *r, const sv_ast *n, size_t count, size_t i, const cont *k) {
    cont c;
    int can_more = n->max == SV_REPEAT_INF || count < n->max;
    c.kind = K_REP;
    c.node = n;
    c.idx = count + 1;
    c.start = i;
    c.next = k;
    if (n->greedy) {
        if (can_more && m(r, n->subs[0], i, &c))
            return 1;
        if (count >= n->min)
            return run(r, k, i);
        return 0;
    }
    if (count >= n->min && run(r, k, i))
        return 1;
    return can_more && m(r, n->subs[0], i, &c);
}

static int m(R *r, const sv_ast *n, size_t i, const cont *k) {
    size_t j;
    if (r->gave_up)
        return 0;
    switch (n->kind) {
    case SV_AST_EMPTY:
        return run(r, k, i);
    case SV_AST_LITERAL:
        return i < r->nchars && r->cps[i] == n->cp && run(r, k, i + 1);
    case SV_AST_CLASS:
        return i < r->nchars && r->cps[i] != SV_INVALID_CP &&
               sv_ranges_contains(&n->cls, r->cps[i]) && run(r, k, i + 1);
    case SV_AST_LOOK:
        return sv_look_matches(n->look, r->text, r->len, r->offs[i]) && run(r, k, i);
    case SV_AST_GROUP: {
        size_t slot = 2 * (size_t)n->cap;
        size_t old = r->slots[slot];
        cont c;
        c.kind = K_CLOSE;
        c.node = n;
        c.idx = 0;
        c.start = 0;
        c.next = k;
        r->slots[slot] = r->offs[i];
        if (m(r, n->subs[0], i, &c))
            return 1;
        r->slots[slot] = old;
        return 0;
    }
    case SV_AST_CONCAT: {
        cont c;
        if (n->nsubs == 0)
            return run(r, k, i);
        c.kind = K_CONCAT;
        c.node = n;
        c.idx = 1;
        c.start = 0;
        c.next = k;
        return m(r, n->subs[0], i, &c);
    }
    case SV_AST_ALT:
        for (j = 0; j < n->nsubs; j++)
            if (m(r, n->subs[j], i, k))
                return 1;
        return 0;
    case SV_AST_REPEAT:
        return rep(r, n, 0, i, k);
    }
    return 0;
}

int ref_find(const sv_ast *root, uint32_t ngroups, const uint8_t *text, size_t len, size_t start,
             size_t *slots, size_t nslots) {
    R r;
    size_t i, p, n = 0;
    int result = 0;
    memset(&r, 0, sizeof r);
    r.text = text;
    r.len = len;
    r.cps = (uint32_t *)malloc((len + 1) * sizeof(uint32_t));
    r.offs = (size_t *)malloc((len + 1) * sizeof(size_t));
    r.nslots = 2 * ((size_t)ngroups + 1);
    r.slots = (size_t *)malloc(r.nslots * sizeof(size_t));
    if (!r.cps || !r.offs || !r.slots) {
        result = -1;
        goto out;
    }
    for (p = 0; p < len;) {
        uint32_t cp;
        size_t l = sv_utf8_decode(text + p, len - p, &cp);
        r.cps[n] = cp;
        r.offs[n] = p;
        n++;
        p += l;
    }
    r.offs[n] = len;
    r.nchars = n;
    for (i = 0; i <= n; i++) {
        size_t k;
        if (r.offs[i] < start)
            continue;
        for (k = 0; k < r.nslots; k++)
            r.slots[k] = SIEVE_NOPOS;
        r.steps = 0;
        if (m(&r, root, i, NULL)) {
            r.slots[0] = r.offs[i];
            r.slots[1] = r.offs[r.end];
            for (k = 0; k < nslots && k < r.nslots; k++)
                slots[k] = r.slots[k];
            for (; k < nslots; k++)
                slots[k] = SIEVE_NOPOS;
            result = 1;
            goto out;
        }
        if (r.gave_up) {
            result = -2;
            goto out;
        }
    }
out:
    free(r.cps);
    free(r.offs);
    free(r.slots);
    return result;
}

int ref_comparable(const sv_ast *a) {
    size_t i;
    if (a->kind == SV_AST_REPEAT && a->max == SV_REPEAT_INF && sv_ast_nullable(a->subs[0]))
        return 0;
    for (i = 0; i < a->nsubs; i++)
        if (!ref_comparable(a->subs[i]))
            return 0;
    return 1;
}
