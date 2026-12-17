#include "host.h"
#include <asm/ldt.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#ifndef REFRESH_GUEST
#include <openssl/sha.h>
#endif
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Single-release link map, generated from the same verified image as the lift. */
struct Section { uintptr_t start; size_t offset, raw, length; int protection; };
struct Binding { const char *name; uintptr_t slot; void (*missing)(void); };
#include "release.inc"
#define THISCALL __attribute__((thiscall))
#define GUEST32(address) (*(uint32_t *)(uintptr_t)(address))
typedef void (THISCALL *Method0)(uint32_t);
typedef void (THISCALL *Method1)(uint32_t, uint32_t);
typedef void (THISCALL *Method2)(uint32_t, uint32_t, uint32_t);
typedef void (THISCALL *Method3)(uint32_t, uint32_t, uint32_t, uint32_t);
#include "live.inc"

const char *host_game, *host_state;
bool host_verbose;
Settings host_settings;
extern const HostImport kernel_imports[], locale_imports[];
static const HostImport *const services[] = {kernel_imports, locale_imports, file_imports, window_imports, video_imports, audio_imports};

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
#ifdef REFRESH_GUEST
    extern bool verify_image(const unsigned char *, size_t, const unsigned char *);
    if (!verify_image(image, SOURCE_SIZE, digest))
#else
    unsigned char hash[SHA256_DIGEST_LENGTH];
    if (!SHA256(image, SOURCE_SIZE, hash) || memcmp(hash, digest, sizeof hash))
#endif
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

void host_bind_call(uintptr_t site, uintptr_t destination)
{
    uint32_t offset = destination - (site + 5);
    memcpy((void *)(site + 1), &offset, sizeof offset);
}

/* Level setup assigns pre-owned blocks through the normal purchase routine,
 * which closes building rights. Tutorials have already scripted those rights
 * and may enable only the build controls, not the activation button. */
static void THISCALL initial_lease(BYTE *player, int block, float price)
{
    void (THISCALL *acquire)(BYTE *, int, float) = (void *)0x48a8f0;
    const BYTE *level = (const BYTE *)GUEST32(0x86d338);
    if (!level || !level[0x85c]) return acquire(player, block, price);

    uint32_t *rights = &GUEST32(0x6176a0 + block * 0x17c);
    uint32_t scripted = *rights;
    acquire(player, block, price);
    *rights = scripted;
}

/* Traffic renders from a separate list (0x44bb20). A click on a car can
 * select the block behind it. Run the retail bounds test once per city
 * click, keeping its result and distance separate from the game's pick. */
static void record_traffic(bool selected_land)
{
    BYTE (*pick)(void *, const BYTE **, const BYTE *, float *) = (void *)0x500220;
    const BYTE *hit = NULL;
    float distance = 999999.f;
    if (!pick((void *)0x6876e8, &hit, NULL, &distance)) return;

    /* 0x44b94c indexes three sets of 29 models registered by 0x4bebf0.
     * Slot 13 has different colors at different detail levels. */
    static const char *const service[] = {"Ambulance", "Bus", "Fire engine", "Police car", "School bus", "Taxi"};
    static const char *const cars[][18] = {
        {"Blue car", "Brown car", "Cream car", "Green car", "Blue car", "Red car",
         "Brown car", "Car", "Green car", "Red car", "Black car", "Green car",
         "Blue car", "Brown car", "Cream car", "Blue car", "Green car", "Red car"},
        {"Green car", "Red car", "Blue car", "Green car", "Brown car", "Red car",
         "Cream car", "Green car", "Blue car", "Green car", "Cream car", "Grey car",
         "Black car", "Blue car", "Cream car", "Red car", "Blue car", "Pink car"},
        {"Green car", "Orange car", "Grey car", "Purple car", "Blue car", "Red car",
         "Blue car", "White car", "Black car", "Red car", "Green car", "Silver car",
         "Blue car", "Green car", "Black car", "Pink car", "Red car", "Yellow car"}
    };
    unsigned model = (GUEST32(hit) - 0x689080u) / 16, slot = model % 29;
    const char *label = "Vehicle";
    if (model < 29 * SDL_arraysize(cars)) {
        if (slot < SDL_arraysize(service)) label = service[slot];
        else if (slot >= 24) label = "Van";
        else label = cars[model / 29][slot - 6];
    }
    int id = GUEST32(hit + 0x38);
    if (selected_land) host_crash_vehicle(label, id);
    else host_crash_item(label, id);
}

/* Build 543's tooltip switch (0x43e108) reads the type at +0x30.
 * Snapshot the actual hit before the click handler changes the selection.
 * Do not log pointer values, hover changes, or user-defined names. */
static void record_world_pick(void)
{
    const BYTE *object = *(const BYTE **)0x823168;
    bool city = GUEST32(0x822d30) == 1;
    if (!object) {
        if (city) record_traffic(false);
        return;
    }
    static const char *const kinds[] = {
        [1] = "Person", [2] = "Person", [3] = "Vehicle", [4] = "Block",
        [5] = "Subway station", [6] = "Underground parking bay",
        [9] = "Building", [12] = "Player icon"
    };
    unsigned type = *(const uint16_t *)(object + 0x30);
    if (type == 4 && GUEST32(0x6175f8)) {
        const int *building = *(const int **)0x6175f8;
        host_crash_item("Building", (unsigned)*building < 65536 ? *building : -1);
    } else if (type < SDL_arraysize(kinds) && kinds[type]) {
        unsigned index = GUEST32(object + 0x38);
        host_crash_item(kinds[type], index < 65536 ? (int)index : -1);
    } else {
        host_crash_item("World object type", type);
    }
    if (type != 3 && city) record_traffic(true);
}

/* Read the press before the engine rejects roads with no selectable land.
 * Its existing selection code still runs with the original button value. */
static BYTE world_button(void)
{
    BYTE down = *(BYTE *)0x93c60c;
    if (down && !*(BYTE *)0x93c5d4 && !GUEST32(0x93c5f4) &&
        *(BYTE *)0x920888 && !GUEST32(0x8fcaa4))
        record_world_pick();
    return down;
}

static void activate_world(void)
{
    void (*activate)(void) = (void *)0x4c3b80;
    if (*(BYTE *)0x920888 && !GUEST32(0x8fcaa4)) record_world_pick();
    activate();
}

static void link_release(void)
{
    for (size_t i = 0; i < SDL_arraysize(bindings); i++) {
        const struct Binding *b = bindings + i;
        void (*fn)(void) = b->missing;
        for (size_t j = 0; j < SDL_arraysize(services); j++)
            for (const HostImport *p = services[j]; p->name; p++)
                if (!strcmp(b->name, p->name)) fn = p->function;
        GUEST32(b->slot) = (uintptr_t)fn;
    }
    GUEST32(MENU_EVENT_SLOT) = (uintptr_t)menu_event;
    GUEST32(SINGLE_EVENT_SLOT) = (uintptr_t)single_event;
    host_bind_call(0x4ba0d1, (uintptr_t)initial_lease);
    host_music_bind();
    host_startup_bind();
    if (host_settings.clean_play) host_auction_bind();
    *(BYTE *)0x4ba91a = 0xe8; /* mov al,[0x93c60c] -> call world_button */
    host_bind_call(0x4ba91a, (uintptr_t)world_button);
    host_bind_call(0x4ba963, (uintptr_t)activate_world);
    host_panels_bind(&display_modes[host_settings.mode]);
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

void host_presented(void)
{
    host_music_update();
    static uint32_t last, count;
    uint32_t now = SDL_GetTicks(), delta = now - last;
    if (delta < 16) SDL_Delay(16 - delta);
    last = SDL_GetTicks();
    host_crash_frame(++count);
    if (host_verbose && (count == 1 || !(count % 300)))
        host_log("frame=%u mode=%u scenario=%#x difficulty=%u\n", count, GUEST32(0x8fca9c), GUEST32(0x86d338), GUEST32(0x86d33c));
}

static void shutdown_host(void)
{
    host_audio_shutdown();
    host_video_shutdown();
    host_window_shutdown();
    SDL_Quit();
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
