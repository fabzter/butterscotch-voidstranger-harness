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

    repeat(arrlen(runner->virtualAudioPositions), i) {
        const AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == soundOrInstance || position->soundIndex == soundOrInstance) {
            if (outPlaying != nullptr) *outPlaying = position->playing;
            return true;
        }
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

    if (!found) {
        AudioTrackPosition position = {
            .instanceId = soundOrInstance,
            .soundIndex = soundOrInstance,
            .positionSeconds = positionSeconds,
            .playing = true,
        };
        arrput(runner->virtualAudioPositions, position);
    }
}


void Runner_virtualAudioVoiceStarted(Runner* runner, int32_t instanceId, int32_t soundIndex, float positionSeconds) {
    if (runner == nullptr || !runner->virtualAudioPositionsActive || instanceId < 0) return;
    repeat(arrlen(runner->virtualAudioPositions), i) {
        AudioTrackPosition* position = &runner->virtualAudioPositions[i];
        if (position->instanceId == instanceId) {
            position->soundIndex = soundIndex;
            position->positionSeconds = positionSeconds;
            position->playing = true;
            return;
        }
    }
    AudioTrackPosition position = {
        .instanceId = instanceId,
        .soundIndex = soundIndex,
        .positionSeconds = positionSeconds,
        .playing = true,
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
