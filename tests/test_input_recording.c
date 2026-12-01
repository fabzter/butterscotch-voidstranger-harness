#include "input_recording.h"
#include "runner.h"
#include "runner_gamepad.h"
#include "runner_keyboard.h"
#include "runner_mouse.h"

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

static void initRunner(Runner* runner) {
    memset(runner, 0, sizeof(*runner));
    runner->keyboard = RunnerKeyboard_create();
    runner->mouse = RunnerMouse_create();
    runner->gamepads = RunnerGamepad_create();
}

static void freeRunner(Runner* runner) {
    RunnerKeyboard_free(runner->keyboard);
    RunnerMouse_free(runner->mouse);
    RunnerGamepad_free(runner->gamepads);
}

int main(void) {
    Runner source;
    Runner dest;
    initRunner(&source);
    initRunner(&dest);

    // Keyboard transitions: one press and one release in the same frame.
    RunnerKeyboard_onKeyDown(source.keyboard, 'Z');
    RunnerKeyboard_onKeyUp(source.keyboard, 'X');

    // Mouse: room coordinates are the semantic mouse_x/y record; screen and
    // normalized coordinates are what playback re-applies for live view mapping.
    source.mouse->roomX = 456.25;
    source.mouse->roomY = -78.5;
    source.mouse->screenX = 123.5;
    source.mouse->screenY = 87.25;
    source.mouse->normalizedX = 0.3125;
    source.mouse->normalizedY = 0.6875;
    // A complete middle-click inside one frame is intentionally not representable
    // by the absolute down-mask alone: down=false but pressed=released=true.
    RunnerMouse_onButtonDown(source.mouse, GML_MB_MIDDLE);
    RunnerMouse_onButtonUp(source.mouse, GML_MB_MIDDLE);
    RunnerMouse_onButtonDown(source.mouse, GML_MB_LEFT);
    RunnerMouse_onWheel(source.mouse, 1.0);

    // Gamepad slot 0: two digital buttons plus all four analog axes.
    GamepadSlot* slot = &source.gamepads->slots[0];
    slot->connected = true;
    slot->jid = 0;
    slot->buttonDown[0] = true;  // GP_FACE1
    slot->buttonDown[9] = true;  // GP_START
    slot->buttonValue[0] = 1.0f;
    slot->buttonValue[9] = 1.0f;
    slot->axisValue[0] = 0.3125f;
    slot->axisValue[1] = -0.6875f;
    slot->axisValue[2] = 0.125f;
    slot->axisValue[3] = -0.25f;
    source.gamepads->connectedCount = 1;

    FILE* file = tmpfile();
    CHECK_TRUE(file != nullptr, "tmpfile must open");
    if (file == nullptr) return 1;

    CHECK_TRUE(InputRecording_writeFrame(file, &source), "InputRecording_writeFrame succeeds");
    rewind(file);
    CHECK_TRUE(InputRecording_readFrame(file, &dest), "InputRecording_readFrame succeeds");
    fclose(file);

    CHECK_TRUE(dest.keyboard->keyPressed['Z'], "keyboard press round-trips");
    CHECK_TRUE(dest.keyboard->keyReleased['X'], "keyboard release round-trips");

    CHECK_DOUBLE(456.25, dest.mouse->roomX, "mouse room X round-trips");
    CHECK_DOUBLE(-78.5, dest.mouse->roomY, "mouse room Y round-trips");
    CHECK_DOUBLE(123.5, dest.mouse->screenX, "mouse screen X round-trips");
    CHECK_DOUBLE(87.25, dest.mouse->screenY, "mouse screen Y round-trips");
    CHECK_DOUBLE(0.3125, dest.mouse->normalizedX, "mouse normalized X round-trips");
    CHECK_DOUBLE(0.6875, dest.mouse->normalizedY, "mouse normalized Y round-trips");
    CHECK_TRUE(dest.mouse->buttonDown[GML_MB_LEFT - 1], "mouse button down round-trips");
    CHECK_TRUE(dest.mouse->buttonPressed[GML_MB_LEFT - 1], "mouse button pressed is reconstructed");
    CHECK_TRUE(!dest.mouse->buttonDown[GML_MB_MIDDLE - 1], "same-frame mouse click ends not-down");
    CHECK_TRUE(dest.mouse->buttonPressed[GML_MB_MIDDLE - 1], "same-frame mouse click press edge round-trips");
    CHECK_TRUE(dest.mouse->buttonReleased[GML_MB_MIDDLE - 1], "same-frame mouse click release edge round-trips");
    CHECK_TRUE(dest.mouse->wheelUp, "mouse wheel up round-trips");
    CHECK_TRUE(!dest.mouse->wheelDown, "mouse wheel down stays clear");
    CHECK_TRUE(dest.mouse->currentButton == GML_MB_LEFT, "mouse current button round-trips");
    CHECK_TRUE(dest.mouse->lastButton == GML_MB_LEFT, "mouse last button round-trips");

    GamepadSlot* outSlot = &dest.gamepads->slots[0];
    CHECK_TRUE(outSlot->connected, "gamepad connected state round-trips");
    CHECK_TRUE(outSlot->buttonDown[0], "gamepad face button round-trips");
    CHECK_TRUE(outSlot->buttonDown[9], "gamepad start button round-trips");
    CHECK_TRUE(outSlot->buttonPressed[0], "gamepad face press is reconstructed");
    CHECK_TRUE(!outSlot->buttonDown[1], "unpressed gamepad button stays clear");
    CHECK_FLOAT(0.3125f, outSlot->axisValue[0], "gamepad LH axis round-trips");
    CHECK_FLOAT(-0.6875f, outSlot->axisValue[1], "gamepad LV axis round-trips");
    CHECK_FLOAT(0.125f, outSlot->axisValue[2], "gamepad RH axis round-trips");
    CHECK_FLOAT(-0.25f, outSlot->axisValue[3], "gamepad RV axis round-trips");
    CHECK_TRUE(!dest.gamepads->slots[1].connected, "disconnected gamepad slot stays disconnected");

    // Exercise the actual versioned v2 container path (save -> createPlayer ->
    // processFrame), not just the standalone frame primitive.
    const char* v2Path = "test_input_recording_v2.json";
    InputRecording* recorder = InputRecording_createRecorder(v2Path);
    InputRecording_processFrame(recorder, &source, 0);
    // Capture a second stepped frame with the same held inputs but no fresh
    // edge events; playback must reconstruct down-without-pressed rather than
    // re-firing press edges every frame.
    RunnerKeyboard_beginFrame(source.keyboard);
    RunnerMouse_beginFrame(source.mouse);
    RunnerGamepad_beginFrame(source.gamepads);
    InputRecording_processFrame(recorder, &source, 1);
    CHECK_TRUE(InputRecording_save(recorder), "v2 InputRecording_save succeeds");
    InputRecording_free(recorder);

    InputRecording* v2Playback = InputRecording_createPlayer(v2Path, nullptr);
    CHECK_TRUE(InputRecording_playbackHasMouse(v2Playback), "v2 container advertises mouse channel");
    CHECK_TRUE(InputRecording_playbackHasGamepads(v2Playback), "v2 container advertises gamepad channel");
    Runner containerDest;
    initRunner(&containerDest);
    InputRecording_processFrame(v2Playback, &containerDest, 0);
    CHECK_TRUE(containerDest.keyboard->keyPressed['Z'], "v2 container keyboard press round-trips");
    CHECK_DOUBLE(456.25, containerDest.mouse->roomX, "v2 container mouse room X round-trips");
    CHECK_TRUE(containerDest.mouse->buttonDown[GML_MB_LEFT - 1], "v2 container mouse button round-trips");
    CHECK_TRUE(containerDest.gamepads->slots[0].connected, "v2 container gamepad connection round-trips");
    CHECK_FLOAT(-0.6875f, containerDest.gamepads->slots[0].axisValue[1], "v2 container gamepad axis round-trips");
    CHECK_TRUE(containerDest.mouse->buttonPressed[GML_MB_LEFT - 1], "v2 frame 0 mouse press edge reconstructs");
    CHECK_TRUE(containerDest.mouse->buttonPressed[GML_MB_MIDDLE - 1], "v2 same-frame mouse click press edge reconstructs");
    CHECK_TRUE(containerDest.mouse->buttonReleased[GML_MB_MIDDLE - 1], "v2 same-frame mouse click release edge reconstructs");
    CHECK_TRUE(containerDest.gamepads->slots[0].buttonPressed[0], "v2 frame 0 gamepad press edge reconstructs");

    RunnerKeyboard_beginFrame(containerDest.keyboard);
    RunnerMouse_beginFrame(containerDest.mouse);
    RunnerGamepad_beginFrame(containerDest.gamepads);
    InputRecording_processFrame(v2Playback, &containerDest, 1);
    CHECK_TRUE(containerDest.keyboard->keyDown['Z'], "v2 frame 1 keyboard hold persists");
    CHECK_TRUE(!containerDest.keyboard->keyPressed['Z'], "v2 frame 1 keyboard press edge does not refire");
    CHECK_TRUE(containerDest.mouse->buttonDown[GML_MB_LEFT - 1], "v2 frame 1 mouse hold persists");
    CHECK_TRUE(!containerDest.mouse->buttonPressed[GML_MB_LEFT - 1], "v2 frame 1 mouse press edge does not refire");
    CHECK_TRUE(!containerDest.mouse->wheelUp, "v2 frame 1 wheel edge does not refire");
    CHECK_TRUE(!containerDest.mouse->buttonPressed[GML_MB_MIDDLE - 1], "v2 frame 1 same-frame click press edge does not refire");
    CHECK_TRUE(!containerDest.mouse->buttonReleased[GML_MB_MIDDLE - 1], "v2 frame 1 same-frame click release edge does not refire");
    CHECK_TRUE(containerDest.gamepads->slots[0].buttonDown[0], "v2 frame 1 gamepad hold persists");
    CHECK_TRUE(!containerDest.gamepads->slots[0].buttonPressed[0], "v2 frame 1 gamepad press edge does not refire");
    InputRecording_free(v2Playback);
    freeRunner(&containerDest);
    remove(v2Path);

    // v1 back-compatibility: the original bare frame-number-keyed keyboard
    // transition object still loads and replays, and it does not claim mouse
    // or gamepad ownership.
    const char* v1Path = "test_input_recording_v1.json";
    const char legacyJson[] = "{\"0\":{\"keysPressed\":[90],\"keysReleased\":[]}}\n";
    FILE* legacyFile = fopen(v1Path, "wb");
    CHECK_TRUE(legacyFile != nullptr, "legacy v1 temp file opens");
    if (legacyFile != nullptr) {
        fwrite(legacyJson, 1, sizeof(legacyJson) - 1, legacyFile);
        fclose(legacyFile);

        InputRecording* v1Playback = InputRecording_createPlayer(v1Path, nullptr);
        CHECK_TRUE(!InputRecording_playbackHasMouse(v1Playback), "v1 container has no mouse channel");
        CHECK_TRUE(!InputRecording_playbackHasGamepads(v1Playback), "v1 container has no gamepad channel");
        Runner legacyDest;
        initRunner(&legacyDest);
        InputRecording_processFrame(v1Playback, &legacyDest, 0);
        CHECK_TRUE(legacyDest.keyboard->keyPressed['Z'], "v1 keyboard press still replays");
        InputRecording_free(v1Playback);
        freeRunner(&legacyDest);
        remove(v1Path);
    }

    freeRunner(&source);
    freeRunner(&dest);

    if (failures != 0) {
        fprintf(stderr, "input_recording round-trip: %d failure(s)\n", failures);
        return 1;
    }

    puts("input_recording round-trip: PASS");
    return 0;
}
