#include "allocator.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>

/* Platform abstraction */

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>

  static void *os_alloc(size_t size) {
      return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  }
  static void os_free(void *ptr, size_t size) {
      (void)size;
      VirtualFree(ptr, 0, MEM_RELEASE);
  }
  static void os_decommit(void *ptr, size_t size) {
      VirtualAlloc(ptr, size, MEM_RESET, PAGE_READWRITE);
  }
#else
  #include <sys/mman.h>
  #include <unistd.h>

  static void *os_alloc(size_t size) {
      void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      return (p == MAP_FAILED) ? NULL : p;
  }
  static void os_free(void *ptr, size_t size) {
      munmap(ptr, size);
  }
  static void os_decommit(void *ptr, size_t size) {
      madvise(ptr, size, MADV_DONTNEED);
  }
#endif

/* Constants */

#define ALIGNMENT       16
#define ALIGN_UP(x, a)  (((x) + (a) - 1) & ~((a) - 1))

#define FLAG_OCCUPIED   ((size_t)1)
#define FLAG_FIRST      ((size_t)2)
#define FLAG_LAST       ((size_t)1)
#define SIZE_MASK       (~(size_t)(ALIGNMENT - 1))

#define GET_SIZE(field)     ((field) & SIZE_MASK)
#define HEADER_SIZE         (sizeof(block_header_t))

/* Data structures */

typedef struct block_header {
    size_t curr_size;   /* payload size | flags */
    size_t prev_size;
} block_header_t;

typedef struct avl_node {
    struct avl_node *left;
    struct avl_node *right;
    struct avl_node *parent;
    int              height;
    struct avl_node *next;
    struct avl_node *prev;
} avl_node_t;

#define MIN_PAYLOAD  (sizeof(avl_node_t))
#define MIN_BLOCK    (HEADER_SIZE + MIN_PAYLOAD)

typedef struct arena_header {
    struct arena_header *next;
    struct arena_header *prev;
    size_t               total_size;
    int                  is_large;
    size_t               used_blocks;
} arena_header_t;

#define ARENA_HDR_PAD  ALIGN_UP(sizeof(arena_header_t), ALIGNMENT)

/* Global state */

static struct {
    arena_header_t *arena_list;
    avl_node_t     *free_tree;
    size_t          default_arena_size;
    size_t          page_size;
} g;

/* Block navigation */

static inline size_t blk_size(block_header_t *h) {
    return GET_SIZE(h->curr_size);
}

static inline int blk_occupied(block_header_t *h) {
    return (h->curr_size & FLAG_OCCUPIED) != 0;
}

static inline int blk_first(block_header_t *h) {
    return (h->curr_size & FLAG_FIRST) != 0;
}

static inline int blk_last(block_header_t *h) {
    return (h->prev_size & FLAG_LAST) != 0;
}

static inline void *blk_payload(block_header_t *h) {
    return (char *)h + HEADER_SIZE;
}

static inline block_header_t *payload_to_hdr(void *ptr) {
    return (block_header_t *)((char *)ptr - HEADER_SIZE);
}

static inline block_header_t *next_block(block_header_t *h) {
    if (blk_last(h)) return NULL;
    return (block_header_t *)((char *)h + HEADER_SIZE + blk_size(h));
}

static inline block_header_t *prev_block(block_header_t *h) {
    if (blk_first(h)) return NULL;
    size_t ps = GET_SIZE(h->prev_size);
    return (block_header_t *)((char *)h - HEADER_SIZE - ps);
}

static inline arena_header_t *arena_of(block_header_t *h) {
    uintptr_t addr = (uintptr_t)h;
    for (arena_header_t *a = g.arena_list; a; a = a->next) {
        uintptr_t start = (uintptr_t)a;
        if (addr >= start && addr < start + a->total_size)
            return a;
    }
    return NULL;
}

static inline block_header_t *arena_first_block(arena_header_t *a) {
    return (block_header_t *)((char *)a + ARENA_HDR_PAD);
}

/* AVL tree */

static inline avl_node_t *blk_to_node(block_header_t *h) {
    return (avl_node_t *)blk_payload(h);
}

static inline block_header_t *node_to_blk(avl_node_t *n) {
    return (block_header_t *)((char *)n - HEADER_SIZE);
}

static inline size_t node_key(avl_node_t *n) {
    return blk_size(node_to_blk(n));
}

static inline int avl_height(avl_node_t *n) {
    return n ? n->height : 0;
}

static inline void avl_update_height(avl_node_t *n) {
    int lh = avl_height(n->left);
    int rh = avl_height(n->right);
    n->height = 1 + (lh > rh ? lh : rh);
}

static inline int avl_balance(avl_node_t *n) {
    return avl_height(n->left) - avl_height(n->right);
}

static void avl_replace_child(avl_node_t *parent, avl_node_t *old_child,
                               avl_node_t *new_child, avl_node_t **root) {
    if (!parent) {
        *root = new_child;
    } else if (parent->left == old_child) {
        parent->left = new_child;
    } else {
        parent->right = new_child;
    }
    if (new_child) new_child->parent = parent;
}

static avl_node_t *avl_rotate_right(avl_node_t *y, avl_node_t **root) {
    avl_node_t *x = y->left;
    avl_node_t *t = x->right;
    avl_replace_child(y->parent, y, x, root);
    x->right = y; y->parent = x;
    y->left = t;  if (t) t->parent = y;
    avl_update_height(y);
    avl_update_height(x);
    return x;
}

static avl_node_t *avl_rotate_left(avl_node_t *x, avl_node_t **root) {
    avl_node_t *y = x->right;
    avl_node_t *t = y->left;
    avl_replace_child(x->parent, x, y, root);
    y->left = x; x->parent = y;
    x->right = t; if (t) t->parent = x;
    avl_update_height(x);
    avl_update_height(y);
    return y;
}

static void avl_rebalance(avl_node_t *n, avl_node_t **root) {
    while (n) {
        avl_update_height(n);
        int bal = avl_balance(n);
        avl_node_t *p = n->parent;
        if (bal > 1) {
            if (avl_balance(n->left) < 0)
                avl_rotate_left(n->left, root);
            avl_rotate_right(n, root);
        } else if (bal < -1) {
            if (avl_balance(n->right) > 0)
                avl_rotate_right(n->right, root);
            avl_rotate_left(n, root);
        }
        n = p;
    }
}

static void avl_insert(avl_node_t **root, avl_node_t *node) {
    size_t key = node_key(node);
    memset(node, 0, sizeof(avl_node_t));
    node->height = 1;

    if (!*root) {
        *root = node;
        return;
    }

    avl_node_t *cur = *root;
    for (;;) {
        size_t ck = node_key(cur);
        if (key == ck) {
            node->next = cur->next;
            node->prev = cur;
            if (cur->next) cur->next->prev = node;
            cur->next = node;
            node->left = NULL;
            node->right = NULL;
            node->parent = NULL;
            node->height = 0;
            return;
        }
        if (key < ck) {
            if (!cur->left) {
                cur->left = node;
                node->parent = cur;
                break;
            }
            cur = cur->left;
        } else {
            if (!cur->right) {
                cur->right = node;
                node->parent = cur;
                break;
            }
            cur = cur->right;
        }
    }
    avl_rebalance(node->parent, root);
}

static void avl_remove(avl_node_t **root, avl_node_t *node) {
    if (node->prev != NULL) {
        node->prev->next = node->next;
        if (node->next) node->next->prev = node->prev;
        return;
    }

    if (node->next != NULL) {
        avl_node_t *rep = node->next;
        rep->prev = NULL;
        /* Copy tree links to replacement */
        rep->left = node->left;
        rep->right = node->right;
        rep->parent = node->parent;
        rep->height = node->height;
        if (rep->left)  rep->left->parent = rep;
        if (rep->right) rep->right->parent = rep;
        avl_replace_child(node->parent, node, rep, root);
        return;
    }

    avl_node_t *rebalance_start;

    if (!node->left && !node->right) {
        rebalance_start = node->parent;
        avl_replace_child(node->parent, node, NULL, root);
    } else if (!node->left || !node->right) {
        avl_node_t *child = node->left ? node->left : node->right;
        rebalance_start = node->parent;
        avl_replace_child(node->parent, node, child, root);
    } else {
        avl_node_t *succ = node->right;
        while (succ->left) succ = succ->left;

        if (succ == node->right) {
            avl_replace_child(node->parent, node, succ, root);
            succ->left = node->left;
            if (succ->left) succ->left->parent = succ;
            succ->height = node->height;
            rebalance_start = succ;
        } else {
            avl_node_t *sp = succ->parent;
            avl_replace_child(sp, succ, succ->right, root);
            avl_replace_child(node->parent, node, succ, root);
            succ->left = node->left;
            succ->right = node->right;
            if (succ->left)  succ->left->parent = succ;
            if (succ->right) succ->right->parent = succ;
            succ->height = node->height;
            rebalance_start = sp;
        }
    }
    avl_rebalance(rebalance_start, root);
}

static avl_node_t *avl_best_fit(avl_node_t *root, size_t size) {
    avl_node_t *best = NULL;
    avl_node_t *cur = root;
    while (cur) {
        size_t ck = node_key(cur);
        if (ck == size) return cur;
        if (ck > size) {
            best = cur;
            cur = cur->left;
        } else {
            cur = cur->right;
        }
    }
    return best;
}

/* Arena management */

static void arena_link(arena_header_t *a) {
    a->next = g.arena_list;
    a->prev = NULL;
    if (g.arena_list) g.arena_list->prev = a;
    g.arena_list = a;
}

static void arena_unlink(arena_header_t *a) {
    if (a->prev) a->prev->next = a->next;
    else         g.arena_list = a->next;
    if (a->next) a->next->prev = a->prev;
}

static size_t round_to_pages(size_t size) {
    if (g.page_size == 0) return size;
    return ALIGN_UP(size, g.page_size);
}

static arena_header_t *create_arena(size_t min_payload) {
    size_t needed = ARENA_HDR_PAD + HEADER_SIZE + min_payload;
    size_t arena_sz;
    int is_large;

    if (needed > g.default_arena_size) {
        arena_sz = round_to_pages(needed);
        is_large = 1;
    } else {
        arena_sz = round_to_pages(g.default_arena_size);
        is_large = 0;
    }

    void *mem = os_alloc(arena_sz);
    if (!mem) return NULL;

    arena_header_t *a = (arena_header_t *)mem;
    a->total_size = arena_sz;
    a->is_large = is_large;
    a->used_blocks = 0;
    arena_link(a);

    block_header_t *blk = arena_first_block(a);
    size_t payload_sz = arena_sz - ARENA_HDR_PAD - HEADER_SIZE;

    payload_sz &= SIZE_MASK;
    blk->curr_size = payload_sz | FLAG_FIRST;
    blk->prev_size = FLAG_LAST;  /* size=0 last flag set */

    if (!is_large) {
        avl_insert(&g.free_tree, blk_to_node(blk));
    }

    return a;
}

/* Helpers */

static void try_decommit(block_header_t *h) {
    if (g.page_size == 0) return;

    char *start = (char *)blk_payload(h) + MIN_PAYLOAD;
    char *end   = (char *)h + HEADER_SIZE + blk_size(h);

    char *page_start = (char *)ALIGN_UP((uintptr_t)start, g.page_size);
    char *page_end   = (char *)((uintptr_t)end & ~(g.page_size - 1));
    if (page_start < page_end) {
        os_decommit(page_start, (size_t)(page_end - page_start));
    }
}

static void split_block(block_header_t *h, size_t needed) {
    size_t total = blk_size(h);
    size_t remain = total - needed - HEADER_SIZE;

    int was_last = blk_last(h);
    h->curr_size = needed | (h->curr_size & (FLAG_OCCUPIED | FLAG_FIRST));
    h->prev_size = h->prev_size & ~FLAG_LAST;

    block_header_t *nb = (block_header_t *)((char *)h + HEADER_SIZE + needed);
    nb->curr_size = remain;
    nb->prev_size = needed;
    if (was_last) nb->prev_size |= FLAG_LAST;

    if (!blk_last(nb)) {
        block_header_t *nnb = next_block(nb);
        if (nnb) {
            nnb->prev_size = (nnb->prev_size & FLAG_LAST) | remain;
        }
    }

    avl_insert(&g.free_tree, blk_to_node(nb));
    try_decommit(nb);
}

static block_header_t *coalesce_next(block_header_t *h) {
    block_header_t *nb = next_block(h);
    if (!nb || blk_occupied(nb)) return h;

    avl_remove(&g.free_tree, blk_to_node(nb));

    size_t new_size = blk_size(h) + HEADER_SIZE + blk_size(nb);
    int is_last = blk_last(nb);

    h->curr_size = (new_size & SIZE_MASK) | (h->curr_size & (FLAG_OCCUPIED | FLAG_FIRST));
    if (is_last) {
        h->prev_size |= FLAG_LAST;
    } else {
        h->prev_size &= ~FLAG_LAST;
    }

    memset(blk_payload(h), 0, sizeof(avl_node_t));

    if (!is_last) {
        block_header_t *nnb = next_block(h);
        if (nnb) {
            nnb->prev_size = (nnb->prev_size & FLAG_LAST) | new_size;
        }
    }
    return h;
}

static block_header_t *coalesce_prev(block_header_t *h) {
    block_header_t *pb = prev_block(h);
    if (!pb || blk_occupied(pb)) return h;

    avl_remove(&g.free_tree, blk_to_node(pb));

    size_t new_size = blk_size(pb) + HEADER_SIZE + blk_size(h);
    int is_last = blk_last(h);
    int is_first = blk_first(pb);

    pb->curr_size = (new_size & SIZE_MASK);
    if (is_first) pb->curr_size |= FLAG_FIRST;
    if (is_last)  pb->prev_size |= FLAG_LAST;
    else          pb->prev_size &= ~FLAG_LAST;

    memset(blk_payload(pb), 0, sizeof(avl_node_t));

    if (!is_last) {
        block_header_t *nb = next_block(pb);
        if (nb) {
            nb->prev_size = (nb->prev_size & FLAG_LAST) | new_size;
        }
    }
    return pb;
}

/*Public Api */

void mem_init(size_t default_arena_size, size_t page_size) {
    g.arena_list = NULL;
    g.free_tree = NULL;
    g.default_arena_size = default_arena_size;
    g.page_size = page_size;
}

void *mem_alloc(size_t size) {
    if (size == 0) return NULL;

    size = ALIGN_UP(size, ALIGNMENT);
    if (size < MIN_PAYLOAD) size = MIN_PAYLOAD;

    size_t max_default_payload = g.default_arena_size - ARENA_HDR_PAD - HEADER_SIZE;
    max_default_payload &= SIZE_MASK;

    if (size > max_default_payload) {
        arena_header_t *a = create_arena(size);
        if (!a) return NULL;
        block_header_t *blk = arena_first_block(a);
        blk->curr_size |= FLAG_OCCUPIED;
        a->used_blocks = 1;
        return blk_payload(blk);
    }

    avl_node_t *node = avl_best_fit(g.free_tree, size);
    if (!node) {
        if (!create_arena(size)) return NULL;
        node = avl_best_fit(g.free_tree, size);
        if (!node) return NULL;
    }

    block_header_t *blk = node_to_blk(node);
    avl_remove(&g.free_tree, node);

    if (blk_size(blk) >= size + HEADER_SIZE + MIN_PAYLOAD) {
        size_t old_flags = blk->curr_size & (FLAG_FIRST | FLAG_OCCUPIED);
        blk->curr_size = blk_size(blk) | old_flags;
        split_block(blk, size);
    }

    blk->curr_size |= FLAG_OCCUPIED;
    arena_header_t *a = arena_of(blk);
    a->used_blocks++;

    return blk_payload(blk);
}

void mem_free(void *ptr) {
    if (!ptr) return;

    block_header_t *h = payload_to_hdr(ptr);
    if (!blk_occupied(h)) {
        fprintf(stderr, "ERROR: mem_free(%p) block not occupied (double free?)\n", ptr);
        return;
    }

    arena_header_t *a = arena_of(h);

    if (a->is_large) {
        arena_unlink(a);
        os_free(a, a->total_size);
        return;
    }

    h->curr_size &= ~FLAG_OCCUPIED;
    a->used_blocks--;

    memset(blk_payload(h), 0, sizeof(avl_node_t));

    h = coalesce_next(h);
    h = coalesce_prev(h);

    if (a->used_blocks == 0) {
        avl_remove(&g.free_tree, blk_to_node(h));
        arena_unlink(a);
        os_free(a, a->total_size);
        return;
    }

    avl_insert(&g.free_tree, blk_to_node(h));
    try_decommit(h);
}

void *mem_realloc(void *ptr, size_t size) {
    if (!ptr) return mem_alloc(size);
    if (size == 0) {
        mem_free(ptr);
        return NULL;
    }

    size = ALIGN_UP(size, ALIGNMENT);
    if (size < MIN_PAYLOAD) size = MIN_PAYLOAD;

    block_header_t *h = payload_to_hdr(ptr);
    size_t old_size = blk_size(h);
    arena_header_t *a = arena_of(h);

    if (a->is_large) {
        if (size <= old_size) {
            /* Decommit unused pages at the tail */
            if (g.page_size > 0) {
                char *used_end = (char *)ptr + size;
                char *arena_end = (char *)a + a->total_size;
                char *page_start = (char *)ALIGN_UP((uintptr_t)used_end, g.page_size);
                char *page_end   = (char *)((uintptr_t)arena_end & ~(g.page_size - 1));
                if (page_start < page_end)
                    os_decommit(page_start, (size_t)(page_end - page_start));
            }
            return ptr;
        }
        void *new_ptr = mem_alloc(size);
        if (!new_ptr) return NULL;
        memcpy(new_ptr, ptr, old_size);
        mem_free(ptr);
        return new_ptr;
    }

    if (size <= old_size) {
        if (old_size - size >= HEADER_SIZE + MIN_PAYLOAD) {
            h->curr_size &= ~FLAG_OCCUPIED;
            split_block(h, size);
            h->curr_size |= FLAG_OCCUPIED;
            block_header_t *nb = next_block(h);
            if (nb && !blk_occupied(nb)) {
                avl_remove(&g.free_tree, blk_to_node(nb));
                nb = coalesce_next(nb);
                avl_insert(&g.free_tree, blk_to_node(nb));
                try_decommit(nb);
            }
        }
        return ptr;
    }

    block_header_t *nb = next_block(h);
    if (nb && !blk_occupied(nb)) {
        size_t avail = old_size + HEADER_SIZE + blk_size(nb);
        if (avail >= size) {
            avl_remove(&g.free_tree, blk_to_node(nb));

            int nb_last = blk_last(nb);
            size_t merged = old_size + HEADER_SIZE + blk_size(nb);

            h->curr_size = (merged & SIZE_MASK) | (h->curr_size & (FLAG_FIRST | FLAG_OCCUPIED));
            if (nb_last) {
                h->prev_size |= FLAG_LAST;
            } else {
                h->prev_size &= ~FLAG_LAST;
            }

            if (!nb_last) {
                block_header_t *nnb = next_block(h);
                if (nnb) {
                    nnb->prev_size = (nnb->prev_size & FLAG_LAST) | merged;
                }
            }

            if (merged - size >= HEADER_SIZE + MIN_PAYLOAD) {
                h->curr_size &= ~FLAG_OCCUPIED;
                split_block(h, size);
                h->curr_size |= FLAG_OCCUPIED;
            }

            return ptr;
        }
    }

    void *new_ptr = mem_alloc(size);
    if (!new_ptr) return NULL;
    memcpy(new_ptr, ptr, old_size < size ? old_size : size);
    mem_free(ptr);
    return new_ptr;
}

void mem_show(void) {
    printf("Memory Allocator State\n");
    printf("Default arena size: %zu, Page size: %zu\n",
           g.default_arena_size, g.page_size);

    int arena_count = 0;
    size_t total_blocks = 0, used_blocks = 0, free_blocks = 0;
    size_t used_bytes = 0, free_bytes = 0;

    for (arena_header_t *a = g.arena_list; a; a = a->next) {
        arena_count++;
        printf("\nArena #%d at %p [size=%zu, %s, used_blocks=%zu]\n",
               arena_count, (void *)a, a->total_size,
               a->is_large ? "LARGE" : "default", a->used_blocks);

        block_header_t *blk = arena_first_block(a);
        int blk_idx = 0;
        for (;;) {
            blk_idx++;
            total_blocks++;
            size_t sz = blk_size(blk);
            int occ = blk_occupied(blk);
            if (occ) { used_blocks++; used_bytes += sz; }
            else     { free_blocks++; free_bytes += sz; }

            printf("Block #%d at %p: size=%-8zu %s%s%s\n",
                   blk_idx, (void *)blk, sz,
                   occ ? "USED" : "FREE",
                   blk_first(blk) ? " [FIRST]" : "",
                   blk_last(blk)  ? " [LAST]"  : "");

            if (blk_last(blk)) break;
            blk = next_block(blk);
            if (!blk) break;
        }
    }

    printf("\nSummary: %d arena(s), %zu block(s) [%zu used (%zu bytes), %zu free (%zu bytes)]\n\n",
           arena_count, total_blocks, used_blocks, used_bytes, free_blocks, free_bytes);
}
