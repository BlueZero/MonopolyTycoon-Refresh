#include "av.h"

#include <errno.h>
#include <string.h>

#include <SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#define MUSIC_QUEUE_FRAMES 16384
#define MUSIC_FRAME_BYTES (2 * (int)sizeof(float))
#define MOVIE_FRAME_BYTES (2 * (int)sizeof(int16_t))
#define MOVIE_WIDTH 320
#define MOVIE_HEIGHT 240
/* The supported codecs have much smaller frames. These also bound conversion
 * storage when a file has damaged parameters or an unreasonable sample rate. */
#define AUDIO_FRAME_LIMIT 32768
#define AUDIO_OUTPUT_LIMIT 262144

typedef struct {
    AVFormatContext *format;
    AVPacket *packet;
    int pending;
    int eof;
} Input;

typedef struct {
    AVCodecContext *context;
    AVFrame *frame;
    int stream;
    int flushed;
    int ended;
} Decoder;

typedef struct {
    SwrContext *context;
    AVChannelLayout layout;
    enum AVSampleFormat format;
    int rate;
    enum AVSampleFormat output_format;
    int output_rate;
    uint8_t *buffer;
    unsigned buffer_size;
    int bytes;
    int offset;
    int drained;
} Audio;

typedef struct {
    Input input;
    Decoder decoder;
    Audio audio;
    SDL_Thread *thread;
    SDL_sem *wake;
    SDL_atomic_t stop;
    SDL_atomic_t finished;
    SDL_atomic_t waiting;
    SDL_atomic_t read_pos;
    SDL_atomic_t write_pos;
    float *queue;
    int repeat;
} Music;

typedef struct {
    Input input;
    Decoder video;
    Decoder audio_decoder;
    Audio audio;
    SwsContext *scale;
    AVFrame *rgb;
    int active;
    int failed;
    int finished;
} Movie;

static Music *music;
static Movie *movie;

static int error_number(int error)
{
    if (error < 0 && error >= -4095)
        return -error;
    if (error == AVERROR_INVALIDDATA)
        return EINVAL;
    if (error == AVERROR_DECODER_NOT_FOUND ||
        error == AVERROR_DEMUXER_NOT_FOUND ||
        error == AVERROR_PROTOCOL_NOT_FOUND)
        return ENOSYS;
    return EIO;
}

static void input_close(Input *input)
{
    av_packet_free(&input->packet);
    avformat_close_input(&input->format);
}

static int music_interrupted(void *opaque)
{
    Music *state = opaque;
    return SDL_AtomicGet(&state->stop);
}

static int input_open(Input *input, const char *path, Music *state)
{
    AVDictionary *options = NULL;
    int result;

    /* Log only the host's errors. libav reports unredacted file names. */
    av_log_set_level(AV_LOG_QUIET);
    input->format = avformat_alloc_context();
    if (!input->format)
        return AVERROR(ENOMEM);
    if (state) {
        input->format->interrupt_callback.callback = music_interrupted;
        input->format->interrupt_callback.opaque = state;
    }
    input->format->probesize = 1024 * 1024;
    input->format->max_analyze_duration = 2 * AV_TIME_BASE;
    result = av_dict_set(&options, "protocol_whitelist", "file", 0);
    if (result >= 0)
        result = avformat_open_input(&input->format, path, av_find_input_format(state ? "asf" : "mpeg"), &options);
    av_dict_free(&options);
    if (result < 0)
        return result;
    result = avformat_find_stream_info(input->format, NULL);
    if (result < 0)
        return result;
    input->packet = av_packet_alloc();
    return input->packet ? 0 : AVERROR(ENOMEM);
}

static void decoder_close(Decoder *decoder)
{
    av_frame_free(&decoder->frame);
    avcodec_free_context(&decoder->context);
}

static int decoder_open(Decoder *decoder, AVFormatContext *format,
                        enum AVMediaType type, enum AVCodecID codec_id)
{
    const AVCodec *codec = NULL;
    AVStream *stream;
    int result;

    result = av_find_best_stream(format, type, -1, -1, &codec, 0);
    if (result < 0)
        return result;
    decoder->stream = result;
    stream = format->streams[decoder->stream];
    if (stream->codecpar->codec_id != codec_id)
        return AVERROR(EINVAL);
    decoder->context = avcodec_alloc_context3(codec);
    if (!decoder->context)
        return AVERROR(ENOMEM);
    result = avcodec_parameters_to_context(decoder->context, stream->codecpar);
    if (result < 0)
        return result;
    decoder->context->pkt_timebase = stream->time_base;
    decoder->context->thread_count = 1;
    decoder->context->thread_type = 0;
    result = avcodec_open2(decoder->context, codec, NULL);
    if (result < 0)
        return result;
    decoder->frame = av_frame_alloc();
    return decoder->frame ? 0 : AVERROR(ENOMEM);
}

static void discard_other_streams(Input *input, int first, int second)
{
    unsigned i;
    for (i = 0; i < input->format->nb_streams; ++i)
        if ((int)i != first && (int)i != second)
            input->format->streams[i]->discard = AVDISCARD_ALL;
}

static void audio_reset(Audio *audio)
{
    swr_free(&audio->context);
    av_channel_layout_uninit(&audio->layout);
    audio->bytes = 0;
    audio->offset = 0;
    audio->drained = 0;
}

static void audio_close(Audio *audio)
{
    audio_reset(audio);
    av_freep(&audio->buffer);
    audio->buffer_size = 0;
}

static int audio_configure(Audio *audio, enum AVSampleFormat format, int rate,
                           const AVChannelLayout *layout)
{
    const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    int result;

    if (rate <= 0 || rate > 384000 ||
        av_get_bytes_per_sample(format) <= 0 ||
        !av_channel_layout_check(layout) ||
        layout->nb_channels < 1 || layout->nb_channels > 2)
        return AVERROR_INVALIDDATA;
    if (audio->context) {
        if (audio->format != format || audio->rate != rate ||
            av_channel_layout_compare(&audio->layout, layout) != 0)
            return AVERROR_INVALIDDATA;
        return 0;
    }
    result = av_channel_layout_copy(&audio->layout, layout);
    if (result < 0)
        return result;
    result = swr_alloc_set_opts2(&audio->context, &stereo, audio->output_format,
                                 audio->output_rate, layout, format, rate,
                                 0, NULL);
    if (result < 0)
        return result;
    result = swr_init(audio->context);
    if (result < 0)
        return result;
    audio->format = format;
    audio->rate = rate;
    return 0;
}

static int audio_buffer(Audio *audio, int samples)
{
    int bytes;
    if (samples < 0 || samples > AUDIO_OUTPUT_LIMIT)
        return AVERROR_INVALIDDATA;
    if (samples == 0)
        samples = 1;
    bytes = av_samples_get_buffer_size(NULL, 2, samples,
                                      audio->output_format, 1);
    if (bytes < 0)
        return bytes;
    av_fast_malloc(&audio->buffer, &audio->buffer_size, (size_t)bytes);
    return audio->buffer ? samples : AVERROR(ENOMEM);
}

static int audio_convert(Audio *audio, const AVFrame *frame)
{
    uint8_t *output[1];
    int samples;
    int result;

    audio->bytes = 0;
    audio->offset = 0;
    if (frame->nb_samples < 0 || frame->nb_samples > AUDIO_FRAME_LIMIT)
        return AVERROR_INVALIDDATA;
    result = audio_configure(audio, (enum AVSampleFormat)frame->format,
                             frame->sample_rate, &frame->ch_layout);
    if (result < 0)
        return result;
    if (frame->nb_samples == 0)
        return 0;
    samples = swr_get_out_samples(audio->context, frame->nb_samples);
    samples = audio_buffer(audio, samples);
    if (samples < 0)
        return samples;
    output[0] = audio->buffer;
    result = swr_convert(audio->context, output, samples,
                          (const uint8_t **)frame->extended_data,
                          frame->nb_samples);
    if (result < 0)
        return result;
    audio->bytes = result * 2 * av_get_bytes_per_sample(audio->output_format);
    return 0;
}

/* Draining is done only at the end of a decoder, not between input frames. */
static int audio_drain(Audio *audio)
{
    uint8_t *output[1];
    int samples;
    int result;

    audio->bytes = 0;
    audio->offset = 0;
    if (!audio->context || audio->drained)
        return 0;
    samples = swr_get_out_samples(audio->context, 0);
    samples = audio_buffer(audio, samples);
    if (samples < 0)
        return samples;
    output[0] = audio->buffer;
    result = swr_convert(audio->context, output, samples, NULL, 0);
    if (result < 0)
        return result;
    audio->bytes = result * 2 * av_get_bytes_per_sample(audio->output_format);
    if (result == 0)
        audio->drained = 1;
    return 0;
}

/* Single producer/single consumer. SDL atomics publish samples before write_pos
 * and finish reading them before read_pos; neither side touches live samples
 * owned by the other. One unused frame distinguishes full from empty. */
static int music_enqueue(Music *state)
{
    const uint8_t *source = state->audio.buffer;
    int frames = state->audio.bytes / MUSIC_FRAME_BYTES;

    while (frames > 0) {
        int read_pos;
        int write_pos;
        int count;
        if (SDL_AtomicGet(&state->stop))
            return AVERROR_EXIT;
        write_pos = SDL_AtomicGet(&state->write_pos);
        read_pos = SDL_AtomicGet(&state->read_pos);
        count = (read_pos - write_pos - 1 + MUSIC_QUEUE_FRAMES) %
                MUSIC_QUEUE_FRAMES;
        if (count == 0) {
            SDL_AtomicSet(&state->waiting, 1);
            /* Close posts wake too. Rechecking after arming avoids losing a
             * consumer notification between the full check and the wait. */
            if (!SDL_AtomicGet(&state->stop) &&
                SDL_AtomicGet(&state->read_pos) == read_pos) {
                if (SDL_SemWait(state->wake) < 0) {
                    SDL_AtomicSet(&state->waiting, 0);
                    return AVERROR(EIO);
                }
            }
            SDL_AtomicSet(&state->waiting, 0);
            continue;
        }
        if (count > frames)
            count = frames;
        if (count > MUSIC_QUEUE_FRAMES - write_pos)
            count = MUSIC_QUEUE_FRAMES - write_pos;
        memcpy(state->queue + write_pos * 2, source,
               (size_t)count * MUSIC_FRAME_BYTES);
        SDL_AtomicSet(&state->write_pos,
                       (write_pos + count) % MUSIC_QUEUE_FRAMES);
        source += (size_t)count * MUSIC_FRAME_BYTES;
        frames -= count;
    }
    return 0;
}

/* Receive before sending, and retain every packet until send accepts it.
 * In particular, EOF cannot send the drain marker past a pending packet. */
static int music_frame(Music *state)
{
    Input *input = &state->input;
    Decoder *decoder = &state->decoder;
    int result;

    for (;;) {
        if (SDL_AtomicGet(&state->stop))
            return AVERROR_EXIT;
        result = avcodec_receive_frame(decoder->context, decoder->frame);
        if (result == 0)
            return 1;
        if (result == AVERROR_EOF) {
            decoder->ended = 1;
            return 0;
        }
        if (result != AVERROR(EAGAIN))
            return result;
        if (input->pending) {
            result = avcodec_send_packet(decoder->context, input->packet);
            if (result == 0) {
                av_packet_unref(input->packet);
                input->pending = 0;
            } else if (result != AVERROR(EAGAIN)) {
                return result;
            }
            continue;
        }
        if (input->eof) {
            if (decoder->flushed)
                return AVERROR_INVALIDDATA;
            result = avcodec_send_packet(decoder->context, NULL);
            if (result == 0) {
                decoder->flushed = 1;
            } else if (result == AVERROR_EOF) {
                decoder->ended = 1;
                return 0;
            } else if (result != AVERROR(EAGAIN)) {
                return result;
            }
            continue;
        }
        result = av_read_frame(input->format, input->packet);
        if (result == AVERROR_EOF) {
            input->eof = 1;
        } else if (result < 0) {
            return result;
        } else if (input->packet->stream_index == decoder->stream) {
            input->pending = 1;
        } else {
            av_packet_unref(input->packet);
        }
    }
}

static int music_restart(Music *state)
{
    Input *input = &state->input;
    Decoder *decoder = &state->decoder;
    AVStream *stream = input->format->streams[decoder->stream];
    int64_t start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
    int result = av_seek_frame(input->format, decoder->stream, start,
                               AVSEEK_FLAG_BACKWARD);
    if (result < 0)
        return result;
    avcodec_flush_buffers(decoder->context);
    av_packet_unref(input->packet);
    av_frame_unref(decoder->frame);
    input->pending = 0;
    input->eof = 0;
    decoder->flushed = 0;
    decoder->ended = 0;
    audio_reset(&state->audio);
    return 0;
}

static int SDLCALL music_worker(void *opaque)
{
    Music *state = opaque;
    int produced = 0;
    int result;

    while (!SDL_AtomicGet(&state->stop)) {
        result = music_frame(state);
        if (result < 0)
            break;
        if (result > 0) {
            result = audio_convert(&state->audio, state->decoder.frame);
            av_frame_unref(state->decoder.frame);
            if (result < 0)
                break;
            if (state->audio.bytes > 0)
                produced = 1;
            if (music_enqueue(state) < 0)
                break;
            continue;
        }
        do {
            result = audio_drain(&state->audio);
            if (result < 0)
                break;
            if (state->audio.bytes > 0)
                produced = 1;
            result = music_enqueue(state);
        } while (result >= 0 && state->audio.bytes > 0);
        if (result < 0 || !state->repeat || !produced ||
            SDL_AtomicGet(&state->stop))
            break;
        if (music_restart(state) < 0)
            break;
        produced = 0;
    }
    SDL_AtomicSet(&state->finished, 1);
    return 0;
}

static void music_destroy(Music *state)
{
    if (!state)
        return;
    if (state->thread) {
        SDL_AtomicSet(&state->stop, 1);
        SDL_SemPost(state->wake);
        SDL_WaitThread(state->thread, NULL);
    }
    if (state->wake)
        SDL_DestroySemaphore(state->wake);
    audio_close(&state->audio);
    decoder_close(&state->decoder);
    input_close(&state->input);
    av_free(state->queue);
    av_free(state);
}

int av_music_open(const char *path, int rate, int repeat)
{
    Music *state = NULL;
    int result = AVERROR(EINVAL);

    av_music_close();
    if (!path || !path[0] || rate <= 0)
        goto done;
    state = av_mallocz(sizeof(*state));
    if (!state) {
        result = AVERROR(ENOMEM);
        goto done;
    }
    state->repeat = repeat != 0;
    state->audio.output_format = AV_SAMPLE_FMT_FLT;
    state->audio.output_rate = rate;
    result = input_open(&state->input, path, state);
    if (result < 0)
        goto done;
    result = decoder_open(&state->decoder, state->input.format,
                           AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_WMAV2);
    if (result < 0)
        goto done;
    result = audio_configure(&state->audio, state->decoder.context->sample_fmt,
                              state->decoder.context->sample_rate,
                              &state->decoder.context->ch_layout);
    if (result < 0)
        goto done;
    discard_other_streams(&state->input, state->decoder.stream, -1);
    state->queue = av_malloc((size_t)MUSIC_QUEUE_FRAMES * MUSIC_FRAME_BYTES);
    state->wake = SDL_CreateSemaphore(0);
    if (!state->queue || !state->wake) {
        result = AVERROR(ENOMEM);
        goto done;
    }
    state->thread = SDL_CreateThread(music_worker, "av-music", state);
    if (!state->thread) {
        result = AVERROR(EIO);
        goto done;
    }
    music = state;
    state = NULL;
    result = 0;

done:
    music_destroy(state);
    return result < 0 ? error_number(result) : 0;
}

int av_music_read(float *out, int bytes)
{
    Music *state;
    int read_pos;
    int write_pos;
    int done;
    int count;
    int first;
    int result;

    if (bytes < 0 || (bytes > 0 && !out))
        return -1;
    bytes /= MUSIC_FRAME_BYTES;
    if (bytes == 0)
        return 0;
    state = music;
    if (!state)
        return -1;
    read_pos = SDL_AtomicGet(&state->read_pos);
    /* finished is acquired before write_pos so EOF cannot hide a final write
     * which raced an earlier empty-queue observation. */
    done = SDL_AtomicGet(&state->finished);
    write_pos = SDL_AtomicGet(&state->write_pos);
    count = (write_pos - read_pos + MUSIC_QUEUE_FRAMES) % MUSIC_QUEUE_FRAMES;
    if (count > bytes)
        count = bytes;
    first = count;
    if (first > MUSIC_QUEUE_FRAMES - read_pos)
        first = MUSIC_QUEUE_FRAMES - read_pos;
    if (count > 0) {
        memcpy(out, state->queue + read_pos * 2,
               (size_t)first * MUSIC_FRAME_BYTES);
        if (count > first)
            memcpy((uint8_t *)out + (size_t)first * MUSIC_FRAME_BYTES,
                   state->queue, (size_t)(count - first) * MUSIC_FRAME_BYTES);
        SDL_AtomicSet(&state->read_pos,
                       (read_pos + count) % MUSIC_QUEUE_FRAMES);
        if (SDL_AtomicCAS(&state->waiting, 1, 0))
            SDL_SemPost(state->wake);
    }
    result = count > 0 ? count * MUSIC_FRAME_BYTES : done ? -1 : 0;
    return result;
}

void av_music_close(void)
{
    Music *state = music;
    music = NULL;
    music_destroy(state);
}

static void movie_destroy(Movie *state)
{
    if (!state)
        return;
    sws_free_context(&state->scale);
    av_frame_free(&state->rgb);
    audio_close(&state->audio);
    decoder_close(&state->video);
    decoder_close(&state->audio_decoder);
    input_close(&state->input);
    av_free(state);
}

void av_movie_close(void)
{
    Movie *state = movie;
    movie = NULL;
    movie_destroy(state);
}

int av_movie_open(const char *path)
{
    Movie *state;
    int result = AVERROR(EINVAL);

    av_movie_close();
    if (!path || !path[0])
        return EINVAL;
    state = av_mallocz(sizeof(*state));
    if (!state)
        return ENOMEM;
    state->active = -1;
    state->audio.output_format = AV_SAMPLE_FMT_S16;
    state->audio.output_rate = 44100;
    result = input_open(&state->input, path, NULL);
    if (result < 0)
        goto fail;
    result = decoder_open(&state->video, state->input.format,
                           AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_MPEG1VIDEO);
    if (result < 0)
        goto fail;
    if (state->video.context->width != MOVIE_WIDTH ||
        state->video.context->height != MOVIE_HEIGHT) {
        result = AVERROR(EINVAL);
        goto fail;
    }
    result = decoder_open(&state->audio_decoder, state->input.format,
                           AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_MP2);
    if (result < 0)
        goto fail;
    result = audio_configure(&state->audio,
                              state->audio_decoder.context->sample_fmt,
                              state->audio_decoder.context->sample_rate,
                              &state->audio_decoder.context->ch_layout);
    if (result < 0)
        goto fail;
    discard_other_streams(&state->input, state->video.stream,
                           state->audio_decoder.stream);
    state->scale = sws_alloc_context();
    state->rgb = av_frame_alloc();
    if (!state->scale || !state->rgb) {
        result = AVERROR(ENOMEM);
        goto fail;
    }
    state->scale->threads = 1;
    state->scale->scaler = SWS_SCALE_BILINEAR;
    state->rgb->format = AV_PIX_FMT_RGB24;
    state->rgb->width = MOVIE_WIDTH;
    state->rgb->height = MOVIE_HEIGHT;
    state->rgb->colorspace = AVCOL_SPC_RGB;
    state->rgb->color_range = AVCOL_RANGE_JPEG;
    movie = state;
    return 0;

fail:
    movie_destroy(state);
    return error_number(result);
}

static int movie_rgb(Movie *state, uint8_t *rgb)
{
    const AVFrame *source = state->video.frame;
    AVFrame *output = state->rgb;
    if (source->width != MOVIE_WIDTH || source->height != MOVIE_HEIGHT)
        return AVERROR_INVALIDDATA;
    output->data[0] = rgb;
    output->linesize[0] = MOVIE_WIDTH * 3;
    output->color_primaries = source->color_primaries;
    output->color_trc = source->color_trc;
    output->sample_aspect_ratio = source->sample_aspect_ratio;
    return sws_scale_frame(state->scale, output, source);
}

int av_movie_next(uint8_t *rgb, int16_t *pcm, int capacity)
{
    Movie *state = movie;
    Input *input;
    Decoder *decoder;
    int target;
    int result;

    if (!state || state->failed || !rgb || !pcm || capacity < MOVIE_FRAME_BYTES)
        return -2;
    if (state->finished)
        return -1;
    capacity -= capacity % MOVIE_FRAME_BYTES;
    input = &state->input;

    for (;;) {
        if (state->audio.offset < state->audio.bytes) {
            result = state->audio.bytes - state->audio.offset;
            if (result > capacity)
                result = capacity;
            memcpy(pcm, state->audio.buffer + state->audio.offset,
                   (size_t)result);
            state->audio.offset += result;
            return result;
        }
        if (state->active >= 0) {
            decoder = state->active == 0 ? &state->video : &state->audio_decoder;
            result = avcodec_receive_frame(decoder->context, decoder->frame);
            if (result == 0) {
                if (state->active == 0) {
                    result = movie_rgb(state, rgb);
                    av_frame_unref(decoder->frame);
                    if (result < 0)
                        goto fail;
                    return 0;
                }
                result = audio_convert(&state->audio, decoder->frame);
                av_frame_unref(decoder->frame);
                if (result < 0)
                    goto fail;
                continue;
            }
            if (result == AVERROR_EOF) {
                decoder->ended = 1;
            } else if (result != AVERROR(EAGAIN) || decoder->flushed) {
                goto fail;
            }
            state->active = -1;
            continue;
        }
        if (input->pending) {
            target = input->packet->stream_index == state->video.stream ? 0 : 1;
            decoder = target == 0 ? &state->video : &state->audio_decoder;
            result = avcodec_send_packet(decoder->context, input->packet);
            if (result == 0) {
                av_packet_unref(input->packet);
                input->pending = 0;
            } else if (result != AVERROR(EAGAIN)) {
                goto fail;
            }
            state->active = target;
            continue;
        }
        if (input->eof) {
            if (state->video.ended && state->audio_decoder.ended) {
                result = audio_drain(&state->audio);
                if (result < 0)
                    goto fail;
                if (state->audio.bytes > 0)
                    continue;
                state->finished = 1;
                return -1;
            }
            target = state->video.ended ? 1 : 0;
            decoder = target == 0 ? &state->video : &state->audio_decoder;
            result = avcodec_send_packet(decoder->context, NULL);
            if (result == 0) {
                decoder->flushed = 1;
            } else if (result == AVERROR_EOF) {
                decoder->ended = 1;
                continue;
            } else if (result != AVERROR(EAGAIN)) {
                goto fail;
            }
            state->active = target;
            continue;
        }
        result = av_read_frame(input->format, input->packet);
        if (result == AVERROR_EOF) {
            input->eof = 1;
        } else if (result < 0) {
            goto fail;
        } else if (input->packet->stream_index == state->video.stream ||
                   input->packet->stream_index == state->audio_decoder.stream) {
            input->pending = 1;
        } else {
            av_packet_unref(input->packet);
        }
    }

fail:
    state->failed = 1;
    return -2;
}
