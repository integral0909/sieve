/* .gitignore and .ignore rules. */
#include "ignore.h"

#include <stdlib.h>
#include <string.h>

#include "glob.h"
#include "platform.h"

static int add_rule(ig_file *f, const char *line, size_t len) {
    ig_rule r;
    ig_rule *nr;
    size_t i;
    memset(&r, 0, sizeof r);
    /* Trailing spaces are dropped unless escaped. */
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t') &&
           !(len > 1 && line[len - 2] == '\\'))
        len--;
    if (len == 0 || line[0] == '#')
        return 0;
    if (line[0] == '!') {
        r.negate = 1;
        line++;
        len--;
    } else if (line[0] == '\\' && len > 1 && (line[1] == '!' || line[1] == '#')) {
        line++;
        len--;
    }
    if (len > 0 && line[len - 1] == '/') {
        r.dir_only = 1;
        len--;
    }
    if (len == 0)
        return 0;
    for (i = 0; i < len; i++)
        if (line[i] == '/')
            r.anchored = 1;
    if (line[0] == '/') {
        line++;
        len--;
    } else if (len > 3 && memcmp(line, "**/", 3) == 0) {
        /* "**" followed by a slash still matches at any depth. */
        r.anchored = 1;
    }
    r.pat = (char *)malloc(len + 1);
    if (!r.pat)
        return -1;
    memcpy(r.pat, line, len);
    r.pat[len] = '\0';
    r.len = len;
    nr = (ig_rule *)realloc(f->rules, (f->n + 1) * sizeof *nr);
    if (!nr) {
        free(r.pat);
        return -1;
    }
    f->rules = nr;
    f->rules[f->n++] = r;
    return 0;
}

int ig_parse(ig_file *f, const char *base, const char *text, size_t len) {
    size_t i = 0;
    size_t bl = strlen(base);
    if (!f->base) {
        f->base = (char *)malloc(bl + 1);
        if (!f->base)
            return -1;
        memcpy(f->base, base, bl + 1);
    }
    while (i < len) {
        const char *nl = (const char *)memchr(text + i, '\n', len - i);
        size_t e = nl ? (size_t)(nl - text) : len, l = e - i;
        if (l > 0 && text[i + l - 1] == '\r')
            l--;
        if (add_rule(f, text + i, l))
            return -1;
        i = e + 1;
    }
    return 0;
}

ig_file *ig_load(const char *dir, const char *base) {
    static const char *names[] = {".gitignore", ".ignore"};
    ig_file *f = NULL;
    size_t k, dl = strlen(dir);
    for (k = 0; k < 2; k++) {
        size_t nl = strlen(names[k]);
        char *path = (char *)malloc(dl + nl + 2), *buf, err[64];
        size_t len;
        if (!path)
            break;
        memcpy(path, dir, dl);
        path[dl] = '/';
        memcpy(path + dl + 1, names[k], nl + 1);
        if (plat_path_type(path) == PLAT_FILE &&
            plat_read_file(path, &buf, &len, err, sizeof err) == 0) {
            if (!f)
                f = (ig_file *)calloc(1, sizeof *f);
            if (f)
                ig_parse(f, base, buf, len);
            free(buf);
        }
        free(path);
    }
    return f;
}

void ig_free(ig_file *f) {
    size_t i;
    if (!f)
        return;
    for (i = 0; i < f->n; i++)
        free(f->rules[i].pat);
    free(f->rules);
    free(f->base);
    free(f);
}

int ig_match(const ig_file *f, const char *relpath, int is_dir) {
    size_t bl = strlen(f->base), i;
    const char *rel, *name;
    if (strncmp(relpath, f->base, bl) != 0)
        return 0;
    rel = relpath + bl;
    name = strrchr(rel, '/');
    name = name ? name + 1 : rel;
    for (i = f->n; i-- > 0;) {
        const ig_rule *r = &f->rules[i];
        int m;
        if (r->dir_only && !is_dir)
            continue;
        if (r->anchored)
            m = glob_match(r->pat, r->len, rel, strlen(rel));
        else
            m = glob_match(r->pat, r->len, name, strlen(name));
        if (m)
            return r->negate ? -1 : 1;
    }
    return 0;
}
