#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <stddef.h>

void  mem_init(size_t default_arena_size, size_t page_size);
void *mem_alloc(size_t size);
void  mem_free(void *ptr);
void *mem_realloc(void *ptr, size_t size);
void  mem_show(void);

#endif
