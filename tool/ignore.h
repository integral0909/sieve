/* .gitignore and .ignore rules. */
#ifndef SV_IGNORE_H
#define SV_IGNORE_H

#include <stddef.h>

typedef struct {
    char *pat;
    size_t len;
    int negate;
    int dir_only;
    int anchored; /* matched against the path relative to the file's dir */
} ig_rule;

typedef struct {
    char *base; /* directory of the ignore file, relative to the search root,
                   "" for the root itself, else ending in '/' */
    ig_rule *rules;
    size_t n;
} ig_file;

/* Parse rules from text (the contents of an ignore file). */
int ig_parse(ig_file *f, const char *base, const char *text, size_t len);

/* Load .gitignore and .ignore from dir. Returns NULL if neither exists. */
ig_file *ig_load(const char *dir, const char *base);
void ig_free(ig_file *f);

/* Decide for relpath (relative to the search root, '/' separated).
 * Returns 1 = ignored, -1 = explicitly not ignored (negated rule), 0 = no
 * rule matched. */
int ig_match(const ig_file *f, const char *relpath, int is_dir);

#endif
