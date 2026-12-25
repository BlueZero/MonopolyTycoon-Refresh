#ifndef TYCOON_SETTINGS_H
#define TYCOON_SETTINGS_H

#include <stddef.h>
#include <limits.h>

#define REFRESH_VERSION "v0.1.0-beta.3"
#if defined(_WIN64)
#define REFRESH_PLATFORM "Windows x86-64"
#elif defined(_WIN32)
#define REFRESH_PLATFORM "Windows WoW64 engine"
#elif defined(REFRESH_NATIVE) || defined(REFRESH_GUEST)
#define REFRESH_PLATFORM "Linux x86-64"
#else
#define REFRESH_PLATFORM "Linux i386"
#endif

typedef struct { int width, height, depth; } DisplayMode;
extern const DisplayMode display_modes[13];

typedef struct {
    int mode, texture, detail, no_music, software, mute;
    int no_movie, windowed, hardware_mixing, no_3d, fog, multitexture, halos;
    int clean_play;
    char audio[240];
} Settings;

/* Both processes lock the same directory. The player holds the descriptor
 * for its lifetime; the launcher closes it when the modal is dismissed. */
int settings_open(const char *game, char *directory, char *message, size_t size);
int settings_read(int dir, Settings *settings);
int settings_save(int dir, const Settings *settings);
int write_report(int dir, const char *temporary, const char *name, const char *text, size_t length);

#endif
