// On Windows, include windows.h first so its headers are processed before stb_vorbis
// defines single-letter macros (L, C, R) that conflict with winnt.h struct field names.
#ifdef _WIN32
#include <windows.h>
#endif

// Include stb_vorbis BEFORE miniaudio so that STB_VORBIS_INCLUDE_STB_VORBIS_H is defined,
// which enables miniaudio's built-in OGG Vorbis decoding support.
#include "stb_vorbis.c"

#define MA_NO_FLAC
#define MA_NO_MP3
#define MINIAUDIO_IMPLEMENTATION
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include "miniaudio.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

// You may be wondering wtf is this:
// The web version tries to load audio from onaudioprocess, that onaudioprocess tries reading files from OSPF
// Because the onaudioprocess is not JSPI-aware, the entire game CRASHES AND BURNS
// So instead of doing that, we just load everything up front
#ifdef __EMSCRIPTEN__
#define BS_SOUND_FLAG_STREAM 0
#define BS_SOUND_FLAG_ASYNC  0
#else
#define BS_SOUND_FLAG_STREAM MA_SOUND_FLAG_STREAM
#define BS_SOUND_FLAG_ASYNC  MA_SOUND_FLAG_ASYNC
#endif

#define MA_OUTPUT_CHANNELS 2
#define MA_NULL_DEVICE_SAMPLE_RATE 48000
// miniaudio treats a zero processing size as caller-shape dependent. Pin the
// same nominal 10ms quantum requested for realtime devices so null-device
// mixing is well-defined and repeatable.
#define MA_NULL_DEVICE_PERIOD_FRAMES 480

#include "ma_audio_system.h"
#include "fmod/fmod.h"
#include "data_win.h"
#include "utils.h"

#include "stdio_compat.h"
#include <stdlib.h>
#include "string_compat.h"
#include "stb_ds.h"

// ===[ Helpers ]===

static SoundInstance* findFreeSlot(MaAudioSystem* ma) {
    // First pass: find an inactive slot
    repeat(MAX_SOUND_INSTANCES, i) {
        if (!ma->instances[i].active) {
            return &ma->instances[i];
        }
    }

    // Second pass: evict the lowest-priority ended sound
    SoundInstance* best = nullptr;
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (!inst->pendingStart && ma_sound_at_end(&inst->maSound)) {
            if (best == nullptr || best->priority > inst->priority) {
                best = inst;
            }
        }
    }

    if (best != nullptr) {
        ma_sound_uninit(&best->maSound);
        if (best->ownsDecoder) {
            ma_decoder_uninit(&best->decoder);
        }
        best->active = false;
    }

    return best;
}

static bool isValidSoundInstanceId(int32_t instanceId) {
    return AUDIO_STREAM_INDEX_BASE > instanceId && instanceId >= SOUND_INSTANCE_ID_BASE;
}

static SoundInstance* findInstanceById(MaAudioSystem* ma, int32_t instanceId) {
    for (int32_t i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundInstance* inst = &ma->instances[i];
        if (inst->active && inst->instanceId == instanceId)
            return inst;
    }
    return nullptr;
}

static bool isInstancePlaying(const SoundInstance* inst) {
    // scheduled starts count as playing before their audio-clock deadline
    return inst->pendingStart || ma_node_get_state(&inst->maSound) == ma_node_state_started;
}

static void startInstance(SoundInstance* inst) {
    if (isInstancePlaying(inst)) return;
    if (inst->soundIndex >= AUDIO_STREAM_INDEX_BASE)
        inst->pendingStart = true;
    else
        ma_sound_start(&inst->maSound);
}

// Helper: resolve external audio file path from Sound entry
static char* resolveExternalPath(MaAudioSystem* ma, Sound* sound) {
    const char* file = sound->file;
    if (file == nullptr || file[0] == '\0') return nullptr;

    // If the filename has no extension, append ".ogg"
    bool hasExtension = (strchr(file, '.') != nullptr);

    char filename[512];
    if (hasExtension) {
        snprintf(filename, sizeof(filename), "%s", file);
    } else {
        snprintf(filename, sizeof(filename), "%s.ogg", file);
    }

    return ma->fileSystem->vtable->resolvePath(ma->fileSystem, filename);
}

// ===[ Vtable Implementations ]===

static void maInit(AudioSystem* audio, DataWin* dataWin, FileSystem* fileSystem) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    arrput(ma->base.audioGroups, dataWin);
    ma->fileSystem = fileSystem;

    ma_engine_config config = ma_engine_config_init();
    if (ma->noDevice) {
        config.noDevice = MA_TRUE;
        config.channels = MA_OUTPUT_CHANNELS;
        config.sampleRate = MA_NULL_DEVICE_SAMPLE_RATE;
        config.periodSizeInFrames = MA_NULL_DEVICE_PERIOD_FRAMES;
    } else {
        ma_device_config deviceConfig = ma_device_config_init(ma_device_type_playback);
        deviceConfig.playback.format   = ma_format_f32;
        deviceConfig.playback.channels = MA_OUTPUT_CHANNELS;
        deviceConfig.periods           = 3;
        deviceConfig.periodSizeInMilliseconds = 10;
        deviceConfig.dataCallback = ma_engine_data_callback_internal;
        deviceConfig.pUserData    = &ma->engine;
        ma_result deviceResult = ma_device_init(NULL, &deviceConfig, &ma->device);
        if (deviceResult != MA_SUCCESS) {
            logError("Audio: Failed to initialize playback device (error %d)\n", deviceResult);
            return;
        }
        config.pDevice = &ma->device;
    }

    ma_result result = ma_engine_init(&config, &ma->engine);
    if (result != MA_SUCCESS) {
        logError("Audio: Failed to initialize miniaudio engine (error %d)\n", result);
        if (!ma->noDevice)
            ma_device_uninit(&ma->device);
        return;
    }

    memset(ma->instances, 0, sizeof(ma->instances));
    ma->nextInstanceCounter = 0;

    repeat(MAX_LISTENERS, i) {
        ma_sound_group_init(&ma->engine, 0, NULL, &ma->listenerGroups[i]);
        ma_sound_group_set_spatialization_enabled(&ma->listenerGroups[i], MA_FALSE);
        ma_sound_group_set_volume(&ma->listenerGroups[i], 1.0f);
        ma->listenerGains[i] = 1.0f;
    }

    logInfo("Audio: miniaudio engine initialized%s\n", ma->noDevice ? " (null device)" : "");
}

static void maDestroy(AudioSystem* audio) {
    Fmod_audioDestroy(audio);
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    free(audio->groupGains);

    repeat(MAX_LISTENERS, i) {
        ma_sound_group_uninit(&ma->listenerGroups[i]);
    }

    // Uninit all active sound instances
    repeat(MAX_SOUND_INSTANCES, i) {
        if (ma->instances[i].active) {
            ma_sound_uninit(&ma->instances[i].maSound);
            if (ma->instances[i].ownsDecoder) {
                ma_decoder_uninit(&ma->instances[i].decoder);
            }
            ma->instances[i].active = false;
        }
    }

    // Free stream entries
    repeat(MAX_AUDIO_STREAMS, i) {
        if (ma->streams[i].active) {
            free(ma->streams[i].filePath);
        }
    }

    // Free loaded audio groups. The main data.win is owned by the caller, so skip index 0.
    if (arrlen(ma->base.audioGroups) > 1) {
        for (int32_t i = 1; i < (int32_t) arrlen(ma->base.audioGroups); i++) {
            if (ma->base.audioGroups[i] != nullptr) DataWin_free(ma->base.audioGroups[i]);
        }
    }
    arrfree(ma->base.audioGroups);
    arrfree(ma->audioGroupLoadAttempted);

    if (!ma->noDevice)
        ma_device_uninit(&ma->device);
    ma_engine_uninit(&ma->engine);
    free(ma->noDevicePcmBuffer);
    free(ma);
}

static bool maEnsureNoDevicePcmBuffer(MaAudioSystem* ma, ma_uint64 frames) {
    if (frames <= ma->noDevicePcmBufferFrames) return true;
    if ((ma_uint64) frames > (ma_uint64) (MA_SIZE_MAX / (MA_OUTPUT_CHANNELS * sizeof(float)))) {
        logWarn("Audio: null-device pump request too large (%llu frames)\n", (unsigned long long) frames);
        return false;
    }
    ma->noDevicePcmBuffer = (float*) safeRealloc(
        ma->noDevicePcmBuffer, (size_t) frames * MA_OUTPUT_CHANNELS * sizeof(float));
    ma->noDevicePcmBufferFrames = frames;
    return true;
}

// Pull exactly the frames that elapsed simulation time represents. With no
// realtime device there is no other reader, so this synchronous read is what
// advances decoder cursors, fades, and scheduled-start times. The fractional
// accumulator keeps long-run sample counts exact for frame times that do not
// land on a whole PCM-frame boundary.
static void maPumpNoDevice(MaAudioSystem* ma, float deltaTime) {
    if (!ma->noDevice || !isfinite(deltaTime) || deltaTime <= 0.0f) return;

    double exactFrames = ma->noDeviceFractionalFrames +
        (double) deltaTime * (double) MA_NULL_DEVICE_SAMPLE_RATE;
    if (exactFrames >= (double) MA_UINT64_MAX) {
        logWarn("Audio: null-device pump overflow; dropping fractional time\n");
        ma->noDeviceFractionalFrames = 0.0;
        return;
    }

    ma_uint64 framesToPump = (ma_uint64) exactFrames;
    ma->noDeviceFractionalFrames = exactFrames - (double) framesToPump;
    if (framesToPump == 0) return;
    if (!maEnsureNoDevicePcmBuffer(ma, framesToPump)) {
        ma->noDeviceFractionalFrames += (double) framesToPump;
        return;
    }

    ma_uint64 framesRead = 0;
    ma_result result = ma_engine_read_pcm_frames(
        &ma->engine, ma->noDevicePcmBuffer, framesToPump, &framesRead);
    if (result != MA_SUCCESS) {
        logWarn("Audio: null-device pump failed (error %d)\n", result);
    }
    ma->noDevicePumpedFrames += framesRead;
    if (framesRead < framesToPump) {
        ma->noDeviceFractionalFrames += (double) (framesToPump - framesRead);
    }
}

static void maUpdate(AudioSystem* audio, float deltaTime) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    bool groupChanged = AudioSystem_updateGroupGains(audio, deltaTime);

    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (!inst->active) continue;

        // Handle gain fading (for cases where we do manual fading)
        bool soundFading = inst->fadeTimeRemaining > 0.0f;
        if (soundFading) {
            inst->fadeTimeRemaining -= deltaTime;
            if (0.0f >= inst->fadeTimeRemaining) {
                inst->fadeTimeRemaining = 0.0f;
                inst->currentGain = inst->targetGain;
            } else {
                float t = 1.0f - (inst->fadeTimeRemaining / inst->fadeTotalTime);
                inst->currentGain = inst->startGain + (inst->targetGain - inst->startGain) * t;
            }
        }
        if (soundFading || groupChanged)
            ma_sound_set_volume(&inst->maSound, inst->currentGain * AudioSystem_soundGroupGain(audio, inst->soundIndex));

        // Clean up ended non-looping sounds (ma_sound_at_end avoids reaping still-loading async sounds)
        if (!inst->pendingStart && ma_sound_at_end(&inst->maSound) && !ma_sound_is_looping(&inst->maSound)) {
            ma_sound_uninit(&inst->maSound);
            if (inst->ownsDecoder) {
                ma_decoder_uninit(&inst->decoder);
            }
            inst->active = false;
        }
    }

    // load all streams first, then give this frame's starts the same mixer timestamp
    ma_uint64 startTime = ma_engine_get_time_in_pcm_frames(&ma->engine) + ma_engine_get_sample_rate(&ma->engine) / 100;
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (!inst->active || !inst->pendingStart) continue;
        ma_sound_set_start_time_in_pcm_frames(&inst->maSound, startTime);
        ma_sound_start(&inst->maSound);
        inst->pendingStart = false;
    }

    maPumpNoDevice(ma, deltaTime);
}

// Validate the parts of voice creation that are source/data dependent without
// allocating a mixer voice. Restore fast-forward must preserve the real load
// contract: corrupted/missing audio still returns -1 even while positive ids
// for valid sounds are suppressed.
static bool maValidateSuppressedSoundSource(MaAudioSystem* ma, bool isStream, const Sound* sound, const char* streamPath) {
    ma_decoder decoder;
    ma_decoder_config decoderConfig = ma_decoder_config_init_default();
    ma_result result;

    if (isStream) {
        if (streamPath == nullptr || streamPath[0] == '\0') return false;
        result = ma_decoder_init_file(streamPath, &decoderConfig, &decoder);
        if (result != MA_SUCCESS) return false;
        ma_decoder_uninit(&decoder);
        return true;
    }
    if (sound == nullptr) return false;

    bool isRegular = (sound->flags & AUDIO_ENTRY_FLAG_REGULAR) == AUDIO_ENTRY_FLAG_REGULAR;
    bool isEmbedded = (sound->flags & AUDIO_ENTRY_FLAG_IS_EMBEDDED) != 0;
    bool isCompressed = (sound->flags & AUDIO_ENTRY_FLAG_IS_COMPRESSED) != 0;
    bool inAudo = !isRegular || isEmbedded || isCompressed;
    if (inAudo) {
        if (sound->audioGroup < 0 || sound->audioGroup >= (int32_t) arrlen(ma->base.audioGroups) ||
            ma->base.audioGroups[sound->audioGroup] == nullptr) return false;
        DataWin* audioGroup = ma->base.audioGroups[sound->audioGroup];
        if (0 > sound->audioFile || (uint32_t) sound->audioFile >= audioGroup->audo.count) return false;
        DataWin_loadAudoIfNeeded(audioGroup, (uint32_t) sound->audioFile);
        AudioEntry* entry = &audioGroup->audo.entries[sound->audioFile];
        result = ma_decoder_init_memory(entry->data, entry->dataSize, &decoderConfig, &decoder);
        if (result != MA_SUCCESS) return false;
        ma_decoder_uninit(&decoder);
        return true;
    }

    char* path = resolveExternalPath(ma, (Sound*) sound);
    if (path == nullptr) return false;
    result = ma_decoder_init_file(path, &decoderConfig, &decoder);
    free(path);
    if (result != MA_SUCCESS) return false;
    ma_decoder_uninit(&decoder);
    return true;
}

static int32_t maPlaySound(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    // Check if this is a stream index (created by audio_create_stream)
    bool isStream = (soundIndex >= AUDIO_STREAM_INDEX_BASE);
    Sound* sound = nullptr;
    char* streamPath = nullptr;
    float streamPitch = 1.0f;
    float streamGain = 1.0f;

    if (isStream) {
        int32_t streamSlot = soundIndex - AUDIO_STREAM_INDEX_BASE;
        if (0 > streamSlot || streamSlot >= MAX_AUDIO_STREAMS || !ma->streams[streamSlot].active) {
            logWarn("Audio: Invalid stream index %d\n", soundIndex);
            return -1;
        }
        AudioStreamEntry* stream = &ma->streams[streamSlot];
        streamPath = stream->filePath;
        streamPitch = stream->initialPitch;
        streamGain = stream->initialGain;
    } else {
        DataWin* dw = ma->base.audioGroups[0]; // Audio Group 0 should always be data.win
        if (0 > soundIndex || (uint32_t) soundIndex >= dw->sond.count) {
            logWarn("Audio: Invalid sound index %d\n", soundIndex);
            return -1;
        }
        sound = &dw->sond.sounds[soundIndex];
    }

    if (ma->voiceAllocationSuppressed) {
        // Positive suppressed ids are a validation-equivalent contract, not an
        // unconditional fast-forward shortcut. Perform the same source-index,
        // path-resolution, and decoder validation as the real branch while
        // consuming no persistent decoder or mixer slot.
        if (!maValidateSuppressedSoundSource(ma, isStream, sound, streamPath)) return -1;
        // Preserve the backend's externally visible id sequence exactly (the
        // real allocation path advances nextInstanceCounter twice).
        int32_t instanceId = SOUND_INSTANCE_ID_BASE + ma->nextInstanceCounter++;
        ma->nextInstanceCounter++;
        return instanceId;
    }

    SoundInstance* slot = findFreeSlot(ma);
    if (slot == nullptr) {
        logWarn("Audio: No free sound slots for sound %d\n", soundIndex);
        return -1;
    }

    ma_result result;

    if (isStream) {
        // Stream audio: load from file path stored in stream entry. Streaming
        // pages are refilled by resource-manager job threads, so hermetic
        // noDevice mode deliberately pays the upfront whole-file load cost
        // instead; all later decode work then stays on the synchronous pump.
        ma_sound_flags soundFlags = BS_SOUND_FLAG_STREAM;
        if (ma->noDevice) soundFlags &= ~(MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_ASYNC);
        result = ma_sound_init_from_file(&ma->engine, streamPath, soundFlags, &ma->listenerGroups[0], nullptr, &slot->maSound);
        if (result != MA_SUCCESS) {
            logWarn("Audio: Failed to load stream file '%s' (error %d)\n", streamPath, result);
            return -1;
        }
        slot->ownsDecoder = false;
    } else {
        bool isRegular = (sound->flags & AUDIO_ENTRY_FLAG_REGULAR) == AUDIO_ENTRY_FLAG_REGULAR;
        bool isEmbedded = (sound->flags & AUDIO_ENTRY_FLAG_IS_EMBEDDED) != 0;
        bool isCompressed = (sound->flags & AUDIO_ENTRY_FLAG_IS_COMPRESSED) != 0;
        bool inAudo = !isRegular || isEmbedded || isCompressed;

        if (inAudo) {
            // Embedded audio: decode from AUDO chunk memory. Sparse group holes
            // are intentional (index-addressed idempotent loading), so the
            // group table slot itself must be validated before touching audo:
            // playing a sound whose group was never loaded is a named-warning
            // refusal, never a NULL dereference.
            if (sound->audioGroup < 0 || sound->audioGroup >= (int32_t) arrlen(ma->base.audioGroups) ||
                ma->base.audioGroups[sound->audioGroup] == nullptr) {
                logWarn("Audio: Cannot play sound '%s': audio group %d is not loaded\n", sound->name, sound->audioGroup);
                return -1;
            }
            if (0 > sound->audioFile || (uint32_t) sound->audioFile >= ma->base.audioGroups[sound->audioGroup]->audo.count) {
                logWarn("Audio: Invalid audio file index %d for sound '%s'\n", sound->audioFile, sound->name);
                return -1;
            }

            DataWin* audioGroup = ma->base.audioGroups[sound->audioGroup];
            DataWin_loadAudoIfNeeded(audioGroup, (uint32_t)sound->audioFile);
            AudioEntry* entry = &audioGroup->audo.entries[sound->audioFile];

            ma_decoder_config decoderConfig = ma_decoder_config_init_default();
            result = ma_decoder_init_memory(entry->data, entry->dataSize, &decoderConfig, &slot->decoder);
            if (result != MA_SUCCESS) {
                logWarn("Audio: Failed to init decoder for '%s' (error %d)\n", sound->name, result);
                return -1;
            }
            slot->ownsDecoder = true;

            result = ma_sound_init_from_data_source(&ma->engine, &slot->decoder, 0, &ma->listenerGroups[0], &slot->maSound);
            if (result != MA_SUCCESS) {
                logWarn("Audio: Failed to init sound from decoder for '%s' (error %d)\n", sound->name, result);
                ma_decoder_uninit(&slot->decoder);
                return -1;
            }
        } else {
            // External audio: load from file
            char* path = resolveExternalPath(ma, sound);
            if (path == nullptr) {
                logWarn("Audio: Could not resolve path for sound '%s'\n", sound->name);
                return -1;
            }

            ma_sound_flags soundFlags = BS_SOUND_FLAG_ASYNC;
            if (ma->noDevice) soundFlags &= ~(MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_ASYNC);
            result = ma_sound_init_from_file(&ma->engine, path, soundFlags, &ma->listenerGroups[0], nullptr, &slot->maSound);
            if (result != MA_SUCCESS) {
                logWarn("Audio: Failed to load file for '%s' at '%s' (error %d)\n", sound->name, path, result);
                free(path);
                return -1;
            }
            free(path);
            slot->ownsDecoder = false;
        }
    }

    // Apply properties
    ma_sound_set_spatialization_enabled(&slot->maSound, MA_FALSE);
    float volume = isStream ? streamGain : sound->volume;
    float pitch = isStream ? streamPitch : sound->pitch;
    ma_sound_set_volume(&slot->maSound, volume * AudioSystem_soundGroupGain(audio, soundIndex));
    if (pitch != 1.0f) {
        ma_sound_set_pitch(&slot->maSound, pitch);
    }
    ma_sound_set_looping(&slot->maSound, loop);

    // Set up instance tracking
    slot->active = true;
    slot->pendingStart = isStream;
    slot->soundIndex = soundIndex;
    slot->instanceId = SOUND_INSTANCE_ID_BASE + ma->nextInstanceCounter++;
    slot->currentGain = volume;
    slot->targetGain = volume;
    slot->fadeTimeRemaining = 0.0f;
    slot->fadeTotalTime = 0.0f;
    slot->startGain = volume;
    slot->priority = priority;
    // Slot reuse must never inherit a prior voice's latched GML pause: a
    // paused-then-stopped voice leaves gmlPaused set in its inactive slot, and
    // reusing that slot for a new or restored playing voice would corrupt it
    // into a paused voice on the next capture.
    slot->gmlPaused = false;

    // Track unique IDs for disambiguation
    ma->nextInstanceCounter++;

    if (!isStream && !ma->enginePaused) ma_sound_start(&slot->maSound);

    return slot->instanceId;
}

static int32_t maPlayEncoded(AudioSystem* audio, const uint8_t* data, size_t bytes, bool loop) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (!data || !bytes || !ma_engine_get_sample_rate(&ma->engine)) return -1;
    if (ma->voiceAllocationSuppressed) {
        ma_decoder validationDecoder;
        ma_decoder_config validationConfig = ma_decoder_config_init_default();
        if (ma_decoder_init_memory(data, bytes, &validationConfig, &validationDecoder) != MA_SUCCESS) return -1;
        ma_decoder_uninit(&validationDecoder);
        int32_t instanceId = SOUND_INSTANCE_ID_BASE + ma->nextInstanceCounter++;
        return instanceId;
    }
    SoundInstance* slot = findFreeSlot(ma);
    ma_decoder_config config = ma_decoder_config_init_default();
    if (!slot || ma_decoder_init_memory(data, bytes, &config, &slot->decoder) != MA_SUCCESS) return -1;
    if (ma_sound_init_from_data_source(&ma->engine, &slot->decoder, 0, &ma->listenerGroups[0], &slot->maSound) != MA_SUCCESS) {
        ma_decoder_uninit(&slot->decoder);
        return -1;
    }
    slot->ownsDecoder = true;
    slot->active = true;
    slot->pendingStart = false;
    slot->soundIndex = -1;
    slot->instanceId = SOUND_INSTANCE_ID_BASE + ma->nextInstanceCounter++;
    slot->currentGain = slot->targetGain = slot->startGain = 1;
    slot->fadeTimeRemaining = slot->fadeTotalTime = 0;
    slot->priority = 0;
    // See maPlaySound: reused slots must not inherit a latched GML pause.
    slot->gmlPaused = false;
    ma_sound_set_spatialization_enabled(&slot->maSound, MA_FALSE);
    ma_sound_set_looping(&slot->maSound, loop);
    if (ma_sound_start(&slot->maSound) != MA_SUCCESS) {
        ma_sound_uninit(&slot->maSound);
        ma_decoder_uninit(&slot->decoder);
        slot->active = false;
        return -1;
    }
    return slot->instanceId;
}

static void maSetSoundSpatial(AudioSystem* audio, int32_t instanceId, float x, float y, float z, float vx, float vy, float vz, float ref, float max, float factor) {
    SoundInstance* inst = findInstanceById((MaAudioSystem*)audio, instanceId);
    if (inst == nullptr) return;
    ma_sound_set_position(&inst->maSound, x, y, z);
    ma_sound_set_velocity(&inst->maSound, vx, vy, vz);
    ma_sound_set_attenuation_model(&inst->maSound, ma_attenuation_model_inverse);
    ma_sound_set_min_distance(&inst->maSound, ref > 0 ? ref : 0.0001f);
    ma_sound_set_max_distance(&inst->maSound, max > 0 ? max : 0.0001f);
    ma_sound_set_rolloff(&inst->maSound, factor);
    ma_sound_set_spatialization_enabled(&inst->maSound, MA_TRUE);
}

static void maSetListenerPosition(AudioSystem* audio, float x, float y, float z) {
    audio->listenerX = x;
    audio->listenerY = y;
    audio->listenerZ = z;
    ma_engine_listener_set_position(&((MaAudioSystem*)audio)->engine, 0, x, y, z);
}

static void maStopSound(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (isValidSoundInstanceId(soundOrInstance)) {
        // Stop specific instance
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) {
            ma_sound_stop(&inst->maSound);
            ma_sound_uninit(&inst->maSound);
            if (inst->ownsDecoder) {
                ma_decoder_uninit(&inst->decoder);
            }
            inst->active = false;
        }
    } else {
        // Stop all instances of this sound resource
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                ma_sound_stop(&inst->maSound);
                ma_sound_uninit(&inst->maSound);
                if (inst->ownsDecoder) {
                    ma_decoder_uninit(&inst->decoder);
                }
                inst->active = false;
            }
        }
    }
}

static void maStopAll(AudioSystem* audio) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        // encoded voices have separate control ownership.
        if (inst->active && inst->soundIndex >= 0) {
            ma_sound_stop(&inst->maSound);
            ma_sound_uninit(&inst->maSound);
            if (inst->ownsDecoder) {
                ma_decoder_uninit(&inst->decoder);
            }
            inst->active = false;
        }
    }
}

static bool maIsPlaying(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        return inst != nullptr && isInstancePlaying(inst);
    } else {
        // Check if any instance of this sound resource is playing
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance && isInstancePlaying(inst)) {
                return true;
            }
        }
        return false;
    }
}

static void maPauseSound(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) {
            inst->gmlPaused = true;
            inst->pendingStart = false;
            ma_sound_stop(&inst->maSound);
        }
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                inst->gmlPaused = true;
                inst->pendingStart = false;
                ma_sound_stop(&inst->maSound);
            }
        }
    }
}

static void maResumeSound(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) {
            inst->gmlPaused = false;
            if (!ma->enginePaused) startInstance(inst);
        }
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                inst->gmlPaused = false;
                if (!ma->enginePaused) startInstance(inst);
            }
        }
    }
}

static void maPauseAll(AudioSystem* audio) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (inst->active && inst->soundIndex >= 0) {
            inst->gmlPaused = true;
            inst->pendingStart = false;
            ma_sound_stop(&inst->maSound);
        }
    }
}

static void maResumeAll(AudioSystem* audio) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (inst->active && inst->soundIndex >= 0) {
            inst->gmlPaused = false;
            if (!ma->enginePaused) startInstance(inst);
        }
    }
}

static void maSetEnginePaused(AudioSystem* audio, bool paused) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (ma->enginePaused == paused) return;
    ma->enginePaused = paused;
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (!inst->active || inst->soundIndex < 0) continue;
        if (paused || inst->gmlPaused) {
            inst->pendingStart = false;
            ma_sound_stop(&inst->maSound);
        } else {
            startInstance(inst);
        }
    }
}

static void maSuspend(AudioSystem* audio) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (ma->noDevice) return;
    ma_device* device = ma_engine_get_device(&ma->engine);
    if (device != nullptr) ma_device_stop(device);
}

static void maResume(AudioSystem* audio) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (ma->noDevice) return;
    ma_device* device = ma_engine_get_device(&ma->engine);
    if (device != nullptr) ma_device_start(device);
}

static void maSetSoundGain(AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (soundOrInstance >= AUDIO_STREAM_INDEX_BASE) {
        int32_t streamSlot = soundOrInstance - AUDIO_STREAM_INDEX_BASE;

        AudioStreamEntry* stream = &ma->streams[streamSlot];

        if (stream != nullptr) {
            stream->initialGain = gain;
        }

        // We want it to "fallthrough" to the check below so that any playing instances are updated
    }

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) {
            if (timeMs == 0) {
                inst->currentGain = gain;
                inst->targetGain = gain;
                inst->fadeTimeRemaining = 0.0f;
                ma_sound_set_volume(&inst->maSound, gain * AudioSystem_soundGroupGain(audio, inst->soundIndex));
            } else {
                inst->startGain = inst->currentGain;
                inst->targetGain = gain;
                inst->fadeTotalTime = (float) timeMs / 1000.0f;
                inst->fadeTimeRemaining = inst->fadeTotalTime;
            }
        }
    } else {
        // Before GameMaker 2024.11+, you could NOT change the audio of a streamed OGG file because it went through a path that did NOT support
        // setting the gain of the audio
        //
        // Here's a fun fact for you: https://x.com/MrPowerGamerBR/status/2066291262970356037
        //
        // Thanks YoYo!!!
        if (AUDIO_STREAM_INDEX_BASE > soundOrInstance || DataWin_isVersionAtLeast(audio->dw, 2024, 11, 0, 0)) {
            repeat(MAX_SOUND_INSTANCES, i) {
                SoundInstance* inst = &ma->instances[i];
                if (inst->active && inst->soundIndex == soundOrInstance) {
                    if (timeMs == 0) {
                        inst->currentGain = gain;
                        inst->targetGain = gain;
                        inst->fadeTimeRemaining = 0.0f;
                        ma_sound_set_volume(&inst->maSound, gain * AudioSystem_soundGroupGain(audio, inst->soundIndex));
                    } else {
                        inst->startGain = inst->currentGain;
                        inst->targetGain = gain;
                        inst->fadeTotalTime = (float) timeMs / 1000.0f;
                        inst->fadeTimeRemaining = inst->fadeTotalTime;
                    }
                }
            }
        }
    }
}

static float maGetSoundGain(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (soundOrInstance >= AUDIO_STREAM_INDEX_BASE) {
        int32_t streamSlot = soundOrInstance - AUDIO_STREAM_INDEX_BASE;

        AudioStreamEntry* stream = &ma->streams[streamSlot];

        if (stream != nullptr) {
            return stream->initialGain;
        }

        // We want it to "fallthrough" to the check below so that any playing instances are retrieved
    }

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) return inst->currentGain;
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                return inst->currentGain;
            }
        }
    }
    return 0.0f;
}

static void maSetSoundPitch(AudioSystem* audio, int32_t soundOrInstance, float pitch) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (soundOrInstance >= AUDIO_STREAM_INDEX_BASE) {
        int32_t streamSlot = soundOrInstance - AUDIO_STREAM_INDEX_BASE;

        AudioStreamEntry* stream = &ma->streams[streamSlot];

        if (stream != nullptr) {
            stream->initialPitch = pitch;
        }

        // We want it to "fallthrough" to the check below so that any playing instances are updated
    }

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) {
            ma_sound_set_pitch(&inst->maSound, pitch);
        }
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                ma_sound_set_pitch(&inst->maSound, pitch);
            }
        }
    }
}

static float maGetSoundPitch(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (soundOrInstance >= AUDIO_STREAM_INDEX_BASE) {
        int32_t streamSlot = soundOrInstance - AUDIO_STREAM_INDEX_BASE;

        AudioStreamEntry* stream = &ma->streams[streamSlot];

        if (stream != nullptr) {
            return stream->initialPitch;
        }

        // We want it to "fallthrough" to the check below so that any playing instances are retrieved
    }

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) return ma_sound_get_pitch(&inst->maSound);
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                return ma_sound_get_pitch(&inst->maSound);
            }
        }
    }
    return 1.0f;
}

static float maGetStreamLength(MaAudioSystem* ma, int32_t streamIndex);

static float maSoundTrackPosition(MaAudioSystem* ma, SoundInstance* inst) {
    if (ma_sound_is_looping(&inst->maSound)) {
        ma_uint64 cursorFrames;
        ma_uint64 lengthFrames;
        ma_uint32 sampleRate;
        if (ma_sound_get_cursor_in_pcm_frames(&inst->maSound, &cursorFrames) == MA_SUCCESS &&
            ma_sound_get_data_format(&inst->maSound, nullptr, nullptr, &sampleRate, nullptr, 0) == MA_SUCCESS &&
            sampleRate > 0) {
            if (ma_sound_get_length_in_pcm_frames(&inst->maSound, &lengthFrames) == MA_SUCCESS && lengthFrames > 0)
                return (float) (cursorFrames % lengthFrames) / (float) sampleRate;
            if (inst->soundIndex >= AUDIO_STREAM_INDEX_BASE) {
                ma_uint64 totalFrames = (ma_uint64) (maGetStreamLength(ma, inst->soundIndex) * sampleRate);
                if (totalFrames > 0)
                    return (float) (cursorFrames % totalFrames) / (float) sampleRate;
            }
        }
    }

    float cursor;
    if (ma_sound_get_cursor_in_seconds(&inst->maSound, &cursor) == MA_SUCCESS) return cursor;
    return 0.0f;
}

static float maGetTrackPosition(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) return maSoundTrackPosition(ma, inst);
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance)
                return maSoundTrackPosition(ma, inst);
        }
    }
    return 0.0f;
}

static void maSeekInstance(SoundInstance* inst, float positionSeconds) {
    ma_uint32 sampleRate;
    if (ma_sound_get_data_format(&inst->maSound, nullptr, nullptr, &sampleRate, nullptr, 0) != MA_SUCCESS || sampleRate == 0) return;
    // Round to the nearest frame rather than truncating: positions read back
    // from the engine are exact frames/sampleRate rationals, and the float32
    // round trip through seconds can land a hair below the original frame
    // (0.04f * 48000 == 1919.9999...). Truncation would restore every such
    // voice one frame early, so semantic restore could never be byte-exact.
    double frame = (double) positionSeconds * sampleRate + 0.5;
    if (frame < (double) UINT64_MAX) ma_sound_seek_to_pcm_frame(&inst->maSound, (ma_uint64) frame);
}

static void maSetTrackPosition(AudioSystem* audio, int32_t soundOrInstance, float positionSeconds) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (!isfinite(positionSeconds) || positionSeconds < 0) return;

    if (isValidSoundInstanceId(soundOrInstance)) {
        SoundInstance* inst = findInstanceById(ma, soundOrInstance);
        if (inst != nullptr) {
            maSeekInstance(inst, positionSeconds);
        }
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                maSeekInstance(inst, positionSeconds);
            }
        }
    }
}

static float maGetStreamLength(MaAudioSystem* ma, int32_t streamIndex) {
    int32_t slotIndex = streamIndex - AUDIO_STREAM_INDEX_BASE;
    if (slotIndex < 0 || slotIndex >= MAX_AUDIO_STREAMS || !ma->streams[slotIndex].active)
        return 0.0f;

    AudioStreamEntry* stream = &ma->streams[slotIndex];
    if (stream->lengthSeconds >= 0.0f) return stream->lengthSeconds;

    stream->lengthSeconds = 0.0f;
    ma_decoder decoder;
    ma_decoder_config config = ma_decoder_config_init_default();
    if (ma_decoder_init_file(stream->filePath, &config, &decoder) == MA_SUCCESS) {
        ma_uint64 frames = 0;
        if (ma_decoder_get_length_in_pcm_frames(&decoder, &frames) == MA_SUCCESS && decoder.outputSampleRate > 0)
            stream->lengthSeconds = (float) frames / (float) decoder.outputSampleRate;
        ma_decoder_uninit(&decoder);
    }
    return stream->lengthSeconds;
}

static float maGetSoundLength(AudioSystem* audio, int32_t soundOrInstance) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    if (soundOrInstance >= AUDIO_STREAM_INDEX_BASE)
        return maGetStreamLength(ma, soundOrInstance);

    SoundInstance* match = nullptr;
    if (isValidSoundInstanceId(soundOrInstance)) {
        match = findInstanceById(ma, soundOrInstance);
    } else {
        repeat(MAX_SOUND_INSTANCES, i) {
            SoundInstance* inst = &ma->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                match = inst;
                break;
            }
        }
    }
    if (match != nullptr) {
        if (match->soundIndex >= AUDIO_STREAM_INDEX_BASE)
            return maGetStreamLength(ma, match->soundIndex);
        float seconds = 0.0f;
        if (ma_sound_get_length_in_seconds(&match->maSound, &seconds) != MA_SUCCESS) return 0.0f;
        return seconds;
    }

    // No active instance: GMS audio_sound_length(soundIndex) must still return the asset's duration.
    if (soundOrInstance >= SOUND_INSTANCE_ID_BASE)
        return 0.0f;

    DataWin* dw = ma->base.audioGroups[0];
    if (dw == nullptr || 0 > soundOrInstance || (uint32_t) soundOrInstance >= dw->sond.count)
        return 0.0f;

    Sound* sound = &dw->sond.sounds[soundOrInstance];

    bool isRegular = (sound->flags & AUDIO_ENTRY_FLAG_REGULAR) == AUDIO_ENTRY_FLAG_REGULAR;
    bool isEmbedded = (sound->flags & AUDIO_ENTRY_FLAG_IS_EMBEDDED) != 0;
    bool isCompressed = (sound->flags & AUDIO_ENTRY_FLAG_IS_COMPRESSED) != 0;
    bool inAudo = !isRegular || isEmbedded || isCompressed;
    ma_decoder decoder;
    ma_result decResult;
    if (inAudo) {
        if (0 > sound->audioFile || (uint32_t) sound->audioFile >= ma->base.audioGroups[sound->audioGroup]->audo.count) return 0.0f;
        DataWin* audioGroup = ma->base.audioGroups[sound->audioGroup];
        DataWin_loadAudoIfNeeded(audioGroup, (uint32_t)sound->audioFile);
        AudioEntry* entry = &audioGroup->audo.entries[sound->audioFile];
        ma_decoder_config decoderConfig = ma_decoder_config_init_default();
        decResult = ma_decoder_init_memory(entry->data, entry->dataSize, &decoderConfig, &decoder);
    } else {
        char* path = resolveExternalPath(ma, sound);
        if (path == nullptr) return 0.0f;
        ma_decoder_config decoderConfig = ma_decoder_config_init_default();
        decResult = ma_decoder_init_file(path, &decoderConfig, &decoder);
        free(path);
    }
    if (decResult != MA_SUCCESS) return 0.0f;

    ma_uint64 frames = 0;
    float seconds = 0.0f;
    if (ma_decoder_get_length_in_pcm_frames(&decoder, &frames) == MA_SUCCESS) {
        ma_uint32 sampleRate = decoder.outputSampleRate;
        if (sampleRate > 0) seconds = (float) frames / (float) sampleRate;
    }
    ma_decoder_uninit(&decoder);
    return seconds;
}

static void maSetMasterGain(AudioSystem* audio, float gain) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    ma_engine_set_volume(&ma->engine, gain);
}

static void maSetMasterGainForListener(AudioSystem* audio, float gain, int32_t id) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (id < 0 || id >= MAX_LISTENERS) return;
    ma->listenerGains[id] = gain;
    ma_sound_group_set_volume(&ma->listenerGroups[id], gain);
}

static void maSetChannelCount(MAYBE_UNUSED AudioSystem* audio, MAYBE_UNUSED int32_t count) {
    // miniaudio handles channel management internally, this is a no-op
}

static void maSetGroupGain(AudioSystem* audio, int32_t groupIndex, float gain, uint32_t timeMs) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    AudioSystem_setGroupGain(audio, groupIndex, gain, timeMs);
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (inst->active && AudioSystem_soundGroup(audio, inst->soundIndex) == groupIndex)
            ma_sound_set_volume(&inst->maSound, inst->currentGain * AudioSystem_soundGroupGain(audio, inst->soundIndex));
    }
}

static void maGroupLoad(AudioSystem* audio, int32_t groupIndex) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (groupIndex <= 0) return;
    if (audio->dw == nullptr || audio->dw->agrp.count <= (uint32_t) groupIndex ||
        audio->dw->agrp.audioGroups == nullptr) {
        logWarn("Audio: Wanted to load Audio Group %d, but Audio Group %d does not exist in the AGPR!\n", groupIndex, groupIndex);
        return;
    }
    // Index-addressed and idempotent: sparse groups must never shift indices,
    // and restore preloading must never duplicate a loaded group's DataWin.
    if ((int32_t)arrlen(ma->audioGroupLoadAttempted) <= groupIndex) {
        ptrdiff_t oldLen = arrlen(ma->audioGroupLoadAttempted);
        arrsetlen(ma->audioGroupLoadAttempted, groupIndex + 1);
        for (ptrdiff_t i = oldLen; i < arrlen(ma->audioGroupLoadAttempted); i++) ma->audioGroupLoadAttempted[i] = false;
    }
    if ((int32_t)arrlen(ma->base.audioGroups) <= groupIndex) {
        ptrdiff_t oldLen = arrlen(ma->base.audioGroups);
        arrsetlen(ma->base.audioGroups, groupIndex + 1);
        for (ptrdiff_t i = oldLen; i < arrlen(ma->base.audioGroups); i++) ma->base.audioGroups[i] = nullptr;
    }
    if (ma->audioGroupLoadAttempted[groupIndex]) return;
    ma->audioGroupLoadAttempted[groupIndex] = true;

    AudioGroup* audioGroupEntry = &audio->dw->agrp.audioGroups[groupIndex];
    char* buf;
    if (audioGroupEntry->path == nullptr) {
        int sz = snprintf(nullptr, 0, "audiogroup%d.dat", groupIndex);
        buf = (char *)safeMalloc(sz + 1);
        snprintf(buf, sz + 1, "audiogroup%d.dat", groupIndex);
    } else {
        size_t length = strlen(audioGroupEntry->path);
        buf = (char *)safeMalloc(length + 1);
        memcpy(buf, audioGroupEntry->path, length);
        buf[length] = '\0';
    }
    FileSystem* fileSystem = ma->fileSystem;
    if (!fileSystem->vtable->fileExists(fileSystem, buf)) {
        logWarn("Audio: Wanted to load Audio Group %d, but Audio Group %d does not exist in the file system!\n", groupIndex, groupIndex);
        free(buf);
        ma->base.audioGroups[groupIndex] = (DataWin *)safeCalloc(1, sizeof(DataWin));
        return;
    }
    DataWinParserOptions options = {0};
    options.parseAudo = true;
    options.lazyLoadAudio = audio->dw->lazyLoadAudio;
    if (audio->dw->mappedFile) options.loadType = DATAWINLOADTYPE_MAP_FILE;
    char* resolvedGroupPath = fileSystem->vtable->resolvePath(fileSystem, buf);
    if (resolvedGroupPath == nullptr) {
        logWarn("Audio: path resolution refused audio group file '%s'\n", buf);
        free(buf);
        ma->base.audioGroups[groupIndex] = (DataWin *)safeCalloc(1, sizeof(DataWin));
        return;
    }
    // resolvedGroupPath ownership transfers into the parser.
    ma->base.audioGroups[groupIndex] = DataWin_parse(resolvedGroupPath, options);
    free(buf);
}

static bool maGroupIsLoaded(MAYBE_UNUSED AudioSystem* audio, MAYBE_UNUSED int32_t groupIndex) {
    if (groupIndex == 0) return true;
    MaAudioSystem* ma = (MaAudioSystem*)audio;
    return groupIndex >= 0 && groupIndex < (int32_t)arrlen(ma->audioGroupLoadAttempted) &&
        ma->audioGroupLoadAttempted[groupIndex];
}

// Restore-validation predicate, deliberately stricter than groupIsLoaded. The
// public predicate keeps GameMaker-visible attempted-semantics: it reports
// true once a load was attempted, even when the file was missing (which
// materializes an empty shell object) or the parse failed outright (which
// leaves a NULL slot). Semantic restore must never treat either degenerate
// outcome as a usable group: usable means the table slot holds a real parsed
// DataWin. (An empty-but-parseable group file is indistinguishable from a
// missing-file shell at this layer; restore prevalidation therefore ALSO
// checks that required audio entries exist in the staged parse.)
static bool maGroupIsUsable(AudioSystem* audio, int32_t groupIndex) {
    if (groupIndex < 0) return false;
    MaAudioSystem* ma = (MaAudioSystem*)audio;
    if (groupIndex >= (int32_t)arrlen(ma->base.audioGroups)) return false;
    if (groupIndex == 0) return ma->base.audioGroups[0] != nullptr;
    if (groupIndex >= (int32_t)arrlen(ma->audioGroupLoadAttempted) ||
        !ma->audioGroupLoadAttempted[groupIndex]) return false;
    return ma->base.audioGroups[groupIndex] != nullptr;
}

// Decode-before-commit group parse. This intentionally mirrors maGroupLoad's
// path resolution and parser options exactly (keep both in sync), but returns
// the parsed object to the caller instead of installing it: semantic restore
// prevalidation must prove required groups decode before memory commit without
// mutating the live continuation. Every failure (missing AGPR entry, missing
// file, refused path resolution, parse failure) returns NULL with the precise
// backend log warning; unlike maGroupLoad no empty shell is ever manufactured
// here because prevalidation needs the truth, not the GML-visible fallback.
static DataWin* maParseGroupDetached(AudioSystem* audio, int32_t groupIndex) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (groupIndex <= 0) return nullptr;
    if (audio->dw == nullptr || audio->dw->agrp.count <= (uint32_t) groupIndex ||
        audio->dw->agrp.audioGroups == nullptr) {
        logWarn("Audio: Wanted to parse Audio Group %d for restore, but Audio Group %d does not exist in the AGPR!\n", groupIndex, groupIndex);
        return nullptr;
    }
    AudioGroup* audioGroupEntry = &audio->dw->agrp.audioGroups[groupIndex];
    char* buf;
    if (audioGroupEntry->path == nullptr) {
        int sz = snprintf(nullptr, 0, "audiogroup%d.dat", groupIndex);
        buf = (char *)safeMalloc(sz + 1);
        snprintf(buf, sz + 1, "audiogroup%d.dat", groupIndex);
    } else {
        size_t length = strlen(audioGroupEntry->path);
        buf = (char *)safeMalloc(length + 1);
        memcpy(buf, audioGroupEntry->path, length);
        buf[length] = '\0';
    }
    FileSystem* fileSystem = ma->fileSystem;
    if (!fileSystem->vtable->fileExists(fileSystem, buf)) {
        logWarn("Audio: Wanted to parse Audio Group %d for restore, but Audio Group %d does not exist in the file system!\n", groupIndex, groupIndex);
        free(buf);
        return nullptr;
    }
    DataWinParserOptions options = {0};
    options.parseAudo = true;
    options.lazyLoadAudio = audio->dw->lazyLoadAudio;
    if (audio->dw->mappedFile) options.loadType = DATAWINLOADTYPE_MAP_FILE;
    char* resolvedGroupPath = fileSystem->vtable->resolvePath(fileSystem, buf);
    free(buf);
    if (resolvedGroupPath == nullptr) {
        logWarn("Audio: path resolution refused audio group file for restore of group %d\n", groupIndex);
        return nullptr;
    }
    // resolvedGroupPath ownership transfers into the parser.
    return DataWin_parse(resolvedGroupPath, options);
}

// Atomic prevalidated-group install. The sparse arrays grow index-addressed
// exactly like maGroupLoad so group indices never shift; any prior object
// (a missing-file shell or a superseded parse) is freed before the transfer.
// Index 0 is the donor data.win itself and is never installable.
static void maInstallPreparedGroup(AudioSystem* audio, int32_t groupIndex, DataWin* group) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (groupIndex <= 0 || group == nullptr) return;
    if ((int32_t)arrlen(ma->audioGroupLoadAttempted) <= groupIndex) {
        ptrdiff_t oldLen = arrlen(ma->audioGroupLoadAttempted);
        arrsetlen(ma->audioGroupLoadAttempted, groupIndex + 1);
        for (ptrdiff_t i = oldLen; i < arrlen(ma->audioGroupLoadAttempted); i++) ma->audioGroupLoadAttempted[i] = false;
    }
    if ((int32_t)arrlen(ma->base.audioGroups) <= groupIndex) {
        ptrdiff_t oldLen = arrlen(ma->base.audioGroups);
        arrsetlen(ma->base.audioGroups, groupIndex + 1);
        for (ptrdiff_t i = oldLen; i < arrlen(ma->base.audioGroups); i++) ma->base.audioGroups[i] = nullptr;
    }
    if (ma->base.audioGroups[groupIndex] != nullptr && ma->base.audioGroups[groupIndex] != group)
        DataWin_free(ma->base.audioGroups[groupIndex]);
    ma->base.audioGroups[groupIndex] = group;
    ma->audioGroupLoadAttempted[groupIndex] = true;
}

static void maStopGroup(AudioSystem* audio, int32_t groupIndex) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    DataWin* dw = audio->dw;
    if (0 > groupIndex || dw->sond.count == 0) return;

    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (!inst->active) continue;
        if (inst->soundIndex >= 0 && (uint32_t) inst->soundIndex < dw->sond.count
            && dw->sond.sounds[inst->soundIndex].audioGroup == groupIndex) {
            ma_sound_stop(&inst->maSound);
            ma_sound_uninit(&inst->maSound);
            if (inst->ownsDecoder) {
                ma_decoder_uninit(&inst->decoder);
            }
            inst->active = false;
        }
    }
}

// ===[ Audio Streams ]===

static int32_t maCreateStream(AudioSystem* audio, const char* filename) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    // Find a free stream slot
    int32_t freeSlot = -1;
    repeat(MAX_AUDIO_STREAMS, i) {
        if (!ma->streams[i].active) {
            freeSlot = (int32_t) i;
            break;
        }
    }

    if (0 > freeSlot) {
        logWarn("Audio: No free stream slots for '%s'\n", filename);
        return -1;
    }

    char* resolved = ma->fileSystem->vtable->resolvePath(ma->fileSystem, filename);
    if (resolved == nullptr) {
        logWarn("Audio: Could not resolve path for stream '%s'\n", filename);
        return -1;
    }

    ma->streams[freeSlot].active = true;
    ma->streams[freeSlot].filePath = resolved;
    ma->streams[freeSlot].initialGain = 1.0f;
    ma->streams[freeSlot].initialPitch = 1.0f;
    ma->streams[freeSlot].lengthSeconds = -1.0f;

    int32_t streamIndex = AUDIO_STREAM_INDEX_BASE + freeSlot;
    logInfo("Audio: Created stream %d for '%s' -> '%s'\n", streamIndex, filename, resolved);
    return streamIndex;
}

static bool maDestroyStream(AudioSystem* audio, int32_t streamIndex) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;

    int32_t slotIndex = streamIndex - AUDIO_STREAM_INDEX_BASE;
    if (0 > slotIndex || slotIndex >= MAX_AUDIO_STREAMS) {
        logWarn("Audio: Invalid stream index %d for destroy\n", streamIndex);
        return false;
    }

    AudioStreamEntry* entry = &ma->streams[slotIndex];
    if (!entry->active) return false;

    // Stop all sound instances that were playing this stream
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (inst->active && inst->soundIndex == streamIndex) {
            ma_sound_stop(&inst->maSound);
            ma_sound_uninit(&inst->maSound);
            if (inst->ownsDecoder) {
                ma_decoder_uninit(&inst->decoder);
            }
            inst->active = false;
        }
    }

    free(entry->filePath);
    entry->filePath = nullptr;
    entry->active = false;
    logInfo("Audio: Destroyed stream %d\n", streamIndex);
    return true;
}

// Enumerate every active voice for observational time capture. The returned
// order is stable within a frame (slot order); callers size the destination
// with a null first query, so no truncation occurs in normal use.
static int32_t maGetTrackPositions(AudioSystem* audio, AudioTrackPosition* outPositions, int32_t maxPositions) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    int32_t count = 0;
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (!inst->active) continue;
        if (outPositions != nullptr && count < maxPositions) {
            outPositions[count].instanceId = inst->instanceId;
            outPositions[count].soundIndex = inst->soundIndex;
            outPositions[count].positionSeconds = maSoundTrackPosition(ma, inst);
            outPositions[count].playing = isInstancePlaying(inst);
            outPositions[count].looping = ma_sound_is_looping(&inst->maSound);
            outPositions[count].gain = inst->currentGain;
            outPositions[count].pitch = ma_sound_get_pitch(&inst->maSound);
            bool fadeActive = inst->fadeTimeRemaining > 0.0f && inst->fadeTotalTime > 0.0f;
            outPositions[count].fadeStartGain = fadeActive ? inst->startGain : 0.0f;
            outPositions[count].fadeTargetGain = fadeActive ? inst->targetGain : 0.0f;
            outPositions[count].fadeTimeRemainingSeconds = fadeActive ? inst->fadeTimeRemaining : 0.0f;
            outPositions[count].fadeTotalTimeSeconds = fadeActive ? inst->fadeTotalTime : 0.0f;
        }
        count++;
    }
    return count;
}

static void maSetVoiceAllocationSuppressed(AudioSystem* audio, bool suppressed) {
    ((MaAudioSystem*) audio)->voiceAllocationSuppressed = suppressed;
}

static int32_t maPlaySoundWithInstanceId(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop, int32_t instanceId) {
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    if (instanceId < SOUND_INSTANCE_ID_BASE || instanceId >= AUDIO_STREAM_INDEX_BASE) return -1;
    repeat(MAX_SOUND_INSTANCES, i) {
        if (ma->instances[i].active && ma->instances[i].instanceId == instanceId) return -1;
    }
    // The temporary allocation below is an implementation detail of explicit-id
    // realization, not a new voice in the uninterrupted deterministic lane. Keep
    // the counter value the lane had reached before handback so the next genuine
    // post-handback play receives the same id it would have received without a
    // restore. If the virtual table carries a handle beyond that counter (for a
    // checkpoint-seeded lane), move forward just enough to avoid collisions.
    int32_t counterBeforeAllocation = ma->nextInstanceCounter;
    int32_t allocatedId = maPlaySound(audio, soundIndex, priority, loop);
    if (allocatedId < 0) return -1;
    SoundInstance* inst = findInstanceById(ma, allocatedId);
    if (inst == nullptr) return -1;
    inst->instanceId = instanceId;
    ma->nextInstanceCounter = AudioSystem_reconcileNextInstanceCounterAfterRealization(
        counterBeforeAllocation, instanceId, SOUND_INSTANCE_ID_BASE);
    return instanceId;
}

static bool maHasActiveStreams(const AudioSystem* audio) {
    const MaAudioSystem* ma = (const MaAudioSystem*) audio;
    repeat(MAX_AUDIO_STREAMS, i) {
        if (ma->streams[i].active) return true;
    }
    return false;
}

// ===[ Vtable ]===

static AudioSystemVtable maAudioSystemVtable;

// ===[ Lifecycle ]===

// ---[ Exact semantic-state capability hooks ]---
static int32_t maGetNextInstanceCounter(AudioSystem* audio) { return ((MaAudioSystem*)audio)->nextInstanceCounter; }
static bool maSetNextInstanceCounter(AudioSystem* audio, int32_t counter) {
    if (counter < 0) return false;
    ((MaAudioSystem*)audio)->nextInstanceCounter = counter;
    return true;
}
static bool maGetListenerPosition(AudioSystem* audio, float* outX, float* outY, float* outZ) {
    if (outX == nullptr || outY == nullptr || outZ == nullptr) return false;
    *outX = audio->listenerX; *outY = audio->listenerY; *outZ = audio->listenerZ;
    return true;
}
static bool maGetListenerGain(AudioSystem* audio, int32_t listenerId, float* outGain) {
    MaAudioSystem* ma = (MaAudioSystem*)audio;
    if (listenerId < 0 || listenerId >= MAX_LISTENERS || outGain == nullptr) return false;
    *outGain = ma->listenerGains[listenerId];
    return true;
}
static bool maGetGroupGainState(AudioSystem* audio, int32_t groupIndex, AudioGroupGain* outGain) {
    if (outGain == nullptr || groupIndex < 0 || groupIndex >= (int32_t)audio->groupGainCount) return false;
    *outGain = audio->groupGains[groupIndex];
    return true;
}
static bool maSetGroupGainState(AudioSystem* audio, int32_t groupIndex, const AudioGroupGain* gain) {
    if (gain == nullptr || groupIndex < 0) return false;
    if (audio->groupGains == nullptr) {
        uint32_t count = audio->dw != nullptr ? audio->dw->agrp.count : 0;
        if (count == 0) count = 1;
        audio->groupGains = (AudioGroupGain*)safeCalloc(count, sizeof(AudioGroupGain));
        audio->groupGainCount = count;
        for (uint32_t i = 0; i < count; i++) {
            audio->groupGains[i].current = 1.0f;
            audio->groupGains[i].start = 1.0f;
            audio->groupGains[i].target = 1.0f;
        }
    }
    if (groupIndex >= (int32_t)audio->groupGainCount) return false;
    audio->groupGains[groupIndex] = *gain;
    // Mirror maSetGroupGain: writing a group gain tuple physically reapplies
    // to every active voice in the group. Restore-time realization computes
    // voice volumes while the target still carries pre-restore group gains,
    // so skipping this reapplication would leave static voices wrong
    // indefinitely (per-frame fading only re-applies while a fade runs).
    MaAudioSystem* ma = (MaAudioSystem*) audio;
    repeat(MAX_SOUND_INSTANCES, i) {
        SoundInstance* inst = &ma->instances[i];
        if (inst->active && AudioSystem_soundGroup(audio, inst->soundIndex) == groupIndex)
            ma_sound_set_volume(&inst->maSound, inst->currentGain * AudioSystem_soundGroupGain(audio, inst->soundIndex));
    }
    return true;
}
static uint64_t maGetLoadedAudioGroupMask(AudioSystem* audio) {
    MaAudioSystem* ma = (MaAudioSystem*)audio;
    uint64_t mask = UINT64_C(1);
    ptrdiff_t count = arrlen(ma->audioGroupLoadAttempted);
    for (ptrdiff_t i = 1; i < count && i < 64; i++)
        if (ma->audioGroupLoadAttempted[i]) mask |= UINT64_C(1) << i;
    return mask;
}
static bool maGetVoiceGmlPaused(AudioSystem* audio, int32_t instanceId, bool* outPaused) {
    SoundInstance* inst = findInstanceById((MaAudioSystem*)audio, instanceId);
    if (inst == nullptr || outPaused == nullptr) return false;
    *outPaused = inst->gmlPaused;
    return true;
}
static bool maSetVoiceFadeState(AudioSystem* audio, int32_t instanceId, const AudioTrackPosition* position) {
    MaAudioSystem* ma = (MaAudioSystem*)audio;
    SoundInstance* inst = findInstanceById(ma, instanceId);
    if (inst == nullptr || position == nullptr) return false;
    inst->currentGain = position->gain;
    inst->startGain = position->fadeStartGain;
    inst->targetGain = position->fadeTargetGain;
    inst->fadeTimeRemaining = position->fadeTimeRemainingSeconds;
    inst->fadeTotalTime = position->fadeTotalTimeSeconds;
    ma_sound_set_volume(&inst->maSound, inst->currentGain * AudioSystem_soundGroupGain(audio, inst->soundIndex));
    return true;
}

static MaAudioSystem* MaAudioSystem_createWithMode(DataWin* dataWin, bool noDevice) {
    MaAudioSystem* ma = (MaAudioSystem *)safeCalloc(1, sizeof(MaAudioSystem));
    ma->base.dw = dataWin;
    ma->noDevice = noDevice;
    maAudioSystemVtable.init = maInit;
    maAudioSystemVtable.destroy = maDestroy;
    maAudioSystemVtable.update = maUpdate;
    maAudioSystemVtable.playSound = maPlaySound;
    maAudioSystemVtable.setSoundSpatial = maSetSoundSpatial;
    maAudioSystemVtable.setListenerPosition = maSetListenerPosition;
    maAudioSystemVtable.stopSound = maStopSound;
    maAudioSystemVtable.stopAll = maStopAll;
    maAudioSystemVtable.isPlaying = maIsPlaying;
    maAudioSystemVtable.pauseSound = maPauseSound;
    maAudioSystemVtable.resumeSound = maResumeSound;
    maAudioSystemVtable.pauseAll = maPauseAll;
    maAudioSystemVtable.resumeAll = maResumeAll;
    maAudioSystemVtable.suspend = maSuspend;
    maAudioSystemVtable.resume = maResume;
    maAudioSystemVtable.setSoundGain = maSetSoundGain;
    maAudioSystemVtable.getSoundGain = maGetSoundGain;
    maAudioSystemVtable.setSoundPitch = maSetSoundPitch;
    maAudioSystemVtable.getSoundPitch = maGetSoundPitch;
    maAudioSystemVtable.getTrackPosition = maGetTrackPosition;
    maAudioSystemVtable.setTrackPosition = maSetTrackPosition;
    maAudioSystemVtable.getSoundLength = maGetSoundLength;
    maAudioSystemVtable.setMasterGain = maSetMasterGain;
    maAudioSystemVtable.setMasterGainForListener = maSetMasterGainForListener;
    maAudioSystemVtable.setChannelCount = maSetChannelCount;
    maAudioSystemVtable.setGroupGain = maSetGroupGain;
    maAudioSystemVtable.groupLoad = maGroupLoad;
    maAudioSystemVtable.groupIsLoaded = maGroupIsLoaded;
    maAudioSystemVtable.groupIsUsable = maGroupIsUsable;
    maAudioSystemVtable.parseGroupDetached = maParseGroupDetached;
    maAudioSystemVtable.installPreparedGroup = maInstallPreparedGroup;
    maAudioSystemVtable.stopGroup = maStopGroup;
    maAudioSystemVtable.createStream = maCreateStream;
    maAudioSystemVtable.destroyStream = maDestroyStream;
    maAudioSystemVtable.playEncoded = maPlayEncoded;
    maAudioSystemVtable.getTrackPositions = maGetTrackPositions;
    maAudioSystemVtable.hasActiveStreams = maHasActiveStreams;
    maAudioSystemVtable.setVoiceAllocationSuppressed = maSetVoiceAllocationSuppressed;
    maAudioSystemVtable.playSoundWithInstanceId = maPlaySoundWithInstanceId;
    maAudioSystemVtable.getNextInstanceCounter = maGetNextInstanceCounter;
    maAudioSystemVtable.setNextInstanceCounter = maSetNextInstanceCounter;
    maAudioSystemVtable.getListenerPosition = maGetListenerPosition;
    maAudioSystemVtable.getListenerGain = maGetListenerGain;
    maAudioSystemVtable.getGroupGainState = maGetGroupGainState;
    maAudioSystemVtable.setGroupGainState = maSetGroupGainState;
    maAudioSystemVtable.getLoadedAudioGroupMask = maGetLoadedAudioGroupMask;
    maAudioSystemVtable.getVoiceGmlPaused = maGetVoiceGmlPaused;
    maAudioSystemVtable.setEnginePaused = maSetEnginePaused;
    maAudioSystemVtable.setVoiceFadeState = maSetVoiceFadeState;
    ma->base.vtable = &maAudioSystemVtable;
    return ma;
}

MaAudioSystem* MaAudioSystem_create(DataWin* dataWin) {
    return MaAudioSystem_createWithMode(dataWin, false);
}

MaAudioSystem* MaAudioSystem_createNoDevice(DataWin* dataWin) {
    return MaAudioSystem_createWithMode(dataWin, true);
}
