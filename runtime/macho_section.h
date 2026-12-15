#ifndef PRISMIO_MACHO_SECTION_H
#define PRISMIO_MACHO_SECTION_H

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *start;
    const char *end;
} MachOSectionField;

static MachOSectionField macho_section_field(const char *start, const char *end) {
    const char *whitespace = " \t\n\r\f\v";
    while (start < end && strchr(whitespace, *start)) start++;
    while (start < end && strchr(whitespace, end[-1])) end--;
    return (MachOSectionField){start, end};
}

static int macho_section_matches(MachOSectionField field, const char *value) {
    return (size_t)(field.end - field.start) == strlen(value) &&
        !memcmp(field.start, value, (size_t)(field.end - field.start));
}

static int macho_section_known(MachOSectionField field, const char *const values[], size_t count) {
    for (size_t index = 0; index < count; index++) {
        if (macho_section_matches(field, values[index])) return 1;
    }
    return 0;
}

static int macho_section_stub_size_valid(MachOSectionField field) {
    const char *start = field.start;
    if (start == field.end || *start < '0' || *start > '9') return 0;

    // LLVM's unsigned integer reader also accepts explicit binary and octal prefixes.
    int radix = 0;
    if (field.end - start >= 2 && start[0] == '0') {
        if (start[1] == 'b' || start[1] == 'B') radix = 2;
        if (start[1] == 'o') radix = 8;
        if (radix) start += 2;
    }
    if (start == field.end || *start < '0' || *start > '9') return 0;
    char *end;
    errno = 0;
    unsigned long size = strtoul(start, &end, radix);
    return end == field.end && errno != ERANGE && size <= UINT_MAX;
}

// LLVM-C does not expose MCSectionMachO::ParseSectionSpecifier. Keep these
// assembly spellings in sync with that parser when updating the pinned LLVM.
static int macho_section_specifier_valid(const char *name) {
    static const char *const types[] = {
        "regular", "zerofill", "cstring_literals", "4byte_literals", "8byte_literals",
        "literal_pointers", "non_lazy_symbol_pointers", "lazy_symbol_pointers",
        "symbol_stubs", "mod_init_funcs", "mod_term_funcs", "coalesced", "interposing",
        "16byte_literals", "thread_local_regular", "thread_local_zerofill",
        "thread_local_variables", "thread_local_variable_pointers",
        "thread_local_init_function_pointers",
    };
    static const char *const attributes[] = {
        "pure_instructions", "no_toc", "strip_static_syms", "no_dead_strip",
        "live_support", "self_modifying_code", "debug", "none",
    };

    const char *limit = name + strlen(name);
    MachOSectionField fields[5];
    for (size_t index = 0; index < sizeof(fields) / sizeof(fields[0]); index++) {
        const char *comma = strchr(name, ',');
        fields[index] = macho_section_field(name, comma ? comma : limit);
        if (index == 4 && comma) return 0;
        name = comma ? comma + 1 : limit;
    }
    for (size_t index = 0; index < 2; index++) {
        if (fields[index].start == fields[index].end || fields[index].end - fields[index].start > 16)
            return 0;
    }

    MachOSectionField type = fields[2], attrs = fields[3], size = fields[4];
    if (type.start == type.end) return attrs.start == attrs.end && size.start == size.end;
    if (!macho_section_known(type, types, sizeof(types) / sizeof(types[0]))) return 0;
    if (attrs.start != attrs.end) {
        const char *start = attrs.start;
        for (;;) {
            const char *plus = memchr(start, '+', (size_t)(attrs.end - start));
            MachOSectionField attribute = macho_section_field(start, plus ? plus : attrs.end);
            if (!macho_section_known(attribute, attributes, sizeof(attributes) / sizeof(attributes[0])))
                return 0;
            if (!plus) break;
            start = plus + 1;
        }
    }

    if (!macho_section_matches(type, "symbol_stubs")) return size.start == size.end;
    return attrs.start != attrs.end && macho_section_stub_size_valid(size);
}

#endif
