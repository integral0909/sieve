/* Test runner: runs one named suite or all of them. */
#include <stdio.h>
#include <string.h>

#include "testutil.h"

long t_checks;
long t_failures;

void test_parse(void);
void test_cases(void);
void test_literal(void);
void test_api(void);
void test_patho(void);

static const struct {
    const char *name;
    void (*fn)(void);
} suites[] = {
    {"parse", test_parse}, {"cases", test_cases}, {"literal", test_literal},
    {"api", test_api},     {"patho", test_patho},
};

int main(int argc, char **argv) {
    size_t i;
    int ran = 0;
    for (i = 0; i < sizeof suites / sizeof suites[0]; i++) {
        if (argc > 1 && strcmp(argv[1], suites[i].name) != 0)
            continue;
        long before = t_failures;
        suites[i].fn();
        printf("suite %-10s %s\n", suites[i].name, t_failures == before ? "ok" : "FAILED");
        ran++;
    }
    if (!ran) {
        fprintf(stderr, "unknown suite\n");
        return 2;
    }
    printf("%ld checks, %ld failures\n", t_checks, t_failures);
    return t_failures ? 1 : 0;
}
