#ifndef _BS_AUDIO_SYSTEM_H_
#define _BS_AUDIO_SYSTEM_H_

#include "common.h"
#include <stdint.h>
#include <stdbool.h>

#include "data_win.h"
#include "file_system.h"
#include "utils.h"

// Native-runner handle spaces shared by the desktop audio backends.
#define AUDIO_SYSTEM_INSTANCE_ID_BASE 100000
#define AUDIO_SYSTEM_STREAM_INDEX_BASE 300000

typedef struct {
    float current;
    float start;
    float target;
    float timeRemaining;
    float totalTime;
} AudioGroupGain;

// ===[ AudioSystem Vtable ]===

typedef struct AudioSystem AudioSystem;
struct FmodSystem;

// One observable playing-audio position. instanceId is the dynamic id returned
// to GML; soundIndex identifies the SOND resource or audio stream that owns the
// voice. Positions are seconds at the owning frame boundary.
typedef struct {
    int32_t instanceId;
    int32_t soundIndex;
    float positionSeconds;
    bool playing;
    bool looping;
    // Per-voice scalar state as observable through audio_sound_get_gain/pitch.
    // Older v2 time logs may omit these fields; parsers preserve that absence as
    // NaN so handback can fall back to resource defaults instead of inventing 1.0.
    float gain;
    float pitch;
} AudioTrackPosition;

typedef struct {
    void (*init)(AudioSystem* audio, DataWin* dataWin, FileSystem* fileSystem);
    void (*destroy)(AudioSystem* audio);
    void (*update)(AudioSystem* audio, float deltaTime);
    int32_t (*playSound)(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop);
    void (*setSoundSpatial)(AudioSystem* audio, int32_t instanceId, float x, float y, float z, float vx, float vy, float vz, float ref, float max, float factor);
    void (*setListenerPosition)(AudioSystem* audio, float x, float y, float z);
    void (*stopSound)(AudioSystem* audio, int32_t soundOrInstance);
    void (*stopAll)(AudioSystem* audio);
    bool (*isPlaying)(AudioSystem* audio, int32_t soundOrInstance);
    void (*pauseSound)(AudioSystem* audio, int32_t soundOrInstance);
    void (*resumeSound)(AudioSystem* audio, int32_t soundOrInstance);
    void (*pauseAll)(AudioSystem* audio);
    void (*resumeAll)(AudioSystem* audio);
    void (*suspend)(AudioSystem* audio);
    void (*resume)(AudioSystem* audio);
    void (*setSoundGain)(AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs);
    float (*getSoundGain)(AudioSystem* audio, int32_t soundOrInstance);
    void (*setSoundPitch)(AudioSystem* audio, int32_t soundOrInstance, float pitch);
    float (*getSoundPitch)(AudioSystem* audio, int32_t soundOrInstance);
    float (*getTrackPosition)(AudioSystem* audio, int32_t soundOrInstance);
    void (*setTrackPosition)(AudioSystem* audio, int32_t soundOrInstance, float positionSeconds);
    // Total length of a sound in seconds. Accepts either a SOND index or an active sound instance id.
    // Returns 0.0 if unknown (e.g. stream not yet loaded or invalid index).
    float (*getSoundLength)(AudioSystem* audio, int32_t soundOrInstance);
    void (*setMasterGain)(AudioSystem* audio, float gain);
    void (*setMasterGainForListener)(AudioSystem* audio, float gain, int32_t listenerId);
    void (*setChannelCount)(AudioSystem* audio, int32_t count);
    void (*setGroupGain)(AudioSystem* audio, int32_t groupIndex, float gain, uint32_t timeMs);
    void (*groupLoad)(AudioSystem* audio, int32_t groupIndex);
    bool (*groupIsLoaded)(AudioSystem* audio, int32_t groupIndex);
    void (*stopGroup)(AudioSystem* audio, int32_t groupIndex);
    int32_t (*createStream)(AudioSystem* audio, const char* filename);
    bool (*destroyStream)(AudioSystem* audio, int32_t streamIndex);
    // encoded data stays alive until the voice ends or is stopped.
    // returns a voice id, -1 on failure, or -2 for the headless sink.
    int32_t (*playEncoded)(AudioSystem* audio, const uint8_t* data, size_t bytes, bool loop);
    // Optional observational enumeration hook used by deterministic-time
    // recording. Returns the number of active track positions. When
    // outPositions is non-null, fills at most maxPositions entries. Backends
    // that do not implement this hook simply expose no positions to the time
    // recorder; the hook must not mutate playback state.
    int32_t (*getTrackPositions)(AudioSystem* audio, AudioTrackPosition* outPositions, int32_t maxPositions);
    // Optional restore-fast-forward controls. Suppressed allocation returns the
    // same deterministic instance-id sequence without touching finite mixer
    // voices; realizeVoice materializes one virtual voice at handback with its
    // original GML-visible instance id where the backend supports it.
    void (*setVoiceAllocationSuppressed)(AudioSystem* audio, bool suppressed);
    int32_t (*playSoundWithInstanceId)(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop, int32_t instanceId);
} AudioSystemVtable;

// ===[ AudioSystem Base Struct ]===

struct AudioSystem {
    AudioSystemVtable* vtable;
    DataWin* dw;
    DataWin** audioGroups;
    float listenerX, listenerY, listenerZ;
    AudioGroupGain* groupGains;
    uint32_t groupGainCount;
    struct FmodSystem* fmodSystem;
    int32_t fmodNextHandle;
};

static inline int32_t AudioSystem_soundGroup(const AudioSystem* audio, int32_t soundIndex) {
    if (audio == nullptr || audio->dw == nullptr || soundIndex < 0 ||
        (uint32_t)soundIndex >= audio->dw->sond.count) return 0;
    int32_t group = audio->dw->sond.sounds[soundIndex].audioGroup;
    return group >= 0 ? group : 0;
}

static inline float AudioSystem_getGroupGain(const AudioSystem* audio, int32_t groupIndex) {
    if (audio == nullptr || groupIndex < 0 || (uint32_t)groupIndex >= audio->groupGainCount) return 1.0f;
    return audio->groupGains[groupIndex].current;
}

static inline float AudioSystem_soundGroupGain(const AudioSystem* audio, int32_t soundIndex) {
    if (soundIndex < 0) return 1; // encoded voices don't belong to a gamemaker audio group.
    return AudioSystem_getGroupGain(audio, AudioSystem_soundGroup(audio, soundIndex));
}

static inline void AudioSystem_setGroupGain(AudioSystem* audio, int32_t groupIndex, float gain, uint32_t timeMs) {
    if (audio == nullptr || groupIndex < 0) return;
    uint32_t count = audio->dw != nullptr ? audio->dw->agrp.count : 0;
    if (count == 0) count = 1; // Legacy games have only the default audio group.
    if ((uint32_t)groupIndex >= count) return;

    if (audio->groupGains == nullptr) {
        audio->groupGains = (AudioGroupGain*)safeCalloc(count, sizeof(AudioGroupGain));
        audio->groupGainCount = count;
        for (uint32_t i = 0; i < count; i++) {
            audio->groupGains[i].current = 1.0f;
            audio->groupGains[i].start = 1.0f;
            audio->groupGains[i].target = 1.0f;
        }
    }

    AudioGroupGain* group = &audio->groupGains[groupIndex];
    group->start = group->current;
    group->target = gain;
    group->totalTime = (float)timeMs / 1000.0f;
    group->timeRemaining = group->totalTime;
    if (timeMs == 0) group->current = gain;
}

// Reconcile the id allocator after materializing a voice whose GML-visible id
// was assigned earlier by the deterministic virtual lane. The ordinary play
// path consumes two counter values per realized voice; an explicit-id voice must
// not consume an additional fresh id, but the allocator must still move far
// enough forward that future ids cannot collide with the materialized handle.
static inline int32_t AudioSystem_reconcileNextInstanceCounterAfterRealization(
    int32_t counterBeforeAllocation, int32_t realizedInstanceId, int32_t instanceIdBase) {
    int32_t requiredCounter = realizedInstanceId - instanceIdBase + 2;
    return requiredCounter > counterBeforeAllocation ? requiredCounter : counterBeforeAllocation;
}

static inline bool AudioSystem_updateGroupGains(AudioSystem* audio, float deltaTime) {
    if (audio == nullptr || deltaTime <= 0) return false;
    bool changed = false;
    for (uint32_t i = 0; i < audio->groupGainCount; i++) {
        AudioGroupGain* group = &audio->groupGains[i];
        if (group->timeRemaining <= 0) continue;
        group->timeRemaining -= deltaTime;
        if (group->timeRemaining <= 0) {
            group->timeRemaining = 0;
            group->current = group->target;
        } else {
            group->current = group->start + (group->target - group->start) *
                (1.0f - group->timeRemaining / group->totalTime);
        }
        changed = true;
    }
    return changed;
}

#endif /* _BS_AUDIO_SYSTEM_H_ */
