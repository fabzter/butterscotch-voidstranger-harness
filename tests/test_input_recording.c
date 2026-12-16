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

static char* replaceOnce(const char* text, const char* needle, const char* replacement) {
    const char* found = strstr(text, needle);
    if (found == nullptr) return nullptr;
    size_t prefix = (size_t) (found - text);
    size_t textLen = strlen(text);
    size_t needleLen = strlen(needle);
    size_t replacementLen = strlen(replacement);
    char* out = (char*) malloc(textLen - needleLen + replacementLen + 1);
    memcpy(out, text, prefix);
    memcpy(out + prefix, replacement, replacementLen);
    strcpy(out + prefix + replacementLen, text + prefix + needleLen);
    return out;
}

static char* dropLastArrayElement(const char* text, const char* key) {
    const char* arrayStart = strstr(text, key);
    if (arrayStart == nullptr) return nullptr;
    arrayStart = strchr(arrayStart, '[');
    if (arrayStart == nullptr) return nullptr;
    const char* arrayEnd = strchr(arrayStart, ']');
    if (arrayEnd == nullptr || arrayEnd <= arrayStart + 1) return nullptr;
    const char* lastComma = nullptr;
    for (const char* p = arrayEnd - 1; p > arrayStart; p--) {
        if (*p == ',') {
            lastComma = p;
            break;
        }
    }
    if (lastComma == nullptr) return nullptr;
    size_t prefix = (size_t) (lastComma - text);
    size_t textLen = strlen(text);
    char* out = (char*) malloc(textLen - (size_t) (arrayEnd - lastComma) + 1);
    memcpy(out, text, prefix);
    strcpy(out + prefix, arrayEnd);
    return out;
}

static void expectInvalidRecording(const char* label, const char* path, const char* contents) {
    CHECK_TRUE(writeTextFile(path, contents), "malformed fixture write succeeds");
    InputRecording* invalid = InputRecording_tryCreatePlayer(path, nullptr);
    CHECK_TRUE(invalid == nullptr, label);
    if (invalid != nullptr) InputRecording_free(invalid);
    remove(path);
}

int main(void) {
    Runner source;
    Runner dest;
    initRunner(&source);
    initRunner(&dest);

    // Give the source a minimal live room/view/camera mapping. Power-of-two
    // view sizes make the inverse projection exact: screen (123.5,87.25)
    // maps through camera origin (333,-166) to room (456.5,-78.75). The
    // deliberately wrong cache below proves capture recomputes synchronously
    // instead of copying stale roomX/Y state.
    Room sourceRoom = {0};
    sourceRoom.width = 256;
    sourceRoom.height = 128;
    source.currentRoom = &sourceRoom;
    source.renderGameW = 256;
    source.renderGameH = 128;
    source.viewsEnabled = true;
    source.views[0].enabled = true;
    source.views[0].portX = 0;
    source.views[0].portY = 0;
    source.views[0].portWidth = 256;
    source.views[0].portHeight = 128;
    source.views[0].cameraId = 0;
    source.views[0].surfaceId = -1;
    source.defaultCameras[0].allocated = true;
    source.defaultCameras[0].viewX = 333.0f;
    source.defaultCameras[0].viewY = -166.0f;
    source.defaultCameras[0].viewWidth = 256;
    source.defaultCameras[0].viewHeight = 128;
    source.defaultCameras[0].viewAngle = 0.0f;

    // Keyboard transitions: one press and one release in the same frame.
    RunnerKeyboard_onKeyDown(source.keyboard, 'Z');
    RunnerKeyboard_onKeyUp(source.keyboard, 'X');

    // Mouse: seed the cache with deliberately wrong values. Capture must
    // recompute the semantic room coordinates from the fixture's live room
    // mapping (456.5,-78.75), while playback re-applies screen/normalized state.
    source.mouse->roomX = -9999.0;
    source.mouse->roomY = 9999.0;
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
    slot->buttonDown[7] = true;  // analog RT above threshold
    slot->buttonDown[9] = true;  // GP_START
    slot->buttonValue[0] = 1.0f;
    slot->buttonValue[6] = 0.375f; // analog LT below threshold: down=false, value nonzero
    slot->buttonValue[7] = 0.875f;
    slot->buttonValue[9] = 1.0f;
    snprintf(slot->description, sizeof(slot->description), "Test Controller");
    snprintf(slot->guid, sizeof(slot->guid), "test-guid-0123456789");
    slot->axisValue[0] = 0.3125f;
    slot->axisValue[1] = -0.6875f;
    slot->axisValue[2] = 0.125f;
    slot->axisValue[3] = -0.25f;
    source.gamepads->connectedCount = 1;

    FILE* file = tmpfile();
    CHECK_TRUE(file != nullptr, "tmpfile must open");
    if (file == nullptr) return 1;

    CHECK_TRUE(InputRecording_writeFrame(file, &source), "InputRecording_writeFrame first frame succeeds");
    double originalScreenX = source.mouse->screenX;
    source.mouse->screenX = 200.5;
    CHECK_TRUE(InputRecording_writeFrame(file, &source), "InputRecording_writeFrame second newline-delimited frame succeeds");
    source.mouse->screenX = originalScreenX;
    rewind(file);
    CHECK_TRUE(InputRecording_readFrame(file, &dest), "InputRecording_readFrame first frame succeeds");
    Runner secondDest;
    initRunner(&secondDest);
    CHECK_TRUE(InputRecording_readFrame(file, &secondDest), "InputRecording_readFrame consumes exactly one line and reads second frame");
    CHECK_DOUBLE(200.5, secondDest.mouse->screenX, "second newline-delimited frame round-trips independently");
    freeRunner(&secondDest);
    fclose(file);

    CHECK_TRUE(dest.keyboard->keyPressed['Z'], "keyboard press round-trips");
    CHECK_TRUE(dest.keyboard->keyReleased['X'], "keyboard release round-trips");

    CHECK_DOUBLE(456.5, dest.mouse->roomX, "mouse room X round-trips");
    CHECK_DOUBLE(-78.75, dest.mouse->roomY, "mouse room Y round-trips");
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
    CHECK_FLOAT(0.375f, outSlot->buttonValue[6], "analog LT precision round-trips");
    CHECK_FLOAT(0.875f, outSlot->buttonValue[7], "analog RT precision round-trips");
    CHECK_TRUE(!outSlot->buttonDown[6], "below-threshold LT stays digitally up");
    CHECK_TRUE(strcmp(outSlot->description, "Test Controller") == 0, "gamepad description round-trips");
    CHECK_TRUE(strcmp(outSlot->guid, "test-guid-0123456789") == 0, "gamepad GUID round-trips");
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
    // A third dense frame releases the gamepad face button. Absolute gamepad
    // recording must reconstruct exactly that release edge on playback; this is
    // the same transition truth restore handback reconciles for live input.
    source.gamepads->slots[0].buttonDown[0] = false;
    source.gamepads->slots[0].buttonValue[0] = 0.0f;
    InputRecording_processFrame(recorder, &source, 2);
    CHECK_TRUE(InputRecording_save(recorder), "v2 InputRecording_save succeeds");
    InputRecording_free(recorder);

    InputRecording* v2Playback = InputRecording_createPlayer(v2Path, nullptr);
    CHECK_TRUE(InputRecording_playbackHasMouse(v2Playback), "v2 container advertises mouse channel");
    CHECK_TRUE(InputRecording_playbackHasGamepads(v2Playback), "v2 container advertises gamepad channel");
    Runner containerDest;
    initRunner(&containerDest);
    InputRecording_processFrame(v2Playback, &containerDest, 0);
    CHECK_TRUE(containerDest.keyboard->keyPressed['Z'], "v2 container keyboard press round-trips");
    CHECK_DOUBLE(456.5, containerDest.mouse->roomX, "v2 container mouse room X round-trips");
    CHECK_TRUE(containerDest.mouse->buttonDown[GML_MB_LEFT - 1], "v2 container mouse button round-trips");
    CHECK_TRUE(containerDest.gamepads->slots[0].connected, "v2 container gamepad connection round-trips");
    CHECK_FLOAT(-0.6875f, containerDest.gamepads->slots[0].axisValue[1], "v2 container gamepad axis round-trips");
    CHECK_TRUE(containerDest.mouse->buttonPressed[GML_MB_LEFT - 1], "v2 frame 0 mouse press edge reconstructs");
    CHECK_TRUE(containerDest.mouse->buttonPressed[GML_MB_MIDDLE - 1], "v2 same-frame mouse click press edge reconstructs");
    CHECK_TRUE(containerDest.mouse->buttonReleased[GML_MB_MIDDLE - 1], "v2 same-frame mouse click release edge reconstructs");
    CHECK_TRUE(containerDest.gamepads->slots[0].buttonPressed[0], "v2 frame 0 gamepad press edge reconstructs");
    CHECK_FLOAT(0.375f, containerDest.gamepads->slots[0].buttonValue[6], "v2 analog trigger precision round-trips");
    CHECK_TRUE(strcmp(containerDest.gamepads->slots[0].description, "Test Controller") == 0, "v2 gamepad description round-trips");
    CHECK_TRUE(strcmp(containerDest.gamepads->slots[0].guid, "test-guid-0123456789") == 0, "v2 gamepad GUID round-trips");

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
    CHECK_TRUE(strcmp(containerDest.gamepads->slots[0].description, "Test Controller") == 0, "v2 frame 1 gamepad metadata persists without duplication");
    CHECK_TRUE(strcmp(containerDest.gamepads->slots[0].guid, "test-guid-0123456789") == 0, "v2 frame 1 gamepad GUID persists without duplication");

    RunnerKeyboard_beginFrame(containerDest.keyboard);
    RunnerMouse_beginFrame(containerDest.mouse);
    RunnerGamepad_beginFrame(containerDest.gamepads);
    InputRecording_processFrame(v2Playback, &containerDest, 2);
    CHECK_TRUE(!containerDest.gamepads->slots[0].buttonDown[0], "v2 frame 2 gamepad button is up");
    CHECK_TRUE(containerDest.gamepads->slots[0].buttonDownPrev[0], "v2 frame 2 gamepad previous-down provenance is retained");
    CHECK_TRUE(containerDest.gamepads->slots[0].buttonReleased[0], "v2 frame 2 gamepad release edge reconstructs");
    CHECK_TRUE(!containerDest.gamepads->slots[0].buttonPressed[0], "v2 frame 2 gamepad release does not refire press");

    // Pre-Draw mouse reapplication is positional-only. It must recompute room
    // coordinates through the post-step camera while preserving mouse_clear()
    // mutations made by game code during the step.
    Room containerRoom = {0};
    containerRoom.width = 256;
    containerRoom.height = 128;
    containerDest.currentRoom = &containerRoom;
    containerDest.renderGameW = 256;
    containerDest.renderGameH = 128;
    containerDest.viewsEnabled = true;
    containerDest.views[0].enabled = true;
    containerDest.views[0].portX = 0;
    containerDest.views[0].portY = 0;
    containerDest.views[0].portWidth = 256;
    containerDest.views[0].portHeight = 128;
    containerDest.views[0].cameraId = 0;
    containerDest.views[0].surfaceId = -1;
    containerDest.defaultCameras[0].allocated = true;
    containerDest.defaultCameras[0].viewX = 349.0f; // camera moved +16 during the step
    containerDest.defaultCameras[0].viewY = -166.0f;
    containerDest.defaultCameras[0].viewWidth = 256;
    containerDest.defaultCameras[0].viewHeight = 128;
    containerDest.defaultCameras[0].viewAngle = 0.0f;
    containerDest.mouse->screenX = 1.0;
    containerDest.mouse->screenY = 2.0;
    RunnerMouse_clear(containerDest.mouse, GML_MB_LEFT);
    InputRecording_reapplyPlaybackMouse(v2Playback, &containerDest);
    CHECK_DOUBLE(123.5, containerDest.mouse->screenX, "pre-Draw mouse reapply restores recorded screen X");
    CHECK_DOUBLE(87.25, containerDest.mouse->screenY, "pre-Draw mouse reapply restores recorded screen Y");
    CHECK_DOUBLE(472.5, containerDest.mouse->roomX, "pre-Draw mouse reapply recomputes room X through post-step camera");
    CHECK_DOUBLE(-78.75, containerDest.mouse->roomY, "pre-Draw mouse reapply recomputes room Y through post-step camera");
    CHECK_TRUE(!containerDest.mouse->buttonDown[GML_MB_LEFT - 1], "pre-Draw mouse reapply preserves mouse_clear button state");
    CHECK_TRUE(!containerDest.mouse->buttonPressed[GML_MB_LEFT - 1], "pre-Draw mouse reapply does not resurrect press edges");
    InputRecording_free(v2Playback);
    freeRunner(&containerDest);

    // Save-state meta-key provenance: a legacy/hand-edited artifact can carry
    // F9-F11, and replaying it with the save-state surface OFF preserves the
    // legacy bytes exactly. With the surface ON, application of those recorded
    // keys is suppressed before the keyboard state can expose or re-record a
    // meta press. Separately, capture filtering prevents live meta presses from
    // entering new artifacts at all.
    const char* metaPath = "test_input_recording_meta.json";
    Runner metaSource;
    initRunner(&metaSource);
    RunnerKeyboard_onKeyDown(metaSource.keyboard, VK_F9);
    InputRecording* metaRecorder = InputRecording_createRecorder(metaPath);
    InputRecording_processFrame(metaRecorder, &metaSource, 0);
    CHECK_TRUE(InputRecording_save(metaRecorder), "meta-key input recording saves");
    InputRecording_free(metaRecorder);
    freeRunner(&metaSource);

    InputRecording* unfilteredMetaPlayback = InputRecording_createPlayer(metaPath, nullptr);
    Runner unfilteredMetaDest;
    initRunner(&unfilteredMetaDest);
    InputRecording_processFrame(unfilteredMetaPlayback, &unfilteredMetaDest, 0);
    CHECK_TRUE(unfilteredMetaDest.keyboard->keyPressed[VK_F9],
        "save-state-off playback preserves legacy recorded F9 bytes");
    InputRecording_free(unfilteredMetaPlayback);
    freeRunner(&unfilteredMetaDest);

    InputRecording* filteredMetaPlayback = InputRecording_createPlayer(metaPath, nullptr);
    filteredMetaPlayback->filterSaveStateKeys = true;
    Runner filteredMetaDest;
    initRunner(&filteredMetaDest);
    InputRecording_processFrame(filteredMetaPlayback, &filteredMetaDest, 0);
    CHECK_TRUE(!filteredMetaDest.keyboard->keyPressed[VK_F9],
        "save-state playback drops recorded F9 press provenance");
    CHECK_TRUE(!filteredMetaDest.keyboard->keyDown[VK_F9],
        "save-state playback does not hold recorded F9");
    CHECK_TRUE(filteredMetaDest.keyboard->lastKey != VK_F9,
        "save-state playback does not expose recorded F9 as keyboard lastKey");
    InputRecording_free(filteredMetaPlayback);
    freeRunner(&filteredMetaDest);
    remove(metaPath);

    const char* metaCapturePath = "test_input_recording_meta_capture.json";
    Runner metaCaptureSource;
    initRunner(&metaCaptureSource);
    RunnerKeyboard_onKeyDown(metaCaptureSource.keyboard, VK_F10);
    InputRecording* metaCaptureRecorder = InputRecording_createRecorder(metaCapturePath);
    metaCaptureRecorder->filterSaveStateKeys = true;
    InputRecording_processFrame(metaCaptureRecorder, &metaCaptureSource, 0);
    CHECK_TRUE(InputRecording_save(metaCaptureRecorder), "filtered meta-key capture saves");
    InputRecording_free(metaCaptureRecorder);
    freeRunner(&metaCaptureSource);

    InputRecording* metaCapturePlayback = InputRecording_createPlayer(metaCapturePath, nullptr);
    Runner metaCaptureDest;
    initRunner(&metaCaptureDest);
    InputRecording_processFrame(metaCapturePlayback, &metaCaptureDest, 0);
    CHECK_TRUE(!metaCaptureDest.keyboard->keyPressed[VK_F10],
        "save-state recording capture never writes live F10");
    InputRecording_free(metaCapturePlayback);
    freeRunner(&metaCaptureDest);
    remove(metaCapturePath);

    // Strict v2 validation: corrupted/partial logs must be rejected rather
    // than silently zero-filled into plausible replay input.
    char* validV2 = readTextFile(v2Path);
    CHECK_TRUE(validV2 != nullptr, "valid v2 fixture reads back");
    if (validV2 != nullptr) {
        const char* invalidPath = "test_input_recording_invalid.json";

        int descriptionCount = 0;
        for (const char* cursor = validV2; (cursor = strstr(cursor, "\"description\"")) != nullptr; cursor++) {
            descriptionCount++;
        }
        CHECK_TRUE(descriptionCount == 1, "gamepad metadata is written once on the connection rising edge");

        const char* connectedMetadata = "\"metadata\":{\"0\":{\"description\":\"Test Controller\",\"guid\":\"test-guid-0123456789\"}}";
        char* missingConnectionMetadata = replaceOnce(validV2, connectedMetadata, "\"metadata\":{}");
        CHECK_TRUE(missingConnectionMetadata != nullptr, "missing-connection-metadata fixture mutation succeeds");
        if (missingConnectionMetadata != nullptr) {
            expectInvalidRecording("v2 rejects missing rising-edge gamepad metadata", invalidPath, missingConnectionMetadata);
            free(missingConnectionMetadata);
        }

        char* redefinedMetadata = replaceOnce(validV2, "\"metadata\":{}", connectedMetadata);
        CHECK_TRUE(redefinedMetadata != nullptr, "redefined-metadata fixture mutation succeeds");
        if (redefinedMetadata != nullptr) {
            expectInvalidRecording("v2 rejects redefinition of immutable gamepad metadata", invalidPath, redefinedMetadata);
            free(redefinedMetadata);
        }

        char* wrongType = replaceOnce(validV2, "\"x\":456.5", "\"x\":false");
        CHECK_TRUE(wrongType != nullptr, "wrong-type fixture mutation succeeds");
        if (wrongType != nullptr) {
            expectInvalidRecording("v2 rejects wrongly-typed mouse x", invalidPath, wrongType);
            free(wrongType);
        }

        char* missingMouseField = replaceOnce(validV2, "\"normalizedY\":0.6875,", "");
        CHECK_TRUE(missingMouseField != nullptr, "missing-field fixture mutation succeeds");
        if (missingMouseField != nullptr) {
            expectInvalidRecording("v2 rejects missing mouse normalizedY", invalidPath, missingMouseField);
            free(missingMouseField);
        }

        char* shortAxes = dropLastArrayElement(validV2, "\"axes\"");
        CHECK_TRUE(shortAxes != nullptr, "short-array fixture mutation succeeds");
        if (shortAxes != nullptr) {
            expectInvalidRecording("v2 rejects short axes array", invalidPath, shortAxes);
            free(shortAxes);
        }

        char* shortTriggers = dropLastArrayElement(validV2, "\"triggerValues\"");
        CHECK_TRUE(shortTriggers != nullptr, "short-trigger-array fixture mutation succeeds");
        if (shortTriggers != nullptr) {
            expectInvalidRecording("v2 rejects short triggerValues array", invalidPath, shortTriggers);
            free(shortTriggers);
        }

        char* wrongConnectedMaskType = replaceOnce(validV2, "\"connectedMask\":1", "\"connectedMask\":true");
        CHECK_TRUE(wrongConnectedMaskType != nullptr, "wrong-connected-mask fixture mutation succeeds");
        if (wrongConnectedMaskType != nullptr) {
            expectInvalidRecording("v2 rejects wrongly-typed gamepad connectedMask", invalidPath, wrongConnectedMaskType);
            free(wrongConnectedMaskType);
        }

        char* nonCanonical = replaceOnce(validV2, "\"frames\":{\"0\"", "\"frames\":{\"01\"");
        CHECK_TRUE(nonCanonical != nullptr, "non-canonical fixture mutation succeeds");
        if (nonCanonical != nullptr) {
            expectInvalidRecording("v2 rejects non-canonical frame key", invalidPath, nonCanonical);
            free(nonCanonical);
        }

        char* sparseHuge = replaceOnce(validV2, "\"frames\":{\"0\"", "\"frames\":{\"999999\"");
        CHECK_TRUE(sparseHuge != nullptr, "sparse fixture mutation succeeds");
        if (sparseHuge != nullptr) {
            expectInvalidRecording("v2 rejects sparse huge frame key", invalidPath, sparseHuge);
            free(sparseHuge);
        }

        char* duplicate = replaceOnce(validV2, "},\"2\":", "},\"0\":");
        CHECK_TRUE(duplicate != nullptr, "duplicate fixture mutation succeeds");
        if (duplicate != nullptr) {
            expectInvalidRecording("v2 rejects duplicate frame key", invalidPath, duplicate);
            free(duplicate);
        }

        free(validV2);
    }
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

    // Restore fast-forward input shield regression: live platform mutations
    // (including a debug room-jump key and text input) must be rolled back to
    // the clean post-beginFrame state before the recorded frame is applied.
    Runner shielded;
    initRunner(&shielded);
    RunnerKeyboard_onKeyDown(shielded.keyboard, 'X');
    RunnerKeyboard_beginFrame(shielded.keyboard); // X is now a held key, not a fresh edge
    strcpy(shielded.keyboard->string, "abc");
    shielded.keyboard->stringLen = 3;
    shielded.keyboard->lastChar[0] = 'c';
    shielded.mouse->screenX = 10.0;
    shielded.mouse->screenY = 20.0;

    InputLiveStateSnapshot liveSnapshot;
    InputLiveStateSnapshot_capture(&liveSnapshot, &shielded);

    RunnerKeyboard_onKeyDown(shielded.keyboard, VK_PAGEUP);
    RunnerKeyboard_onCharacter(shielded.keyboard, 'z');
    RunnerMouse_onButtonDown(shielded.mouse, GML_MB_LEFT);
    RunnerMouse_onWheel(shielded.mouse, 1.0);
    shielded.mouse->screenX = 999.0;
    shielded.gamepads->connectedCount = 1;
    shielded.gamepads->slots[0].connected = true;
    shielded.gamepads->slots[0].buttonDown[0] = true;
    shielded.gamepads->slots[0].buttonPressed[0] = true;
    shielded.gamepads->slots[0].axisValue[0] = 1.0f;
    snprintf(shielded.gamepads->slots[0].description, sizeof(shielded.gamepads->slots[0].description), "%s", "live controller");

    InputLiveStateSnapshot_restore(&liveSnapshot, &shielded);
    CHECK_TRUE(shielded.keyboard->keyDown['X'], "input shield preserves recorded-lineage held key");
    CHECK_TRUE(!shielded.keyboard->keyPressed['X'], "input shield does not refire preserved held key");
    CHECK_TRUE(!shielded.keyboard->keyDown[VK_PAGEUP], "input shield erases live debug keyDown");
    CHECK_TRUE(!shielded.keyboard->keyPressed[VK_PAGEUP], "input shield erases live debug keyPressed");
    CHECK_TRUE(shielded.keyboard->lastKey == 'X', "input shield restores keyboard lastKey");
    CHECK_TRUE(shielded.keyboard->lastChar[0] == 'c', "input shield restores keyboard lastChar");
    CHECK_TRUE(shielded.keyboard->stringLen == 3 && strcmp(shielded.keyboard->string, "abc") == 0,
        "input shield rolls back live text input");
    CHECK_TRUE(!shielded.mouse->buttonDown[GML_MB_LEFT - 1], "input shield erases live mouse button");
    CHECK_TRUE(!shielded.mouse->buttonPressed[GML_MB_LEFT - 1], "input shield erases live mouse press edge");
    CHECK_TRUE(!shielded.mouse->wheelUp, "input shield erases live mouse wheel edge");
    CHECK_DOUBLE(10.0, shielded.mouse->screenX, "input shield restores mouse position channel");
    CHECK_TRUE(shielded.gamepads->connectedCount == 0, "input shield erases live gamepad count");
    CHECK_TRUE(!shielded.gamepads->slots[0].connected, "input shield erases live gamepad connection");
    CHECK_TRUE(!shielded.gamepads->slots[0].buttonDown[0], "input shield erases live gamepad button");
    CHECK_FLOAT(0.0f, shielded.gamepads->slots[0].axisValue[0], "input shield erases live gamepad axis");
    freeRunner(&shielded);

    // ===[ Checkpoint recording reload (R7) ]===
    // Branch-A checkpoint artifact: 100 dense frames whose per-frame identity
    // marker is mouseScreenX = 1000 + i. Frame zero presses 'Z' once and a
    // gamepad stays connected from the start, so connection-scoped metadata
    // must deep-copy across the reload.
    const char* reloadCheckpointPath = "test_input_reload_checkpoint.json";
    const char* reloadLivePath = "test_input_reload_live.json";
    Runner reloadSource;
    initRunner(&reloadSource);
    reloadSource.gamepads->slots[0].connected = true;
    reloadSource.gamepads->connectedCount = 1;
    snprintf(reloadSource.gamepads->slots[0].description, sizeof(reloadSource.gamepads->slots[0].description), "%s", "ReloadPad");
    snprintf(reloadSource.gamepads->slots[0].guid, sizeof(reloadSource.gamepads->slots[0].guid), "%s", "reload-pad-guid");
    RunnerKeyboard_onKeyDown(reloadSource.keyboard, 'Z');
    InputRecording* checkpointRecorder = InputRecording_createRecorder(reloadCheckpointPath);
    for (int i = 0; i < 100; i++) {
        reloadSource.mouse->screenX = 1000.0 + i;
        reloadSource.mouse->screenY = 2000.0 + 0.5 * i;
        InputRecording_captureFrame(checkpointRecorder, &reloadSource);
        if (i == 0) RunnerKeyboard_beginFrame(reloadSource.keyboard);
    }
    CHECK_TRUE(InputRecording_save(checkpointRecorder), "reload checkpoint input artifact saves");
    InputRecording_free(checkpointRecorder);
    freeRunner(&reloadSource);

    Runner reloadLive;
    initRunner(&reloadLive);

    // save@100 / load@50 shape at the API level: the live buffer holds 120
    // branch-B frames (mouseScreenX 9000+i). Rewinding to frame 50 must
    // replace it with exactly the checkpoint's 0..49 prefix loaded from the
    // checkpoint file: never truncation that strands branch-B frames inside
    // the prefix, never a splice of branch-B provenance onto branch-A.
    InputRecording* liveRecording = InputRecording_createRecorder(reloadLivePath);
    for (int i = 0; i < 120; i++) {
        reloadLive.mouse->screenX = 9000.0 + i;
        InputRecording_captureFrame(liveRecording, &reloadLive);
    }
    CHECK_TRUE(arrlen(liveRecording->recordedFrames) == 120, "branch-B live buffer is full before reload");

    CHECK_TRUE(InputRecording_reloadFromCheckpoint(liveRecording, reloadCheckpointPath, reloadLivePath, 50, false),
        "interactive checkpoint reload succeeds");
    CHECK_TRUE(liveRecording->isRecording, "reloaded recording stays in live-record mode");
    CHECK_TRUE(liveRecording->recordFilePath == reloadLivePath,
        "reloaded record path remains the caller's live output path");
    CHECK_TRUE(!liveRecording->isPlayback, "interactive reload disengages playback");
    CHECK_TRUE(!liveRecording->playbackEnded, "interactive reload leaves no ended playback state");
    CHECK_TRUE(liveRecording->lastAppliedPlaybackFrame == -1, "interactive reload resets lastAppliedPlaybackFrame");
    CHECK_TRUE(arrlen(liveRecording->recordedFrames) == 50, "reload keeps exactly the checkpoint 0..N-1 prefix");
    if (arrlen(liveRecording->recordedFrames) == 50) {
        bool prefixMatchesCheckpoint = true;
        bool prefixIsNotBranchB = true;
        for (int i = 0; i < 50; i++) {
            if (liveRecording->recordedFrames[i].mouseScreenX != 1000.0 + i) prefixMatchesCheckpoint = false;
            if (liveRecording->recordedFrames[i].mouseScreenX == 9000.0 + i) prefixIsNotBranchB = false;
        }
        CHECK_TRUE(prefixMatchesCheckpoint, "reloaded prefix reproduces checkpoint frames 0..N-1 exactly");
        CHECK_TRUE(prefixIsNotBranchB, "reloaded prefix is never spliced branch-B content");
        CHECK_TRUE(arrlen(liveRecording->recordedFrames[0].gamepadMetadata) == 1,
            "checkpoint gamepad metadata deep-copies into the reloaded prefix");
        if (arrlen(liveRecording->recordedFrames[0].gamepadMetadata) == 1) {
            CHECK_TRUE(strcmp(liveRecording->recordedFrames[0].gamepadMetadata[0].description, "ReloadPad") == 0,
                "reloaded gamepad metadata description round-trips");
            CHECK_TRUE(strcmp(liveRecording->recordedFrames[0].gamepadMetadata[0].guid, "reload-pad-guid") == 0,
                "reloaded gamepad metadata guid round-trips");
        }
    }

    // Future live capture appends after the prefix, so the next save is dense
    // with no truncation and no splice.
    for (int i = 0; i < 10; i++) {
        reloadLive.mouse->screenX = 5000.0 + i;
        InputRecording_captureFrame(liveRecording, &reloadLive);
    }
    CHECK_TRUE(arrlen(liveRecording->recordedFrames) == 60, "live capture appends densely after the reloaded prefix");
    CHECK_TRUE(InputRecording_save(liveRecording), "reloaded recording saves a dense continuation log");
    InputRecording* continuationVerify = InputRecording_tryCreatePlayer(reloadLivePath, nullptr);
    CHECK_TRUE(continuationVerify != nullptr && continuationVerify->playbackFrameCount == 60,
        "saved continuation log parses at exactly 60 dense frames");
    if (continuationVerify != nullptr && continuationVerify->playbackFrameCount == 60) {
        bool denseLineage = true;
        for (int i = 0; i < 60; i++) {
            double expected = i < 50 ? 1000.0 + i : 5000.0 + (i - 50);
            if (continuationVerify->playbackFrames[i].mouseScreenX != expected) denseLineage = false;
        }
        CHECK_TRUE(denseLineage, "saved continuation log is checkpoint prefix then live frames with no splice");
    }
    if (continuationVerify != nullptr) InputRecording_free(continuationVerify);

    // Second rewind at the checkpoint's full length over the played-on
    // branch, in the same live object: the buffer now holds [checkpoint
    // 0..49][continuation 50..59]. Reloading at N=100 must install checkpoint
    // frames 0..99 wholesale; a truncation regression would strand the buffer
    // at 60 frames, and a splice regression would keep the 5000-series
    // continuation lineage at frames 50..59 instead of checkpoint frames.
    CHECK_TRUE(InputRecording_reloadFromCheckpoint(liveRecording, reloadCheckpointPath, reloadLivePath, 100, false),
        "second interactive reload at the full checkpoint length succeeds");
    CHECK_TRUE(arrlen(liveRecording->recordedFrames) == 100,
        "second reload installs exactly the full 0..99 checkpoint prefix");
    if (arrlen(liveRecording->recordedFrames) == 100) {
        bool fullPrefixOk = true;
        for (int i = 0; i < 100; i++) {
            if (liveRecording->recordedFrames[i].mouseScreenX != 1000.0 + i) fullPrefixOk = false;
        }
        CHECK_TRUE(fullPrefixOk, "second reload replaces played-on continuation frames with checkpoint lineage");
    }
    for (int i = 0; i < 5; i++) {
        reloadLive.mouse->screenX = 7000.0 + i;
        InputRecording_captureFrame(liveRecording, &reloadLive);
    }
    CHECK_TRUE(arrlen(liveRecording->recordedFrames) == 105, "live capture appends after the full checkpoint prefix");
    CHECK_TRUE(InputRecording_save(liveRecording), "second-reload continuation saves densely");
    InputRecording* secondVerify = InputRecording_tryCreatePlayer(reloadLivePath, nullptr);
    CHECK_TRUE(secondVerify != nullptr && secondVerify->playbackFrameCount == 105,
        "second-reload saved log parses at exactly 105 dense frames");
    if (secondVerify != nullptr && secondVerify->playbackFrameCount == 105) {
        bool secondDense = true;
        for (int i = 0; i < 105; i++) {
            double expected = i < 100 ? 1000.0 + i : 7000.0 + (i - 100);
            if (secondVerify->playbackFrames[i].mouseScreenX != expected) secondDense = false;
        }
        CHECK_TRUE(secondDense, "second-reload saved log is full checkpoint prefix then live frames with no splice");
    }
    if (secondVerify != nullptr) InputRecording_free(secondVerify);

    // The loop's just-ended detector (wasEnded -> apply -> justEnded) can
    // never fire after an interactive reload because playback is disengaged.
    Runner interactiveDest;
    initRunner(&interactiveDest);
    bool wasEndedInteractive = liveRecording->playbackEnded;
    InputRecording_applyPlaybackFrame(liveRecording, &interactiveDest, 50);
    bool justEndedInteractive = liveRecording->isPlayback && !wasEndedInteractive && liveRecording->playbackEnded;
    CHECK_TRUE(!justEndedInteractive, "interactive reload never raises inputPlaybackJustEnded");
    CHECK_DOUBLE(0.0, interactiveDest.mouse->screenX, "interactive reload never reapplies recorded input");
    InputRecording_free(liveRecording);
    freeRunner(&interactiveDest);

    // Deterministic-continuation oracle mode. InputRecording has no
    // deterministicContinuation channel, so the pinned oracle state is
    // isPlayback=true + playbackEnded=true: bitwise the same shape as the
    // uninterrupted oracle lane's naturally exhausted recording, dense
    // playback frames through N-1, and no fresh just-ended transition because
    // the ended state is never newly observed.
    InputRecording* oracleRecording = InputRecording_createRecorder(reloadLivePath);
    for (int i = 0; i < 120; i++) {
        reloadLive.mouse->screenX = 9000.0 + i;
        InputRecording_captureFrame(oracleRecording, &reloadLive);
    }
    CHECK_TRUE(InputRecording_reloadFromCheckpoint(oracleRecording, reloadCheckpointPath, reloadLivePath, 50, true),
        "oracle checkpoint reload succeeds");
    CHECK_TRUE(oracleRecording->isRecording, "oracle reload stays in live-record mode");
    CHECK_TRUE(oracleRecording->recordFilePath == reloadLivePath,
        "oracle reload record path remains the caller's live output path");
    CHECK_TRUE(oracleRecording->isPlayback, "oracle reload keeps input playback engaged");
    CHECK_TRUE(oracleRecording->playbackEnded, "oracle reload pins input playback already-ended");
    CHECK_TRUE(oracleRecording->playbackFrameCount == 50, "oracle playback frames are dense exactly through N-1");
    CHECK_TRUE(oracleRecording->playbackFrames != nullptr, "oracle playback frame storage exists");
    if (oracleRecording->playbackFrames != nullptr && oracleRecording->playbackFrameCount == 50) {
        CHECK_DOUBLE(1000.0 + 49, oracleRecording->playbackFrames[49].mouseScreenX,
            "oracle terminal playback frame is checkpoint frame N-1");
        CHECK_DOUBLE(1000.0, oracleRecording->playbackFrames[0].mouseScreenX,
            "oracle first playback frame is checkpoint frame zero");
    }
    CHECK_TRUE(oracleRecording->playbackHasMouse, "oracle reload preserves the mouse channel flag");
    CHECK_TRUE(oracleRecording->playbackHasGamepads, "oracle reload preserves the gamepad channel flag");
    CHECK_TRUE(oracleRecording->lastAppliedPlaybackFrame == -1, "oracle reload resets lastAppliedPlaybackFrame");
    CHECK_TRUE(arrlen(oracleRecording->recordedFrames) == 50, "oracle recorded prefix matches checkpoint length");

    // Ownership: recorded and playback copies of the same checkpoint frame
    // must be independent deep copies, never aliased stb_ds arrays.
    CHECK_TRUE(arrlen(oracleRecording->recordedFrames[0].keysPressed) == 1
        && arrlen(oracleRecording->playbackFrames[0].keysPressed) == 1,
        "oracle reload deep-copies key arrays into both channels");
    if (arrlen(oracleRecording->recordedFrames[0].keysPressed) == 1
        && arrlen(oracleRecording->playbackFrames[0].keysPressed) == 1) {
        CHECK_TRUE(oracleRecording->recordedFrames[0].keysPressed != oracleRecording->playbackFrames[0].keysPressed,
            "recorded and playback key arrays never alias");
        CHECK_TRUE(oracleRecording->playbackFrames[0].keysPressed[0] == 'Z',
            "playback key copy holds the checkpoint press");
        oracleRecording->recordedFrames[0].keysPressed[0] = 'Q';
        CHECK_TRUE(oracleRecording->playbackFrames[0].keysPressed[0] == 'Z',
            "mutating the recorded copy never leaks into the playback copy");
        oracleRecording->recordedFrames[0].keysPressed[0] = 'Z';
    }
    CHECK_TRUE(arrlen(oracleRecording->recordedFrames[0].gamepadMetadata) == 1
        && arrlen(oracleRecording->playbackFrames[0].gamepadMetadata) == 1,
        "oracle reload deep-copies metadata into both channels");
    if (arrlen(oracleRecording->recordedFrames[0].gamepadMetadata) == 1
        && arrlen(oracleRecording->playbackFrames[0].gamepadMetadata) == 1) {
        CHECK_TRUE(oracleRecording->recordedFrames[0].gamepadMetadata != oracleRecording->playbackFrames[0].gamepadMetadata,
            "recorded and playback metadata arrays never alias");
    }

    // Post-restore frame numbers are all >= N == playbackFrameCount, so no
    // recorded frame can ever apply and the already-ended state never raises
    // a fresh transition on the rewind.
    Runner oracleDest;
    initRunner(&oracleDest);
    for (int frameNumber = 50; frameNumber < 53; frameNumber++) {
        bool wasEnded = oracleRecording->playbackEnded;
        InputRecording_applyPlaybackFrame(oracleRecording, &oracleDest, frameNumber);
        bool justEnded = oracleRecording->isPlayback && !wasEnded && oracleRecording->playbackEnded;
        CHECK_TRUE(!justEnded, "oracle reload never raises a spurious inputPlaybackJustEnded transition");
    }
    CHECK_DOUBLE(0.0, oracleDest.mouse->screenX, "oracle playback never applies frames beyond the dense prefix");
    CHECK_TRUE(!oracleDest.keyboard->keyDown['Z'], "oracle continuation input stays neutral");
    InputRecording_free(oracleRecording);
    freeRunner(&oracleDest);

    // Boundary shapes: N covering the whole artifact is legal, and a frame-zero
    // restore reloads an empty prefix.
    InputRecording* fullReload = InputRecording_createRecorder(reloadLivePath);
    CHECK_TRUE(InputRecording_reloadFromCheckpoint(fullReload, reloadCheckpointPath, reloadLivePath, 100, false),
        "reload accepts a frame count covering the full artifact");
    CHECK_TRUE(arrlen(fullReload->recordedFrames) == 100, "full-length reload keeps all 100 frames");
    InputRecording_free(fullReload);

    InputRecording* zeroReload = InputRecording_createRecorder(reloadLivePath);
    CHECK_TRUE(InputRecording_reloadFromCheckpoint(zeroReload, reloadCheckpointPath, reloadLivePath, 0, false),
        "reload accepts a zero frame count for a frame-zero restore");
    CHECK_TRUE(arrlen(zeroReload->recordedFrames) == 0, "zero-length reload leaves an empty recorded prefix");
    InputRecording_free(zeroReload);

    // Validation failures must reject cleanly without mutating the live
    // object: no truncation, no partial prefix installation, no flag drift.
    InputRecording* guarded = InputRecording_createPlayer(reloadCheckpointPath, reloadLivePath);
    CHECK_TRUE(guarded != nullptr, "guarded playback+record object opens");
    if (guarded != nullptr) {
        for (int i = 0; i < 7; i++) {
            reloadLive.mouse->screenX = 7000.0 + i;
            InputRecording_captureFrame(guarded, &reloadLive);
        }

        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, "test_input_reload_missing.json", reloadLivePath, 4, false),
            "reload rejects a missing checkpoint file");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadCheckpointPath, reloadLivePath, 101, false),
            "reload rejects a frame count beyond the checkpoint artifact length");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadCheckpointPath, reloadLivePath, -1, false),
            "reload rejects a negative frame count");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadCheckpointPath, reloadCheckpointPath, 50, false),
            "reload rejects redirecting the live output onto the checkpoint artifact");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(nullptr, reloadCheckpointPath, reloadLivePath, 50, false),
            "reload rejects a null recording");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, nullptr, reloadLivePath, 50, false),
            "reload rejects a null checkpoint path");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadCheckpointPath, nullptr, 50, false),
            "reload rejects a null live output path");

        // Legacy v1 artifacts are not dense canonical logs and must be
        // rejected as checkpoint provenance even when they parse.
        const char* reloadV1Path = "test_input_reload_v1.json";
        CHECK_TRUE(writeTextFile(reloadV1Path, "{\"0\":{\"keysPressed\":[90],\"keysReleased\":[]}}\n"),
            "v1 reload fixture write succeeds");
        CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadV1Path, reloadLivePath, 1, false),
            "reload rejects non-canonical v1 checkpoint artifacts");
        remove(reloadV1Path);

        // Sparse/corrupt v2 artifacts are rejected by the strict container
        // validation underneath the reload.
        char* validCheckpointText = readTextFile(reloadCheckpointPath);
        CHECK_TRUE(validCheckpointText != nullptr, "reload checkpoint artifact reads back");
        if (validCheckpointText != nullptr) {
            const char* reloadInvalidPath = "test_input_reload_invalid.json";
            char* sparse = replaceOnce(validCheckpointText, "\"frames\":{\"0\"", "\"frames\":{\"99999\"");
            CHECK_TRUE(sparse != nullptr, "sparse reload fixture mutation succeeds");
            if (sparse != nullptr) {
                CHECK_TRUE(writeTextFile(reloadInvalidPath, sparse), "sparse reload fixture write succeeds");
                CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadInvalidPath, reloadLivePath, 50, false),
                    "reload rejects sparse non-dense checkpoint artifacts");
                free(sparse);
            }
            char* wrongType = replaceOnce(validCheckpointText, "\"connectedMask\":1", "\"connectedMask\":true");
            CHECK_TRUE(wrongType != nullptr, "wrong-type reload fixture mutation succeeds");
            if (wrongType != nullptr) {
                CHECK_TRUE(writeTextFile(reloadInvalidPath, wrongType), "wrong-type reload fixture write succeeds");
                CHECK_TRUE(!InputRecording_reloadFromCheckpoint(guarded, reloadInvalidPath, reloadLivePath, 50, false),
                    "reload rejects schema-invalid checkpoint artifacts");
                free(wrongType);
            }
            remove(reloadInvalidPath);
            free(validCheckpointText);
        }

        CHECK_TRUE(guarded->isPlayback && !guarded->playbackEnded,
            "failed reloads leave playback engagement untouched");
        CHECK_TRUE(guarded->playbackFrameCount == 100, "failed reloads leave the playback frame count untouched");
        CHECK_TRUE(guarded->playbackFrames[0].mouseScreenX == 1000.0,
            "failed reloads leave playback frame content untouched");
        CHECK_TRUE(arrlen(guarded->recordedFrames) == 7, "failed reloads leave the recorded buffer untouched");
        if (arrlen(guarded->recordedFrames) == 7) {
            bool untouched = true;
            for (int i = 0; i < 7; i++) {
                if (guarded->recordedFrames[i].mouseScreenX != 7000.0 + i) untouched = false;
            }
            CHECK_TRUE(untouched, "failed reloads leave recorded frame content untouched");
        }
        CHECK_TRUE(guarded->recordFilePath == reloadLivePath, "failed reloads leave the live output path untouched");
        CHECK_TRUE(guarded->isRecording, "failed reloads leave live-record mode untouched");
        InputRecording_free(guarded);
    }

    freeRunner(&reloadLive);
    remove(reloadCheckpointPath);
    remove(reloadLivePath);

    freeRunner(&source);
    freeRunner(&dest);

    // ---- Boot-segment gamepad metadata validation probes ----
    // A connected first frame may inherit device identity across a nonzero
    // segment cut, but the boot segment (startFrame 0) has no predecessor:
    // a connected first frame there is a true rising edge and must carry
    // connection metadata exactly like the monolithic rule requires.
    {
        const char* bootPoisonPath = "test_seg_boot_poison.json";
        const char* shiftedPath = "test_seg_shifted_poison.json";
        const char* liveProbePath = "test_seg_live_probe.json";

        InputRecording* bootWriter = InputRecording_createRecorder(bootPoisonPath);
        repeat(2, i) {
            (void) i;
            InputFrame frame = {0};
            frame.hasMouse = true;
            frame.hasGamepads = true;
            frame.gamepadConnectedMask = 1;
            arrput(bootWriter->recordedFrames, frame);
            bootWriter->leakCheckOutstandingFrames += 1;
        }
        CHECK_TRUE(InputRecording_save(bootWriter), "boot poison segment save succeeds");
        InputRecording_free(bootWriter);

        InputRecording* bootTarget = InputRecording_createRecorder(liveProbePath);
        CHECK_TRUE(!InputRecording_reanchorAtCheckpoint(bootTarget, bootPoisonPath, liveProbePath, 2, false),
            "boot segment with connected metadata-less first frame is rejected");
        InputRecording_free(bootTarget);

        // The same content shifted to a nonzero start may legitimately inherit
        // identity across the cut, so the segment must validate - proving the
        // rejection above is the boot rule and not a blanket metadata demand.
        InputRecording* shiftWriter = InputRecording_createRecorder(shiftedPath);
        shiftWriter->recordingSegmentStartFrame = 5;
        repeat(2, i) {
            (void) i;
            InputFrame frame = {0};
            frame.hasMouse = true;
            frame.hasGamepads = true;
            frame.gamepadConnectedMask = 1;
            arrput(shiftWriter->recordedFrames, frame);
            shiftWriter->leakCheckOutstandingFrames += 1;
        }
        CHECK_TRUE(InputRecording_save(shiftWriter), "shifted segment save succeeds");
        InputRecording_free(shiftWriter);

        InputRecording* shiftTarget = InputRecording_createRecorder(liveProbePath);
        CHECK_TRUE(InputRecording_reanchorAtCheckpoint(shiftTarget, shiftedPath, liveProbePath, 7, false),
            "nonzero-start segment may inherit identity across the cut");
        InputRecording_free(shiftTarget);

        remove(bootPoisonPath);
        remove(shiftedPath);
        remove(liveProbePath);
    }

    if (failures != 0) {
        fprintf(stderr, "input_recording round-trip: %d failure(s)\n", failures);
        return 1;
    }

    puts("input_recording round-trip: PASS");
    return 0;
}
