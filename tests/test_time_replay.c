#include "input_recording.h"
#include "runner.h"

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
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

// The writer must capture positions through the audio-system enumeration hook.
// This fake exposes a deterministic three-frame sequence independent of wall time.
static int fakeAudioFrame = 0;

static int32_t fakeGetTrackPositions(AudioSystem* audio, AudioTrackPosition* outPositions, int32_t maxPositions) {
    (void) audio;
    static const float positions[3][2] = {
        { 0.5f, 12.25f },
        { 1.75f, 0.0f },
        { 3.5f, 15.125f },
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
        }
    }
    return count;
}

static AudioSystemVtable fakeAudioVtable = {
    .getTrackPositions = fakeGetTrackPositions,
};

static void initTimeSourceRunner(Runner* runner, AudioSystem* audio) {
    memset(runner, 0, sizeof(*runner));
    runner->audioSystem = audio;
    // Capture must observe the runner's current virtual clock when one is
    // already active (playback+record branch continuation). These synthetic
    // values are far from the host clock, so any wall-clock fallback fails.
    runner->virtualTimeEnabled = true;
    runner->virtualTimeFrameLocked = true;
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

static void checkAppliedFrame(const Runner* runner, int frame, double deltaTimeUs, double osTimeMs) {
    CHECK_DOUBLE((double) deltaTimeUs, (double) runner->deltaTime, "replayed deltaTime matches the recorded frame, not wall clock");
    CHECK_DOUBLE(osTimeMs, Runner_osTimeMs(runner), "replayed os time matches the recorded frame, not wall clock");
    CHECK_DOUBLE(osTimeMs, Runner_virtualTimeBase(runner), "virtual time base exposes the replayed frame time");

    float position = -1.0f;
    CHECK_TRUE(Runner_virtualAudioTrackPosition(runner, 100000, &position), "virtual audio positions are active");
    static const float expectedFirst[3] = { 0.5f, 1.75f, 3.5f };
    CHECK_FLOAT(expectedFirst[frame], position, "first track position round-trips by instance id");

    position = -1.0f;
    CHECK_TRUE(Runner_virtualAudioTrackPosition(runner, 7, &position), "virtual audio lookup accepts a sound index");
    CHECK_FLOAT(expectedFirst[frame], position, "first track position round-trips by sound index");

    position = -1.0f;
    static const float expectedSecond[3] = { 12.25f, 0.0f, 15.125f };
    CHECK_TRUE(Runner_virtualAudioTrackPosition(runner, 100001, &position), "virtual audio lookup accepts the second instance id");
    CHECK_FLOAT(expectedSecond[frame], position, "second track position follows the variable-length track array");
}

int main(void) {
    static const double deltaSequence[3] = { 16666.25, 33333.5, 123456.75 };
    static const double osSequence[3] = {
        1764480000000.125,
        1764480000016.625,
        1764480000049.75,
    };

    AudioSystem audio = {0};
    audio.vtable = &fakeAudioVtable;

    Runner source;
    initTimeSourceRunner(&source, &audio);

    // First cover the standalone newline-delimited frame API required by the
    // recording layer. The values intentionally jump discontinuously; replay
    // must treat them as data rather than deriving them from elapsed host time.
    FILE* stream = tmpfile();
    CHECK_TRUE(stream != nullptr, "tmpfile must open");
    if (stream == nullptr) return 1;
    for (int frame = 0; frame < 3; frame++) {
        fakeAudioFrame = frame;
        source.deltaTime = (GMLReal) deltaSequence[frame];
        source.virtualOsTimeMs = osSequence[frame];
        CHECK_TRUE(TimeRecording_writeFrame(stream, &source), "TimeRecording_writeFrame succeeds");
    }
    rewind(stream);

    Runner streamDest;
    memset(&streamDest, 0, sizeof(streamDest));
    for (int frame = 0; frame < 3; frame++) {
        CHECK_TRUE(TimeRecording_readFrame(stream, &streamDest), "TimeRecording_readFrame succeeds");
        checkAppliedFrame(&streamDest, frame, deltaSequence[frame], osSequence[frame]);
    }
    fclose(stream);

    // A GML seek during replay must update the virtualized channel too: a later
    // read in the same frame must observe the seek, while the next logged frame
    // still re-establishes the recorded authoritative environment.
    Runner_virtualAudioSeek(&streamDest, 100000, 9.25f);
    float seekPosition = 0.0f;
    CHECK_TRUE(Runner_virtualAudioTrackPosition(&streamDest, 100000, &seekPosition), "virtual audio position remains active after seek");
    CHECK_FLOAT(9.25f, seekPosition, "virtual audio seek is coherent within the replayed frame");
    Runner_clearVirtualTimeState(&streamDest);

    // Exercise the versioned dense time-log container used by save-state slots.
    const char* timePath = "test_time_recording.json";
    TimeRecording* recorder = TimeRecording_createRecorder(timePath);
    for (int frame = 0; frame < 3; frame++) {
        fakeAudioFrame = frame;
        source.deltaTime = (GMLReal) deltaSequence[frame];
        source.virtualOsTimeMs = osSequence[frame];
        TimeRecording_processFrame(recorder, &source, frame);
    }
    CHECK_TRUE(TimeRecording_save(recorder), "TimeRecording_save succeeds");
    TimeRecording_free(recorder);

    char* validLog = readTextFile(timePath);
    CHECK_TRUE(validLog != nullptr, "time log reads back");
    if (validLog != nullptr) {
        CHECK_TRUE(strstr(validLog, "\"version\":1") != nullptr, "time log is versioned");
        CHECK_TRUE(strstr(validLog, "\"deltaTime_us\"") != nullptr, "time log writes deltaTime_us");
        CHECK_TRUE(strstr(validLog, "\"os_time_ms\"") != nullptr, "time log writes os_time_ms");
        CHECK_TRUE(strstr(validLog, "\"audio_track_positions\"") != nullptr, "time log writes audio_track_positions");
        free(validLog);
    }

    TimeRecording* playback = TimeRecording_createPlayer(timePath, nullptr);
    CHECK_TRUE(TimeRecording_isPlaybackActive(playback), "time playback starts active");
    Runner dest;
    memset(&dest, 0, sizeof(dest));
    for (int frame = 0; frame < 3; frame++) {
        TimeRecording_processFrame(playback, &dest, frame);
        checkAppliedFrame(&dest, frame, deltaSequence[frame], osSequence[frame]);
    }

    // Exhaustion must not jump back to the host clock: playback hands off to a
    // free-running continuation whose base is the last recorded virtual time.
    TimeRecording_processFrame(playback, &dest, 3);
    CHECK_TRUE(!TimeRecording_isPlaybackActive(playback), "time playback ends after the dense frame range");
    double continuedTime = Runner_osTimeMs(&dest);
    CHECK_TRUE(continuedTime >= osSequence[2], "virtual clock continues from the recorded base after playback");
    TimeRecording_free(playback);
    Runner_clearVirtualTimeState(&dest);

    // Playback+record copies the authoritative virtual audio channel rather
    // than re-reading the best-effort physical backend. The destination runner
    // deliberately has no audio backend here: copying virtual state must still
    // preserve the two positions from frame zero.
    const char* copyPath = "test_time_recording_copy.json";
    TimeRecording* branchCopy = TimeRecording_createPlayer(timePath, copyPath);
    Runner branchDest;
    memset(&branchDest, 0, sizeof(branchDest));
    for (int frame = 0; frame < 3; frame++) {
        TimeRecording_processFrame(branchCopy, &branchDest, frame);
    }
    CHECK_TRUE(TimeRecording_save(branchCopy), "playback+record time log save succeeds");
    TimeRecording_free(branchCopy);
    Runner_clearVirtualTimeState(&branchDest);

    TimeRecording* copyPlayback = TimeRecording_createPlayer(copyPath, nullptr);
    CHECK_TRUE(copyPlayback != nullptr && copyPlayback->playbackFrameCount == 3, "playback+record time log round-trips its frame count");
    if (copyPlayback != nullptr && copyPlayback->playbackFrameCount == 3) {
        TimeFrame* copiedFrame = &copyPlayback->playbackFrames[0];
        CHECK_TRUE(arrlen(copiedFrame->audioTrackPositions) == 2, "playback+record preserves virtual audio position count");
        if (arrlen(copiedFrame->audioTrackPositions) == 2) {
            CHECK_FLOAT(0.5f, copiedFrame->audioTrackPositions[0].positionSeconds, "playback+record preserves first virtual audio position exactly");
            CHECK_FLOAT(12.25f, copiedFrame->audioTrackPositions[1].positionSeconds, "playback+record preserves second virtual audio position exactly");
        }
    }
    TimeRecording_free(copyPlayback);
    remove(copyPath);

    // Strict malformed-input rejection. These are deliberately small complete
    // documents so each failure is attributed to the time schema, not to a
    // mutation accidentally breaking unrelated JSON syntax.
    expectInvalidTimeRecording("time log rejects missing deltaTime_us",
        "{\"version\":1,\"frames\":{\"0\":{\"os_time_ms\":10,\"audio_track_positions\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects out-of-range deltaTime_us",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":86400000001,\"os_time_ms\":10,\"audio_track_positions\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects negative deltaTime_us",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":-1,\"os_time_ms\":10,\"audio_track_positions\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects negative os_time_ms",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":-1,\"audio_track_positions\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects missing audio_track_positions",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10}}}\n");
    expectInvalidTimeRecording("time log rejects unknown frame key",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[],\"pinned\":true}}}\n");
    expectInvalidTimeRecording("time log rejects negative audio position",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":-0.1}]}}}\n");
    expectInvalidTimeRecording("time log rejects duplicate audio instance ids",
        "{\"version\":1,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[{\"instanceId\":100000,\"soundIndex\":7,\"position\":1},{\"instanceId\":100000,\"soundIndex\":8,\"position\":2}]}}}\n");
    expectInvalidTimeRecording("time log rejects sparse frame maps",
        "{\"version\":1,\"frames\":{\"1\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[]}}}\n");
    expectInvalidTimeRecording("time log rejects unsupported versions",
        "{\"version\":99,\"frames\":{\"0\":{\"deltaTime_us\":16,\"os_time_ms\":10,\"audio_track_positions\":[]}}}\n");

    remove(timePath);
    Runner_clearVirtualTimeState(&source);

    if (failures != 0) {
        fprintf(stderr, "time replay round-trip: %d failure(s)\n", failures);
        return 1;
    }

    puts("time replay round-trip: PASS");
    return 0;
}
