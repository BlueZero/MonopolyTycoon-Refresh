#ifndef TYCOON_HOST_H
#define TYCOON_HOST_H

/* Win32 types and stdcall declarations only. No Wine runtime or Windows DLLs. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>
#ifdef REFRESH_GUEST
#include <linux/limits.h>
#endif
#include <SDL.h>
#include <windows.h>
#include "settings.h"

_Static_assert(sizeof(void *) == 4 && sizeof(WCHAR) == 2, "retail i386 ABI required");
typedef struct { const char *name; void (*function)(void); } HostImport;
#define HOST_IMPORT(name) {#name, (void (*)(void))host_##name}
#define HOST_END {NULL, NULL}
extern const HostImport file_imports[], video_imports[], window_imports[], audio_imports[];
extern SDL_Window *host_window;
SDL_Rect host_game_view(int width, int height);
extern const char *host_game, *host_state;
extern bool host_verbose;
extern Settings host_settings;
SDL_AudioDeviceID host_open_output(const SDL_AudioSpec *wanted, SDL_AudioSpec *actual, int changes);
extern _Thread_local DWORD host_error;
_Noreturn void host_fail(const char *format, ...) __attribute__((format(printf, 1, 2)));
void host_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* External diagnostics can contain paths with spaces. Omit the entire
 * detail rather than guessing where the private filename ends. */
static inline const char *host_detail(const char *text)
{
    return strpbrk(text, "/\\") ? "[path omitted]" : text;
}
void host_crash_init(int state, uintptr_t base, size_t size);
void host_crash_error(const char *format, uintptr_t caller);
void host_crash_frame(unsigned count);
void host_crash_press(const SDL_MouseButtonEvent *button);
void host_crash_item(const char *label, int id);
void host_crash_vehicle(const char *label, int id);
void host_crash_menu(bool single, unsigned item);
void host_presented(void);
void host_pump(void);
void host_video_shutdown(void);
extern bool host_splash;
void host_panel_offset(int pixels);
int host_get_panel_offset(void);
void host_draw_splash(void);
void host_bind_call(uintptr_t site, uintptr_t destination);
void host_panels_bind(const DisplayMode *mode);
void host_startup_bind(void);
void host_auction_bind(void);
#if !defined(_WIN32) && !defined(REFRESH_LIBAV)
int host_decoder_start(char *const args[], pid_t *child, int *output, int *sound);
bool host_decoder_finish(pid_t child, bool finished);
#endif
void host_music_bind(void);
void host_music_update(void);
void host_audio_shutdown(void);
void host_window_shutdown(void);
void host_files_init(void);
bool host_file_close(HANDLE handle);
bool host_path(const char *guest, char *output, size_t capacity, bool writing);

#endif
