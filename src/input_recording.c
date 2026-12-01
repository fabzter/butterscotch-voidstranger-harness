#include "input_recording.h"
#include "json_reader.h"
#include "json_writer.h"
#include "runner.h"

#include "utils.h"

#include "stdio_compat.h"
#include <stdlib.h>
#include "string_compat.h"

#include "stb_ds.h"

// ===[ InputFrame helpers ]===

static void InputFrame_destroy(InputFrame* frame) {
    if (frame == nullptr) return;
    arrfree(frame->keysPressed);
    arrfree(frame->keysReleased);
    frame->keysPressed = nullptr;
    frame->keysReleased = nullptr;
}

static InputFrame InputFrame_capture(const Runner* runner, bool filterDebugKeys) {
    InputFrame frame = {0};
    if (runner == nullptr) return frame;

    RunnerKeyboardState* kb = runner->keyboard;
    if (kb != nullptr) {
        repeat(GML_KEY_COUNT, key) {
            if (filterDebugKeys && (key == 'P' || key == 'O')) continue;
            if (kb->keyPressed[key]) {
                arrput(frame.keysPressed, (int32_t) key);
            }
            if (kb->keyReleased[key]) {
                arrput(frame.keysReleased, (int32_t) key);
            }
        }
    }

    RunnerMouseState* mouse = runner->mouse;
    if (mouse != nullptr) {
        frame.hasMouse = true;
        frame.mouseX = mouse->roomX;
        frame.mouseY = mouse->roomY;
        frame.mouseScreenX = mouse->screenX;
        frame.mouseScreenY = mouse->screenY;
        frame.mouseNormalizedX = mouse->normalizedX;
        frame.mouseNormalizedY = mouse->normalizedY;
        repeat(GML_MOUSE_BUTTON_COUNT, button) {
            if (mouse->buttonDown[button]) frame.mouseButtonMask |= (uint32_t) 1u << button;
            if (mouse->buttonPressed[button]) frame.mouseButtonPressedMask |= (uint32_t) 1u << button;
            if (mouse->buttonReleased[button]) frame.mouseButtonReleasedMask |= (uint32_t) 1u << button;
        }
        frame.hasMouseButtonEdges = true;
        frame.mouseWheelUp = mouse->wheelUp;
        frame.mouseWheelDown = mouse->wheelDown;
        frame.mouseCurrentButton = mouse->currentButton;
        frame.mouseLastButton = mouse->lastButton;
    }

    RunnerGamepadState* gamepads = runner->gamepads;
    if (gamepads != nullptr) {
        frame.hasGamepads = true;
        repeat(MAX_GAMEPADS, slotIndex) {
            GamepadSlot* slot = &gamepads->slots[slotIndex];
            if (slot->connected) frame.gamepadConnectedMask |= (uint32_t) 1u << slotIndex;

            uint32_t buttonMask = 0;
            repeat(GP_BUTTON_COUNT, button) {
                if (slot->buttonDown[button]) buttonMask |= (uint32_t) 1u << button;
            }
            frame.gamepadButtonMask[slotIndex] = buttonMask;

            repeat(GP_AXIS_COUNT, axis) {
                frame.gamepadAxisValues[slotIndex][axis] = slot->axisValue[axis];
            }
        }
    }

    return frame;
}

static void InputFrame_apply(const InputFrame* frame, Runner* runner) {
    if (frame == nullptr || runner == nullptr) return;

    RunnerKeyboardState* kb = runner->keyboard;
    if (kb != nullptr) {
        repeat(arrlen(frame->keysPressed), i) {
            RunnerKeyboard_onKeyDown(kb, frame->keysPressed[i]);
        }
        repeat(arrlen(frame->keysReleased), i) {
            RunnerKeyboard_onKeyUp(kb, frame->keysReleased[i]);
        }
    }

    RunnerMouseState* mouse = runner->mouse;
    if (mouse != nullptr && frame->hasMouse) {
        bool previousDown[GML_MOUSE_BUTTON_COUNT];
        memcpy(previousDown, mouse->buttonDown, sizeof(previousDown));

        repeat(GML_MOUSE_BUTTON_COUNT, button) {
            bool down = (frame->mouseButtonMask & ((uint32_t) 1u << button)) != 0;
            bool pressed = frame->hasMouseButtonEdges
                ? (frame->mouseButtonPressedMask & ((uint32_t) 1u << button)) != 0
                : down && !previousDown[button];
            bool released = frame->hasMouseButtonEdges
                ? (frame->mouseButtonReleasedMask & ((uint32_t) 1u << button)) != 0
                : !down && previousDown[button];
            mouse->buttonDown[button] = down;
            mouse->buttonPressed[button] = pressed;
            mouse->buttonReleased[button] = released;
        }

        mouse->screenX = frame->mouseScreenX;
        mouse->screenY = frame->mouseScreenY;
        mouse->normalizedX = frame->mouseNormalizedX;
        mouse->normalizedY = frame->mouseNormalizedY;
        mouse->roomX = frame->mouseX;
        mouse->roomY = frame->mouseY;
        mouse->wheelUp = frame->mouseWheelUp;
        mouse->wheelDown = frame->mouseWheelDown;
        mouse->currentButton = frame->mouseCurrentButton;
        mouse->lastButton = frame->mouseLastButton;
    }

    RunnerGamepadState* gamepads = runner->gamepads;
    if (gamepads != nullptr && frame->hasGamepads) {
        gamepads->connectedCount = 0;
        repeat(MAX_GAMEPADS, slotIndex) {
            GamepadSlot* slot = &gamepads->slots[slotIndex];
            bool previousDown[GP_BUTTON_COUNT];
            memcpy(previousDown, slot->buttonDown, sizeof(previousDown));
            memcpy(slot->buttonDownPrev, previousDown, sizeof(slot->buttonDownPrev));

            bool connected = (frame->gamepadConnectedMask & ((uint32_t) 1u << slotIndex)) != 0;
            uint32_t buttonMask = frame->gamepadButtonMask[slotIndex];
            slot->connected = connected;
            slot->jid = (int) slotIndex;

            repeat(GP_BUTTON_COUNT, button) {
                bool down = connected && (buttonMask & ((uint32_t) 1u << button)) != 0;
                slot->buttonDown[button] = down;
                slot->buttonPressed[button] = down && !previousDown[button];
                slot->buttonReleased[button] = !down && previousDown[button];
                // Void Stranger consumes digital buttons and axes. The log format
                // stores the digital mask; analog trigger button values are
                // reconstructed as binary values here.
                slot->buttonValue[button] = down ? 1.0f : 0.0f;
            }

            repeat(GP_AXIS_COUNT, axis) {
                slot->axisValue[axis] = frame->gamepadAxisValues[slotIndex][axis];
            }

            if (connected) gamepads->connectedCount++;
        }
    }
}

// ===[ JSON frame serialization ]===

static void writeKeyArray(JsonWriter* writer, const char* key, int32_t* values) {
    JsonWriter_key(writer, key);
    JsonWriter_beginArray(writer);
    repeat(arrlen(values), i) {
        JsonWriter_int(writer, values[i]);
    }
    JsonWriter_endArray(writer);
}

static void InputFrame_writeJson(const InputFrame* frame, JsonWriter* writer) {
    JsonWriter_beginObject(writer);

    writeKeyArray(writer, "keysPressed", frame->keysPressed);
    writeKeyArray(writer, "keysReleased", frame->keysReleased);

    if (frame->hasMouse) {
        JsonWriter_key(writer, "mouse");
        JsonWriter_beginObject(writer);
        JsonWriter_propertyDouble(writer, "x", frame->mouseX);
        JsonWriter_propertyDouble(writer, "y", frame->mouseY);
        JsonWriter_propertyDouble(writer, "screenX", frame->mouseScreenX);
        JsonWriter_propertyDouble(writer, "screenY", frame->mouseScreenY);
        JsonWriter_propertyDouble(writer, "normalizedX", frame->mouseNormalizedX);
        JsonWriter_propertyDouble(writer, "normalizedY", frame->mouseNormalizedY);
        JsonWriter_propertyInt(writer, "buttons", (int64_t) frame->mouseButtonMask);
        JsonWriter_propertyInt(writer, "buttonsPressed", (int64_t) frame->mouseButtonPressedMask);
        JsonWriter_propertyInt(writer, "buttonsReleased", (int64_t) frame->mouseButtonReleasedMask);
        JsonWriter_propertyBool(writer, "wheelUp", frame->mouseWheelUp);
        JsonWriter_propertyBool(writer, "wheelDown", frame->mouseWheelDown);
        JsonWriter_propertyInt(writer, "currentButton", frame->mouseCurrentButton);
        JsonWriter_propertyInt(writer, "lastButton", frame->mouseLastButton);
        JsonWriter_endObject(writer);
    }

    if (frame->hasGamepads) {
        JsonWriter_key(writer, "gamepads");
        JsonWriter_beginObject(writer);
        JsonWriter_propertyInt(writer, "connectedMask", (int64_t) frame->gamepadConnectedMask);

        JsonWriter_key(writer, "buttonMasks");
        JsonWriter_beginArray(writer);
        repeat(MAX_GAMEPADS, slotIndex) {
            JsonWriter_int(writer, (int64_t) frame->gamepadButtonMask[slotIndex]);
        }
        JsonWriter_endArray(writer);

        // Slot-major flattened axes: slot * GP_AXIS_COUNT + axis.
        JsonWriter_key(writer, "axes");
        JsonWriter_beginArray(writer);
        repeat(MAX_GAMEPADS, slotIndex) {
            repeat(GP_AXIS_COUNT, axis) {
                JsonWriter_double(writer, (double) frame->gamepadAxisValues[slotIndex][axis]);
            }
        }
        JsonWriter_endArray(writer);

        JsonWriter_endObject(writer);
    }

    JsonWriter_endObject(writer);
}

static double jsonObjectGetDouble(JsonValue* object, const char* key, double fallback) {
    if (!JsonReader_isObject(object)) return fallback;
    JsonValue* value = JsonReader_getJsonValueByKey(object, key);
    return JsonReader_isNumber(value) ? JsonReader_getDouble(value) : fallback;
}

static int64_t jsonObjectGetInt(JsonValue* object, const char* key, int64_t fallback) {
    if (!JsonReader_isObject(object)) return fallback;
    JsonValue* value = JsonReader_getJsonValueByKey(object, key);
    return JsonReader_isNumber(value) ? JsonReader_getInt(value) : fallback;
}

static bool jsonObjectGetBool(JsonValue* object, const char* key, bool fallback) {
    if (!JsonReader_isObject(object)) return fallback;
    JsonValue* value = JsonReader_getJsonValueByKey(object, key);
    return JsonReader_isBool(value) ? JsonReader_getBool(value) : fallback;
}

static void parseKeyArray(JsonValue* frameObject, const char* key, int32_t** out) {
    *out = nullptr;
    if (!JsonReader_isObject(frameObject)) return;
    JsonValue* array = JsonReader_getJsonValueByKey(frameObject, key);
    if (!JsonReader_isArray(array)) return;
    repeat(JsonReader_arrayLength(array), i) {
        JsonValue* element = JsonReader_getArrayElement(array, (int) i);
        if (JsonReader_isNumber(element)) arrput(*out, (int32_t) JsonReader_getInt(element));
    }
}

// Parses one frame object. v1 objects contain only keysPressed/keysReleased;
// v2 objects may additionally contain mouse and gamepads objects. Missing v2
// channels are treated as absent (not as live-input permission).
static bool InputFrame_parseJson(JsonValue* value, InputFrame* out, bool extended) {
    if (!JsonReader_isObject(value) || out == nullptr) return false;
    memset(out, 0, sizeof(*out));

    parseKeyArray(value, "keysPressed", &out->keysPressed);
    parseKeyArray(value, "keysReleased", &out->keysReleased);

    if (!extended) return true;

    JsonValue* mouse = JsonReader_getJsonValueByKey(value, "mouse");
    if (JsonReader_isObject(mouse)) {
        out->hasMouse = true;
        out->mouseX = jsonObjectGetDouble(mouse, "x", 0.0);
        out->mouseY = jsonObjectGetDouble(mouse, "y", 0.0);
        out->mouseScreenX = jsonObjectGetDouble(mouse, "screenX", 0.0);
        out->mouseScreenY = jsonObjectGetDouble(mouse, "screenY", 0.0);
        out->mouseNormalizedX = jsonObjectGetDouble(mouse, "normalizedX", 0.0);
        out->mouseNormalizedY = jsonObjectGetDouble(mouse, "normalizedY", 0.0);
        out->mouseButtonMask = (uint32_t) jsonObjectGetInt(mouse, "buttons", 0);
        JsonValue* buttonsPressed = JsonReader_getJsonValueByKey(mouse, "buttonsPressed");
        JsonValue* buttonsReleased = JsonReader_getJsonValueByKey(mouse, "buttonsReleased");
        out->hasMouseButtonEdges = JsonReader_isNumber(buttonsPressed) && JsonReader_isNumber(buttonsReleased);
        out->mouseButtonPressedMask = JsonReader_isNumber(buttonsPressed) ? (uint32_t) JsonReader_getInt(buttonsPressed) : 0;
        out->mouseButtonReleasedMask = JsonReader_isNumber(buttonsReleased) ? (uint32_t) JsonReader_getInt(buttonsReleased) : 0;
        out->mouseWheelUp = jsonObjectGetBool(mouse, "wheelUp", false);
        out->mouseWheelDown = jsonObjectGetBool(mouse, "wheelDown", false);
        out->mouseCurrentButton = (int32_t) jsonObjectGetInt(mouse, "currentButton", 0);
        out->mouseLastButton = (int32_t) jsonObjectGetInt(mouse, "lastButton", 0);
    }

    JsonValue* gamepads = JsonReader_getJsonValueByKey(value, "gamepads");
    if (JsonReader_isObject(gamepads)) {
        out->hasGamepads = true;
        out->gamepadConnectedMask = (uint32_t) jsonObjectGetInt(gamepads, "connectedMask", 0);

        JsonValue* buttonMasks = JsonReader_getJsonValueByKey(gamepads, "buttonMasks");
        if (JsonReader_isArray(buttonMasks)) {
            int count = JsonReader_arrayLength(buttonMasks);
            if (count > MAX_GAMEPADS) count = MAX_GAMEPADS;
            repeat(count, slotIndex) {
                JsonValue* element = JsonReader_getArrayElement(buttonMasks, (int) slotIndex);
                if (JsonReader_isNumber(element)) {
                    out->gamepadButtonMask[slotIndex] = (uint32_t) JsonReader_getInt(element);
                }
            }
        }

        JsonValue* axes = JsonReader_getJsonValueByKey(gamepads, "axes");
        if (JsonReader_isArray(axes)) {
            int count = JsonReader_arrayLength(axes);
            int expected = MAX_GAMEPADS * GP_AXIS_COUNT;
            if (count > expected) count = expected;
            repeat(count, flatIndex) {
                JsonValue* element = JsonReader_getArrayElement(axes, (int) flatIndex);
                if (!JsonReader_isNumber(element)) continue;
                int slotIndex = (int) flatIndex / GP_AXIS_COUNT;
                int axis = (int) flatIndex % GP_AXIS_COUNT;
                out->gamepadAxisValues[slotIndex][axis] = (float) JsonReader_getDouble(element);
            }
        }
    }

    return true;
}

// ===[ Public frame serialization API ]===

bool InputRecording_writeFrame(FILE* file, const Runner* runner) {
    if (file == nullptr || runner == nullptr) return false;

    InputFrame frame = InputFrame_capture(runner, false);
    JsonWriter writer = JsonWriter_create();
    InputFrame_writeJson(&frame, &writer);

    const char* output = JsonWriter_getOutput(&writer);
    size_t length = JsonWriter_getLength(&writer);
    bool success = fwrite(output, 1, length, file) == length && fputc('\n', file) != EOF;

    JsonWriter_free(&writer);
    InputFrame_destroy(&frame);
    return success;
}

static char* readAllOpenFile(FILE* file) {
    size_t capacity = 4096;
    size_t length = 0;
    char* buffer = (char*) safeMalloc(capacity);

    while (true) {
        if (length + 2048 + 1 > capacity) {
            capacity *= 2;
            buffer = (char*) safeRealloc(buffer, capacity);
        }
        size_t bytesRead = fread(buffer + length, 1, 2048, file);
        length += bytesRead;
        if (bytesRead < 2048) {
            if (ferror(file)) {
                free(buffer);
                return nullptr;
            }
            break;
        }
    }

    buffer[length] = '\0';
    return buffer;
}

bool InputRecording_readFrame(FILE* file, Runner* runner) {
    if (file == nullptr || runner == nullptr) return false;

    char* contents = readAllOpenFile(file);
    if (contents == nullptr) return false;

    JsonValue* root = JsonReader_parse(contents);
    free(contents);
    if (!JsonReader_isObject(root)) {
        if (root != nullptr) JsonReader_free(root);
        return false;
    }

    InputFrame frame = {0};
    bool parsed = InputFrame_parseJson(root, &frame, true);
    JsonReader_free(root);
    if (!parsed) {
        InputFrame_destroy(&frame);
        return false;
    }

    InputFrame_apply(&frame, runner);
    InputFrame_destroy(&frame);
    return true;
}

// ===[ Recording / playback container ]===

InputRecording* InputRecording_createRecorder(const char* filePath) {
    InputRecording* rec = (InputRecording *)safeCalloc(1, sizeof(InputRecording));
    rec->isRecording = true;
    rec->recordFilePath = filePath;
    return rec;
}

InputRecording* InputRecording_createPlayer(const char* playbackFilePath, const char* recordFilePath) {
    // Read the file contents
    FILE* f = fopen(playbackFilePath, "rb");
    if (f == nullptr) {
        logError("Could not open input recording file '%s'\n", playbackFilePath);
        exit(1);
    }

    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);

    char* contents = (char *)safeMalloc(fileSize + 1);
    safeFread(contents, fileSize, f, playbackFilePath);
    contents[fileSize] = '\0';
    fclose(f);

    // Parse JSON
    JsonValue* root = JsonReader_parse(contents);
    free(contents);

    if (root == nullptr || !JsonReader_isObject(root)) {
        logError("Invalid JSON in input recording file '%s'\n", playbackFilePath);
        exit(1);
    }

    // v1 files are the original bare object keyed by frame number. v2 files
    // are versioned: {"version":2,"frames":{"0":{...}}}.
    int32_t formatVersion = INPUT_RECORDING_FORMAT_V1;
    JsonValue* framesRoot = root;
    JsonValue* versionValue = JsonReader_getJsonValueByKey(root, "version");
    if (JsonReader_isNumber(versionValue)) {
        formatVersion = (int32_t) JsonReader_getInt(versionValue);
        framesRoot = JsonReader_getJsonValueByKey(root, "frames");
        if (formatVersion != INPUT_RECORDING_FORMAT_V2 || !JsonReader_isObject(framesRoot)) {
            logError("Unsupported input recording format version %d in '%s'\n", formatVersion, playbackFilePath);
            JsonReader_free(root);
            exit(1);
        }
    }

    // Find the highest frame number to determine array size
    int objectLen = JsonReader_objectLength(framesRoot);
    int32_t maxFrame = -1;
    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        int32_t frameNum = (int32_t) strtol(key, nullptr, 10);
        if (frameNum > maxFrame) maxFrame = frameNum;
    }

    InputRecording* rec = (InputRecording *)safeCalloc(1, sizeof(InputRecording));
    rec->isPlayback = true;
    rec->playbackFrameCount = maxFrame + 1;
    rec->playbackFormatVersion = formatVersion;

    // If a record path was provided, also enable recording
    if (recordFilePath != nullptr) {
        rec->isRecording = true;
        rec->recordFilePath = recordFilePath;
    }

    // Allocate playbackFrames array
    rec->playbackFrames = (InputFrame *)safeCalloc(rec->playbackFrameCount, sizeof(InputFrame));

    repeat(objectLen, i) {
        const char* key = JsonReader_getJsonKeyByIndex(framesRoot, (int) i);
        JsonValue* val = JsonReader_getJsonValueByIndex(framesRoot, (int) i);
        int32_t frameNum = (int32_t) strtol(key, nullptr, 10);
        if (0 > frameNum) {
            logError("Invalid negative frame key '%s' in input recording file '%s'\n", key, playbackFilePath);
            JsonReader_free(root);
            exit(1);
        }

        InputFrame inputFrame = {0};
        if (!InputFrame_parseJson(val, &inputFrame, formatVersion >= INPUT_RECORDING_FORMAT_V2)) {
            logError("Invalid frame object for frame %d in input recording file '%s'\n", frameNum, playbackFilePath);
            JsonReader_free(root);
            exit(1);
        }

        rec->playbackFrames[frameNum] = inputFrame;
        if (inputFrame.hasMouse) rec->playbackHasMouse = true;
        if (inputFrame.hasGamepads) rec->playbackHasGamepads = true;
    }

    JsonReader_free(root);
    logInfo("InputRecording: Loaded %d frames (format v%d) from '%s'\n", rec->playbackFrameCount, formatVersion, playbackFilePath);
    return rec;
}

void InputRecording_free(InputRecording* recording) {
    if (recording == nullptr) return;

    if (recording->recordedFrames != nullptr) {
        repeat(arrlen(recording->recordedFrames), i) {
            InputFrame_destroy(&recording->recordedFrames[i]);
        }

        arrfree(recording->recordedFrames);
    }

    if (recording->playbackFrames != nullptr) {
        repeat(recording->playbackFrameCount, i) {
            InputFrame_destroy(&recording->playbackFrames[i]);
        }

        free(recording->playbackFrames);
    }

    free(recording);
}

void InputRecording_processFrame(InputRecording* recording, Runner* runner, int frameNumber) {
    if (recording == nullptr || runner == nullptr) return;

    // Playback: apply the recorded input state for this stepped frame.
    if (recording->isPlayback) {
        if (recording->playbackFrameCount > frameNumber) {
            InputFrame_apply(&recording->playbackFrames[frameNumber], runner);
        } else {
            if (!recording->playbackEnded) {
                logInfo("InputRecording: Playback ended at frame %d (recorded %d frames)\n", frameNumber, recording->playbackFrameCount);
                recording->playbackEnded = true;
            }
        }
    }

    // Recording: snapshot whatever the current input state is (from real input or playback)
    if (recording->isRecording) {
        InputFrame inputFrame = InputFrame_capture(runner, recording->filterDebugKeys);
        arrput(recording->recordedFrames, inputFrame);
    }
}

bool InputRecording_save(InputRecording* recording) {
    if (recording == nullptr || !recording->isRecording) return false;

    int32_t frameCount = (int32_t) arrlen(recording->recordedFrames);

    JsonWriter w = JsonWriter_create();
    JsonWriter_beginObject(&w);
    JsonWriter_propertyInt(&w, "version", INPUT_RECORDING_FORMAT_CURRENT);
    JsonWriter_key(&w, "frames");
    JsonWriter_beginObject(&w);

    repeat(frameCount, f) {
        // Frame number as string key
        char frameKey[16];
        snprintf(frameKey, sizeof(frameKey), "%d", (int) f);
        JsonWriter_key(&w, frameKey);

        InputFrame_writeJson(&recording->recordedFrames[f], &w);
    }

    JsonWriter_endObject(&w);
    JsonWriter_endObject(&w);

    FILE* file = fopen(recording->recordFilePath, "wb");
    if (file == nullptr) {
        logWarn("Error: Could not write input recording to '%s'\n", recording->recordFilePath);
        JsonWriter_free(&w);
        return false;
    }

    const char* output = JsonWriter_getOutput(&w);
    size_t len = JsonWriter_getLength(&w);
    if (fwrite(output, 1, len, file) != len) {
        logWarn("Error: Could not write input recording to '%s'\n", recording->recordFilePath);
        JsonWriter_free(&w);
        fclose(file);
        return false;
    }
    fputc('\n', file);
    fclose(file);

    logInfo("InputRecording: Saved %d frames (format v%d) to '%s'\n", frameCount, INPUT_RECORDING_FORMAT_CURRENT, recording->recordFilePath);
    JsonWriter_free(&w);
    return true;
}

bool InputRecording_isPlaybackActive(InputRecording* recording) {
    return recording != nullptr && recording->isPlayback && !recording->playbackEnded;
}

bool InputRecording_playbackHasMouse(InputRecording* recording) {
    return recording != nullptr && recording->playbackHasMouse;
}

bool InputRecording_playbackHasGamepads(InputRecording* recording) {
    return recording != nullptr && recording->playbackHasGamepads;
}
