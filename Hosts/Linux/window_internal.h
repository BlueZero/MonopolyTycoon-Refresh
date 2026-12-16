#ifndef TYCOON_WINDOW_INTERNAL_H
#define TYCOON_WINDOW_INTERNAL_H

#include "host.h"
#include <unknwn.h>

SDL_Window *host_window_sdl(HWND hwnd);
bool host_window_focused(HWND hwnd);
void host_input_event(const SDL_Event *event, HWND hwnd);
void host_input_focus(HWND hwnd, bool focused);
void host_input_shutdown(void);
unsigned host_input_scancode(SDL_Scancode scan);
UINT host_input_vkey(const SDL_Keysym *key);
HRESULT WINAPI host_DirectInputCreateEx(HINSTANCE instance, DWORD version,
                                      REFIID iid, void **output, IUnknown *outer);

#endif
