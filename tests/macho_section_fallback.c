#include <stdio.h>

#include "macho_section.h"

int main(void) {
    static const struct {
        const char *specifier;
        int valid;
    } cases[] = {
        {"__TEXT,__entry", 1},
        {"__0123456789abcd,__entry", 1},
        {"__TEXT,__entry,regular", 1},
        {" __TEXT , __entry , regular , pure_instructions + no_dead_strip ", 1},
        {"__TEXT,__literal,cstring_literals", 1},
        {"__DATA,__thread,thread_local_regular", 1},
        {"__TEXT,__stubs,symbol_stubs,none,12", 1},
        {"__TEXT,__stubs,symbol_stubs,pure_instructions,0x10", 1},
        {"__TEXT,__stubs,symbol_stubs,none,0b1100", 1},
        {"__TEXT,__stubs,symbol_stubs,none,0o14", 1},
        {"__TEXT,__stubs,symbol_stubs,none,014", 1},
        {"__TEXT,__entry,regular,,", 1},
        {"__TEXT", 0},
        {"__0123456789abcde,__entry", 0},
        {"__TEXT,", 0},
        {"__TEXT,__entry,unknown_type", 0},
        {"__TEXT,__entry,,pure_instructions", 0},
        {"__TEXT,__entry,regular,unknown_attribute", 0},
        {"__TEXT,__entry,regular,pure_instructions+unknown_attribute", 0},
        {"__TEXT,__entry,regular,pure_instructions+", 0},
        {"__TEXT,__entry,regular,none,12", 0},
        {"__TEXT,__entry,regular,none,,extra", 0},
        {"__TEXT,__stubs,symbol_stubs", 0},
        {"__TEXT,__stubs,symbol_stubs,none", 0},
        {"__TEXT,__stubs,symbol_stubs,,12", 0},
        {"__TEXT,__stubs,symbol_stubs,none,-1", 0},
        {"__TEXT,__stubs,symbol_stubs,none,0b2", 0},
        {"__TEXT,__stubs,symbol_stubs,none,12bytes", 0},
        {"__TEXT,__stubs,symbol_stubs,none,4294967296", 0},
    };
    int failed = 0;
    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index++) {
        int actual = macho_section_specifier_valid(cases[index].specifier);
        if (actual != cases[index].valid) {
            fprintf(stderr, "%s: expected %d, got %d\n", cases[index].specifier, cases[index].valid, actual);
            failed = 1;
        }
    }
    if (!failed) printf("Mach-O LLVM-C fallback: %zu cases passed\n", sizeof(cases) / sizeof(cases[0]));
    return failed;
}
