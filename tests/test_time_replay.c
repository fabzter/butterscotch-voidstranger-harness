#include "input_recording.h"
#include "runner.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// input_recording.c links against the engine logging facade; tests provide the
// platform sink normally supplied by the CLI backend.
void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

#define CHECK_INT64(expected, actual, message) \
    do { \
        int64_t e_ = (expected); \
        int64_t a_ = (actual); \
        if (e_ != a_) { \
            fprintf(stderr, "FAIL %s:%d: %s (expected %lld, got %lld)\n", __FILE__, __LINE__, message, (long long) e_, (long long) a_); \
            failures++; \
        } \
    } while (0)

#define CHECK_DOUBLE(expected, actual, message) \
    do { \
        double e_ = (expected); \
        double a_ = (actual); \
        if (e_ != a_) { \
            fprintf(stderr, "FAIL %s:%d: %s (expected %.17g, got %.17g)\n", __FILE__, __LINE__, message, e_, a_); \
            failures++; \
        } \
    } while (0)

#define CHECK_FLOAT(expected, actual, message) \
    do { \
        float e_ = (expected); \
        float a_ = (actual); \
        if (e_ != a_) { \
            fprintf(stderr, "FAIL %s:%d: %s (expected %.9g, got %.9g)\n", __FILE__, __LINE__, message, (double) e_, (double) a_); \
            failures++; \
        } \
    } while (0)

// Deterministic fake backend: two voices in frames 0/2, one in frame 1. The
// second voice is paused in frame 0 so lifecycle state is distinct from mere
// presence in the active-voice table.
static int fakeAudioFrame = 0;

static int32_t fakeGetTrackPositions(AudioSystem* audio, AudioTrackPosition* outPositions, int32_t maxPositions) {
    (void) audio;
    static const float positions[3][2] = {
        { 0.5f, 12.25f },
        { 1.75f, 0.0f },
        { 3.5f, 15.125f },
    };
    static const bool playing[3][2] = {
        { true, false },
        { false, false },
        { true, true },
    };
    static const bool looping[3][2] = {
        { true, false },
        { false, false },
        { true, true },
    };
    static const float gains[3][2] = {
        { 0.8f, 0.4f },
        { 0.6f, 0.0f },
        { 0.7f, 0.5f },
    };
    static const float pitches[3][2] = {
        { 1.0f, 0.75f },
        { 1.1f, 0.0f },
        { 0.9f, 1.25f },
    };
    static const int32_t counts[3] = { 2, 1, 2 };
    int frame = fakeAudioFrame;
    if (frame < 0) frame = 0;
    if (frame > 2) frame = 2;
    int32_t count = counts[frame];
    if (outPositions != nullptr) {
        for (int32_t i = 0; i < count && i < maxPositions; i++) {
            outPositions[i].instanceId = 100000 + i;
            outPositions[i].soundIndex = 7 + i;
            outPositions[i].positionSeconds = positions[frame][i];
            outPositions[i].playing = playing[frame][i];
            outPositions[i].looping = looping[frame][i];
            outPositions[i].gain = gains[frame][i];
            outPositions[i].pitch = pitches[frame][i];
            bool fadeActive = (frame == 0 || frame == 2) && i == 0;
            outPositions[i].fadeStartGain = fadeActive ? gains[frame][i] : 0.0f;
            outPositions[i].fadeTargetGain = fadeActive ? (frame == 0 ? 0.2f : 0.1f) : 0.0f;
            outPositions[i].fadeTimeRemainingSeconds = fadeActive ? (frame == 0 ? 2.0f : 3.0f) : 0.0f;
            outPositions[i].fadeTotalTimeSeconds = fadeActive ? (frame == 0 ? 2.0f : 4.0f) : 0.0f;
        }
    }
    return count;
}

static float fakeSetGainValues[8];
static uint32_t fakeSetGainTimesMs[8];
static int32_t fakeSetGainCallCount = 0;

static void fakeSetSoundGain(AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs) {
    (void) audio;
    (void) soundOrInstance;
    if (fakeSetGainCallCount < 8) {
        fakeSetGainValues[fakeSetGainCallCount] = gain;
        fakeSetGainTimesMs[fakeSetGainCallCount] = timeMs;
    }
    fakeSetGainCallCount++;
}

static AudioSystemVtable fakeAudioVtable = {
    .getTrackPositions = fakeGetTrackPositions,
    .setSoundGain = fakeSetSoundGain,
};

static void initTimeSourceRunner(Runner* runner, AudioSystem* audio) {
    memset(runner, 0, sizeof(*runner));
    runner->audioSystem = audio;
    runner->virtualTimeEnabled = true;
    runner->virtualTimeFrameLocked = true;
}

static void checkRandomMatchesSeed(const Runner* runner, uint32_t seed, const char* message) {
    Random expected = Random_create(seed);
    CHECK_INT64((int64_t) seed, (int64_t) runner->initialRandomSeed, message);
    CHECK_TRUE(memcmp(runner->random.state, expected.state, sizeof(expected.state)) == 0,
        "runner random state is exactly reseeded from boot provenance");
    CHECK_INT64((int64_t) expected.index, (int64_t) runner->random.index,
        "runner random index is exactly reseeded from boot provenance");
}

static char* readTextFile(const char* path) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size < 0) {
        fclose(file);
        return nullptr;
    }
    char* text = (char*) malloc((size_t) size + 1);
    size_t bytesRead = fread(text, 1, (size_t) size, file);
    fclose(file);
    if (bytesRead != (size_t) size) {
        free(text);
        return nullptr;
    }
    text[size] = '\0';
    return text;
}

static bool writeTextFile(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    if (file == nullptr) return false;
    size_t length = strlen(text);
    bool ok = fwrite(text, 1, length, file) == length;
    fclose(file);
    return ok;
}

static void expectInvalidTimeRecording(const char* label, const char* contents) {
    const char* path = "test_time_recording_invalid.json";
    CHECK_TRUE(writeTextFile(path, contents), "malformed time fixture write succeeds");
    TimeRecording* invalid = TimeRecording_tryCreatePlayer(path, nullptr);
    CHECK_TRUE(invalid == nullptr, label);
    if (invalid != nullptr) TimeRecording_free(invalid);
    remove(path);
}

static const char* VALID_INIT_OBJECT = "{\"deltaTime_us\":0,\"os_time_ms\":1,\"session_time_ns\":0,\"audio_track_positions\":[],\"randomize_seeds\":[]}";

static void expectInvalidFrame(const char* label, const char* frameObject) {
    char contents[8192];
    snprintf(contents, sizeof(contents), "{\"version\":2,\"init\":%s,\"frames\":{\"0\":%s}}\n", VALID_INIT_OBJECT, frameObject);
    expectInvalidTimeRecording(label, contents);
}

static void checkAppliedFrame(const Runner* runner, int frame, double deltaTimeUs, double osTimeMs, uint64_t sessionTimeNs) {
    CHECK_DOUBLE(deltaTimeUs, (double) runner->deltaTime, "replayed deltaTime matches the recorded frame, not wall clock");
    CHECK_DOUBLE(osTimeMs, Runner_osTimeMs(runner), "replayed os time matches the recorded frame, not wall clock");
    CHECK_INT64((int64_t) sessionTimeNs, (int64_t) Runner_sessionTimeNanos(runner), "session time round-trips exactly");
    CHECK_DOUBLE((int64_t) sessionTimeNs / 1000000.0, Runner_currentTimeMs(runner), "current_time backing value round-trips exactly");
    CHECK_DOUBLE((int64_t) sessionTimeNs / 1000.0, Runner_getTimerUs(runner), "get_timer backing value round-trips exactly");
    CHECK_DOUBLE(osTimeMs, Runner_virtualTimeBase(runner), "virtual time base exposes the replayed frame time");

    float position = -1.0f;
    CHECK_TRUE(Runner_virtualAudioTrackPosition(runner, 100000, &position), "virtual audio positions are active");
    static const float expectedFirst[3] = { 0.5f, 1.75f, 3.5f };
    CHECK_FLOAT(expectedFirst[frame], position, "first track position round-trips by instance id");

    position = -1.0f;
    CHECK_TRUE(Runner_virtualAudioTrackPosition(runner, 7, &position), "virtual audio lookup accepts a sound index");
    CHECK_FLOAT(expectedFirst[frame], position, "first track position round-trips by sound index");

    bool playing = true;
    static const bool expectedFirstPlaying[3] = { true, false, true };
    CHECK_TRUE(Runner_virtualAudioIsPlaying(runner, 100000, &playing), "virtual audio lifecycle is active");
    CHECK_TRUE(playing == expectedFirstPlaying[frame], "first voice lifecycle round-trips exactly");

    playing = true;
    CHECK_TRUE(Runner_virtualAudioIsPlaying(runner, 100001, &playing), "missing voice lifecycle remains authoritative");
    if (frame == 1) {
        CHECK_TRUE(!playing, "voice absent from the next recorded frame virtualizes its ended state");
    } else {
        static const bool expectedSecondPlaying[3] = { false, false, true };
        CHECK_TRUE(playing == expectedSecondPlaying[frame], "second voice lifecycle/paused state round-trips exactly");
    }
}

static void expectSeeds(Runner* runner, const uint32_t* expected, int count, const char* message) {
    for (int i = 0; i < count; i++) {
        uint32_t seed = 0;
        CHECK_TRUE(Runner_consumeVirtualRandomizeSeed(runner, &seed), message);
        CHECK_INT64(expected[i], seed, "recorded randomize seed replays exactly and in order");
    }
    uint32_t extra = 0;
    CHECK_TRUE(!Runner_consumeVirtualRandomizeSeed(runner, &extra), "randomize seed stream is exhausted after recorded events");
}

int main(void) {
    // Explicit-id handback realization must preserve the uninterrupted lane's
    // allocator value. The first ids exercise the exact +2/voice invariant;
    // a future handle only advances the counter when collision avoidance requires it.
    CHECK_INT64(6, AudioSystem_reconcileNextInstanceCounterAfterRealization(6, 100004, 100000),
        "explicit voice realization preserves the uninterrupted next-instance counter");
    CHECK_INT64(20, AudioSystem_reconcileNextInstanceCounterAfterRealization(20, 100000, 100000),
        "explicit realization does not consume a fresh id even for the first virtual voice");
    CHECK_INT64(42, AudioSystem_reconcileNextInstanceCounterAfterRealization(20, 100040, 100000),
        "explicit realization advances the counter only enough to avoid collisions");

    // Restore handback reapplies the current scalar gain immediately, then
    // continues the original linear ramp for only its remaining milliseconds.
    fakeSetGainCallCount = 0;
    AudioSystem fakeAudio = { .vtable = &fakeAudioVtable };
    AudioTrackPosition handbackVoice = {
        .instanceId = 100000,
        .soundIndex = 7,
        .gain = 0.42f,
        .fadeStartGain = 0.2f,
        .fadeTargetGain = 0.8f,
        .fadeTimeRemainingSeconds = 1.25f,
        .fadeTotalTimeSeconds = 3.0f,
    };
    AudioTrackPosition_applyHandbackGain(&fakeAudio, 100000, &handbackVoice);
    CHECK_INT64(2, fakeSetGainCallCount, "handback gain realization emits current-gain then ramp-target calls");
    CHECK_FLOAT(0.42f, fakeSetGainValues[0], "handback first restores the advanced current gain");
    CHECK_INT64(0, fakeSetGainTimesMs[0], "handback current gain is applied immediately");
    CHECK_FLOAT(0.8f, fakeSetGainValues[1], "handback continues toward the recorded fade target");
    CHECK_INT64(1250, fakeSetGainTimesMs[1], "handback preserves only the remaining fade milliseconds");

    // Restore handback must advance the frame-start virtual voice table by the
    // terminal recorded virtual delta, not by the host fast-forward wall-clock
    // cost already overwritten into runner->deltaTime. The 500 us host value
    // versus 16666.5 us recorded value makes this test fail under the R3 bug.
    Runner handbackAdvanceRunner;
    memset(&handbackAdvanceRunner, 0, sizeof(handbackAdvanceRunner));
    handbackAdvanceRunner.deltaTime = 500;
    handbackAdvanceRunner.virtualAudioPositionsActive = true;
    AudioTrackPosition handbackAdvanceVoice = {
        .instanceId = 100010,
        .soundIndex = 7,
        .positionSeconds = 2.0f,
        .playing = true,
        .looping = true,
        .gain = 0.7f,
        .pitch = 1.0f,
        .fadeStartGain = 0.7f,
        .fadeTargetGain = 0.1f,
        .fadeTimeRemainingSeconds = 3.0f,
        .fadeTotalTimeSeconds = 4.0f,
    };
    arrput(handbackAdvanceRunner.virtualAudioPositions, handbackAdvanceVoice);
    TimeFrame terminalHandbackFrame = {0};
    terminalHandbackFrame.deltaTimeUs = 16666.5;
    TimeRecording handbackPlayback = {0};
    handbackPlayback.isPlayback = true;
    handbackPlayback.playbackFrames = &terminalHandbackFrame;
    handbackPlayback.playbackFrameCount = 1;
    AudioTrackPosition* advanced = TimeRecording_copyHandbackAudioPositions(&handbackPlayback, &handbackAdvanceRunner);
    CHECK_TRUE(arrlen(advanced) == 1, "handback copy preserves the terminal virtual voice");
    if (arrlen(advanced) == 1) {
        CHECK_TRUE(fabsf(advanced[0].positionSeconds - 2.0166665f) < 0.0001f,
            "handback advancement uses terminal recorded delta rather than host fast-forward delta");
        CHECK_TRUE(fabsf(advanced[0].fadeTimeRemainingSeconds - 2.9833335f) < 0.0001f,
            "handback fade advancement uses terminal recorded delta rather than host fast-forward delta");
    }
    arrfree(advanced);
    advanced = TimeRecording_copyHandbackAudioPositions(nullptr, &handbackAdvanceRunner);
    CHECK_TRUE(arrlen(advanced) == 1, "handback copy fallback still snapshots the virtual voice");
    if (arrlen(advanced) == 1) {
        CHECK_TRUE(fabsf(advanced[0].positionSeconds - 2.0005f) < 0.0001f,
            "non-playback handback fallback uses the nonnegative runner delta");
    }
    arrfree(advanced);
    handbackAdvanceRunner.deltaTime = -1000;
    advanced = TimeRecording_copyHandbackAudioPositions(nullptr, &handbackAdvanceRunner);
    CHECK_TRUE(arrlen(advanced) == 1, "negative fallback still snapshots the virtual voice");
    if (arrlen(advanced) == 1) {
        CHECK_FLOAT(2.0f, advanced[0].positionSeconds, "negative handback fallback delta clamps to zero");
        CHECK_FLOAT(3.0f, advanced[0].fadeTimeRemainingSeconds, "negative handback fallback fade delta clamps to zero");
    }
    arrfree(advanced);
    Runner_clearVirtualTimeState(&handbackAdvanceRunner);

    static const double deltaSequence[3] = { 16666.25, 33333.5, 123456.75 };
    static const double osSequence[3] = {
        1764480000000.125,
        1764480000016.625,
        1764480000049.75,
    };
    static const uint64_t sessionSequence[3] = {
        1500000123,
        1533333654,
        1656790304,
    };
    static const double initOsTime = 1764479999900.5;
    static const double initDelta = 987.25;

    AudioSystem audio = {0};
    audio.vtable = &fakeAudioVtable;
    static Sound fakeSounds[9] = {0};
    fakeSounds[7].audioGroup = 1;
    fakeSounds[8].audioGroup = 2;
    static DataWin fakeDataWin = {0};
    fakeDataWin.sond.count = 9;
    fakeDataWin.sond.sounds = fakeSounds;
    audio.dw = &fakeDataWin;
    arrput(audio.audioGroups, &fakeDataWin);

    Runner source;
    initTimeSourceRunner(&source, &audio);
    static const uint32_t bootRandomSeed = 424242u;
    source.initialRandomSeed = bootRandomSeed;
    source.random = Random_create(bootRandomSeed);

    // Standalone newline-delimited frame API. Values intentionally jump
    // discontinuously; replay must treat them as data rather than deriving them
    // from elapsed host time.
    FILE* stream = tmpfile();
    CHECK_TRUE(stream != nullptr, "tmpfile must open");
    if (stream == nullptr) return 1;
    for (int frame = 0; frame < 3; frame++) {
        fakeAudioFrame = frame;
        source.deltaTime = (GMLReal) deltaSequence[frame];
        source.virtualOsTimeMs = osSequence[frame];
        source.virtualSessionNanos = (double) sessionSequence[frame];
        CHECK_TRUE(TimeRecording_writeFrame(stream, &source), "TimeRecording_writeFrame succeeds");
    }
    rewind(stream);

    Runner streamDest;
    memset(&streamDest, 0, sizeof(streamDest));
    for (int frame = 0; frame < 3; frame++) {
        CHECK_TRUE(TimeRecording_readFrame(stream, &streamDest), "TimeRecording_readFrame succeeds");
        checkAppliedFrame(&streamDest, frame, deltaSequence[frame], osSequence[frame], sessionSequence[frame]);
    }
    fclose(stream);
    Runner_clearVirtualTimeState(&streamDest);

    // Exercise the versioned dense time-log container, including the bootstrap
    // environment that owns global init/Game Start/Room Start before frame 0.
    const char* timePath = "test_time_recording.json";
    TimeRecording* recorder = TimeRecording_createRecorder(timePath);
    fakeAudioFrame = 0;
    source.deltaTime = (GMLReal) initDelta;
    source.virtualOsTimeMs = initOsTime;
    source.virtualSessionNanos = 0.0;
    TimeRecording_prepareInit(recorder, &source);
    CHECK_TRUE(source.timeEventRecordingEnabled, "init recording observes entropy events");
    // Simulated Game Start entropy event: obj_game Create calls randomize() in
    // Void Stranger before stepped frame zero.
    Runner_noteRandomizeSeed(&source, 777);
    TimeRecording_finishInit(recorder, &source);

    for (int frame = 0; frame < 3; frame++) {
        fakeAudioFrame = frame;
        source.deltaTime = (GMLReal) deltaSequence[frame];
        source.virtualOsTimeMs = osSequence[frame];
        source.virtualSessionNanos = (double) sessionSequence[frame];
        TimeRecording_processFrame(recorder, &source, frame);
        if (frame == 0) Runner_noteRandomizeSeed(&source, 111);
        if (frame == 2) {
            Runner_noteRandomizeSeed(&source, 222);
            Runner_noteRandomizeSeed(&source, 333);
        }
        TimeRecording_finishFrame(recorder, &source);
        if (frame == 0) {
            // Paused/non-stepped iterations do not create a new time frame.
            // Finalizing them must not erase the entropy already recorded for
            // the preceding stepped frame.
            TimeRecording_finishFrame(recorder, &source);
            TimeRecording_finishFrame(recorder, &source);
            CHECK_TRUE(arrlen(recorder->recordedFrames) == 1, "paused regression setup still has one recorded frame");
            if (arrlen(recorder->recordedFrames) == 1) {
                CHECK_TRUE(arrlen(recorder->recordedFrames[0].randomizeSeeds) == 1,
                    "paused/non-stepped iterations preserve prior frame entropy");
                if (arrlen(recorder->recordedFrames[0].randomizeSeeds) == 1) {
                    CHECK_INT64(111, recorder->recordedFrames[0].randomizeSeeds[0], "paused iterations preserve the exact prior seed");
                }
            }
        }
    }
    CHECK_TRUE(TimeRecording_save(recorder), "TimeRecording_save succeeds");
    TimeRecording_free(recorder);

    char* validLog = readTextFile(timePath);
    CHECK_TRUE(validLog != nullptr, "time log reads back");
    if (validLog != nullptr) {
        CHECK_TRUE(strstr(validLog, "\"version\":2") != nullptr, "time log is version 2");
        CHECK_TRUE(strstr(validLog, "\"boot\"") != nullptr, "time log writes boot RNG provenance");
        CHECK_TRUE(strstr(validLog, "\"initial_rng_seed\":424242") != nullptr,
            "time log boot provenance contains the exact initial random seed");
        CHECK_TRUE(strstr(validLog, "\"init\"") != nullptr, "time log writes the init/bootstrap time frame");
        CHECK_TRUE(strstr(validLog, "\"session_time_ns\"") != nullptr, "time log writes exact session time");
        CHECK_TRUE(strstr(validLog, "\"playing\"") != nullptr, "time log writes audio lifecycle state");
        CHECK_TRUE(strstr(validLog, "\"gain\"") != nullptr, "time log writes per-voice gain state");
        CHECK_TRUE(strstr(validLog, "\"pitch\"") != nullptr, "time log writes per-voice pitch state");
        CHECK_TRUE(strstr(validLog, "\"randomize_seeds\"") != nullptr, "time log writes randomize entropy events");
        CHECK_TRUE(strstr(validLog, "\"fade_start_gain\"") != nullptr, "time log writes fade ramp start gain");
        CHECK_TRUE(strstr(validLog, "\"fade_time_remaining_seconds\"") != nullptr, "time log writes fade ramp remaining time");
        free(validLog);
    }

    uint32_t roundTripBootSeed = 0;
    CHECK_TRUE(TimeRecording_tryReadInitialRandomSeed(timePath, &roundTripBootSeed),
        "startup boot-seed probe accepts the recorded v2 boot section");
    CHECK_INT64((int64_t) bootRandomSeed, (int64_t) roundTripBootSeed,
        "startup boot-seed probe round-trips the exact seed");

    TimeRecording* playback = TimeRecording_createPlayer(timePath, nullptr);
    CHECK_TRUE(TimeRecording_isPlaybackActive(playback), "time playback starts active");
    Runner dest;
    memset(&dest, 0, sizeof(dest));
    dest.audioSystem = &audio;

    // Game Start regression: before frame zero, the init environment is already
    // virtualized and its entropy event is authoritative.
    TimeRecording_prepareInit(playback, &dest);
    checkRandomMatchesSeed(&dest, bootRandomSeed,
        "playback reseeds the runner from boot RNG provenance before Game Start");
    CHECK_TRUE(dest.randomizeEntropyEnabled, "v2 boot provenance enables live randomize replay semantics");
    CHECK_DOUBLE(initDelta, (double) dest.deltaTime, "init delta is virtualized before Game Start");
    CHECK_DOUBLE(initOsTime, Runner_osTimeMs(&dest), "init os time is virtualized before Game Start");
    CHECK_INT64(0, (int64_t) Runner_sessionTimeNanos(&dest), "init session time starts at the recorded zero base");
    static const uint32_t initSeeds[] = { 777 };
    expectSeeds(&dest, initSeeds, 1, "init randomize seed is available before Game Start");
    TimeRecording_finishInit(playback, &dest);

    for (int frame = 0; frame < 3; frame++) {
        TimeRecording_processFrame(playback, &dest, frame);
        checkAppliedFrame(&dest, frame, deltaSequence[frame], osSequence[frame], sessionSequence[frame]);
        if (frame == 0) {
            static const uint32_t seeds[] = { 111 };
            expectSeeds(&dest, seeds, 1, "frame-zero randomize seed is available");
            float scalar = 0.0f;
            CHECK_TRUE(Runner_virtualAudioGetGain(&dest, 100000, &scalar), "virtual per-voice gain is authoritative");
            CHECK_FLOAT(0.8f, scalar, "recorded per-voice gain round-trips exactly");
            CHECK_TRUE(Runner_virtualAudioGetPitch(&dest, 100000, &scalar), "virtual per-voice pitch is authoritative");
            CHECK_FLOAT(1.0f, scalar, "recorded per-voice pitch round-trips exactly");
            CHECK_TRUE(arrlen(dest.virtualAudioPositions) > 0, "virtual audio table is populated for fade inspection");
            if (arrlen(dest.virtualAudioPositions) > 0) {
                AudioTrackPosition* voice = &dest.virtualAudioPositions[0];
                CHECK_TRUE(AudioTrackPosition_hasActiveFade(voice), "recorded active fade round-trips into the virtual table");
                CHECK_FLOAT(0.8f, voice->fadeStartGain, "fade start gain round-trips exactly");
                CHECK_FLOAT(0.2f, voice->fadeTargetGain, "fade target gain round-trips exactly");
                CHECK_FLOAT(2.0f, voice->fadeTimeRemainingSeconds, "fade remaining time round-trips exactly");
                CHECK_FLOAT(2.0f, voice->fadeTotalTimeSeconds, "fade total time round-trips exactly");
            }
            Runner_virtualAudioSetGain(&dest, 100000, 0.33f, 0);
            Runner_virtualAudioSetPitch(&dest, 7, 1.5f);
            CHECK_TRUE(Runner_virtualAudioGetGain(&dest, 100000, &scalar), "mutated virtual gain remains readable");
            CHECK_FLOAT(0.33f, scalar, "instance-handle gain mutation updates the virtual table");
            CHECK_TRUE(Runner_virtualAudioGetPitch(&dest, 100000, &scalar), "mutated virtual pitch remains readable");
            CHECK_FLOAT(1.5f, scalar, "sound-asset pitch mutation reaches the matching virtual voice");
            if (arrlen(dest.virtualAudioPositions) > 0) {
                CHECK_TRUE(!AudioTrackPosition_hasActiveFade(&dest.virtualAudioPositions[0]),
                    "immediate gain mutation clears a prior virtual fade");
                Runner_virtualAudioSetGain(&dest, 100000, 0.9f, 1000);
                AudioTrackPosition* voice = &dest.virtualAudioPositions[0];
                CHECK_TRUE(AudioTrackPosition_hasActiveFade(voice), "timed gain mutation creates a virtual fade");
                CHECK_FLOAT(0.33f, voice->fadeStartGain, "timed fade starts at the current scalar gain");
                CHECK_FLOAT(0.9f, voice->fadeTargetGain, "timed fade target is exact");
                CHECK_FLOAT(1.0f, voice->fadeTimeRemainingSeconds, "timed fade remaining time starts at full duration");
                CHECK_FLOAT(1.0f, voice->fadeTotalTimeSeconds, "timed fade total time is exact");
            }
        } else if (frame == 1) {
            expectSeeds(&dest, nullptr, 0, "frame without randomize has no entropy events");

            // Multi-voice sound-asset lifecycle: the first voice of sound 7 is
            // paused in frame one, but a later playing voice of the same asset
            // must make audio_is_playing(sound) true, matching backend OR
            // semantics. Exact instance-handle checks (the backing semantics
            // for audio_exists(instance_handle)) remain per-voice.
            AudioTrackPosition laterVoice = {
                .instanceId = 100002,
                .soundIndex = 7,
                .positionSeconds = 0.25f,
                .playing = true,
            };
            arrput(dest.virtualAudioPositions, laterVoice);
            bool lifecycle = false;
            CHECK_TRUE(Runner_virtualAudioIsPlaying(&dest, 7, &lifecycle), "sound-asset lifecycle query is virtualized");
            CHECK_TRUE(lifecycle, "sound-asset lifecycle ORs across multiple voices");
            CHECK_TRUE(!Runner_audioExists(&dest, 100000), "audio_exists virtualizes a paused instance handle as false");
            CHECK_TRUE(Runner_audioExists(&dest, 100002), "audio_exists virtualizes a playing instance handle as true");
            CHECK_TRUE(!Runner_audioExists(&dest, 100099), "audio_exists virtualizes an absent instance handle as false");
            CHECK_TRUE(Runner_audioExists(&dest, 7), "audio_exists still treats a valid sound asset as existing");

            // Group stop virtualization: group 1 owns sound 7, group 2 owns
            // sound 8. Stopping group 1 must remove only group-1 virtual voices.
            AudioTrackPosition otherGroupVoice = {
                .instanceId = 100003,
                .soundIndex = 8,
                .positionSeconds = 2.0f,
                .playing = true,
            };
            arrput(dest.virtualAudioPositions, otherGroupVoice);
            Runner_virtualAudioStopGroup(&dest, 1);
            lifecycle = true;
            CHECK_TRUE(Runner_virtualAudioIsPlaying(&dest, 7, &lifecycle), "group-stopped sound lifecycle remains virtualized");
            CHECK_TRUE(!lifecycle, "audio_group_stop_all removes same-group virtual voices immediately");
            lifecycle = false;
            CHECK_TRUE(Runner_virtualAudioIsPlaying(&dest, 8, &lifecycle), "other-group sound lifecycle remains virtualized");
            CHECK_TRUE(lifecycle, "audio_group_stop_all leaves other-group virtual voices intact");
        } else {
            static const uint32_t seeds[] = { 222, 333 };
            expectSeeds(&dest, seeds, 2, "multiple randomize seeds preserve ordering");
        }
        TimeRecording_finishFrame(playback, &dest);
    }

    // Exhaustion must not jump back to the host clock: playback hands off to a
    // free-running continuation whose base is the last recorded virtual time.
    TimeRecording_processFrame(playback, &dest, 3);
    CHECK_TRUE(!TimeRecording_isPlaybackActive(playback), "time playback ends after the dense frame range");
    double continuedTime = Runner_osTimeMs(&dest);
    CHECK_TRUE(continuedTime >= osSequence[2], "virtual clock continues from the recorded base after playback");
    CHECK_TRUE(Runner_sessionTimeNanos(&dest) >= sessionSequence[2], "virtual session clock continues from the recorded base after playback");
    TimeRecording_free(playback);
    Runner_clearVirtualTimeState(&dest);

    // Deterministic continuation carries both the cursor and the fade ramp over
    // the terminal frame delta. The fade integrator uses the desktop loop's
    // 100 ms per-frame cap while the cursor uses the full recorded delta.
    TimeRecording* deterministicPlayback = TimeRecording_createPlayer(timePath, nullptr);
    CHECK_TRUE(deterministicPlayback != nullptr, "deterministic-continuation playback opens the v2 log");
    if (deterministicPlayback != nullptr) {
        Runner continuationDest;
        memset(&continuationDest, 0, sizeof(continuationDest));
        continuationDest.audioSystem = &audio;
        TimeRecording_prepareInit(deterministicPlayback, &continuationDest);
        TimeRecording_finishInit(deterministicPlayback, &continuationDest);
        for (int frame = 0; frame < 3; frame++) {
            TimeRecording_processFrame(deterministicPlayback, &continuationDest, frame);
            TimeRecording_finishFrame(deterministicPlayback, &continuationDest);
        }
        deterministicPlayback->deterministicContinuation = true;
        TimeRecording_processFrame(deterministicPlayback, &continuationDest, 3);
        AudioTrackPosition* continuedVoice = nullptr;
        repeat(arrlen(continuationDest.virtualAudioPositions), voiceIndex) {
            if (continuationDest.virtualAudioPositions[voiceIndex].instanceId == 100000) {
                continuedVoice = &continuationDest.virtualAudioPositions[voiceIndex];
            }
        }
        CHECK_TRUE(continuedVoice != nullptr, "terminal virtual voice survives deterministic continuation");
        if (continuedVoice != nullptr) {
            float expectedPosition = 3.5f + (float) (deltaSequence[2] / 1000000.0);
            float expectedGain = 0.7f + (0.1f - 0.7f) * (1.0f - (2.9f / 4.0f));
            CHECK_TRUE(fabsf(continuedVoice->positionSeconds - expectedPosition) < 0.0001f,
                "deterministic continuation advances the virtual cursor by the terminal frame delta");
            CHECK_TRUE(fabsf(continuedVoice->fadeTimeRemainingSeconds - 2.9f) < 0.0001f,
                "deterministic continuation advances fade time by the capped backend delta");
            CHECK_TRUE(fabsf(continuedVoice->gain - expectedGain) < 0.0001f,
                "deterministic continuation linearly advances the fade gain");
            CHECK_FLOAT(4.0f, continuedVoice->fadeTotalTimeSeconds, "fade total time survives deterministic continuation");
        }
        TimeRecording_free(deterministicPlayback);
        Runner_clearVirtualTimeState(&continuationDest);
    }

    // `--seed` remains exact upstream-compatibility mode: even when replaying a
    // new v2 artifact that carries boot provenance, fixed-seed playback does not
    // reseed from the log and does not revive randomize().
    TimeRecording* fixedPlayback = TimeRecording_createPlayer(timePath, nullptr);
    CHECK_TRUE(fixedPlayback != nullptr, "fixed-seed compatibility playback opens the v2 log");
    if (fixedPlayback != nullptr) {
        static const uint32_t explicitSeed = 1337u;
        Runner fixedDest;
        memset(&fixedDest, 0, sizeof(fixedDest));
        fixedDest.initialRandomSeed = explicitSeed;
        fixedDest.random = Random_create(explicitSeed);
        fixedDest.fixedSeedMode = true;
        fixedDest.randomizeEntropyEnabled = false;
        TimeRecording_prepareInit(fixedPlayback, &fixedDest);
        checkRandomMatchesSeed(&fixedDest, explicitSeed,
            "--seed playback keeps the explicit fixed boot seed instead of log provenance");
        CHECK_TRUE(!fixedDest.randomizeEntropyEnabled, "--seed playback keeps randomize dead");
        TimeRecording_finishInit(fixedPlayback, &fixedDest);
        TimeRecording_free(fixedPlayback);
        Runner_clearVirtualTimeState(&fixedDest);
    }

    // Legacy seedless v2 logs genuinely recorded dead-randomize behavior. Replay
    // must preserve that environment rather than inventing a boot seed or
    // enabling entropy their artifacts do not contain.
    const char* legacySeedlessPath = "test_time_recording_legacy_seedless.json";
    CHECK_TRUE(writeTextFile(legacySeedlessPath,
        "{\"version\":2,\"init\":{\"deltaTime_us\":0,\"os_time_ms\":1,\"session_time_ns\":0,\"audio_track_positions\":[],\"randomize_seeds\":[]},\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":17,\"session_time_ns\":16000,\"audio_track_positions\":[],\"randomize_seeds\":[]}}}\n"),
        "legacy seedless fixture write succeeds");
    TimeRecording* legacyPlayback = TimeRecording_createPlayer(legacySeedlessPath, nullptr);
    CHECK_TRUE(legacyPlayback != nullptr, "legacy seedless playback opens");
    if (legacyPlayback != nullptr) {
        static const uint32_t hostSeed = 987654u;
        Runner legacyDest;
        memset(&legacyDest, 0, sizeof(legacyDest));
        legacyDest.initialRandomSeed = hostSeed;
        legacyDest.random = Random_create(hostSeed);
        legacyDest.randomizeEntropyEnabled = true;
        TimeRecording_prepareInit(legacyPlayback, &legacyDest);
        checkRandomMatchesSeed(&legacyDest, hostSeed,
            "legacy seedless playback does not invent boot RNG provenance");
        CHECK_TRUE(!legacyDest.randomizeEntropyEnabled, "legacy seedless playback keeps randomize dead");
        TimeRecording_finishInit(legacyPlayback, &legacyDest);
        TimeRecording_free(legacyPlayback);
        Runner_clearVirtualTimeState(&legacyDest);
    }
    remove(legacySeedlessPath);

    // A legacy seedless artifact can still contain recorded randomize entropy:
    // pre-hardening seedless randomize() was live unless --seed was explicit.
    // Those seeds are artifact data and must replay in order even though the
    // artifact carries no boot RNG provenance.
    const char* legacyRandomizePath = "test_time_recording_legacy_randomize.json";
    CHECK_TRUE(writeTextFile(legacyRandomizePath,
        "{\"version\":2,\"init\":{\"deltaTime_us\":0,\"os_time_ms\":1,\"session_time_ns\":0,\"audio_track_positions\":[],\"randomize_seeds\":[411]},\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":17,\"session_time_ns\":16000,\"audio_track_positions\":[],\"randomize_seeds\":[422,433]}}}\n"),
        "legacy randomize fixture write succeeds");
    TimeRecording* legacyRandomizePlayback = TimeRecording_createPlayer(legacyRandomizePath, nullptr);
    CHECK_TRUE(legacyRandomizePlayback != nullptr, "legacy randomize playback opens");
    if (legacyRandomizePlayback != nullptr) {
        static const uint32_t hostSeed = 987654u;
        Runner legacyRandomizeDest;
        memset(&legacyRandomizeDest, 0, sizeof(legacyRandomizeDest));
        legacyRandomizeDest.initialRandomSeed = hostSeed;
        legacyRandomizeDest.random = Random_create(hostSeed);
        legacyRandomizeDest.randomizeEntropyEnabled = true;
        TimeRecording_prepareInit(legacyRandomizePlayback, &legacyRandomizeDest);
        checkRandomMatchesSeed(&legacyRandomizeDest, hostSeed,
            "legacy randomize playback does not invent boot RNG provenance");
        CHECK_TRUE(legacyRandomizeDest.randomizeEntropyEnabled,
            "legacy recorded randomize seeds enable artifact entropy replay");
        static const uint32_t initSeeds[] = { 411 };
        expectSeeds(&legacyRandomizeDest, initSeeds, 1,
            "legacy init randomize seed consumes exactly like the uninterrupted lane");
        TimeRecording_finishInit(legacyRandomizePlayback, &legacyRandomizeDest);
        TimeRecording_processFrame(legacyRandomizePlayback, &legacyRandomizeDest, 0);
        static const uint32_t frameSeeds[] = { 422, 433 };
        expectSeeds(&legacyRandomizeDest, frameSeeds, 2,
            "legacy frame randomize seeds consume in recorded order like the uninterrupted lane");
        TimeRecording_finishFrame(legacyRandomizePlayback, &legacyRandomizeDest);
        TimeRecording_free(legacyRandomizePlayback);
        Runner_clearVirtualTimeState(&legacyRandomizeDest);
    }

    const char* legacyBranchPath = "test_time_recording_legacy_randomize_branch.json";
    TimeRecording* legacyBranch = TimeRecording_createPlayer(legacyRandomizePath, legacyBranchPath);
    CHECK_TRUE(legacyBranch != nullptr, "legacy randomize playback+record opens");
    if (legacyBranch != nullptr) {
        Runner branchDest;
        memset(&branchDest, 0, sizeof(branchDest));
        branchDest.randomizeEntropyEnabled = true;
        TimeRecording_prepareInit(legacyBranch, &branchDest);
        CHECK_TRUE(branchDest.randomizeEntropyEnabled,
            "legacy randomize playback+record keeps artifact entropy replay enabled");
        CHECK_TRUE(!legacyBranch->hasInitialRandomSeed,
            "legacy randomize playback+record does not synthesize boot RNG provenance");
        TimeRecording_finishInit(legacyBranch, &branchDest);
        TimeRecording_free(legacyBranch);
        Runner_clearVirtualTimeState(&branchDest);
    }
    remove(legacyBranchPath);
    remove(legacyRandomizePath);

    // Playback+record copies the authoritative virtual audio channel rather
    // than re-reading the best-effort physical backend.
    const char* copyPath = "test_time_recording_copy.json";
    TimeRecording* branchCopy = TimeRecording_createPlayer(timePath, copyPath);
    Runner branchDest;
    memset(&branchDest, 0, sizeof(branchDest));
    TimeRecording_prepareInit(branchCopy, &branchDest);
    TimeRecording_finishInit(branchCopy, &branchDest);
    for (int frame = 0; frame < 3; frame++) {
        TimeRecording_processFrame(branchCopy, &branchDest, frame);
        TimeRecording_finishFrame(branchCopy, &branchDest);
    }
    CHECK_TRUE(TimeRecording_save(branchCopy), "playback+record time log save succeeds");
    TimeRecording_free(branchCopy);
    Runner_clearVirtualTimeState(&branchDest);

    uint32_t copiedBootSeed = 0;
    CHECK_TRUE(TimeRecording_tryReadInitialRandomSeed(copyPath, &copiedBootSeed),
        "playback+record branch artifact preserves boot RNG provenance");
    CHECK_INT64((int64_t) bootRandomSeed, (int64_t) copiedBootSeed,
        "playback+record branch artifact preserves the exact initial random seed");

    TimeRecording* copyPlayback = TimeRecording_createPlayer(copyPath, nullptr);
    CHECK_TRUE(copyPlayback != nullptr && copyPlayback->playbackFrameCount == 3, "playback+record time log round-trips its frame count");
    if (copyPlayback != nullptr && copyPlayback->playbackFrameCount == 3) {
        TimeFrame* copiedFrame = &copyPlayback->playbackFrames[0];
        CHECK_TRUE(arrlen(copiedFrame->audioTrackPositions) == 2, "playback+record preserves virtual audio position count");
        if (arrlen(copiedFrame->audioTrackPositions) == 2) {
            CHECK_FLOAT(0.5f, copiedFrame->audioTrackPositions[0].positionSeconds, "playback+record preserves first virtual audio position exactly");
            CHECK_FLOAT(12.25f, copiedFrame->audioTrackPositions[1].positionSeconds, "playback+record preserves second virtual audio position exactly");
            CHECK_TRUE(!copiedFrame->audioTrackPositions[1].playing, "playback+record preserves audio lifecycle state exactly");
            CHECK_FLOAT(0.8f, copiedFrame->audioTrackPositions[0].gain, "playback+record preserves per-voice gain exactly");
            CHECK_FLOAT(0.75f, copiedFrame->audioTrackPositions[1].pitch, "playback+record preserves per-voice pitch exactly");
        }
        CHECK_TRUE(arrlen(copiedFrame->randomizeSeeds) == 0, "unconsumed low-level seed copies remain empty in this direct API test");
    }
    TimeRecording_free(copyPlayback);
    remove(copyPath);

    // The largest representable backend fade duration rounds uint32-millisecond
    // time through float32. The schema must accept that self-produced value and
    // handback conversion must clamp rather than overflow.
    const char* maxFadePath = "test_time_recording_max_fade.json";
    CHECK_TRUE(writeTextFile(maxFadePath,
        "{\"version\":2,\"init\":{\"deltaTime_us\":0,\"os_time_ms\":1,\"session_time_ns\":0,\"audio_track_positions\":[],\"randomize_seeds\":[]},\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1,\"playing\":true,\"gain\":0.5,\"fade_start_gain\":0.5,\"fade_target_gain\":1,\"fade_time_remaining_seconds\":4294967.5,\"fade_total_time_seconds\":4294967.5}],\"randomize_seeds\":[]}}}\n"),
        "maximum-duration fade fixture write succeeds");
    TimeRecording* maxFadePlayback = TimeRecording_createPlayer(maxFadePath, nullptr);
    CHECK_TRUE(maxFadePlayback != nullptr, "maximum float32 uint32-ms fade duration remains schema-valid");
    if (maxFadePlayback != nullptr) {
        TimeFrame* maxFadeFrame = &maxFadePlayback->playbackFrames[0];
        CHECK_TRUE(arrlen(maxFadeFrame->audioTrackPositions) == 1, "maximum fade fixture has one voice");
        if (arrlen(maxFadeFrame->audioTrackPositions) == 1) {
            AudioTrackPosition* voice = &maxFadeFrame->audioTrackPositions[0];
            CHECK_TRUE(AudioTrackPosition_hasActiveFade(voice), "maximum-duration fade is active");
            CHECK_FLOAT(4294967.5f, voice->fadeTotalTimeSeconds, "maximum fade total round-trips at float32 precision");
            CHECK_INT64((int64_t) UINT32_MAX, (int64_t) AudioTrackPosition_fadeRemainingMilliseconds(voice),
                "maximum fade remaining milliseconds clamp exactly to uint32 range");
        }
        TimeRecording_free(maxFadePlayback);
    }
    remove(maxFadePath);

    // Strict malformed-input rejection.
    expectInvalidFrame("time log rejects missing deltaTime_us",
        "{\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects out-of-range deltaTime_us",
        "{\"deltaTime_us\":86400000001,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects missing session_time_ns",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects fractional session_time_ns",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10.5,\"audio_track_positions\":[],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects negative soundIndex",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":-1,\"position\":1,\"playing\":true}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects missing audio playing state",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects negative audio position",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":-0.1,\"playing\":true}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects duplicate audio instance ids",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1,\"playing\":true},{\"instanceId\":100000,\"soundIndex\":8,\"position\":2,\"playing\":true}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects non-numeric audio gain",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1,\"playing\":true,\"gain\":true}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects out-of-range audio pitch",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1,\"playing\":true,\"pitch\":1000001}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects incomplete audio fade state",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1,\"playing\":true,\"fade_start_gain\":0.1,\"fade_target_gain\":0.2}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects fade remaining time beyond total",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1,\"playing\":true,\"fade_start_gain\":0.1,\"fade_target_gain\":0.2,\"fade_time_remaining_seconds\":4,\"fade_total_time_seconds\":3}],\"randomize_seeds\":[]}");
    expectInvalidFrame("time log rejects fractional randomize seeds",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[1.5]}");
    expectInvalidFrame("time log rejects out-of-range randomize seeds",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[4294967296]}");
    expectInvalidFrame("time log rejects unknown frame keys",
        "{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[],\"pinned\":true}");

    expectInvalidTimeRecording("time log rejects missing init section",
        "{\"version\":2,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects empty frames object",
        "{\"version\":2,\"init\":{\"deltaTime_us\":0,\"os_time_ms\":1,\"session_time_ns\":0,\"audio_track_positions\":[],\"randomize_seeds\":[]},\"frames\":{}}\n");
    expectInvalidTimeRecording("time log rejects sparse frame maps",
        "{\"version\":2,\"init\":{\"deltaTime_us\":0,\"os_time_ms\":1,\"session_time_ns\":0,\"audio_track_positions\":[],\"randomize_seeds\":[]},\"frames\":{\"1\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"session_time_ns\":10,\"audio_track_positions\":[],\"randomize_seeds\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects v1 as superseded incompatible format",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[]}}}\n");


    // ===[ Checkpoint time-log reload (R7) ]===
    // Branch-A checkpoint artifact: init frame with entropy event 555 plus
    // boot RNG provenance, then 100 dense frames whose per-frame identity
    // marker is deltaTimeUs = 16000 + 100*i. Frame zero carries entropy 444.
    const char* reloadTimeCheckpointPath = "test_time_reload_checkpoint.json";
    const char* reloadTimeLivePath = "test_time_reload_live.json";
    static const double reloadInitDelta = 777.5;
    static const double reloadInitOs = 1764480001000.25;
    static const uint32_t reloadBootSeed = 989898u;
    Runner cpTimeSource;
    initTimeSourceRunner(&cpTimeSource, &audio);
    cpTimeSource.initialRandomSeed = reloadBootSeed;
    cpTimeSource.random = Random_create(reloadBootSeed);
    TimeRecording* cpTimeRecorder = TimeRecording_createRecorder(reloadTimeCheckpointPath);
    fakeAudioFrame = 0;
    cpTimeSource.deltaTime = (GMLReal) reloadInitDelta;
    cpTimeSource.virtualOsTimeMs = reloadInitOs;
    cpTimeSource.virtualSessionNanos = 0.0;
    TimeRecording_prepareInit(cpTimeRecorder, &cpTimeSource);
    Runner_noteRandomizeSeed(&cpTimeSource, 555);
    TimeRecording_finishInit(cpTimeRecorder, &cpTimeSource);
    for (int i = 0; i < 100; i++) {
        fakeAudioFrame = i % 3;
        cpTimeSource.deltaTime = (GMLReal) (16000.0 + 100.0 * i);
        cpTimeSource.virtualOsTimeMs = reloadInitOs + 16.0 * (i + 1);
        cpTimeSource.virtualSessionNanos = (double) (16000000ull * (uint64_t) (i + 1));
        TimeRecording_processFrame(cpTimeRecorder, &cpTimeSource, i);
        if (i == 0) Runner_noteRandomizeSeed(&cpTimeSource, 444);
        TimeRecording_finishFrame(cpTimeRecorder, &cpTimeSource);
    }
    CHECK_TRUE(TimeRecording_save(cpTimeRecorder), "reload checkpoint time artifact saves");
    TimeRecording_free(cpTimeRecorder);
    Runner_clearVirtualTimeState(&cpTimeSource);

    // save@100 / load@50 shape at the API level: the live object first holds
    // 120 branch-B frames (delta 99999). The reload must replace them with
    // exactly the checkpoint file's 0..49 prefix: never truncation that keeps
    // branch-B frames inside the buffer, never a splice of the two lineages.
    Runner branchBTime;
    initTimeSourceRunner(&branchBTime, &audio);
    TimeRecording* liveTime = TimeRecording_createRecorder(reloadTimeLivePath);
    for (int i = 0; i < 120; i++) {
        branchBTime.deltaTime = (GMLReal) 99999.0;
        branchBTime.virtualOsTimeMs = 8888.0;
        branchBTime.virtualSessionNanos = 7777.0;
        TimeRecording_captureFrame(liveTime, &branchBTime);
        TimeRecording_finishFrame(liveTime, &branchBTime);
    }
    CHECK_TRUE(arrlen(liveTime->recordedFrames) == 120, "branch-B time buffer is full before reload");

    CHECK_TRUE(TimeRecording_reloadFromCheckpoint(liveTime, reloadTimeCheckpointPath, reloadTimeLivePath, 50, false),
        "interactive time reload succeeds");
    CHECK_TRUE(liveTime->isRecording && liveTime->recordFilePath == reloadTimeLivePath,
        "reloaded time recording stays in live-record mode on the caller's output path");
    CHECK_TRUE(!liveTime->isPlayback, "interactive time reload disengages playback");
    CHECK_TRUE(!liveTime->playbackEnded, "interactive time reload leaves no ended playback state");
    CHECK_TRUE(!liveTime->deterministicContinuation, "interactive time reload leaves continuation disarmed");
    CHECK_TRUE(arrlen(liveTime->recordedFrames) == 50, "time reload keeps exactly the checkpoint 0..N-1 prefix");
    if (arrlen(liveTime->recordedFrames) == 50) {
        bool timePrefixOk = true;
        bool timePrefixNotBranchB = true;
        for (int i = 0; i < 50; i++) {
            if (liveTime->recordedFrames[i].deltaTimeUs != 16000.0 + 100.0 * i) timePrefixOk = false;
            if (liveTime->recordedFrames[i].deltaTimeUs == 99999.0) timePrefixNotBranchB = false;
        }
        CHECK_TRUE(timePrefixOk, "time reload reproduces checkpoint frames 0..N-1 exactly");
        CHECK_TRUE(timePrefixNotBranchB, "time reload never splices branch-B content");
        CHECK_TRUE(arrlen(liveTime->recordedFrames[0].randomizeSeeds) == 1
            && liveTime->recordedFrames[0].randomizeSeeds[0] == 444,
            "time reload preserves frame entropy events");
        CHECK_TRUE(arrlen(liveTime->recordedFrames[0].audioTrackPositions) == 2,
            "time reload deep-copies frame audio positions");
    }
    CHECK_TRUE(liveTime->hasRecordedInitFrame, "time reload restores hasRecordedInitFrame");
    CHECK_DOUBLE(reloadInitDelta, liveTime->recordedInitFrame.deltaTimeUs, "time reload restores the init TimeFrame delta");
    CHECK_DOUBLE(reloadInitOs, liveTime->recordedInitFrame.osTimeMs, "time reload restores the init TimeFrame os time");
    CHECK_INT64(0, (int64_t) liveTime->recordedInitFrame.sessionTimeNs, "time reload restores the init TimeFrame session time");
    CHECK_TRUE(arrlen(liveTime->recordedInitFrame.randomizeSeeds) == 1
        && liveTime->recordedInitFrame.randomizeSeeds[0] == 555,
        "time reload restores init-frame entropy events");
    CHECK_TRUE(arrlen(liveTime->recordedInitFrame.audioTrackPositions) == 2,
        "time reload deep-copies init audio positions");
    CHECK_TRUE(liveTime->hasInitialRandomSeed && liveTime->initialRandomSeed == reloadBootSeed,
        "time reload carries boot RNG provenance");

    // Future live capture appends after the prefix; the save then writes the
    // init frame the cold-start/restore lanes depend on (TimeRecording_save
    // refuses artifacts without one) plus a dense continuation.
    for (int i = 0; i < 10; i++) {
        branchBTime.deltaTime = (GMLReal) (31000.0 + i);
        branchBTime.virtualOsTimeMs = 9999.0 + i;
        branchBTime.virtualSessionNanos = 8888.0 + i;
        TimeRecording_captureFrame(liveTime, &branchBTime);
        TimeRecording_finishFrame(liveTime, &branchBTime);
    }
    CHECK_TRUE(arrlen(liveTime->recordedFrames) == 60, "live time capture appends densely after the reloaded prefix");
    CHECK_TRUE(TimeRecording_save(liveTime), "reloaded time recording saves with the init frame present");

    TimeRecording* timeVerify = TimeRecording_tryCreatePlayer(reloadTimeLivePath, nullptr);
    CHECK_TRUE(timeVerify != nullptr && timeVerify->playbackFrameCount == 60,
        "saved time continuation log parses at exactly 60 dense frames");
    if (timeVerify != nullptr && timeVerify->playbackFrameCount == 60) {
        bool denseTimeLineage = true;
        for (int i = 0; i < 60; i++) {
            double expected = i < 50 ? 16000.0 + 100.0 * i : 31000.0 + (i - 50);
            if (timeVerify->playbackFrames[i].deltaTimeUs != expected) denseTimeLineage = false;
        }
        CHECK_TRUE(denseTimeLineage, "saved time log is checkpoint prefix then live frames with no splice");
        CHECK_DOUBLE(reloadInitDelta, timeVerify->playbackInitFrame.deltaTimeUs,
            "saved time log preserves the reloaded init frame");
    }
    if (timeVerify != nullptr) TimeRecording_free(timeVerify);

    // Second rewind at the checkpoint's full length over the played-on
    // branch, in the same live object: the buffer now holds [checkpoint
    // 0..49][continuation 50..59]. Reloading at N=100 must install checkpoint
    // frames 0..99 wholesale; a truncation regression would strand the buffer
    // at 60 frames, and a splice regression would keep the 31000-series
    // continuation lineage at frames 50..59 instead of checkpoint frames.
    CHECK_TRUE(TimeRecording_reloadFromCheckpoint(liveTime, reloadTimeCheckpointPath, reloadTimeLivePath, 100, false),
        "second interactive time reload at the full checkpoint length succeeds");
    CHECK_TRUE(arrlen(liveTime->recordedFrames) == 100,
        "second time reload installs exactly the full 0..99 checkpoint prefix");
    CHECK_TRUE(liveTime->hasRecordedInitFrame, "second time reload keeps the init TimeFrame present");
    if (arrlen(liveTime->recordedFrames) == 100) {
        bool fullTimePrefixOk = true;
        for (int i = 0; i < 100; i++) {
            if (liveTime->recordedFrames[i].deltaTimeUs != 16000.0 + 100.0 * i) fullTimePrefixOk = false;
        }
        CHECK_TRUE(fullTimePrefixOk, "second time reload replaces played-on continuation frames with checkpoint lineage");
    }
    for (int i = 0; i < 5; i++) {
        branchBTime.deltaTime = (GMLReal) (41000.0 + i);
        branchBTime.virtualOsTimeMs = 11111.0 + i;
        branchBTime.virtualSessionNanos = 12222.0 + i;
        TimeRecording_captureFrame(liveTime, &branchBTime);
        TimeRecording_finishFrame(liveTime, &branchBTime);
    }
    CHECK_TRUE(arrlen(liveTime->recordedFrames) == 105, "live time capture appends after the full checkpoint prefix");
    CHECK_TRUE(TimeRecording_save(liveTime), "second-reload time continuation saves with the init frame present");
    TimeRecording* secondTimeVerify = TimeRecording_tryCreatePlayer(reloadTimeLivePath, nullptr);
    CHECK_TRUE(secondTimeVerify != nullptr && secondTimeVerify->playbackFrameCount == 105,
        "second-reload time log parses at exactly 105 dense frames");
    if (secondTimeVerify != nullptr && secondTimeVerify->playbackFrameCount == 105) {
        bool secondTimeDense = true;
        for (int i = 0; i < 105; i++) {
            double expected = i < 100 ? 16000.0 + 100.0 * i : 41000.0 + (i - 100);
            if (secondTimeVerify->playbackFrames[i].deltaTimeUs != expected) secondTimeDense = false;
        }
        CHECK_TRUE(secondTimeDense, "second-reload time log is full checkpoint prefix then live frames with no splice");
        CHECK_DOUBLE(reloadInitDelta, secondTimeVerify->playbackInitFrame.deltaTimeUs,
            "second-reload time log preserves the init frame");
    }
    if (secondTimeVerify != nullptr) TimeRecording_free(secondTimeVerify);

    uint32_t reloadCopiedSeed = 0;
    CHECK_TRUE(TimeRecording_tryReadInitialRandomSeed(reloadTimeLivePath, &reloadCopiedSeed),
        "reloaded branch time log preserves boot RNG provenance");
    CHECK_INT64((int64_t) reloadBootSeed, (int64_t) reloadCopiedSeed,
        "reloaded branch time log preserves the exact initial random seed");
    TimeRecording_free(liveTime);

    // Deterministic-continuation oracle mode: the reloaded object keeps
    // isPlayback=true + playbackEnded=true + deterministicContinuation=true
    // with playback frames dense/terminal-valid through N-1, matching the
    // uninterrupted oracle lane's naturally exhausted recording shape.
    TimeRecording* oracleTime = TimeRecording_createRecorder(reloadTimeLivePath);
    CHECK_TRUE(TimeRecording_reloadFromCheckpoint(oracleTime, reloadTimeCheckpointPath, reloadTimeLivePath, 50, true),
        "oracle time reload succeeds");
    CHECK_TRUE(oracleTime->isRecording, "oracle time reload stays in live-record mode");
    CHECK_TRUE(oracleTime->isPlayback, "oracle time reload keeps playback engaged");
    CHECK_TRUE(oracleTime->playbackEnded, "oracle time reload pins playback already-ended");
    CHECK_TRUE(oracleTime->deterministicContinuation, "oracle time reload arms deterministic continuation");
    CHECK_TRUE(oracleTime->playbackFrameCount == 50, "oracle time playback frames dense through N-1");
    CHECK_TRUE(oracleTime->playbackFrames != nullptr, "oracle time playback frame storage exists");
    if (oracleTime->playbackFrames != nullptr && oracleTime->playbackFrameCount == 50) {
        CHECK_DOUBLE(16000.0 + 100.0 * 49, oracleTime->playbackFrames[49].deltaTimeUs,
            "oracle terminal playback frame is checkpoint frame N-1");
        CHECK_DOUBLE(16000.0, oracleTime->playbackFrames[0].deltaTimeUs,
            "oracle first playback frame is checkpoint frame zero");
    }
    CHECK_TRUE(oracleTime->hasPlaybackInitFrame, "oracle time reload restores the playback init frame");
    CHECK_DOUBLE(reloadInitDelta, oracleTime->playbackInitFrame.deltaTimeUs,
        "oracle playback init frame matches the checkpoint init");
    CHECK_TRUE(arrlen(oracleTime->recordedFrames) == 50, "oracle time recorded prefix matches checkpoint length");

    // Ownership: recorded/playback/init copies never alias one another.
    CHECK_TRUE(arrlen(oracleTime->recordedFrames[0].audioTrackPositions) == 2
        && arrlen(oracleTime->playbackFrames[0].audioTrackPositions) == 2
        && oracleTime->recordedFrames[0].audioTrackPositions != oracleTime->playbackFrames[0].audioTrackPositions,
        "recorded and playback audio arrays never alias");
    CHECK_TRUE(arrlen(oracleTime->recordedFrames[0].randomizeSeeds) == 1
        && arrlen(oracleTime->playbackFrames[0].randomizeSeeds) == 1
        && oracleTime->recordedFrames[0].randomizeSeeds != oracleTime->playbackFrames[0].randomizeSeeds,
        "recorded and playback randomize arrays never alias");
    CHECK_TRUE(arrlen(oracleTime->recordedInitFrame.audioTrackPositions) == 2
        && arrlen(oracleTime->playbackInitFrame.audioTrackPositions) == 2
        && oracleTime->recordedInitFrame.audioTrackPositions != oracleTime->playbackInitFrame.audioTrackPositions,
        "recorded and playback init audio arrays never alias");
    CHECK_TRUE(arrlen(oracleTime->recordedInitFrame.randomizeSeeds) == 1
        && arrlen(oracleTime->playbackInitFrame.randomizeSeeds) == 1
        && oracleTime->recordedInitFrame.randomizeSeeds != oracleTime->playbackInitFrame.randomizeSeeds,
        "recorded and playback init randomize arrays never alias");
    if (arrlen(oracleTime->playbackFrames[0].randomizeSeeds) == 1) {
        oracleTime->recordedFrames[0].randomizeSeeds[0] = 999;
        CHECK_TRUE(oracleTime->playbackFrames[0].randomizeSeeds[0] == 444,
            "mutating the recorded time copy never leaks into the playback copy");
        oracleTime->recordedFrames[0].randomizeSeeds[0] = 444;
    }

    // Deterministic continuation runs off the reloaded terminal frame: applying
    // frames at and beyond N synthesizes forward instead of free-running, and
    // the already-ended state never logs or re-fires an end transition.
    Runner reloadContinuation;
    memset(&reloadContinuation, 0, sizeof(reloadContinuation));
    reloadContinuation.audioSystem = &audio;
    TimeRecording_applyPlaybackFrame(oracleTime, &reloadContinuation, 50);
    CHECK_DOUBLE(16000.0 + 100.0 * 49, (double) reloadContinuation.deltaTime,
        "oracle continuation synthesizes from the reloaded terminal frame delta");
    double firstReloadContinuationOs = Runner_osTimeMs(&reloadContinuation);
    CHECK_TRUE(firstReloadContinuationOs > reloadInitOs,
        "oracle continuation time builds on the checkpoint time base");
    TimeRecording_applyPlaybackFrame(oracleTime, &reloadContinuation, 51);
    CHECK_TRUE(Runner_osTimeMs(&reloadContinuation) > firstReloadContinuationOs,
        "oracle continuation advances the virtual os clock deterministically");
    TimeRecording_free(oracleTime);
    Runner_clearVirtualTimeState(&reloadContinuation);
    Runner_clearVirtualTimeState(&branchBTime);

    // Validation failures must reject cleanly without mutating the live object.
    TimeRecording* guardedTime = TimeRecording_createPlayer(reloadTimeCheckpointPath, reloadTimeLivePath);
    CHECK_TRUE(guardedTime != nullptr, "guarded time playback+record object opens");
    if (guardedTime != nullptr) {
        // Seed real recorded-init provenance through the production init path
        // so the non-mutation assertions below are non-vacuous: a failure
        // path that destroys or overwrites init state must fail this test.
        // The guarded object's playback side carries the checkpoint init
        // frame, so prepareInit copies it (entropy events, audio positions
        // and boot RNG provenance included) into the recorded channel.
        // finishInit is deliberately not called: it would replace the copied
        // entropy events with the runner's empty observed set.
        TimeRecording_prepareInit(guardedTime, &branchBTime);
        CHECK_TRUE(guardedTime->hasRecordedInitFrame,
            "guarded time object carries a recorded init frame before the rejected reloads");
        CHECK_TRUE(arrlen(guardedTime->recordedInitFrame.randomizeSeeds) == 1
            && guardedTime->recordedInitFrame.randomizeSeeds[0] == 555,
            "guarded time init frame carries checkpoint entropy before the rejected reloads");

        for (int i = 0; i < 7; i++) {
            branchBTime.deltaTime = (GMLReal) (77000.0 + i);
            branchBTime.virtualOsTimeMs = 6666.0;
            branchBTime.virtualSessionNanos = 5555.0;
            TimeRecording_captureFrame(guardedTime, &branchBTime);
            TimeRecording_finishFrame(guardedTime, &branchBTime);
        }

        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, "test_time_reload_missing.json", reloadTimeLivePath, 4, false),
            "time reload rejects a missing checkpoint file");
        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, reloadTimeCheckpointPath, reloadTimeLivePath, 101, false),
            "time reload rejects a frame count beyond the checkpoint artifact length");
        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, reloadTimeCheckpointPath, reloadTimeLivePath, -1, false),
            "time reload rejects a negative frame count");
        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, reloadTimeCheckpointPath, reloadTimeCheckpointPath, 50, false),
            "time reload rejects redirecting the live output onto the checkpoint artifact");
        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(nullptr, reloadTimeCheckpointPath, reloadTimeLivePath, 50, false),
            "time reload rejects a null recording");
        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, nullptr, reloadTimeLivePath, 50, false),
            "time reload rejects a null checkpoint path");
        CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, reloadTimeCheckpointPath, nullptr, 50, false),
            "time reload rejects a null live output path");

        char* validTimeCheckpointText = readTextFile(reloadTimeCheckpointPath);
        CHECK_TRUE(validTimeCheckpointText != nullptr, "time reload checkpoint artifact reads back");
        if (validTimeCheckpointText != nullptr) {
            const char* reloadInvalidTimePath = "test_time_reload_invalid.json";
            char* sparseTime = nullptr;
            {
                const char* needle = "\"frames\":{\"0\"";
                const char* found = strstr(validTimeCheckpointText, needle);
                CHECK_TRUE(found != nullptr, "sparse time reload fixture needle exists");
                if (found != nullptr) {
                    size_t prefixLen = (size_t) (found - validTimeCheckpointText);
                    size_t textLen = strlen(validTimeCheckpointText);
                    sparseTime = (char*) malloc(textLen + 5);
                    memcpy(sparseTime, validTimeCheckpointText, prefixLen);
                    strcpy(sparseTime + prefixLen, "\"frames\":{\"99999\"");
                    strcat(sparseTime + prefixLen, validTimeCheckpointText + prefixLen + strlen(needle));
                }
            }
            if (sparseTime != nullptr) {
                CHECK_TRUE(writeTextFile(reloadInvalidTimePath, sparseTime), "sparse time reload fixture write succeeds");
                CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, reloadInvalidTimePath, reloadTimeLivePath, 50, false),
                    "time reload rejects sparse non-dense checkpoint artifacts");
                free(sparseTime);
            }
            char* fractionalSession = nullptr;
            {
                const char* needle = "\"session_time_ns\":16000000";
                const char* found = strstr(validTimeCheckpointText, needle);
                CHECK_TRUE(found != nullptr, "fractional session reload fixture needle exists");
                if (found != nullptr) {
                    size_t prefixLen = (size_t) (found - validTimeCheckpointText);
                    size_t textLen = strlen(validTimeCheckpointText);
                    fractionalSession = (char*) malloc(textLen + 3);
                    memcpy(fractionalSession, validTimeCheckpointText, prefixLen);
                    strcpy(fractionalSession + prefixLen, "\"session_time_ns\":16000000.5");
                    strcat(fractionalSession + prefixLen, validTimeCheckpointText + prefixLen + strlen(needle));
                }
            }
            if (fractionalSession != nullptr) {
                CHECK_TRUE(writeTextFile(reloadInvalidTimePath, fractionalSession), "fractional time reload fixture write succeeds");
                CHECK_TRUE(!TimeRecording_reloadFromCheckpoint(guardedTime, reloadInvalidTimePath, reloadTimeLivePath, 50, false),
                    "time reload rejects schema-invalid checkpoint artifacts");
                free(fractionalSession);
            }
            remove(reloadInvalidTimePath);
            free(validTimeCheckpointText);
        }

        CHECK_TRUE(guardedTime->isPlayback && !guardedTime->playbackEnded,
            "failed time reloads leave playback engagement untouched");
        CHECK_TRUE(guardedTime->playbackFrameCount == 100,
            "failed time reloads leave the playback frame count untouched");
        CHECK_DOUBLE(16000.0, guardedTime->playbackFrames[0].deltaTimeUs,
            "failed time reloads leave playback frame content untouched");
        CHECK_TRUE(arrlen(guardedTime->recordedFrames) == 7,
            "failed time reloads leave the recorded buffer untouched");
        if (arrlen(guardedTime->recordedFrames) == 7) {
            bool timeUntouched = true;
            for (int i = 0; i < 7; i++) {
                if (guardedTime->recordedFrames[i].deltaTimeUs != 77000.0 + i) timeUntouched = false;
            }
            CHECK_TRUE(timeUntouched, "failed time reloads leave recorded frame content untouched");
        }
        CHECK_TRUE(guardedTime->recordFilePath == reloadTimeLivePath,
            "failed time reloads leave the live output path untouched");
        CHECK_TRUE(guardedTime->hasRecordedInitFrame,
            "failed time reloads leave the recorded init frame present");
        if (guardedTime->hasRecordedInitFrame) {
            CHECK_DOUBLE(reloadInitDelta, guardedTime->recordedInitFrame.deltaTimeUs,
                "failed time reloads leave the recorded init frame content untouched");
            CHECK_TRUE(arrlen(guardedTime->recordedInitFrame.randomizeSeeds) == 1
                && guardedTime->recordedInitFrame.randomizeSeeds[0] == 555,
                "failed time reloads leave recorded init entropy events untouched");
            CHECK_TRUE(arrlen(guardedTime->recordedInitFrame.audioTrackPositions) == 2,
                "failed time reloads leave recorded init audio positions untouched");
        }
        CHECK_TRUE(guardedTime->hasInitialRandomSeed && guardedTime->initialRandomSeed == reloadBootSeed,
            "failed time reloads leave boot RNG provenance untouched");
        TimeRecording_free(guardedTime);
        Runner_clearVirtualTimeState(&branchBTime);
    }

    remove(reloadTimeCheckpointPath);
    remove(reloadTimeLivePath);

    remove(timePath);
    Runner_clearVirtualTimeState(&source);

    if (failures != 0) {
        fprintf(stderr, "time replay round-trip: %d failure(s)\n", failures);
        return 1;
    }

    puts("time replay round-trip: PASS");
    return 0;
}
