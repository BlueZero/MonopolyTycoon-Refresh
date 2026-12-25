#include "bridge.h"
#include "../settings.h"
#include "exports.h"
#include "calls.inc"
#include <asm/hwcap2.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

extern const unsigned char image_start[], image_end[];
extern uint32_t enter_guest(uint32_t fn, uint32_t stack, uint32_t teb);
extern void host_crash_init(int state, uintptr_t base, size_t size);
extern void host_crash_error(const char *format, uintptr_t caller);
#ifdef REFRESH_LIBAV
#include "av.h"
#else
extern int host_decoder_start(char *const args[], pid_t *child, int *output, int *sound);
extern bool host_decoder_finish(pid_t child, bool finished);
#endif

void host_log(const char *format, ...)
{
    if (!*(bool *)ptr(GUEST_host_verbose)) return;
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

_Noreturn void host_fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("Monopoly Tycoon: ", stderr);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    host_crash_error(format, (uintptr_t)__builtin_return_address(0));
    exit(EXIT_FAILURE);
}

/* One low, guarded stack per native thread entering the game. Guest local-exec
 * TLS lives immediately below the thread block, as on i386. The original
 * engine uses FS for its exception list; the C adapter uses GS for its TLS. */
enum { PAGE = 4096, STACK = 8 << 20, REGION = PAGE + STACK + 2 * PAGE };
struct Thread {
    uint32_t teb[1024];
    uint32_t sp;
    int error;
    char message[256];
};
static _Thread_local struct Thread *current;
static pthread_key_t stack_key;
static void release_stack(void *p) { munmap(p, REGION); }

static struct Thread *new_thread(void)
{
    unsigned char *base = mmap(NULL, REGION, PROT_READ | PROT_WRITE,
        MAP_32BIT | MAP_STACK | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED || mprotect(base, PAGE, PROT_NONE) || pthread_setspecific(stack_key, base))
        host_fail("Cannot allocate engine thread stack");
    struct Thread *t = (void *)(base + PAGE + STACK);
    size_t tls_size = GUEST_TLS_END - GUEST_TLS;
    _Static_assert(GUEST_TLS_END - GUEST_TLS <= PAGE, "engine TLS exceeds reserved space");
    memcpy((unsigned char *)t - tls_size, ptr(GUEST_TLS), GUEST_TLS_INIT_END - GUEST_TLS);
    t->sp = word(t) - PAGE;
    t->teb[0] = UINT32_MAX;
    t->teb[1] = t->sp;
    t->teb[2] = word(base) + PAGE;
    t->teb[6] = word(t);
    current = t;
    return t;
}

int *guest_errno(void) { return &current->error; }
uint64_t gate___errno_location(const uint32_t *a) { (void)a; return word(guest_errno()); }
uint64_t gate_strerror(const uint32_t *a)
{
    snprintf(current->message, sizeof current->message, "%s", strerror((int)a[0]));
    return word(current->message);
}

uint32_t guest_call(uint32_t fn, const uint32_t *words, size_t n)
{
    struct Thread *t = current ? current : new_thread();
    uint32_t *args = ptr((t->sp - n * 4) & ~15u);
    if (n) memcpy(args, words, n * sizeof *words);
    args[-1] = GUEST_guest_return;
    return enter_guest(fn, word(args - 1), word(t));
}

uint64_t dispatch_guest(uint32_t index, const uint32_t *a)
{
    if (index >= sizeof services / sizeof *services) host_fail("Invalid engine service");
    struct Thread *t = current;
    uint32_t previous = t->sp;
    t->sp = word(a - 2); /* callbacks must not overwrite a suspended guest frame */
    errno = t->error;
    uint64_t result = services[index](a);
    t->error = errno;
    t->sp = previous;
    return result;
}

static uint32_t shutdown_fn;
static void shutdown_engine(void) { guest_call(shutdown_fn, NULL, 0); }
uint64_t gate_atexit(const uint32_t *a) { shutdown_fn = a[0]; return atexit(shutdown_engine); }
uint64_t gate_exit(const uint32_t *a) { exit(a[0]); }
uint64_t gate__Exit(const uint32_t *a) { _Exit(a[0]); }
uint64_t gate_verify_image(const uint32_t *a)
{
    extern bool verify_image(const unsigned char *, size_t, const unsigned char *);
    return verify_image(ptr(a[0]), a[1], ptr(a[2]));
}
uint64_t gate_settings_open(const uint32_t *a) { return settings_open(ptr(a[0]), ptr(a[1]), ptr(a[2]), a[3]); }
uint64_t gate_settings_read(const uint32_t *a) { return settings_read(a[0], ptr(a[1])); }
uint64_t gate_settings_save(const uint32_t *a) { return settings_save(a[0], ptr(a[1])); }
uint64_t gate_host_crash_init(const uint32_t *a) { host_crash_init(a[0], a[1], a[2]); return 0; }
uint64_t gate_host_crash_error(const uint32_t *a) { host_crash_error(ptr(a[0]), a[1]); return 0; }
#ifdef REFRESH_LIBAV
/* Only low, caller-owned PCM and RGB buffers cross the i386 boundary. */
uint64_t gate_av_music_open(const uint32_t *a) { return av_music_open(ptr(a[0]), a[1], a[2]); }
uint64_t gate_av_music_read(const uint32_t *a) { return av_music_read(ptr(a[0]), a[1]); }
uint64_t gate_av_music_close(const uint32_t *a) { av_music_close(); return 0; }
uint64_t gate_av_movie_open(const uint32_t *a) { return av_movie_open(ptr(a[0])); }
uint64_t gate_av_movie_next(const uint32_t *a) { return av_movie_next(ptr(a[0]), ptr(a[1]), a[2]); }
uint64_t gate_av_movie_close(const uint32_t *a) { av_movie_close(); return 0; }
#else
uint64_t gate_host_decoder_start(const uint32_t *a)
{
    char *argv[64];
    const uint32_t *args = ptr(a[0]);
    for (size_t i = 0; i < sizeof argv / sizeof *argv; i++) {
        argv[i] = ptr(args[i]);
        if (!argv[i]) return host_decoder_start(argv, ptr(a[1]), ptr(a[2]), ptr(a[3]));
    }
    return E2BIG;
}
uint64_t gate_host_decoder_finish(const uint32_t *a) { return host_decoder_finish(a[0], a[1]); }
#endif
uint64_t gate_fchdir(const uint32_t *a) { return fchdir(a[0]); }
uint64_t gate_faccessat(const uint32_t *a) { return faccessat(a[0], ptr(a[1]), a[2], a[3]); }
uint64_t gate_realpath(const uint32_t *a)
{
    if (a[1]) return word(realpath(ptr(a[0]), ptr(a[1])));
    char *path = realpath(ptr(a[0]), NULL);
    if (!path) return 0;
    size_t length = strlen(path) + 1;
    char *copy = low_alloc(length);
    if (copy) memcpy(copy, path, length);
    free(path);
    return word(copy);
}
uint64_t gate_setenv(const uint32_t *a) { return setenv(ptr(a[0]), ptr(a[1]), a[2]); }
uint64_t gate_getenv(const uint32_t *a)
{
    const char *value = getenv(ptr(a[0]));
    if (!value) return 0;
    size_t length = strlen(value) + 1;
    char *copy = low_alloc(length);
    if (copy) memcpy(copy, value, length);
    return word(copy);
}
uint64_t gate_mprotect(const uint32_t *a) { return mprotect(ptr(a[0]), a[1], a[2]); }
uint64_t gate_munmap(const uint32_t *a) { return munmap(ptr(a[0]), a[1]); }
uint64_t gate_madvise(const uint32_t *a) { return madvise(ptr(a[0]), a[1], a[2]); }
uint64_t gate_msync(const uint32_t *a) { return msync(ptr(a[0]), a[1], a[2]); }

int main(int argc, char **argv)
{
    if (!(getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE)) {
        fputs("Refresh x86-64 needs a CPU and Linux kernel with FSGSBASE enabled.\n", stderr);
        return 1;
    }
    if (pthread_key_create(&stack_key, release_stack)) host_fail("Cannot create engine thread key");
    void *base = mmap(ptr(GUEST_BASE), GUEST_END - GUEST_BASE, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (base != ptr(GUEST_BASE)) host_fail("Engine adapter address range unavailable");
    memcpy(base, image_start, image_end - image_start);
    if (mprotect(base, GUEST_TEXT_END - GUEST_BASE, PROT_READ | PROT_EXEC) ||
        mprotect(ptr(GUEST_TEXT_END), GUEST_DATA - GUEST_TEXT_END, PROT_READ))
        host_fail("Cannot protect engine adapter");
    uint32_t *args = low_alloc((argc + 1) * sizeof *args);
    if (!args) host_fail("Cannot allocate engine arguments");
    for (int i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]) + 1;
        char *s = low_alloc(len);
        if (!s) host_fail("Cannot allocate engine argument");
        args[i] = word(memcpy(s, argv[i], len));
    }
    args[argc] = 0;
    return guest_call(GUEST_main, (uint32_t[]){argc, word(args)}, 2);
}
