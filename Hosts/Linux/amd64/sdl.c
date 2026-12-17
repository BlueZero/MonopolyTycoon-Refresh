#include "bridge.h"
#include <SDL.h>
#include <pthread.h>
#include <stdlib.h>

/* Only these explicitly described structures cross the i386 ABI. SDL objects
 * remain native; their guest representations are typed, non-reused IDs. */
typedef struct {
    int32_t freq;
    uint16_t format;
    uint8_t channels, silence;
    uint16_t samples, padding;
    uint32_t size, callback, userdata;
} GuestAudioSpec;

typedef struct {
    uint32_t format;
    int32_t w, h, refresh_rate;
    uint32_t driverdata;
} GuestDisplayMode;

typedef struct {
    uint32_t flags;
    int32_t buttonid;
    uint32_t text;
} GuestMessageBoxButton;

typedef struct {
    uint32_t flags, window, title, message;
    int32_t numbuttons;
    uint32_t buttons, colors;
} GuestMessageBox;

typedef struct { uint32_t words[14]; } GuestEvent;

_Static_assert(sizeof(int) == 4, "SDL requires 32-bit int fields");
_Static_assert(sizeof(GuestAudioSpec) == 24, "i386 SDL_AudioSpec layout");
_Static_assert(sizeof(GuestDisplayMode) == 20, "i386 SDL_DisplayMode layout");
_Static_assert(sizeof(GuestMessageBoxButton) == 12, "i386 message box button layout");
_Static_assert(sizeof(GuestMessageBox) == 28, "i386 message box layout");
_Static_assert(sizeof(SDL_Event) == sizeof(GuestEvent), "SDL_Event ABI size");
_Static_assert(sizeof(SDL_MouseButtonEvent) == 28, "SDL mouse button ABI");
_Static_assert(sizeof(SDL_Keysym) == 16, "SDL keysym ABI");

typedef struct { char *data; size_t capacity; } LowString;

typedef enum {
    OBJECT_WINDOW, OBJECT_CONTEXT, OBJECT_CURSOR, OBJECT_SURFACE,
    OBJECT_DISPLAY_DATA, OBJECT_EVENT_DATA, OBJECT_SYSWM
} ObjectKind;

typedef struct Object {
    struct Object *next;
    void *native;
    uint32_t id;
    ObjectKind kind;
    LowString text;
} Object;

static pthread_mutex_t objects_mutex = PTHREAD_MUTEX_INITIALIZER;
static Object *objects;
static uint32_t next_object_id = 1;
static LowString audio_driver;
static uint8_t *keyboard;
static int keyboard_count;

static uint32_t copy_string(LowString *out, const char *text)
{
    if (!text) return 0;
    size_t size = strlen(text) + 1;
    if (size > out->capacity) {
        char *data = out->data ? low_realloc(out->data, size) : low_alloc(size);
        if (!data) { SDL_OutOfMemory(); return 0; }
        out->data = data;
        out->capacity = size;
    }
    memcpy(out->data, text, size);
    return word(out->data);
}

static Object *find_object(uint32_t id, ObjectKind kind)
{
    for (Object *object = objects; object; object = object->next)
        if (object->id == id && object->kind == kind) return object;
    return NULL;
}

static uint32_t remember_object(void *native, ObjectKind kind)
{
    if (!native) return 0;
    pthread_mutex_lock(&objects_mutex);
    for (Object *object = objects; object; object = object->next) {
        if (object->native == native && object->kind == kind) {
            uint32_t id = object->id;
            pthread_mutex_unlock(&objects_mutex);
            return id;
        }
    }
    if (!next_object_id) {
        pthread_mutex_unlock(&objects_mutex);
        SDL_SetError("SDL bridge handle space exhausted");
        return 0;
    }
    Object *object = calloc(1, sizeof *object);
    if (!object) {
        pthread_mutex_unlock(&objects_mutex);
        SDL_OutOfMemory();
        return 0;
    }
    object->native = native;
    object->kind = kind;
    object->id = next_object_id++;
    object->next = objects;
    objects = object;
    uint32_t id = object->id;
    pthread_mutex_unlock(&objects_mutex);
    return id;
}

static void *native_object(uint32_t id, ObjectKind kind)
{
    if (!id) return NULL;
    pthread_mutex_lock(&objects_mutex);
    Object *object = find_object(id, kind);
    void *native = object ? object->native : NULL;
    pthread_mutex_unlock(&objects_mutex);
    if (!native) SDL_SetError("Invalid SDL bridge handle");
    return native;
}

static void *forget_object(uint32_t id, ObjectKind kind)
{
    pthread_mutex_lock(&objects_mutex);
    Object **link = &objects;
    while (*link && ((*link)->id != id || (*link)->kind != kind)) link = &(*link)->next;
    Object *object = *link;
    void *native = NULL;
    if (object) {
        *link = object->next;
        native = object->native;
        low_free(object->text.data);
        free(object);
    }
    pthread_mutex_unlock(&objects_mutex);
    if (id && !native) SDL_SetError("Invalid SDL bridge handle");
    return native;
}

static void forget_objects(bool all)
{
    pthread_mutex_lock(&objects_mutex);
    Object **link = &objects;
    while (*link) {
        Object *object = *link;
        /* Surfaces and user-event data are not owned by the video subsystem. */
        if (!all && (object->kind == OBJECT_SURFACE || object->kind == OBJECT_EVENT_DATA)) {
            link = &object->next;
            continue;
        }
        *link = object->next;
        if (all && object->kind == OBJECT_SURFACE) SDL_FreeSurface(object->native);
        low_free(object->text.data);
        free(object);
    }
    if (all) {
        low_free(keyboard);
        keyboard = NULL;
        keyboard_count = 0;
    }
    pthread_mutex_unlock(&objects_mutex);
}

static void destroy_error_string(void *value)
{
    LowString *text = value;
    low_free(text->data);
    free(text);
}

static pthread_key_t error_key;
static pthread_once_t error_once = PTHREAD_ONCE_INIT;
static int error_key_result = -1;

static void create_error_key(void)
{
    error_key_result = pthread_key_create(&error_key, destroy_error_string);
}

uint64_t gate_SDL_GetError(const uint32_t *a)
{
    (void)a;
    pthread_once(&error_once, create_error_key);
    if (error_key_result) return 0;
    LowString *text = pthread_getspecific(error_key);
    if (!text) {
        text = calloc(1, sizeof *text);
        if (!text) { SDL_OutOfMemory(); return 0; }
        if (pthread_setspecific(error_key, text)) { free(text); return 0; }
    }
    return copy_string(text, SDL_GetError());
}

static bool refresh_keyboard(bool create)
{
    int count;
    const Uint8 *state = SDL_GetKeyboardState(&count);
    pthread_mutex_lock(&objects_mutex);
    if (!keyboard && !create) {
        pthread_mutex_unlock(&objects_mutex);
        return true;
    }
    if (count != keyboard_count) {
        uint8_t *data = keyboard ? low_realloc(keyboard, (size_t)count) : low_alloc((size_t)count);
        if (!data) {
            pthread_mutex_unlock(&objects_mutex);
            SDL_OutOfMemory();
            return false;
        }
        keyboard = data;
        keyboard_count = count;
    }
    memcpy(keyboard, state, (size_t)count);
    pthread_mutex_unlock(&objects_mutex);
    return true;
}

uint64_t gate_SDL_GetKeyboardState(const uint32_t *a)
{
    if (!refresh_keyboard(true)) return 0;
    if (a[0]) *(int32_t *)ptr(a[0]) = keyboard_count;
    return word(keyboard);
}

static uint32_t copy_event_string(char *native)
{
    if (!native) return 0;
    size_t size = strlen(native) + 1;
    char *text = low_alloc(size);
    if (text) memcpy(text, native, size);
    SDL_free(native);
    if (!text) { SDL_OutOfMemory(); return 0; }
    return word(text);
}

static bool export_event(const SDL_Event *native, GuestEvent *guest)
{
    *guest = (GuestEvent){0};
    uint32_t *out = guest->words;
    switch (native->type) {
    case SDL_TEXTEDITING_EXT:
        memcpy(out, native, 12);
        out[3] = copy_event_string(native->editExt.text);
        out[4] = (uint32_t)native->editExt.start;
        out[5] = (uint32_t)native->editExt.length;
        return out[3] != 0;
    case SDL_DROPFILE: case SDL_DROPTEXT: case SDL_DROPBEGIN: case SDL_DROPCOMPLETE: {
        bool has_file = native->drop.file != NULL;
        memcpy(out, native, 8);
        out[2] = copy_event_string(native->drop.file);
        out[3] = native->drop.windowID;
        return !has_file || out[2] != 0;
    }
    case SDL_SYSWMEVENT:
        memcpy(out, native, 8);
        out[2] = remember_object(native->syswm.msg, OBJECT_SYSWM);
        return !native->syswm.msg || out[2] != 0;
    case SDL_CONTROLLERSENSORUPDATE:
        memcpy(out, native, 28);
        memcpy((uint8_t *)out + 28, &native->csensor.timestamp_us, 8);
        return true;
    case SDL_SENSORUPDATE:
        memcpy(out, native, 36);
        memcpy((uint8_t *)out + 36, &native->sensor.timestamp_us, 8);
        return true;
    default:
        if (native->type >= SDL_USEREVENT) {
            memcpy(out, native, 16);
            out[4] = remember_object(native->user.data1, OBJECT_EVENT_DATA);
            if (native->user.data1 && !out[4]) return false;
            out[5] = remember_object(native->user.data2, OBJECT_EVENT_DATA);
            return !native->user.data2 || out[5] != 0;
        }
        /* The remaining SDL2 event variants contain only fixed-width values;
         * all their field offsets agree between i386 and x86_64. */
        memcpy(guest, native, sizeof *guest);
        return true;
    }
}

uint64_t gate_SDL_PollEvent(const uint32_t *a)
{
    if (!a[0]) {
        int result = SDL_PollEvent(NULL);
        if (!refresh_keyboard(false)) return 0;
        return (uint32_t)result;
    }
    SDL_Event native = {0};
    int result = SDL_PollEvent(&native);
    GuestEvent event;
    if (result && !export_event(&native, &event)) return 0;
    if (!refresh_keyboard(false)) {
        if (result && native.type >= SDL_DROPFILE && native.type <= SDL_DROPCOMPLETE)
            low_free(ptr(event.words[2]));
        else if (result && native.type == SDL_TEXTEDITING_EXT) low_free(ptr(event.words[3]));
        return 0;
    }
    if (result) memcpy(ptr(a[0]), &event, sizeof event);
    return (uint32_t)result;
}

/* SDL transfers ownership of drop/editing strings to the caller. Their guest
 * copies are low allocations, not pointers allocated by native SDL. */
uint64_t gate_SDL_free(const uint32_t *a) { low_free(ptr(a[0])); return 0; }

typedef struct AudioBridge {
    struct AudioBridge *next;
    SDL_AudioDeviceID device;
    uint32_t callback, userdata, buffer_word;
    uint8_t *buffer;
    bool capture;
} AudioBridge;

static AudioBridge *audio_bridges;

static void audio_callback(void *userdata, Uint8 *stream, int length)
{
    AudioBridge *audio = userdata;
    /* SDL supplies exactly the obtained spec's callback buffer size. The low
     * buffer is allocated while this device is still paused, never here. */
    if (audio->capture) memcpy(audio->buffer, stream, (size_t)length);
    const uint32_t args[] = {audio->userdata, audio->buffer_word, (uint32_t)length};
    guest_call(audio->callback, args, 3);
    if (!audio->capture) memcpy(stream, audio->buffer, (size_t)length);
}

static void free_audio_bridge(AudioBridge *audio)
{
    low_free(audio->buffer);
    free(audio);
}

static void forget_audio(void)
{
    /* The SDL close/quit operation has already joined every audio callback. */
    pthread_mutex_lock(&objects_mutex);
    AudioBridge *audio = audio_bridges;
    audio_bridges = NULL;
    low_free(audio_driver.data);
    audio_driver = (LowString){0};
    pthread_mutex_unlock(&objects_mutex);
    while (audio) {
        AudioBridge *next = audio->next;
        free_audio_bridge(audio);
        audio = next;
    }
}

uint64_t gate_SDL_OpenAudioDevice(const uint32_t *a)
{
    const GuestAudioSpec source = *(const GuestAudioSpec *)ptr(a[2]);
    SDL_AudioSpec wanted = {
        .freq = source.freq, .format = source.format, .channels = source.channels,
        .silence = source.silence, .samples = source.samples, .padding = source.padding,
        .size = source.size, .userdata = ptr(source.userdata)
    };
    AudioBridge *audio = NULL;
    if (source.callback) {
        audio = calloc(1, sizeof *audio);
        if (!audio) { SDL_OutOfMemory(); return 0; }
        audio->callback = source.callback;
        audio->userdata = source.userdata;
        audio->capture = a[1] != 0;
        wanted.callback = audio_callback;
        wanted.userdata = audio;
    }
    SDL_AudioSpec obtained = {0};
    SDL_AudioDeviceID device = SDL_OpenAudioDevice(ptr(a[0]), (int32_t)a[1], &wanted,
        (audio || a[3]) ? &obtained : NULL, (int32_t)a[4]);
    if (!device) { free(audio); return 0; }
    if (audio) {
        audio->buffer = low_alloc((size_t)obtained.size);
        if (!audio->buffer) {
            SDL_CloseAudioDevice(device);
            free(audio);
            SDL_OutOfMemory();
            return 0;
        }
        memset(audio->buffer, obtained.silence, (size_t)obtained.size);
        audio->buffer_word = word(audio->buffer);
        audio->device = device;
        pthread_mutex_lock(&objects_mutex);
        audio->next = audio_bridges;
        audio_bridges = audio;
        pthread_mutex_unlock(&objects_mutex);
    }
    if (a[3]) {
        const GuestAudioSpec result = {
            .freq = obtained.freq, .format = obtained.format, .channels = obtained.channels,
            .silence = obtained.silence, .samples = obtained.samples, .padding = obtained.padding,
            .size = obtained.size, .callback = source.callback, .userdata = source.userdata
        };
        memcpy(ptr(a[3]), &result, sizeof result);
    }
    return device;
}

uint64_t gate_SDL_CloseAudioDevice(const uint32_t *a)
{
    SDL_CloseAudioDevice(a[0]);
    pthread_mutex_lock(&objects_mutex);
    AudioBridge **link = &audio_bridges;
    while (*link && (*link)->device != a[0]) link = &(*link)->next;
    AudioBridge *audio = *link;
    if (audio) *link = audio->next;
    pthread_mutex_unlock(&objects_mutex);
    if (audio) free_audio_bridge(audio);
    return 0;
}

uint64_t gate_SDL_PauseAudioDevice(const uint32_t *a)
{ SDL_PauseAudioDevice(a[0], (int32_t)a[1]); return 0; }
uint64_t gate_SDL_QueueAudio(const uint32_t *a)
{ return (uint32_t)SDL_QueueAudio(a[0], ptr(a[1]), a[2]); }
uint64_t gate_SDL_GetQueuedAudioSize(const uint32_t *a)
{ return SDL_GetQueuedAudioSize(a[0]); }

uint64_t gate_SDL_GetCurrentAudioDriver(const uint32_t *a)
{
    (void)a;
    const char *native = SDL_GetCurrentAudioDriver();
    pthread_mutex_lock(&objects_mutex);
    uint32_t result = copy_string(&audio_driver, native);
    pthread_mutex_unlock(&objects_mutex);
    return result;
}

uint64_t gate_SDL_Init(const uint32_t *a) { return (uint32_t)SDL_Init(a[0]); }
uint64_t gate_SDL_InitSubSystem(const uint32_t *a) { return (uint32_t)SDL_InitSubSystem(a[0]); }
uint64_t gate_SDL_WasInit(const uint32_t *a) { return SDL_WasInit(a[0]); }

uint64_t gate_SDL_QuitSubSystem(const uint32_t *a)
{
    SDL_QuitSubSystem(a[0]);
    uint32_t remaining = SDL_WasInit(0);
    if ((a[0] & SDL_INIT_AUDIO) && !(remaining & SDL_INIT_AUDIO)) forget_audio();
    if ((a[0] & SDL_INIT_VIDEO) && !(remaining & SDL_INIT_VIDEO)) forget_objects(false);
    return 0;
}

uint64_t gate_SDL_Quit(const uint32_t *a)
{
    (void)a;
    SDL_Quit();
    forget_audio();
    forget_objects(true);
    if (!error_key_result) {
        LowString *text = pthread_getspecific(error_key);
        if (text) {
            pthread_setspecific(error_key, NULL);
            destroy_error_string(text);
        }
    }
    return 0;
}

uint64_t gate_SDL_GetTicks(const uint32_t *a) { (void)a; return SDL_GetTicks(); }
uint64_t gate_SDL_GetTicks64(const uint32_t *a) { (void)a; return SDL_GetTicks64(); }
uint64_t gate_SDL_GetPerformanceCounter(const uint32_t *a) { (void)a; return SDL_GetPerformanceCounter(); }
uint64_t gate_SDL_GetPerformanceFrequency(const uint32_t *a) { (void)a; return SDL_GetPerformanceFrequency(); }
uint64_t gate_SDL_Delay(const uint32_t *a) { SDL_Delay(a[0]); return 0; }
uint64_t gate_SDL_strlcpy(const uint32_t *a)
{ return (uint32_t)SDL_strlcpy(ptr(a[0]), ptr(a[1]), (size_t)a[2]); }
uint64_t gate_SDL_setenv(const uint32_t *a)
{ return (uint32_t)SDL_setenv(ptr(a[0]), ptr(a[1]), (int32_t)a[2]); }

uint64_t gate_SDL_CreateWindow(const uint32_t *a)
{
    SDL_Window *window = SDL_CreateWindow(ptr(a[0]), (int32_t)a[1], (int32_t)a[2],
        (int32_t)a[3], (int32_t)a[4], a[5]);
    uint32_t id = remember_object(window, OBJECT_WINDOW);
    if (window && !id) SDL_DestroyWindow(window);
    return id;
}

uint64_t gate_SDL_DestroyWindow(const uint32_t *a)
{
    SDL_Window *window = forget_object(a[0], OBJECT_WINDOW);
    if (window) SDL_DestroyWindow(window);
    return 0;
}

uint64_t gate_SDL_GetWindowFromID(const uint32_t *a)
{ return remember_object(SDL_GetWindowFromID(a[0]), OBJECT_WINDOW); }
uint64_t gate_SDL_GetWindowID(const uint32_t *a)
{ return SDL_GetWindowID(native_object(a[0], OBJECT_WINDOW)); }
uint64_t gate_SDL_GetWindowFlags(const uint32_t *a)
{ return SDL_GetWindowFlags(native_object(a[0], OBJECT_WINDOW)); }
uint64_t gate_SDL_ShowWindow(const uint32_t *a)
{ SDL_ShowWindow(native_object(a[0], OBJECT_WINDOW)); return 0; }
uint64_t gate_SDL_HideWindow(const uint32_t *a)
{ SDL_HideWindow(native_object(a[0], OBJECT_WINDOW)); return 0; }
uint64_t gate_SDL_MinimizeWindow(const uint32_t *a)
{ SDL_MinimizeWindow(native_object(a[0], OBJECT_WINDOW)); return 0; }
uint64_t gate_SDL_RaiseWindow(const uint32_t *a)
{ SDL_RaiseWindow(native_object(a[0], OBJECT_WINDOW)); return 0; }
uint64_t gate_SDL_GetWindowSize(const uint32_t *a)
{ SDL_GetWindowSize(native_object(a[0], OBJECT_WINDOW), ptr(a[1]), ptr(a[2])); return 0; }
uint64_t gate_SDL_GetWindowPosition(const uint32_t *a)
{ SDL_GetWindowPosition(native_object(a[0], OBJECT_WINDOW), ptr(a[1]), ptr(a[2])); return 0; }
uint64_t gate_SDL_SetWindowSize(const uint32_t *a)
{ SDL_SetWindowSize(native_object(a[0], OBJECT_WINDOW), (int32_t)a[1], (int32_t)a[2]); return 0; }
uint64_t gate_SDL_SetWindowPosition(const uint32_t *a)
{ SDL_SetWindowPosition(native_object(a[0], OBJECT_WINDOW), (int32_t)a[1], (int32_t)a[2]); return 0; }
uint64_t gate_SDL_SetWindowFullscreen(const uint32_t *a)
{ return (uint32_t)SDL_SetWindowFullscreen(native_object(a[0], OBJECT_WINDOW), a[1]); }
uint64_t gate_SDL_SetWindowTitle(const uint32_t *a)
{ SDL_SetWindowTitle(native_object(a[0], OBJECT_WINDOW), ptr(a[1])); return 0; }

uint64_t gate_SDL_GetWindowTitle(const uint32_t *a)
{
    pthread_mutex_lock(&objects_mutex);
    Object *object = find_object(a[0], OBJECT_WINDOW);
    uint32_t result = object ? copy_string(&object->text, SDL_GetWindowTitle(object->native)) : 0;
    pthread_mutex_unlock(&objects_mutex);
    if (!object) SDL_SetError("Invalid SDL bridge handle");
    return result;
}

uint64_t gate_SDL_GetWindowGammaRamp(const uint32_t *a)
{ return (uint32_t)SDL_GetWindowGammaRamp(native_object(a[0], OBJECT_WINDOW), ptr(a[1]), ptr(a[2]), ptr(a[3])); }
uint64_t gate_SDL_SetWindowGammaRamp(const uint32_t *a)
{ return (uint32_t)SDL_SetWindowGammaRamp(native_object(a[0], OBJECT_WINDOW), ptr(a[1]), ptr(a[2]), ptr(a[3])); }

uint64_t gate_SDL_GetDesktopDisplayMode(const uint32_t *a)
{
    SDL_DisplayMode native;
    int result = SDL_GetDesktopDisplayMode((int32_t)a[0], a[1] ? &native : NULL);
    if (result) return (uint32_t)result;
    GuestDisplayMode guest = {
        .format = native.format, .w = native.w, .h = native.h, .refresh_rate = native.refresh_rate,
        .driverdata = remember_object(native.driverdata, OBJECT_DISPLAY_DATA)
    };
    if (native.driverdata && !guest.driverdata) return (uint32_t)-1;
    memcpy(ptr(a[1]), &guest, sizeof guest);
    return 0;
}

uint64_t gate_SDL_CaptureMouse(const uint32_t *a) { return (uint32_t)SDL_CaptureMouse((SDL_bool)a[0]); }
uint64_t gate_SDL_ShowCursor(const uint32_t *a) { return (uint32_t)SDL_ShowCursor((int32_t)a[0]); }
uint64_t gate_SDL_WarpMouseInWindow(const uint32_t *a)
{
    SDL_Window *window = native_object(a[0], OBJECT_WINDOW);
    if (!a[0] || window) SDL_WarpMouseInWindow(window, (int32_t)a[1], (int32_t)a[2]);
    return 0;
}
uint64_t gate_SDL_GetCursor(const uint32_t *a)
{ (void)a; return remember_object(SDL_GetCursor(), OBJECT_CURSOR); }
uint64_t gate_SDL_GetDefaultCursor(const uint32_t *a)
{ (void)a; return remember_object(SDL_GetDefaultCursor(), OBJECT_CURSOR); }
uint64_t gate_SDL_SetCursor(const uint32_t *a)
{
    SDL_Cursor *cursor = native_object(a[0], OBJECT_CURSOR);
    if (!a[0] || cursor) SDL_SetCursor(cursor);
    return 0;
}

uint64_t gate_SDL_FreeCursor(const uint32_t *a)
{
    SDL_Cursor *cursor = forget_object(a[0], OBJECT_CURSOR);
    if (cursor) SDL_FreeCursor(cursor);
    return 0;
}

uint64_t gate_SDL_CreateRGBSurfaceWithFormatFrom(const uint32_t *a)
{
    SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormatFrom(ptr(a[0]), (int32_t)a[1],
        (int32_t)a[2], (int32_t)a[3], (int32_t)a[4], a[5]);
    uint32_t id = remember_object(surface, OBJECT_SURFACE);
    if (surface && !id) SDL_FreeSurface(surface);
    return id;
}

uint64_t gate_SDL_FreeSurface(const uint32_t *a)
{
    SDL_Surface *surface = forget_object(a[0], OBJECT_SURFACE);
    if (surface) SDL_FreeSurface(surface);
    return 0;
}

uint64_t gate_SDL_CreateColorCursor(const uint32_t *a)
{
    SDL_Cursor *cursor = SDL_CreateColorCursor(native_object(a[0], OBJECT_SURFACE), (int32_t)a[1], (int32_t)a[2]);
    uint32_t id = remember_object(cursor, OBJECT_CURSOR);
    if (cursor && !id) SDL_FreeCursor(cursor);
    return id;
}

uint64_t gate_SDL_GL_SetAttribute(const uint32_t *a)
{ return (uint32_t)SDL_GL_SetAttribute((SDL_GLattr)a[0], (int32_t)a[1]); }
uint64_t gate_SDL_GL_GetDrawableSize(const uint32_t *a)
{ SDL_GL_GetDrawableSize(native_object(a[0], OBJECT_WINDOW), ptr(a[1]), ptr(a[2])); return 0; }
uint64_t gate_SDL_GL_SwapWindow(const uint32_t *a)
{ SDL_GL_SwapWindow(native_object(a[0], OBJECT_WINDOW)); return 0; }
uint64_t gate_SDL_GL_SetSwapInterval(const uint32_t *a)
{ return (uint32_t)SDL_GL_SetSwapInterval((int32_t)a[0]); }
uint64_t gate_SDL_GL_GetCurrentContext(const uint32_t *a)
{ (void)a; return remember_object(SDL_GL_GetCurrentContext(), OBJECT_CONTEXT); }

uint64_t gate_SDL_GL_CreateContext(const uint32_t *a)
{
    SDL_GLContext context = SDL_GL_CreateContext(native_object(a[0], OBJECT_WINDOW));
    uint32_t id = remember_object(context, OBJECT_CONTEXT);
    if (context && !id) SDL_GL_DeleteContext(context);
    return id;
}

uint64_t gate_SDL_GL_DeleteContext(const uint32_t *a)
{
    SDL_GLContext context = forget_object(a[0], OBJECT_CONTEXT);
    if (context) SDL_GL_DeleteContext(context);
    return 0;
}

uint64_t gate_SDL_GL_MakeCurrent(const uint32_t *a)
{
    SDL_Window *window = native_object(a[0], OBJECT_WINDOW);
    SDL_GLContext context = native_object(a[1], OBJECT_CONTEXT);
    if ((a[0] && !window) || (a[1] && !context)) return (uint32_t)-1;
    return (uint32_t)SDL_GL_MakeCurrent(window, context);
}

uint64_t gate_SDL_ShowMessageBox(const uint32_t *a)
{
    if (!a[0]) return (uint32_t)SDL_ShowMessageBox(NULL, ptr(a[1]));
    const GuestMessageBox *source = ptr(a[0]);
    SDL_MessageBoxData box = {
        .flags = source->flags, .window = native_object(source->window, OBJECT_WINDOW),
        .title = ptr(source->title), .message = ptr(source->message),
        .numbuttons = source->numbuttons, .colorScheme = ptr(source->colors)
    };
    if (source->window && !box.window) return (uint32_t)-1;
    SDL_MessageBoxButtonData *buttons = NULL;
    if (source->numbuttons > 0 && source->buttons) {
        buttons = malloc((size_t)source->numbuttons * sizeof *buttons);
        if (!buttons) { SDL_OutOfMemory(); return (uint32_t)-1; }
        const GuestMessageBoxButton *input = ptr(source->buttons);
        for (int32_t i = 0; i < source->numbuttons; ++i) {
            buttons[i] = (SDL_MessageBoxButtonData){
                .flags = input[i].flags, .buttonid = input[i].buttonid, .text = ptr(input[i].text)
            };
        }
        box.buttons = buttons;
    }
    int result = SDL_ShowMessageBox(&box, ptr(a[1]));
    free(buttons);
    return (uint32_t)result;
}
