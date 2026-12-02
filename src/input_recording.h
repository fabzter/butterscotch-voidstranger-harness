#ifndef _BS_INPUT_RECORDING_H_
#define _BS_INPUT_RECORDING_H_

#include "common.h"
#include "audio_system.h"
#include <stdint.h>

#include "runner_gamepad.h"
#include "runner_keyboard.h"
#include "runner_mouse.h"
#include "stdio_compat.h"

#ifndef RUNNER_DEFINED
#define RUNNER_DEFINED
typedef struct Runner Runner;
#endif

#define INPUT_RECORDING_FORMAT_V1 1
#define INPUT_RECORDING_FORMAT_V2 2
#define INPUT_RECORDING_FORMAT_CURRENT INPUT_RECORDING_FORMAT_V2

#define TIME_RECORDING_FORMAT_V1 1
#define TIME_RECORDING_FORMAT_V2 2
#define TIME_RECORDING_FORMAT_CURRENT TIME_RECORDING_FORMAT_V2

// One stepped-frame input snapshot. Keyboard data is transition-based for
// compatibility with the original recording format; mouse and gamepad data
// are absolute per-frame state so playback can reconstruct edge transitions
// even when a log starts mid-hold.
typedef struct InputGamepadMetadata {
    int32_t slot;
    char description[256];
    char guid[64];
} InputGamepadMetadata;

typedef struct InputFrame {
    int32_t* keysPressed;   // stb_ds array of GML key codes
    int32_t* keysReleased;  // stb_ds array of GML key codes

    bool hasMouse;
    // Room coordinates are recorded as the semantically relevant mouse_x/y
    // observation. screen/normalized coordinates are what playback re-applies;
    // room coordinates then flow through the live view transform as usual.
    double mouseX;
    double mouseY;
    double mouseScreenX;
    double mouseScreenY;
    double mouseNormalizedX;
    double mouseNormalizedY;
    uint32_t mouseButtonMask; // bit i = RunnerMouseState.buttonDown[i]
    // Edge masks are recorded separately because event-driven mouse input can
    // press and release the same button within one stepped frame (down=false,
    // pressed=true, released=true), which an absolute down-mask cannot represent.
    uint32_t mouseButtonPressedMask;
    uint32_t mouseButtonReleasedMask;
    bool hasMouseButtonEdges;
    bool mouseWheelUp;
    bool mouseWheelDown;
    int32_t mouseCurrentButton;
    int32_t mouseLastButton;

    bool hasGamepads;
    uint32_t gamepadConnectedMask;                 // bit slot = connected
    uint32_t gamepadButtonMask[MAX_GAMEPADS];      // bit button-index = down
    float gamepadAxisValues[MAX_GAMEPADS][GP_AXIS_COUNT]; // raw axes, before deadzone
    // Analog trigger channel for GP_SHOULDERLB/RB (button indices 6/7). Other
    // buttons are digital and reconstruct their values from gamepadButtonMask.
    float gamepadTriggerValues[MAX_GAMEPADS][2];
    // Sparse stb_ds array of connection-scoped slot metadata, emitted only on
    // a connectivity rising edge (or the first frame of a recording that starts
    // mid-connection). Void Stranger's controller menu reads
    // gamepad_get_description, so replay must own this immutable device identity
    // rather than depending on host hardware.
    InputGamepadMetadata* gamepadMetadata;
} InputFrame;

typedef struct InputRecording {
    bool isRecording;
    bool isPlayback;
    bool filterDebugKeys;
    bool filterSaveStateKeys;
    const char* recordFilePath;

    // Recording: stb_ds array of InputFrame (one per stepped frame)
    InputFrame* recordedFrames;

    // Playback: same structure, loaded from JSON
    InputFrame* playbackFrames;
    int32_t playbackFrameCount;
    bool playbackEnded;
    int32_t playbackFormatVersion;
    bool playbackHasMouse;
    bool playbackHasGamepads;
    // Index of the most recent playback frame applied this run. Draw uses it
    // to re-apply the mouse channel after camera/view mutations inside the
    // step, preserving the frame-boundary position through the whole frame.
    int32_t lastAppliedPlaybackFrame;
} InputRecording;

// Create a recorder that snapshots input state each frame
InputRecording* InputRecording_createRecorder(const char* filePath);

// Create a player that loads recorded input from a JSON file.
// If recordFilePath is non-null, also enables recording (playback + record mode).
InputRecording* InputRecording_createPlayer(const char* playbackFilePath, const char* recordFilePath);

// Non-exiting variant used by tests and tooling: returns nullptr after logging
// the validation/opening failure instead of terminating the process.
InputRecording* InputRecording_tryCreatePlayer(const char* playbackFilePath, const char* recordFilePath);

// Free all resources
void InputRecording_free(InputRecording* recording);

// Playback application and recording capture are separable for the restore
// handback boundary: frame N must apply playback, complete handback, and only
// then capture the first interactive environment. processFrame remains the
// ordinary combined per-step helper used outside that boundary.
void InputRecording_applyPlaybackFrame(InputRecording* recording, Runner* runner, int frameNumber);
void InputRecording_reapplyPlaybackMouse(InputRecording* recording, Runner* runner);
void InputRecording_captureFrame(InputRecording* recording, Runner* runner);
void InputRecording_processFrame(InputRecording* recording, Runner* runner, int frameNumber);

// Write/read one extended input frame as a compact newline-delimited JSON object.
// writeFrame appends exactly one '\n'; readFrame consumes exactly one line, so
// concatenated frame streams round-trip one frame at a time. Both return false
// on I/O, parse, or strict-schema validation failure.
bool InputRecording_writeFrame(FILE* file, const Runner* runner);
bool InputRecording_readFrame(FILE* file, Runner* runner);

// Write recorded frames to the JSON file (returns true on success)
bool InputRecording_save(InputRecording* recording);

// Null-safe check: returns true if recording is non-null and playback hasn't ended yet
bool InputRecording_isPlaybackActive(InputRecording* recording);

// True when the loaded playback log carries the corresponding v2 device channels.
// v1 keyboard-only logs return false, letting the backend keep its legacy mouse behavior.
bool InputRecording_playbackHasMouse(InputRecording* recording);
bool InputRecording_playbackHasGamepads(InputRecording* recording);

// Restore fast-forward input shield. Platform input is event/poll-driven and
// keyboard playback itself is transition-only, so merely applying a recorded
// frame cannot prove that a live key/button pressed through the blank window
// did not contaminate exact replay. The loop snapshots the post-beginFrame
// input state before pumping platform events, then restores that snapshot
// before applying the recorded frame. All three state structs are plain data;
// copying them neither aliases nor steals platform-owned resources.
typedef struct InputLiveStateSnapshot {
    bool hasKeyboard;
    bool hasMouse;
    bool hasGamepads;
    RunnerKeyboardState keyboard;
    RunnerMouseState mouse;
    RunnerGamepadState gamepads;
} InputLiveStateSnapshot;

void InputLiveStateSnapshot_capture(InputLiveStateSnapshot* snapshot, const Runner* runner);
void InputLiveStateSnapshot_restore(const InputLiveStateSnapshot* snapshot, Runner* runner);

// ===[ Time-environment recording ]===

// One stepped-frame time snapshot. deltaTime_us is the exact frame delta the
// sim observed; os_time_ms is the wall-clock epoch in milliseconds at that
// frame boundary; audio_track_positions is the set of audible track positions
// observable at the same boundary. Playback treats all three as data: it does
// not pin or otherwise alter host frame pacing.
typedef struct TimeFrame {
    double deltaTimeUs;
    double osTimeMs;
    uint64_t sessionTimeNs;
    AudioTrackPosition* audioTrackPositions; // stb_ds array
    uint32_t* randomizeSeeds; // stb_ds array, ordered entropy events in this phase/frame
} TimeFrame;

typedef struct TimeRecording {
    bool isRecording;
    bool isPlayback;
    bool playbackEnded;
    // Test-only oracle mode: after playback exhaustion, synthesize each
    // continuation frame's virtual time instead of free-running wall time.
    bool deterministicContinuation;
    const char* recordFilePath;

    TimeFrame recordedInitFrame;
    bool hasRecordedInitFrame;
    TimeFrame playbackInitFrame;
    bool hasPlaybackInitFrame;
    // Boot RNG provenance. v2 writers always emit it; readers accept old logs
    // without it for compatibility but new corpus/branch artifacts carry it.
    uint32_t initialRandomSeed;
    bool hasInitialRandomSeed;
    TimeFrame* recordedFrames; // stb_ds array
    bool frameEntropyPendingFinalize;
    TimeFrame* playbackFrames; // calloc'd dense array
    int32_t playbackFrameCount;
} TimeRecording;

TimeRecording* TimeRecording_createRecorder(const char* filePath);
TimeRecording* TimeRecording_createPlayer(const char* playbackFilePath, const char* recordFilePath);
TimeRecording* TimeRecording_tryCreatePlayer(const char* playbackFilePath, const char* recordFilePath);
bool TimeRecording_tryReadInitialRandomSeed(const char* playbackFilePath, uint32_t* outSeed);
void TimeRecording_free(TimeRecording* recording);
void TimeRecording_prepareInit(TimeRecording* recording, Runner* runner);
void TimeRecording_finishInit(TimeRecording* recording, Runner* runner);
void TimeRecording_applyPlaybackFrame(TimeRecording* recording, Runner* runner, int frameNumber);
void TimeRecording_captureFrame(TimeRecording* recording, Runner* runner);
void TimeRecording_processFrame(TimeRecording* recording, Runner* runner, int frameNumber);
void TimeRecording_finishFrame(TimeRecording* recording, Runner* runner);
bool TimeRecording_save(TimeRecording* recording);
bool TimeRecording_isPlaybackActive(TimeRecording* recording);

// Copy the terminal virtual audio table for restore handback, advancing it by
// the terminal recorded playback delta when one exists. The returned stb_ds
// array is caller-owned (arrfree); nullptr means no active virtual table.
AudioTrackPosition* TimeRecording_copyHandbackAudioPositions(const TimeRecording* recording, const Runner* runner);
// Compact newline-delimited frame stream counterparts, used by save-state
// tooling. Both strict-validate and return false on malformed data.
bool TimeRecording_writeFrame(FILE* file, const Runner* runner);
bool TimeRecording_readFrame(FILE* file, Runner* runner);

#endif /* _BS_INPUT_RECORDING_H_ */
