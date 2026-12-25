#ifdef REFRESH_NATIVE
#include "amd64/bridge.h"
#else
#include "host.h"
#ifdef _WIN32
#include "win_gl.h"
#else
/* OpenGL uses the native calling convention, not the Win32 SDK's. */
#undef APIENTRY
#undef APIENTRYP
#define GL_GLEXT_PROTOTYPES 1
#include <SDL_opengl.h>
#endif
#endif
#include "media_io.h"
#include <errno.h>
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) && !defined(REFRESH_LIBAV)
#define PL_MPEG_IMPLEMENTATION
#include <pl_mpeg.h>

__attribute__((used)) const char pl_mpeg_license[] =
    "PL_MPEG - Copyright (c) Dominic Szablewski - MIT License\n"
    "Permission is hereby granted, free of charge, to any person obtaining a copy "
    "of this software and associated documentation files (the \"Software\"), to deal "
    "in the Software without restriction, including without limitation the rights "
    "to use, copy, modify, merge, publish, distribute, sublicense, and/or sell "
    "copies of the Software, and to permit persons to whom the Software is "
    "furnished to do so, subject to the following conditions:\n"
    "The above copyright notice and this permission notice shall be included in "
    "all copies or substantial portions of the Software.\n"
    "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR "
    "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, "
    "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE "
    "AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER "
    "LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, "
    "OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.";
#elif !defined(REFRESH_LIBAV)
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#endif

#if !defined(REFRESH_GUEST) && !defined(_WIN32) && !defined(REFRESH_LIBAV)
/* Only the parent reads nonblocking. Backpressure on the write ends bounds
 * decoded data and lets a paused track suspend without a worker thread. */
int host_decoder_start(char *const args[], pid_t *child, int *output, int *sound)
{
    int pipes[2][2], count = sound ? 2 : 1, opened = 0;
    int error = 0;
    posix_spawn_file_actions_t actions;
    error = posix_spawn_file_actions_init(&actions);
    if (error) return error;
    for (int i = 0; i < count; ++i) {
        if (pipe2(pipes[i], O_CLOEXEC)) { error = errno; break; }
        ++opened;
        if (fcntl(pipes[i][0], F_SETFL, O_NONBLOCK) < 0) { error = errno; break; }
        error = posix_spawn_file_actions_adddup2(&actions, pipes[i][1], i ? 3 : STDOUT_FILENO);
        if (error) break;
    }
    /* FFmpeg includes absolute input names in errors. Report decoder status
     * through the host rather than forwarding the child's diagnostics. */
    if (!error) error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (!error) error = posix_spawn_file_actions_addclosefrom_np(&actions, sound ? 4 : 3);
    if (!error) error = posix_spawnp(child, args[0], &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    for (int i = 0; i < opened; ++i) {
        close(pipes[i][1]);
        if (error) close(pipes[i][0]);
        else *(i ? sound : output) = pipes[i][0];
    }
    return error;
}

/* Stop a blocked writer before closing the read end on skip/track change. */
bool host_decoder_finish(pid_t child, bool finished)
{
    if (!finished) kill(child, SIGKILL);
    int status;
    pid_t result;
    do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
    return result > 0 && WIFEXITED(status) && !WEXITSTATUS(status);
}

#endif

#ifndef REFRESH_NATIVE
/* The supplied MPEG has 320x240 progressive pictures at 40 ms intervals.
 * FFmpeg reports a 50 Hz field rate, not 50 distinct frames per second. */
enum { WIDTH = 320, HEIGHT = 240, FRAME = WIDTH * HEIGHT * 3, FRAME_MS = 40,
       MOVIE_RATE = 44100, SAMPLES_PER_FRAME = MOVIE_RATE * FRAME_MS / 1000 };
typedef enum { COMPLETE, SKIP, QUIT, FAILED_MOVIE } MovieResult;

/* The decoder supplies top-down RGB. Flip Y without scaling the image. */
static bool present_movie(const BYTE *frame)
{
    int w, h;
    SDL_GL_GetDrawableSize(host_window, &w, &h);
    int x = (w - WIDTH) / 2, y = (h - HEIGHT) / 2;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WIDTH, HEIGHT, GL_RGB, GL_UNSIGNED_BYTE, frame);
    glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, HEIGHT, WIDTH, 0, x, y, x + WIDTH, y + HEIGHT, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (glGetError() != GL_NO_ERROR) return false;
    SDL_GL_SwapWindow(host_window);
    return true;
}

#ifdef REFRESH_LIBAV
typedef void Movie;
enum { MOVIE_FORMAT = AUDIO_S16LSB, STEREO_BYTES = 2 * sizeof(int16_t) };
#elif defined(_WIN32)
typedef plm_t Movie;
enum { MOVIE_FORMAT = AUDIO_F32SYS, STEREO_BYTES = 2 * sizeof(float) };
#else
typedef struct { int video, audio; } Movie;
enum { MOVIE_FORMAT = AUDIO_S16LSB, STEREO_BYTES = 2 * sizeof(int16_t) };
#endif

static MovieResult stream_movie(SDL_AudioDeviceID device, Movie *movie, BYTE *frame)
{
    unsigned used = 0, frames = 0, sound_bytes = 0;
    bool video_done = false, audio_done = false;
    Uint64 start = 0, last_data = SDL_GetTicks64();
    for (;;) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT || (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE) ||
                (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_F4 && (event.key.keysym.mod & KMOD_ALT)))
                return QUIT;
            if (event.type == SDL_MOUSEBUTTONDOWN || (event.type == SDL_KEYDOWN && !event.key.repeat &&
                (event.key.keysym.sym == SDLK_ESCAPE || event.key.keysym.sym == SDLK_SPACE || event.key.keysym.sym == SDLK_RETURN)))
                return SKIP;
        }
        Uint64 now = SDL_GetTicks64();
        if (used == FRAME && now >= start + frames * FRAME_MS) {
            if (!present_movie(frame)) return FAILED_MOVIE;
            if (!frames) {
                start = SDL_GetTicks64();
                if (device) SDL_PauseAudioDevice(device, 0);
            }
            ++frames;
            used = 0;
        }
        if (video_done && audio_done) {
            if (!frames || used) return FAILED_MOVIE;
            if (now >= start + frames * FRAME_MS && (!device || !SDL_GetQueuedAudioSize(device))) {
                host_log("Intro: %u frames, %u stereo samples in %llu ms\n", frames, sound_bytes / STEREO_BYTES,
                         (unsigned long long)(now - start));
                return COMPLETE;
            }
        }
        if (now - last_data > 3000) return FAILED_MOVIE;
#ifdef REFRESH_LIBAV
        /* The original mux leads video with MP2 packets. Consume them up to
         * the next picture, then yield until that picture is due. */
        if (used || video_done) {
            SDL_Delay(2);
            continue;
        }
        int16_t pcm[4096];
        int n = av_movie_next(frame, pcm, sizeof pcm);
        if (n == -1) video_done = audio_done = true;
        else if (n < 0) return FAILED_MOVIE;
        else if (!n) used = FRAME;
        else {
            if (device && SDL_QueueAudio(device, pcm, n)) return FAILED_MOVIE;
            sound_bytes += n;
        }
        last_data = now;
#elif defined(_WIN32)
        /* Decode at most one picture ahead. Keep enough music queued for
         * a slow swap without decoding the whole clip before the first skip. */
        if (!video_done && !used) {
            plm_frame_t *picture = plm_decode_video(movie);
            if (!picture) video_done = true;
            else {
                if (picture->width != WIDTH || picture->height != HEIGHT) return FAILED_MOVIE;
                plm_frame_to_rgb(picture, frame, WIDTH * 3);
                used = FRAME;
                last_data = now;
            }
        }
        if (!audio_done && (video_done || sound_bytes / STEREO_BYTES < (frames + 4) * SAMPLES_PER_FRAME)) {
            plm_samples_t *samples = plm_decode_audio(movie);
            if (!samples) audio_done = true;
            else {
                unsigned bytes = samples->count * STEREO_BYTES;
                if (device && SDL_QueueAudio(device, samples->interleaved, bytes)) return FAILED_MOVIE;
                sound_bytes += bytes;
                last_data = now;
            }
        } else SDL_Delay(2);
#else
        /* A full frame waits for its presentation time. Keep draining audio
         * independently so interleaved MPEG packets cannot stall the muxer. */
        bool received = false;
        for (int i = 0; i < 2; ++i) {
            if (i ? audio_done : video_done || used == FRAME) continue;
            BYTE pcm[8192];
            ssize_t n = host_decoder_read(i ? movie->audio : movie->video, i ? pcm : frame + used,
                                          i ? sizeof pcm : FRAME - used);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n < 0) return FAILED_MOVIE;
            if (!n) {
                if (i) audio_done = true;
                else video_done = true;
                continue;
            }
            received = true;
            last_data = SDL_GetTicks64();
            if (!i) used += n;
            else {
                sound_bytes += n;
                if (device && SDL_QueueAudio(device, pcm, n)) return FAILED_MOVIE;
            }
        }
        if (!received) SDL_Delay(8);
#endif
    }
}

/* The main device is now visible, but the loading timer has not started.
 * Leave its render target (including fullscreen and RGB565) untouched. */
static void play_intro(void)
{
    const char *name = (const char *)0x55ada4;
    char path[HOST_MEDIA_PATH_CAP];
    if (!host_path(name, path, sizeof path, false)) {
        fprintf(stderr, "Intro: cannot open %s; continuing to loading screens.\n", name);
        return;
    }
    GLint target;
    GLuint texture, source;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &target);
    glPushAttrib(GL_TEXTURE_BIT | GL_COLOR_BUFFER_BIT | GL_SCISSOR_BIT);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, WIDTH, HEIGHT, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &source);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    BYTE *frame = malloc(FRAME);
    MovieResult result = FAILED_MOVIE;
    if (frame && glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        SDL_AudioSpec spec = {.freq=MOVIE_RATE, .format=MOVIE_FORMAT, .channels=2, .samples=1024};
        SDL_AudioDeviceID device = host_open_output(&spec, NULL, 0);
        if (!device) host_log("Intro: silent playback (%s)\n", host_detail(SDL_GetError()));
#ifdef REFRESH_LIBAV
        if (!av_movie_open(path)) {
            Movie *movie = NULL;
#elif defined(_WIN32)
        WCHAR wide[32768];
        FILE *file = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, ARRAYSIZE(wide))
            ? _wfopen(wide, L"rb") : NULL;
        Movie *movie = file ? plm_create_with_file(file, 1) : NULL;
        if (movie && plm_get_width(movie) == WIDTH && plm_get_height(movie) == HEIGHT &&
            plm_get_samplerate(movie) == spec.freq) {
#else
        char *args[] = {"ffmpeg", "-nostdin", "-loglevel", "error", "-threads", "1", "-protocol_whitelist", "file",
                        "-f", "mpeg", "-i", path, "-map", "0:v:0", "-vf", "fps=25,scale=320:240", "-pix_fmt", "rgb24",
                        "-threads", "1", "-f", "rawvideo", "pipe:1", "-map", "0:a:0", "-ac", "2", "-ar", "44100",
                        "-f", "s16le", "pipe:3", NULL};
        pid_t child;
        Movie pipes, *movie = &pipes;
        int error = host_decoder_start(args, &child, &movie->video, &movie->audio);
        if (error) fprintf(stderr, "Intro: cannot start ffmpeg: %s\n", strerror(error));
        else {
#endif
            host_log("Intro: %s in game window %u\n", name, SDL_GetWindowID(host_window));
            int cursor = SDL_ShowCursor(SDL_QUERY);
            SDL_ShowCursor(SDL_DISABLE);
            result = stream_movie(device, movie, frame);
            SDL_ShowCursor(cursor);
#ifdef REFRESH_LIBAV
            av_movie_close();
        }
#elif defined(_WIN32)
        }
        if (movie) plm_destroy(movie);
#else
            if (!host_decoder_finish(child, result == COMPLETE) && result == COMPLETE) result = FAILED_MOVIE;
            close(movie->video);
            close(movie->audio);
        }
#endif
        if (device) SDL_CloseAudioDevice(device);
    }
    free(frame);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glDeleteFramebuffers(1, &source);
    glDeleteTextures(1, &texture);
    glPopAttrib();
    if (result == FAILED_MOVIE) fprintf(stderr, "Intro unavailable; continuing to loading screens.\n");
    if (result == SKIP) host_log("Intro: skipped\n");
    if (result == QUIT) *(BYTE *)0x93442c = 1;
}

/* A fast machine can finish every asset callback inside the first 3 s.
 * Instead of spinning at 0x4b9b19, let the retail routine choose the next
 * localized splash and draw its own progress bar on the original deadline. */
static DWORD wait_for_loading(void)
{
    DWORD (*elapsed)(void) = (void *)0x4fd200;
    void (*draw)(int) = (void *)0x4fd300;
    void (*messages)(void) = (void *)0x4c7070;
    DWORD ms;
    while ((ms = elapsed()) < 11000) {
        messages();
        if (*(BYTE *)0x93442c) return 11000;
        if (ms >= 3000 && !*(BYTE *)0x98ad34 &&
            (!(*(BYTE *)0x98ad28 & 1) || ms - *(DWORD *)0x98ad30 >= 6000)) {
            draw(1);
            host_log("Startup: %s at %lu ms\n", *(BYTE *)0x98ad34 ? "loading" : "warning", ms);
        }
        SDL_Delay(SDL_min(16u, 11000u - ms));
    }
    host_log("Startup: loading complete at %lu ms\n", ms);
    return ms;
}

static void __attribute__((thiscall)) reset_scene_audio(void *audio)
{
    void (__attribute__((thiscall)) *reset)(void *) = (void *)0x4af140;
    reset(audio);

    /* The first mix (0x4aec00) can precede the map's distance pass
     * (0x450080). Zero means right next to the listener, not "unknown".
     * Invalidate all 52 block slots until the new scene locates them. */
    struct BlockSound { float x, y, z, distance; };
    struct BlockSound *blocks = (void *)0x685d68;
    for (unsigned i = 0; i < 52; ++i) blocks[i].distance = FLT_MAX;
}

void host_startup_bind(void)
{
    /* Skip the dedicated movie window. The second NoMovie check now
     * plays the intro instead of destroying that window, after ShowWindow. */
    *(BYTE *)0x4b966d = 0xeb; /* JNZ -> JMP to 0x4b9674 */
    host_bind_call(0x4b9702, (uintptr_t)play_intro);
    host_bind_call(0x4fd369, (uintptr_t)host_draw_splash);
    host_bind_call(0x4b9b19, (uintptr_t)wait_for_loading);
    host_bind_call(0x4b1886, (uintptr_t)reset_scene_audio);
}
#endif
