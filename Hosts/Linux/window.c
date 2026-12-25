#include "window_internal.h"
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* HWNDs are stable slot addresses, not SDL objects exposed to the guest. */
typedef struct {
    SDL_Window *sdl;
    WNDPROC proc;
    DWORD style;
    const char *class_name;
    bool focused, dirty;
} Window;
static Window windows[4];
static WNDCLASSA classes[8];
static HWND focus, capture;
static int desktop, stock[32], cursor_count;
static MSG queue[256];
static unsigned queued;
static WPARAM buttons;
SDL_Window *host_window;

static Window *lookup(HWND h)
{
    for (size_t i = 0; i < SDL_arraysize(windows); i++)
        if (h == (HWND)&windows[i] && windows[i].sdl) return &windows[i];
    return NULL;
}
SDL_Window *host_window_sdl(HWND h) { Window *w = lookup(h); return w ? w->sdl : NULL; }
bool host_window_focused(HWND h) { Window *w = lookup(h); return w && w->focused; }
static HWND from_id(Uint32 id)
{
    SDL_Window *s = SDL_GetWindowFromID(id);
    if (s) for (size_t i = 0; i < SDL_arraysize(windows); i++) if (windows[i].sdl == s) return (HWND)&windows[i];
    return NULL;
}
static void enqueue(HWND h, UINT id, WPARAM wp, LPARAM lp)
{
    if (id == WM_MOUSEMOVE && queued && queue[queued-1].message == id && queue[queued-1].hwnd == h) queued--;
    if (queued == SDL_arraysize(queue)) host_fail("Game message queue full");
    queue[queued++] = (MSG){.hwnd=h, .message=id, .wParam=wp, .lParam=lp, .time=SDL_GetTicks()};
}
static LRESULT WINAPI host_SendMessageA(HWND h, UINT id, WPARAM wp, LPARAM lp)
{
    Window *w = lookup(h);
    return w ? w->proc(h, id, wp, lp) : 0;
}
static void focus_changed(HWND h, bool active)
{
    Window *w = lookup(h);
    if (!w || w->focused == active) return;
    w->focused = active;
    if (active) focus = h;
    else { if (focus == h) focus = NULL; buttons = 0; }
    host_input_focus(h, active);
    enqueue(h, WM_ACTIVATEAPP, active, 0);
    enqueue(h, WM_ACTIVATE, active ? WA_ACTIVE : WA_INACTIVE, 0);
    enqueue(h, active ? WM_SETFOCUS : WM_KILLFOCUS, 0, 0);
}
static void WINAPI host_PostQuitMessage(int code) { enqueue(NULL, WM_QUIT, code, 0); }
/* The retail client sees its selected mode even on a wider desktop. Use
 * the same aspect-fit rectangle for presentation and pointer coordinates. */
SDL_Rect host_game_view(int width, int height)
{
    const DisplayMode *mode = &display_modes[host_settings.mode];
    int w = SDL_min(width, height * mode->width / mode->height);
    int h = SDL_min(height, width * mode->height / mode->width);
    return (SDL_Rect){(width - w) / 2, (height - h) / 2, w, h};
}

static void map_fullscreen_event(SDL_Event *e, SDL_Window *window)
{
    const DisplayMode *mode = &display_modes[host_settings.mode];
    if (e->type == SDL_WINDOWEVENT && e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
        e->window.data1 = mode->width;
        e->window.data2 = mode->height;
    }
    if (e->type != SDL_MOUSEMOTION && e->type != SDL_MOUSEBUTTONDOWN && e->type != SDL_MOUSEBUTTONUP) return;
    int w, h;
    SDL_GetWindowSize(window, &w, &h);
    SDL_Rect view = host_game_view(w, h);
    if (!view.w || !view.h) return;
    if (e->type == SDL_MOUSEMOTION) {
        int x = e->motion.x - view.x, y = e->motion.y - view.y;
        e->motion.x = x * mode->width / view.w;
        e->motion.y = y * mode->height / view.h;
        /* Difference of mapped endpoints retains slow single-pixel motion. */
        e->motion.xrel = e->motion.x - (x - e->motion.xrel) * mode->width / view.w;
        e->motion.yrel = e->motion.y - (y - e->motion.yrel) * mode->height / view.h;
    } else {
        e->button.x = (e->button.x - view.x) * mode->width / view.w;
        e->button.y = (e->button.y - view.y) * mode->height / view.h;
    }
}

void host_pump(void)
{
    SDL_Event e;
    while (queued + 4 < SDL_arraysize(queue) && SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) {
            if (host_window) enqueue(from_id(SDL_GetWindowID(host_window)), WM_CLOSE, 0, 0);
            else host_PostQuitMessage(0);
            continue;
        }
        if (e.type != SDL_WINDOWEVENT && e.type != SDL_KEYDOWN && e.type != SDL_KEYUP &&
            e.type != SDL_TEXTINPUT && e.type != SDL_MOUSEMOTION && e.type != SDL_MOUSEWHEEL &&
            e.type != SDL_MOUSEBUTTONUP && e.type != SDL_MOUSEBUTTONDOWN) continue;
        HWND h = from_id(e.window.windowID);
        if (!h) continue;
        if (!host_settings.windowed && host_window_sdl(h) == host_window)
            map_fullscreen_event(&e, host_window);
        if (e.type == SDL_MOUSEBUTTONDOWN && host_window_sdl(h) == host_window)
            host_crash_press(&e.button);
        host_input_event(&e, h);
        switch (e.type) {
        case SDL_WINDOWEVENT:
            switch (e.window.event) {
            case SDL_WINDOWEVENT_CLOSE: enqueue(h, WM_CLOSE, 0, 0); break;
            case SDL_WINDOWEVENT_FOCUS_GAINED: focus_changed(h, true); break;
            case SDL_WINDOWEVENT_FOCUS_LOST: focus_changed(h, false); break;
            case SDL_WINDOWEVENT_EXPOSED: lookup(h)->dirty = true; break;
            case SDL_WINDOWEVENT_MINIMIZED: enqueue(h, WM_SIZE, SIZE_MINIMIZED, 0); break;
            case SDL_WINDOWEVENT_SIZE_CHANGED: enqueue(h, WM_SIZE, SIZE_RESTORED, MAKELPARAM(e.window.data1, e.window.data2)); break;
            }
            break;
        case SDL_KEYDOWN: case SDL_KEYUP: {
            UINT vk = host_input_vkey(&e.key.keysym);
            bool down = e.type == SDL_KEYDOWN;
            if ((e.key.keysym.mod & KMOD_ALT) && vk == VK_F4 && down) enqueue(h, WM_CLOSE, 0, 0);
            else if (vk) {
                UINT scan = host_input_scancode(e.key.keysym.scancode);
                LPARAM lp = 1 | ((scan & 127) << 16) | ((scan & 128) << 17) | (down ? (e.key.repeat ? 1u<<30 : 0) : 3u<<30);
                enqueue(h, down ? WM_KEYDOWN : WM_KEYUP, vk, lp);
                if (down && (vk == VK_BACK || vk == VK_RETURN || vk == VK_ESCAPE || vk == VK_TAB)) enqueue(h, WM_CHAR, vk, lp);
            }
            break;
        }
        case SDL_TEXTINPUT:
            for (const unsigned char *s = (void *)e.text.text; *s && queued < SDL_arraysize(queue); s++) {
                if (*s < 128) enqueue(h, WM_CHAR, *s, 1);
                else if ((*s == 0xc2 || *s == 0xc3) && s[1]) { unsigned high = *s & 3; enqueue(h, WM_CHAR, (high << 6) | (*++s & 63), 1); }
            }
            break;
        case SDL_MOUSEMOTION:
            enqueue(h, WM_MOUSEMOVE, buttons, MAKELPARAM(e.motion.x, e.motion.y));
            break;
        case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
            bool down = e.type == SDL_MOUSEBUTTONDOWN;
            UINT mask, id;
            switch (e.button.button) {
            case SDL_BUTTON_LEFT: mask = MK_LBUTTON; id = WM_LBUTTONDOWN; break;
            case SDL_BUTTON_RIGHT: mask = MK_RBUTTON; id = WM_RBUTTONDOWN; break;
            case SDL_BUTTON_MIDDLE: mask = MK_MBUTTON; id = WM_MBUTTONDOWN; break;
            default: continue;
            }
            buttons = down ? buttons | mask : buttons & ~mask;
            LPARAM pt = MAKELPARAM(e.button.x, e.button.y);
            enqueue(h, id + !down, buttons, pt);
            if (down && e.button.clicks == 2) enqueue(h, id + 2, buttons, pt);
            break;
        }
        case SDL_MOUSEWHEEL: enqueue(h, WM_MOUSEWHEEL, MAKEWPARAM(buttons, e.wheel.y * 120), 0); break;
        }
    }
}
static BOOL WINAPI host_PeekMessageA(MSG *out, HWND h, UINT low, UINT high, UINT flags)
{
    if (!queued) host_pump();
    for (unsigned i = 0; i < queued; i++) {
        MSG m = queue[i];
        if (m.message != WM_QUIT && ((h && m.hwnd != h) || ((low || high) && (m.message < low || m.message > high)))) continue;
        *out = m;
        if (flags & PM_REMOVE) { queued--; memmove(queue+i, queue+i+1, (queued-i)*sizeof(MSG)); }
        return TRUE;
    }
    return FALSE;
}
static BOOL WINAPI host_TranslateMessage(const MSG *m)
{
    /* Character messages come from SDL_TEXTINPUT, with the current keymap. */
    return m->message == WM_KEYDOWN || m->message == WM_KEYUP;
}
static LRESULT WINAPI host_DispatchMessageA(const MSG *m) { return host_SendMessageA(m->hwnd,m->message,m->wParam,m->lParam); }
static ATOM WINAPI host_RegisterClassA(const WNDCLASSA *c)
{
    for (unsigned i = 0; i < SDL_arraysize(classes); i++) if (!classes[i].lpfnWndProc) {
        classes[i] = *c;
        return i + 1;
    }
    host_error = ERROR_NOT_ENOUGH_MEMORY;
    return 0;
}
static WNDCLASSA *find_class(const char *name)
{
    for (unsigned i = 0; i < SDL_arraysize(classes); i++)
        if (classes[i].lpfnWndProc && (IS_INTRESOURCE(name) ? (uintptr_t)name == i+1 : !strcmp(classes[i].lpszClassName,name))) return &classes[i];
    return NULL;
}
static BOOL WINAPI host_UnregisterClassA(const char *name, HINSTANCE instance)
{
    WNDCLASSA *c = find_class(name);
    if (c) *c = (WNDCLASSA){0};
    return c != NULL;
}
static HWND WINAPI host_CreateWindowExA(DWORD ex, const char *name, const char *title, DWORD style, int x, int y,
                                         int width, int height, HWND parent, HMENU menu, HINSTANCE instance, void *param)
{
    WNDCLASSA *c = find_class(name);
    if (!c) { host_error = ERROR_CANNOT_FIND_WND_CLASS; return NULL; }
    Window *w = NULL;
    for (size_t i = 0; i < SDL_arraysize(windows); i++) if (!windows[i].sdl) { w = &windows[i]; break; }
    if (!w) host_fail("Too many game windows");
    host_log("Window: %s %dx%d\n", c->lpszClassName, width, height);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_Window *s = SDL_CreateWindow(title ? title : "Monopoly Tycoon", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     width, height, SDL_WINDOW_HIDDEN | SDL_WINDOW_OPENGL);
    if (!s) host_fail("Cannot create game window: %s", host_detail(SDL_GetError()));
    *w = (Window){s, c->lpfnWndProc, style, c->lpszClassName, false, false};
    HWND h = (HWND)w;
    if (!host_window || !strcmp(w->class_name, "Monopoly Tycoon MainWindow")) host_window = s;
    CREATESTRUCTA data = {param,instance,menu,parent,height,width,y,x,style,title,name,ex};
    host_SendMessageA(h, WM_CREATE, 0, (LPARAM)&data);
    if (style & WS_VISIBLE) SDL_ShowWindow(s);
    return h;
}
static BOOL WINAPI host_DestroyWindow(HWND h)
{
    Window *w = lookup(h);
    if (!w) return FALSE;
    host_SendMessageA(h, WM_DESTROY, 0, 0);
    host_input_focus(h, false);
    if (focus == h) focus = NULL;
    if (host_window == w->sdl) host_window = NULL;
    SDL_DestroyWindow(w->sdl);
    *w = (Window){0};
    return TRUE;
}
static LRESULT WINAPI host_DefWindowProcA(HWND h, UINT id, WPARAM wp, LPARAM lp)
{
    if (id == WM_CLOSE) host_DestroyWindow(h);
    return id == WM_NCCREATE || id == WM_NCACTIVATE;
}
static BOOL WINAPI host_ShowWindow(HWND h, int cmd)
{
    Window *w = lookup(h);
    if (!w) return FALSE;
    BOOL visible = (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_SHOWN) != 0;
    if (cmd == SW_HIDE) SDL_HideWindow(w->sdl);
    else if (cmd == SW_MINIMIZE) SDL_MinimizeWindow(w->sdl);
    else SDL_ShowWindow(w->sdl);
    return visible;
}
static HWND WINAPI host_SetFocus(HWND h)
{
    HWND old = focus;
    Window *w = lookup(h);
    if (w) { SDL_RaiseWindow(w->sdl); focus_changed(h, true); }
    return old;
}
static BOOL WINAPI host_SetForegroundWindow(HWND h)
{
    if (!lookup(h)) return FALSE;
    host_ShowWindow(h, SW_SHOW);
    host_SetFocus(h);
    return TRUE;
}
static HWND WINAPI host_GetActiveWindow(void) { return focus; }
static HWND WINAPI host_SetCapture(HWND h) { HWND old = capture; if (!SDL_CaptureMouse(SDL_TRUE)) capture = h; return old; }
static BOOL WINAPI host_ReleaseCapture(void) { capture = NULL; return !SDL_CaptureMouse(SDL_FALSE); }
static BOOL WINAPI host_IsWindowVisible(HWND h) { SDL_Window *s = host_window_sdl(h); return s && (SDL_GetWindowFlags(s) & SDL_WINDOW_SHOWN); }
static BOOL WINAPI host_EnumWindows(WNDENUMPROC fn, LPARAM lp)
{
    for (size_t i = 0; i < SDL_arraysize(windows); i++) if (windows[i].sdl && !fn((HWND)&windows[i],lp)) return FALSE;
    return TRUE;
}
static HWND WINAPI host_FindWindowA(const char *name, const char *title)
{
    for (size_t i = 0; i < SDL_arraysize(windows); i++) {
        Window *w = &windows[i];
        if (w->sdl && (!name || !strcasecmp(name,w->class_name)) && (!title || !strcasecmp(title,SDL_GetWindowTitle(w->sdl)))) return (HWND)w;
    }
    return NULL;
}
static BOOL WINAPI host_SetWindowTextA(HWND h, const char *title)
{
    SDL_Window *s = host_window_sdl(h);
    if (s) SDL_SetWindowTitle(s, title);
    return s != NULL;
}
static HWND WINAPI host_GetDesktopWindow(void) { return (HWND)&desktop; }
static int WINAPI host_GetSystemMetrics(int what)
{
    SDL_DisplayMode mode;
    if (SDL_GetDesktopDisplayMode(0, &mode)) return 0;
    switch (what) {
    case SM_CXSCREEN: case SM_CXFULLSCREEN: return mode.w;
    case SM_CYSCREEN: case SM_CYFULLSCREEN: return mode.h;
    case SM_MOUSEPRESENT: return 1;
    case SM_CMOUSEBUTTONS: return 3;
    default: return 0;
    }
}
static BOOL WINAPI host_SetRect(RECT *r, int left, int top, int right, int bottom)
{ *r = (RECT){left,top,right,bottom}; return TRUE; }
static BOOL WINAPI host_AdjustWindowRectEx(RECT *r, DWORD style, BOOL menu, DWORD ex)
{
    /* SDL_CreateWindow takes the client extent directly, excluding decorations. */
    return r && r->right >= r->left && r->bottom >= r->top;
}
static BOOL WINAPI host_GetClientRect(HWND h, RECT *r)
{
    if (h == host_GetDesktopWindow()) return host_SetRect(r,0,0,host_GetSystemMetrics(SM_CXSCREEN),host_GetSystemMetrics(SM_CYSCREEN));
    SDL_Window *s = host_window_sdl(h);
    if (!s) return FALSE;
    if (!host_settings.windowed && s == host_window && (SDL_GetWindowFlags(s) & SDL_WINDOW_OPENGL)) {
        const DisplayMode *mode = &display_modes[host_settings.mode];
        return host_SetRect(r, 0, 0, mode->width, mode->height);
    }
    int width,height;
    SDL_GetWindowSize(s,&width,&height);
    return host_SetRect(r,0,0,width,height);
}
static BOOL WINAPI host_ClientToScreen(HWND h, POINT *pt)
{
    SDL_Window *s = host_window_sdl(h);
    if (!s) return FALSE;
    int x,y;
    SDL_GetWindowPosition(s,&x,&y);
    pt->x += x; pt->y += y;
    return TRUE;
}
static BOOL WINAPI host_GetWindowRect(HWND h, RECT *r)
{
    if (!host_GetClientRect(h,r)) return FALSE;
    if (h != host_GetDesktopWindow()) {
        POINT point = {0};
        host_ClientToScreen(h,&point);
        r->left = point.x; r->right += point.x; r->top = point.y; r->bottom += point.y;
    }
    return TRUE;
}
static BOOL WINAPI host_SetWindowPos(HWND h, HWND order, int x, int y, int cx, int cy, UINT flags)
{
    SDL_Window *s = host_window_sdl(h);
    if (!s) return FALSE;
    if (!(flags & SWP_NOMOVE)) SDL_SetWindowPosition(s,x,y);
    if (!(flags & SWP_NOSIZE)) SDL_SetWindowSize(s,cx,cy);
    if (flags & SWP_SHOWWINDOW) SDL_ShowWindow(s);
    if (flags & SWP_HIDEWINDOW) SDL_HideWindow(s);
    return TRUE;
}
static HDC WINAPI host_GetDC(HWND h) { return (HDC)(h ? h : host_GetDesktopWindow()); }
static int WINAPI host_ReleaseDC(HWND h, HDC dc) { return dc == host_GetDC(h); }
static int WINAPI host_GetDeviceCaps(HDC dc, int what)
{
    if (what == BITSPIXEL) return display_modes[host_settings.mode].depth;
    if (what == PLANES) return 1;
    if (what == HORZRES || what == VERTRES) return host_GetSystemMetrics(what == HORZRES ? SM_CXSCREEN : SM_CYSCREEN);
    return 0;
}
static HGDIOBJ WINAPI host_GetStockObject(int index) { return (unsigned)index < SDL_arraysize(stock) ? (HGDIOBJ)&stock[index] : NULL; }
static HDC WINAPI host_BeginPaint(HWND h, PAINTSTRUCT *ps)
{
    *ps = (PAINTSTRUCT){.hdc=host_GetDC(h)};
    host_GetClientRect(h,&ps->rcPaint);
    if (lookup(h)) lookup(h)->dirty = false;
    return ps->hdc;
}
static BOOL WINAPI host_EndPaint(HWND h, const PAINTSTRUCT *ps) { return host_ReleaseDC(h,ps->hdc); }
static BOOL WINAPI host_InvalidateRect(HWND h, const RECT *r, BOOL erase)
{
    Window *w = lookup(h);
    if (w) w->dirty = true;
    return w != NULL;
}
static BOOL WINAPI host_UpdateWindow(HWND h)
{
    Window *w = lookup(h);
    if (w && w->dirty) { w->dirty = false; host_SendMessageA(h, WM_PAINT, 0, 0); }
    return w != NULL;
}
static int WINAPI host_ShowCursor(BOOL show)
{
    cursor_count += show ? 1 : -1;
    SDL_ShowCursor(cursor_count >= 0 ? SDL_ENABLE : SDL_DISABLE);
    return cursor_count;
}
static HCURSOR WINAPI host_SetCursor(HCURSOR c)
{
    SDL_Cursor *old = SDL_GetCursor();
    SDL_SetCursor(c ? (SDL_Cursor *)c : SDL_GetDefaultCursor());
    return (HCURSOR)old;
}
static BOOL WINAPI host_DestroyCursor(HCURSOR c)
{
    if (!c || (SDL_Cursor *)c == SDL_GetDefaultCursor()) return FALSE;
    if ((SDL_Cursor *)c == SDL_GetCursor()) SDL_SetCursor(SDL_GetDefaultCursor());
    SDL_FreeCursor((SDL_Cursor *)c);
    return TRUE;
}
static HCURSOR WINAPI host_LoadCursorA(HINSTANCE instance, const char *name)
{ return (HCURSOR)SDL_GetDefaultCursor(); }
static HANDLE WINAPI host_LoadImageA(HINSTANCE instance, const char *name, UINT type, int width, int height, UINT flags)
{
    if (type != IMAGE_CURSOR || !(flags & LR_LOADFROMFILE) || IS_INTRESOURCE(name)) return NULL;
#ifdef _WIN32
    char path[4 * 32768]; /* UTF-8 expansion of a maximum-length Windows path. */
#else
    char path[PATH_MAX];
#endif
    if (!host_path(name,path,sizeof path,false)) return NULL;
    /* The installed CURs are 32x32, bottom-up 4bpp XOR plus a 1bpp AND mask.
     * SDL opens UTF-8 paths through the wide Windows file API. */
    unsigned char b[766];
#ifdef _WIN32
    SDL_RWops *file = SDL_RWFromFile(path,"rb");
    if (!file) return NULL;
    size_t n = SDL_RWread(file,b,1,sizeof b);
    SDL_RWclose(file);
#else
    FILE *file = fopen(path,"rb");
    if (!file) return NULL;
    size_t n = fread(b,1,sizeof b,file);
    fclose(file);
#endif
    if (n != sizeof b || b[2] != 2 || b[6] != 32 || b[7] != 32 || b[36] != 4 || b[18] != 22) return NULL;
    uint32_t pixels[32*32];
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) {
        unsigned row = 31-y;
        BYTE pair = b[126 + row*16 + x/2];
        BYTE *rgb = b + 62 + 4 * (x%2 ? pair&15 : pair>>4);
        pixels[y*32+x] = b[638+row*4+x/8] & (128>>(x%8)) ? 0 : 0xff000000u | rgb[2]<<16 | rgb[1]<<8 | rgb[0];
    }
    SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormatFrom(pixels,32,32,32,128,SDL_PIXELFORMAT_ARGB8888);
    if (!surface) return NULL;
    SDL_Cursor *cursor = SDL_CreateColorCursor(surface,b[10],b[12]);
    SDL_FreeSurface(surface);
    return cursor;
}
/* No native system menu or Win32 icon resources are installed. */
static HMENU WINAPI host_LoadMenuA(HINSTANCE instance, const char *id) { host_error = ERROR_RESOURCE_TYPE_NOT_FOUND; return NULL; }
static BOOL WINAPI host_DestroyMenu(HMENU menu) { host_error = ERROR_INVALID_MENU_HANDLE; return FALSE; }
static HICON WINAPI host_LoadIconA(HINSTANCE instance, const char *id) { host_error = ERROR_RESOURCE_TYPE_NOT_FOUND; return NULL; }
static int WINAPI host_MessageBoxA(HWND h, const char *text, const char *caption, UINT flags)
{
    fprintf(stderr, "%s: %s\n", caption ? host_detail(caption) : "Monopoly Tycoon", text ? host_detail(text) : "");
    SDL_MessageBoxButtonData buttons[2] = {{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, IDOK,"OK"},
                                         {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, IDCANCEL,"Cancel"}};
    int count = 1;
    if ((flags & 15) == MB_YESNO) {
        buttons[0].text="Yes"; buttons[0].buttonid=IDYES; buttons[1].text="No"; buttons[1].buttonid=IDNO; count=2;
    } else if ((flags & 15) == MB_OKCANCEL) count=2;
    SDL_MessageBoxData box = {SDL_MESSAGEBOX_WARNING,host_window_sdl(h),caption,text,count,buttons,NULL};
    int id;
    if (SDL_ShowMessageBox(&box,&id) || id < 0) return buttons[count-1].buttonid;
    return id;
}
void host_window_shutdown(void)
{
    host_input_shutdown();
    for (size_t i=0; i<SDL_arraysize(windows); i++) if (windows[i].sdl) SDL_DestroyWindow(windows[i].sdl);
    host_window = NULL;
}
const HostImport window_imports[] = {
    HOST_IMPORT(DirectInputCreateEx), HOST_IMPORT(RegisterClassA), HOST_IMPORT(UnregisterClassA),
    HOST_IMPORT(CreateWindowExA), HOST_IMPORT(DestroyWindow), HOST_IMPORT(DefWindowProcA),
    HOST_IMPORT(SendMessageA), HOST_IMPORT(PeekMessageA), HOST_IMPORT(TranslateMessage),
    HOST_IMPORT(DispatchMessageA), HOST_IMPORT(PostQuitMessage), HOST_IMPORT(ShowWindow),
    HOST_IMPORT(SetFocus), HOST_IMPORT(SetForegroundWindow), HOST_IMPORT(GetActiveWindow),
    HOST_IMPORT(SetCapture), HOST_IMPORT(ReleaseCapture), HOST_IMPORT(IsWindowVisible),
    HOST_IMPORT(EnumWindows), HOST_IMPORT(FindWindowA), HOST_IMPORT(SetWindowTextA),
    HOST_IMPORT(GetDesktopWindow), HOST_IMPORT(GetSystemMetrics), HOST_IMPORT(SetRect),
    HOST_IMPORT(AdjustWindowRectEx), HOST_IMPORT(GetClientRect), HOST_IMPORT(ClientToScreen),
    HOST_IMPORT(GetWindowRect), HOST_IMPORT(SetWindowPos), HOST_IMPORT(GetDC), HOST_IMPORT(ReleaseDC),
    HOST_IMPORT(GetDeviceCaps), HOST_IMPORT(GetStockObject), HOST_IMPORT(BeginPaint), HOST_IMPORT(EndPaint),
    HOST_IMPORT(InvalidateRect), HOST_IMPORT(UpdateWindow), HOST_IMPORT(ShowCursor), HOST_IMPORT(SetCursor),
    HOST_IMPORT(DestroyCursor), HOST_IMPORT(LoadCursorA), HOST_IMPORT(LoadImageA), HOST_IMPORT(LoadMenuA),
    HOST_IMPORT(DestroyMenu), HOST_IMPORT(LoadIconA), HOST_IMPORT(MessageBoxA), HOST_END
};
