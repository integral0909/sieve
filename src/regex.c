/* The regex object, search caches and engine selection. */
#include "internal.h"

const char *sieve_version(void) {
    return "0.1.0";
}

void sieve_free(sieve_regex *re) {
    uint32_t i;
    if (!re)
        return;
    sieve_cache_free(re->cache);
    sv_prog_free(re->prog);
    sv_prog_free(re->rprog);
    sv_ast_free(re->ast);
    if (re->names) {
        for (i = 0; i <= re->ngroups; i++)
            free(re->names[i]);
        free(re->names);
    }
    free(re->pattern);
    free(re);
}

sieve_regex *sieve_compile(const char *pattern, size_t len, unsigned flags, sieve_error *err) {
    sv_parsed parsed;
    sieve_regex *re;
    sieve_error local;
    if (!err)
        err = &local;
    memset(err, 0, sizeof *err);
    if (!pattern && len) {
        sv_set_error(err, SIEVE_ERR_SYNTAX, 0, "pattern is NULL");
        return NULL;
    }
    if (sv_parse(pattern ? pattern : "", len, flags, &parsed, err))
        return NULL;
    re = (sieve_regex *)calloc(1, sizeof *re);
    if (!re) {
        sv_parsed_free(&parsed);
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        return NULL;
    }
    re->flags = flags;
    re->ngroups = parsed.ngroups;
    re->names = parsed.names;
    re->pattern = sv_strndup(pattern ? pattern : "", len);
    re->pattern_len = len;
    re->ast = sv_ast_simplify(parsed.root);
    parsed.root = NULL;
    if (!re->pattern || !re->ast) {
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        goto fail;
    }
    re->prog = sv_compile(re->ast, re->ngroups, 0, err);
    if (!re->prog)
        goto fail;
    re->rprog = sv_compile(re->ast, re->ngroups, 1, err);
    if (!re->rprog)
        goto fail;
    return re;
fail:
    if (err->code == SIEVE_OK)
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
    sieve_free(re);
    return NULL;
}

size_t sieve_capture_count(const sieve_regex *re) {
    return (size_t)re->ngroups + 1;
}

int sieve_capture_index(const sieve_regex *re, const char *name) {
    uint32_t i;
    if (!name)
        return -1;
    for (i = 1; i <= re->ngroups; i++)
        if (re->names[i] && strcmp(re->names[i], name) == 0)
            return (int)i;
    return -1;
}

const char *sieve_capture_name(const sieve_regex *re, size_t index) {
    if (index > re->ngroups)
        return NULL;
    return re->names[index];
}

/* ------------------------------------------------------------------ */
/* Caches                                                               */
/* ------------------------------------------------------------------ */

sieve_cache *sieve_cache_new(const sieve_regex *re) {
    sieve_cache *c = (sieve_cache *)calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->re = re;
    if (sv_pike_init(&c->pike, re->prog) || sv_bt_init(&c->bt, re->prog)) {
        sieve_cache_free(c);
        return NULL;
    }
    c->nslots = re->prog->nslots;
    c->slots = (size_t *)sv_calloc(c->nslots, sizeof(size_t));
    if (!c->slots) {
        sieve_cache_free(c);
        return NULL;
    }
    return c;
}

void sieve_cache_free(sieve_cache *c) {
    if (!c)
        return;
    sv_pike_free(&c->pike);
    sv_bt_free(&c->bt);
    free(c->slots);
    free(c);
}

/* ------------------------------------------------------------------ */
/* Searching                                                            */
/* ------------------------------------------------------------------ */

static void slots_to_caps(const size_t *slots, size_t nslots, sieve_span *caps, size_t ncaps) {
    size_t i;
    for (i = 0; i < ncaps; i++) {
        if (2 * i + 1 < nslots && slots[2 * i] != SIEVE_NOPOS && slots[2 * i + 1] != SIEVE_NOPOS) {
            caps[i].start = slots[2 * i];
            caps[i].end = slots[2 * i + 1];
        } else {
            caps[i].start = caps[i].end = SIEVE_NOPOS;
        }
    }
}

static int make_search(const sieve_regex *re, const sieve_input *in, sv_search *s) {
    s->text = (const uint8_t *)in->text;
    s->len = in->len;
    s->start = in->start;
    s->end = in->end;
    s->anchored = (in->flags & SIEVE_ANCHORED) != 0;
    s->earliest = (in->flags & SIEVE_EARLIEST) != 0;
    if (s->end > s->len || s->start > s->end)
        return 0;
    if (re->prog->anchored_start) {
        if (s->start > 0)
            return 0;
        s->anchored = 1;
    }
    return 1;
}

/* Number of slots to compute for ncaps requested groups. */
static uint32_t want_slots(const sieve_regex *re, size_t ncaps) {
    size_t n = 2 * ncaps;
    if (n > re->prog->nslots)
        n = re->prog->nslots;
    return (uint32_t)n;
}

int sv_search_engine(const sieve_regex *re, sieve_cache *c, const sieve_input *in, int engine,
                     sieve_span *caps, size_t ncaps) {
    sv_search s;
    uint32_t ns = want_slots(re, ncaps);
    int r;
    size_t k;
    if (!make_search(re, in, &s))
        return 0;
    for (k = 0; k < c->nslots; k++)
        c->slots[k] = SIEVE_NOPOS;
    switch (engine) {
    case SV_ENGINE_PIKE:
        r = sv_pike_search(&c->pike, &s, NULL, c->slots, ns);
        break;
    case SV_ENGINE_BACKTRACK:
        if (!sv_bt_fits(re->prog, s.end - s.start))
            return SV_NOT_APPLICABLE;
        r = sv_bt_search(&c->bt, &s, c->slots, ns);
        break;
    default:
        return SV_NOT_APPLICABLE;
    }
    if (r == 1)
        slots_to_caps(c->slots, ns, caps, ncaps);
    return r;
}

static int meta_search(const sieve_regex *re, sieve_cache *c, const sieve_input *in,
                       sieve_span *caps, size_t ncaps) {
    sv_search s;
    uint32_t ns = want_slots(re, ncaps);
    int r;
    size_t k;
    if (!make_search(re, in, &s))
        return 0;
    for (k = 0; k < c->nslots; k++)
        c->slots[k] = SIEVE_NOPOS;
    if (sv_bt_fits(re->prog, s.end - s.start))
        r = sv_bt_search(&c->bt, &s, c->slots, ns);
    else
        r = sv_pike_search(&c->pike, &s, NULL, c->slots, ns);
    if (r == 1)
        slots_to_caps(c->slots, ns, caps, ncaps);
    return r;
}

int sieve_search(const sieve_regex *re, sieve_cache *c, const sieve_input *in, sieve_span *caps,
                 size_t ncaps) {
    sieve_input cur = *in;
    sieve_span one;
    if (ncaps == 0) {
        caps = &one;
        ncaps = (in->flags & SIEVE_EARLIEST) ? 0 : 1;
    }
    for (;;) {
        int r = meta_search(re, c, &cur, caps, ncaps);
        if (r != 1 || ncaps == 0)
            return r;
        /* An empty match inside a UTF-8 encoded character is not reported. */
        if (caps[0].start == caps[0].end &&
            !sv_is_char_boundary((const uint8_t *)cur.text, cur.len, caps[0].start)) {
            if (cur.flags & SIEVE_ANCHORED)
                return 0;
            cur.start = caps[0].start + 1;
            continue;
        }
        return 1;
    }
}

static sieve_cache *own_cache(sieve_regex *re) {
    if (!re->cache)
        re->cache = sieve_cache_new(re);
    return re->cache;
}

int sieve_match(sieve_regex *re, const char *text, size_t len) {
    sieve_input in;
    sieve_cache *c = own_cache(re);
    if (!c)
        return -SIEVE_ERR_NOMEM;
    in.text = text;
    in.len = len;
    in.start = 0;
    in.end = len;
    in.flags = SIEVE_EARLIEST;
    return sieve_search(re, c, &in, NULL, 0);
}

int sieve_find_at(sieve_regex *re, const char *text, size_t len, size_t start, sieve_span *m) {
    return sieve_captures(re, text, len, start, m, 1);
}

int sieve_find(sieve_regex *re, const char *text, size_t len, sieve_span *m) {
    return sieve_captures(re, text, len, 0, m, 1);
}

int sieve_captures(sieve_regex *re, const char *text, size_t len, size_t start, sieve_span *caps,
                   size_t ncaps) {
    sieve_input in;
    sieve_cache *c = own_cache(re);
    if (!c)
        return -SIEVE_ERR_NOMEM;
    if (start > len)
        return 0;
    in.text = text;
    in.len = len;
    in.start = start;
    in.end = len;
    in.flags = 0;
    return sieve_search(re, c, &in, caps, ncaps);
}

/* ------------------------------------------------------------------ */
/* Iteration                                                            */
/* ------------------------------------------------------------------ */

int sv_iter_step(const sieve_regex *re, sieve_cache *c, int engine, const char *text, size_t len,
                 size_t *pos, size_t *last_end, sieve_span *caps, size_t ncaps) {
    for (;;) {
        sieve_input in;
        int r;
        if (*pos > len)
            return 0;
        in.text = text;
        in.len = len;
        in.start = *pos;
        in.end = len;
        in.flags = 0;
        if (engine == SV_ENGINE_AUTO)
            r = meta_search(re, c, &in, caps, ncaps);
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

void sieve_iter_init(sieve_iter *it, sieve_regex *re, const char *text, size_t len) {
    it->re = re;
    it->text = text;
    it->len = len;
    it->pos = 0;
    it->last_end = SIEVE_NOPOS;
    it->done = 0;
}

int sieve_iter_next(sieve_iter *it, sieve_span *caps, size_t ncaps) {
    sieve_cache *c;
    sieve_span one;
    int r;
    if (it->done)
        return 0;
    c = own_cache(it->re);
    if (!c)
        return -SIEVE_ERR_NOMEM;
    if (ncaps == 0) {
        caps = &one;
        ncaps = 1;
    }
    r = sv_iter_step(it->re, c, SV_ENGINE_AUTO, it->text, it->len, &it->pos, &it->last_end, caps,
                     ncaps);
    if (r != 1)
        it->done = 1;
    return r;
}
