#include "host.h"
#include "platform.h"
#include <unknwn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

/* Keep the shared link map independent of OS page flag values. */
enum { PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4 };
typedef void (*Service)(void);
static Service win_service(const char *name, Service missing);
#include "../Common/engine.h"
#include "../Common/retail.h"

_Thread_local DWORD host_error;
static bool checking, reporting;
static unsigned frames;
static char last[128] = "None";

void host_log(const char *format, ...)
{
    if (!host_verbose) return;
    va_list ap;
    va_start(ap, format);
    vfprintf(stderr, format, ap);
    va_end(ap);
    fflush(stderr);
}

void host_crash_frame(unsigned n) { frames = n; }
void host_crash_press(const SDL_MouseButtonEvent *event)
{
    snprintf(last, sizeof last, "Mouse button %u at %d,%d", event->button, event->x, event->y);
}
void host_crash_item(const char *label, int id) { snprintf(last, sizeof last, "%s (%d)", label, id); }
void host_crash_vehicle(const char *label, int id) { host_crash_item(label, id); }
void host_crash_menu(bool single, unsigned item)
{
    const char *const menu[] = {"Name", "Tutorials", "Single Player", "Multiplayer", "Load Game", "Settings", "Quit"};
    const char *const modes[] = {"Campaign", "Skirmish", "Sandbox", "Custom Scenarios", "Back"};
    const char *name = single ? (item < ARRAYSIZE(modes) ? modes[item] : "Single Player") :
                               (item < ARRAYSIZE(menu) ? menu[item] : "Menu");
    host_crash_item(name, item);
}

static _Noreturn void fault(const char *reason, unsigned code, uintptr_t pc)
{
    if (reporting || checking) ExitProcess(EXIT_FAILURE);
    reporting = true;
    char report[1024];
    snprintf(report, sizeof report, "Refresh " REFRESH_VERSION " | " REFRESH_PLATFORM "\r\n"
             "Reason: %s\r\nCode: 0x%08x\r\nRetail address (0 if outside game): 0x%08x\r\n"
             "Frames: %u\r\nLast item selected: %s\r\n", reason, code,
             pc >= BASE && pc < BASE + IMAGE_SIZE ? (unsigned)pc : 0, frames, last);
    ExitProcess(win_write(L"last-crash.txt", report) ? ERROR_EXCEPTION_IN_SERVICE : EXIT_FAILURE);
}
static LONG WINAPI exception(EXCEPTION_POINTERS *p)
{
    fault("Unhandled exception", p->ExceptionRecord->ExceptionCode, (uintptr_t)p->ExceptionRecord->ExceptionAddress);
}
_Noreturn void host_fail(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    vfprintf(stderr, format, ap);
    va_end(ap);
    fputc('\n', stderr);
    /* Format arguments may contain local paths. Report only the fixed description. */
    char reason[192];
    snprintf(reason, sizeof reason, "%.*s", (int)strcspn(format, "%"), format);
    fault(reason, GetLastError(), (uintptr_t)__builtin_return_address(0));
}

/* The retail CRT and setup dialog expect a fixed installation and the game's
 * own module, not the command line or executable path of this worker. */
static char command[] = "C:\\Tycoon\\mc.exe";
static char *WINAPI host_GetCommandLineA(void) { return command; }
static DWORD WINAPI host_GetModuleFileNameA(HMODULE module, char *out, DWORD size)
{
    if ((module && module != (HMODULE)BASE) || !size) return 0;
    if (size < sizeof command) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(out, command, sizeof command);
    return sizeof command - 1;
}
static HMODULE WINAPI host_GetModuleHandleA(const char *name)
{
    if (!name || !_stricmp(name, "mc.exe")) return (HMODULE)BASE;
    if (!_stricmp(name, "kernel32") || !_stricmp(name, "kernel32.dll")) return GetModuleHandleW(L"kernel32.dll");
    if (!_stricmp(name, "user32.dll")) return GetModuleHandleW(L"user32.dll");
    SetLastError(ERROR_MOD_NOT_FOUND);
    return NULL;
}
static BOOL WINAPI host_FreeLibrary(HMODULE module) { return module != NULL; }
static FARPROC WINAPI host_GetProcAddress(HMODULE module, const char *name)
{
    if (module == GetModuleHandleW(L"user32.dll") && !IS_INTRESOURCE(name))
        for (const HostImport *p = window_imports; p->name; p++)
            if (!strcmp(p->name, name)) return (FARPROC)p->function;
    SetLastError(ERROR_PROC_NOT_FOUND);
    return NULL;
}
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI host_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
    /* Do not let the retail CRT replace the host's crash reporter. */
    static LPTOP_LEVEL_EXCEPTION_FILTER previous;
    LPTOP_LEVEL_EXCEPTION_FILTER old = previous;
    previous = filter;
    return old;
}
BOOL WINAPI host_SetEvent(HANDLE event) { return SetEvent(event); }
static void WINAPI host_ExitProcess(UINT code) { exit(code); }
static DWORD WINAPI host_GetVersion(void) { return (2600u << 16) | 0x105; }
static BOOL WINAPI host_GetVersionExA(OSVERSIONINFOA *v)
{
    if (v->dwOSVersionInfoSize < sizeof(*v)) return FALSE;
    *v = (OSVERSIONINFOA){sizeof(*v), 5, 1, 2600, VER_PLATFORM_WIN32_NT, "Service Pack 3"};
    return TRUE;
}
const HostImport kernel_imports[] = {
    HOST_IMPORT(GetModuleFileNameA), HOST_IMPORT(GetModuleHandleA), HOST_IMPORT(GetCommandLineA),
    HOST_IMPORT(GetVersion), HOST_IMPORT(GetVersionExA), HOST_IMPORT(GetProcAddress), HOST_IMPORT(FreeLibrary),
    {"LoadLibraryA", (Service)host_GetModuleHandleA}, HOST_IMPORT(SetUnhandledExceptionFilter), HOST_IMPORT(ExitProcess),
    HOST_IMPORT(SHGetValueA), HOST_IMPORT(RegOpenKeyExA), HOST_IMPORT(DSETUP_11), HOST_IMPORT(DialogBoxParamA),
    HOST_IMPORT(CoInitialize), HOST_IMPORT(CoUninitialize), HOST_IMPORT(CoCreateInstance),
    {"timeGetTime", (Service)GetTickCount}, HOST_END
};

static Service win_service(const char *name, Service missing)
{
    /* Window, input, file paths and registry operations are handled by the
     * port. Use the OS for kernel facilities, never for spawning retail tools. */
    if (!strcmp(name, "CreateProcessA") || !strcmp(name, "SetEnvironmentVariableA")) return missing;
    FARPROC fn = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
    return fn ? (Service)fn : missing;
}

/* Retail absolute pointers require 0x400000. Reserve the range as zero-fill
 * in the worker image before Windows places the initial stack and heaps.
 * Never write to an unrelated mapping if the linker layout changes. */
static BYTE retail_space[IMAGE_SIZE + BASE - REFRESH_ENGINE_BASE];

static void map_release(void)
{
    uintptr_t start = (uintptr_t)retail_space;
    if ((start > BASE || start + sizeof retail_space < BASE + IMAGE_SIZE) &&
        !VirtualAlloc((void *)BASE, IMAGE_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
        host_fail("Original game address range is unavailable");
    const BYTE *image = win_image();
    if (!image) host_fail("Unsupported mc.exe: original v1.4 build 543 required");
    memcpy((void *)BASE, image, HEADER_SIZE);
    for (size_t i = 0; i < ARRAYSIZE(sections); i++)
        memcpy((void *)sections[i].start, image + sections[i].offset, sections[i].raw);
    free((void *)image);
}

static void protect_release(void)
{
    DWORD old;
    if (!VirtualProtect((void *)BASE, IMAGE_SIZE, PAGE_READONLY, &old)) host_fail("Cannot protect game image");
    for (size_t i = 0; i < ARRAYSIZE(sections); i++) {
        const struct Section *s = &sections[i];
        DWORD mode = s->protection & PROT_EXEC ? PAGE_EXECUTE_READ :
                     s->protection & PROT_WRITE ? PAGE_READWRITE : PAGE_READONLY;
        if (!VirtualProtect((void *)s->start, s->length, mode, &old)) host_fail("Cannot protect game section");
    }
    if (!FlushInstructionCache(GetCurrentProcess(), (void *)BASE, IMAGE_SIZE)) host_fail("Cannot initialize game code");
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR args, int show)
{
    checking = !wcscmp(args, L"--check");
    host_verbose = !wcscmp(args, L"--verbose");
    if (!win_prepare()) return EXIT_FAILURE;
    SetUnhandledExceptionFilter(exception);
    map_release();
    if (!checking) {
        if (!win_lock()) return ERROR_BUSY;
        if (!win_read_settings(&host_settings) || !SetCurrentDirectoryW(state_root)) host_fail("Cannot open private settings");
        host_files_init();
        if (host_settings.mute) SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
    }
    link_release();
    if (checking) return 0;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_TIMER | SDL_INIT_VIDEO)) host_fail("SDL initialization failed: %s", host_detail(SDL_GetError()));
    atexit(shutdown_host);
    ((void (*)(void))ENTRY)();
    return 0;
}
