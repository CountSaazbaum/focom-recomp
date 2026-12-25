#pragma once

/* Owner thread only. No live voices, guest handles or PCM pointers are
 * shared. Keep at most 8 MiB of stopped, software-mixed sample storage. */
enum { MILES_SLOTS = 32, MILES_MAX_BYTES = 256 * 1024 };
typedef struct {
    IDirectSoundBuffer *buffer;
    uint32_t driver;
    DWORD size;
    WAVEFORMATEX format;
} MilesSlot;
static MilesSlot miles_idle[MILES_SLOTS];
static unsigned miles_next;

static void miles_drain(uint32_t driver) {
    for (unsigned i = 0; i < MILES_SLOTS; ++i) {
        MilesSlot *slot = &miles_idle[i];
        if (slot->buffer && slot->driver == driver) {
            IDirectSoundBuffer_Release(slot->buffer);
            slot->buffer = NULL;
        }
    }
}

static void miles_stop(miles_sample_t *sample) {
    IDirectSoundBuffer *buffer = sample->buffer;
    if (!buffer) return;
    sample->buffer = NULL;
    if (FAILED(IDirectSoundBuffer_Stop(buffer)) || !sample->buffer_size ||
        sample->buffer_size > MILES_MAX_BYTES) {
        IDirectSoundBuffer_Release(buffer);
        return;
    }
    unsigned index = miles_next;
    for (unsigned i = 0; i < MILES_SLOTS; ++i) {
        unsigned candidate = (miles_next + i) % MILES_SLOTS;
        if (!miles_idle[candidate].buffer) {
            index = candidate;
            break;
        }
    }
    MilesSlot *slot = &miles_idle[index];
    if (slot->buffer) IDirectSoundBuffer_Release(slot->buffer);
    *slot = (MilesSlot){buffer, sample->driver, sample->buffer_size, sample->format};
    miles_next = (index + 1) % MILES_SLOTS;
}

static HRESULT miles_acquire(miles_sample_t *sample, IDirectSound8 *device, DSBUFFERDESC *desc) {
    sample->reused = 0;
    sample->buffer_size = desc->dwBufferBytes;
    for (unsigned i = 0; i < MILES_SLOTS; ++i) {
        MilesSlot *slot = &miles_idle[i];
        if (!slot->buffer || slot->size != sample->buffer_size || slot->driver != sample->driver ||
            memcmp(&slot->format, &sample->format, sizeof slot->format)) continue;
        IDirectSoundBuffer *buffer = slot->buffer;
        slot->buffer = NULL;
        if (SUCCEEDED(IDirectSoundBuffer_SetCurrentPosition(buffer, 0))) {
            sample->buffer = buffer;
            sample->reused = 1;
            return DS_OK;
        }
        IDirectSoundBuffer_Release(buffer);
    }
    return IDirectSound8_CreateSoundBuffer(device, desc, &sample->buffer, NULL);
}
