#include "host.h"
#include <asm/ldt.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../Common/engine.h"

void host_log(const char *format, ...)
{
    if (!host_verbose) return;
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
    fputc('\n', stderr);
    va_end(args);
    host_crash_error(format, (uintptr_t)__builtin_return_address(0));
    exit(EXIT_FAILURE);
}

static void map_release(int dir)
{
    int fd = openat(dir, "mc.exe", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != SOURCE_SIZE)
        host_fail("Missing or unsupported mc.exe in the game directory (requires v1.4 build 543)");
    unsigned char *image = malloc(SOURCE_SIZE);
    if (!image) host_fail("Not enough memory to read mc.exe");
    for (size_t done = 0; done < SOURCE_SIZE;) {
        ssize_t n = read(fd, image + done, SOURCE_SIZE - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) host_fail("Cannot read mc.exe");
        done += n;
    }
    close(fd);
    extern bool verify_image(const unsigned char *, size_t, const unsigned char *);
    if (!verify_image(image, SOURCE_SIZE, digest))
        host_fail("Unsupported mc.exe SHA-256; no code was loaded");
    void *base = mmap((void *)BASE, IMAGE_SIZE, PROT_READ | PROT_WRITE,
                      MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
    if (base != (void *)BASE) host_fail("Retail address range unavailable: %s", strerror(errno));
    memcpy(base, image, HEADER_SIZE);
    for (size_t i = 0; i < SDL_arraysize(sections); i++) {
        const struct Section *s = sections + i;
        memcpy((void *)s->start, image + s->offset, s->raw);
    }
    free(image);
}

static void protect_release(void)
{
    if (mprotect((void *)BASE, IMAGE_SIZE, PROT_READ)) host_fail("Cannot protect image: %s", strerror(errno));
    for (size_t i = 0; i < SDL_arraysize(sections); i++) {
        const struct Section *s = sections + i;
        if (mprotect((void *)s->start, s->length, s->protection))
            host_fail("Cannot set retail section permissions: %s", strerror(errno));
    }
}

#ifndef REFRESH_GUEST
/* MSVC's static runtime links exception records via FS:0. Linux i386 uses
 * GS for its own TLS; install FS only on the thread entering the game. */
static void thread_context(void)
{
    static uintptr_t teb[1024];
    pthread_attr_t attr;
    void *stack;
    size_t size;
    if (pthread_getattr_np(pthread_self(), &attr) || pthread_attr_getstack(&attr, &stack, &size))
        host_fail("Cannot obtain thread stack");
    pthread_attr_destroy(&attr);
    teb[0] = UINT32_MAX;
    teb[1] = (uintptr_t)stack + size;
    teb[2] = (uintptr_t)stack;
    teb[6] = (uintptr_t)teb;
    struct user_desc segment = {.entry_number = (unsigned)-1, .base_addr = (uintptr_t)teb,
        .limit = sizeof(teb) - 1, .seg_32bit = 1, .useable = 1};
    if (syscall(SYS_set_thread_area, &segment)) host_fail("Cannot initialize i386 FS: %s", strerror(errno));
    uint16_t selector = (segment.entry_number << 3) | 3;
    __asm__ volatile ("movw %0, %%fs" :: "rm" (selector) : "memory");
}
#endif

static void setup_state(void)
{
    static char directory[PATH_MAX];
    char error[512];
    int state = settings_open(host_game, directory, error, sizeof error);
    if (state < 0) host_fail("%s", error);
    host_state = directory;
    if (fchdir(state)) host_fail("Cannot enter the private data directory: %s", strerror(errno));
    int rc = settings_read(state, &host_settings);
    if (rc < 0 || (rc == 1 && settings_save(state, &host_settings)))
        host_fail("Cannot initialize config.cfg: %s", strerror(errno));
    host_crash_init(state, BASE, IMAGE_SIZE);
    if (host_settings.software) {
        /* Select Mesa before SDL loads the game GL context. */
        setenv("__GLX_VENDOR_LIBRARY_NAME", "mesa", 1);
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        /* Prefer Mesa GLX over a proprietary Wayland EGL provider when Xwayland
         * is available. Respect an explicit choice of SDL video driver. */
        if (getenv("DISPLAY") && !getenv("SDL_VIDEODRIVER") && !getenv("SDL_VIDEO_DRIVER")) {
            setenv("SDL_VIDEODRIVER", "x11", 1);
            setenv("SDL_VIDEO_DRIVER", "x11", 1);
        }
    }
    if (host_settings.mute) {
        /* Keep the DirectSound clock and buffers alive for the flyby. */
        setenv("SDL_AUDIODRIVER", "dummy", 1);
        setenv("SDL_AUDIO_DRIVER", "dummy", 1);
    }
    host_files_init();
}


int main(int argc, char **argv)
{
    const char *game = NULL;
    bool check = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--game-dir") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--verbose")) host_verbose = true;
        else if (!strcmp(argv[i], "--check")) check = true;
        else {
            fputs("Usage: monopoly-tycoon-linux [--game-dir DIR] [--check] [--verbose]\n", stderr);
            return strcmp(argv[i], "--help") ? 2 : 0;
        }
    }
    char executable[PATH_MAX];
    if (!game) {
        if (!realpath("/proc/self/exe", executable)) host_fail("Cannot locate installation; use --game-dir");
        *strrchr(executable, '/') = 0;
        game = executable;
    }
    host_game = realpath(game, NULL);
    int root = host_game ? open(host_game, O_DIRECTORY | O_CLOEXEC) : -1;
    if (root < 0) host_fail("Cannot open the game directory: %s", strerror(errno));
    map_release(root);
    const char *const required[] = {"max/archive.DIR", "max/archive.bin", "data.prm", "scripts/GAMESTART/hub.lua"};
    for (size_t i = 0; i < SDL_arraysize(required); i++)
        if (faccessat(root, required[i], R_OK, 0)) host_fail("Missing retail data: %s", required[i]);
    close(root);
    if (!check) setup_state();
    link_release();
#ifndef REFRESH_GUEST
    thread_context();
#endif
    if (check) {
        puts("Refresh " REFRESH_VERSION " | Monopoly Tycoon v1.4 (#543): verified mc.exe, required data present; " REFRESH_PLATFORM " link ready");
        return 0;
    }
    host_log("Retail: %s\nState: private user data\n", game == executable ? "beside player" : "--game-dir");
    if (SDL_Init(SDL_INIT_TIMER | SDL_INIT_VIDEO)) host_fail("SDL video or timer initialization failed: %s", host_detail(SDL_GetError()));
    atexit(shutdown_host);
    ((void (*)(void))ENTRY)();
    return 0;
}
