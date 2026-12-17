#include "bridge.h"
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <strings.h>
#include <pthread.h>

#define GATE(name, expression) uint64_t gate_##name(const uint32_t *a) { return (expression); }
#define P(i) ptr(a[i])
GATE(memcpy, word(memcpy(P(0), P(1), a[2])))
GATE(memmove, word(memmove(P(0), P(1), a[2])))
GATE(memset, word(memset(P(0), a[1], a[2])))
GATE(memcmp, memcmp(P(0), P(1), a[2]))
GATE(strlen, strlen(P(0)))
GATE(strcpy, word(strcpy(P(0), P(1))))
GATE(strncpy, word(strncpy(P(0), P(1), a[2])))
GATE(strchr, word(strchr(P(0), a[1])))
GATE(strrchr, word(strrchr(P(0), a[1])))
GATE(strpbrk, word(strpbrk(P(0), P(1))))
GATE(strcspn, strcspn(P(0), P(1)))
GATE(strcmp, strcmp(P(0), P(1)))
GATE(strncmp, strncmp(P(0), P(1), a[2]))
GATE(strcasecmp, strcasecmp(P(0), P(1)))
GATE(strncasecmp, strncasecmp(P(0), P(1), a[2]))
GATE(puts, puts(P(0)))
GATE(fputc, fputc(a[0], stderr))
GATE(fputs, fputs(P(0), stderr))
GATE(__udivdi3, wide(a) / wide(a + 2))
GATE(__umoddi3, wide(a) % wide(a + 2))
GATE(__divdi3, (int64_t)wide(a) / (int64_t)wide(a + 2))

static uint32_t *ctype_table;
static void copy_ctype(void)
{
    /* Copy glibc's C locale table, including the signed-char prefix. */
    uint16_t *table = low_alloc(384 * sizeof *table);
    ctype_table = low_alloc(sizeof *ctype_table);
    if (!table || !ctype_table) host_fail("Cannot allocate character table");
    memcpy(table, *__ctype_b_loc() - 128, 384 * sizeof *table);
    *ctype_table = word(table + 128);
}
uint64_t gate___ctype_b_loc(const uint32_t *a)
{
    (void)a;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, copy_ctype);
    return word(ctype_table);
}

static float unpack(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t pack(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
GATE(sqrtf, pack(sqrtf(unpack(a[0]))))
GATE(acosf, pack(acosf(unpack(a[0]))))
GATE(powf, pack(powf(unpack(a[0]), unpack(a[1]))))
GATE(fmaxf, pack(fmaxf(unpack(a[0]), unpack(a[1]))))
GATE(fminf, pack(fminf(unpack(a[0]), unpack(a[1]))))
uint64_t gate_floor(const uint32_t *a)
{
    double d;
    memcpy(&d, a, sizeof d);
    d = floor(d);
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    return bits;
}

/* Only the adapter's own fixed format strings reach here. Convert i386
 * cdecl words into SysV AMD64 stack slots with both register banks spent.
 * A single long, pointer or size_t occupied four bytes in the caller. */
static int format(char *out, size_t size, const char *fmt, const uint32_t *args)
{
    uint64_t slots[32];
    size_t n = 0;
    for (const char *s = fmt; (s = strchr(s, '%')); s++) {
        if (*++s == '%') continue;
        s += strspn(s, " +-#0123456789.");
        bool pair = !strncmp(s, "ll", 2);
        s += strspn(s, "lhz");
        if (!*s || !strchr("diuoxXscpf", *s) || n == sizeof slots / sizeof *slots)
            host_fail("Unsupported engine log format");
        if (pair || *s == 'f') { slots[n++] = wide(args); args += 2; }
        else if (*s == 'd' || *s == 'i') slots[n++] = (int32_t)*args++;
        else slots[n++] = *args++;
    }
    struct { unsigned gp, fp; void *stack, *registers; } frame = {48, 176, slots, NULL};
    va_list ap;
    _Static_assert(sizeof ap == sizeof frame, "SysV AMD64 va_list required");
    memcpy(ap, &frame, sizeof frame);
    return out ? vsnprintf(out, size, fmt, ap) : vfprintf(stderr, fmt, ap);
}
GATE(fprintf, format(NULL, 0, P(1), a + 2))
GATE(vfprintf, format(NULL, 0, P(1), P(2)))
GATE(snprintf, format(P(0), a[1], P(2), a + 3))
