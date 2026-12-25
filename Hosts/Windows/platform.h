#ifndef REFRESH_WINDOWS_PLATFORM_H
#define REFRESH_WINDOWS_PLATFORM_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdbool.h>
#include "settings.h"

#define WIN_PATH_CAP 32768
extern WCHAR game_root[WIN_PATH_CAP], state_root[WIN_PATH_CAP];
bool win_path(WCHAR *dest, const WCHAR *root, const WCHAR *relative);
bool win_prepare(void);
bool win_read_settings(Settings *s);
bool win_save_settings(const Settings *s);
bool win_spawn(const WCHAR *name, const WCHAR *args, PROCESS_INFORMATION *process);
bool win_report(HWND owner);
const void *win_image(void);
bool win_verify(void);
bool win_lock(void);
bool win_write(const WCHAR *name, const char *text);
#endif
