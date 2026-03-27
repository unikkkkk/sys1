#include "allocator.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>


static uint32_t compute_checksum(const void *data, size_t len) {
    uint32_t sum = 0;
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        sum = sum * 31 + p[i];
    }
    return sum;
}

#define MAX_ALLOCS 4096

typedef struct {
    void    *ptr;
    size_t   size;
    uint32_t checksum;
} alloc_record_t;

static alloc_record_t records[MAX_ALLOCS];
static int num_records = 0;

static void fill_block(alloc_record_t *r) {
    unsigned char *p = (unsigned char *)r->ptr;
    for (size_t i = 0; i < r->size; i++) {
        p[i] = (unsigned char)((i * 7 + 13) ^ (r->size & 0xFF));
    }
    r->checksum = compute_checksum(r->ptr, r->size);
}

static int verify_block(alloc_record_t *r) {
    uint32_t cs = compute_checksum(r->ptr, r->size);
    if (cs != r->checksum) {
        printf("FAIL: checksum mismatch at %p (size=%zu)\n", r->ptr, r->size);
        return 0;
    }
    return 1;
}


static unsigned int rng_state = 12345;

static unsigned int my_rand(void) {
    rng_state = rng_state * 1103515245 + 12345;
    return (rng_state >> 16) & 0x7FFF;
}

static size_t random_size(void) {
    unsigned int r = my_rand();
    if (r % 20 == 0) {
        return 50000 + (my_rand() % 450000);
    }
    return 1 + (my_rand() % 4096);
}

static int verify_all(void) {
    int ok = 1;
    for (int i = 0; i < num_records; i++) {
        if (!verify_block(&records[i])) ok = 0;
    }
    return ok;
}

static void test_basic(void) {
    printf("TEST BASIC:\n\n");

    // Test 1 and 2: Basic & Multiple allocations
    void *a = mem_alloc(100);
    printf("alloc(100) = %p\n", a);
    if (!a) { printf("FAIL: alloc returned NULL\n"); return; }
    if ((uintptr_t)a % 16 != 0) printf("FAIL: pointer not aligned to 16\n");
    memset(a, 0xAA, 100);

    void *b = mem_alloc(200);
    printf("alloc(200) = %p\n", b);

    // Test 3: Realloc (grow)
    void *c = mem_realloc(a, 300);
    printf("realloc(a, 300) = %p\n", c);

    unsigned char *p = (unsigned char *)c;
    int ok = 1;
    for (int i = 0; i < 100; i++) {
        if (p[i] != 0xAA) { ok = 0; break; }
    }
    printf("realloc(grow) preserved data: %s\n", ok ? "PASS" : "FAIL");

    // Test 4: Realloc (shrink)
    void *d = mem_realloc(c, 50);
    printf("realloc(c, 50) = %p (shrink)\n", d);
    p = (unsigned char *)d;
    ok = 1;
    for (int i = 0; i < 50; i++) {
        if (p[i] != 0xAA) { ok = 0; break; }
    }
    printf("realloc(shrink) preserved data: %s\n", ok ? "PASS" : "FAIL");

    // Test 5: Large allocation
    void *large = mem_alloc(1024 * 64);
    printf("alloc(64KB) = %p (large allocation)\n", large);
    if (large) mem_free(large);

    // Test 6: Edge cases
    void *edge1 = mem_alloc(0);
    printf("alloc(0) = %p\n", edge1);
    if (edge1) mem_free(edge1);

    void *edge2 = mem_realloc(NULL, 128);
    printf("realloc(NULL, 128) = %p\n", edge2);
    if (edge2) mem_free(edge2);

    printf("\nFreeing remaining basic blocks...\n");
    mem_free(b);
    mem_free(d);

    mem_show();
    printf("TEST_BASIC DONE\n\n");
}

static void test_random(int iterations) {
    printf("TEST_RANDOM (%d iterations)\n", iterations);
    num_records = 0;
    int errors = 0;

    for (int i = 0; i < iterations; i++) {
        if (i > 0 && i % 10000 == 0) {
            printf("  [%d] sweep verify... ", i);
            if (verify_all()) printf("OK\n");
            else { printf("ERRORS\n"); errors++; }
        }

        int op = my_rand() % 100;

        if (op < 40 || num_records == 0) {
            if (num_records >= MAX_ALLOCS) continue;
            size_t sz = random_size();
            void *ptr = mem_alloc(sz);
            if (!ptr) continue;

            if ((uintptr_t)ptr % 16 != 0) {
                printf("FAIL: unaligned pointer %p at iter %d\n", ptr, i);
                errors++;
            }

            records[num_records].ptr = ptr;
            records[num_records].size = sz;
            fill_block(&records[num_records]);
            num_records++;

        } else if (op < 70) {
            int idx = my_rand() % num_records;
            if (!verify_block(&records[idx])) errors++;
            mem_free(records[idx].ptr);
            records[idx] = records[num_records - 1];
            num_records--;

        } else {
            int idx = my_rand() % num_records;
            if (!verify_block(&records[idx])) errors++;

            size_t old_sz = records[idx].size;
            size_t new_sz = random_size();
            void *new_ptr = mem_realloc(records[idx].ptr, new_sz);
            if (!new_ptr) continue;

            if ((uintptr_t)new_ptr % 16 != 0) {
                printf("FAIL: unaligned realloc pointer %p at iter %d\n", new_ptr, i);
                errors++;
            }

            size_t preserved = old_sz < new_sz ? old_sz : new_sz;
            unsigned char *p = (unsigned char *)new_ptr;
            for (size_t j = 0; j < preserved; j++) {
                unsigned char expected = (unsigned char)((j * 7 + 13) ^ (old_sz & 0xFF));
                if (p[j] != expected) {
                    printf("FAIL: realloc data corruption at byte %zu (expected 0x%02X, got 0x%02X) iter %d\n",
                           j, expected, p[j], i);
                    errors++;
                    break;
                }
            }

            records[idx].ptr = new_ptr;
            records[idx].size = new_sz;
            fill_block(&records[idx]);
        }
    }

    printf("  \nFinal sweep verify... \n");
    if (verify_all()) printf("OK\n");
    else { printf("ERRORS\n"); errors++; }

    printf("  Freeing %d remaining blocks...\n", num_records); fflush(stdout);
    for (int i = 0; i < num_records; i++) {
        if (num_records < 20 || i % 100 == 0) {
            printf("    [%d/%d] ptr=%p size=%zu\n", i, num_records, records[i].ptr, records[i].size);
            fflush(stdout);
        }
        if (!verify_block(&records[i])) errors++;
        mem_free(records[i].ptr);
    }
    num_records = 0;

    printf("  \nAfter freeing all:\n\n");
    mem_show();

    printf("TEST_RANDOM FINISHED: %s (%d errors)\n\n",
           errors == 0 ? "PASS" : "FAIL", errors);
}


int main(void) {
    mem_init(256 * 1024, 4096);

    test_basic();
    test_random(100000);

    return 0;
}
