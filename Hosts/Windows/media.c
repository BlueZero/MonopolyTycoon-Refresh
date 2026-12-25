#include "host.h"
#include "media_io.h"
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdatomic.h>
#include <stdio.h>

/* One producer owns COM and the source reader. The SDL callback only takes
 * available stereo frames; it never waits for disk, codecs or resampling. */
enum { BLOCKS = 8, BLOCK_BYTES = 2048 * 2 * sizeof(float) };
struct WinMusic {
    SDL_Thread *thread;
    SDL_AudioStream *pcm;
    SDL_sem *space, *ready;
    BYTE blocks[BLOCKS][BLOCK_BYTES];
    int length[BLOCKS];
    unsigned producer, consumer;
    int offset;
    bool repeat;
    atomic_bool stop, done;
    WCHAR path[];
};

static HRESULT select_pcm(IMFSourceReader *reader)
{
    IMFMediaType *type = NULL;
    HRESULT hr = MFCreateMediaType(&type);
    if (FAILED(hr)) return hr;
    hr = IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, type);
    IMFMediaType_Release(type);
    if (FAILED(hr)) return hr;

    /* All ten build-543 WMA tracks are 44.1 kHz stereo. Check the actual
     * negotiated format before feeding signed samples into SDL. */
    hr = IMFSourceReader_GetCurrentMediaType(reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM, &type);
    if (FAILED(hr)) return hr;
    UINT32 channels, rate, bits;
    hr = IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_NUM_CHANNELS, &channels);
    if (SUCCEEDED(hr)) hr = IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    if (SUCCEEDED(hr)) hr = IMFMediaType_GetUINT32(type, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
    IMFMediaType_Release(type);
    if (SUCCEEDED(hr) && (channels != 2 || rate != 44100 || bits != 16)) return MF_E_INVALIDMEDIATYPE;
    return hr;
}

/* Each block belongs to exactly one side of the queue. Only the producer
 * can block, and a stop wakes it even if the game paused a full queue. */
static HRESULT publish(WinMusic *music, bool flush)
{
    if (flush && SDL_AudioStreamFlush(music->pcm)) return E_FAIL;
    while (SDL_AudioStreamAvailable(music->pcm) >= (flush ? 1 : BLOCK_BYTES)) {
        if (SDL_SemWait(music->space)) return E_FAIL;
        if (atomic_load(&music->stop)) break;
        unsigned slot = music->producer;
        int n = SDL_AudioStreamGet(music->pcm, music->blocks[slot], BLOCK_BYTES);
        if (n <= 0) return E_FAIL;
        music->length[slot] = n;
        music->producer = (slot + 1) % BLOCKS;
        SDL_SemPost(music->ready);
    }
    return S_OK;
}

static HRESULT enqueue(WinMusic *music, IMFSample *sample)
{
    IMFMediaBuffer *buffer = NULL;
    HRESULT hr = IMFSample_ConvertToContiguousBuffer(sample, &buffer);
    if (FAILED(hr)) return hr;
    BYTE *data;
    DWORD length;
    hr = IMFMediaBuffer_Lock(buffer, &data, NULL, &length);
    if (SUCCEEDED(hr)) {
        if (SDL_AudioStreamPut(music->pcm, data, length)) hr = E_FAIL;
        IMFMediaBuffer_Unlock(buffer);
    }
    IMFMediaBuffer_Release(buffer);
    return FAILED(hr) ? hr : publish(music, false);
}

static HRESULT decode_track(WinMusic *music)
{
    IMFSourceReader *reader = NULL;
    HRESULT hr = MFCreateSourceReaderFromURL(music->path, NULL, &reader);
    if (FAILED(hr)) return hr;
    hr = select_pcm(reader);
    bool received = false;
    while (SUCCEEDED(hr) && !atomic_load(&music->stop)) {
        IMFSample *sample = NULL;
        DWORD flags = 0;
        hr = IMFSourceReader_ReadSample(reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, NULL, &sample);
        if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) hr = MF_E_INVALIDMEDIATYPE;
        if (sample) {
            if (SUCCEEDED(hr)) hr = enqueue(music, sample);
            IMFSample_Release(sample);
            received = true;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    IMFSourceReader_Release(reader);
    return SUCCEEDED(hr) && !received ? MF_E_INVALID_FILE_FORMAT : hr;
}

static int SDLCALL decode_music(void *context)
{
    WinMusic *music = context;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (SUCCEEDED(hr)) {
            /* Reopen on loop rather than relying on approximate ASF seeks.
             * Leave the tail queued so the mixer can play across the seam. */
            do hr = decode_track(music);
            while (SUCCEEDED(hr) && music->repeat && !atomic_load(&music->stop));
            MFShutdown();
        }
        CoUninitialize();
    }
    if (SUCCEEDED(hr) && !atomic_load(&music->stop)) hr = publish(music, true);
    if (FAILED(hr) && !atomic_load(&music->stop))
        fprintf(stderr, "Music: Windows Media Foundation failed (0x%08lx)\n", (unsigned long)hr);
    atomic_store(&music->done, true);
    return 0;
}

void win_music_close(WinMusic *music)
{
    if (music->thread) {
        atomic_store(&music->stop, true);
        SDL_SemPost(music->space);
        SDL_WaitThread(music->thread, NULL);
    }
    if (music->pcm) SDL_FreeAudioStream(music->pcm);
    if (music->space) SDL_DestroySemaphore(music->space);
    if (music->ready) SDL_DestroySemaphore(music->ready);
    free(music);
}

WinMusic *win_music_open(const char *path, int rate, bool repeat)
{
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!length) return NULL;
    WinMusic *music = calloc(1, sizeof(*music) + length * sizeof(WCHAR));
    if (!music) return NULL;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, music->path, length);
    music->repeat = repeat;
    music->pcm = SDL_NewAudioStream(AUDIO_S16LSB, 2, 44100, AUDIO_F32SYS, 2, rate);
    music->space = SDL_CreateSemaphore(BLOCKS);
    music->ready = SDL_CreateSemaphore(0);
    if (music->pcm && music->ready && music->space)
        music->thread = SDL_CreateThread(decode_music, "WMA decoder", music);
    if (music->thread) return music;
    win_music_close(music);
    return NULL;
}

int win_music_read(WinMusic *music, float *out, int bytes)
{
    int written = 0;
    while (written < bytes) {
        if (!music->offset) {
            bool done = atomic_load(&music->done);
            if (SDL_SemTryWait(music->ready)) return !written && done ? -1 : written;
        }
        unsigned slot = music->consumer;
        int n = SDL_min(bytes - written, music->length[slot] - music->offset);
        memcpy((BYTE *)out + written, music->blocks[slot] + music->offset, n);
        written += n;
        music->offset += n;
        if (music->offset == music->length[slot]) {
            music->offset = 0;
            music->consumer = (slot + 1) % BLOCKS;
            SDL_SemPost(music->space);
        }
    }
    return written;
}
