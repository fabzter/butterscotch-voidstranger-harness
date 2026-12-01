#include "runner.h"
#include "gettime.h"

#include "stb_ds.h"

#include <math.h>
#include <string.h>

// Virtual time is a per-frame data channel, never a pacing constraint. While a
// recorded frame is locked in, the sim observes exactly that frame's delta and
// epoch snapshot. When playback exhausts, the same virtual epoch/session clocks
// continue free-running from their last virtual values; this avoids a backward
// or forward jump into the host clock during post-playback continuation.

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
        if (runner->virtualTimeFrameLocked) return runner->virtualSessionNanos;
        uint64_t now = nowNanos();
        uint64_t elapsed = now >= runner->virtualTimeReleaseMonotonicNanos
            ? now - runner->virtualTimeReleaseMonotonicNanos
            : 0;
        return (uint64_t) (runner->virtualSessionNanos + (double) elapsed);
    }
    if (runner == nullptr) return nowNanos();
    return nowNanos() - runner->gameStartTime;
}

double Runner_virtualTimeBase(const Runner* runner) {
    if (runner == nullptr || !runner->virtualTimeEnabled) return NAN;
    return Runner_osTimeMs(runner);
}

void Runner_setVirtualTimeEnvironment(Runner* runner, double deltaTimeUs, double osTimeMs,
    const AudioTrackPosition* positions, size_t positionCount) {
    if (runner == nullptr) return;

    runner->deltaTime = (GMLReal) deltaTimeUs;
    runner->virtualTimeEnabled = true;
    runner->virtualTimeFrameLocked = true;
    runner->virtualOsTimeMs = osTimeMs;
    if (deltaTimeUs > 0.0) {
        runner->virtualSessionNanos += deltaTimeUs * 1000.0;
    }

    arrsetlen(runner->virtualAudioPositions, 0);
    if (positions != nullptr) {
        repeat(positionCount, i) {
            arrput(runner->virtualAudioPositions, positions[i]);
        }
    }
    runner->virtualAudioPositionsActive = true;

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
        };
        arrput(runner->virtualAudioPositions, position);
    }
}

void Runner_clearVirtualTimeState(Runner* runner) {
    if (runner == nullptr) return;
    arrfree(runner->virtualAudioPositions);
    runner->virtualAudioPositions = nullptr;
    runner->virtualAudioPositionsActive = false;
    runner->virtualTimeEnabled = false;
    runner->virtualTimeFrameLocked = false;
    runner->virtualOsTimeMs = 0.0;
    runner->virtualSessionNanos = 0.0;
    runner->virtualTimeReleaseRealtimeNanos = 0;
    runner->virtualTimeReleaseMonotonicNanos = 0;
}
