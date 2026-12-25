/* Build 543, dialogs 123 and 141. Coordinates are client pixels at 96 DPI. */
#include "platform.h"
#include <SDL.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define WIDE_(s) L##s
#define WIDE(s) WIDE_(s)

enum {
    HOME_PLAY = 100, HOME_CONFIG, HOME_ADVANCED, HOME_REPORT, HOME_EXIT,
    CFG_VULKAN = 200, CFG_OPENGL, CFG_SOFTWARE, CFG_DEVICE, CFG_RESOLUTION,
    CFG_TEXTURE16, CFG_TEXTURE32, CFG_LOW, CFG_MEDIUM, CFG_HIGH,
    CFG_OUTPUT, CFG_MUTE, CFG_MUSIC, CFG_NETWORK,
    ADV_MOVIE = 300, ADV_WINDOW, ADV_MIXING, ADV_SOUND, ADV_FOG,
    ADV_MULTI, ADV_BILLBOARDS, ADV_CLEAN_PLAY
};

typedef UINT (WINAPI *WindowDpi)(HWND);
typedef BOOL (WINAPI *AdjustDpi)(LPRECT, DWORD, BOOL, DWORD, UINT);
typedef BOOL (WINAPI *SetDpiContext)(DPI_AWARENESS_CONTEXT);
static WindowDpi window_dpi_api;
static AdjustDpi adjust_dpi_api;
static HINSTANCE instance;

static int scaled(int pixels, UINT dpi)
{
    return MulDiv(pixels, (int)dpi, 96);
}

static void enable_dpi_awareness(void)
{
    HMODULE user = GetModuleHandleW(L"user32.dll");
    SetDpiContext set_context = (SetDpiContext)GetProcAddress(user, "SetProcessDpiAwarenessContext");
    window_dpi_api = (WindowDpi)GetProcAddress(user, "GetDpiForWindow");
    adjust_dpi_api = (AdjustDpi)GetProcAddress(user, "AdjustWindowRectExForDpi");
    if (!set_context || !set_context(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
        SetProcessDPIAware();
}

static UINT window_dpi(HWND window)
{
    if (window_dpi_api) return window_dpi_api(window);
    HDC dc = GetDC(window);
    UINT dpi = dc ? (UINT)GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(window, dc);
    return dpi;
}

static HFONT make_font(int pixels, UINT dpi)
{
    return CreateFontW(-scaled(pixels, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Tahoma");
}

static void show_error(HWND owner, const WCHAR *operation)
{
    DWORD error = GetLastError();
    WCHAR detail[1024], message[1400];
    if (!error || !FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                  NULL, error, 0, detail, (DWORD)COUNT(detail), NULL))
        wcscpy(detail, L"The operation could not be completed.");
    swprintf(message, COUNT(message), L"%ls\n\n%ls", operation, detail);
    MessageBoxW(owner, message, L"Monopoly Tycoon", MB_OK | MB_ICONERROR);
}

static void size_window(HWND window, HWND owner, int width, int height, UINT dpi,
                        const RECT *suggested)
{
    DWORD style = (DWORD)GetWindowLongPtrW(window, GWL_STYLE);
    DWORD extended = (DWORD)GetWindowLongPtrW(window, GWL_EXSTYLE);
    RECT frame = {0, 0, scaled(width, dpi), scaled(height, dpi)};
    if (adjust_dpi_api) adjust_dpi_api(&frame, style, FALSE, extended, dpi);
    else AdjustWindowRectEx(&frame, style, FALSE, extended);
    int w = frame.right - frame.left, h = frame.bottom - frame.top;
    int x, y;
    if (suggested) {
        x = suggested->left;
        y = suggested->top;
    } else {
        RECT center;
        MONITORINFO monitor = {.cbSize = sizeof monitor};
        GetMonitorInfoW(MonitorFromWindow(owner ? owner : window, MONITOR_DEFAULTTONEAREST), &monitor);
        if (owner) GetWindowRect(owner, &center);
        else center = monitor.rcWork;
        x = center.left + (center.right - center.left - w) / 2;
        y = center.top + (center.bottom - center.top - h) / 2;
        if (x + w > monitor.rcWork.right) x = monitor.rcWork.right - w;
        if (y + h > monitor.rcWork.bottom) y = monitor.rcWork.bottom - h;
        if (x < monitor.rcWork.left) x = monitor.rcWork.left;
        if (y < monitor.rcWork.top) y = monitor.rcWork.top;
    }
    SetWindowPos(window, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

typedef struct {
    const WCHAR *kind, *text;
    DWORD style;
    int id, x, y, width, height;
} Control;

#define GROUP(text, x, y, w, h) {L"BUTTON", text, BS_GROUPBOX | WS_GROUP, -1, x, y, w, h}
#define LABEL(text, x, y, w, h) {L"STATIC", text, SS_LEFT | WS_GROUP, -1, x, y, w, h}
#define RADIO(text, id, x, y, w, group) {L"BUTTON", text, BS_AUTORADIOBUTTON | WS_TABSTOP | (group), id, x, y, w, 20}
#define CHECK(text, id, x, y, w) {L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, id, x, y, w, 20}
#define COMBO(id, x, y, w) {L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | WS_GROUP, id, x, y, w, 155}
#define ACCEPT(text, x, y, w, h) {L"BUTTON", text, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP, IDOK, x, y, w, h}

static const Control configuration_controls[] = {
    GROUP(L"Renderer", 11, 9, 238, 171),
    RADIO(L"Vulkan", CFG_VULKAN, 91, 27, 148, WS_GROUP),
    RADIO(L"OpenGL", CFG_OPENGL, 91, 48, 148, 0),
    RADIO(L"Software (unavailable)", CFG_SOFTWARE, 91, 69, 150, 0),
    LABEL(L"Device", 20, 92, 220, 16),
    COMBO(CFG_DEVICE, 20, 108, 220),
    LABEL(L"Screen Resolution", 20, 133, 220, 16),
    COMBO(CFG_RESOLUTION, 20, 149, 220),
    GROUP(L"Texture Bit Depth", 255, 9, 154, 68),
    RADIO(L"16 Bit", CFG_TEXTURE16, 304, 27, 95, WS_GROUP),
    RADIO(L"32 Bit", CFG_TEXTURE32, 304, 48, 95, 0),
    GROUP(L"Texture Detail", 255, 80, 154, 100),
    RADIO(L"Low", CFG_LOW, 304, 100, 95, WS_GROUP),
    RADIO(L"Medium", CFG_MEDIUM, 304, 124, 95, 0),
    RADIO(L"High", CFG_HIGH, 304, 148, 95, 0),
    GROUP(L"Sound", 11, 185, 398, 76),
    LABEL(L"Device", 20, 207, 220, 16),
    COMBO(CFG_OUTPUT, 20, 224, 220),
    CHECK(L"No Sound", CFG_MUTE, 263, 205, 136),
    CHECK(L"No Music", CFG_MUSIC, 263, 231, 136),
    GROUP(L"Network Adaptor", 11, 269, 398, 66),
    COMBO(CFG_NETWORK, 20, 295, 380),
    ACCEPT(L"Done", 167, 349, 86, 26)
};

static const Control advanced_controls[] = {
    {L"STATIC", L"These options are provided in case you are experiencing difficulties\nin launching or running Monopoly Tycoon.",
     SS_CENTER, -1, 4, 7, 473, 32},
    GROUP(L"Miscellaneous", 9, 46, 220, 70),
    CHECK(L"Disable intro movie", ADV_MOVIE, 21, 63, 200),
    CHECK(L"Windowed mode", ADV_WINDOW, 21, 88, 200),
    GROUP(L"Sound", 243, 46, 229, 70),
    CHECK(L"Disable hardware mixing", ADV_MIXING, 255, 63, 208),
    CHECK(L"Disable 3D sound", ADV_SOUND, 255, 88, 208),
    GROUP(L"Video", 9, 125, 220, 88),
    CHECK(L"Disable fog", ADV_FOG, 21, 140, 200),
    CHECK(L"Disable multi-texturing", ADV_MULTI, 21, 163, 200),
    CHECK(L"Disable 2D billboards", ADV_BILLBOARDS, 21, 186, 200),
    GROUP(L"Gameplay", 243, 125, 229, 88),
    CHECK(L"Clean Play: fix known exploits", ADV_CLEAN_PLAY, 255, 140, 209),
    ACCEPT(L"OK", 203, 239, 75, 23)
};

typedef struct {
    Settings settings;
    bool advanced;
    UINT dpi;
    HFONT font;
    const Control *spec;
    size_t count;
    HWND controls[32];
} SettingsDialog;

_Static_assert(COUNT(configuration_controls) <= COUNT(((SettingsDialog *)0)->controls), "control capacity");
_Static_assert(COUNT(advanced_controls) <= COUNT(((SettingsDialog *)0)->controls), "control capacity");

static bool layout_settings(SettingsDialog *dialog)
{
    HFONT font = make_font(12, dialog->dpi);
    if (!font) return false;
    HFONT previous = dialog->font;
    dialog->font = font;
    for (size_t i = 0; i < dialog->count; ++i) {
        const Control *c = &dialog->spec[i];
        HWND child = dialog->controls[i];
        SendMessageW(child, WM_SETFONT, (WPARAM)font, FALSE);
        if (c->kind[0] == L'C')
            SendMessageW(child, CB_SETITEMHEIGHT, (WPARAM)-1, scaled(16, dialog->dpi));
        MoveWindow(child, scaled(c->x, dialog->dpi), scaled(c->y, dialog->dpi),
                   scaled(c->width, dialog->dpi), scaled(c->height, dialog->dpi), TRUE);
    }
    if (previous) DeleteObject(previous);
    return true;
}

static bool is_checked(HWND dialog, int id)
{
    return IsDlgButtonChecked(dialog, id) == BST_CHECKED;
}

static void check(HWND dialog, int id, int value)
{
    CheckDlgButton(dialog, id, value ? BST_CHECKED : BST_UNCHECKED);
}

static void populate_audio(HWND dialog, const Settings *settings)
{
    HWND outputs = GetDlgItem(dialog, CFG_OUTPUT);
    SendMessageW(outputs, CB_ADDSTRING, 0, (LPARAM)L"Primary Sound Driver");
    int selected = 0;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        int count = SDL_GetNumAudioDevices(0);
        for (int i = 0; i < count; ++i) {
            const char *name = SDL_GetAudioDeviceName(i, 0);
            if (!name) continue;
            size_t length = strlen(name) + 1;
            if (length > sizeof settings->audio) continue;
            WCHAR text[COUNT(settings->audio)];
            if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, text, (int)COUNT(text)))
                continue;
            char *copy = HeapAlloc(GetProcessHeap(), 0, length);
            if (!copy) continue;
            memcpy(copy, name, length);
            LRESULT item = SendMessageW(outputs, CB_ADDSTRING, 0, (LPARAM)text);
            if (item == CB_ERR || item == CB_ERRSPACE) {
                HeapFree(GetProcessHeap(), 0, copy);
                continue;
            }
            SendMessageW(outputs, CB_SETITEMDATA, (WPARAM)item, (LPARAM)copy);
            if (!strcmp(name, settings->audio)) selected = (int)item;
        }
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    SendMessageW(outputs, CB_SETCURSEL, selected, 0);
    SendMessageW(outputs, CB_SETDROPPEDWIDTH, scaled(400, window_dpi(dialog)), 0);
    EnableWindow(outputs, !settings->mute);
}

static void populate_settings(HWND window, SettingsDialog *dialog)
{
    const Settings *s = &dialog->settings;
    if (dialog->advanced) {
        check(window, ADV_MOVIE, s->no_movie);
        check(window, ADV_WINDOW, s->windowed);
        check(window, ADV_MIXING, !s->hardware_mixing);
        check(window, ADV_SOUND, s->no_3d);
        check(window, ADV_FOG, !s->fog);
        check(window, ADV_MULTI, !s->multitexture);
        check(window, ADV_BILLBOARDS, !s->halos);
        check(window, ADV_CLEAN_PLAY, s->clean_play);
        return;
    }
    check(window, CFG_OPENGL, true);
    EnableWindow(GetDlgItem(window, CFG_VULKAN), FALSE);
    EnableWindow(GetDlgItem(window, CFG_SOFTWARE), FALSE);
    HWND device = GetDlgItem(window, CFG_DEVICE);
    SendMessageW(device, CB_ADDSTRING, 0, (LPARAM)L"System default (OpenGL)");
    SendMessageW(device, CB_SETCURSEL, 0, 0);
    EnableWindow(device, FALSE);
    HWND resolution = GetDlgItem(window, CFG_RESOLUTION);
    for (size_t i = 0; i < COUNT(display_modes); ++i) {
        const DisplayMode *mode = &display_modes[i];
        WCHAR text[64];
        swprintf(text, COUNT(text), L"%d X %d X %d%ls", mode->width, mode->height, mode->depth,
                  mode->width * 9 == mode->height * 16 ? L" (16:9)" : L"");
        SendMessageW(resolution, CB_ADDSTRING, 0, (LPARAM)text);
    }
    SendMessageW(resolution, CB_SETCURSEL, s->mode, 0);
    check(window, s->texture == 16 ? CFG_TEXTURE16 : CFG_TEXTURE32, true);
    check(window, s->detail == 0 ? CFG_LOW : s->detail == 1 ? CFG_MEDIUM : CFG_HIGH, true);
    check(window, CFG_MUTE, s->mute);
    check(window, CFG_MUSIC, s->no_music);
    populate_audio(window, s);
    HWND network = GetDlgItem(window, CFG_NETWORK);
    SendMessageW(network, CB_ADDSTRING, 0, (LPARAM)L"Multiplayer unavailable");
    SendMessageW(network, CB_SETCURSEL, 0, 0);
    EnableWindow(network, FALSE);
}

static bool save_settings(HWND window, SettingsDialog *dialog)
{
    Settings *s = &dialog->settings;
    /* Windows uses its installed OpenGL driver, not Mesa's Linux software path. */
    s->software = 0;
    if (dialog->advanced) {
        s->no_movie = is_checked(window, ADV_MOVIE);
        s->windowed = is_checked(window, ADV_WINDOW);
        s->hardware_mixing = !is_checked(window, ADV_MIXING);
        s->no_3d = is_checked(window, ADV_SOUND);
        s->fog = !is_checked(window, ADV_FOG);
        s->multitexture = !is_checked(window, ADV_MULTI);
        s->halos = !is_checked(window, ADV_BILLBOARDS);
        s->clean_play = is_checked(window, ADV_CLEAN_PLAY);
    } else {
        s->mode = (int)SendDlgItemMessageW(window, CFG_RESOLUTION, CB_GETCURSEL, 0, 0);
        s->texture = is_checked(window, CFG_TEXTURE16) ? 16 : 32;
        s->detail = is_checked(window, CFG_LOW) ? 0 : is_checked(window, CFG_MEDIUM) ? 1 : 2;
        s->mute = is_checked(window, CFG_MUTE);
        s->no_music = is_checked(window, CFG_MUSIC);
        s->audio[0] = '\0';
        LRESULT item = SendDlgItemMessageW(window, CFG_OUTPUT, CB_GETCURSEL, 0, 0);
        if (item > 0) {
            const char *name = (const char *)SendDlgItemMessageW(window, CFG_OUTPUT, CB_GETITEMDATA, item, 0);
            if (name && name != (const char *)CB_ERR) strcpy(s->audio, name);
        }
    }
    if (win_save_settings(s)) return true;
    show_error(window, L"Cannot save the game settings.");
    return false;
}

static INT_PTR CALLBACK settings_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    SettingsDialog *dialog = (SettingsDialog *)GetWindowLongPtrW(window, GWLP_USERDATA);
    switch (message) {
    case WM_INITDIALOG:
        dialog = (SettingsDialog *)lparam;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)dialog);
        dialog->dpi = window_dpi(window);
        SetWindowTextW(window, dialog->advanced ? L"Advanced Options" : L"Configuration");
        for (size_t i = 0; i < dialog->count; ++i) {
            const Control *c = &dialog->spec[i];
            dialog->controls[i] = CreateWindowExW(0, c->kind, c->text, WS_CHILD | WS_VISIBLE | c->style,
                                                0, 0, 0, 0, window, (HMENU)(INT_PTR)c->id, instance, NULL);
            if (!dialog->controls[i]) {
                show_error(window, L"Cannot create the settings controls.");
                EndDialog(window, IDCANCEL);
                return TRUE;
            }
        }
        if (!layout_settings(dialog)) {
            show_error(window, L"Cannot create the settings font.");
            EndDialog(window, IDCANCEL);
            return TRUE;
        }
        populate_settings(window, dialog);
        size_window(window, GetParent(window), dialog->advanced ? 481 : 420,
                     dialog->advanced ? 271 : 390, dialog->dpi, NULL);
        SendMessageW(window, DM_SETDEFID, IDOK, 0);
        SetFocus(GetDlgItem(window, dialog->advanced ? IDOK : CFG_OPENGL));
        return FALSE;
    case WM_COMMAND:
        if (!dialog) break;
        switch (LOWORD(wparam)) {
        case CFG_MUTE:
            EnableWindow(GetDlgItem(window, CFG_OUTPUT), !is_checked(window, CFG_MUTE));
            return TRUE;
        case IDOK:
            if (save_settings(window, dialog)) EndDialog(window, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(window, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_DPICHANGED:
        if (dialog) {
            dialog->dpi = HIWORD(wparam);
            layout_settings(dialog);
            size_window(window, GetParent(window), dialog->advanced ? 481 : 420,
                         dialog->advanced ? 271 : 390, dialog->dpi, (const RECT *)lparam);
            InvalidateRect(window, NULL, TRUE);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        EndDialog(window, IDCANCEL);
        return TRUE;
    case WM_DESTROY:
        if (dialog) {
            HWND outputs = GetDlgItem(window, CFG_OUTPUT);
            if (outputs) {
                LRESULT count = SendMessageW(outputs, CB_GETCOUNT, 0, 0);
                for (LRESULT i = 1; i < count; ++i) {
                    void *name = (void *)SendMessageW(outputs, CB_GETITEMDATA, i, 0);
                    if (name && name != (void *)CB_ERR) HeapFree(GetProcessHeap(), 0, name);
                }
            }
            if (dialog->font) DeleteObject(dialog->font);
            dialog->font = NULL;
        }
        break;
    }
    return FALSE;
}

static void open_settings(HWND owner, bool advanced)
{
    SettingsDialog dialog = {0};
    if (!win_read_settings(&dialog.settings)) {
        show_error(owner, L"Cannot read the game settings.");
        return;
    }
    dialog.advanced = advanced;
    dialog.spec = advanced ? advanced_controls : configuration_controls;
    dialog.count = advanced ? COUNT(advanced_controls) : COUNT(configuration_controls);
    union { DWORD alignment; BYTE bytes[64]; } storage = {0};
    DLGTEMPLATE *template = (DLGTEMPLATE *)storage.bytes;
    template->style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME;
    template->dwExtendedStyle = WS_EX_CONTROLPARENT;
    template->cx = 260;
    template->cy = 240;
    /* Empty menu, default dialog class, empty title; no resource file or font block. */
    if (DialogBoxIndirectParamW(instance, template, owner, settings_proc, (LPARAM)&dialog) == -1)
        show_error(owner, L"Cannot open the settings dialog.");
}

typedef struct {
    HBITMAP bitmap;
    HDC image;
    HFONT font, version_font;
    HWND buttons[5];
    UINT dpi;
} Launcher;

static const WCHAR *const home_titles[] = {
    L"Play", L"Configuration", L"Advanced Options", L"Generate Diagnostic Report", L"Exit"
};
static const int home_y[] = {236, 259, 281, 303, 324};
static const int home_height[] = {23, 22, 22, 21, 23};

static bool layout_launcher(Launcher *launcher)
{
    HFONT font = make_font(11, launcher->dpi);
    HFONT version = make_font(10, launcher->dpi);
    if (!font || !version) {
        if (font) DeleteObject(font);
        if (version) DeleteObject(version);
        return false;
    }
    HFONT previous = launcher->font, old_version = launcher->version_font;
    launcher->font = font;
    launcher->version_font = version;
    for (size_t i = 0; i < COUNT(launcher->buttons); ++i) {
        SendMessageW(launcher->buttons[i], WM_SETFONT, (WPARAM)font, FALSE);
        MoveWindow(launcher->buttons[i], scaled(11, launcher->dpi), scaled(home_y[i], launcher->dpi),
                   scaled(363, launcher->dpi), scaled(home_height[i], launcher->dpi), TRUE);
    }
    if (previous) DeleteObject(previous);
    if (old_version) DeleteObject(old_version);
    return true;
}

static void draw_home_button(const DRAWITEMSTRUCT *item, const Launcher *launcher)
{
    RECT rect = item->rcItem;
    SetDCBrushColor(item->hDC, RGB(245, 245, 245));
    FillRect(item->hDC, &rect, GetStockObject(DC_BRUSH));
    bool pressed = (item->itemState & ODS_SELECTED) != 0;
    DrawEdge(item->hDC, &rect, pressed ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT);
    InflateRect(&rect, -scaled(3, launcher->dpi), -scaled(3, launcher->dpi));
    if (item->itemState & ODS_FOCUS) DrawFocusRect(item->hDC, &rect);
    if (pressed) OffsetRect(&rect, scaled(1, launcher->dpi), scaled(1, launcher->dpi));
    HFONT previous = SelectObject(item->hDC, launcher->font);
    SetBkMode(item->hDC, TRANSPARENT);
    SetTextColor(item->hDC, RGB(0, 0, 0));
    DrawTextW(item->hDC, home_titles[item->CtlID - HOME_PLAY], -1, &rect,
               DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(item->hDC, previous);
}

static void paint_launcher(HWND window, const Launcher *launcher)
{
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(window, &paint);
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, NULL);
    StretchBlt(dc, 0, 0, scaled(384, launcher->dpi), scaled(400, launcher->dpi),
                launcher->image, 0, 0, 384, 400, SRCCOPY);
    RECT version = {scaled(11, launcher->dpi), scaled(362, launcher->dpi),
                    scaled(374, launcher->dpi), scaled(386, launcher->dpi)};
    SetDCBrushColor(dc, RGB(245, 245, 245));
    FillRect(dc, &version, GetStockObject(DC_BRUSH));
    DrawEdge(dc, &version, EDGE_RAISED, BF_RECT | BF_ADJUST);
    DrawEdge(dc, &version, EDGE_SUNKEN, BF_RECT | BF_ADJUST);
    HFONT previous = SelectObject(dc, launcher->version_font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0, 0, 0));
    DrawTextW(dc, L"Monopoly Tycoon v1.4 (#543)  |  Refresh " WIDE(REFRESH_VERSION) L"  |  Windows x86-64",
               -1, &version, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, previous);
    EndPaint(window, &paint);
}

static LRESULT CALLBACK launcher_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    Launcher *launcher = (Launcher *)GetWindowLongPtrW(window, GWLP_USERDATA);
    switch (message) {
    case WM_CREATE:
        launcher = ((CREATESTRUCTW *)lparam)->lpCreateParams;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)launcher);
        launcher->dpi = window_dpi(window);
        for (size_t i = 0; i < COUNT(launcher->buttons); ++i) {
            launcher->buttons[i] = CreateWindowExW(0, L"BUTTON", home_titles[i],
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 0, 0,
                window, (HMENU)(INT_PTR)(HOME_PLAY + i), instance, NULL);
            if (!launcher->buttons[i]) return -1;
        }
        return layout_launcher(launcher) ? 0 : -1;
    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case IDOK:
        case HOME_PLAY: {
            PROCESS_INFORMATION process;
            if (!win_spawn(L"MonopolyTycoon-Refresh.exe", L"", &process))
                show_error(window, L"Cannot start MonopolyTycoon-Refresh.exe.");
            else {
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
                DestroyWindow(window);
            }
            return 0;
        }
        case HOME_CONFIG:
            open_settings(window, false);
            return 0;
        case HOME_ADVANCED:
            open_settings(window, true);
            return 0;
        case HOME_REPORT:
            if (!win_report(window)) show_error(window, L"Cannot generate the diagnostic report.");
            return 0;
        case IDCANCEL:
        case HOME_EXIT:
            DestroyWindow(window);
            return 0;
        }
        break;
    case WM_DPICHANGED:
        if (launcher) {
            launcher->dpi = HIWORD(wparam);
            layout_launcher(launcher);
            size_window(window, NULL, 384, 400, launcher->dpi, (const RECT *)lparam);
            InvalidateRect(window, NULL, FALSE);
        }
        return 0;
    case WM_DRAWITEM:
        if (launcher && wparam >= HOME_PLAY && wparam <= HOME_EXIT) {
            draw_home_button((const DRAWITEMSTRUCT *)lparam, launcher);
            return TRUE;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (launcher) {
            paint_launcher(window, launcher);
            return 0;
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE application, HINSTANCE previous, PWSTR command_line, int show)
{
    (void)previous;
    (void)command_line;
    instance = application;
    enable_dpi_awareness();
    SDL_SetMainReady();
    if (!win_prepare()) {
        show_error(NULL, L"Cannot locate the Monopoly Tycoon installation or private settings folder.");
        return 1;
    }
    WCHAR path[WIN_PATH_CAP];
    if (!win_path(path, game_root, L"gamedata\\loading.bmp")) {
        show_error(NULL, L"Cannot locate gamedata\\loading.bmp.");
        return 1;
    }
    Launcher launcher = {0};
    launcher.bitmap = LoadImageW(NULL, path, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION);
    if (!launcher.bitmap) {
        show_error(NULL, L"Cannot load the original gamedata\\loading.bmp.");
        return 1;
    }
    BITMAP bitmap;
    if (!GetObjectW(launcher.bitmap, sizeof bitmap, &bitmap) || bitmap.bmWidth < 384 || bitmap.bmHeight < 400) {
        MessageBoxW(NULL, L"The installed gamedata\\loading.bmp is too small or invalid.", L"Monopoly Tycoon",
                    MB_OK | MB_ICONERROR);
        DeleteObject(launcher.bitmap);
        return 1;
    }
    launcher.image = CreateCompatibleDC(NULL);
    if (!launcher.image) {
        show_error(NULL, L"Cannot create the launcher image.");
        DeleteObject(launcher.bitmap);
        return 1;
    }
    HGDIOBJ old_bitmap = SelectObject(launcher.image, launcher.bitmap);
    WNDCLASSW cls = {0};
    cls.lpfnWndProc = launcher_proc;
    cls.hInstance = instance;
    cls.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    cls.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    cls.lpszClassName = L"MonopolyTycoonRefreshLauncher";
    int result = 1;
    if (!RegisterClassW(&cls)) show_error(NULL, L"Cannot register the launcher window.");
    else {
        HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, cls.lpszClassName, L"Monopoly Tycoon",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, 400, 440, NULL, NULL, instance, &launcher);
        if (!window) show_error(NULL, L"Cannot create the launcher window.");
        else {
            size_window(window, NULL, 384, 400, launcher.dpi, NULL);
            ShowWindow(window, show);
            UpdateWindow(window);
            SetFocus(launcher.buttons[0]);
            MSG message;
            int status;
            while ((status = GetMessageW(&message, NULL, 0, 0)) > 0) {
                /* Keep the artwork buttons owner-drawn; dialog default-button
                 * styling must not replace BS_OWNERDRAW as keyboard focus moves. */
                if (message.message == WM_KEYDOWN) {
                    if (message.wParam == VK_TAB) {
                        SetFocus(GetNextDlgTabItem(window, GetFocus(), GetKeyState(VK_SHIFT) < 0));
                        SendMessageW(window, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS), 0);
                        continue;
                    }
                    if (message.wParam == VK_RETURN) {
                        HWND focus = GetFocus();
                        int id = IsChild(window, focus) ? GetDlgCtrlID(focus) : HOME_PLAY;
                        SendMessageW(window, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)focus);
                        continue;
                    }
                    if (message.wParam == VK_ESCAPE) {
                        DestroyWindow(window);
                        continue;
                    }
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (status == -1) {
                show_error(window, L"The launcher could not process a window message.");
                DestroyWindow(window);
            } else result = (int)message.wParam;
        }
        UnregisterClassW(cls.lpszClassName, instance);
    }
    if (launcher.font) DeleteObject(launcher.font);
    if (launcher.version_font) DeleteObject(launcher.version_font);
    SelectObject(launcher.image, old_bitmap);
    DeleteDC(launcher.image);
    DeleteObject(launcher.bitmap);
    return result;
}
