#define CONST_VTABLE
#include "host.h"
#include "media_io.h"
#include <mmsystem.h>
#include <dsound.h>
#undef interface
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#endif

/* Retail imports: DSOUND ordinal 2 is EnumerateA; ordinal 11 is Create8.
 * SDL owns the output device, not any guest buffer or guest worker thread. */
extern BOOL WINAPI host_SetEvent(HANDLE event);

typedef struct AudioDevice AudioDevice;
typedef struct AudioBuffer AudioBuffer;
typedef struct {
    unsigned references;
    DWORD size;
    bool locked;
    DWORD lock_offset, lock_size;
    AudioBuffer *lock_owner;
    BYTE bytes[];
} AudioSamples;

struct AudioDevice {
    IDirectSound8 interface;
    ULONG references;
    DWORD cooperative, speakers;
    DS3DLISTENER listener, pending_listener;
    bool listener_pending;
    AudioBuffer *primary;
    AudioDevice *next;
};

struct AudioBuffer {
    IDirectSoundBuffer8 interface;
    IDirectSound3DBuffer spatial_interface;
    IDirectSound3DListener listener_interface;
    IDirectSoundNotify notify_interface;
    ULONG references;
    AudioDevice *device;
    AudioSamples *samples;
    WAVEFORMATEX format;
    DWORD flags, frequency;
    LONG volume, pan;
    uint64_t position;
    bool playing, looping, spatial_pending;
    float playback_gain;
    DS3DBUFFER spatial, pending_spatial;
    DSBPOSITIONNOTIFY *notifications;
    DWORD notification_count;
    AudioBuffer *next;
};

static const IDirectSound8Vtbl device_vtable;
static const IDirectSoundBuffer8Vtbl buffer_vtable;
static const IDirectSound3DBufferVtbl spatial_vtable;
static const IDirectSound3DListenerVtbl listener_vtable;
static const IDirectSoundNotifyVtbl notify_vtable;
static pthread_mutex_t audio_mutex = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioDeviceID audio_output;
static SDL_AudioSpec audio_spec;
static bool audio_attempted, audio_owns_subsystem;
static AudioDevice *audio_devices;
static AudioBuffer *audio_buffers;
static _Thread_local float starting_gain = 1.0f;
static const float one_db = 1.12201845f; /* 10^(1/20) */
static const float burst_gain = 1.99526231f; /* 10^(6/20) */

static const GUID audio_guid = {0x906ec448,0x3c70,0x4f41,{0x89,0xd1,0x32,0x73,0x44,0x53,0x4c,0x32}};
static const GUID unknown_guid = {0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID sound_guid = {0x279afa83,0x4981,0x11ce,{0xa5,0x21,0,0x20,0xaf,0x0b,0xe5,0x60}};
static const GUID sound8_guid = {0xc50a7e93,0xf395,0x4834,{0x9e,0xf6,0x7f,0xa9,0x9d,0xe5,0x09,0x66}};
static const GUID buffer_guid = {0x279afa85,0x4981,0x11ce,{0xa5,0x21,0,0x20,0xaf,0x0b,0xe5,0x60}};
static const GUID buffer8_guid = {0x6825a449,0x7524,0x4d82,{0x92,0x0f,0x50,0xe3,0x6a,0xb3,0xab,0x1e}};
static const GUID listener_guid = {0x279afa84,0x4981,0x11ce,{0xa5,0x21,0,0x20,0xaf,0x0b,0xe5,0x60}};
static const GUID spatial_guid = {0x279afa86,0x4981,0x11ce,{0xa5,0x21,0,0x20,0xaf,0x0b,0xe5,0x60}};
static const GUID notify_guid = {0xb0210783,0x89cd,0x11d0,{0xaf,0x08,0,0xa0,0xc9,0x25,0xcd,0x16}};

#define OWNER(pointer, type, member) ((type *)((char *)(pointer) - offsetof(type, member)))
#define DEVICE(pointer) OWNER(pointer, AudioDevice, interface)
#define BUFFER(pointer) OWNER(pointer, AudioBuffer, interface)
#define SPATIAL(pointer) OWNER(pointer, AudioBuffer, spatial_interface)
#define LISTENER(pointer) OWNER(pointer, AudioBuffer, listener_interface)
#define NOTIFY(pointer) OWNER(pointer, AudioBuffer, notify_interface)
#define PHASE_ONE UINT64_C(4294967296)

static bool guid_equal(REFGUID a, const GUID *b)
{
    return a && memcmp(a, b, sizeof(*b)) == 0;
}

static HRESULT audio_unsupported(const char *operation)
{
    host_log("audio: unsupported %s", operation);
    return DSERR_UNSUPPORTED;
}

static bool default_device(LPCGUID guid)
{
    static const GUID zero;
    static const GUID playback = {0xdef00000,0x9c6d,0x47ed,{0xaa,0xf1,0x4d,0xda,0x8f,0x2b,0x5c,0x03}};
    static const GUID voice = {0xdef00002,0x9c6d,0x47ed,{0xaa,0xf1,0x4d,0xda,0x8f,0x2b,0x5c,0x03}};
    return !guid || guid_equal(guid, &zero) || guid_equal(guid, &audio_guid) ||
           guid_equal(guid, &playback) || guid_equal(guid, &voice);
}

static float attenuation(LONG volume)
{
    if (!volume) return 1.0f;
    return volume <= DSBVOLUME_MIN ? 0.0f : powf(10.0f, (float)volume / 2000.0f);
}

static float dot(D3DVECTOR a, D3DVECTOR b)
{
    return a.x*b.x + a.y*b.y + a.z*b.z;
}

static D3DVECTOR subtract(D3DVECTOR a, D3DVECTOR b)
{
    return (D3DVECTOR){a.x-b.x, a.y-b.y, a.z-b.z};
}

static D3DVECTOR cross(D3DVECTOR a, D3DVECTOR b)
{
    return (D3DVECTOR){a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
}

static float clampf(float v, float low, float high)
{
    return fminf(high, fmaxf(low, v));
}

static bool finite_vector(D3DVECTOR v)
{
    return isfinite(v.x) && isfinite(v.y) && isfinite(v.z);
}

static void stop_notifications(AudioBuffer *buffer)
{
    for (DWORD i = 0; i < buffer->notification_count; ++i)
        if (buffer->notifications[i].dwOffset == (DWORD)DSBPN_OFFSETSTOP)
            host_SetEvent(buffer->notifications[i].hEventNotify);
}

static void position_notifications(AudioBuffer *buffer, uint64_t start, uint64_t distance)
{
    if (!buffer->notification_count || !distance) return;
    uint64_t cycle = (uint64_t)buffer->samples->size << 32;
    start *= buffer->format.nBlockAlign;
    distance *= buffer->format.nBlockAlign;
    for (DWORD i = 0; i < buffer->notification_count; ++i) {
        DWORD offset = buffer->notifications[i].dwOffset;
        if (offset == (DWORD)DSBPN_OFFSETSTOP) continue;
        uint64_t target = (uint64_t)offset << 32;
        if (target <= start) target += cycle;
        if (distance >= cycle || target - start <= distance)
            host_SetEvent(buffer->notifications[i].hEventNotify);
    }
}

static void voice_parameters(AudioBuffer *buffer, float *left, float *right, double *rate)
{
    float gain = attenuation(buffer->volume) * buffer->playback_gain, side = 0.0f;
    LONG pan = buffer->pan;
    double doppler = 1.0;
    AudioDevice *device = buffer->device;
    if (device->primary) gain *= attenuation(device->primary->volume);
    if ((buffer->flags & DSBCAPS_CTRL3D) && buffer->spatial.dwMode != DS3DMODE_DISABLE) {
        const DS3DBUFFER *s = &buffer->spatial;
        const DS3DLISTENER *l = &device->listener;
        bool relative = s->dwMode == DS3DMODE_HEADRELATIVE;
        D3DVECTOR delta = relative ? s->vPosition : subtract(s->vPosition, l->vPosition);
        float distance = sqrtf(dot(delta, delta));
        if ((buffer->flags & DSBCAPS_MUTE3DATMAXDISTANCE) && distance >= s->flMaxDistance)
            gain = 0;
        float effective = clampf(distance, s->flMinDistance, s->flMaxDistance);
        gain *= s->flMinDistance / (s->flMinDistance + l->flRolloffFactor * (effective-s->flMinDistance));
        if (distance > 0) {
            D3DVECTOR direction = {delta.x/distance, delta.y/distance, delta.z/distance};
            if (relative) side = direction.x;
            else {
                D3DVECTOR right_axis = cross(l->vOrientTop, l->vOrientFront);
                side = dot(direction, right_axis) / sqrtf(dot(right_axis, right_axis));
            }
            float cone_length = sqrtf(dot(s->vConeOrientation, s->vConeOrientation));
            if (s->dwInsideConeAngle < 360 && cone_length > 0) {
                float angle = acosf(clampf(-dot(direction, s->vConeOrientation)/cone_length, -1, 1)) * (180.0f / 3.14159265358979323846f);
                float inner = s->dwInsideConeAngle * 0.5f, outer = s->dwOutsideConeAngle * 0.5f;
                float fraction = angle <= inner ? 0 : (angle >= outer ? 1 : (angle-inner)/(outer-inner));
                gain *= attenuation((LONG)(fraction * s->lConeOutsideVolume));
            }
            float scale = l->flDopplerFactor * l->flDistanceFactor;
            float listener_speed = relative ? 0 : dot(l->vVelocity, direction) * scale;
            float source_speed = dot(s->vVelocity, direction) * scale;
            doppler = (343.3 + clampf(listener_speed,-339.0f,339.0f)) /
                      (343.3 + clampf(source_speed,-339.0f,339.0f));
        }
        pan = 0;
    }
    side = clampf(side, -1, 1);
    *left = gain * (side > 0 ? sqrtf(1-side) : 1) * (pan > 0 ? attenuation(-pan) : 1);
    *right = gain * (side < 0 ? sqrtf(1+side) : 1) * (pan < 0 ? attenuation(pan) : 1);
    if ((device->speakers & 0xff) == DSSPEAKER_MONO) {
        float mono = (*left + *right) * 0.5f;
        *left = *right = mono;
    }
    *rate = (double)buffer->frequency * doppler / audio_spec.freq;
}

static float sample_at(const AudioBuffer *buffer, DWORD frame, unsigned channel)
{
    const AudioSamples *samples = buffer->samples;
    DWORD offset = frame * buffer->format.nBlockAlign;
    if (samples->locked) {
        DWORD end = samples->lock_offset + samples->lock_size;
        bool overlap = end <= samples->size ?
            offset >= samples->lock_offset && offset < end :
            offset >= samples->lock_offset || offset < end-samples->size;
        if (overlap) return 0;
    }
    offset += channel * (buffer->format.wBitsPerSample / 8);
    if (buffer->format.wBitsPerSample == 8) return ((int)samples->bytes[offset]-128) / 128.0f;
    int16_t value;
    memcpy(&value, samples->bytes + offset, sizeof(value));
    return value / 32768.0f;
}

/* One retail music object, separate from the DirectSound effect buffers.
 * The game thread owns the decoder and guest fields. The SDL thread
 * only consumes ready PCM under audio_mutex. */
static struct {
#ifdef REFRESH_LIBAV
    bool decoder;
#elif defined(_WIN32)
    WinMusic *decoder;
#else
    pid_t pid;
    int fd;
    BYTE pending[2 * sizeof(float)];
    size_t pending_bytes;
#endif
    BYTE *owner;
    float gain, track_gain;
    bool paused;
    atomic_bool drained;
} music;

static void mix_music(float *out, size_t bytes)
{
    if (music.paused || atomic_load(&music.drained)) return;
#if defined(REFRESH_LIBAV) || defined(_WIN32)
    if (!music.decoder) return;
#ifdef REFRESH_LIBAV
    int n = av_music_read(out, (int)bytes);
#else
    int n = win_music_read(music.decoder, out, (int)bytes);
#endif
    if (n < 0) { atomic_store(&music.drained, true); return; }
    size_t complete = (size_t)n;
#else
    if (!music.pid) return;
    ssize_t n = host_decoder_read(music.fd, (BYTE *)out + music.pending_bytes, bytes - music.pending_bytes);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) {
        atomic_store(&music.drained, true);
        return;
    }
    if (music.pending_bytes) memcpy(out, music.pending, music.pending_bytes);
    size_t total = music.pending_bytes + (size_t)n;
    music.pending_bytes = total % sizeof music.pending;
    size_t complete = total - music.pending_bytes;
    if (music.pending_bytes) {
        memcpy(music.pending, (BYTE *)out + complete, music.pending_bytes);
        memset((BYTE *)out + complete, 0, music.pending_bytes);
    }
#endif
    float gain = music.gain * music.track_gain;
    for (size_t i = 0; i < complete / sizeof(float); ++i) out[i] *= gain;
}

static void audio_callback(void *unused, Uint8 *stream, int length)
{
    (void)unused;
    memset(stream, 0, (size_t)length);
    float *output = (float *)stream;
    unsigned frames = (unsigned)length / (2 * sizeof(float));
    pthread_mutex_lock(&audio_mutex);
    mix_music(output, (size_t)length);
    for (AudioBuffer *b = audio_buffers; b; b = b->next) {
        if (!b->playing || !b->samples) continue;
        float left, right;
        double rate;
        voice_parameters(b, &left, &right, &rate);
        uint64_t step = (uint64_t)(rate * PHASE_ONE);
        uint64_t end = ((uint64_t)b->samples->size / b->format.nBlockAlign) << 32;
        uint64_t start = b->position, pos = start, advanced = step * frames;
        /* Silent voices still advance and signal events, but need no PCM reads. */
        unsigned audible = left || right ? frames : 0;
        for (unsigned i = 0; i < audible; ++i) {
            DWORD frame = pos >> 32;
            DWORD next = frame + 1;
            if (((uint64_t)next << 32) >= end) next = b->looping ? 0 : frame;
            float fraction = (uint32_t)pos * (1.0f / 4294967296.0f);
            float a = sample_at(b, frame, 0), z = sample_at(b, next, 0);
            float l = a + (z-a)*fraction, r = l;
            if (b->format.nChannels == 2) {
                a = sample_at(b, frame, 1); z = sample_at(b, next, 1);
                r = a + (z-a)*fraction;
            }
            output[2*i] += l * left;
            output[2*i+1] += r * right;
            pos += step;
            if (pos >= end) {
                if (!b->looping) break;
                pos %= end;
            }
        }
        if (!b->looping && advanced >= end - start) {
            advanced = end - start;
            b->position = 0;
            b->playing = false;
        } else if (audible) b->position = pos;
        else b->position = (start + advanced) % end;
        position_notifications(b, start, advanced);
        if (!b->playing) stop_notifications(b);
    }
    for (unsigned i = 0; i < frames*2; ++i) output[i] = clampf(output[i], -1, 1);
    pthread_mutex_unlock(&audio_mutex);
}

SDL_AudioDeviceID host_open_output(const SDL_AudioSpec *wanted, SDL_AudioSpec *actual, int changes)
{
    /* Keep SDL's device list alive between the movie and the game. Cycling
     * the subsystem invalidates named output IDs on SDL2-compat. */
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) return 0;
        audio_owns_subsystem = true;
    }
    if (!host_settings.mute && host_settings.audio[0]) {
        SDL_AudioDeviceID output = SDL_OpenAudioDevice(host_settings.audio, 0, wanted, actual, changes);
        if (output) {
            host_log("Audio output: selected device, %d Hz\n", actual ? actual->freq : wanted->freq);
            return output;
        }
        fputs("Audio: selected device unavailable; using default output.\n", stderr);
    }
    return SDL_OpenAudioDevice(NULL, 0, wanted, actual, changes);
}

static bool audio_open(void)
{
    pthread_mutex_lock(&audio_mutex);
    if (!audio_attempted) {
        audio_attempted = true;
        SDL_AudioSpec wanted = {.freq=48000, .format=AUDIO_F32SYS, .channels=2, .samples=512, .callback=audio_callback};
        audio_output = host_open_output(&wanted, &audio_spec, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
        if (!audio_output) {
            /* The original flyby dereferences an uninitialized sound buffer
             * without DirectSound. Keep the real mixer and notifications alive. */
            fprintf(stderr, "No audio output (%s); running the game mixer silently.\n", host_detail(SDL_GetError()));
            if (audio_owns_subsystem) SDL_QuitSubSystem(SDL_INIT_AUDIO);
            SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
            SDL_setenv("SDL_AUDIO_DRIVER", "dummy", 1);
            audio_owns_subsystem = SDL_InitSubSystem(SDL_INIT_AUDIO) == 0;
            if (audio_owns_subsystem)
                audio_output = SDL_OpenAudioDevice(NULL, 0, &wanted, &audio_spec, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
            if (!audio_output) {
                pthread_mutex_unlock(&audio_mutex);
                host_fail("Cannot start audio clock: %s", host_detail(SDL_GetError()));
            }
        }
        host_log("Audio: %s, %d Hz stereo\n", SDL_GetCurrentAudioDriver(), audio_spec.freq);
    }
    SDL_AudioDeviceID output = audio_output;
    pthread_mutex_unlock(&audio_mutex);
    if (output) SDL_PauseAudioDevice(output, 0);
    return output != 0;
}

/* Build 543 music vtable (0x526560). Keep the game's own playlist, decade
 * selection and fade controller; replace only its DirectShow transport. */
#define MUSIC_CALL __attribute__((thiscall))
enum {
    TRACK = 0x2c, PLAYING = 0x42c, REPEAT = 0x42d, VOLUME = 0x438,
    POSITION = 0x440, SINGLE = 0x44c, TRANSPORT = 0x2cec, CURRENT_PATH = 0x2cf0
};

static void close_decoder(void)
{
#ifdef REFRESH_LIBAV
    if (!music.decoder) return;
    pthread_mutex_lock(&audio_mutex);
    music.decoder = false;
    pthread_mutex_unlock(&audio_mutex);
    av_music_close();
#elif defined(_WIN32)
    WinMusic *decoder = music.decoder;
    if (!decoder) return;
    pthread_mutex_lock(&audio_mutex);
    music.decoder = NULL;
    pthread_mutex_unlock(&audio_mutex);
    win_music_close(decoder);
#else
    pid_t pid = music.pid;
    if (!pid) return;
    pthread_mutex_lock(&audio_mutex);
    music.pid = 0;
    pthread_mutex_unlock(&audio_mutex);
    bool finished = atomic_load(&music.drained);
    if (!host_decoder_finish(pid, finished) && finished)
        fprintf(stderr, "Music: FFmpeg failed; continuing with effects only.\n");
    close(music.fd);
#endif
    music.owner = NULL;
    atomic_store(&music.drained, false);
}

static void MUSIC_CALL music_stop(BYTE *self)
{
    close_decoder();
    self[PLAYING] = 0;
    *(DWORD *)(self + TRANSPORT) = 0;
    *(DWORD *)(self + POSITION) = 0;
    self[CURRENT_PATH] = 0;
}

void host_music_update(void)
{
    if (atomic_load(&music.drained)) music_stop(music.owner);
}

static bool MUSIC_CALL music_init(BYTE *self)
{
    music_stop(self);
    return audio_open();
}

static void MUSIC_CALL music_volume(BYTE *self, int value)
{
    static int last_volume = -1;
    *(int *)(self + VOLUME) = value;
    if (value == last_volume) return;
    last_volume = value;
    /* Original 0x4acce0 converts slider percent to DirectShow hundredths
     * of a decibel via the game's own logarithmic attenuation function. */
    int db = ((int (*)(float))0x4a94b0)(value * 0.01f);
    float gain = attenuation(db);
    pthread_mutex_lock(&audio_mutex);
    music.gain = gain;
    pthread_mutex_unlock(&audio_mutex);
    host_log("Music volume: %d (%.2f dB)\n", value, db / 100.0);
}

static void MUSIC_CALL music_pause(BYTE *self)
{
    if (!self[PLAYING]) return;
    pthread_mutex_lock(&audio_mutex);
    music.paused = true;
    pthread_mutex_unlock(&audio_mutex);
    *(DWORD *)(self + TRANSPORT) = 1;
}

static void MUSIC_CALL music_resume(BYTE *self)
{
    if (!self[PLAYING]) return;
    pthread_mutex_lock(&audio_mutex);
    music.paused = false;
    pthread_mutex_unlock(&audio_mutex);
    *(DWORD *)(self + TRANSPORT) = 2;
}

static int start_decoder(char *path, bool repeat, float track_gain)
{
#ifdef REFRESH_LIBAV
    int error = av_music_open(path, audio_spec.freq, repeat);
    if (error) return error;
    pthread_mutex_lock(&audio_mutex);
    music.decoder = true;
#elif defined(_WIN32)
    WinMusic *decoder = win_music_open(path, audio_spec.freq, repeat);
    if (!decoder) return EIO;
    pthread_mutex_lock(&audio_mutex);
    music.decoder = decoder;
#else
    /* The i386 host can use the system's normal (often 64-bit) FFmpeg.
     * Pass the resolved local path directly, never through a command shell. */
    char rate[16];
    snprintf(rate, sizeof rate, "%d", audio_spec.freq);
    char *args[] = {"ffmpeg", "-nostdin", "-loglevel", "error", "-threads", "1",
                    "-protocol_whitelist", "file", "-f", "asf", "-stream_loop", repeat ? "-1" : "0",
                    "-i", path, "-map", "0:a:0", "-ac", "2", "-ar", rate, "-f", "f32le", "pipe:1", NULL};
    int fd;
    pid_t child;
    int error = host_decoder_start(args, &child, &fd, NULL);
    if (error) return error;
    pthread_mutex_lock(&audio_mutex);
    music.pid = child;
    music.pending_bytes = 0;
    music.fd = fd;
#endif
    music.track_gain = track_gain;
    music.paused = false;
    pthread_mutex_unlock(&audio_mutex);
    return 0;
}

static void MUSIC_CALL music_play(BYTE *self, int repeat)
{
    music_stop(self);
    const char *name = (const char *)self + TRACK;
    char path[HOST_MEDIA_PATH_CAP];
    if (!*name) return;
    if (!host_path(name, path, sizeof path, false)) {
        fputs("Music: cannot open the selected track\n", stderr);
        return;
    }
    /* 0x4ace30 repeats explicitly looped tracks (including both result
     * themes) and the current era. */
    bool loop = (BYTE)repeat == 1 || !self[SINGLE];
    music_volume(self, *(int *)0x544f24);
    /* Keep the quieter victory master about 5 dB above its recorded level. */
    bool victory = !strcmp(name, "gamedata\\sound\\music\\music_winner.wma");
    int error = start_decoder(path, loop, victory ? 2.0f / one_db : 1.0f);
    if (error) {
        fprintf(stderr, "Music: cannot start decoder (%s); continuing with effects only.\n", strerror(error));
        return;
    }
    music.owner = self;
    self[PLAYING] = 1;
    self[REPEAT] = (BYTE)repeat;
    *(DWORD *)(self + TRANSPORT) = 2;
    SDL_strlcpy((char *)self + CURRENT_PATH, name, MAX_PATH);
    host_log("Music: track started (%s, %d Hz%s)\n", loop ? "loop" : "once",
             audio_spec.freq, victory ? ", victory +5 dB" : "");
}

/* Only WIN_SEQUENCE and COMPLETE_SEQUENCE launch fireworks. Overlapping
 * bursts can bury the theme by 27 dB. Trim them before the retail volume
 * curve, leaving the effects slider and the no-music mix intact. */
static void *MUSIC_CALL play_firework(void *self, const char *name, int stream,
                                     int repeat, int spatial, int unique, int volume)
{
    void *(MUSIC_CALL *play)(void *, const char *, int, int, int, int, int) = (void *)0x4ad760;
    if (!music.owner || music.paused || music.gain == 0)
        return play(self, name, stream, repeat, spatial, unique, volume);

    /* Play synchronously starts a reusable voice. Apply the trim after
     * the game's volume curve: +1 dB for the whistle, +6 dB for bursts. */
    starting_gain = !strcmp(name, "launchwhistle.wav") ? one_db : burst_gain;
    void *voice = play(self, name, stream, repeat, spatial, unique, volume / 5);
    starting_gain = 1.0f;
    return voice;
}

void host_music_bind(void)
{
    uintptr_t *methods = (uintptr_t *)0x526560;
    methods[1] = (uintptr_t)music_init;
    methods[3] = (uintptr_t)music_stop;
    methods[4] = (uintptr_t)music_play;
    methods[5] = (uintptr_t)music_pause;
    methods[6] = (uintptr_t)music_resume;
    methods[7] = (uintptr_t)music_volume;
    host_bind_call(0x453c1c, (uintptr_t)play_firework); /* bursts */
    host_bind_call(0x4549a9, (uintptr_t)play_firework); /* launch whistle */
}

static WAVEFORMATEX default_format(void)
{
    return (WAVEFORMATEX){WAVE_FORMAT_PCM, 2, 22050, 88200, 4, 16, 0};
}

static bool valid_format(const WAVEFORMATEX *f)
{
    return f && f->wFormatTag == WAVE_FORMAT_PCM && (f->nChannels == 1 || f->nChannels == 2) &&
           (f->wBitsPerSample == 8 || f->wBitsPerSample == 16) &&
           f->nSamplesPerSec >= DSBFREQUENCY_MIN && f->nSamplesPerSec <= DSBFREQUENCY_MAX &&
           f->nBlockAlign == f->nChannels * (f->wBitsPerSample / 8) &&
           f->nAvgBytesPerSec == f->nSamplesPerSec * f->nBlockAlign && f->cbSize == 0;
}

static ULONG WINAPI device_addref(IDirectSound8 *interface)
{
    return __atomic_add_fetch(&DEVICE(interface)->references, 1, __ATOMIC_RELAXED);
}

static ULONG WINAPI device_release(IDirectSound8 *interface)
{
    AudioDevice *device = DEVICE(interface);
    ULONG remaining = __atomic_sub_fetch(&device->references, 1, __ATOMIC_ACQ_REL);
    if (!remaining) {
        pthread_mutex_lock(&audio_mutex);
        AudioDevice **link = &audio_devices;
        while (*link != device) link = &(*link)->next;
        *link = device->next;
        pthread_mutex_unlock(&audio_mutex);
        free(device);
    }
    return remaining;
}

static HRESULT WINAPI device_query(IDirectSound8 *interface, REFIID iid, void **output)
{
    if (!output) return E_POINTER;
    *output = NULL;
    if (!guid_equal(iid, &unknown_guid) && !guid_equal(iid, &sound_guid) && !guid_equal(iid, &sound8_guid))
        return E_NOINTERFACE;
    *output = interface;
    device_addref(interface);
    return DS_OK;
}

static ULONG WINAPI buffer_addref(IDirectSoundBuffer8 *interface)
{
    return __atomic_add_fetch(&BUFFER(interface)->references, 1, __ATOMIC_RELAXED);
}

static void samples_release(AudioSamples *samples)
{
    if (samples && !--samples->references) free(samples);
}

static ULONG WINAPI buffer_release(IDirectSoundBuffer8 *interface)
{
    AudioBuffer *buffer = BUFFER(interface);
    ULONG remaining = __atomic_sub_fetch(&buffer->references, 1, __ATOMIC_ACQ_REL);
    if (!remaining) {
        AudioDevice *device = buffer->device;
        pthread_mutex_lock(&audio_mutex);
        AudioBuffer **link = &audio_buffers;
        while (*link != buffer) link = &(*link)->next;
        *link = buffer->next;
        if (device->primary == buffer) device->primary = NULL;
        if (buffer->samples && buffer->samples->lock_owner == buffer) {
            buffer->samples->locked = false;
            buffer->samples->lock_owner = NULL;
        }
        samples_release(buffer->samples);
        pthread_mutex_unlock(&audio_mutex);
        free(buffer->notifications);
        free(buffer);
        device_release(&device->interface);
    }
    return remaining;
}

static HRESULT WINAPI buffer_query(IDirectSoundBuffer8 *interface, REFIID iid, void **output)
{
    if (!output) return E_POINTER;
    *output = NULL;
    AudioBuffer *b = BUFFER(interface);
    if (guid_equal(iid, &unknown_guid) || guid_equal(iid, &buffer_guid) ||
        (guid_equal(iid, &buffer8_guid) && !(b->flags & DSBCAPS_PRIMARYBUFFER))) *output = interface;
    else if (guid_equal(iid, &spatial_guid) && (b->flags & DSBCAPS_CTRL3D) && b->samples)
        *output = &b->spatial_interface;
    else if (guid_equal(iid, &listener_guid) && (b->flags & DSBCAPS_CTRL3D) && !b->samples)
        *output = &b->listener_interface;
    else if (guid_equal(iid, &notify_guid) && (b->flags & DSBCAPS_CTRLPOSITIONNOTIFY))
        *output = &b->notify_interface;
    else return E_NOINTERFACE;
    buffer_addref(interface);
    return DS_OK;
}

static AudioBuffer *new_buffer(AudioDevice *device, DWORD flags, const WAVEFORMATEX *format)
{
    AudioBuffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->interface.lpVtbl = &buffer_vtable;
    b->spatial_interface.lpVtbl = &spatial_vtable;
    b->listener_interface.lpVtbl = &listener_vtable;
    b->notify_interface.lpVtbl = &notify_vtable;
    b->references = 1;
    b->device = device;
    b->flags = flags;
    b->format = *format;
    b->frequency = format->nSamplesPerSec;
    b->spatial = (DS3DBUFFER){.dwSize=sizeof(DS3DBUFFER), .dwInsideConeAngle=360, .dwOutsideConeAngle=360,
        .vConeOrientation={0,0,1}, .flMinDistance=1, .flMaxDistance=DS3D_DEFAULTMAXDISTANCE, .dwMode=DS3DMODE_NORMAL};
    device_addref(&device->interface);
    return b;
}

static HRESULT WINAPI device_create_buffer(IDirectSound8 *interface, LPCDSBUFFERDESC desc,
                                          IDirectSoundBuffer **output, IUnknown *outer)
{
    if (!output) return E_POINTER;
    *output = NULL;
    if (outer) return DSERR_NOAGGREGATION;
    if (!desc || (desc->dwSize != sizeof(DSBUFFERDESC) && desc->dwSize != sizeof(DSBUFFERDESC1)))
        return DSERR_INVALIDPARAM;
    DWORD flags = desc->dwFlags;
    if (flags & DSBCAPS_LOCHARDWARE) return DSERR_CONTROLUNAVAIL;
    if (flags & DSBCAPS_CTRLFX) return audio_unsupported("DirectSound effects buffers");
    if ((flags & DSBCAPS_CTRL3D) && (flags & DSBCAPS_CTRLPAN)) return DSERR_INVALIDPARAM;
    bool primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
    WAVEFORMATEX format = primary ? default_format() : (WAVEFORMATEX){0};
    if (primary) {
        if (desc->lpwfxFormat || desc->dwBufferBytes) return DSERR_INVALIDPARAM;
    } else {
        if (!valid_format(desc->lpwfxFormat)) return DSERR_BADFORMAT;
        format = *desc->lpwfxFormat;
        if ((flags & DSBCAPS_CTRL3D) && format.nChannels != 1) return DSERR_INVALIDPARAM;
        if (desc->dwBufferBytes < DSBSIZE_MIN || desc->dwBufferBytes > DSBSIZE_MAX ||
            desc->dwBufferBytes % format.nBlockAlign) return DSERR_INVALIDPARAM;
    }
    AudioDevice *device = DEVICE(interface);
    pthread_mutex_lock(&audio_mutex);
    if (primary && device->primary) {
        AudioBuffer *existing = device->primary;
        buffer_addref(&existing->interface);
        *output = (IDirectSoundBuffer *)&existing->interface;
        pthread_mutex_unlock(&audio_mutex);
        return DS_OK;
    }
    pthread_mutex_unlock(&audio_mutex);
    AudioBuffer *b = new_buffer(device, flags | DSBCAPS_LOCSOFTWARE, &format);
    if (!b) return DSERR_OUTOFMEMORY;
    if (!primary) {
        b->samples = calloc(1, sizeof(*b->samples) + desc->dwBufferBytes);
        if (!b->samples) {
            free(b);
            device_release(interface);
            return DSERR_OUTOFMEMORY;
        }
        b->samples->references = 1;
        b->samples->size = desc->dwBufferBytes;
        if (format.wBitsPerSample == 8) memset(b->samples->bytes, 128, desc->dwBufferBytes);
    }
    pthread_mutex_lock(&audio_mutex);
    b->next = audio_buffers;
    audio_buffers = b;
    if (primary) device->primary = b;
    pthread_mutex_unlock(&audio_mutex);
    *output = (IDirectSoundBuffer *)&b->interface;
    return DS_OK;
}

static HRESULT WINAPI device_caps(IDirectSound8 *interface, DSCAPS *caps)
{
    if (!caps || caps->dwSize != sizeof(*caps)) return DSERR_INVALIDPARAM;
    *caps = (DSCAPS){.dwSize=sizeof(*caps), .dwFlags=DSCAPS_PRIMARYMONO|DSCAPS_PRIMARYSTEREO|
        DSCAPS_PRIMARY8BIT|DSCAPS_PRIMARY16BIT|DSCAPS_SECONDARYMONO|DSCAPS_SECONDARYSTEREO|
        DSCAPS_SECONDARY8BIT|DSCAPS_SECONDARY16BIT|DSCAPS_CONTINUOUSRATE|DSCAPS_EMULDRIVER,
        .dwMinSecondarySampleRate=DSBFREQUENCY_MIN, .dwMaxSecondarySampleRate=DSBFREQUENCY_MAX,
        .dwPrimaryBuffers=1};
    return DS_OK;
}

static HRESULT WINAPI device_duplicate(IDirectSound8 *interface, IDirectSoundBuffer *original,
                                      IDirectSoundBuffer **output)
{
    if (!output) return E_POINTER;
    *output = NULL;
    if (!original || original->lpVtbl != (const IDirectSoundBufferVtbl *)&buffer_vtable) return DSERR_INVALIDPARAM;
    AudioBuffer *source = BUFFER((IDirectSoundBuffer8 *)original);
    if (!source->samples || source->device != DEVICE(interface)) return DSERR_INVALIDCALL;
    AudioBuffer *b = new_buffer(source->device, source->flags, &source->format);
    if (!b) return DSERR_OUTOFMEMORY;
    pthread_mutex_lock(&audio_mutex);
    b->samples = source->samples;
    ++b->samples->references;
    b->volume = source->volume;
    b->pan = source->pan;
    b->frequency = source->frequency;
    b->spatial = source->spatial;
    b->next = audio_buffers;
    audio_buffers = b;
    pthread_mutex_unlock(&audio_mutex);
    *output = (IDirectSoundBuffer *)&b->interface;
    return DS_OK;
}

static HRESULT WINAPI device_cooperative(IDirectSound8 *interface, HWND window, DWORD level)
{
    if (level < DSSCL_NORMAL || level > DSSCL_WRITEPRIMARY) return DSERR_INVALIDPARAM;
    if (level == DSSCL_WRITEPRIMARY) return audio_unsupported("DirectSound write-primary cooperative level");
    pthread_mutex_lock(&audio_mutex);
    DEVICE(interface)->cooperative = level;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI device_compact(IDirectSound8 *interface)
{
    return audio_unsupported("DirectSound hardware compact");
}

static HRESULT WINAPI device_get_speakers(IDirectSound8 *interface, DWORD *speakers)
{
    if (!speakers) return E_POINTER;
    pthread_mutex_lock(&audio_mutex);
    *speakers = DEVICE(interface)->speakers;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI device_set_speakers(IDirectSound8 *interface, DWORD speakers)
{
    DWORD type = speakers & 0xff;
    if (type != DSSPEAKER_MONO && type != DSSPEAKER_STEREO && type != DSSPEAKER_HEADPHONE)
        return audio_unsupported("DirectSound multichannel speaker configuration");
    pthread_mutex_lock(&audio_mutex);
    DEVICE(interface)->speakers = speakers;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI device_initialize(IDirectSound8 *interface, LPCGUID guid)
{
    return DSERR_ALREADYINITIALIZED;
}

static HRESULT WINAPI device_certification(IDirectSound8 *interface, DWORD *certified)
{
    if (!certified) return E_POINTER;
    *certified = 1; /* DS_UNCERTIFIED */
    return DS_OK;
}

static DWORD buffer_size(const AudioBuffer *b)
{
    return b->samples ? b->samples->size : (DWORD)audio_spec.samples * b->format.nBlockAlign * 2;
}

static DWORD write_position(const AudioBuffer *b)
{
    DWORD size = buffer_size(b);
    uint64_t frame = b->position >> 32;
    if (b->playing) frame += (uint64_t)b->frequency * audio_spec.samples * 2 / audio_spec.freq;
    return (DWORD)(frame * b->format.nBlockAlign % size);
}

static HRESULT WINAPI buffer_caps(IDirectSoundBuffer8 *interface, DSBCAPS *caps)
{
    if (!caps || caps->dwSize != sizeof(*caps)) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    AudioBuffer *b = BUFFER(interface);
    *caps = (DSBCAPS){.dwSize=sizeof(*caps), .dwFlags=b->flags, .dwBufferBytes=buffer_size(b)};
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_position(IDirectSoundBuffer8 *interface, DWORD *play, DWORD *write)
{
    pthread_mutex_lock(&audio_mutex);
    AudioBuffer *b = BUFFER(interface);
    if (play) *play = (DWORD)(b->position >> 32) * b->format.nBlockAlign;
    if (write) *write = write_position(b);
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_format(IDirectSoundBuffer8 *interface, WAVEFORMATEX *format, DWORD capacity, DWORD *written)
{
    if (!format && !written) return DSERR_INVALIDPARAM;
    if (written) *written = sizeof(WAVEFORMATEX);
    if (!format) return DS_OK;
    if (capacity < sizeof(WAVEFORMATEX)) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    *format = BUFFER(interface)->format;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

#define BUFFER_GETTER(name, type, field, capability) \
static HRESULT WINAPI name(IDirectSoundBuffer8 *interface, type *output) \
{ \
    if (!output) return E_POINTER; \
    AudioBuffer *b = BUFFER(interface); \
    if (!(b->flags & (capability))) return DSERR_CONTROLUNAVAIL; \
    pthread_mutex_lock(&audio_mutex); \
    *output = b->field; \
    pthread_mutex_unlock(&audio_mutex); \
    return DS_OK; \
}
BUFFER_GETTER(buffer_volume, LONG, volume, DSBCAPS_CTRLVOLUME)
BUFFER_GETTER(buffer_pan, LONG, pan, DSBCAPS_CTRLPAN)
BUFFER_GETTER(buffer_frequency, DWORD, frequency, DSBCAPS_CTRLFREQUENCY)

static HRESULT WINAPI buffer_status(IDirectSoundBuffer8 *interface, DWORD *status)
{
    if (!status) return E_POINTER;
    pthread_mutex_lock(&audio_mutex);
    AudioBuffer *b = BUFFER(interface);
    *status = (b->playing ? DSBSTATUS_PLAYING : 0) | (b->playing && b->looping ? DSBSTATUS_LOOPING : 0);
    if (b->flags & DSBCAPS_LOCDEFER) *status |= DSBSTATUS_LOCSOFTWARE;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_initialize(IDirectSoundBuffer8 *interface, IDirectSound *device, LPCDSBUFFERDESC desc)
{
    return DSERR_ALREADYINITIALIZED;
}

static HRESULT WINAPI buffer_lock(IDirectSoundBuffer8 *interface, DWORD offset, DWORD bytes,
                                 void **ptr1, DWORD *size1, void **ptr2, DWORD *size2, DWORD flags)
{
    if (!ptr1 || !size1 || (!!ptr2 != !!size2) || (flags & ~(DSBLOCK_FROMWRITECURSOR|DSBLOCK_ENTIREBUFFER)))
        return DSERR_INVALIDPARAM;
    *ptr1 = NULL; *size1 = 0;
    if (ptr2) { *ptr2 = NULL; *size2 = 0; }
    AudioBuffer *b = BUFFER(interface);
    if (!b->samples) return audio_unsupported("DirectSound primary buffer locking");
    pthread_mutex_lock(&audio_mutex);
    AudioSamples *s = b->samples;
    if (s->locked) { pthread_mutex_unlock(&audio_mutex); return DSERR_INVALIDCALL; }
    if (flags & DSBLOCK_ENTIREBUFFER) { offset = 0; bytes = s->size; }
    else if (flags & DSBLOCK_FROMWRITECURSOR) offset = (offset + write_position(b)) % s->size;
    if (offset >= s->size || !bytes || bytes > s->size || offset % b->format.nBlockAlign || bytes % b->format.nBlockAlign) {
        pthread_mutex_unlock(&audio_mutex);
        return DSERR_INVALIDPARAM;
    }
    DWORD first = bytes < s->size-offset ? bytes : s->size-offset;
    if (first != bytes && !ptr2) { pthread_mutex_unlock(&audio_mutex); return DSERR_INVALIDPARAM; }
    *ptr1 = s->bytes + offset; *size1 = first;
    if (ptr2 && first != bytes) { *ptr2 = s->bytes; *size2 = bytes-first; }
    s->locked = true;
    s->lock_owner = b;
    s->lock_offset = offset;
    s->lock_size = bytes;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_play(IDirectSoundBuffer8 *interface, DWORD reserved, DWORD priority, DWORD flags)
{
    if (reserved) return DSERR_INVALIDPARAM;
    if (flags & DSBPLAY_LOCHARDWARE) return DSERR_CONTROLUNAVAIL;
    if (flags & ~(DSBPLAY_LOOPING|DSBPLAY_LOCSOFTWARE)) return audio_unsupported("DirectSound voice termination policy");
    AudioBuffer *b = BUFFER(interface);
    pthread_mutex_lock(&audio_mutex);
    if (!b->playing && !b->position)
        for (DWORD i = 0; i < b->notification_count; ++i)
            if (!b->notifications[i].dwOffset) host_SetEvent(b->notifications[i].hEventNotify);
    b->looping = (flags & DSBPLAY_LOOPING) != 0;
    b->playback_gain = starting_gain;
    b->playing = true;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_set_position(IDirectSoundBuffer8 *interface, DWORD offset)
{
    AudioBuffer *b = BUFFER(interface);
    if (!b->samples) return DSERR_INVALIDCALL;
    if (offset >= b->samples->size) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    b->position = ((uint64_t)offset / b->format.nBlockAlign) << 32;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_set_format(IDirectSoundBuffer8 *interface, LPCWAVEFORMATEX format)
{
    AudioBuffer *b = BUFFER(interface);
    if (b->samples) return DSERR_INVALIDCALL;
    if (!valid_format(format)) return DSERR_BADFORMAT;
    pthread_mutex_lock(&audio_mutex);
    if (b->device->cooperative < DSSCL_PRIORITY) {
        pthread_mutex_unlock(&audio_mutex);
        return DSERR_PRIOLEVELNEEDED;
    }
    b->format = *format;
    b->frequency = format->nSamplesPerSec;
    b->position = 0;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

#define BUFFER_SETTER(name, type, field, capability, condition) \
static HRESULT WINAPI name(IDirectSoundBuffer8 *interface, type value) \
{ \
    AudioBuffer *b = BUFFER(interface); \
    if (!(b->flags & (capability))) return DSERR_CONTROLUNAVAIL; \
    if (!(condition)) return DSERR_INVALIDPARAM; \
    pthread_mutex_lock(&audio_mutex); \
    b->field = value; \
    pthread_mutex_unlock(&audio_mutex); \
    return DS_OK; \
}
BUFFER_SETTER(buffer_set_volume, LONG, volume, DSBCAPS_CTRLVOLUME, value >= DSBVOLUME_MIN && value <= DSBVOLUME_MAX)
BUFFER_SETTER(buffer_set_pan, LONG, pan, DSBCAPS_CTRLPAN, value >= DSBPAN_LEFT && value <= DSBPAN_RIGHT)

static HRESULT WINAPI buffer_set_frequency(IDirectSoundBuffer8 *interface, DWORD frequency)
{
    AudioBuffer *b = BUFFER(interface);
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY)) return DSERR_CONTROLUNAVAIL;
    if (frequency && (frequency < DSBFREQUENCY_MIN || frequency > DSBFREQUENCY_MAX)) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    b->frequency = frequency ? frequency : b->format.nSamplesPerSec;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_stop(IDirectSoundBuffer8 *interface)
{
    pthread_mutex_lock(&audio_mutex);
    AudioBuffer *b = BUFFER(interface);
    if (b->playing) stop_notifications(b);
    b->playing = false;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_unlock(IDirectSoundBuffer8 *interface, void *ptr1, DWORD size1, void *ptr2, DWORD size2)
{
    AudioBuffer *b = BUFFER(interface);
    if (!b->samples) return DSERR_INVALIDCALL;
    pthread_mutex_lock(&audio_mutex);
    AudioSamples *s = b->samples;
    DWORD first = s->lock_size < s->size-s->lock_offset ? s->lock_size : s->size-s->lock_offset;
    if (!s->locked || s->lock_owner != b || ptr1 != s->bytes+s->lock_offset || size1 > first ||
        size2 > s->lock_size-first || (size2 && ptr2 != s->bytes)) {
        pthread_mutex_unlock(&audio_mutex);
        return DSERR_INVALIDPARAM;
    }
    s->locked = false;
    s->lock_owner = NULL;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI buffer_restore(IDirectSoundBuffer8 *interface)
{
    /* Software storage is never lost on focus or device changes. */
    return DS_OK;
}

static HRESULT WINAPI buffer_fx(IDirectSoundBuffer8 *interface, DWORD count, DSEFFECTDESC *effects, DWORD *results)
{
    if (results) for (DWORD i = 0; i < count; ++i) results[i] = DSFXR_FAILED;
    return audio_unsupported("DirectSound effects");
}

static HRESULT WINAPI buffer_resources(IDirectSoundBuffer8 *interface, DWORD flags, DWORD count, DWORD *results)
{
    if (results) for (DWORD i = 0; i < count; ++i) results[i] = DSFXR_FAILED;
    return audio_unsupported("DirectSound effect resources");
}

static HRESULT WINAPI buffer_object(IDirectSoundBuffer8 *interface, REFGUID object, DWORD index, REFGUID iid, void **output)
{
    if (!output) return E_POINTER;
    *output = NULL;
    return DSERR_OBJECTNOTFOUND;
}

/* The 3-D interfaces share the buffer's COM identity and reference count. */
#define BUFFER_INTERFACE(prefix, type, owner) \
static HRESULT WINAPI prefix##_query(type *interface, REFIID iid, void **output) \
{ return buffer_query(&owner(interface)->interface, iid, output); } \
static ULONG WINAPI prefix##_addref(type *interface) \
{ return buffer_addref(&owner(interface)->interface); } \
static ULONG WINAPI prefix##_release(type *interface) \
{ return buffer_release(&owner(interface)->interface); }
BUFFER_INTERFACE(spatial, IDirectSound3DBuffer, SPATIAL)
BUFFER_INTERFACE(listener, IDirectSound3DListener, LISTENER)
BUFFER_INTERFACE(notify, IDirectSoundNotify, NOTIFY)

static bool valid_spatial(const DS3DBUFFER *s)
{
    return s->dwSize == sizeof(*s) && finite_vector(s->vPosition) && finite_vector(s->vVelocity) &&
        finite_vector(s->vConeOrientation) && s->dwInsideConeAngle <= s->dwOutsideConeAngle &&
        s->dwOutsideConeAngle <= 360 && s->lConeOutsideVolume >= DSBVOLUME_MIN && s->lConeOutsideVolume <= 0 &&
        isfinite(s->flMinDistance) && s->flMinDistance > 0 && isfinite(s->flMaxDistance) &&
        s->flMaxDistance >= s->flMinDistance && s->dwMode <= DS3DMODE_DISABLE;
}

static bool valid_listener(const DS3DLISTENER *l)
{
    D3DVECTOR right = cross(l->vOrientTop, l->vOrientFront);
    return l->dwSize == sizeof(*l) && finite_vector(l->vPosition) && finite_vector(l->vVelocity) &&
        finite_vector(l->vOrientFront) && finite_vector(l->vOrientTop) && dot(right,right) > 0 &&
        isfinite(l->flDistanceFactor) && l->flDistanceFactor > 0 &&
        isfinite(l->flRolloffFactor) && l->flRolloffFactor >= 0 && l->flRolloffFactor <= 10 &&
        isfinite(l->flDopplerFactor) && l->flDopplerFactor >= 0 && l->flDopplerFactor <= 10;
}

static HRESULT spatial_set(AudioBuffer *b, size_t offset, const void *data, size_t size, DWORD apply)
{
    if (apply != DS3D_IMMEDIATE && apply != DS3D_DEFERRED) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    DS3DBUFFER value = apply && b->spatial_pending ? b->pending_spatial : b->spatial;
    memcpy((char *)&value + offset, data, size);
    if (!valid_spatial(&value)) { pthread_mutex_unlock(&audio_mutex); return DSERR_INVALIDPARAM; }
    if (apply) { b->pending_spatial = value; b->spatial_pending = true; }
    else {
        b->spatial = value;
        if (b->spatial_pending) memcpy((char *)&b->pending_spatial + offset, data, size);
    }
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT listener_set(AudioDevice *d, size_t offset, const void *data, size_t size, DWORD apply)
{
    if (apply != DS3D_IMMEDIATE && apply != DS3D_DEFERRED) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    DS3DLISTENER value = apply && d->listener_pending ? d->pending_listener : d->listener;
    memcpy((char *)&value + offset, data, size);
    if (!valid_listener(&value)) { pthread_mutex_unlock(&audio_mutex); return DSERR_INVALIDPARAM; }
    if (apply) { d->pending_listener = value; d->listener_pending = true; }
    else {
        d->listener = value;
        if (d->listener_pending) memcpy((char *)&d->pending_listener + offset, data, size);
    }
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI spatial_get_all(IDirectSound3DBuffer *interface, DS3DBUFFER *parameters)
{
    if (!parameters || parameters->dwSize != sizeof(*parameters)) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    *parameters = SPATIAL(interface)->spatial;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI spatial_set_all(IDirectSound3DBuffer *interface, const DS3DBUFFER *parameters, DWORD apply)
{
    if (!parameters) return E_POINTER;
    return spatial_set(SPATIAL(interface), 0, parameters, sizeof(*parameters), apply);
}

static HRESULT WINAPI listener_get_all(IDirectSound3DListener *interface, DS3DLISTENER *parameters)
{
    if (!parameters || parameters->dwSize != sizeof(*parameters)) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&audio_mutex);
    *parameters = LISTENER(interface)->device->listener;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI listener_set_all(IDirectSound3DListener *interface, const DS3DLISTENER *parameters, DWORD apply)
{
    if (!parameters) return E_POINTER;
    return listener_set(LISTENER(interface)->device, 0, parameters, sizeof(*parameters), apply);
}

#define SPATIAL_PROPERTY(suffix, type, field) \
static HRESULT WINAPI spatial_get_##suffix(IDirectSound3DBuffer *interface, type *output) \
{ \
    if (!output) return E_POINTER; \
    pthread_mutex_lock(&audio_mutex); \
    *output = SPATIAL(interface)->spatial.field; \
    pthread_mutex_unlock(&audio_mutex); \
    return DS_OK; \
} \
static HRESULT WINAPI spatial_set_##suffix(IDirectSound3DBuffer *interface, type value, DWORD apply) \
{ return spatial_set(SPATIAL(interface), offsetof(DS3DBUFFER, field), &value, sizeof(value), apply); }
SPATIAL_PROPERTY(cone_volume, LONG, lConeOutsideVolume)
SPATIAL_PROPERTY(minimum, D3DVALUE, flMinDistance)
SPATIAL_PROPERTY(maximum, D3DVALUE, flMaxDistance)
SPATIAL_PROPERTY(mode, DWORD, dwMode)

#define SPATIAL_VECTOR(suffix, field) \
static HRESULT WINAPI spatial_get_##suffix(IDirectSound3DBuffer *interface, D3DVECTOR *output) \
{ \
    if (!output) return E_POINTER; \
    pthread_mutex_lock(&audio_mutex); \
    *output = SPATIAL(interface)->spatial.field; \
    pthread_mutex_unlock(&audio_mutex); \
    return DS_OK; \
} \
static HRESULT WINAPI spatial_set_##suffix(IDirectSound3DBuffer *interface, D3DVALUE x, D3DVALUE y, D3DVALUE z, DWORD apply) \
{ \
    D3DVECTOR value = {x,y,z}; \
    return spatial_set(SPATIAL(interface), offsetof(DS3DBUFFER, field), &value, sizeof(value), apply); \
}
SPATIAL_VECTOR(cone, vConeOrientation)
SPATIAL_VECTOR(position, vPosition)
SPATIAL_VECTOR(velocity, vVelocity)

static HRESULT WINAPI spatial_get_angles(IDirectSound3DBuffer *interface, DWORD *inside, DWORD *outside)
{
    if (!inside || !outside) return E_POINTER;
    pthread_mutex_lock(&audio_mutex);
    *inside = SPATIAL(interface)->spatial.dwInsideConeAngle;
    *outside = SPATIAL(interface)->spatial.dwOutsideConeAngle;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI spatial_set_angles(IDirectSound3DBuffer *interface, DWORD inside, DWORD outside, DWORD apply)
{
    DWORD angles[2] = {inside,outside};
    return spatial_set(SPATIAL(interface), offsetof(DS3DBUFFER, dwInsideConeAngle), angles, sizeof(angles), apply);
}

#define LISTENER_PROPERTY(suffix, field) \
static HRESULT WINAPI listener_get_##suffix(IDirectSound3DListener *interface, D3DVALUE *output) \
{ \
    if (!output) return E_POINTER; \
    pthread_mutex_lock(&audio_mutex); \
    *output = LISTENER(interface)->device->listener.field; \
    pthread_mutex_unlock(&audio_mutex); \
    return DS_OK; \
} \
static HRESULT WINAPI listener_set_##suffix(IDirectSound3DListener *interface, D3DVALUE value, DWORD apply) \
{ return listener_set(LISTENER(interface)->device, offsetof(DS3DLISTENER, field), &value, sizeof(value), apply); }
LISTENER_PROPERTY(distance, flDistanceFactor)
LISTENER_PROPERTY(doppler, flDopplerFactor)
LISTENER_PROPERTY(rolloff, flRolloffFactor)

#define LISTENER_VECTOR(suffix, field) \
static HRESULT WINAPI listener_get_##suffix(IDirectSound3DListener *interface, D3DVECTOR *output) \
{ \
    if (!output) return E_POINTER; \
    pthread_mutex_lock(&audio_mutex); \
    *output = LISTENER(interface)->device->listener.field; \
    pthread_mutex_unlock(&audio_mutex); \
    return DS_OK; \
} \
static HRESULT WINAPI listener_set_##suffix(IDirectSound3DListener *interface, D3DVALUE x, D3DVALUE y, D3DVALUE z, DWORD apply) \
{ \
    D3DVECTOR value = {x,y,z}; \
    return listener_set(LISTENER(interface)->device, offsetof(DS3DLISTENER, field), &value, sizeof(value), apply); \
}
LISTENER_VECTOR(position, vPosition)
LISTENER_VECTOR(velocity, vVelocity)

static HRESULT WINAPI listener_get_orientation(IDirectSound3DListener *interface, D3DVECTOR *front, D3DVECTOR *top)
{
    if (!front || !top) return E_POINTER;
    pthread_mutex_lock(&audio_mutex);
    *front = LISTENER(interface)->device->listener.vOrientFront;
    *top = LISTENER(interface)->device->listener.vOrientTop;
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI listener_set_orientation(IDirectSound3DListener *interface, D3DVALUE fx, D3DVALUE fy, D3DVALUE fz,
                                               D3DVALUE tx, D3DVALUE ty, D3DVALUE tz, DWORD apply)
{
    D3DVECTOR orientation[2] = {{fx,fy,fz},{tx,ty,tz}};
    return listener_set(LISTENER(interface)->device, offsetof(DS3DLISTENER, vOrientFront), orientation, sizeof(orientation), apply);
}

static HRESULT WINAPI listener_commit(IDirectSound3DListener *interface)
{
    AudioDevice *device = LISTENER(interface)->device;
    pthread_mutex_lock(&audio_mutex);
    if (device->listener_pending) {
        device->listener = device->pending_listener;
        device->listener_pending = false;
    }
    for (AudioBuffer *b = audio_buffers; b; b = b->next)
        if (b->device == device && b->spatial_pending) {
            b->spatial = b->pending_spatial;
            b->spatial_pending = false;
        }
    pthread_mutex_unlock(&audio_mutex);
    return DS_OK;
}

static HRESULT WINAPI notify_positions(IDirectSoundNotify *interface, DWORD count, LPCDSBPOSITIONNOTIFY positions)
{
    AudioBuffer *b = NOTIFY(interface);
    if (count > DSBNOTIFICATIONS_MAX || (count && !positions) || !b->samples) return DSERR_INVALIDPARAM;
    for (DWORD i = 0; i < count; ++i)
        if (!positions[i].hEventNotify || (positions[i].dwOffset != (DWORD)DSBPN_OFFSETSTOP && positions[i].dwOffset >= b->samples->size))
            return DSERR_INVALIDPARAM;
    DSBPOSITIONNOTIFY *copy = count ? malloc(count * sizeof(*copy)) : NULL;
    if (count && !copy) return DSERR_OUTOFMEMORY;
    if (count) memcpy(copy, positions, count * sizeof(*copy));
    pthread_mutex_lock(&audio_mutex);
    if (b->playing) {
        pthread_mutex_unlock(&audio_mutex);
        free(copy);
        return DSERR_INVALIDCALL;
    }
    DSBPOSITIONNOTIFY *old = b->notifications;
    b->notifications = copy;
    b->notification_count = count;
    pthread_mutex_unlock(&audio_mutex);
    free(old);
    return DS_OK;
}

static const IDirectSound8Vtbl device_vtable = {
    device_query, device_addref, device_release, device_create_buffer, device_caps, device_duplicate,
    device_cooperative, device_compact, device_get_speakers, device_set_speakers, device_initialize, device_certification
};
static const IDirectSoundBuffer8Vtbl buffer_vtable = {
    buffer_query, buffer_addref, buffer_release, buffer_caps, buffer_position, buffer_format,
    buffer_volume, buffer_pan, buffer_frequency, buffer_status, buffer_initialize, buffer_lock,
    buffer_play, buffer_set_position, buffer_set_format, buffer_set_volume, buffer_set_pan,
    buffer_set_frequency, buffer_stop, buffer_unlock, buffer_restore, buffer_fx, buffer_resources, buffer_object
};
static const IDirectSound3DBufferVtbl spatial_vtable = {
    spatial_query, spatial_addref, spatial_release, spatial_get_all, spatial_get_angles, spatial_get_cone,
    spatial_get_cone_volume, spatial_get_maximum, spatial_get_minimum, spatial_get_mode, spatial_get_position,
    spatial_get_velocity, spatial_set_all, spatial_set_angles, spatial_set_cone, spatial_set_cone_volume,
    spatial_set_maximum, spatial_set_minimum, spatial_set_mode, spatial_set_position, spatial_set_velocity
};
static const IDirectSound3DListenerVtbl listener_vtable = {
    listener_query, listener_addref, listener_release, listener_get_all, listener_get_distance, listener_get_doppler,
    listener_get_orientation, listener_get_position, listener_get_rolloff, listener_get_velocity,
    listener_set_all, listener_set_distance, listener_set_doppler, listener_set_orientation,
    listener_set_position, listener_set_rolloff, listener_set_velocity, listener_commit
};
static const IDirectSoundNotifyVtbl notify_vtable = {
    notify_query, notify_addref, notify_release, notify_positions
};

static HRESULT WINAPI host_DSOUND_2(LPDSENUMCALLBACKA callback, void *context)
{
    if (!callback) return DSERR_INVALIDPARAM;
    if (!audio_open()) return DS_OK; /* A machine with no playback device has an empty enumeration. */
    if (callback(NULL, "Primary Sound Driver", "", context))
        callback((GUID *)&audio_guid, "Linux SDL audio", "SDL2", context);
    return DS_OK;
}

static HRESULT WINAPI host_DSOUND_11(LPCGUID guid, IDirectSound8 **output, IUnknown *outer)
{
    if (!output) return E_POINTER;
    *output = NULL;
    if (outer) return DSERR_NOAGGREGATION;
    if (!default_device(guid)) return DSERR_NODRIVER;
    if (!audio_open()) return DSERR_NODRIVER;
    AudioDevice *d = calloc(1, sizeof(*d));
    if (!d) return DSERR_OUTOFMEMORY;
    d->interface.lpVtbl = &device_vtable;
    d->references = 1;
    d->cooperative = DSSCL_NORMAL;
    d->speakers = DSSPEAKER_STEREO;
    d->listener = (DS3DLISTENER){.dwSize=sizeof(DS3DLISTENER), .vOrientFront={0,0,1}, .vOrientTop={0,1,0},
        .flDistanceFactor=1, .flRolloffFactor=1, .flDopplerFactor=1};
    pthread_mutex_lock(&audio_mutex);
    d->next = audio_devices;
    audio_devices = d;
    pthread_mutex_unlock(&audio_mutex);
    *output = &d->interface;
    return DS_OK;
}

/* Read-only, buffered RIFF I/O. The guest advances MMIOINFO.pchNext directly
 * while streaming, then commits it with mmioSetInfo or mmioAdvance. */
typedef struct WaveStream {
    int fd;
    LONG size, position;
    MMIOINFO info;
    bool owns_buffer;
    struct WaveStream *next;
} WaveStream;
static WaveStream *wave_streams;

static MMRESULT wave_error(int error)
{
    switch (error) {
    case ENOENT: return MMIOERR_FILENOTFOUND;
    case ENOTDIR: return MMIOERR_PATHNOTFOUND;
    case EACCES: case EPERM: return MMIOERR_ACCESSDENIED;
    case EMFILE: case ENFILE: return MMIOERR_TOOMANYOPENFILES;
    case ENOMEM: return MMSYSERR_NOMEM;
    default: return MMIOERR_CANNOTREAD;
    }
}

static WaveStream *wave_handle(HMMIO handle)
{
    for (WaveStream *w = wave_streams; w; w = w->next)
        if ((HMMIO)w == handle) return w;
    return NULL;
}

static LONG wave_position(const WaveStream *w)
{
    return w->info.pchBuffer ? w->info.lBufOffset + (LONG)(w->info.pchNext-w->info.pchBuffer) : w->position;
}

static bool wave_seek(WaveStream *w, LONG position)
{
    if (position < 0) return false;
    MMIOINFO *i = &w->info;
    if (i->pchBuffer) {
        LONG valid = (LONG)(i->pchEndRead-i->pchBuffer);
        if (position >= i->lBufOffset && position <= (int64_t)i->lBufOffset + valid)
            i->pchNext = i->pchBuffer + (position-i->lBufOffset);
        else {
            i->lBufOffset = position;
            i->pchNext = i->pchEndRead = i->pchBuffer;
        }
    }
    w->position = position;
    return true;
}

static ssize_t wave_pread(int fd, void *buffer, size_t size, LONG position)
{
#ifdef _WIN32
    OVERLAPPED offset = {.Offset = (DWORD)position};
    DWORD count;
    if (ReadFile((HANDLE)_get_osfhandle(fd), buffer, (DWORD)size, &count, &offset)) return count;
    DWORD error = GetLastError();
    if (error == ERROR_HANDLE_EOF) return 0;
    errno = error == ERROR_OPERATION_ABORTED ? EINTR : EIO;
    return -1;
#else
    return pread(fd, buffer, size, position);
#endif
}

static int wave_open_file(const char *path)
{
#ifdef _WIN32
    WCHAR wide[32768];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 32768)) {
        errno = EINVAL;
        return -1;
    }
    return _wopen(wide, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
#else
    return open(path, O_RDONLY | O_CLOEXEC);
#endif
}

static bool wave_fill(WaveStream *w, LONG position)
{
    MMIOINFO *i = &w->info;
    ssize_t count;
    do { count = wave_pread(w->fd, i->pchBuffer, (size_t)i->cchBuffer, position); } while (count < 0 && errno == EINTR);
    if (count < 0) { i->wErrorRet = wave_error(errno); return false; }
    i->lBufOffset = position;
    i->lDiskOffset = position + (LONG)count;
    i->pchNext = i->pchBuffer;
    i->pchEndRead = i->pchBuffer + count;
    return true;
}

static LONG wave_read(WaveStream *w, char *destination, LONG requested)
{
    if (!w->info.pchBuffer) {
        ssize_t count;
        do { count = wave_pread(w->fd, destination, (size_t)requested, w->position); } while (count < 0 && errno == EINTR);
        if (count < 0) { w->info.wErrorRet = wave_error(errno); return -1; }
        w->position += count;
        w->info.lDiskOffset = w->position;
        return count;
    }
    LONG done = 0;
    while (done < requested) {
        MMIOINFO *i = &w->info;
        if (i->pchNext == i->pchEndRead) {
            if (!wave_fill(w, wave_position(w))) return done ? done : -1;
            if (i->pchNext == i->pchEndRead) break;
        }
        LONG count = (LONG)(i->pchEndRead-i->pchNext);
        if (count > requested-done) count = requested-done;
        memcpy(destination+done, i->pchNext, (size_t)count);
        i->pchNext += count;
        done += count;
    }
    return done;
}

static bool wave_set_info(WaveStream *w, const MMIOINFO *info)
{
    if (info->pchBuffer != w->info.pchBuffer || info->cchBuffer != w->info.cchBuffer ||
        info->lBufOffset != w->info.lBufOffset || info->pchEndRead != w->info.pchEndRead ||
        (uintptr_t)info->pchNext < (uintptr_t)info->pchBuffer ||
        (uintptr_t)info->pchNext > (uintptr_t)info->pchEndRead || (info->dwFlags & MMIO_DIRTY)) return false;
    w->info.pchNext = info->pchNext;
    return true;
}

static HMMIO WINAPI host_mmioOpenA(LPSTR filename, MMIOINFO *info, DWORD flags)
{
    MMRESULT error = MMSYSERR_NOTSUPPORTED;
    if (!filename || (flags & ~(MMIO_ALLOCBUF|MMIO_SHAREMODE)) ||
        (info && (info->pIOProc || (info->fccIOProc && info->fccIOProc != FOURCC_DOS)))) {
        if (info) info->wErrorRet = error;
        host_error = ERROR_NOT_SUPPORTED;
        return NULL;
    }
    char path[HOST_MEDIA_PATH_CAP];
    if (!host_path(filename, path, sizeof(path), false)) {
        if (info) info->wErrorRet = MMIOERR_FILENOTFOUND;
        return NULL;
    }
    int fd = wave_open_file(path);
    if (fd < 0) { if (info) info->wErrorRet = wave_error(errno); return NULL; }
#ifdef _WIN32
    struct _stat64 st;
    bool regular = _fstat64(fd, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFREG;
#else
    struct stat st;
    bool regular = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
#endif
    if (!regular || st.st_size > LONG_MAX) {
        close(fd);
        if (info) info->wErrorRet = MMIOERR_INVALIDFILE;
        return NULL;
    }
    WaveStream *w = calloc(1, sizeof(*w));
    if (!w) { close(fd); if (info) info->wErrorRet = MMSYSERR_NOMEM; return NULL; }
    w->fd = fd;
    w->size = st.st_size;
    w->info.dwFlags = flags;
    w->info.fccIOProc = FOURCC_DOS;
    w->info.hmmio = (HMMIO)w;
    if (info && info->pchBuffer && info->cchBuffer > 0) {
        w->info.pchBuffer = info->pchBuffer;
        w->info.cchBuffer = info->cchBuffer;
    } else if (flags & MMIO_ALLOCBUF) {
        w->info.cchBuffer = MMIO_DEFAULTBUFFER;
        w->info.pchBuffer = malloc(MMIO_DEFAULTBUFFER);
        w->owns_buffer = true;
        if (!w->info.pchBuffer) {
            close(fd); free(w);
            if (info) info->wErrorRet = MMSYSERR_NOMEM;
            return NULL;
        }
    }
    if (w->info.pchBuffer) {
        w->info.pchNext = w->info.pchEndRead = w->info.pchBuffer;
        w->info.pchEndWrite = w->info.pchBuffer+w->info.cchBuffer;
    }
    w->next = wave_streams;
    wave_streams = w;
    if (info) *info = w->info;
    return (HMMIO)w;
}

static MMRESULT WINAPI host_mmioClose(HMMIO handle, UINT flags)
{
    WaveStream *w = wave_handle(handle);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (flags) return MMSYSERR_NOTSUPPORTED;
    WaveStream **link = &wave_streams;
    while (*link != w) link = &(*link)->next;
    *link = w->next;
    int result = close(w->fd);
    if (w->owns_buffer) free(w->info.pchBuffer);
    free(w);
    return result == 0 ? MMSYSERR_NOERROR : MMIOERR_CANNOTCLOSE;
}

static LONG WINAPI host_mmioRead(HMMIO handle, HPSTR destination, LONG size)
{
    WaveStream *w = wave_handle(handle);
    if (!w || size < 0 || (!destination && size)) return -1;
    return wave_read(w, destination, size);
}

static LONG WINAPI host_mmioSeek(HMMIO handle, LONG offset, INT origin)
{
    WaveStream *w = wave_handle(handle);
    if (!w || origin < SEEK_SET || origin > SEEK_END) return -1;
    int64_t position = offset;
    if (origin == SEEK_CUR) position += wave_position(w);
    else if (origin == SEEK_END) position += w->size;
    if (position < 0 || position > LONG_MAX || !wave_seek(w, (LONG)position)) return -1;
    return position;
}

static MMRESULT WINAPI host_mmioGetInfo(HMMIO handle, MMIOINFO *info, UINT flags)
{
    WaveStream *w = wave_handle(handle);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!info || flags) return MMSYSERR_INVALPARAM;
    if (!w->info.pchBuffer) return MMIOERR_UNBUFFERED;
    *info = w->info;
    return MMSYSERR_NOERROR;
}

static MMRESULT WINAPI host_mmioSetInfo(HMMIO handle, const MMIOINFO *info, UINT flags)
{
    WaveStream *w = wave_handle(handle);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!info || flags) return MMSYSERR_INVALPARAM;
    return wave_set_info(w, info) ? MMSYSERR_NOERROR : MMSYSERR_INVALPARAM;
}

static MMRESULT WINAPI host_mmioAdvance(HMMIO handle, MMIOINFO *info, UINT flags)
{
    WaveStream *w = wave_handle(handle);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (flags != MMIO_READ) return MMSYSERR_NOTSUPPORTED;
    if (!w->info.pchBuffer) return MMIOERR_UNBUFFERED;
    if (info && !wave_set_info(w, info)) return MMSYSERR_INVALPARAM;
    LONG position = w->info.lBufOffset + (LONG)(w->info.pchEndRead-w->info.pchBuffer);
    if (!wave_fill(w, position)) return w->info.wErrorRet;
    if (info) *info = w->info;
    return MMSYSERR_NOERROR;
}

static DWORD read_u32(const BYTE *bytes)
{
    return (DWORD)bytes[0] | (DWORD)bytes[1]<<8 | (DWORD)bytes[2]<<16 | (DWORD)bytes[3]<<24;
}

static MMRESULT WINAPI host_mmioDescend(HMMIO handle, MMCKINFO *chunk, const MMCKINFO *parent, UINT flags)
{
    WaveStream *w = wave_handle(handle);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!chunk || (flags && flags != MMIO_FINDCHUNK && flags != MMIO_FINDRIFF && flags != MMIO_FINDLIST))
        return MMSYSERR_INVALPARAM;
    FOURCC desired_id = chunk->ckid, desired_type = chunk->fccType;
    uint64_t limit = parent ? (uint64_t)parent->dwDataOffset + parent->cksize : (uint64_t)w->size;
    if (limit > (uint64_t)w->size) return MMIOERR_INVALIDFILE;
    for (;;) {
        LONG position = wave_position(w);
        if ((uint64_t)position + 8 > limit) return MMIOERR_CHUNKNOTFOUND;
        BYTE header[8];
        if (wave_read(w, (char *)header, 8) != 8) return MMIOERR_CANNOTREAD;
        MMCKINFO found = {.ckid=read_u32(header), .cksize=read_u32(header+4), .dwDataOffset=(DWORD)position+8};
        uint64_t end = (uint64_t)found.dwDataOffset + found.cksize;
        if (end > limit) return MMIOERR_INVALIDFILE;
        if (found.ckid == FOURCC_RIFF || found.ckid == FOURCC_LIST) {
            BYTE type[4];
            if (found.cksize < 4 || wave_read(w, (char *)type, 4) != 4) return MMIOERR_INVALIDFILE;
            found.fccType = read_u32(type);
        }
        bool match = !flags || (flags == MMIO_FINDCHUNK && found.ckid == desired_id) ||
            (flags == MMIO_FINDRIFF && found.ckid == FOURCC_RIFF && found.fccType == desired_type) ||
            (flags == MMIO_FINDLIST && found.ckid == FOURCC_LIST && found.fccType == desired_type);
        if (match) { *chunk = found; return MMSYSERR_NOERROR; }
        end += found.cksize & 1;
        if (end > LONG_MAX || !wave_seek(w, (LONG)end)) return MMIOERR_CANNOTSEEK;
    }
}

static MMRESULT WINAPI host_mmioAscend(HMMIO handle, MMCKINFO *chunk, UINT flags)
{
    WaveStream *w = wave_handle(handle);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!chunk || flags) return MMSYSERR_INVALPARAM;
    uint64_t position = (uint64_t)chunk->dwDataOffset + chunk->cksize + (chunk->cksize & 1);
    if (position > LONG_MAX || !wave_seek(w, (LONG)position)) return MMIOERR_CANNOTSEEK;
    return MMSYSERR_NOERROR;
}

void host_audio_shutdown(void)
{
    /* Closing SDL first joins its callback before any guest-owned storage dies. */
    if (audio_output) SDL_CloseAudioDevice(audio_output);
    audio_output = 0;
    close_decoder();
    pthread_mutex_lock(&audio_mutex);
    while (audio_buffers) {
        AudioBuffer *b = audio_buffers;
        audio_buffers = b->next;
        samples_release(b->samples);
        free(b->notifications);
        free(b);
    }
    while (audio_devices) {
        AudioDevice *d = audio_devices;
        audio_devices = d->next;
        free(d);
    }
    pthread_mutex_unlock(&audio_mutex);
    while (wave_streams) host_mmioClose((HMMIO)wave_streams, 0);
    if (audio_owns_subsystem) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    audio_owns_subsystem = false;
    audio_attempted = false;
}

const HostImport audio_imports[] = {
    HOST_IMPORT(DSOUND_2), HOST_IMPORT(DSOUND_11),
    HOST_IMPORT(mmioOpenA), HOST_IMPORT(mmioClose), HOST_IMPORT(mmioRead), HOST_IMPORT(mmioSeek),
    HOST_IMPORT(mmioGetInfo), HOST_IMPORT(mmioSetInfo), HOST_IMPORT(mmioAdvance),
    HOST_IMPORT(mmioDescend), HOST_IMPORT(mmioAscend), HOST_END
};
