#ifndef HOSTS_COMMON_AV_H
#define HOSTS_COMMON_AV_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SDL must already be initialized. Paths are UTF-8. Opens replace the current
 * stream and return zero on success, or a positive errno on failure. */
int av_music_open(const char *path, int rate, int repeat);
/* Nonblocking: returns stereo interleaved float bytes, zero while empty, or
 * -1 once finished and drained (also when closed). Only whole samples are read.
 * The caller must serialize music open/read/close, e.g. with its mixer lock. */
int av_music_read(float *out, int bytes);
void av_music_close(void);

/* Movie calls are synchronous and must be serialized by the caller. */
int av_movie_open(const char *path);
/* Returns 0 for a 320x240 RGB24 frame, positive stereo 44100 Hz int16 PCM
 * bytes, -1 for EOF, or -2 for failure. rgb has room for 320*240*3 bytes;
 * capacity is the size of pcm in bytes (at least one stereo sample). */
int av_movie_next(uint8_t *rgb, int16_t *pcm, int capacity);
void av_movie_close(void);

#ifdef __cplusplus
}
#endif

#endif
