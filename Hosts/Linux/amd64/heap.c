#include "bridge.h"
#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>

/* malloc on LP64 can return addresses that do not fit in the guest. Keep
 * small objects in segregated slabs; release large textures and maps to
 * Linux immediately. Each block stays 16-byte aligned on both sides. */
typedef struct Block {
    struct Block *next;
    size_t capacity;
} Block;

enum { MIN_SHIFT = 4, MAX_SHIFT = 16, SLAB = 256 * 1024 };
static Block *bins[MAX_SHIFT + 1];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void *reserve(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

void *low_alloc(size_t n)
{
    if (n > INT32_MAX) { errno = ENOMEM; return NULL; }
    Block *block;
    if (n > (1u << MAX_SHIFT)) {
        block = reserve(n + sizeof *block);
        if (!block) return NULL;
        block->capacity = n;
    } else {
        unsigned shift = n <= (1u << MIN_SHIFT) ? MIN_SHIFT : 32 - __builtin_clz((unsigned)n - 1);
        pthread_mutex_lock(&lock);
        if (!bins[shift]) {
            size_t capacity = 1u << shift, step = sizeof *block + capacity;
            char *slab = reserve(SLAB);
            if (!slab) { pthread_mutex_unlock(&lock); return NULL; }
            for (size_t i = 0; i + step <= SLAB; i += step) {
                block = (Block *)(slab + i);
                *block = (Block){bins[shift], capacity};
                bins[shift] = block;
            }
        }
        block = bins[shift];
        bins[shift] = block->next;
        pthread_mutex_unlock(&lock);
    }
    return block + 1;
}

static size_t capacity(void *p) { return p ? ((Block *)p)[-1].capacity : 0; }

void low_free(void *p)
{
    if (!p) return;
    Block *block = (Block *)p - 1;
    if (block->capacity > (1u << MAX_SHIFT)) {
        munmap(block, block->capacity + sizeof *block);
    } else {
        unsigned shift = __builtin_ctz((unsigned)block->capacity);
        pthread_mutex_lock(&lock);
        block->next = bins[shift];
        bins[shift] = block;
        pthread_mutex_unlock(&lock);
    }
}

void *low_realloc(void *p, size_t n)
{
    if (!p) return low_alloc(n);
    if (!n) { low_free(p); return NULL; }
    size_t old = capacity(p);
    if (n <= old) return p;
    void *out = low_alloc(n);
    if (out) { memcpy(out, p, old); low_free(p); }
    return out;
}

uint64_t gate_malloc(const uint32_t *a) { return word(low_alloc(a[0])); }
uint64_t gate_malloc_usable_size(const uint32_t *a) { return capacity(ptr(a[0])); }
uint64_t gate_free(const uint32_t *a) { low_free(ptr(a[0])); return 0; }
uint64_t gate_realloc(const uint32_t *a) { return word(low_realloc(ptr(a[0]), a[1])); }
uint64_t gate_reallocarray(const uint32_t *a) { return word(low_realloc(ptr(a[0]), (size_t)a[1] * a[2])); }
uint64_t gate_calloc(const uint32_t *a)
{
    size_t n = (size_t)a[0] * a[1];
    void *p = low_alloc(n);
    if (p) memset(p, 0, n);
    return word(p);
}

uint64_t gate_strdup(const uint32_t *a)
{
    const char *s = ptr(a[0]);
    size_t n = strlen(s) + 1;
    char *copy = low_alloc(n);
    if (copy) memcpy(copy, s, n);
    return word(copy);
}
