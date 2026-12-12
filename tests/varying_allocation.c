// Exercise declaration emission when growth fails, without adding allocator hooks to the runtime.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static int fail_growth;
static unsigned growth_calls;

static void *test_realloc(void *memory, size_t bytes) {
    growth_calls++;
    if (fail_growth) return NULL;
    return realloc(memory, bytes);
}

#define realloc test_realloc
#include "../runtime/vk_varying.c"
#undef realloc

int main(void) {
    Module module = {.bound = 1, .next = 1};
    module.id = calloc(1, sizeof *module.id);
    assert(module.id);
    Words *declarations = &module.declarations;
    declarations->cap = 66;
    declarations->n = 65;
    declarations->p = malloc(declarations->cap * sizeof *declarations->p);
    assert(declarations->p);
    for (size_t i = 0; i < declarations->n; i++) declarations->p[i] = 1u << 16;
    declarations->p[65] = 0xabcdef01;

    fail_growth = 1;
    pointer(&module, PRIVATE, 4);
    assert(declarations->failed);
    assert(declarations->n == 65);
    assert(declarations->p[65] == 0xabcdef01);
    assert(growth_calls == 1);
    // A later request still scans the declarations, so the failed instruction must leave no partial header.
    pointer(&module, INPUT, 5);
    assert(declarations->n == 65);
    assert(growth_calls == 1);

    fail_growth = 0;
    declarations->failed = 0;
    uint32_t id = pointer(&module, PRIVATE, 4);
    assert(declarations->n == 69);
    assert(declarations->p[65] == ((4u << 16) | POINTER));
    assert(pointer(&module, PRIVATE, 4) == id);
    assert(declarations->n == 69);

    // Initial allocation failure must likewise leave an empty stream that can be scanned safely.
    free(declarations->p);
    *declarations = (Words){0};
    fail_growth = 1;
    pointer(&module, PRIVATE, 4);
    assert(declarations->failed && declarations->n == 0 && declarations->p == NULL);
    pointer(&module, INPUT, 5);
    free(module.id);
    puts("declaration allocation failure regression passed");
    return 0;
}
