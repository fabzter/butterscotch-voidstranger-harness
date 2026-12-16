#ifndef _BS_AUDIO_SYSTEM_H_
#define _BS_AUDIO_SYSTEM_H_

#include "common.h"
#include <stdint.h>
#include <stdbool.h>

#include <math.h>
#include "data_win.h"
#include "file_system.h"
#include "log.h"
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
    // Linear gain-ramp state mirrored from the realtime backend. All times are
    // seconds. Zero remaining/total time means no active fade; legacy artifacts
    // omit these fields and therefore retain their pre-fade scalar behavior.
    float fadeStartGain;
    float fadeTargetGain;
    float fadeTimeRemainingSeconds;
    float fadeTotalTimeSeconds;
} AudioTrackPosition;

static inline bool AudioTrackPosition_hasActiveFade(const AudioTrackPosition* position) {
    return position != nullptr &&
        isfinite((double) position->fadeStartGain) &&
        isfinite((double) position->fadeTargetGain) &&
        isfinite((double) position->fadeTimeRemainingSeconds) &&
        isfinite((double) position->fadeTotalTimeSeconds) &&
        position->fadeTimeRemainingSeconds > 0.0f &&
        position->fadeTotalTimeSeconds > 0.0f;
}

// Advance one virtual voice across a frame boundary. Positions use the full
// frame delta; fade ramps use the backend's capped audio-update delta. Fade
// progression is intentionally independent of playing/paused state, matching
// the realtime backends.
static inline void AudioTrackPosition_advanceVirtual(AudioTrackPosition* position,
    float positionDeltaSeconds, float fadeDeltaSeconds) {
    if (position == nullptr) return;
    if (position->playing) position->positionSeconds += positionDeltaSeconds;
    if (!AudioTrackPosition_hasActiveFade(position)) return;

    position->fadeTimeRemainingSeconds -= fadeDeltaSeconds;
    if (position->fadeTimeRemainingSeconds <= 0.0f) {
        position->fadeTimeRemainingSeconds = 0.0f;
        position->gain = position->fadeTargetGain;
        return;
    }
    float t = 1.0f - (position->fadeTimeRemainingSeconds / position->fadeTotalTimeSeconds);
    position->gain = position->fadeStartGain +
        (position->fadeTargetGain - position->fadeStartGain) * t;
}

static inline uint32_t AudioTrackPosition_fadeRemainingMilliseconds(const AudioTrackPosition* position) {
    if (!AudioTrackPosition_hasActiveFade(position)) return 0;
    double milliseconds = (double) position->fadeTimeRemainingSeconds * 1000.0;
    // Clamp before the rounding addition: adding 0.5 near UINT32_MAX would
    // otherwise carry the double outside the representable uint32 range.
    if (milliseconds >= 4294967294.0) return UINT32_MAX;
    uint32_t rounded = (uint32_t) (milliseconds + 0.5);
    return rounded > 0 ? rounded : 1;
}

typedef struct {
    // True only for deliberately audio-incapable noop backends whose audio API
    // is a silent sink. Capable backends leave this false even when optional
    // exact-restore hooks are absent, letting restore handback distinguish a
    // vacuous incapable lane from a capable-but-hookless backend.
    bool audioIncapable;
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
    // Exact-state restore predicate: true only when the group table slot holds
    // a real parsed group object. Distinct from groupIsLoaded, which keeps
    // GameMaker-visible attempted-semantics (a missing file or parse failure
    // still counts as "loaded" there); semantic restore prevalidation must
    // never treat those degenerate outcomes as usable.
    bool (*groupIsUsable)(AudioSystem* audio, int32_t groupIndex);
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
    // Optional observational hook used by snapshot capture. True when any
    // backend-owned stream/voice lane is active. Backends that cannot observe
    // this state leave the hook null and capture treats it as unavailable/no
    // streams rather than manufacturing audio state.
    bool (*hasActiveStreams)(const AudioSystem* audio);
    // Optional restore-fast-forward controls. Suppressed allocation returns the
    // same deterministic instance-id sequence without touching finite mixer
    // voices; realizeVoice materializes one virtual voice at handback with its
    // original GML-visible instance id where the backend supports it.
    void (*setVoiceAllocationSuppressed)(AudioSystem* audio, bool suppressed);
    int32_t (*playSoundWithInstanceId)(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop, int32_t instanceId);
    // Optional exact-state capability hooks used by semantic AUDI capture and
    // restore. Backends without the complete hook set are not AUDI-capable;
    // capture/realize must fail closed rather than approximate semantic state.
    int32_t (*getNextInstanceCounter)(AudioSystem* audio);
    bool (*setNextInstanceCounter)(AudioSystem* audio, int32_t counter);
    bool (*getListenerPosition)(AudioSystem* audio, float* outX, float* outY, float* outZ);
    bool (*getListenerGain)(AudioSystem* audio, int32_t listenerId, float* outGain);
    bool (*getGroupGainState)(AudioSystem* audio, int32_t groupIndex, AudioGroupGain* outGain);
    bool (*setGroupGainState)(AudioSystem* audio, int32_t groupIndex, const AudioGroupGain* gain);
    uint64_t (*getLoadedAudioGroupMask)(AudioSystem* audio);
    bool (*getVoiceGmlPaused)(AudioSystem* audio, int32_t instanceId, bool* outPaused);
    void (*setEnginePaused)(AudioSystem* audio, bool paused);
    bool (*setVoiceFadeState)(AudioSystem* audio, int32_t instanceId, const AudioTrackPosition* position);
    // Parse one audio group file exactly as groupLoad would, WITHOUT installing
    // it into the sparse group table and without marking the group attempted.
    // Returns NULL when the AGPR entry is missing or the file is missing,
    // unresolvable, or unparseable (the backend logs the precise reason).
    // Semantic restore prevalidation uses this to prove required groups decode
    // before memory commit without mutating the live continuation. The caller
    // owns the returned object.
    DataWin* (*parseGroupDetached)(AudioSystem* audio, int32_t groupIndex);
    // Install one pre-parsed group object at its exact sparse index, freeing any
    // prior object. Ownership of group transfers to the backend and the group is
    // marked load-attempted. Semantic restore uses this to atomically install
    // prevalidated groups during realization. groupIndex 0 is the donor itself
    // and is never installable.
    void (*installPreparedGroup)(AudioSystem* audio, int32_t groupIndex, DataWin* group);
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

// Re-seed one realized handback voice with its virtual scalar gain, then
// continue any active linear ramp for only its remaining time. Centralized so
// restore handback and regression tests exercise exactly the same semantics.
static inline void AudioTrackPosition_applyHandbackGain(AudioSystem* audio, int32_t instanceId,
    const AudioTrackPosition* position) {
    if (audio == nullptr || audio->vtable == nullptr || audio->vtable->setSoundGain == nullptr ||
        position == nullptr || !isfinite((double) position->gain)) return;
    audio->vtable->setSoundGain(audio, instanceId, position->gain, 0);
    if (AudioTrackPosition_hasActiveFade(position)) {
        audio->vtable->setSoundGain(audio, instanceId, position->fadeTargetGain,
            AudioTrackPosition_fadeRemainingMilliseconds(position));
    }
}

// Emit the explicit, searchable handback warning required when a backend can
// play audio but cannot materialize voices at their original GML-visible
// instance ids. Genuinely audio-incapable noop lanes are the ratified vacuous
// exception and therefore stay silent; so do hook-capable backends and empty
// handback tables.
static inline void AudioSystem_warnHandbackExplicitIdRealizationUnavailable(
    const AudioSystem* audio, size_t voiceCount) {
    if (voiceCount == 0 || audio == nullptr || audio->vtable == nullptr ||
        audio->vtable->playSoundWithInstanceId != nullptr || audio->vtable->audioIncapable) return;
    logWarn("Restore: handback explicit-id voice realization unavailable "
        "(missing playSoundWithInstanceId); continuing without physical realization "
        "for %zu virtual audio voices\n", voiceCount);
}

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
