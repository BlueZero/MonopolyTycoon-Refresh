#include "window_internal.h"
#define DIRECTINPUT_VERSION 0x0700
#include <dinput.h>
#include <stdlib.h>
#include <string.h>

/* Offsets in the retail keyboard format are PC/AT make codes (DIK), not
 * SDL's USB usage numbers. Extended codes use the high bit. */
unsigned host_input_scancode(SDL_Scancode scan)
{
    static const BYTE keys[SDL_NUM_SCANCODES] = {
        [SDL_SCANCODE_A] = 30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44,
        [SDL_SCANCODE_1] = 2,3,4,5,6,7,8,9,10,11,
        [SDL_SCANCODE_RETURN] = 28,1,14,15,57,12,13,26,27,43,43,39,40,41,51,52,53,58,
        [SDL_SCANCODE_F1] = 59,60,61,62,63,64,65,66,67,68,87,88,
        [SDL_SCANCODE_PRINTSCREEN] = 183,70,197,210,199,201,211,207,209,205,203,208,200,
        [SDL_SCANCODE_NUMLOCKCLEAR] = 69,181,55,74,78,156,79,80,81,75,76,77,71,72,73,82,83,
        [SDL_SCANCODE_NONUSBACKSLASH] = 86,
        [SDL_SCANCODE_LCTRL] = 29,42,56,219,157,54,184,220
    };
    return (unsigned)scan < SDL_arraysize(keys) ? keys[scan] : 0;
}
UINT host_input_vkey(const SDL_Keysym *key)
{
    SDL_Keycode c = key->sym;
    if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    if (c >= 0 && c < 128) return c == SDLK_DELETE ? VK_DELETE : (UINT)c;
    if (c >= SDLK_F1 && c <= SDLK_F12) return VK_F1 + c - SDLK_F1;
    switch (c) {
    case SDLK_UP: return VK_UP; case SDLK_DOWN: return VK_DOWN;
    case SDLK_LEFT: return VK_LEFT; case SDLK_RIGHT: return VK_RIGHT;
    case SDLK_INSERT: return VK_INSERT; case SDLK_KP_ENTER: return VK_RETURN;
    case SDLK_HOME: return VK_HOME; case SDLK_END: return VK_END;
    case SDLK_PAGEUP: return VK_PRIOR; case SDLK_PAGEDOWN: return VK_NEXT;
    case SDLK_LSHIFT: case SDLK_RSHIFT: return VK_SHIFT;
    case SDLK_LCTRL: case SDLK_RCTRL: return VK_CONTROL;
    case SDLK_LALT: case SDLK_RALT: return VK_MENU;
    default: return 0;
    }
}

typedef struct Input {
    const void *vt;
    ULONG refs;
    struct Input *next;
    HWND window;
    bool keyboard, acquired, lost, overflow;
    DWORD size, capacity, count, first;
    BYTE keys[256];
    DIMOUSESTATE mouse;
    DIDEVICEOBJECTDATA buffer[16];
} Input;
static Input *devices;
static DWORD sequence;
static const IDirectInputDevice2AVtbl device_table;
static const IDirectInput7AVtbl input_table;

static ULONG WINAPI add_ref(Input *d) { return ++d->refs; }
static ULONG WINAPI release(Input *d)
{
    if (--d->refs) return d->refs;
    Input **p = &devices;
    while (*p != d) p = &(*p)->next;
    *p = d->next;
    free(d);
    return 0;
}
static HRESULT WINAPI query(Input *d, REFIID iid, void **out)
{
    *out = NULL;
    if (iid->Data1 && iid->Data1 != (d->vt == &device_table ? 0x5944e682u : 0x9a4cb684u)) return E_NOINTERFACE;
    add_ref(d);
    *out = d;
    return S_OK;
}
static Input *allocate(const void *vt)
{
    Input *d = calloc(1, sizeof *d);
    if (d) {
        d->vt = vt;
        d->refs = 1;
        d->next = devices;
        devices = d;
    }
    return d;
}
static HRESULT WINAPI create_device(Input *input, REFGUID guid, void **out, IUnknown *outer)
{
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    if (guid->Data1 != 0x6f1d2b60 && guid->Data1 != 0x6f1d2b61) return DIERR_DEVICENOTREG;
    Input *d = allocate(&device_table);
    if (!d) return E_OUTOFMEMORY;
    d->keyboard = guid->Data1 == 0x6f1d2b61;
    *out = d;
    return DI_OK;
}
static HRESULT WINAPI set_format(Input *d, const DIDATAFORMAT *format)
{
    if (format->dwDataSize != (d->keyboard ? sizeof d->keys : sizeof d->mouse)) return DIERR_INVALIDPARAM;
    d->size = format->dwDataSize;
    return DI_OK;
}
static HRESULT WINAPI set_cooperative(Input *d, HWND w, DWORD flags)
{
    if (!host_window_sdl(w)) return DIERR_INVALIDPARAM;
    d->window = w;
    return DI_OK;
}
static HRESULT WINAPI set_property(Input *d, REFGUID prop, const DIPROPHEADER *header)
{
    if ((uintptr_t)prop != 1 || header->dwSize != sizeof(DIPROPDWORD)) return DIERR_UNSUPPORTED;
    DWORD n = ((const DIPROPDWORD *)header)->dwData;
    if (n > SDL_arraysize(d->buffer)) return DIERR_INVALIDPARAM;
    d->capacity = n;
    d->count = d->first = 0;
    return DI_OK;
}
static HRESULT WINAPI acquire(Input *d)
{
    if (!d->size || !d->window) return DIERR_NOTINITIALIZED;
    if (!host_window_focused(d->window)) return DIERR_OTHERAPPHASPRIO;
    if (d->acquired) return S_FALSE;
    d->acquired = true;
    d->lost = d->overflow = false;
    d->first = d->count = 0;
    memset(d->keys, 0, sizeof d->keys);
    d->mouse = (DIMOUSESTATE){0};
    if (d->keyboard) {
        int count;
        const Uint8 *state = SDL_GetKeyboardState(&count);
        for (int i = 0; i < count; i++) if (state[i] && host_input_scancode(i)) d->keys[host_input_scancode(i)] = 128;
    }
    return DI_OK;
}
static HRESULT WINAPI unacquire(Input *d)
{
    bool had = d->acquired;
    d->acquired = d->lost = false;
    return had ? DI_OK : S_FALSE;
}
static HRESULT WINAPI get_state(Input *d, DWORD size, void *out)
{
    if (!d->acquired) return d->lost ? DIERR_INPUTLOST : DIERR_NOTACQUIRED;
    if (size != d->size || !out) return DIERR_INVALIDPARAM;
    if (d->keyboard) memcpy(out, d->keys, size);
    else {
        memcpy(out, &d->mouse, size);
        d->mouse.lX = d->mouse.lY = d->mouse.lZ = 0;
    }
    return DI_OK;
}
static HRESULT WINAPI get_data(Input *d, DWORD stride, DIDEVICEOBJECTDATA *out, DWORD *count, DWORD flags)
{
    if (!d->acquired) return d->lost ? DIERR_INPUTLOST : DIERR_NOTACQUIRED;
    if (stride != sizeof(*out) || !count) return DIERR_INVALIDPARAM;
    if (!d->capacity) return DIERR_NOTBUFFERED;
    if (*count > d->count) *count = d->count;
    if (out) for (DWORD i = 0; i < *count; i++) out[i] = d->buffer[(d->first + i) % d->capacity];
    HRESULT hr = d->overflow ? DI_BUFFEROVERFLOW : DI_OK;
    if (!(flags & DIGDD_PEEK)) {
        d->first = (d->first + *count) % d->capacity;
        d->count -= *count;
        d->overflow = false;
    }
    return hr;
}
static void record(Input *d, DWORD offset, DWORD value, DWORD timestamp)
{
    if (!d->capacity) return;
    if (d->count == d->capacity) {
        d->overflow = true;
        d->count--;
        d->first = (d->first + 1) % d->capacity;
    }
    DWORD slot = (d->first + d->count++) % d->capacity;
    d->buffer[slot] = (DIDEVICEOBJECTDATA){.dwOfs=offset, .dwData=value, .dwTimeStamp=timestamp, .dwSequence=++sequence};
}
void host_input_event(const SDL_Event *e, HWND hwnd)
{
    for (Input *d = devices; d; d = d->next) {
        if (!d->acquired || d->window != hwnd) continue;
        if (d->keyboard) {
            if ((e->type != SDL_KEYDOWN && e->type != SDL_KEYUP) || e->key.repeat) continue;
            unsigned scan = host_input_scancode(e->key.keysym.scancode);
            if (scan) {
                d->keys[scan] = e->type == SDL_KEYDOWN ? 128 : 0;
                record(d, scan, d->keys[scan], e->common.timestamp);
            }
        } else if (e->type == SDL_MOUSEMOTION) {
            d->mouse.lX += e->motion.xrel;
            d->mouse.lY += e->motion.yrel;
            if (e->motion.xrel) record(d, 0, e->motion.xrel, e->common.timestamp);
            if (e->motion.yrel) record(d, 4, e->motion.yrel, e->common.timestamp);
        } else if (e->type == SDL_MOUSEWHEEL) {
            int z = e->wheel.y * (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -120 : 120);
            d->mouse.lZ += z;
            record(d, 8, z, e->common.timestamp);
        } else if (e->type == SDL_MOUSEBUTTONDOWN || e->type == SDL_MOUSEBUTTONUP) {
            unsigned k = e->button.button;
            if (!k || k > 4) continue;
            k = k == SDL_BUTTON_RIGHT ? 1 : k == SDL_BUTTON_MIDDLE ? 2 : k - 1;
            d->mouse.rgbButtons[k] = e->type == SDL_MOUSEBUTTONDOWN ? 128 : 0;
            record(d, 12 + k, d->mouse.rgbButtons[k], e->common.timestamp);
        }
    }
}
void host_input_focus(HWND hwnd, bool focused)
{
    for (Input *d = devices; d; d = d->next)
        if (d->window == hwnd && !focused && d->acquired) { d->lost = true; d->acquired = false; }
}
void host_input_shutdown(void)
{
    while (devices) { devices->refs = 1; release(devices); }
}
#define METHOD(table, slot, fn) .slot = (__typeof__(((table *)0)->slot))fn
#define ROOT(slot, fn) METHOD(IDirectInput7AVtbl, slot, fn)
#define DEVICE(slot, fn) METHOD(IDirectInputDevice2AVtbl, slot, fn)
static const IDirectInput7AVtbl input_table = {
    ROOT(QueryInterface, query), ROOT(AddRef, add_ref), ROOT(Release, release), ROOT(CreateDevice, create_device)
};
static const IDirectInputDevice2AVtbl device_table = {
    DEVICE(QueryInterface, query), DEVICE(AddRef, add_ref), DEVICE(Release, release),
    DEVICE(SetProperty, set_property), DEVICE(SetCooperativeLevel, set_cooperative), DEVICE(SetDataFormat, set_format),
    DEVICE(Acquire, acquire), DEVICE(Unacquire, unacquire), DEVICE(GetDeviceState, get_state), DEVICE(GetDeviceData, get_data)
};
HRESULT WINAPI host_DirectInputCreateEx(HINSTANCE instance, DWORD version, REFIID iid, void **output, IUnknown *outer)
{
    if (!output) return E_POINTER;
    *output = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    if (version != 0x700 || iid->Data1 != 0x9a4cb684) return E_NOINTERFACE;
    *output = allocate(&input_table);
    return *output ? DI_OK : E_OUTOFMEMORY;
}
