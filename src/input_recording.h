#ifndef _BS_INPUT_RECORDING_H_
#define _BS_INPUT_RECORDING_H_

#include "common.h"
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

// Called each frame: plays back recorded input (if active), then snapshots input state (if recording)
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

#endif /* _BS_INPUT_RECORDING_H_ */
