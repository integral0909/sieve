/* Bounded backtracker. Explores the NFA depth first in priority order and
 * remembers every (instruction, position) pair it has visited in a bitset,
 * so no pair is explored twice. That bounds the work by program size times
 * input length, which is why it only runs on small inputs. */
#include "internal.h"

typedef struct {
    uint32_t pc;
    uint32_t slot; /* UINT32_MAX: explore job; otherwise restore slot */
    size_t pos;    /* position, or the value to restore */
} job;

int sv_bt_init(sv_bt *bt, const sv_prog *prog) {
    memset(bt, 0, sizeof *bt);
    bt->prog = prog;
    return 0;
}

void sv_bt_free(sv_bt *bt) {
    free(bt->visited);
    free(bt->stack);
    free(bt->slots);
    memset(bt, 0, sizeof *bt);
}

int sv_bt_fits(const sv_prog *prog, size_t window) {
    uint64_t bits;
    if (window >= SV_BT_MAX_BITS)
        return 0;
    bits = (uint64_t)prog->ninsts * ((uint64_t)window + 1);
    return bits <= SV_BT_MAX_BITS;
}

static int push(sv_bt *bt, uint32_t pc, uint32_t slot, size_t pos) {
    job *j;
    if (bt->stack_len == bt->stack_cap) {
        if (sv_reserve(&bt->stack, &bt->stack_cap, bt->stack_len + 1, sizeof(job)))
            return -1;
    }
    j = (job *)bt->stack + bt->stack_len++;
    j->pc = pc;
    j->slot = slot;
    j->pos = pos;
    return 0;
}

/* Try to match starting exactly at `at`. Returns 1, 0 or a negative error. */
static int try_at(sv_bt *bt, const sv_search *s, size_t at, size_t *cur, uint32_t ns, size_t *out) {
    const sv_prog *p = bt->prog;
    size_t width = s->end - s->start + 1;
    bt->stack_len = 0;
    if (push(bt, p->start_anchored, UINT32_MAX, at))
        return -SIEVE_ERR_NOMEM;
    while (bt->stack_len > 0) {
        job j = ((job *)bt->stack)[--bt->stack_len];
        uint32_t pc;
        size_t pos;
        if (j.slot != UINT32_MAX) {
            cur[j.slot] = j.pos;
            continue;
        }
        pc = j.pc;
        pos = j.pos;
        for (;;) {
            size_t bit = (size_t)pc * width + (pos - s->start);
            const sv_inst *in;
            if (bt->visited[bit / 64] & ((uint64_t)1 << (bit % 64)))
                break;
            bt->visited[bit / 64] |= (uint64_t)1 << (bit % 64);
            in = &p->insts[pc];
            switch (in->op) {
            case SV_OP_RANGE:
            case SV_OP_SPARSE: {
                uint32_t nx;
                if (pos >= s->end)
                    break;
                nx = sv_prog_step(p, in, s->text[pos]);
                if (nx == UINT32_MAX)
                    break;
                pc = nx;
                pos++;
                continue;
            }
            case SV_OP_SPLIT:
                if (push(bt, in->b, UINT32_MAX, pos))
                    return -SIEVE_ERR_NOMEM;
                pc = in->a;
                continue;
            case SV_OP_SAVE:
                if (in->b < ns) {
                    if (push(bt, 0, in->b, cur[in->b]))
                        return -SIEVE_ERR_NOMEM;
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
            case SV_OP_MATCH:
                if (ns)
                    memcpy(out, cur, ns * sizeof(size_t));
                return 1;
            default:
                break;
            }
            break;
        }
    }
    return 0;
}

int sv_bt_search(sv_bt *bt, const sv_search *s, size_t *slots, uint32_t nslots) {
    const sv_prog *p = bt->prog;
    uint32_t ns = nslots < p->nslots ? nslots : p->nslots;
    size_t width, words, at, k;
    ns &= ~1u;
    if (!sv_bt_fits(p, s->end - s->start))
        return SV_NOT_APPLICABLE;
    width = s->end - s->start + 1;
    words = ((size_t)p->ninsts * width + 63) / 64;
    if (words > bt->visited_words) {
        uint64_t *v = (uint64_t *)realloc(bt->visited, words * sizeof(uint64_t));
        if (!v)
            return -SIEVE_ERR_NOMEM;
        bt->visited = v;
        bt->visited_words = words;
    }
    memset(bt->visited, 0, words * sizeof(uint64_t));
    if (!bt->slots || ns > 0) {
        size_t *ns_slots = (size_t *)realloc(bt->slots, (p->nslots + 1) * sizeof(size_t));
        if (!ns_slots)
            return -SIEVE_ERR_NOMEM;
        bt->slots = ns_slots;
    }
    for (at = s->start; at <= s->end; at++) {
        int r;
        for (k = 0; k < ns; k++)
            bt->slots[k] = SIEVE_NOPOS;
        r = try_at(bt, s, at, bt->slots, ns, slots);
        if (r != 0)
            return r;
        if (s->anchored)
            break;
    }
    return 0;
}
