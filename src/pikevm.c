/* Pike VM: simulates the NFA with one thread per instruction, carrying
 * capture positions. Runs in O(program size * text length) time. Threads are
 * kept in priority order, which gives leftmost-first semantics. */
#include "internal.h"

typedef struct {
    uint32_t pc;
    uint32_t slot; /* UINT32_MAX for explore frames */
    size_t val;
} frame;

int sv_pike_init(sv_pike *vm, const sv_prog *prog) {
    memset(vm, 0, sizeof *vm);
    vm->prog = prog;
    if (sv_sparse_init(&vm->set[0], prog->ninsts) || sv_sparse_init(&vm->set[1], prog->ninsts)) {
        sv_pike_free(vm);
        return -1;
    }
    vm->stack_cap = 2 * (size_t)prog->ninsts + 8;
    vm->stack = sv_calloc(vm->stack_cap, sizeof(frame));
    if (!vm->stack) {
        sv_pike_free(vm);
        return -1;
    }
    vm->nslots = 0;
    return 0;
}

void sv_pike_free(sv_pike *vm) {
    sv_sparse_free(&vm->set[0]);
    sv_sparse_free(&vm->set[1]);
    free(vm->slots[0]);
    free(vm->slots[1]);
    free(vm->stack);
    free(vm->scratch);
    free(vm->matched);
    memset(vm, 0, sizeof *vm);
}

static int ensure_slots(sv_pike *vm, uint32_t nslots) {
    size_t n;
    size_t *a, *b, *c;
    if (vm->slots[0] && vm->nslots >= nslots)
        return 0;
    n = (size_t)vm->prog->ninsts * (nslots ? nslots : 1);
    a = (size_t *)sv_calloc(n, sizeof(size_t));
    b = (size_t *)sv_calloc(n, sizeof(size_t));
    c = (size_t *)sv_calloc(nslots ? nslots : 1, sizeof(size_t));
    if (!a || !b || !c) {
        free(a);
        free(b);
        free(c);
        return -1;
    }
    free(vm->slots[0]);
    free(vm->slots[1]);
    free(vm->scratch);
    vm->slots[0] = a;
    vm->slots[1] = b;
    vm->scratch = c;
    vm->nslots = nslots;
    return 0;
}

/* Add pc and its epsilon closure at position pos to set `which`. The thread's
 * capture positions start as src[0..ns). */
static void add_thread(sv_pike *vm, int which, uint32_t pc0, size_t pos, const size_t *src,
                       uint32_t ns, const sv_search *s) {
    const sv_prog *p = vm->prog;
    sv_sparse *set = &vm->set[which];
    size_t *table = vm->slots[which];
    size_t *cur = vm->scratch;
    frame *stack = (frame *)vm->stack;
    size_t sp = 0;
    uint32_t stride = vm->nslots;
    if (ns)
        memcpy(cur, src, ns * sizeof(size_t));
    stack[sp].pc = pc0;
    stack[sp].slot = UINT32_MAX;
    sp++;
    while (sp > 0) {
        frame f = stack[--sp];
        uint32_t pc;
        if (f.slot != UINT32_MAX) {
            cur[f.slot] = f.val;
            continue;
        }
        pc = f.pc;
        for (;;) {
            const sv_inst *in;
            if (sv_sparse_has(set, pc))
                break;
            sv_sparse_add(set, pc);
            in = &p->insts[pc];
            switch (in->op) {
            case SV_OP_SPLIT:
                stack[sp].pc = in->b;
                stack[sp].slot = UINT32_MAX;
                sp++;
                pc = in->a;
                continue;
            case SV_OP_SAVE:
                if (in->b < ns) {
                    stack[sp].pc = 0;
                    stack[sp].slot = in->b;
                    stack[sp].val = cur[in->b];
                    sp++;
                    cur[in->b] = pos;
                }
                pc = in->a;
                continue;
            case SV_OP_LOOK:
                if (!sv_look_matches(in->b, s->text, s->len, pos))
                    break;
                pc = in->a;
                continue;
            case SV_OP_NOP:
                pc = in->a;
                continue;
            case SV_OP_FAIL:
                break;
            default: /* MATCH, RANGE, SPARSE */
                if (ns)
                    memcpy(table + (size_t)pc * stride, cur, ns * sizeof(size_t));
                break;
            }
            break;
        }
    }
}

int sv_pike_search(sv_pike *vm, const sv_search *s, const sv_prefilter *pre, size_t *slots,
                   uint32_t nslots) {
    const sv_prog *p = vm->prog;
    uint32_t ns = nslots < p->nslots ? nslots : p->nslots;
    int cur = 0, matched = 0;
    size_t at = s->start;
    size_t init[2];
    size_t *initslots;
    uint32_t k;
    ns &= ~1u;
    if (ensure_slots(vm, ns))
        return -SIEVE_ERR_NOMEM;
    initslots = ns <= 2 ? init : NULL;
    if (!initslots) {
        initslots = (size_t *)malloc(ns * sizeof(size_t));
        if (!initslots)
            return -SIEVE_ERR_NOMEM;
    }
    for (k = 0; k < ns; k++)
        initslots[k] = SIEVE_NOPOS;
    vm->set[0].len = vm->set[1].len = 0;
    for (;;) {
        sv_sparse *clist = &vm->set[cur], *nlist = &vm->set[1 - cur];
        uint32_t i;
        if (!matched && (!s->anchored || at == s->start)) {
            if (clist->len == 0 && pre && !s->anchored) {
                size_t nx = sv_prefilter_find(pre, s->text, at, s->end);
                if (nx == SIZE_MAX)
                    break;
                at = nx;
            }
            add_thread(vm, cur, p->start_anchored, at, initslots, ns, s);
        }
        if (clist->len == 0)
            break;
        nlist->len = 0;
        for (i = 0; i < clist->len; i++) {
            uint32_t pc = clist->dense[i];
            const sv_inst *in = &p->insts[pc];
            if (in->op == SV_OP_MATCH) {
                if (ns)
                    memcpy(slots, vm->slots[cur] + (size_t)pc * vm->nslots, ns * sizeof(size_t));
                matched = 1;
                if (s->earliest)
                    goto done;
                break; /* lower priority threads are cut */
            }
            if (at < s->end && (in->op == SV_OP_RANGE || in->op == SV_OP_SPARSE)) {
                uint32_t nx = sv_prog_step(p, in, s->text[at]);
                if (nx != UINT32_MAX)
                    add_thread(vm, 1 - cur, nx, at + 1, vm->slots[cur] + (size_t)pc * vm->nslots,
                               ns, s);
            }
        }
        if (at >= s->end)
            break;
        clist->len = 0;
        cur = 1 - cur;
        at++;
    }
done:
    if (initslots != init)
        free(initslots);
    return matched;
}

long sv_pike_set(sv_pike *vm, const sv_search *s, unsigned char *matched) {
    const sv_prog *p = vm->prog;
    int cur = 0;
    size_t at = s->start;
    long count = 0;
    if (ensure_slots(vm, 0))
        return -SIEVE_ERR_NOMEM;
    memset(matched, 0, p->npatterns);
    vm->set[0].len = vm->set[1].len = 0;
    for (;;) {
        sv_sparse *clist = &vm->set[cur], *nlist = &vm->set[1 - cur];
        uint32_t i;
        if (!s->anchored || at == s->start)
            add_thread(vm, cur, p->start_anchored, at, NULL, 0, s);
        if (clist->len == 0)
            break;
        nlist->len = 0;
        for (i = 0; i < clist->len; i++) {
            uint32_t pc = clist->dense[i];
            const sv_inst *in = &p->insts[pc];
            if (in->op == SV_OP_MATCH) {
                if (!matched[in->a]) {
                    matched[in->a] = 1;
                    count++;
                    if ((uint32_t)count == p->npatterns)
                        return count;
                }
                continue;
            }
            if (at < s->end && (in->op == SV_OP_RANGE || in->op == SV_OP_SPARSE)) {
                uint32_t nx = sv_prog_step(p, in, s->text[at]);
                if (nx != UINT32_MAX)
                    add_thread(vm, 1 - cur, nx, at + 1, NULL, 0, s);
            }
        }
        if (at >= s->end)
            break;
        clist->len = 0;
        cur = 1 - cur;
        at++;
    }
    return count;
}
