#ifndef REFRESH_AMD64_BRIDGE_H
#define REFRESH_AMD64_BRIDGE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>

/* Only buffers allocated in the low address space may be returned to the
 * original code. Native handles stay on the native side of the boundary. */
static inline void *ptr(uint32_t p) { return (void *)(uintptr_t)p; }
static inline uint32_t word(const void *p)
{
    if ((uintptr_t)p > UINT32_MAX) abort();
    return (uintptr_t)p;
}
static inline uint64_t wide(const uint32_t *a) { return a[0] | (uint64_t)a[1] << 32; }
_Noreturn void host_fail(const char *format, ...);
void host_log(const char *format, ...);
void *low_alloc(size_t n);
void *low_realloc(void *p, size_t n);
void low_free(void *p);
int *guest_errno(void);
uint32_t guest_call(uint32_t fn, const uint32_t *words, size_t n);

#endif
