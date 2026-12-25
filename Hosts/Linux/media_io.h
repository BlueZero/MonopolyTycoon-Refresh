#ifndef REFRESH_MEDIA_IO_H
#define REFRESH_MEDIA_IO_H

#include <limits.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef _WIN32
/* host_path returns UTF-8, including paths outside the active ANSI codepage. */
#define HOST_MEDIA_PATH_CAP (32768 * 4)
#else
#define HOST_MEDIA_PATH_CAP PATH_MAX
#endif

#ifdef REFRESH_LIBAV
#include "av.h"
#elif defined(_WIN32)
typedef struct WinMusic WinMusic;
WinMusic *win_music_open(const char *path, int rate, bool repeat);
int win_music_read(WinMusic *music, float *out, int bytes);
void win_music_close(WinMusic *music);
#else
static inline ssize_t host_decoder_read(int fd, void *buffer, size_t size)
{
    return read(fd, buffer, size);
}
#endif

#endif
