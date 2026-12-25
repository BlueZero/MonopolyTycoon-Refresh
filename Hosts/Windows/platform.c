#include "platform.h"
#include "identity.h"
#include <shellapi.h>
#include "../Common/config.h"
#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#include <shlobj.h>
#include <wchar.h>

WCHAR game_root[WIN_PATH_CAP], state_root[WIN_PATH_CAP];
static HANDLE lock;

bool win_path(WCHAR *dest, const WCHAR *root, const WCHAR *relative)
{
    size_t n = wcslen(root), m = wcslen(relative);
    if (n + m + 2 > WIN_PATH_CAP) return false;
    if (dest != root) memcpy(dest, root, n * sizeof *dest);
    if (n && dest[n-1] != L'\\') dest[n++] = L'\\';
    memcpy(dest+n, relative, (m+1) * sizeof *dest);
    return true;
}

static bool inside(const WCHAR *a, const WCHAR *b)
{
    size_t n = wcslen(b);
    return !_wcsnicmp(a, b, n) && (!a[n] || a[n] == L'\\' || b[n-1] == L'\\');
}

bool win_prepare(void)
{
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) return false;
    DWORD len = GetModuleFileNameW(NULL, game_root, WIN_PATH_CAP);
    if (!len || len >= WIN_PATH_CAP) return false;
    WCHAR *slash = wcsrchr(game_root, L'\\');
    if (!slash) return false;
    slash[slash == game_root + 2] = 0;
    WCHAR *local = NULL;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &local))) return false;
    bool ok = win_path(state_root, local, L"MonopolyTycoon-Refresh");
    CoTaskMemFree(local);
    return ok && !inside(state_root, game_root) && !inside(game_root, state_root);
}

static HANDLE regular(const WCHAR *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return f;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileType(f) != FILE_TYPE_DISK || !GetFileInformationByHandle(f, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        CloseHandle(f);
        SetLastError(ERROR_INVALID_DATA);
        return INVALID_HANDLE_VALUE;
    }
    return f;
}

/* Hash the exact private snapshot consumed by the engine, not a path that is
 * reopened after the launcher has checked it. */
const void *win_image(void)
{
    WCHAR path[WIN_PATH_CAP];
    if (!win_path(path, game_root, L"mc.exe")) return NULL;
    HANDLE f = regular(path);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    DWORD got;
    BYTE *bytes = NULL, hash[32];
    if (GetFileSizeEx(f, &size) && size.QuadPart == RETAIL_SIZE)
        bytes = malloc(RETAIL_SIZE);
    bool ok = bytes && ReadFile(f, bytes, RETAIL_SIZE, &got, NULL) && got == RETAIL_SIZE;
    CloseHandle(f);
    BCRYPT_ALG_HANDLE alg;
    if (ok && BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        ok = BCryptHash(alg, NULL, 0, bytes, RETAIL_SIZE, hash, sizeof hash) == 0;
        BCryptCloseAlgorithmProvider(alg, 0);
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; ok && i < sizeof hash; i++)
            ok = RETAIL_SHA256[2*i] == hex[hash[i] >> 4] && RETAIL_SHA256[2*i+1] == hex[hash[i] & 15];
        if (ok) return bytes;
    }
    free(bytes);
    return NULL;
}

bool win_verify(void)
{
    static const WCHAR *const names[] = {L"max\\archive.DIR", L"max\\archive.bin", L"data.prm", L"scripts\\GAMESTART\\hub.lua"};
    WCHAR path[WIN_PATH_CAP];
    for (size_t i = 0; i < ARRAYSIZE(names); ++i) {
        if (!win_path(path, game_root, names[i])) return false;
        HANDLE f = regular(path);
        if (f == INVALID_HANDLE_VALUE) return false;
        CloseHandle(f);
    }
    const void *bytes = win_image();
    if (!bytes) return false;
    free((void *)bytes);
    return true;
}

bool win_spawn(const WCHAR *name, const WCHAR *args, PROCESS_INFORMATION *process)
{
    WCHAR path[WIN_PATH_CAP], line[WIN_PATH_CAP];
    if (!win_path(path, game_root, name) || swprintf(line, WIN_PATH_CAP, L"\"%ls\" %ls", path, args) < 0) return false;
    STARTUPINFOW si = {.cb = sizeof si};
    return CreateProcessW(path, line, NULL, NULL, FALSE, 0, NULL, game_root, &si, process);
}

static HANDLE acquire(void)
{
    if (!CreateDirectoryW(state_root, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return NULL;
    DWORD attr = GetFileAttributesW(state_root);
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return NULL;
    WCHAR path[WIN_PATH_CAP];
    if (!win_path(path, state_root, L".refresh-lock")) return NULL;
    HANDLE f = CreateFileW(path, GENERIC_READ, 0, NULL, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    return f == INVALID_HANDLE_VALUE ? NULL : f;
}

bool win_lock(void)
{
    if (!lock) lock = acquire();
    return lock != NULL;
}

/* Transfer ownership of the Win32 handle to stdio, even on failure. */
static FILE *binary_stream(HANDLE file, int access, const char *mode)
{
    int fd = _open_osfhandle((intptr_t)file, access | _O_BINARY);
    if (fd < 0) { CloseHandle(file); return NULL; }
    FILE *stream = _fdopen(fd, mode);
    if (!stream) _close(fd);
    return stream;
}

static int load_config(Settings *s, FILE *preserve)
{
    WCHAR path[WIN_PATH_CAP];
    if (!win_path(path, state_root, L"config.cfg")) return -1;
    config_defaults(s);
    HANDLE f = regular(path);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 1 : -1;
    FILE *in = binary_stream(f, _O_RDONLY, "rb");
    return in ? config_parse(in, s, preserve) : -1;
}

static bool replace(const WCHAR *name, const Settings *settings, const char *text)
{
    WCHAR path[WIN_PATH_CAP], temp[WIN_PATH_CAP];
    if (!win_path(path, state_root, name) || !win_path(temp, state_root, L".refresh-new")) return false;
    DeleteFileW(temp);
    /* Older Microsoft runtimes reject fopen's 'x' mode. Keep exclusive
     * creation in Win32 and never truncate an existing temporary file. */
    HANDLE f = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    FILE *out = binary_stream(f, _O_WRONLY, "wb");
    if (!out) { DeleteFileW(temp); return false; }
    bool ok = true;
    if (settings) {
        Settings previous;
        int status = load_config(&previous, out);
        ok = status >= 0;
        if (ok) config_print(out, settings, status == 1);
    } else ok = fputs(text, out) >= 0;
    ok = ok && !ferror(out) && !fflush(out) && !_commit(_fileno(out));
    if (fclose(out) || !ok || !MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp);
        return false;
    }
    return true;
}

bool win_read_settings(Settings *s)
{
    HANDLE f = lock ? lock : acquire();
    if (!f) return false;
    int status = load_config(s, NULL);
    bool ok = status == 0 || (status == 1 && (!lock || replace(L"config.cfg", s, NULL)));
    s->software = 0; /* No Mesa software selection on Windows. */
    if (!lock) CloseHandle(f);
    return ok;
}

bool win_save_settings(const Settings *s)
{
    HANDLE f = lock ? lock : acquire();
    if (!f) return false;
    bool ok = replace(L"config.cfg", s, NULL);
    if (!lock) CloseHandle(f);
    return ok;
}

bool win_write(const WCHAR *name, const char *text)
{
    HANDLE f = lock ? lock : acquire();
    if (!f) return false;
    bool ok = replace(name, NULL, text);
    if (!lock) CloseHandle(f);
    return ok;
}

bool win_report(HWND owner)
{
    Settings s;
    if (!win_read_settings(&s)) return false;
    DisplayMode mode = display_modes[s.mode];
    char report[1024];
    snprintf(report, sizeof report, "MonopolyTycoon-Refresh " REFRESH_VERSION " | " REFRESH_PLATFORM "\r\n"
             "Retail 1.4 build 543: %s\r\nOpenGL: %dx%d, %d-bit, %s\r\n"
             "Sound: %s, music: %s, intro: %s, Clean Play: %s\r\n",
             win_verify() ? "verified" : "missing or incompatible", mode.width, mode.height, mode.depth,
             s.windowed ? "windowed" : "fullscreen", s.mute ? "off" : "on", s.no_music ? "off" : "on",
             s.no_movie ? "off" : "on", s.clean_play ? "on" : "off");
    if (!win_write(L"diagnostics.txt", report)) return false;
    if (MessageBoxW(owner, L"Saved diagnostics.txt locally. Nothing was uploaded. Open the report folder?",
                    L"Diagnostic Report", MB_YESNO | MB_ICONINFORMATION) == IDYES)
        ShellExecuteW(owner, L"open", state_root, NULL, NULL, SW_SHOWNORMAL);
    return true;
}
