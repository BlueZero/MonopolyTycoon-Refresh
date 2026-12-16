#include "host.h"
#include <unknwn.h>
#include <errno.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

_Thread_local DWORD host_error;
static DWORD WINAPI host_GetLastError(void) { return host_error; }
static DWORD WINAPI host_GetVersion(void) { return (2600u << 16) | 0x105; }
static BOOL WINAPI host_GetVersionExA(OSVERSIONINFOA *v)
{
    if (v->dwOSVersionInfoSize < sizeof(*v)) return FALSE;
    *v = (OSVERSIONINFOA){sizeof(*v), 5, 1, 2600, VER_PLATFORM_WIN32_NT, "Service Pack 3"};
    return TRUE;
}
static char command[] = "C:\\Tycoon\\mc.exe";
static char *WINAPI host_GetCommandLineA(void) { return command; }
static void WINAPI host_GetStartupInfoA(STARTUPINFOA *si) { *si = (STARTUPINFOA){.cb=sizeof(*si)}; }
static HMODULE WINAPI host_GetModuleHandleA(const char *name)
{
    if (!name || !strcasecmp(name, "mc.exe")) return (HMODULE)0x400000;
    if (!strcasecmp(name, "KERNEL32") || !strcasecmp(name, "KERNEL32.dll")) return (HMODULE)1;
    if (!strcasecmp(name, "user32.dll")) return (HMODULE)2;
    host_error = ERROR_MOD_NOT_FOUND;
    return NULL;
}
static DWORD WINAPI host_GetModuleFileNameA(HMODULE h, char *buf, DWORD n)
{
    if ((h && h != (HMODULE)0x400000) || !n) return 0;
    if (n < sizeof command) { host_error = ERROR_INSUFFICIENT_BUFFER; memcpy(buf, command, n); return n; }
    memcpy(buf, command, sizeof command);
    return sizeof command - 1;
}
static FARPROC WINAPI host_GetProcAddress(HMODULE h, const char *name)
{
    if (h == (HMODULE)2 && !IS_INTRESOURCE(name))
        for (const HostImport *p = window_imports; p->name; p++)
            if (!strcmp(p->name, name)) return (FARPROC)p->function;
    /* Missing IsProcessorFeaturePresent makes the CRT run its own CPU check. */
    host_error = ERROR_PROC_NOT_FOUND;
    return NULL;
}
static BOOL WINAPI host_FreeLibrary(HMODULE h) { return h == (HMODULE)1 || h == (HMODULE)2; }
static void WINAPI host_OutputDebugStringA(const char *text)
{
    if (host_verbose) host_log("%s", host_detail(text));
}
static void WINAPI host_OutputDebugStringW(const WCHAR *text)
{
    if (!host_verbose) return;
    for (const WCHAR *p = text; *p; ++p)
        if (*p == '/' || *p == '\\') { host_log("[path omitted]\n"); return; }
    while (*text) { fputc(*text <= 127 ? *text : '?', stderr); text++; }
}
static HANDLE WINAPI host_GetCurrentProcess(void) { return (HANDLE)-1; }
static void WINAPI host_ExitProcess(UINT code) { host_log("ExitProcess(%u)\n", code); exit(code); }
static BOOL WINAPI host_TerminateProcess(HANDLE h, UINT code)
{
    if (h == host_GetCurrentProcess()) _Exit(code);
    host_error = ERROR_INVALID_HANDLE;
    return FALSE;
}
static void WINAPI host_RaiseException(DWORD code, DWORD flags, DWORD n, const ULONG_PTR *data)
{ host_fail("Unhandled retail exception %#lx at %p", code, __builtin_return_address(0)); }
static LPTOP_LEVEL_EXCEPTION_FILTER filter;
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI host_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER fn)
{
    LPTOP_LEVEL_EXCEPTION_FILTER old = filter;
    filter = fn;
    return old;
}
static LONG WINAPI host_UnhandledExceptionFilter(EXCEPTION_POINTERS *p)
{ return filter ? filter(p) : EXCEPTION_CONTINUE_SEARCH; }

/* One CRT heap on the game thread. Keep allocations naturally aligned for
 * both the old runtime and native GL uploads. */
static HANDLE WINAPI host_HeapCreate(DWORD flags, SIZE_T initial, SIZE_T max) { return malloc(1); }
static BOOL WINAPI host_HeapDestroy(HANDLE h) { free(h); return TRUE; }
static void *WINAPI host_HeapAlloc(HANDLE h, DWORD flags, SIZE_T n)
{ return flags & HEAP_ZERO_MEMORY ? calloc(1, n) : malloc(n); }
static BOOL WINAPI host_HeapFree(HANDLE h, DWORD flags, void *p) { free(p); return TRUE; }
static SIZE_T WINAPI host_HeapSize(HANDLE h, DWORD flags, void *p) { return malloc_usable_size(p); }
static void *WINAPI host_HeapReAlloc(HANDLE h, DWORD flags, void *p, SIZE_T n)
{
    size_t old = malloc_usable_size(p);
    if ((flags & HEAP_REALLOC_IN_PLACE_ONLY) && n > old) return NULL;
    void *out = realloc(p, n ? n : 1);
    if (out && (flags & HEAP_ZERO_MEMORY) && n > old) memset((char *)out + old, 0, n - old);
    return out;
}
static HLOCAL WINAPI host_LocalFree(HLOCAL p) { free(p); return NULL; }

typedef struct Region { struct Region *next; void *start; size_t size; } Region;
static Region *regions;
static Region **region_containing(void *p, size_t n)
{
    Region **r = &regions;
    while (*r) {
        uintptr_t offset = (uintptr_t)p - (uintptr_t)(*r)->start;
        if (offset < (*r)->size && n <= (*r)->size - offset) break;
        r = &(*r)->next;
    }
    return r;
}
static void *WINAPI host_VirtualAlloc(void *addr, SIZE_T size, DWORD type, DWORD protect)
{
    if (!size || size > UINT_MAX - 4095 || (protect != PAGE_READWRITE && protect != PAGE_NOACCESS)) {
        host_error = ERROR_INVALID_PARAMETER;
        return NULL;
    }
    size = (size + 4095) & ~4095u;
    int mode = (type & MEM_COMMIT) && protect == PAGE_READWRITE ? PROT_READ | PROT_WRITE : PROT_NONE;
    if (addr && !(type & MEM_RESERVE)) {
        if (*region_containing(addr, size) && !mprotect(addr, size, mode)) return addr;
    } else {
        Region *r = malloc(sizeof *r);
        if (!r) return NULL;
        void *start = mmap(addr, size, mode, MAP_PRIVATE | MAP_ANONYMOUS | (addr ? MAP_FIXED_NOREPLACE : 0), -1, 0);
        if (start != MAP_FAILED) {
            *r = (Region){regions, start, size};
            regions = r;
            return start;
        }
        free(r);
    }
    host_error = ERROR_NOT_ENOUGH_MEMORY;
    return NULL;
}
static BOOL WINAPI host_VirtualFree(void *addr, SIZE_T n, DWORD type)
{
    Region **slot = region_containing(addr, n), *r = *slot;
    if (r && type == MEM_RELEASE && !n && addr == r->start && !munmap(addr, r->size)) {
        *slot = r->next;
        free(r);
        return TRUE;
    }
    if (r && type == MEM_DECOMMIT && n && !mprotect(addr, n, PROT_NONE))
        return madvise(addr, n, MADV_DONTNEED) == 0;
    host_error = ERROR_INVALID_ADDRESS;
    return FALSE;
}

static void WINAPI host_InitializeCriticalSection(CRITICAL_SECTION *c)
{
    _Static_assert(sizeof(pthread_mutex_t) <= sizeof(*c), "i386 critical section layout");
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init((pthread_mutex_t *)c, &attr);
    pthread_mutexattr_destroy(&attr);
}
static void WINAPI host_DeleteCriticalSection(CRITICAL_SECTION *c) { pthread_mutex_destroy((pthread_mutex_t *)c); }
static void WINAPI host_EnterCriticalSection(CRITICAL_SECTION *c) { pthread_mutex_lock((pthread_mutex_t *)c); }
static void WINAPI host_LeaveCriticalSection(CRITICAL_SECTION *c) { pthread_mutex_unlock((pthread_mutex_t *)c); }

/* Audio can signal a buffer position while the engine closes its event. The
 * list and all event transitions share one lock; never call SDL under it. */
typedef struct Sync {
    struct Sync *next;
    bool mutex, manual, signaled;
    unsigned depth;
    pthread_t owner;
} Sync;
static Sync *syncs;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static Sync **find_sync(HANDLE h)
{
    Sync **p = &syncs;
    while (*p && *p != h) p = &(*p)->next;
    return p;
}
static HANDLE new_sync(bool mutex, bool manual, bool available)
{
    Sync *s = calloc(1, sizeof *s);
    if (!s) { host_error = ERROR_NOT_ENOUGH_MEMORY; return NULL; }
    pthread_mutex_lock(&lock);
    *s = (Sync){syncs, mutex, manual, available, mutex && !available, pthread_self()};
    syncs = s;
    pthread_mutex_unlock(&lock);
    host_error = ERROR_SUCCESS;
    return s;
}
static HANDLE WINAPI host_CreateEventA(SECURITY_ATTRIBUTES *sa, BOOL manual, BOOL set, const char *name)
{ return new_sync(false, manual, set); }
static HANDLE WINAPI host_CreateMutexA(SECURITY_ATTRIBUTES *sa, BOOL owned, const char *name)
{ return new_sync(true, false, !owned); }
static BOOL signal_sync(HANDLE h, bool mutex)
{
    pthread_mutex_lock(&lock);
    Sync *s = *find_sync(h);
    bool ok = s && s->mutex == mutex && (!mutex || (s->depth && pthread_equal(s->owner, pthread_self())));
    if (ok && (!mutex || !--s->depth)) {
        s->signaled = true;
        pthread_cond_broadcast(&changed);
    }
    pthread_mutex_unlock(&lock);
    if (!ok) host_error = ERROR_INVALID_HANDLE;
    return ok;
}
BOOL WINAPI host_SetEvent(HANDLE h) { return signal_sync(h, false); }
static BOOL WINAPI host_ReleaseMutex(HANDLE h) { return signal_sync(h, true); }
static BOOL WINAPI host_CloseHandle(HANDLE h)
{
    pthread_mutex_lock(&lock);
    Sync **p = find_sync(h), *s = *p;
    if (s) { *p = s->next; pthread_cond_broadcast(&changed); }
    pthread_mutex_unlock(&lock);
    if (!s) return host_file_close(h);
    free(s);
    return TRUE;
}
static DWORD WINAPI host_WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL all, DWORD ms)
{
    Sync *objects[MAXIMUM_WAIT_OBJECTS];
    if (!count || count > SDL_arraysize(objects)) { host_error = ERROR_INVALID_PARAMETER; return WAIT_FAILED; }
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_nsec += (ms % 1000) * 1000000;
    end.tv_sec += ms / 1000 + end.tv_nsec / 1000000000;
    end.tv_nsec %= 1000000000;
    DWORD result = WAIT_TIMEOUT;
    pthread_mutex_lock(&lock);
    for (;;) {
        unsigned ready = 0, first = count;
        for (unsigned i = 0; i < count; i++) {
            Sync *s = objects[i] = *find_sync(handles[i]);
            if (!s) { host_error = ERROR_INVALID_HANDLE; result = WAIT_FAILED; goto done; }
            if (s->signaled || (s->mutex && pthread_equal(s->owner, pthread_self()))) {
                if (!ready++) first = i;
            }
        }
        if (ready && (!all || ready == count)) {
            for (unsigned i = first; i < count; i++) {
                Sync *s = objects[i];
                if (!s->manual) s->signaled = false;
                if (s->mutex) { s->owner = pthread_self(); s->depth++; }
                if (!all) break;
            }
            result = WAIT_OBJECT_0 + first;
            break;
        }
        if (!ms || (ms == INFINITE ? pthread_cond_wait(&changed, &lock) : pthread_cond_timedwait(&changed, &lock, &end))) break;
    }
done:
    pthread_mutex_unlock(&lock);
    return result;
}
static DWORD WINAPI host_WaitForSingleObject(HANDLE h, DWORD ms) { return host_WaitForMultipleObjects(1, &h, FALSE, ms); }
static DWORD WINAPI host_GetTickCount(void) { return SDL_GetTicks(); }
static void WINAPI host_Sleep(DWORD ms) { SDL_Delay(ms); }
static BOOL WINAPI host_QueryPerformanceCounter(LARGE_INTEGER *v) { v->QuadPart = SDL_GetPerformanceCounter(); return TRUE; }
static BOOL WINAPI host_QueryPerformanceFrequency(LARGE_INTEGER *v) { v->QuadPart = SDL_GetPerformanceFrequency(); return TRUE; }
static SYSTEMTIME system_time(const struct tm *t, unsigned ms)
{
    return (SYSTEMTIME){t->tm_year+1900, t->tm_mon+1, t->tm_wday, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, ms};
}
static void now(SYSTEMTIME *out, bool local)
{
    struct timespec t;
    struct tm parts;
    clock_gettime(CLOCK_REALTIME, &t);
    if (local) localtime_r(&t.tv_sec, &parts); else gmtime_r(&t.tv_sec, &parts);
    *out = system_time(&parts, t.tv_nsec / 1000000);
}
static void WINAPI host_GetSystemTime(SYSTEMTIME *s) { now(s, false); }
static void WINAPI host_GetLocalTime(SYSTEMTIME *s) { now(s, true); }
static uint64_t ticks(const FILETIME *f) { return (uint64_t)f->dwHighDateTime << 32 | f->dwLowDateTime; }
static BOOL WINAPI host_FileTimeToSystemTime(const FILETIME *f, SYSTEMTIME *s)
{
    uint64_t value = ticks(f);
    time_t t = value / 10000000 - 11644473600LL;
    struct tm parts;
    if (!gmtime_r(&t, &parts)) return FALSE;
    *s = system_time(&parts, value / 10000 % 1000);
    return TRUE;
}
static BOOL WINAPI host_FileTimeToLocalFileTime(const FILETIME *in, FILETIME *out)
{
    uint64_t n = ticks(in);
    time_t t = n / 10000000 - 11644473600LL;
    struct tm parts;
    if (!localtime_r(&t, &parts)) return FALSE;
    n += parts.tm_gmtoff * 10000000LL;
    *out = (FILETIME){n, n >> 32};
    return TRUE;
}
static DWORD WINAPI host_GetTimeZoneInformation(TIME_ZONE_INFORMATION *info)
{
    time_t t = time(NULL);
    struct tm parts;
    localtime_r(&t, &parts);
    *info = (TIME_ZONE_INFORMATION){.Bias = -parts.tm_gmtoff / 60};
    return TIME_ZONE_ID_UNKNOWN;
}
static int WINAPI host_GetDateFormatA(LCID locale, DWORD flags, const SYSTEMTIME *date, const char *format, char *out, int n)
{
    SYSTEMTIME local;
    if (!date) { host_GetLocalTime(&local); date = &local; }
    char text[32];
    int size = snprintf(text, sizeof text, "%02u/%02u/%04u", date->wDay, date->wMonth, date->wYear) + 1;
    if (n && n < size) { host_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
    if (n) memcpy(out, text, size);
    return size;
}

static LONG WINAPI host_SHGetValueA(HKEY root, const char *path, const char *key, DWORD *type, void *out, DWORD *size)
{
    const char *value = NULL;
    if (!strcasecmp(path, "Software\\Infogrames Interactive\\Monopoly Tycoon")) {
        if (!strcasecmp(key, "Language") || !strcasecmp(key, "DefaultBoard")) value = "gb";
        if (!strcasecmp(key, "Setup")) value = "Max";
        if (!strcasecmp(key, "Path")) value = "C:\\Tycoon";
    }
    if (!value) { host_log("Registry value unavailable\n"); return ERROR_FILE_NOT_FOUND; }
    if (type) *type = REG_SZ;
    if (!size) return out ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
    size_t available = *size;
    *size = strlen(value) + 1;
    if (out && available < *size) return ERROR_MORE_DATA;
    if (out) memcpy(out, value, *size);
    return ERROR_SUCCESS;
}
static LONG WINAPI host_RegOpenKeyExA(HKEY root, const char *name, DWORD options, REGSAM access, HKEY *out)
{
    host_log("No system registry\n");
    *out = NULL;
    return ERROR_FILE_NOT_FOUND;
}
static unsigned com_depth;
static HRESULT WINAPI host_CoInitialize(void *reserved) { return com_depth++ ? S_FALSE : S_OK; }
static void WINAPI host_CoUninitialize(void) { if (com_depth) com_depth--; }
static HRESULT WINAPI host_CoCreateInstance(REFCLSID id, IUnknown *outer, DWORD context, REFIID iid, void **out)
{
    host_log("COM class %08lx unavailable (interface %08lx)\n", id->Data1, iid->Data1);
    *out = NULL;
    return REGDB_E_CLASSNOTREG;
}
static BOOL WINAPI host_DSETUP_11(DWORD *version, DWORD *revision)
{
    if (version) *version = 0x40008;
    if (revision) *revision = 0;
    return TRUE;
}
static INT_PTR WINAPI host_DialogBoxParamA(HINSTANCE h, const char *resource, HWND parent, DLGPROC fn, LPARAM arg)
{
    /* The native entry point selects Play (launcher command 0x42c). */
    if ((uintptr_t)resource == 0x7b && (uintptr_t)fn == 0x48ef80) {
        /* The original configuration dialog fills the mode capability table.
         * Without it, 0x4ef386 downgrades 32-bit textures before device init. */
        unsigned char (*enumerate_adapters)(void) = (void *)0x4eeae0;
        if (!enumerate_adapters()) host_fail("Cannot enumerate display adapters");
        *(DWORD *)0x86d58c = 0;
        return 2;
    }
    if ((uintptr_t)resource == 0x8e) {
        host_log("Unclean previous exit: continuing with the isolated native configuration\n");
        return 0;
    }
    host_fail("Unsupported dialog resource %p (procedure %p)", resource, fn);
}

const HostImport kernel_imports[] = {
    HOST_IMPORT(GetVersion), HOST_IMPORT(GetVersionExA), HOST_IMPORT(GetLastError),
    HOST_IMPORT(GetModuleHandleA), HOST_IMPORT(GetModuleFileNameA), HOST_IMPORT(GetProcAddress),
    {"LoadLibraryA", (void (*)(void))host_GetModuleHandleA}, HOST_IMPORT(FreeLibrary),
    HOST_IMPORT(GetCommandLineA), HOST_IMPORT(GetStartupInfoA), HOST_IMPORT(GetCurrentProcess),
    HOST_IMPORT(ExitProcess), HOST_IMPORT(TerminateProcess), HOST_IMPORT(RaiseException),
    HOST_IMPORT(SetUnhandledExceptionFilter), HOST_IMPORT(UnhandledExceptionFilter),
    HOST_IMPORT(OutputDebugStringA), HOST_IMPORT(OutputDebugStringW), HOST_IMPORT(LocalFree),
    HOST_IMPORT(HeapCreate), HOST_IMPORT(HeapDestroy), HOST_IMPORT(HeapAlloc), HOST_IMPORT(HeapFree),
    HOST_IMPORT(HeapReAlloc), HOST_IMPORT(HeapSize), HOST_IMPORT(VirtualAlloc), HOST_IMPORT(VirtualFree),
    HOST_IMPORT(InitializeCriticalSection), HOST_IMPORT(DeleteCriticalSection),
    HOST_IMPORT(EnterCriticalSection), HOST_IMPORT(LeaveCriticalSection),
    HOST_IMPORT(CreateMutexA), HOST_IMPORT(ReleaseMutex), HOST_IMPORT(CreateEventA), HOST_IMPORT(SetEvent),
    HOST_IMPORT(WaitForSingleObject), HOST_IMPORT(WaitForMultipleObjects), HOST_IMPORT(CloseHandle),
    HOST_IMPORT(GetTickCount), {"timeGetTime", (void (*)(void))host_GetTickCount}, HOST_IMPORT(Sleep),
    HOST_IMPORT(QueryPerformanceFrequency), HOST_IMPORT(QueryPerformanceCounter),
    HOST_IMPORT(GetSystemTime), HOST_IMPORT(GetLocalTime), HOST_IMPORT(GetTimeZoneInformation),
    HOST_IMPORT(FileTimeToSystemTime), HOST_IMPORT(FileTimeToLocalFileTime), HOST_IMPORT(GetDateFormatA),
    HOST_IMPORT(SHGetValueA), HOST_IMPORT(RegOpenKeyExA), HOST_IMPORT(CoInitialize),
    HOST_IMPORT(CoUninitialize), HOST_IMPORT(CoCreateInstance), HOST_IMPORT(DSETUP_11),
    HOST_IMPORT(DialogBoxParamA), HOST_END
};
