#include "runner.h"
#include "gettime.h"

#include "stb_ds.h"

#include <math.h>
#include <string.h>

// Virtual time is a per-frame data channel, never a pacing constraint. While a
// recorded frame/init phase is locked in, the sim observes exactly that phase's
// delta, epoch snapshot, and session-time snapshot. When playback exhausts,
// the virtual epoch/session clocks continue free-running from their last
// virtual values rather than jumping into the host clock.

double Runner_osTimeMs(const Runner* runner) {
    if (runner != nullptr && runner->virtualTimeEnabled) {
        if (runner->virtualTimeFrameLocked) return runner->virtualOsTimeMs;
        uint64_t now = nowRealtimeNanos();
        uint64_t elapsed = now >= runner->virtualTimeReleaseRealtimeNanos
            ? now - runner->virtualTimeReleaseRealtimeNanos
            : 0;
        return runner->virtualOsTimeMs + (double) elapsed / 1000000.0;
    }
    if (runner != nullptr) {
        uint64_t now = nowRealtimeNanos();
        uint64_t effective = now >= runner->metaPauseRealtimeNanos
            ? now - runner->metaPauseRealtimeNanos
            : now;
        return (double) effective / 1000000.0;
    }
    return (double) nowRealtimeNanos() / 1000000.0;
}

uint64_t Runner_sessionTimeNanos(const Runner* runner) {
    if (runner != nullptr && runner->virtualTimeEnabled) {
        if (runner->virtualTimeFrameLocked) return (uint64_t) runner->virtualSessionNanos;
        uint64_t now = nowNanos();
        uint64_t elapsed = now >= runner->virtualTimeReleaseMonotonicNanos
            ? now - runner->virtualTimeReleaseMonotonicNanos
            : 0;
        return (uint64_t) (runner->virtualSessionNanos + (double) elapsed);
    }
    if (runner == nullptr) return nowNanos();
    return nowNanos() - runner->gameStartTime;
}

double Runner_currentTimeMs(const Runner* runner) {
    // Preserve the original builtin's cast-before-division semantics exactly.
    return (int64_t) Runner_sessionTimeNanos(runner) / 1000000.0;
}

double Runner_getTimerUs(const Runner* runner) {
    // Preserve the original builtin's cast-before-division semantics exactly.
    return (int64_t) Runner_sessionTimeNanos(runner) / 1000.0;
}

double Runner_virtualTimeBase(const Runner* runner) {
    if (runner == nullptr || !runner->virtualTimeEnabled) return NAN;
    return Runner_osTimeMs(runner);
}

void Runner_setVirtualTimeEnvironment(Runner* runner, double deltaTimeUs, double osTimeMs,
    uint64_t sessionTimeNanos, const AudioTrackPosition* positions, size_t positionCount,
    const uint32_t* randomizeSeeds, size_t randomizeSeedCount) {
    if (runner == nullptr) return;

    runner->deltaTime = (GMLReal) deltaTimeUs;
    runner->virtualTimeEnabled = true;
    runner->virtualTimeFrameLocked = true;
    runner->virtualOsTimeMs = osTimeMs;
    runner->virtualSessionNanos = (double) sessionTimeNanos;

    arrsetlen(runner->virtualAudioPositions, 0);
    if (positions != nullptr) {
        repeat(positionCount, i) {
            arrput(runner->virtualAudioPositions, positions[i]);
        }
    }
    runner->virtualAudioPositionsActive = true;

    arrsetlen(runner->virtualRandomizeSeeds, 0);
    if (randomizeSeeds != nullptr) {
        repeat(randomizeSeedCount, i) {
            arrput(runner->virtualRandomizeSeeds, randomizeSeeds[i]);
        }
    }
    runner->virtualRandomizeSeedCursor = 0;

    // Keep the audible backend near the virtual environment as a best-effort
    // output convenience. GML reads are resolved through the virtual table
    // regardless of whether an individual seek is meaningful to the backend.
    if (runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
        runner->audioSystem->vtable->setTrackPosition != nullptr && positions != nullptr) {
        repeat(positionCount, i) {
            runner->audioSystem->vtable->setTrackPosition(
                runner->audioSystem, positions[i].instanceId, positions[i].positionSeconds);
        }
    }
}

void Runner_releaseVirtualTimeFrame(Runner* runner) {
    if (runner == nullptr || !runner->virtualTimeEnabled || !runner->virtualTimeFrameLocked) return;
    runner->virtualTimeReleaseRealtimeNanos = nowRealtimeNanos();
    runner->virtualTimeReleaseMonotonicNanos = nowNanos();
    runner->virtualTimeFrameLocked = false;

    // There is no logged per-frame authority once playback is exhausted. Return
    // audio position reads to the real backend, which has been kept approximately
    // aligned by the per-frame seeks above.
    arrfree(runner->virtualAudioPositions);
    runner->virtualAudioPositions = nullptr;
    runner->virtualAudioPositionsActive = false;
    arrsetlen(runner->virtualRandomizeSeeds, 0);
    runner->virtualRandomizeSeedCursor = 0;
}

void Runner_rebaseVirtualTimeRelease(Runner* runner) {
    if (runner == nullptr || !runner->virtualTimeEnabled || runner->virtualTimeFrameLocked) return;
    runner->virtualTimeReleaseRealtimeNanos = nowRealtimeNanos();
    runner->virtualTimeReleaseMonotonicNanos = nowNanos();
}

void Runner_noteMetaPause(Runner* runner, uint64_t pauseNanos) {
    if (runner == nullptr || pauseNanos == 0) return;
    runner->gameStartTime += pauseNanos;
    runner->metaPauseRealtimeNanos += pauseNanos;
    if (runner->virtualTimeEnabled && !runner->virtualTimeFrameLocked) {
        runner->virtualTimeReleaseRealtimeNanos += pauseNanos;
        runner->virtualTimeReleaseMonotonicNanos += pauseNanos;
    }
}

bool Runner_virtualAudioTrackPosition(const Runner* runner, int32_t soundOrInstance, float* outPositionSeconds) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return false;

    repeat(arrlen(runner->virtualAudioPositions), i) {
        const AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == soundOrInstance || position->soundIndex == soundOrInstance) {
            if (outPositionSeconds != nullptr) *outPositionSeconds = position->positionSeconds;
            return true;
        }
    }

    // A sound created after the recorded frame boundary is not part of that
    // frame's authoritative audio environment. Its deterministic position for
    // the remainder of the frame is the start of the track, not a wall-clock
    // dependent backend cursor.
    if (outPositionSeconds != nullptr) *outPositionSeconds = 0.0f;
    return true;
}

bool Runner_virtualAudioIsPlaying(const Runner* runner, int32_t soundOrInstance, bool* outPlaying) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return false;

    // Instance-handle queries are exact and must not be masked by unrelated
    // voices of a numerically equal sound asset.
    repeat(arrlen(runner->virtualAudioPositions), i) {
        const AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == soundOrInstance) {
            if (outPlaying != nullptr) *outPlaying = position->playing;
            return true;
        }
    }

    // Sound-asset queries mirror backend semantics: any playing voice of the
    // asset makes the asset playing. A paused/ended first voice must not mask
    // a later playing voice.
    bool foundSound = false;
    bool anyPlaying = false;
    repeat(arrlen(runner->virtualAudioPositions), i) {
        const AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->soundIndex == soundOrInstance) {
            foundSound = true;
            anyPlaying = anyPlaying || position->playing;
        }
    }
    if (foundSound) {
        if (outPlaying != nullptr) *outPlaying = anyPlaying;
        return true;
    }

    // Presence is authoritative lifecycle state at this frame boundary. A voice
    // absent from the recorded table has ended or never started in the recorded
    // branch, so it is not playing even if the best-effort physical backend is
    // ahead/behind because playback is unpinned.
    if (outPlaying != nullptr) *outPlaying = false;
    return true;
}

void Runner_virtualAudioSeek(Runner* runner, int32_t soundOrInstance, float positionSeconds) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;

    bool found = false;
    repeat(arrlen(runner->virtualAudioPositions), i) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == soundOrInstance || position->soundIndex == soundOrInstance) {
            position->positionSeconds = positionSeconds;
            found = true;
        }
    }

    // A seek against an absent voice must not invent a voice whose soundIndex
    // equals the instance handle. GML may legally seek a sound asset with no
    // active voice (a no-op) or a stale instance handle; synthesizing either
    // one corrupts the authoritative virtual table.
    (void) found;
}

static bool Runner_virtualAudioHandleIsInstance(int32_t soundOrInstance) {
    return soundOrInstance >= AUDIO_SYSTEM_INSTANCE_ID_BASE &&
        soundOrInstance < AUDIO_SYSTEM_STREAM_INDEX_BASE;
}

static bool Runner_virtualAudioFindFirst(const Runner* runner, int32_t soundOrInstance, int32_t* outIndex) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return false;
    bool exactHandle = Runner_virtualAudioHandleIsInstance(soundOrInstance);
    repeat(arrlen(runner->virtualAudioPositions), i) {
        const AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if ((exactHandle && position->instanceId == soundOrInstance) ||
            (!exactHandle && position->soundIndex == soundOrInstance)) {
            if (outIndex != nullptr) *outIndex = (int32_t) i;
            return true;
        }
    }
    return false;
}

bool Runner_virtualAudioGetGain(const Runner* runner, int32_t soundOrInstance, float* outGain) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return false;
    int32_t index = -1;
    if (Runner_virtualAudioFindFirst(runner, soundOrInstance, &index)) {
        float gain = runner->virtualAudioPositions[index].gain;
        if (!isfinite((double) gain)) return false; // legacy log: scalar state unknown
        if (outGain != nullptr) *outGain = gain;
        return true;
    }
    // Backend semantics for absent handles/assets are observational too: gain
    // reads produce 0 even though no voice exists. Presence in the virtual table
    // is authoritative, so do not leak a stale best-effort physical voice here.
    if (outGain != nullptr) *outGain = 0.0f;
    return true;
}

bool Runner_virtualAudioGetPitch(const Runner* runner, int32_t soundOrInstance, float* outPitch) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return false;
    int32_t index = -1;
    if (Runner_virtualAudioFindFirst(runner, soundOrInstance, &index)) {
        float pitch = runner->virtualAudioPositions[index].pitch;
        if (!isfinite((double) pitch)) return false; // legacy log: scalar state unknown
        if (outPitch != nullptr) *outPitch = pitch;
        return true;
    }
    if (outPitch != nullptr) *outPitch = 1.0f;
    return true;
}

void Runner_virtualAudioSetGain(Runner* runner, int32_t soundOrInstance, float gain, uint32_t timeMs) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;
    bool exactHandle = Runner_virtualAudioHandleIsInstance(soundOrInstance);
    float fadeTotalSeconds = (float) timeMs / 1000.0f;
    repeat(arrlen(runner->virtualAudioPositions), i) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if ((exactHandle && position->instanceId == soundOrInstance) ||
            (!exactHandle && position->soundIndex == soundOrInstance)) {
            if (timeMs == 0) {
                position->gain = gain;
                position->fadeStartGain = 0.0f;
                position->fadeTargetGain = 0.0f;
                position->fadeTimeRemainingSeconds = 0.0f;
                position->fadeTotalTimeSeconds = 0.0f;
            } else {
                float startGain = position->gain;
                if (!isfinite((double) startGain)) startGain = gain;
                position->fadeStartGain = startGain;
                position->fadeTargetGain = gain;
                position->fadeTimeRemainingSeconds = fadeTotalSeconds;
                position->fadeTotalTimeSeconds = fadeTotalSeconds;
            }
        }
    }
}

void Runner_virtualAudioSetPitch(Runner* runner, int32_t soundOrInstance, float pitch) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;
    bool exactHandle = Runner_virtualAudioHandleIsInstance(soundOrInstance);
    repeat(arrlen(runner->virtualAudioPositions), i) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if ((exactHandle && position->instanceId == soundOrInstance) ||
            (!exactHandle && position->soundIndex == soundOrInstance)) {
            position->pitch = pitch;
        }
    }
}


void Runner_virtualAudioVoiceStarted(Runner* runner, int32_t instanceId, int32_t soundIndex, float positionSeconds, bool looping) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive || instanceId < 0) return;
    float defaultGain = 1.0f;
    float defaultPitch = 1.0f;
    AudioSystem* audio = runner->audioSystem;
    if (audio != nullptr && soundIndex >= AUDIO_SYSTEM_STREAM_INDEX_BASE && audio->vtable != nullptr) {
        if (audio->vtable->getSoundGain != nullptr) defaultGain = audio->vtable->getSoundGain(audio, soundIndex);
        if (audio->vtable->getSoundPitch != nullptr) defaultPitch = audio->vtable->getSoundPitch(audio, soundIndex);
    } else if (audio != nullptr && audio->dw != nullptr && soundIndex >= 0 &&
        (uint32_t) soundIndex < audio->dw->sond.count) {
        defaultGain = audio->dw->sond.sounds[soundIndex].volume;
        defaultPitch = audio->dw->sond.sounds[soundIndex].pitch;
    }
    repeat(arrlen(runner->virtualAudioPositions), i) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == instanceId) {
            position->soundIndex = soundIndex;
            position->positionSeconds = positionSeconds;
            position->playing = true;
            position->looping = looping;
            if (!isfinite((double) position->gain)) position->gain = defaultGain;
            if (!isfinite((double) position->pitch)) position->pitch = defaultPitch;
            position->fadeStartGain = 0.0f;
            position->fadeTargetGain = 0.0f;
            position->fadeTimeRemainingSeconds = 0.0f;
            position->fadeTotalTimeSeconds = 0.0f;
            return;
        }
    }
    AudioTrackPosition position = {
        .instanceId = instanceId,
        .soundIndex = soundIndex,
        .positionSeconds = positionSeconds,
        .playing = true,
        .looping = looping,
        .gain = defaultGain,
        .pitch = defaultPitch,
    };
    arrput(runner->virtualAudioPositions, position);
}

void Runner_virtualAudioSetPlaying(Runner* runner, int32_t soundOrInstance, bool playing) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;
    repeat(arrlen(runner->virtualAudioPositions), i) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == soundOrInstance || position->soundIndex == soundOrInstance) {
            position->playing = playing;
        }
    }
}

void Runner_virtualAudioSetAllPlaying(Runner* runner, bool playing) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;
    repeat(arrlen(runner->virtualAudioPositions), i) {
        runner->virtualAudioPositions[i].playing = playing;
    }
}

void Runner_virtualAudioStop(Runner* runner, int32_t soundOrInstance) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;
    for (int32_t i = (int32_t) arrlen(runner->virtualAudioPositions) - 1; i >= 0; i--) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == soundOrInstance || position->soundIndex == soundOrInstance) {
            arrdel(runner->virtualAudioPositions, i);
        }
    }
}

void Runner_virtualAudioStopAll(Runner* runner) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive) return;
    arrsetlen(runner->virtualAudioPositions, 0);
}

void Runner_virtualAudioStopGroup(Runner* runner, int32_t groupIndex) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive || groupIndex < 0) return;
    AudioSystem* audio = runner->audioSystem;
    DataWin* dw = audio != nullptr ? audio->dw : nullptr;
    if (dw == nullptr || dw->sond.count == 0) return;
    // Match backend stopGroup exactly: only real sound entries whose stored
    // audioGroup equals the requested group are stopped. Encoded/negative and
    // out-of-data.win sound indexes are not implicitly assigned to group zero.
    for (int32_t i = (int32_t) arrlen(runner->virtualAudioPositions) - 1; i >= 0; i--) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->soundIndex >= 0 && (uint32_t) position->soundIndex < dw->sond.count &&
            dw->sond.sounds[position->soundIndex].audioGroup == groupIndex) {
            arrdel(runner->virtualAudioPositions, i);
        }
    }
}

bool Runner_audioExists(const Runner* runner, int32_t soundOrInstance) {
    if (runner == nullptr || soundOrInstance < 0) return false;
    AudioSystem* audio = runner->audioSystem;
    if (audio == nullptr || audio->vtable == nullptr) return false;
    DataWin* dw = arrlen(audio->audioGroups) > 0 ? audio->audioGroups[0] : audio->dw;
    if (dw == nullptr) return false;

    // Valid sound assets exist whether or not any voice is currently playing.
    if (dw->sond.count > (uint32_t) soundOrInstance) return true;

    // Instance-handle existence is playing-state based in GameMaker. During
    // time replay, the virtual voice table is authoritative because physical
    // playback is best-effort and unpinned.
    bool virtualPlaying = false;
    if (Runner_virtualAudioIsPlaying(runner, soundOrInstance, &virtualPlaying)) {
        return virtualPlaying;
    }
    return audio->vtable != nullptr && audio->vtable->isPlaying != nullptr &&
        audio->vtable->isPlaying(audio, soundOrInstance);
}

bool Runner_consumeVirtualRandomizeSeed(Runner* runner, uint32_t* outSeed) {
    if (runner == nullptr || !runner->virtualTimeEnabled || !runner->virtualTimeFrameLocked) return false;
    int32_t count = (int32_t) arrlen(runner->virtualRandomizeSeeds);
    if (runner->virtualRandomizeSeedCursor >= count) return false;
    if (outSeed != nullptr) *outSeed = runner->virtualRandomizeSeeds[runner->virtualRandomizeSeedCursor];
    runner->virtualRandomizeSeedCursor++;
    return true;
}

void Runner_noteRandomizeSeed(Runner* runner, uint32_t seed) {
    if (runner == nullptr || !runner->timeEventRecordingEnabled) return;
    arrput(runner->observedRandomizeSeeds, seed);
}

void Runner_clearObservedRandomizeSeeds(Runner* runner) {
    if (runner == nullptr) return;
    arrsetlen(runner->observedRandomizeSeeds, 0);
}

void Runner_clearVirtualTimeState(Runner* runner) {
    if (runner == nullptr) return;
    arrfree(runner->virtualAudioPositions);
    runner->virtualAudioPositions = nullptr;
    runner->virtualAudioPositionsActive = false;
    arrfree(runner->virtualRandomizeSeeds);
    runner->virtualRandomizeSeeds = nullptr;
    runner->virtualRandomizeSeedCursor = 0;
    arrfree(runner->observedRandomizeSeeds);
    runner->observedRandomizeSeeds = nullptr;
    runner->timeEventRecordingEnabled = false;
    runner->virtualTimeEnabled = false;
    runner->virtualTimeFrameLocked = false;
    runner->virtualOsTimeMs = 0.0;
    runner->virtualSessionNanos = 0.0;
    runner->virtualTimeReleaseRealtimeNanos = 0;
    runner->virtualTimeReleaseMonotonicNanos = 0;
}
