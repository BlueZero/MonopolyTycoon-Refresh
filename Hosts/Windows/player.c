#include "platform.h"
#include <shellapi.h>
#include <stdio.h>
#include <wchar.h>

static int failure(const WCHAR *reason, bool check)
{
    if (check) fwprintf(stderr, L"Refresh: %ls\n", reason);
    else MessageBoxW(NULL, reason, L"Monopoly Tycoon Refresh", MB_OK | MB_ICONERROR);
    return 1;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR args, int show)
{
    bool check = !wcscmp(args, L"--check");
    if (*args && !check && wcscmp(args, L"--verbose"))
        return failure(L"Usage: MonopolyTycoon-Refresh.exe [--check | --verbose]", true);
    if (!win_prepare() || !win_verify())
        return failure(L"Put all three Refresh executables beside the original mc.exe. "
                       L"Monopoly Tycoon v1.4 (build 543) and its data files are required.", check);

    /* Windows supplies the 32-bit thread environment in a separate process.
     * A process exit code also survives faults that bypass the worker's report. */
    PROCESS_INFORMATION engine;
    if (!win_spawn(L"MonopolyTycoon-Engine.exe", args, &engine))
        return failure(L"Cannot start MonopolyTycoon-Engine.exe. Check the extracted files and WoW64 support.", check);
    CloseHandle(engine.hThread);
    DWORD code;
    bool done = WaitForSingleObject(engine.hProcess, INFINITE) == WAIT_OBJECT_0 && GetExitCodeProcess(engine.hProcess, &code);
    CloseHandle(engine.hProcess);
    if (!done) return failure(L"Could not read the engine's exit status.", check);
    if (code == 0) {
        if (check) puts("Refresh " REFRESH_VERSION " | Windows x64: retail 1.4 build 543 verified, WoW64 engine linked");
        return 0;
    }
    if (check) return failure(L"Engine verification failed. Confirm the game version and WoW64 support.", true);
    if (code == ERROR_BUSY) return failure(L"Cannot lock the private saves folder. Is the game already open?", false);
    WCHAR message[512];
    WCHAR report[WIN_PATH_CAP];
    bool saved = code == ERROR_EXCEPTION_IN_SERVICE && win_path(report, state_root, L"last-crash.txt") &&
                 GetFileAttributesW(report) != INVALID_FILE_ATTRIBUTES;
    if (!saved) {
        char text[256];
        snprintf(text, sizeof text, "Refresh " REFRESH_VERSION " | Windows x64\r\nEngine exit: 0x%08lx\r\n", code);
        saved = win_write(L"last-crash.txt", text);
    }
    swprintf(message, ARRAYSIZE(message), L"The game stopped unexpectedly (0x%08lX).\n%ls", code,
             saved ? L"Saved last-crash.txt locally. Open the report folder?" : L"The crash report could not be saved.");
    if (MessageBoxW(NULL, message, L"Monopoly Tycoon Refresh", MB_ICONERROR | (saved ? MB_YESNO : MB_OK)) == IDYES)
        ShellExecuteW(NULL, L"open", state_root, NULL, NULL, SW_SHOWNORMAL);
    return 1;
}
