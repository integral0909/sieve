/* Pattern parser: turns pattern text into an AST. */
#include <stdio.h>

#include "internal.h"

#define MAX_DEPTH 200

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
    unsigned flags;
    sieve_error *err;
    uint32_t ngroups;
    SV_VEC(char *) names;
    int depth;
    int failed;
} parser;

static void perr(parser *P, int code, size_t off, const char *msg) {
    if (P->failed)
        return;
    P->failed = 1;
    sv_set_error(P->err, code, off, "%s", msg);
}

static void perrf(parser *P, int code, size_t off, const char *fmt, const char *arg) {
    if (P->failed)
        return;
    P->failed = 1;
    sv_set_error(P->err, code, off, fmt, arg);
}

static void nomem(parser *P) {
    perr(P, SIEVE_ERR_NOMEM, P->pos, "out of memory");
}

static int at_end(const parser *P) {
    return P->pos >= P->len;
}
static int peek(const parser *P) {
    return at_end(P) ? -1 : P->p[P->pos];
}
static int peek_at(const parser *P, size_t k) {
    return P->pos + k >= P->len ? -1 : P->p[P->pos + k];
}

static uint32_t next_cp(parser *P) {
    uint32_t cp;
    size_t n = sv_utf8_decode(P->p + P->pos, P->len - P->pos, &cp);
    P->pos += n;
    return cp;
}

static void skip_space(parser *P) {
    if (!(P->flags & SIEVE_EXTENDED))
        return;
    while (!at_end(P)) {
        int c = peek(P);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            P->pos++;
        } else if (c == '#') {
            while (!at_end(P) && peek(P) != '\n')
                P->pos++;
        } else {
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Node helpers                                                         */
/* ------------------------------------------------------------------ */

static sv_ast *mk_look(parser *P, unsigned look) {
    sv_ast *a = sv_ast_new(SV_AST_LOOK);
    if (!a)
        nomem(P);
    else
        a->look = look;
    return a;
}

/* Class node from ranges (takes ownership of r). */
static sv_ast *mk_class(parser *P, sv_ranges *r) {
    sv_ast *a = sv_ast_new(SV_AST_CLASS);
    if (!a) {
        sv_ranges_free(r);
        nomem(P);
        return NULL;
    }
    sv_ranges_canon(r);
    a->cls = *r;
    r->r = NULL;
    r->n = r->cap = 0;
    return a;
}

/* Literal code point, applying case folding when (?i) is on. */
static sv_ast *mk_literal(parser *P, uint32_t cp) {
    sv_ast *a;
    if ((P->flags & SIEVE_CASELESS) && sv_unicode_fold_next(cp) != cp) {
        sv_ranges r = {0};
        if (sv_ranges_add(&r, cp, cp) || sv_ranges_casefold(&r)) {
            sv_ranges_free(&r);
            nomem(P);
            return NULL;
        }
        return mk_class(P, &r);
    }
    a = sv_ast_new(SV_AST_LITERAL);
    if (!a)
        nomem(P);
    else
        a->cp = cp;
    return a;
}

/* ------------------------------------------------------------------ */
/* Character classes                                                    */
/* ------------------------------------------------------------------ */

static int add_ascii_perl(sv_ranges *r, int kind) {
    switch (kind) {
    case 'd':
        return sv_ranges_add(r, '0', '9');
    case 'w':
        return sv_ranges_add(r, '0', '9') || sv_ranges_add(r, 'A', 'Z') ||
               sv_ranges_add(r, '_', '_') || sv_ranges_add(r, 'a', 'z');
    default: /* 's' */
        return sv_ranges_add(r, '\t', '\r') || sv_ranges_add(r, ' ', ' ');
    }
}

/* Add \d \w \s (lower case kind) or the negation (upper case) to r. */
static int add_perl_class(parser *P, sv_ranges *r, int c) {
    sv_ranges t = {0};
    int lower = c | 0x20;
    int rc;
    if (P->flags & SIEVE_ASCII) {
        rc = add_ascii_perl(&t, lower);
    } else {
        const sv_uprop *u = lower == 'd'   ? &sv_uperl_digit
                            : lower == 'w' ? &sv_uperl_word
                                           : &sv_uperl_space;
        rc = sv_ranges_add_set(&t, u->ranges, u->count);
    }
    if (!rc && c != lower)
        rc = sv_ranges_negate(&t);
    if (!rc)
        rc = sv_ranges_add_set(r, t.r, t.n);
    sv_ranges_free(&t);
    if (rc)
        nomem(P);
    return rc;
}

/* Parse the property after \p or \P (P->pos is at the name). */
static int parse_property(parser *P, sv_ranges *r, int negate, size_t start) {
    const char *name;
    size_t nlen;
    const sv_uprop *u;
    int is_script;
    sv_ranges t = {0};
    int rc = 0;
    char buf[64];
    if (at_end(P)) {
        perr(P, SIEVE_ERR_SYNTAX, start, "missing Unicode property name after \\p");
        return -1;
    }
    if (peek(P) == '{') {
        size_t s = ++P->pos;
        while (!at_end(P) && peek(P) != '}')
            P->pos++;
        if (at_end(P)) {
            perr(P, SIEVE_ERR_SYNTAX, start, "unclosed Unicode property (missing '}')");
            return -1;
        }
        name = (const char *)P->p + s;
        nlen = P->pos - s;
        P->pos++;
    } else {
        int c = peek(P);
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            perr(P, SIEVE_ERR_SYNTAX, start, "invalid Unicode property name after \\p");
            return -1;
        }
        name = (const char *)P->p + P->pos;
        nlen = 1;
        P->pos++;
    }
    if (nlen > 0 && name[0] == '^') {
        negate = !negate;
        name++;
        nlen--;
    }
    /* Strip "gc=", "sc=", "General_Category=", "Script=" prefixes. */
    {
        size_t k;
        for (k = 0; k < nlen; k++) {
            if (name[k] == '=' || name[k] == ':') {
                name += k + 1;
                nlen -= k + 1;
                break;
            }
        }
    }
    if (nlen == 3 && (memcmp(name, "Any", 3) == 0 || memcmp(name, "any", 3) == 0)) {
        rc = sv_ranges_add(&t, 0, SV_MAX_CP);
    } else if (nlen == 5 && (memcmp(name, "ASCII", 5) == 0 || memcmp(name, "ascii", 5) == 0)) {
        rc = sv_ranges_add(&t, 0, 0x7F);
    } else {
        u = sv_unicode_lookup(name, nlen, &is_script);
        if (!u) {
            size_t n = nlen < sizeof buf - 1 ? nlen : sizeof buf - 1;
            memcpy(buf, name, n);
            buf[n] = '\0';
            perrf(P, SIEVE_ERR_SYNTAX, start, "unknown Unicode property or script '%s'", buf);
            return -1;
        }
        rc = sv_ranges_add_set(&t, u->ranges, u->count);
    }
    if (!rc && negate)
        rc = sv_ranges_negate(&t);
    if (!rc)
        rc = sv_ranges_add_set(r, t.r, t.n);
    sv_ranges_free(&t);
    if (rc)
        nomem(P);
    return rc;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parse \x.. after the 'x' was consumed. */
static int parse_hex(parser *P, size_t start, uint32_t *out) {
    uint32_t v = 0;
    if (peek(P) == '{') {
        int digits = 0;
        P->pos++;
        while (!at_end(P) && peek(P) != '}') {
            int h = hexval(peek(P));
            if (h < 0 || digits >= 8) {
                perr(P, SIEVE_ERR_SYNTAX, start, "invalid hexadecimal escape");
                return -1;
            }
            v = v * 16 + (uint32_t)h;
            digits++;
            P->pos++;
        }
        if (at_end(P) || digits == 0) {
            perr(P, SIEVE_ERR_SYNTAX, start, "invalid hexadecimal escape");
            return -1;
        }
        P->pos++;
    } else {
        int k;
        for (k = 0; k < 2; k++) {
            int h = hexval(peek(P));
            if (h < 0) {
                perr(P, SIEVE_ERR_SYNTAX, start,
                     "invalid hexadecimal escape (expected two digits)");
                return -1;
            }
            v = v * 16 + (uint32_t)h;
            P->pos++;
        }
    }
    if (v > SV_MAX_CP) {
        perr(P, SIEVE_ERR_SYNTAX, start, "code point out of range (max \\x{10FFFF})");
        return -1;
    }
    if (v >= 0xD800 && v <= 0xDFFF) {
        perr(P, SIEVE_ERR_SYNTAX, start, "surrogate code points cannot be matched in UTF-8");
        return -1;
    }
    *out = v;
    return 0;
}

/* Result of parsing an escape sequence. */
enum { ESC_CHAR, ESC_CLASS, ESC_LOOK, ESC_QUOTE };

typedef struct {
    int kind;
    uint32_t cp;
    sv_ranges cls;
    unsigned look;
} esc_result;

static int is_meta_escapable(int c) {
    return c >= 0x20 && c < 0x7F &&
           !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'));
}

/* Parse an escape; P->pos is at the backslash. */
static int parse_escape(parser *P, esc_result *e, int in_class) {
    size_t start = P->pos;
    int c;
    P->pos++;
    memset(e, 0, sizeof *e);
    e->kind = ESC_CHAR;
    if (at_end(P)) {
        perr(P, SIEVE_ERR_SYNTAX, start, "pattern ends with a lone backslash");
        return -1;
    }
    c = peek(P);
    if (c >= 0x80) {
        perr(P, SIEVE_ERR_SYNTAX, start, "unrecognized escape sequence");
        return -1;
    }
    P->pos++;
    switch (c) {
    case 'a':
        e->cp = 7;
        return 0;
    case 'f':
        e->cp = 12;
        return 0;
    case 't':
        e->cp = 9;
        return 0;
    case 'n':
        e->cp = 10;
        return 0;
    case 'r':
        e->cp = 13;
        return 0;
    case 'v':
        e->cp = 11;
        return 0;
    case 'e':
        e->cp = 27;
        return 0;
    case '0':
        e->cp = 0;
        return 0;
    case 'x':
        return parse_hex(P, start, &e->cp);
    case 'd':
    case 'D':
    case 'w':
    case 'W':
    case 's':
    case 'S':
        e->kind = ESC_CLASS;
        return add_perl_class(P, &e->cls, c);
    case 'p':
    case 'P':
        e->kind = ESC_CLASS;
        return parse_property(P, &e->cls, c == 'P', start);
    case 'b':
    case 'B':
        if (in_class) {
            perr(P, SIEVE_ERR_SYNTAX, start, "\\b and \\B are not allowed in a class");
            return -1;
        }
        e->kind = ESC_LOOK;
        if (P->flags & SIEVE_ASCII)
            e->look = c == 'b' ? SV_LOOK_WORD_ASCII : SV_LOOK_NWORD_ASCII;
        else
            e->look = c == 'b' ? SV_LOOK_WORD_UNI : SV_LOOK_NWORD_UNI;
        return 0;
    case 'A':
    case 'z':
        if (in_class) {
            perr(P, SIEVE_ERR_SYNTAX, start, "assertions are not allowed in a class");
            return -1;
        }
        e->kind = ESC_LOOK;
        e->look = c == 'A' ? SV_LOOK_START_TEXT : SV_LOOK_END_TEXT;
        return 0;
    case 'Q':
        if (in_class) {
            perr(P, SIEVE_ERR_SYNTAX, start, "\\Q is not allowed in a class");
            return -1;
        }
        e->kind = ESC_QUOTE;
        return 0;
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
    case 'g':
    case 'k':
        perr(P, SIEVE_ERR_UNSUPPORTED, start,
             "backreferences are not supported: matching them needs backtracking, which "
             "can take exponential time");
        return -1;
    case 'Z':
    case 'G':
    case 'K':
    case 'R':
    case 'X':
    case 'C':
    case 'h':
    case 'H':
    case 'N':
    case 'V':
    case 'c':
    case 'u':
    case 'U':
    case 'l':
    case 'L':
    case 'E': {
        char msg[64];
        snprintf(msg, sizeof msg, "escape \\%c is not supported", c);
        perr(P, SIEVE_ERR_UNSUPPORTED, start, msg);
        return -1;
    }
    default:
        if (is_meta_escapable(c)) {
            e->cp = (uint32_t)c;
            return 0;
        }
        perr(P, SIEVE_ERR_SYNTAX, start, "unrecognized escape sequence");
        return -1;
    }
}

static const struct {
    const char *name;
    const char *ranges; /* pairs of bytes */
} posix_classes[] = {
    {"alnum", "09AZaz"},
    {"alpha", "AZaz"},
    {"ascii", "\x01\x7f"},
    {"blank", "\t\t  "},
    {"cntrl", "\x01\x1f\x7f\x7f"},
    {"digit", "09"},
    {"graph", "!~"},
    {"lower", "az"},
    {"print", " ~"},
    {"punct", "!/:@[`{~"},
    {"space", "\t\r  "},
    {"upper", "AZ"},
    {"word", "09AZ__az"},
    {"xdigit", "09AFaf"},
};

/* Parse [:name:] with P->pos at '['. Returns 1 if parsed, 0 if this is not a
 * POSIX class, -1 on error. */
static int parse_posix(parser *P, sv_ranges *r) {
    size_t start = P->pos, s, e, i;
    int neg = 0;
    if (peek_at(P, 1) != ':')
        return 0;
    s = P->pos + 2;
    if (s < P->len && P->p[s] == '^') {
        neg = 1;
        s++;
    }
    e = s;
    while (e < P->len && P->p[e] >= 'a' && P->p[e] <= 'z')
        e++;
    if (e + 1 >= P->len || P->p[e] != ':' || P->p[e + 1] != ']')
        return 0;
    for (i = 0; i < sizeof posix_classes / sizeof posix_classes[0]; i++) {
        const char *nm = posix_classes[i].name;
        if (strlen(nm) == e - s && memcmp(nm, P->p + s, e - s) == 0) {
            sv_ranges t = {0};
            const char *rg = posix_classes[i].ranges;
            int rc = 0;
            size_t k, n = strlen(rg);
            if (i == 2 || i == 4)
                rc = sv_ranges_add(&t, 0, 0); /* NUL is in ascii and cntrl */
            for (k = 0; k + 1 < n && !rc; k += 2)
                rc = sv_ranges_add(&t, (uint8_t)rg[k], (uint8_t)rg[k + 1]);
            if (!rc && neg)
                rc = sv_ranges_negate(&t);
            if (!rc)
                rc = sv_ranges_add_set(r, t.r, t.n);
            sv_ranges_free(&t);
            if (rc) {
                nomem(P);
                return -1;
            }
            P->pos = e + 2;
            return 1;
        }
    }
    {
        char buf[32];
        size_t n = e - s < sizeof buf - 1 ? e - s : sizeof buf - 1;
        memcpy(buf, P->p + s, n);
        buf[n] = '\0';
        perrf(P, SIEVE_ERR_SYNTAX, start, "unknown POSIX class '%s'", buf);
    }
    return -1;
}

static int parse_class(parser *P, sv_ranges *out);

/* Parse class items until ']' (not consumed). Handles && intersection. */
static int class_items(parser *P, sv_ranges *r, size_t open, int first) {
    for (;;) {
        uint32_t lo, hi;
        size_t item_start = P->pos;
        if (at_end(P)) {
            perr(P, SIEVE_ERR_SYNTAX, open, "unclosed character class (missing ']')");
            return -1;
        }
        if (peek(P) == ']' && !first)
            return 0;
        first = 0;
        if (peek(P) == '&' && peek_at(P, 1) == '&') {
            sv_ranges rhs = {0};
            P->pos += 2;
            if (class_items(P, &rhs, open, 0)) {
                sv_ranges_free(&rhs);
                return -1;
            }
            sv_ranges_canon(&rhs);
            if (sv_ranges_intersect(r, &rhs)) {
                sv_ranges_free(&rhs);
                nomem(P);
                return -1;
            }
            sv_ranges_free(&rhs);
            return 0;
        }
        if (peek(P) == '[') {
            int rc = parse_posix(P, r);
            if (rc < 0)
                return -1;
            if (rc > 0)
                continue;
            {
                sv_ranges sub = {0};
                if (parse_class(P, &sub)) {
                    sv_ranges_free(&sub);
                    return -1;
                }
                rc = sv_ranges_add_set(r, sub.r, sub.n);
                sv_ranges_free(&sub);
                if (rc) {
                    nomem(P);
                    return -1;
                }
                continue;
            }
        }
        if (peek(P) == '\\') {
            esc_result e;
            if (parse_escape(P, &e, 1)) {
                sv_ranges_free(&e.cls);
                return -1;
            }
            if (e.kind == ESC_CLASS) {
                int rc = sv_ranges_add_set(r, e.cls.r, e.cls.n);
                sv_ranges_free(&e.cls);
                if (rc) {
                    nomem(P);
                    return -1;
                }
                continue;
            }
            lo = e.cp;
        } else {
            lo = next_cp(P);
            if (lo == SV_INVALID_CP) {
                perr(P, SIEVE_ERR_SYNTAX, item_start, "invalid UTF-8 in pattern");
                return -1;
            }
        }
        hi = lo;
        if (peek(P) == '-' && peek_at(P, 1) != ']' && peek_at(P, 1) != -1) {
            size_t dash = P->pos;
            P->pos++;
            if (peek(P) == '\\') {
                esc_result e;
                if (parse_escape(P, &e, 1)) {
                    sv_ranges_free(&e.cls);
                    return -1;
                }
                if (e.kind == ESC_CLASS) {
                    /* [a-\d]: treat '-' literally. */
                    int rc = sv_ranges_add(r, lo, lo) || sv_ranges_add(r, '-', '-') ||
                             sv_ranges_add_set(r, e.cls.r, e.cls.n);
                    sv_ranges_free(&e.cls);
                    if (rc) {
                        nomem(P);
                        return -1;
                    }
                    continue;
                }
                hi = e.cp;
            } else if (peek(P) == '[' && peek_at(P, 1) == ':') {
                /* [a-[:digit:]]: treat '-' literally. */
                P->pos = dash;
                if (sv_ranges_add(r, lo, lo)) {
                    nomem(P);
                    return -1;
                }
                P->pos++;
                if (sv_ranges_add(r, '-', '-')) {
                    nomem(P);
                    return -1;
                }
                continue;
            } else {
                hi = next_cp(P);
                if (hi == SV_INVALID_CP) {
                    perr(P, SIEVE_ERR_SYNTAX, dash + 1, "invalid UTF-8 in pattern");
                    return -1;
                }
            }
            if (hi < lo) {
                perr(P, SIEVE_ERR_SYNTAX, item_start,
                     "invalid class range: the start is greater than the end");
                return -1;
            }
        }
        if (sv_ranges_add(r, lo, hi)) {
            nomem(P);
            return -1;
        }
    }
}

/* Parse a bracketed class with P->pos at '['. */
static int parse_class(parser *P, sv_ranges *out) {
    size_t open = P->pos;
    int neg = 0;
    if (++P->depth > MAX_DEPTH) {
        perr(P, SIEVE_ERR_SYNTAX, open, "pattern nests too deeply");
        return -1;
    }
    P->pos++;
    if (peek(P) == '^') {
        neg = 1;
        P->pos++;
    }
    if (class_items(P, out, open, 1))
        return -1;
    P->pos++; /* ']' */
    P->depth--;
    sv_ranges_canon(out);
    if ((P->flags & SIEVE_CASELESS) && sv_ranges_casefold(out)) {
        nomem(P);
        return -1;
    }
    if (neg && sv_ranges_negate(out)) {
        nomem(P);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Groups, repetition, alternation                                      */
/* ------------------------------------------------------------------ */

static sv_ast *parse_alt(parser *P);

static int parse_flags(parser *P, unsigned *flags, size_t start) {
    int neg = 0, after_neg = 0;
    for (;;) {
        unsigned bit;
        int c = peek(P);
        switch (c) {
        case 'i':
            bit = SIEVE_CASELESS;
            break;
        case 'm':
            bit = SIEVE_MULTILINE;
            break;
        case 's':
            bit = SIEVE_DOTALL;
            break;
        case 'x':
            bit = SIEVE_EXTENDED;
            break;
        case 'U':
            bit = SIEVE_UNGREEDY;
            break;
        case 'u':
            bit = SIEVE_ASCII;
            break;
        case '-':
            if (neg) {
                perr(P, SIEVE_ERR_SYNTAX, P->pos, "repeated '-' in flag group");
                return -1;
            }
            neg = 1;
            P->pos++;
            continue;
        case ':':
        case ')':
            if (neg && !after_neg) {
                perr(P, SIEVE_ERR_SYNTAX, P->pos, "flag negation without flags");
                return -1;
            }
            return 0;
        default:
            if (c == -1)
                perr(P, SIEVE_ERR_SYNTAX, start, "unclosed group (missing ')')");
            else
                perr(P, SIEVE_ERR_SYNTAX, P->pos, "unknown flag in group");
            return -1;
        }
        if (neg)
            after_neg = 1;
        /* 'u' is inverted: SIEVE_ASCII means Unicode is off. */
        if ((bit == SIEVE_ASCII) ? !neg : neg)
            *flags &= ~bit;
        else
            *flags |= bit;
        P->pos++;
    }
}

static int valid_name_char(int c, int first) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           (!first && c >= '0' && c <= '9');
}

/* Parse what follows '('; returns the group node (or an EMPTY node for flag
 * groups). *flag_only is set for (?flags) which change the enclosing flags. */
static sv_ast *parse_group(parser *P, int *flag_only) {
    size_t start = P->pos;
    char *name = NULL;
    unsigned saved = P->flags;
    int capture = 1;
    sv_ast *body, *g;
    *flag_only = 0;
    P->pos++; /* '(' */
    if (peek(P) == '?') {
        int c = peek_at(P, 1);
        P->pos++;
        if (c == '#') {
            while (!at_end(P) && peek(P) != ')')
                P->pos++;
            if (at_end(P)) {
                perr(P, SIEVE_ERR_SYNTAX, start, "unclosed comment group");
                return NULL;
            }
            P->pos++;
            *flag_only = 1;
            g = sv_ast_new(SV_AST_EMPTY);
            if (!g)
                nomem(P);
            return g;
        }
        if (c == '=' || c == '!' || (c == '<' && (peek_at(P, 1) == '=' || peek_at(P, 1) == '!'))) {
            perr(P, SIEVE_ERR_UNSUPPORTED, start,
                 "look-around is not supported: it cannot be combined with linear-time "
                 "matching in this engine");
            return NULL;
        }
        if (c == '>') {
            perr(P, SIEVE_ERR_UNSUPPORTED, start, "atomic groups are not supported");
            return NULL;
        }
        if (c == '(' || c == 'R' || c == '&' || c == '|' || (c >= '0' && c <= '9') ||
            (c == 'P' && (peek_at(P, 1) == '=' || peek_at(P, 1) == '>'))) {
            if (c == 'P' && peek_at(P, 1) == '=')
                perr(P, SIEVE_ERR_UNSUPPORTED, start,
                     "backreferences are not supported: matching them needs backtracking, "
                     "which can take exponential time");
            else
                perr(P, SIEVE_ERR_UNSUPPORTED, start,
                     "conditionals, recursion and branch reset groups are not supported");
            return NULL;
        }
        if (c == '<' || (c == 'P' && peek_at(P, 1) == '<')) {
            size_t ns, ne;
            uint32_t i;
            P->pos += c == 'P' ? 2 : 1;
            ns = P->pos;
            while (!at_end(P) && peek(P) != '>') {
                if (!valid_name_char(peek(P), P->pos == ns)) {
                    perr(P, SIEVE_ERR_SYNTAX, P->pos, "invalid character in group name");
                    return NULL;
                }
                P->pos++;
            }
            if (at_end(P)) {
                perr(P, SIEVE_ERR_SYNTAX, start, "unclosed group name (missing '>')");
                return NULL;
            }
            ne = P->pos;
            P->pos++;
            if (ne == ns) {
                perr(P, SIEVE_ERR_SYNTAX, ns, "empty group name");
                return NULL;
            }
            for (i = 0; i < P->names.len; i++) {
                const char *o = P->names.data[i];
                if (o && strlen(o) == ne - ns && memcmp(o, P->p + ns, ne - ns) == 0) {
                    perr(P, SIEVE_ERR_SYNTAX, ns, "duplicate group name");
                    return NULL;
                }
            }
            name = sv_strndup((const char *)P->p + ns, ne - ns);
            if (!name) {
                nomem(P);
                return NULL;
            }
        } else {
            unsigned f = P->flags;
            if (parse_flags(P, &f, start))
                return NULL;
            if (peek(P) == ')') {
                P->pos++;
                P->flags = f;
                *flag_only = 1;
                g = sv_ast_new(SV_AST_EMPTY);
                if (!g)
                    nomem(P);
                return g;
            }
            P->pos++; /* ':' */
            P->flags = f;
            capture = 0;
        }
    }
    if (capture) {
        uint32_t idx = ++P->ngroups;
        while (P->names.len < idx)
            if (SV_PUSH(P->names, (char *)NULL)) {
                free(name);
                nomem(P);
                return NULL;
            }
        if (SV_PUSH(P->names, name)) {
            free(name);
            nomem(P);
            return NULL;
        }
        name = NULL;
        g = sv_ast_new(SV_AST_GROUP);
        if (!g) {
            nomem(P);
            return NULL;
        }
        g->cap = idx;
    } else {
        g = NULL;
    }
    if (++P->depth > MAX_DEPTH) {
        sv_ast_free(g);
        perr(P, SIEVE_ERR_SYNTAX, start, "pattern nests too deeply");
        return NULL;
    }
    body = parse_alt(P);
    P->depth--;
    P->flags = saved;
    if (!body) {
        sv_ast_free(g);
        return NULL;
    }
    if (peek(P) != ')') {
        sv_ast_free(g);
        sv_ast_free(body);
        perr(P, SIEVE_ERR_SYNTAX, start, "unclosed group (missing ')')");
        return NULL;
    }
    P->pos++;
    if (!g)
        return body;
    if (sv_ast_push(g, body)) {
        sv_ast_free(g);
        nomem(P);
        return NULL;
    }
    return g;
}

/* Try to parse {n}, {n,}, {n,m} or {,m} at P->pos. Returns 1 on success, 0 if
 * the text is not a counted repetition, -1 on error. */
static int parse_counts(parser *P, uint32_t *min, uint32_t *max) {
    size_t p = P->pos + 1, start = P->pos;
    uint64_t a = 0, b = 0;
    int have_a = 0, have_b = 0, comma = 0;
    while (p < P->len && P->p[p] >= '0' && P->p[p] <= '9') {
        a = a * 10 + (uint64_t)(P->p[p] - '0');
        if (a > 100000)
            a = 100000;
        have_a = 1;
        p++;
    }
    if (p < P->len && P->p[p] == ',') {
        comma = 1;
        p++;
        while (p < P->len && P->p[p] >= '0' && P->p[p] <= '9') {
            b = b * 10 + (uint64_t)(P->p[p] - '0');
            if (b > 100000)
                b = 100000;
            have_b = 1;
            p++;
        }
    }
    if (p >= P->len || P->p[p] != '}' || (!have_a && !have_b))
        return 0;
    if (!have_a)
        a = 0;
    if (!comma)
        b = a;
    else if (!have_b)
        b = SV_REPEAT_INF;
    if (a > SV_MAX_REPEAT || (b != SV_REPEAT_INF && b > SV_MAX_REPEAT)) {
        perr(P, SIEVE_ERR_TOO_BIG, start, "repetition count too large (the limit is 1000)");
        return -1;
    }
    if (b < a) {
        perr(P, SIEVE_ERR_SYNTAX, start, "invalid repetition: the minimum exceeds the maximum");
        return -1;
    }
    *min = (uint32_t)a;
    *max = (uint32_t)b;
    P->pos = p + 1;
    return 1;
}

static int is_quant_start(parser *P) {
    int c = peek(P);
    if (c == '*' || c == '+' || c == '?')
        return 1;
    if (c == '{') {
        size_t save = P->pos;
        uint32_t a, b;
        int failed = P->failed;
        int rc = parse_counts(P, &a, &b);
        P->pos = save;
        if (rc < 0) {
            /* keep error */
            return -1;
        }
        P->failed = failed;
        return rc;
    }
    return 0;
}

/* Parse an optional quantifier after atom. Takes ownership of atom. */
static sv_ast *parse_quant(parser *P, sv_ast *atom) {
    int count = 0;
    for (;; count++) {
        uint32_t min, max;
        size_t qstart;
        int c, q;
        sv_ast *r;
        skip_space(P);
        q = is_quant_start(P);
        if (q < 0) {
            sv_ast_free(atom);
            return NULL;
        }
        if (q == 0)
            return atom;
        qstart = P->pos;
        c = peek(P);
        if (c == '{') {
            if (parse_counts(P, &min, &max) <= 0) {
                sv_ast_free(atom);
                return NULL;
            }
        } else {
            P->pos++;
            min = c == '+' ? 1 : 0;
            max = c == '?' ? 1 : SV_REPEAT_INF;
        }
        if (count > 0) {
            sv_ast_free(atom);
            perr(P, SIEVE_ERR_SYNTAX, qstart,
                 "nested repetition operator (wrap the expression in a group first)");
            return NULL;
        }
        r = sv_ast_new(SV_AST_REPEAT);
        if (!r) {
            sv_ast_free(atom);
            nomem(P);
            return NULL;
        }
        r->min = min;
        r->max = max;
        r->greedy = 1;
        if (peek(P) == '?') {
            r->greedy = 0;
            P->pos++;
        } else if (peek(P) == '+') {
            sv_ast_free(atom);
            sv_ast_free(r);
            perr(P, SIEVE_ERR_UNSUPPORTED, qstart, "possessive quantifiers are not supported");
            return NULL;
        }
        if (P->flags & SIEVE_UNGREEDY)
            r->greedy = !r->greedy;
        if (sv_ast_push(r, atom)) {
            sv_ast_free(r);
            nomem(P);
            return NULL;
        }
        atom = r;
    }
}

/* Parse one concatenation (stops at '|' or ')' or end). */
static sv_ast *parse_concat(parser *P) {
    sv_ast *cat = sv_ast_new(SV_AST_CONCAT);
    if (!cat) {
        nomem(P);
        return NULL;
    }
    for (;;) {
        sv_ast *atom = NULL;
        size_t start;
        int c;
        skip_space(P);
        if (at_end(P))
            break;
        start = P->pos;
        c = peek(P);
        if (c == '|' || c == ')')
            break;
        switch (c) {
        case '(': {
            int flag_only;
            atom = parse_group(P, &flag_only);
            if (atom && flag_only) {
                /* Flag groups and comments are not repeatable atoms. */
                sv_ast_free(atom);
                continue;
            }
            break;
        }
        case '[': {
            sv_ranges r = {0};
            if (parse_class(P, &r)) {
                sv_ranges_free(&r);
                break;
            }
            atom = mk_class(P, &r);
            break;
        }
        case '.': {
            sv_ranges r = {0};
            P->pos++;
            if ((P->flags & SIEVE_DOTALL)
                    ? sv_ranges_add(&r, 0, SV_MAX_CP)
                    : (sv_ranges_add(&r, 0, 9) || sv_ranges_add(&r, 11, SV_MAX_CP))) {
                sv_ranges_free(&r);
                nomem(P);
                break;
            }
            atom = mk_class(P, &r);
            break;
        }
        case '^':
            P->pos++;
            atom =
                mk_look(P, (P->flags & SIEVE_MULTILINE) ? SV_LOOK_START_LINE : SV_LOOK_START_TEXT);
            break;
        case '$':
            P->pos++;
            atom = mk_look(P, (P->flags & SIEVE_MULTILINE) ? SV_LOOK_END_LINE : SV_LOOK_END_TEXT);
            break;
        case '*':
        case '+':
        case '?':
            perr(P, SIEVE_ERR_SYNTAX, start, "repetition operator missing expression");
            break;
        case '{': {
            int q = is_quant_start(P);
            if (q > 0)
                perr(P, SIEVE_ERR_SYNTAX, start, "repetition operator missing expression");
            else if (q == 0) {
                P->pos++;
                atom = mk_literal(P, '{');
            }
            break;
        }
        case '\\': {
            esc_result e;
            if (parse_escape(P, &e, 0)) {
                sv_ranges_free(&e.cls);
                break;
            }
            if (e.kind == ESC_CHAR) {
                atom = mk_literal(P, e.cp);
            } else if (e.kind == ESC_CLASS) {
                if ((P->flags & SIEVE_CASELESS) && sv_ranges_casefold(&e.cls)) {
                    sv_ranges_free(&e.cls);
                    nomem(P);
                    break;
                }
                atom = mk_class(P, &e.cls);
            } else if (e.kind == ESC_LOOK) {
                atom = mk_look(P, e.look);
            } else {
                /* \Q...\E: literal text; only the last character can be
                 * repeated. */
                sv_ast *last = NULL;
                int ok = 1;
                while (!at_end(P)) {
                    size_t cs = P->pos;
                    uint32_t cp;
                    if (peek(P) == '\\' && peek_at(P, 1) == 'E') {
                        P->pos += 2;
                        break;
                    }
                    cp = next_cp(P);
                    if (cp == SV_INVALID_CP) {
                        perr(P, SIEVE_ERR_SYNTAX, cs, "invalid UTF-8 in pattern");
                        ok = 0;
                        break;
                    }
                    if (last && sv_ast_push(cat, last)) {
                        last = NULL;
                        nomem(P);
                        ok = 0;
                        break;
                    }
                    last = mk_literal(P, cp);
                    if (!last) {
                        ok = 0;
                        break;
                    }
                }
                if (!ok) {
                    sv_ast_free(last);
                    break;
                }
                if (!last)
                    continue;
                atom = last;
            }
            break;
        }
        default: {
            uint32_t cp = next_cp(P);
            if (cp == SV_INVALID_CP) {
                perr(P, SIEVE_ERR_SYNTAX, start, "invalid UTF-8 in pattern");
                break;
            }
            atom = mk_literal(P, cp);
            break;
        }
        }
        if (!atom) {
            sv_ast_free(cat);
            if (!P->failed)
                nomem(P);
            return NULL;
        }
        atom = parse_quant(P, atom);
        if (!atom) {
            sv_ast_free(cat);
            return NULL;
        }
        if (sv_ast_push(cat, atom)) {
            sv_ast_free(cat);
            nomem(P);
            return NULL;
        }
    }
    return cat;
}

static sv_ast *parse_alt(parser *P) {
    sv_ast *alt = NULL, *first = parse_concat(P);
    if (!first)
        return NULL;
    while (peek(P) == '|') {
        sv_ast *next;
        P->pos++;
        if (!alt) {
            alt = sv_ast_new(SV_AST_ALT);
            if (!alt || sv_ast_push(alt, first)) {
                sv_ast_free(alt);
                nomem(P);
                return NULL;
            }
        }
        next = parse_concat(P);
        if (!next) {
            sv_ast_free(alt);
            return NULL;
        }
        if (sv_ast_push(alt, next)) {
            sv_ast_free(alt);
            nomem(P);
            return NULL;
        }
    }
    return alt ? alt : first;
}

int sv_parse(const char *pattern, size_t len, unsigned flags, sv_parsed *out, sieve_error *err) {
    parser P;
    sv_ast *root;
    size_t i;
    memset(&P, 0, sizeof P);
    memset(out, 0, sizeof *out);
    P.p = (const uint8_t *)pattern;
    P.len = len;
    P.flags = flags;
    P.err = err;
    if (SV_PUSH(P.names, (char *)NULL)) {
        sv_set_error(err, SIEVE_ERR_NOMEM, 0, "out of memory");
        return -1;
    }
    if (flags & SIEVE_LITERAL) {
        root = sv_ast_new(SV_AST_CONCAT);
        if (!root)
            nomem(&P);
        while (root && !at_end(&P)) {
            size_t cs = P.pos;
            uint32_t cp = next_cp(&P);
            if (cp == SV_INVALID_CP) {
                perr(&P, SIEVE_ERR_SYNTAX, cs, "invalid UTF-8 in pattern");
                sv_ast_free(root);
                root = NULL;
                break;
            }
            if (sv_ast_push(root, mk_literal(&P, cp))) {
                if (!P.failed)
                    nomem(&P);
                sv_ast_free(root);
                root = NULL;
            }
        }
    } else {
        root = parse_alt(&P);
        if (root && !at_end(&P)) {
            /* Only ')' can stop the top level early. */
            perr(&P, SIEVE_ERR_SYNTAX, P.pos, "unmatched ')'");
            sv_ast_free(root);
            root = NULL;
        }
    }
    if (!root) {
        for (i = 0; i < P.names.len; i++)
            free(P.names.data[i]);
        SV_FREE(P.names);
        if (err && err->code == SIEVE_OK)
            sv_set_error(err, SIEVE_ERR_NOMEM, P.pos, "out of memory");
        return -1;
    }
    out->root = root;
    out->ngroups = P.ngroups;
    out->names = P.names.data;
    return 0;
}

void sv_parsed_free(sv_parsed *p) {
    uint32_t i;
    sv_ast_free(p->root);
    if (p->names) {
        for (i = 0; i <= p->ngroups; i++)
            free(p->names[i]);
        free(p->names);
    }
    memset(p, 0, sizeof *p);
}
